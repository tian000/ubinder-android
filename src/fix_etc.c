#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void copy_file(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY);
    if (in < 0) return;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode & 07777);
    if (out < 0) { close(in); return; }
    char buf[32768];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) break;
            off += w;
        }
    }
    close(out);
    close(in);
}

static void copy_tree(const char *src, const char *dst) {
    struct stat st;
    if (lstat(src, &st) != 0) return;
    if (S_ISLNK(st.st_mode)) {
        char tgt[1024];
        ssize_t n = readlink(src, tgt, sizeof(tgt) - 1);
        if (n >= 0) {
            tgt[n] = 0;
            unlink(dst);
            if (symlink(tgt, dst) != 0) {}
        }
    } else if (S_ISDIR(st.st_mode)) {
        mkdir(dst, st.st_mode & 07777);
        DIR *d = opendir(src);
        if (!d) return;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char s2[1024], d2[1024];
            snprintf(s2, sizeof(s2), "%s/%s", src, e->d_name);
            snprintf(d2, sizeof(d2), "%s/%s", dst, e->d_name);
            copy_tree(s2, d2);
        }
        closedir(d);
    } else if (S_ISREG(st.st_mode)) {
        copy_file(src, dst, st.st_mode);
    }
}

static void populate_apex(const char *src_dir, FILE *xml) {
    DIR *d = opendir(src_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == 46) continue;
        const char *mname = (strcmp(e->d_name, "com.android.vndk.current") == 0)
                            ? "com.android.vndk.v34" : e->d_name;
        char src[512], dst[512];
        snprintf(src, sizeof(src), "%s/%s", src_dir, e->d_name);
        snprintf(dst, sizeof(dst), "/apex/%s", mname);
        copy_tree(src, dst);
        {
            char ldir[600], ldst[640];
            snprintf(ldir, sizeof(ldir), "%s/lib64", dst);
            mkdir(ldir, 0755);
            snprintf(ldst, sizeof(ldst), "%s/lib64/libubinder.so", dst);
            copy_file("/system/lib64/libubinder.so", ldst, 0644);
        }
        if (xml) {
            fprintf(xml,
                "  <apex-info moduleName=\"%s\" modulePath=\"%s\" preinstalledModulePath=\"%s\" "
                "versionCode=\"1\" versionName=\"1\" isFactory=\"true\" isActive=\"true\" "
                "lastUpdateMillis=\"0\" provideSharedApexLibs=\"false\"></apex-info>\n",
                mname, src, src);
        }
    }
    closedir(d);
}

int main(void) {
    unlink("/etc");
    mkdir("/etc", 0755);
    DIR *d = opendir("/system/etc");
    if (!d) return 1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == 46) continue;
        if (strcmp(e->d_name, "hosts") == 0 || strcmp(e->d_name, "resolv.conf") == 0 || strcmp(e->d_name, "cgroups.json") == 0 || strcmp(e->d_name, "task_profiles.json") == 0) continue;
        char target[512], linkp[512];
        snprintf(target, sizeof(target), "/system/etc/%s", e->d_name);
        snprintf(linkp, sizeof(linkp), "/etc/%s", e->d_name);
        if (symlink(target, linkp) != 0) {}
    }
    closedir(d);
    FILE *f = fopen("/etc/hosts", "w");
    if (f) { fprintf(f, "127.0.0.1 localhost\n"); fclose(f); }
    f = fopen("/etc/resolv.conf", "w");
    if (f) { fprintf(f, "nameserver 1.1.1.1\n"); fclose(f); }

    copy_file("/system/etc/cgroups.json", "/etc/cgroups.json", 0644);
    copy_file("/system/etc/task_profiles.json", "/etc/task_profiles.json", 0644);
    mkdir("/apex", 0755);
    FILE *xml = fopen("/apex/apex-info-list.xml", "w");
    if (xml) fprintf(xml, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<apex-info-list>\n");
    populate_apex("/system/apex", xml);
    populate_apex("/system_ext/apex", xml);
    populate_apex("/vendor/apex", xml);
    if (xml) { fprintf(xml, "</apex-info-list>\n"); fclose(xml); }
    chmod("/apex/apex-info-list.xml", 0644);
    return 0;
}
