#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: ", __LINE__); perror(#expr); return 1; } } while (0)

int main(void) {
    struct stat source, bound;
    const char *first = "/dev/bind-first";
    const char *second = "/dev/bind-second";
    CHECK(!mkdir(first, 0755) && !mkdir(second, 0755));
    CHECK(!mount("/bind-input/package", first, NULL, MS_BIND, NULL));
    CHECK(!stat("/bind-input/package/sub/file", &source));
    CHECK(!stat("/dev/bind-first/sub/file", &bound));
    CHECK(source.st_ino == bound.st_ino && source.st_dev == bound.st_dev);
    CHECK(!mount("/dev/bind-first/sub", second, NULL, MS_BIND, NULL));
    CHECK(!stat("/dev/bind-second/file", &bound) && source.st_ino == bound.st_ino);
    CHECK(!umount(second));

    int dir = open("/dev/bind-first/sub", O_PATH | O_DIRECTORY);
    CHECK(dir >= 0 && !fchdir(dir));
    char text[128];
    CHECK(getcwd(text, sizeof(text)) && !strcmp(text, "/dev/bind-first/sub"));
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", dir);
    ssize_t n = readlink(path, text, sizeof(text) - 1);
    CHECK(n > 0);
    text[n] = 0;
    CHECK(!strcmp(text, "/dev/bind-first/sub"));
    CHECK(!access("../../null", F_OK) && !chdir("/"));
    CHECK(umount(first) == -1 && errno == EBUSY);
    CHECK(!umount2(first, MNT_DETACH));
    CHECK(access("/dev/bind-first/sub", F_OK) == -1 && errno == ENOENT);
    CHECK(!fstatat(dir, "file", &bound, 0) && source.st_ino == bound.st_ino);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(fstatat(dir, "file", &bound, 0) || source.st_ino != bound.st_ino);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    puts("bind directory aliases and detached dirfd passed");
    return 0;
}
