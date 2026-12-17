#include <sys/prctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (chdir("/") != 0) {}
    (void)argc; (void)argv;
    prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
    mkdir("/dev/shm", 0777);
    mkdir("/dev/shm/ubinder", 0777);
    mkdir("/dev/__properties__", 0755);
    mkdir("/dev/socket", 0755);
    // Pre-wire /data_mirror symlinks since bind-mounts are no-ops in unprivileged containers
    mkdir("/data_mirror", 0755);
    mkdir("/data_mirror/data_ce", 0755);
    mkdir("/data_mirror/data_de", 0755);
    mkdir("/data_mirror/ref_profiles", 0755);
    unlink("/data_mirror/data_ce/null");
    rmdir("/data_mirror/data_ce/null");
    symlink("/data/user", "/data_mirror/data_ce/null");
    unlink("/data_mirror/data_de/null");
    rmdir("/data_mirror/data_de/null");
    symlink("/data/user_de", "/data_mirror/data_de/null");
    unlink("/data_mirror/cur_profiles");
    rmdir("/data_mirror/cur_profiles");
    symlink("/data/misc/profiles/cur", "/data_mirror/cur_profiles");
    chmod("/dev/shm/ubinder", 0777);

    // Start ubinderd in background
    pid_t pid = fork();
    if (pid == 0) {
        int logfd = open("/dev/shm/ubinder/binderd.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (logfd >= 0) {
            dup2(logfd, 1);
            dup2(logfd, 2);
            close(logfd);
        }
        char *dargv[] = { "/system/bin/ubinderd", "/dev/shm/ubinder", NULL };
        execv("/system/bin/ubinderd", dargv);
        _exit(127);
    }

    // Wait up to 3 seconds for all 3 binder domain sockets
    for (int i = 0; i < 60; i++) {
        struct stat st;
        if (stat("/dev/shm/ubinder/binder.sock", &st) == 0 &&
            stat("/dev/shm/ubinder/hwbinder.sock", &st) == 0 &&
            stat("/dev/shm/ubinder/vndbinder.sock", &st) == 0) {
            break;
        }
        usleep(50000);
    }

    setenv("LD_PRELOAD", "libubinder.so", 1);

    char *init_argv[] = {
        "/system/bin/init", "second_stage",
        "qemu=1",
        "androidboot.hardware=redroid",
        "androidboot.redroid_gpu_mode=guest",
        "androidboot.use_memfd=1",
        "androidboot.redroid_width=1080",
        "androidboot.redroid_height=1920",
        "androidboot.redroid_dpi=320",
        NULL
    };
    execv("/system/bin/init", init_argv);
    perror("execv /init failed");
    return 1;
}
