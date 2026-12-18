#define _GNU_SOURCE
#include <asm/unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "ubinder_proto.h"

extern void *dlsym(void *handle, const char *symbol);
extern int *__errno(void);
#define RTLD_NEXT ((void *)-1)
#define set_errno(e) (*__errno() = (e))

// ---------------- Raw aarch64 syscalls (zero recursion, zero glibc) ----------------

static inline long sys0(long nr) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0");
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long sys1(long nr, long a0) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long sys2(long nr, long a0, long a1) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
static inline long sys3(long nr, long a0, long a1, long a2) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}
static inline long sys4(long nr, long a0, long a1, long a2, long a3) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return x0;
}
static inline long sys6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return x0;
}

static void *my_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

static void *my_memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)v;
    return dst;
}

static int my_strcmp(const char *a, const char *b) {
    if (!a || !b) return 1;
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static size_t my_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static void *raw_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    long r = sys6(__NR_mmap, (long)addr, (long)len, prot, flags, fd, off);
    if (r < 0 && r > -4096) return MAP_FAILED;
    return (void *)r;
}

static int raw_munmap(void *addr, size_t len) {
    long r = sys2(__NR_munmap, (long)addr, (long)len);
    return r < 0 ? -1 : 0;
}

static int raw_close(int fd) {
    long r = sys1(__NR_close, fd);
    return r < 0 ? -1 : 0;
}

static int raw_connect_unix(const char *path) {
    long s = sys3(__NR_socket, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_un addr;
    my_memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = my_strlen(path);
    if (plen >= sizeof(addr.sun_path)) plen = sizeof(addr.sun_path) - 1;
    my_memcpy(addr.sun_path, path, plen);
    long r = sys3(__NR_connect, s, (long)&addr, sizeof(addr));
    if (r < 0) {
        raw_close((int)s);
        return -1;
    }
    return (int)s;
}

static int send_all_fds(int sock, const void *buf, size_t len, const int *fds, size_t nfds) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    int fds_sent = (nfds == 0);
    while (sent < len || !fds_sent) {
        struct iovec iov;
        iov.iov_base = (void *)(p + sent);
        iov.iov_len = len - sent;
        char dummy = 0;
        if (iov.iov_len == 0) { iov.iov_base = &dummy; iov.iov_len = 1; }

        struct msghdr msg;
        my_memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        char cbuf[CMSG_SPACE(sizeof(int) * UBINDER_MAX_FDS)];
        if (!fds_sent) {
            size_t c = nfds < UBINDER_MAX_FDS ? nfds : UBINDER_MAX_FDS;
            msg.msg_control = cbuf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * c);
            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int) * c);
            my_memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * c);
        }

        long n = sys3(__NR_sendmsg, sock, (long)&msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (n == -EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        fds_sent = 1;
        sent += (size_t)n;
    }
    return 0;
}

static int recv_exact_fds(int sock, void *buf, size_t len, int *out_fds, size_t *out_nfds, size_t max_fds) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        struct iovec iov;
        iov.iov_base = p + got;
        iov.iov_len = len - got;

        struct msghdr msg;
        my_memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        char cbuf[CMSG_SPACE(sizeof(int) * UBINDER_MAX_FDS)];
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        long n = sys3(__NR_recvmsg, sock, (long)&msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (n == -EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;

        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                int *rfds = (int *)CMSG_DATA(cmsg);
                for (size_t i = 0; i < count; i++) {
                    if (out_fds && out_nfds && *out_nfds < max_fds) {
                        out_fds[(*out_nfds)++] = rfds[i];
                    } else {
                        raw_close(rfds[i]);
                    }
                }
            }
        }
        got += (size_t)n;
    }
    return 0;
}

// ---------------- Spinlock & State Tables ----------------

static volatile int g_lock = 0;
/* lock_acquire/lock_release defined below g_owner_pid */

#define MAX_BINDER_FDS 16
#define MAX_THREAD_SOCKS 2048

struct BinderFdState {
    int in_use;
    int fd;               // proc_sock returned to app as /dev/binder fd
    int nonblock;
    uint64_t proc_id;
    char sock_path[128];
    int mfd;
    void *user_base;
    uint8_t *rw_base;
    size_t mmap_size;
};

struct ThreadSockEntry {
    int in_use;
    int binder_fd;
    uint64_t tid;
    uint64_t proc_id;
    int sock;
};

static long g_owner_pid = 0;
static struct BinderFdState g_fds[MAX_BINDER_FDS];
static struct ThreadSockEntry g_tsocks[MAX_THREAD_SOCKS];

static int is_proc_sys_override(const char *p) {
    if (!p) return 0;
    return my_strcmp(p, "/proc/sys/kernel/kptr_restrict") == 0 ||
           my_strcmp(p, "/proc/sys/vm/mmap_rnd_bits") == 0 ||
           my_strcmp(p, "/proc/sys/vm/mmap_rnd_compat_bits") == 0;
}
static int ubinder_open_kptr(int flags) {
    long fd = sys4(__NR_openat, AT_FDCWD, (long)(UBINDER_SOCK_DIR "/proc_sys_sink"), flags | O_CREAT | O_CLOEXEC, 0666);
    return fd < 0 ? -1 : (int)fd;
}
static int ubinder_open_kmsg(void) {
    long fd = sys4(__NR_openat, AT_FDCWD, (long)(UBINDER_SOCK_DIR "/kmsg.log"), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    return fd < 0 ? -1 : (int)fd;
}
static const char *binder_sock_for_path(const char *path) {
    if (!path) return NULL;
    if (my_strcmp(path, "/dev/binder") == 0 || my_strcmp(path, "/dev/binderfs/binder") == 0) return UBINDER_SOCK_DIR "/binder.sock";
    if (my_strcmp(path, "/dev/hwbinder") == 0 || my_strcmp(path, "/dev/binderfs/hwbinder") == 0) return UBINDER_SOCK_DIR "/hwbinder.sock";
    if (my_strcmp(path, "/dev/vndbinder") == 0 || my_strcmp(path, "/dev/binderfs/vndbinder") == 0) return UBINDER_SOCK_DIR "/vndbinder.sock";
    return NULL;
}

static void reset_for_forked_child(long pid) {
    g_lock = 0;
    my_memset(g_fds, 0, sizeof(g_fds));
    my_memset(g_tsocks, 0, sizeof(g_tsocks));
    g_owner_pid = pid;
}

static inline void lock_acquire(void) {
    while (__sync_lock_test_and_set(&g_lock, 1)) {
        __asm__ volatile("yield" ::: "memory");
    }
}
static inline void lock_release(void) {
    __sync_lock_release(&g_lock);
}
static struct BinderFdState *find_binder_fd_locked(int fd) {
    if (fd < 0) return NULL;
    long pid = sys0(__NR_getpid);
    if (g_owner_pid != 0 && g_owner_pid != pid) return NULL;
    for (int i = 0; i < MAX_BINDER_FDS; i++) {
        if (g_fds[i].in_use && g_fds[i].fd == fd) return &g_fds[i];
    }
    return NULL;
}

static int get_thread_sock(struct BinderFdState *st) {
    uint64_t tid = (uint64_t)sys0(__NR_gettid);
    lock_acquire();
    for (int i = 0; i < MAX_THREAD_SOCKS; i++) {
        if (g_tsocks[i].in_use && g_tsocks[i].binder_fd == st->fd &&
            g_tsocks[i].tid == tid && g_tsocks[i].proc_id == st->proc_id) {
            int s = g_tsocks[i].sock;
            lock_release();
            return s;
        }
    }
    char path[128];
    my_memcpy(path, st->sock_path, sizeof(path));
    uint64_t proc_id = st->proc_id;
    int bfd = st->fd;
    lock_release();

    int s = raw_connect_unix(path);
    if (s < 0) return -1;

    struct ubinder_req_hdr req;
    my_memset(&req, 0, sizeof(req));
    req.op = UBINDER_OP_REGISTER_THREAD;
    req.proc_id = proc_id;
    req.tid = tid;
    if (send_all_fds(s, &req, sizeof(req), NULL, 0) < 0) {
        raw_close(s);
        return -1;
    }
    struct ubinder_resp_hdr resp;
    if (recv_exact_fds(s, &resp, sizeof(resp), NULL, NULL, 0) < 0 || resp.status < 0) {
        raw_close(s);
        return -1;
    }

    lock_acquire();
    for (int i = 0; i < MAX_THREAD_SOCKS; i++) {
        if (!g_tsocks[i].in_use) {
            g_tsocks[i].in_use = 1;
            g_tsocks[i].binder_fd = bfd;
            g_tsocks[i].tid = tid;
            g_tsocks[i].proc_id = proc_id;
            g_tsocks[i].sock = s;
            break;
        }
    }
    lock_release();
    return s;
}


static void dbg(const char *m) { sys3(__NR_write, 2, (long)m, (long)my_strlen(m)); }
static void dbg_hex(const char *p, uint64_t v) {
    char b[64]; size_t n = my_strlen(p); my_memcpy(b, p, n);
    const char *h = "0123456789abcdef";
    for (int i = 15; i >= 0; i--) b[n++] = h[(v >> (i*4)) & 0xf];
    b[n++] = 10;
    sys3(__NR_write, 2, (long)b, (long)n);
}

static int ubinder_open_domain(const char *sock_path, int flags) {
    long cur_pid = sys0(__NR_getpid);
    if (g_owner_pid != 0 && g_owner_pid != cur_pid) {
        reset_for_forked_child(cur_pid);
    } else if (g_owner_pid == 0) {
        g_owner_pid = cur_pid;
    }
    int psock = raw_connect_unix(sock_path);
    if (psock < 0) {
        set_errno(ENOENT);
        return -1;
    }
    struct ubinder_req_hdr req;
    my_memset(&req, 0, sizeof(req));
    req.op = UBINDER_OP_REGISTER_PROC;
    req.arg0 = (uint64_t)sys0(__NR_getpid);
    if (send_all_fds(psock, &req, sizeof(req), NULL, 0) < 0) {
        raw_close(psock);
        set_errno(EIO);
        return -1;
    }
    struct ubinder_resp_hdr resp;
    if (recv_exact_fds(psock, &resp, sizeof(resp), NULL, NULL, 0) < 0 || resp.status < 0) {
        raw_close(psock);
        set_errno(EIO);
        return -1;
    }
    if (flags & O_NONBLOCK) {
        sys3(__NR_fcntl, psock, F_SETFL, O_NONBLOCK);
    }

    lock_acquire();
    int slot = -1;
    for (int i = 0; i < MAX_BINDER_FDS; i++) {
        if (!g_fds[i].in_use) { slot = i; break; }
    }
    if (slot < 0) {
        lock_release();
        raw_close(psock);
        set_errno(EMFILE);
        return -1;
    }
    my_memset(&g_fds[slot], 0, sizeof(g_fds[slot]));
    g_fds[slot].in_use = 1;
    g_fds[slot].fd = psock;
    g_fds[slot].nonblock = (flags & O_NONBLOCK) ? 1 : 0;
    g_fds[slot].proc_id = resp.proc_id;
    g_fds[slot].mfd = -1;
    size_t plen = my_strlen(sock_path);
    if (plen >= sizeof(g_fds[slot].sock_path)) plen = sizeof(g_fds[slot].sock_path) - 1;
    my_memcpy(g_fds[slot].sock_path, sock_path, plen);
    lock_release();
    return psock;
}

// ---------------- Forwarders to real Bionic libc ----------------

static int (*real_open_fn)(const char *, int, ...) = NULL;
static int (*real_open2_fn)(const char *, int) = NULL;
static int (*real_openat_fn)(int, const char *, int, ...) = NULL;
static int (*real_openat2_fn)(int, const char *, int) = NULL;
static int (*real_ioctl_fn)(int, unsigned long, ...) = NULL;
static void *(*real_mmap_fn)(void *, size_t, int, int, int, off_t) = NULL;
static int (*real_munmap_fn)(void *, size_t) = NULL;
static int (*real_close_fn)(int) = NULL;
static int (*real_fcntl_fn)(int, int, ...) = NULL;
static int (*real_stat_fn)(const char *, struct stat *) = NULL;
static int (*real_access_fn)(const char *, int) = NULL;

// ---------------- Intercepted libc functions ----------------

int open(const char *pathname, int flags, ...) {
    if (pathname && my_strcmp(pathname, "/dev/kmsg") == 0) return ubinder_open_kmsg();
    if (pathname && my_strcmp(pathname, "/dev/kmsg") == 0) return ubinder_open_kmsg();
    if (pathname && (my_strcmp(pathname, "/dev/kmsg") == 0 || my_strcmp(pathname, "/dev/kmsg_debug") == 0)) return ubinder_open_kmsg();
    if (is_proc_sys_override(pathname)) return ubinder_open_kptr(flags);
    const char *sp = binder_sock_for_path(pathname);
    if (sp) return ubinder_open_domain(sp, flags);
    if (!real_open_fn) real_open_fn = dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return real_open_fn(pathname, flags, mode);
}

int __open_2(const char *pathname, int flags) {
    if (pathname && (my_strcmp(pathname, "/dev/kmsg") == 0 || my_strcmp(pathname, "/dev/kmsg_debug") == 0)) return ubinder_open_kmsg();
    if (is_proc_sys_override(pathname)) return ubinder_open_kptr(flags);
    const char *sp = binder_sock_for_path(pathname);
    if (sp) return ubinder_open_domain(sp, flags);
    if (!real_open2_fn) real_open2_fn = dlsym(RTLD_NEXT, "__open_2");
    return real_open2_fn(pathname, flags);
}

int openat(int dirfd, const char *pathname, int flags, ...) {
    if (pathname && (my_strcmp(pathname, "/dev/kmsg") == 0 || my_strcmp(pathname, "/dev/kmsg_debug") == 0)) return ubinder_open_kmsg();
    if (is_proc_sys_override(pathname)) return ubinder_open_kptr(flags);
    const char *sp = binder_sock_for_path(pathname);
    if (sp) return ubinder_open_domain(sp, flags);
    if (!real_openat_fn) real_openat_fn = dlsym(RTLD_NEXT, "openat");
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return real_openat_fn(dirfd, pathname, flags, mode);
}

int __openat_2(int dirfd, const char *pathname, int flags) {
    if (pathname && (my_strcmp(pathname, "/dev/kmsg") == 0 || my_strcmp(pathname, "/dev/kmsg_debug") == 0)) return ubinder_open_kmsg();
    if (is_proc_sys_override(pathname)) return ubinder_open_kptr(flags);
    const char *sp = binder_sock_for_path(pathname);
    if (sp) return ubinder_open_domain(sp, flags);
    if (!real_openat2_fn) real_openat2_fn = dlsym(RTLD_NEXT, "__openat_2");
    return real_openat2_fn(dirfd, pathname, flags);
}

int access(const char *pathname, int mode) {
    if (binder_sock_for_path(pathname)) return 0;
    if (!real_access_fn) real_access_fn = dlsym(RTLD_NEXT, "access");
    return real_access_fn(pathname, mode);
}


int lstat(const char *pathname, struct stat *sb) {
    int flags = AT_SYMLINK_NOFOLLOW;
    if (pathname && my_strcmp(pathname, "/data/user/0") == 0) flags = 0;
    long r = sys4(__NR_newfstatat, AT_FDCWD, (long)pathname, (long)sb, flags);
    if (r < 0) { *__errno() = (int)(-r); return -1; }
    return 0;
}

int fstatat(int dirfd, const char *pathname, struct stat *sb, int flags) {
    if (pathname && my_strcmp(pathname, "/data/user/0") == 0) flags &= ~AT_SYMLINK_NOFOLLOW;
    long r = sys4(__NR_newfstatat, (long)dirfd, (long)pathname, (long)sb, (long)flags);
    if (r < 0) { *__errno() = (int)(-r); return -1; }
    return 0;
}

int stat(const char *pathname, struct stat *sb) {
    if (binder_sock_for_path(pathname)) {
        if (sb) {
            my_memset(sb, 0, sizeof(*sb));
            sb->st_mode = S_IFCHR | 0666;
        }
        return 0;
    }
    if (!real_stat_fn) real_stat_fn = dlsym(RTLD_NEXT, "stat");
    return real_stat_fn(pathname, sb);
}

int fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);

    lock_acquire();
    struct BinderFdState *st = find_binder_fd_locked(fd);
    if (st && cmd == F_SETFL) {
        st->nonblock = (arg & O_NONBLOCK) ? 1 : 0;
    }
    lock_release();

    if (!real_fcntl_fn) real_fcntl_fn = dlsym(RTLD_NEXT, "fcntl");
    return real_fcntl_fn(fd, cmd, arg);
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    lock_acquire();
    struct BinderFdState *st = find_binder_fd_locked(fd);
    if (!st) {
        lock_release();
        if (!real_mmap_fn) real_mmap_fn = dlsym(RTLD_NEXT, "mmap");
        return real_mmap_fn(addr, length, prot, flags, fd, offset);
    }
    lock_release();

    long mfd = sys2(__NR_memfd_create, (long)"ubinder", MFD_CLOEXEC);
    if (mfd < 0) { set_errno(ENOMEM); return MAP_FAILED; }
    if (sys2(__NR_ftruncate, mfd, (long)length) < 0) {
        raw_close((int)mfd);
        set_errno(ENOMEM);
        return MAP_FAILED;
    }

    void *ubase = raw_mmap(addr, length, PROT_READ, MAP_SHARED, (int)mfd, 0);
    if (ubase == MAP_FAILED) {
        raw_close((int)mfd);
        set_errno(ENOMEM);
        return MAP_FAILED;
    }
    void *rwbase = raw_mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, (int)mfd, 0);
    if (rwbase == MAP_FAILED) {
        raw_munmap(ubase, length);
        raw_close((int)mfd);
        set_errno(ENOMEM);
        return MAP_FAILED;
    }

    int tsock = get_thread_sock(st);
    if (tsock < 0) {
        raw_munmap(rwbase, length);
        raw_munmap(ubase, length);
        raw_close((int)mfd);
        set_errno(EIO);
        return MAP_FAILED;
    }

    struct ubinder_req_hdr req;
    my_memset(&req, 0, sizeof(req));
    req.op = UBINDER_OP_SET_MMAP;
    req.proc_id = st->proc_id;
    req.arg0 = (uint64_t)(uintptr_t)ubase;
    req.arg1 = (uint64_t)length;
    req.num_fds = 1;
    int fd_arr[1] = { (int)mfd };

    struct ubinder_resp_hdr resp;
    if (send_all_fds(tsock, &req, sizeof(req), fd_arr, 1) < 0 ||
        recv_exact_fds(tsock, &resp, sizeof(resp), NULL, NULL, 0) < 0 ||
        resp.status < 0) {
        raw_munmap(rwbase, length);
        raw_munmap(ubase, length);
        raw_close((int)mfd);
        set_errno(EIO);
        return MAP_FAILED;
    }

    lock_acquire();
    st->mfd = (int)mfd;
    st->user_base = ubase;
    st->rw_base = (uint8_t *)rwbase;
    st->mmap_size = length;
    lock_release();
    return ubase;
}

int munmap(void *addr, size_t length) {
    lock_acquire();
    for (int i = 0; i < MAX_BINDER_FDS; i++) {
        if (g_fds[i].in_use && g_fds[i].user_base == addr) {
            if (g_fds[i].rw_base) raw_munmap(g_fds[i].rw_base, g_fds[i].mmap_size);
            if (g_fds[i].mfd >= 0) raw_close(g_fds[i].mfd);
            g_fds[i].user_base = NULL;
            g_fds[i].rw_base = NULL;
            g_fds[i].mfd = -1;
            break;
        }
    }
    lock_release();
    if (!real_munmap_fn) real_munmap_fn = dlsym(RTLD_NEXT, "munmap");
    return real_munmap_fn(addr, length);
}

int close(int fd) {
    long cur_pid = sys0(__NR_getpid);
    if (g_owner_pid != 0 && g_owner_pid != cur_pid) {
        if (!real_close_fn) real_close_fn = dlsym(RTLD_NEXT, "close");
        return real_close_fn(fd);
    }
    lock_acquire();
    struct BinderFdState *st = find_binder_fd_locked(fd);
    if (st) {
        if (st->rw_base) raw_munmap(st->rw_base, st->mmap_size);
        if (st->mfd >= 0) raw_close(st->mfd);
        for (int i = 0; i < MAX_THREAD_SOCKS; i++) {
            if (g_tsocks[i].in_use && g_tsocks[i].binder_fd == fd) {
                raw_close(g_tsocks[i].sock);
                g_tsocks[i].in_use = 0;
            }
        }
        st->in_use = 0;
    }
    lock_release();
    if (!real_close_fn) real_close_fn = dlsym(RTLD_NEXT, "close");
    return real_close_fn(fd);
}

// ---------------- BINDER_WRITE_READ serialization ----------------

static void drain_notify_sock(int psock) {
    char buf[64];
    struct iovec iov = { buf, sizeof(buf) };
    struct msghdr msg;
    my_memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    while (sys3(__NR_recvmsg, psock, (long)&msg, MSG_DONTWAIT) > 0) {}
}

static int do_write_read(struct BinderFdState *st, struct binder_write_read *bwr) {
    int tsock = get_thread_sock(st);
    if (tsock < 0) { set_errno(EIO); return -1; }

    // Drain any epoll wakeup bytes on proc_sock
    if (bwr->read_size > bwr->read_consumed) drain_notify_sock(st->fd);

    size_t write_rem = (bwr->write_size > bwr->write_consumed) ? (size_t)(bwr->write_size - bwr->write_consumed) : 0;
    const uint8_t *wbuf = write_rem > 0 ? ((const uint8_t *)(uintptr_t)bwr->write_buffer + bwr->write_consumed) : NULL;

    // Pass 1: collect blobs & FDs referenced by BC_TRANSACTION / BC_REPLY / SG
    struct ubinder_blob_desc blobs[128];
    uint32_t num_blobs = 0;
    size_t total_blob_bytes = 0;
    int out_fds[UBINDER_MAX_FDS];
    size_t num_out_fds = 0;

#define ADD_BLOB(p, s) do { \
    if ((p) && (s) > 0 && num_blobs < 128) { \
        blobs[num_blobs].user_ptr = (uint64_t)(p); \
        blobs[num_blobs].size = (uint64_t)(s); \
        num_blobs++; \
        total_blob_bytes += (size_t)(s); \
    } \
} while (0)

    size_t wpos = 0;
    while (wbuf && wpos + sizeof(uint32_t) <= write_rem) {
        uint32_t cmd = 0;
        my_memcpy(&cmd, wbuf + wpos, sizeof(uint32_t));
        wpos += sizeof(uint32_t);
        if (cmd == BC_TRANSACTION || cmd == BC_REPLY || cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG) {
            struct binder_transaction_data tr;
            size_t tsz = (cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG)
                         ? sizeof(struct binder_transaction_data_sg)
                         : sizeof(struct binder_transaction_data);
            if (wpos + tsz > write_rem) break;
            my_memcpy(&tr, wbuf + wpos, sizeof(tr));
            wpos += tsz;

            ADD_BLOB(tr.data.ptr.buffer, tr.data_size);
            ADD_BLOB(tr.data.ptr.offsets, tr.offsets_size);

            // Inspect offsets for BINDER_TYPE_FD / BINDER_TYPE_PTR / BINDER_TYPE_FDA
            const uint8_t *tdata = (const uint8_t *)(uintptr_t)tr.data.ptr.buffer;
            const binder_size_t *offs = (const binder_size_t *)(uintptr_t)tr.data.ptr.offsets;
            size_t noffs = (size_t)tr.offsets_size / sizeof(binder_size_t);
            const uint8_t *sg_ptrs[64];
            my_memset(sg_ptrs, 0, sizeof(sg_ptrs));

            for (size_t i = 0; i < noffs; i++) {
                size_t o = (size_t)offs[i];
                if (!tdata || o + sizeof(struct binder_object_header) > tr.data_size) continue;
                const struct binder_object_header *hdr = (const struct binder_object_header *)(tdata + o);
                if (hdr->type == BINDER_TYPE_FD && o + sizeof(struct binder_fd_object) <= tr.data_size) {
                    const struct binder_fd_object *fdo = (const struct binder_fd_object *)(tdata + o);
                    if (num_out_fds < UBINDER_MAX_FDS) out_fds[num_out_fds++] = (int)fdo->fd;
                } else if (hdr->type == BINDER_TYPE_PTR && o + sizeof(struct binder_buffer_object) <= tr.data_size) {
                    const struct binder_buffer_object *bo = (const struct binder_buffer_object *)(tdata + o);
                    ADD_BLOB(bo->buffer, bo->length);
                    if (i < 64) {
                        sg_ptrs[i] = (const uint8_t *)(uintptr_t)bo->buffer;
                    }
                } else if (hdr->type == BINDER_TYPE_FDA && o + sizeof(struct binder_fd_array_object) <= tr.data_size) {
                    const struct binder_fd_array_object *fda = (const struct binder_fd_array_object *)(tdata + o);
                    if (fda->parent < 64 && sg_ptrs[fda->parent]) {
                        const uint32_t *fdarr = (const uint32_t *)(sg_ptrs[fda->parent] + fda->parent_offset);
                        for (uint64_t k = 0; k < fda->num_fds && num_out_fds < UBINDER_MAX_FDS; k++) {
                            out_fds[num_out_fds++] = (int)fdarr[k];
                        }
                    }
                }
            }
        } else if (cmd == BC_INCREFS || cmd == BC_ACQUIRE || cmd == BC_RELEASE || cmd == BC_DECREFS) {
            wpos += sizeof(uint32_t);
        } else if (cmd == BC_INCREFS_DONE || cmd == BC_ACQUIRE_DONE) {
            wpos += sizeof(struct binder_ptr_cookie);
        } else if (cmd == BC_FREE_BUFFER || cmd == BC_DEAD_BINDER_DONE) {
            wpos += sizeof(binder_uintptr_t);
        } else if (cmd == BC_REQUEST_DEATH_NOTIFICATION || cmd == BC_CLEAR_DEATH_NOTIFICATION) {
            wpos += sizeof(struct binder_handle_cookie);
        } else if (cmd == BC_ENTER_LOOPER || cmd == BC_REGISTER_LOOPER || cmd == BC_EXIT_LOOPER) {
            // no payload
        } else {
            size_t skip = (size_t)((cmd >> 16) & 0x3fff);
            if (wpos + skip <= write_rem) wpos += skip;
            else break;
        }
    }
#undef ADD_BLOB

    size_t payload_len = 0;
    if (write_rem > 0) {
        payload_len = sizeof(uint32_t) + num_blobs * sizeof(struct ubinder_blob_desc) + write_rem + total_blob_bytes;
    }

    size_t total_send = sizeof(struct ubinder_req_hdr) + payload_len;
    uint8_t stack_buf[4096];
    uint8_t *sbuf = stack_buf;
    int sbuf_mapped = 0;
    if (total_send > sizeof(stack_buf)) {
        sbuf = (uint8_t *)raw_mmap(NULL, total_send, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (sbuf == MAP_FAILED) { set_errno(ENOMEM); return -1; }
        sbuf_mapped = 1;
    }

    struct ubinder_req_hdr req;
    my_memset(&req, 0, sizeof(req));
    req.op = UBINDER_OP_WRITE_READ;
    req.flags = st->nonblock ? O_NONBLOCK : 0;
    req.proc_id = st->proc_id;
    req.tid = (uint64_t)sys0(__NR_gettid);
    req.arg0 = (bwr->read_size > bwr->read_consumed) ? (bwr->read_size - bwr->read_consumed) : 0;
    req.arg1 = write_rem;
    req.payload_len = (uint32_t)payload_len;
    req.num_fds = (uint32_t)num_out_fds;

    size_t pos = 0;
    my_memcpy(sbuf + pos, &req, sizeof(req)); pos += sizeof(req);
    if (write_rem > 0) {
        my_memcpy(sbuf + pos, &num_blobs, sizeof(uint32_t)); pos += sizeof(uint32_t);
        if (num_blobs > 0) {
            my_memcpy(sbuf + pos, blobs, num_blobs * sizeof(struct ubinder_blob_desc));
            pos += num_blobs * sizeof(struct ubinder_blob_desc);
        }
        my_memcpy(sbuf + pos, wbuf, write_rem); pos += write_rem;
        for (uint32_t i = 0; i < num_blobs; i++) {
            my_memcpy(sbuf + pos, (const void *)(uintptr_t)blobs[i].user_ptr, (size_t)blobs[i].size);
            pos += (size_t)blobs[i].size;
        }
    }

    int sret = send_all_fds(tsock, sbuf, total_send, num_out_fds ? out_fds : NULL, num_out_fds);
    if (sbuf_mapped) raw_munmap(sbuf, total_send);
    if (sret < 0) { set_errno(EIO); return -1; }

    struct ubinder_resp_hdr resp;
    int in_fds[UBINDER_MAX_FDS];
    size_t num_in_fds = 0;
    if (recv_exact_fds(tsock, &resp, sizeof(resp), in_fds, &num_in_fds, UBINDER_MAX_FDS) < 0) {
        set_errno(EIO);
        return -1;
    }

    size_t patches_bytes = (size_t)resp.num_fd_patches * sizeof(struct ubinder_fd_patch);
    struct ubinder_fd_patch patches_stack[64];
    struct ubinder_fd_patch *patches = patches_stack;
    int patches_mapped = 0;
    if (resp.num_fd_patches > 64) {
        patches = (struct ubinder_fd_patch *)raw_mmap(NULL, patches_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        patches_mapped = 1;
    }
    if (patches_bytes > 0) {
        if (recv_exact_fds(tsock, patches, patches_bytes, in_fds, &num_in_fds, UBINDER_MAX_FDS) < 0) {
            if (patches_mapped) raw_munmap(patches, patches_bytes);
            set_errno(EIO);
            return -1;
        }
    }

    if (resp.read_len > 0) {
        uint8_t *rbuf = (uint8_t *)(uintptr_t)bwr->read_buffer + bwr->read_consumed;
        if (recv_exact_fds(tsock, rbuf, resp.read_len, in_fds, &num_in_fds, UBINDER_MAX_FDS) < 0) {
            if (patches_mapped) raw_munmap(patches, patches_bytes);
            set_errno(EIO);
            return -1;
        }
    }

    // Apply FD patches into our writable mapping of memfd!
    if (resp.num_fd_patches > 0 && st->rw_base) {
        for (uint32_t i = 0; i < resp.num_fd_patches; i++) {
            uint64_t off = patches[i].memfd_offset;
            uint32_t idx = patches[i].fd_index;
            if (idx < num_in_fds && off + sizeof(uint32_t) <= st->mmap_size) {
                uint32_t fd_val = (uint32_t)in_fds[idx];
                my_memcpy(st->rw_base + off, &fd_val, sizeof(uint32_t));
            }
        }
    }
    if (patches_mapped) raw_munmap(patches, patches_bytes);

    if (resp.status < 0) {
        set_errno(-resp.status);
        return -1;
    }

    bwr->write_consumed += resp.write_consumed;
    bwr->read_consumed += resp.read_consumed;
    return 0;
}

int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    lock_acquire();
    struct BinderFdState *st = find_binder_fd_locked(fd);
    lock_release();

    if (!st) {
        if (!real_ioctl_fn) real_ioctl_fn = dlsym(RTLD_NEXT, "ioctl");
        return real_ioctl_fn(fd, request, arg);
    }

    switch ((uint32_t)request) {
        case BINDER_VERSION: {
            struct binder_version *ver = (struct binder_version *)arg;
            if (ver) ver->protocol_version = BINDER_CURRENT_PROTOCOL_VERSION;
            return 0;
        }
        case BINDER_SET_MAX_THREADS: {
            uint32_t max_t = arg ? *(uint32_t *)arg : 15;
            int tsock = get_thread_sock(st);
            if (tsock < 0) return 0;
            struct ubinder_req_hdr req;
            my_memset(&req, 0, sizeof(req));
            req.op = UBINDER_OP_SET_MAX_THREADS;
            req.proc_id = st->proc_id;
            req.arg0 = max_t;
            struct ubinder_resp_hdr resp;
            if (send_all_fds(tsock, &req, sizeof(req), NULL, 0) < 0 ||
                recv_exact_fds(tsock, &resp, sizeof(resp), NULL, NULL, 0) < 0) return -1;
            return 0;
        }
        case BINDER_SET_CONTEXT_MGR:
        case BINDER_SET_CONTEXT_MGR_EXT: {
            int tsock = get_thread_sock(st);
            if (tsock < 0) { set_errno(EIO); return -1; }
            struct ubinder_req_hdr req;
            my_memset(&req, 0, sizeof(req));
            req.op = UBINDER_OP_SET_CONTEXT_MGR;
            req.proc_id = st->proc_id;
            if (request == BINDER_SET_CONTEXT_MGR_EXT && arg) {
                struct flat_binder_object *fbo = (struct flat_binder_object *)arg;
                req.arg1 = fbo->flags;
            }
            struct ubinder_resp_hdr resp;
            if (send_all_fds(tsock, &req, sizeof(req), NULL, 0) < 0 ||
                recv_exact_fds(tsock, &resp, sizeof(resp), NULL, NULL, 0) < 0) {
                set_errno(EIO); return -1;
            }
            if (resp.status < 0) { set_errno(-resp.status); return -1; }
            return 0;
        }
        case BINDER_THREAD_EXIT: {
            int tsock = get_thread_sock(st);
            if (tsock >= 0) {
                struct ubinder_req_hdr req;
                my_memset(&req, 0, sizeof(req));
                req.op = UBINDER_OP_THREAD_EXIT;
                req.proc_id = st->proc_id;
                req.tid = (uint64_t)sys0(__NR_gettid);
                struct ubinder_resp_hdr resp;
                send_all_fds(tsock, &req, sizeof(req), NULL, 0);
                recv_exact_fds(tsock, &resp, sizeof(resp), NULL, NULL, 0);
            }
            return 0;
        }
        case BINDER_WRITE_READ: {
            if (!arg) { set_errno(EINVAL); return -1; }
            return do_write_read(st, (struct binder_write_read *)arg);
        }
        case BINDER_ENABLE_ONEWAY_SPAM_DETECTION:
            return 0;
        case BINDER_GET_EXTENDED_ERROR: {
            if (arg) my_memset(arg, 0, sizeof(struct binder_extended_error));
            return 0;
        }
        default:
            return 0;
    }
}

// Optional standalone property stub (only active when /dev/__properties__/properties_serial is absent)
static const char kFakeReadyProp[] = "servicemanager.ready";
static const char kFakeRestoreconProp[] = "selinux.restorecon_recursive";
static char g_fake_restorecon_val[256] = "";
static uint32_t g_fake_restorecon_serial = 1;
static const char kFakeReadyVal[] = "true";
static int has_real_props(void) {
    long r = sys4(__NR_faccessat, AT_FDCWD, (long)"/dev/__properties__/properties_serial", 0, 0);
    return r == 0;
}
int __system_property_set(const char *key, const char *value) {
    if (key && my_strcmp(key, kFakeRestoreconProp) == 0) {
        size_t n = value ? my_strlen(value) : 0;
        if (n >= sizeof(g_fake_restorecon_val)) n = sizeof(g_fake_restorecon_val) - 1;
        if (n > 0) my_memcpy(g_fake_restorecon_val, value, n);
        g_fake_restorecon_val[n] = 0;
        g_fake_restorecon_serial++;
        return 0;
    }
    int (*real_fn)(const char *, const char *) = dlsym(RTLD_NEXT, "__system_property_set");
    return real_fn ? real_fn(key, value) : 0;
}
const void *__system_property_find(const char *name) {
    if (name && my_strcmp(name, kFakeRestoreconProp) == 0) return (const void *)kFakeRestoreconProp;
    if (!has_real_props() && name &&
        (my_strcmp(name, "servicemanager.ready") == 0 ||
         my_strcmp(name, "hwservicemanager.ready") == 0 ||
         my_strcmp(name, "vndservicemanager.ready") == 0)) {
        return (const void *)kFakeReadyProp;
    }
    const void *(*real_fn)(const char *) = dlsym(RTLD_NEXT, "__system_property_find");
    return real_fn ? real_fn(name) : NULL;
}
int __system_property_get(const char *name, char *value) {
    if (!has_real_props() && name &&
        (my_strcmp(name, "servicemanager.ready") == 0 ||
         my_strcmp(name, "hwservicemanager.ready") == 0 ||
         my_strcmp(name, "vndservicemanager.ready") == 0)) {
        my_memcpy(value, kFakeReadyVal, sizeof(kFakeReadyVal));
        return (int)(sizeof(kFakeReadyVal) - 1);
    }
    int (*real_fn)(const char *, char *) = dlsym(RTLD_NEXT, "__system_property_get");
    return real_fn ? real_fn(name, value) : 0;
}
void __system_property_read_callback(const void *pi, void (*cb)(void *, const char *, const char *, uint32_t), void *cookie) {
    if (pi == (const void *)kFakeReadyProp) {
        cb(cookie, kFakeReadyProp, kFakeReadyVal, 1);
        return;
    }
    if (pi == (const void *)kFakeRestoreconProp) {
        cb(cookie, kFakeRestoreconProp, g_fake_restorecon_val, g_fake_restorecon_serial);
        return;
    }
    void (*real_fn)(const void *, void (*)(void *, const char *, const char *, uint32_t), void *) =
        dlsym(RTLD_NEXT, "__system_property_read_callback");
    if (real_fn) real_fn(pi, cb, cookie);
}
int __system_property_wait(const void *pi, uint32_t old_serial, uint32_t *new_serial, const void *rel_timeout) {
    if (pi == (const void *)kFakeReadyProp) {
        if (new_serial) *new_serial = 1;
        return 1;
    }
    if (pi == (const void *)kFakeRestoreconProp) {
        if (new_serial) *new_serial = g_fake_restorecon_serial;
        return 1;
    }
    int (*real_fn)(const void *, uint32_t, uint32_t *, const void *) = dlsym(RTLD_NEXT, "__system_property_wait");
    return real_fn ? real_fn(pi, old_serial, new_serial, rel_timeout) : 0;
}

int fsetxattr(int fd, const char *name, const void *value, size_t size, int flags) {
    if (name && my_strcmp(name, "security.selinux") == 0) {
        return 0;
    }
    int (*real_fn)(int, const char *, const void *, size_t, int) = dlsym(RTLD_NEXT, "fsetxattr");
    return real_fn ? real_fn(fd, name, value, size, flags) : 0;
}
int lsetxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
    if (name && my_strcmp(name, "security.selinux") == 0) {
        return 0;
    }
    int (*real_fn)(const char *, const char *, const void *, size_t, int) = dlsym(RTLD_NEXT, "lsetxattr");
    return real_fn ? real_fn(path, name, value, size, flags) : 0;
}
int setxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
    if (name && my_strcmp(name, "security.selinux") == 0) {
        return 0;
    }
    int (*real_fn)(const char *, const char *, const void *, size_t, int) = dlsym(RTLD_NEXT, "setxattr");
    return real_fn ? real_fn(path, name, value, size, flags) : 0;
}

int mount(const char *source, const char *target, const char *filesystemtype, unsigned long mountflags, const void *data) {
    if (source && target && my_strcmp(source, "/data/data") == 0 && my_strcmp(target, "/data/user/0") == 0) {
        sys3(__NR_unlinkat, AT_FDCWD, (long)target, AT_REMOVEDIR);
        sys3(__NR_symlinkat, (long)source, AT_FDCWD, (long)target);
        return 0;
    }
    int (*real_fn)(const char *, const char *, const char *, unsigned long, const void *) = dlsym(RTLD_NEXT, "mount");
    if (real_fn) {
        int r = real_fn(source, target, filesystemtype, mountflags, data);
        if (r == 0) return 0;
    }
    // Unprivileged container: treat mount() as a no-op success (apex/linkerconfig/dev/proc already prepared)
    return 0;
}
int umount(const char *target) {
    (void)target;
    return 0;
}
int umount2(const char *target, int flags) {
    (void)target; (void)flags;
    return 0;
}

int unshare(int flags) {
    int (*real_fn)(int) = dlsym(RTLD_NEXT, "unshare");
    if (real_fn) {
        int r = real_fn(flags);
        if (r == 0) return 0;
    }
    return 0;
}
int setns(int fd, int nstype) {
    int (*real_fn)(int, int) = dlsym(RTLD_NEXT, "setns");
    if (real_fn) {
        int r = real_fn(fd, nstype);
        if (r == 0) return 0;
    }
    return 0;
}

int capset(void *hdrp, const void *datap) {
    int (*real_fn)(void *, const void *) = dlsym(RTLD_NEXT, "capset");
    if (real_fn) {
        int r = real_fn(hdrp, datap);
        if (r == 0) return 0;
    }
    return 0;
}

int setpriority(int which, uint32_t who, int prio) {
    int (*real_fn)(int, uint32_t, int) = dlsym(RTLD_NEXT, "setpriority");
    if (real_fn) {
        int r = real_fn(which, who, prio);
        if (r == 0) return 0;
    }
    return 0;
}
int sched_setscheduler(int pid, int policy, const void *param) {
    int (*real_fn)(int, int, const void *) = dlsym(RTLD_NEXT, "sched_setscheduler");
    if (real_fn) {
        int r = real_fn(pid, policy, param);
        if (r == 0) return 0;
    }
    return 0;
}
int setrlimit(int resource, const void *rlim) {
    int (*real_fn)(int, const void *) = dlsym(RTLD_NEXT, "setrlimit");
    if (real_fn) {
        int r = real_fn(resource, rlim);
        if (r == 0) return 0;
    }
    return 0;
}

struct ub_cap_user_data { uint32_t effective; uint32_t permitted; uint32_t inheritable; };
int capget(void *hdrp, void *datap) {
    int (*real_fn)(void *, void *) = dlsym(RTLD_NEXT, "capget");
    int r = real_fn ? real_fn(hdrp, datap) : 0;
    if (r == 0 && datap) {
        // Advertise CAP_BLOCK_SUSPEND (bit 36 => word 1, bit 4) so EventHub initializes cleanly unprivileged
        struct ub_cap_user_data *d = (struct ub_cap_user_data *)datap;
        d[1].effective |= (1u << 4);
        d[1].permitted |= (1u << 4);
    }
    return r;
}

// ---------------- Userspace eBPF Map Shim (for unprivileged BpfNetMaps / NetworkStatsService) ----------------
#define UB_BPF_MAP_LOOKUP_ELEM     1
#define UB_BPF_MAP_UPDATE_ELEM     2
#define UB_BPF_MAP_DELETE_ELEM     3
#define UB_BPF_MAP_GET_NEXT_KEY    4
#define UB_BPF_OBJ_GET             7
#define UB_BPF_OBJ_GET_INFO_BY_FD  15

struct ub_bpf_attr_min {
    union {
        struct { uint64_t pathname; uint32_t bpf_fd; uint32_t file_flags; } obj;
        struct { uint32_t map_fd; uint32_t pad; uint64_t key; uint64_t value_or_next; uint64_t flags; } map;
        struct { uint32_t bpf_fd; uint32_t info_len; uint64_t info; } info;
    };
};

struct ub_bpf_map_info {
    uint32_t type;
    uint32_t id;
    uint32_t key_size;
    uint32_t value_size;
    uint32_t max_entries;
    uint32_t map_flags;
};

struct ub_bpf_fd_meta {
    int fd;
    uint32_t key_size;
    uint32_t value_size;
};
static struct ub_bpf_fd_meta g_bpf_fds[64];

static int my_contains(const char *s, const char *sub) {
    if (!s || !sub) return 0;
    size_t sl = my_strlen(sub);
    for (size_t i = 0; s[i]; i++) {
        size_t j = 0;
        while (j < sl && s[i + j] == sub[j]) j++;
        if (j == sl) return 1;
    }
    return 0;
}

static void infer_bpf_sizes(const char *path, uint32_t *ks, uint32_t *vs) {
    *ks = 4; *vs = 4;
    if (my_contains(path, "configuration_map")) { *ks = 4; *vs = 4; }
    else if (my_contains(path, "uid_owner_map")) { *ks = 4; *vs = 8; }
    else if (my_contains(path, "uid_permission_map")) { *ks = 4; *vs = 1; }
    else if (my_contains(path, "cookie_tag_map")) { *ks = 8; *vs = 8; }
    else if (my_contains(path, "uid_counterset_map")) { *ks = 4; *vs = 1; }
    else if (my_contains(path, "app_uid_stats_map")) { *ks = 4; *vs = 32; }
    else if (my_contains(path, "iface_stats_map")) { *ks = 4; *vs = 32; }
    else if (my_contains(path, "stats_map")) { *ks = 16; *vs = 32; }
    else if (my_contains(path, "iface_index_name_map")) { *ks = 4; *vs = 16; }
    else if (my_contains(path, "data_saver_enabled_map")) { *ks = 4; *vs = 1; }
    else if (my_contains(path, "ingress_discard_map")) { *ks = 20; *vs = 8; }
    else if (my_contains(path, "local_net_access_map")) { *ks = 24; *vs = 1; }
    else if (my_contains(path, "local_net_blocked_uid_map")) { *ks = 4; *vs = 1; }
    else if (my_contains(path, "blocked_ports_map")) { *ks = 4; *vs = 8; }
    else if (my_contains(path, "clat_ingress6_map")) { *ks = 24; *vs = 20; }
    else if (my_contains(path, "clat_egress4_map")) { *ks = 12; *vs = 24; }
    else if (my_contains(path, "gpu_mem")) { *ks = 8; *vs = 8; }
}

static long handle_bpf_syscall(int cmd, struct ub_bpf_attr_min *attr) {
    if (cmd == UB_BPF_OBJ_GET) {
        long fd = sys2(__NR_memfd_create, (long)"ubpf", MFD_CLOEXEC);
        if (fd < 0) { set_errno(ENOMEM); return -1; }
        uint32_t ks = 4, vs = 4;
        if (attr && attr->obj.pathname) infer_bpf_sizes((const char *)(uintptr_t)attr->obj.pathname, &ks, &vs);
        lock_acquire();
        for (int i = 0; i < 64; i++) {
            if (g_bpf_fds[i].fd == 0 || g_bpf_fds[i].fd == (int)fd) {
                g_bpf_fds[i].fd = (int)fd;
                g_bpf_fds[i].key_size = ks;
                g_bpf_fds[i].value_size = vs;
                break;
            }
        }
        lock_release();
        return fd;
    }
    if (cmd == UB_BPF_OBJ_GET_INFO_BY_FD) {
        if (attr && attr->info.info && attr->info.info_len >= sizeof(struct ub_bpf_map_info)) {
            uint32_t ks = 4, vs = 4;
            lock_acquire();
            for (int i = 0; i < 64; i++) {
                if (g_bpf_fds[i].fd == (int)attr->info.bpf_fd) {
                    ks = g_bpf_fds[i].key_size;
                    vs = g_bpf_fds[i].value_size;
                    break;
                }
            }
            lock_release();
            struct ub_bpf_map_info *mi = (struct ub_bpf_map_info *)(uintptr_t)attr->info.info;
            my_memset(mi, 0, attr->info.info_len);
            mi->type = 1; // BPF_MAP_TYPE_HASH
            mi->id = attr->info.bpf_fd;
            mi->key_size = ks;
            mi->value_size = vs;
            mi->max_entries = 1024;
        }
        return 0;
    }
    if (cmd == UB_BPF_MAP_UPDATE_ELEM || cmd == UB_BPF_MAP_DELETE_ELEM) {
        return 0;
    }
    if (cmd == UB_BPF_MAP_LOOKUP_ELEM) {
        if (attr && attr->map.value_or_next) {
            uint32_t vs = 4;
            lock_acquire();
            for (int i = 0; i < 64; i++) {
                if (g_bpf_fds[i].fd == (int)attr->map.map_fd) { vs = g_bpf_fds[i].value_size; break; }
            }
            lock_release();
            my_memset((void *)(uintptr_t)attr->map.value_or_next, 0, vs);
            return 0;
        }
        set_errno(ENOENT);
        return -1;
    }
    if (cmd == UB_BPF_MAP_GET_NEXT_KEY) {
        set_errno(ENOENT);
        return -1;
    }
    return 0;
}

long syscall(long number, ...) {
    va_list ap;
    va_start(ap, number);
    long a0 = va_arg(ap, long);
    long a1 = va_arg(ap, long);
    long a2 = va_arg(ap, long);
    long a3 = va_arg(ap, long);
    long a4 = va_arg(ap, long);
    long a5 = va_arg(ap, long);
    va_end(ap);

    if (number == __NR_bpf) {
        return handle_bpf_syscall((int)a0, (struct ub_bpf_attr_min *)(uintptr_t)a1);
    }
    long r = sys6(number, a0, a1, a2, a3, a4, a5);
    if (r < 0 && r > -4096) {
        set_errno((int)(-r));
        return -1;
    }
    return r;
}

int symlink(const char *target, const char *linkpath) {
    int (*real_fn)(const char *, const char *) = dlsym(RTLD_NEXT, "symlink");
    int r = real_fn ? real_fn(target, linkpath) : 0;
    if (r < 0 && *__errno() == EEXIST && linkpath &&
        (my_contains(linkpath, "/data/user/") || my_contains(linkpath, "/data/data") || my_contains(linkpath, "/storage/"))) {
        return 0;
    }
    return r;
}

int timerfd_create(int clockid, int flags) {
    // Map CLOCK_REALTIME_ALARM (8) -> CLOCK_REALTIME (0) and CLOCK_BOOTTIME_ALARM (9) -> CLOCK_BOOTTIME (7)
    // so AlarmManagerService uses real kernel timerfds without needing CAP_WAKE_ALARM!
    if (clockid == 8) clockid = 0;
    else if (clockid == 9) clockid = 7;
    int (*real_fn)(int, int) = dlsym(RTLD_NEXT, "timerfd_create");
    return real_fn ? real_fn(clockid, flags) : -1;
}

// ---- Abort diagnostics (works even without CAP_SYS_PTRACE / crash_dump64) ----
static void ubinder_log_abort_line(const char *prefix, const char *msg) {
    int fd = (int)sys4(__NR_openat, AT_FDCWD, (long)"/dev/shm/ubinder/abort.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    if (prefix) sys3(__NR_write, fd, (long)prefix, my_strlen(prefix));
    if (msg) sys3(__NR_write, fd, (long)msg, my_strlen(msg));
    char nl = 10; sys3(__NR_write, fd, (long)&nl, 1);
    raw_close(fd);
}

void android_set_abort_message(const char *msg) {
    ubinder_log_abort_line("[abort_msg] ", msg ? msg : "(null)");
    void (*real_fn)(const char *) = dlsym(RTLD_NEXT, "android_set_abort_message");
    if (real_fn) real_fn(msg);
}

static void ubinder_write_hex(int fd, uint64_t v) {
    char buf[18];
    buf[0] = 48; buf[1] = 120;
    for (int i = 0; i < 16; i++) {
        int nib = (int)((v >> ((15 - i) * 4)) & 0xf);
        buf[2 + i] = (char)(nib < 10 ? (48 + nib) : (87 + nib));
    }
    sys3(__NR_write, fd, (long)buf, 18);
}

static void ubinder_dump_caller_map(int fd, uint64_t pc) {
    int mfd = (int)sys4(__NR_openat, AT_FDCWD, (long)"/proc/self/maps", O_RDONLY, 0);
    if (mfd < 0) return;
    char buf[4096];
    char line[512];
    int lpos = 0;
    long n;
    while ((n = sys3(__NR_read, mfd, (long)buf, sizeof(buf))) > 0) {
        for (long i = 0; i < n; i++) {
            char c = buf[i];
            if (c == 10 || lpos >= 510) {
                line[lpos] = 0;
                uint64_t lo = 0, hi = 0;
                int j = 0;
                while (line[j] && line[j] != 45) {
                    char ch = line[j++];
                    lo = (lo << 4) | (uint64_t)(ch <= 57 ? ch - 48 : (ch <= 70 ? ch - 55 : ch - 87));
                }
                if (line[j] == 45) j++;
                while (line[j] && line[j] != 32) {
                    char ch = line[j++];
                    hi = (hi << 4) | (uint64_t)(ch <= 57 ? ch - 48 : (ch <= 70 ? ch - 55 : ch - 87));
                }
                if (pc >= lo && pc < hi) {
                    sys3(__NR_write, fd, (long)" map=", 5);
                    sys3(__NR_write, fd, (long)line, lpos);
                    sys3(__NR_write, fd, (long)" off=", 5);
                    ubinder_write_hex(fd, pc - lo);
                    raw_close(mfd);
                    return;
                }
                lpos = 0;
            } else {
                line[lpos++] = c;
            }
        }
    }
    raw_close(mfd);
}

void abort(void) {
    uint64_t pc = (uint64_t)(uintptr_t)__builtin_return_address(0);
    int fd = (int)sys4(__NR_openat, AT_FDCWD, (long)"/dev/shm/ubinder/abort.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        sys3(__NR_write, fd, (long)"[abort] pc=", 11);
        ubinder_write_hex(fd, pc);
        ubinder_dump_caller_map(fd, pc);
        char nl = 10;
        sys3(__NR_write, fd, (long)&nl, 1);
        raw_close(fd);
    }
    void (*real_fn)(void) = dlsym(RTLD_NEXT, "abort");
    if (real_fn) real_fn();
    for (;;) sys1(__NR_exit_group, 134);
}

// SELinux is disabled in unprivileged containers; stub restorecon to avoid vold multi-threaded restorecon hangs


int kill(pid_t pid, int sig) {
    long r = sys2(__NR_kill, (long)pid, (long)sig);
    if (r == 0) return 0;
    if (-r == EPERM && pid > 1) {
        int s = raw_connect_unix(UBINDER_SOCK_DIR "/binder.sock");
        if (s >= 0) {
            struct ubinder_req_hdr req;
            my_memset(&req, 0, sizeof(req));
            req.op = UBINDER_OP_KILL;
            req.arg0 = (uint64_t)(int64_t)pid;
            req.arg1 = (uint64_t)(int64_t)sig;
            struct ubinder_resp_hdr resp;
            my_memset(&resp, 0, sizeof(resp));
            if (send_all_fds(s, &req, sizeof(req), NULL, 0) == 0 &&
                recv_exact_fds(s, &resp, sizeof(resp), NULL, NULL, 0) == 0) {
                raw_close(s);
                if (resp.status == 0) return 0;
                *__errno() = (int)(-resp.status);
                return -1;
            }
            raw_close(s);
        }
    }
    *__errno() = (int)(-r);
    return -1;
}

int selinux_android_restorecon(const char *file, unsigned int flags) {
    (void)file; (void)flags;
    return 0;
}
int selinux_android_restorecon_pkgdir(const char *pkgdir, const char *seinfo, uid_t uid, unsigned int flags) {
    (void)pkgdir; (void)seinfo; (void)uid; (void)flags;
    return 0;
}
