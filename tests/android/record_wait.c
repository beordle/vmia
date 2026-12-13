// Hold one wait open long enough for a live reader, then wrap its event shard.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--probe")) {
        struct stat info;
        if (stat("/proc/self/exe", &info)) return 1;
        printf("%d\n", getpid());
        return 0;
    }
    int word = 0;
    struct timespec limit = {.tv_sec = argc == 2 && !strcmp(argv[1], "--supervised") ? 15 : 2};
    puts("waiting");
    fflush(stdout);
    if (syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &limit, NULL, 0) != -1 || errno != ETIMEDOUT) return 1;
    for (int i = 0; i < 3000; ++i)
        if (syscall(SYS_getpid) != getpid()) return 2;
    return 0;
}
