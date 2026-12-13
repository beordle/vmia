// Hold one wait open long enough for a live reader, then wrap its event shard.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <signal.h>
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
    if (argc == 2 && !strcmp(argv[1], "--exit-137")) return 137;
    if (argc == 2 && !strcmp(argv[1], "--self-kill")) {
        kill(getpid(), SIGKILL);
        return 1;
    }
    int word = 0;
    struct timespec limit = {.tv_sec = 2};
    puts("waiting");
    fflush(stdout);
    if (argc == 2 && !strcmp(argv[1], "--supervised")) {
        // Hold the guest until supervisor loss. EOF also lets a failed
        // test release the fixture without a second signal.
        char byte;
        return read(STDIN_FILENO, &byte, 1) != 0;
    }
    if (syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &limit, NULL, 0) != -1 || errno != ETIMEDOUT) return 1;
    for (int i = 0; i < 3000; ++i)
        if (syscall(SYS_getpid) != getpid()) return 2;
    return 0;
}
