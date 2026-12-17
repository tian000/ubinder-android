#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void *client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    uint32_t buf[64];
    for (;;) {
        ssize_t n = recv(cfd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        if (n >= 4) {
            uint32_t cmd = ntohl(buf[0]);
            /* LMK_GETKILLCNT(4), LMK_UPDATE_PROPS(7), LMK_PROCPRIO_REPLY? Reply 8 bytes [cmd, 0] for query cmds */
            if (cmd == 4 || cmd == 7 || cmd == 10 || cmd == 11) {
                uint32_t rep[2] = { htonl(cmd), htonl(0) };
                (void)send(cfd, rep, sizeof(rep), MSG_NOSIGNAL);
            }
        }
    }
    close(cfd);
    return NULL;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--reinit") == 0) return 0;
    }
    int sfd = -1;
    const char *env_fd = getenv("ANDROID_SOCKET_lmkd");
    if (env_fd && env_fd[0]) {
        sfd = atoi(env_fd);
    }
    if (sfd < 0) {
        sfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (sfd < 0) return 1;
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, "/dev/socket/lmkd", sizeof(addr.sun_path) - 1);
        unlink(addr.sun_path);
        if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) return 1;
    }
    if (listen(sfd, 16) < 0 && errno != EINVAL) {
        /* ignore if already listening */
    }
    for (;;) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, (void *)(intptr_t)cfd) == 0) {
            pthread_detach(th);
        } else {
            close(cfd);
        }
    }
    return 0;
}
