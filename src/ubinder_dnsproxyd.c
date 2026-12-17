#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int write_be32(int fd, uint32_t v) {
    uint32_t be = htonl(v);
    return write_all(fd, &be, sizeof(be));
}

static void *handle_client(void *arg) {
    int fd = (int)(intptr_t)arg;
    char buf[1024];
    size_t pos = 0;
    while (pos < sizeof(buf) - 1) {
        ssize_t r = read(fd, buf + pos, 1);
        if (r <= 0) break;
        if (buf[pos] == '\0' || buf[pos] == '\n') { buf[pos] = '\0'; break; }
        pos++;
    }
    buf[pos] = '\0';

    char cmd[64] = {0}, host[512] = {0}, serv[128] = {0};
    int ai_flags = 0, ai_family = 0, ai_socktype = 0, ai_protocol = 0;
    int n = sscanf(buf, "%63s %511s %127s %d %d %d %d",
                   cmd, host, serv, &ai_flags, &ai_family, &ai_socktype, &ai_protocol);

    if (n >= 3 && strcmp(cmd, "getaddrinfo") == 0) {
        const char *h = (strcmp(host, "^") == 0) ? NULL : host;
        const char *s = (strcmp(serv, "^") == 0) ? NULL : serv;
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_flags = ai_flags & ~(AI_ADDRCONFIG | AI_V4MAPPED | AI_ALL);
        hints.ai_family = (ai_family == AF_INET || ai_family == AF_INET6) ? ai_family : AF_UNSPEC;
        hints.ai_socktype = ai_socktype;
        hints.ai_protocol = ai_protocol;

        struct addrinfo *res = NULL;
        int rc = getaddrinfo(h, s, &hints, &res);
        if (rc != 0 || !res) {
            const char *hdr = "401";
            write_all(fd, hdr, strlen(hdr) + 1);
            write_be32(fd, sizeof(int32_t));
            write_be32(fd, (uint32_t)(rc ? rc : EAI_NONAME));
            close(fd);
            return NULL;
        }

        // Bionic android_getaddrinfo_proxy wire format (ResponseCode::DnsProxyQueryResult = 222)
        const char *hdr = "222";
        write_all(fd, hdr, strlen(hdr) + 1);

        for (struct addrinfo *p = res; p; p = p->ai_next) {
            write_be32(fd, 1); // 1 = entry follows
            write_be32(fd, (uint32_t)p->ai_flags);
            write_be32(fd, (uint32_t)p->ai_family);
            write_be32(fd, (uint32_t)p->ai_socktype);
            write_be32(fd, (uint32_t)p->ai_protocol);
            write_be32(fd, (uint32_t)p->ai_addrlen);
            if (p->ai_addrlen > 0) write_all(fd, p->ai_addr, p->ai_addrlen);
            uint32_t cname_sz = p->ai_canonname ? (uint32_t)(strlen(p->ai_canonname) + 1) : 0;
            write_be32(fd, cname_sz);
            if (cname_sz > 0) write_all(fd, p->ai_canonname, cname_sz);
        }
        write_be32(fd, 0); // end of list
        freeaddrinfo(res);
    } else {
        const char *hdr = "401";
        write_all(fd, hdr, strlen(hdr) + 1);
        write_be32(fd, sizeof(int32_t));
        write_be32(fd, (uint32_t)EAI_FAIL);
    }
    close(fd);
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    mkdir("/dev/socket", 0755);
    unlink("/dev/socket/dnsproxyd");
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, "/dev/socket/dnsproxyd");
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) return 2;
    chmod("/dev/socket/dnsproxyd", 0666);
    if (listen(s, 64) < 0) return 3;
    for (;;) {
        int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) continue;
        pthread_t t;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &attr, handle_client, (void *)(intptr_t)c) != 0) close(c);
        pthread_attr_destroy(&attr);
    }
}
