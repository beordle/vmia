// What the ReDroid scripts start in place of init (tests/android/run_redroid_*.sh): a tmpfs on
// /data, as the image expects a data partition, then init.
//
//   launch-tmpfs-init [--kmsg FILE] INIT [ARG...]
//
// --kmsg: a child copies /dev/kmsg, from its first record on, to FILE until the instance ends, so
// that what init logs survives an instance that ends early (a reboot it asks for).
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

static void copy_kmsg(const char *path) {
    int in = open("/dev/kmsg", O_RDONLY | O_CLOEXEC);
    int out = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    if (in < 0 || out < 0) {
        perror("kmsg");
        _exit(1);
    }
    char record[8192];
    for (;;) {
        ssize_t got = read(in, record, sizeof(record));
        if (got < 0) continue; // EPIPE: records were overwritten before this read
        if (got == 0 || write(out, record, (size_t)got) != got) _exit(0);
    }
}

int main(int argc, char **argv) {
    int first = 1;
    if (argc > 3 && !strcmp(argv[1], "--kmsg")) {
        pid_t child = fork();
        if (child < 0) {
            perror("fork");
            return 1;
        }
        if (child == 0) copy_kmsg(argv[2]);
        first = 3;
    }
    if (argc <= first) return 2;
    if (mount("tmpfs", "/data", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0771,uid=1000,gid=1000")) {
        perror("mount /data");
        return 1;
    }
    execv(argv[first], argv + first);
    perror(argv[first]);
    return 1;
}
