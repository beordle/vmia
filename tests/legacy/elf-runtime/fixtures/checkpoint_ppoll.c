#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int expires = argc == 2 && !strcmp(argv[1], "expire");
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
    struct timespec timeout = {.tv_sec = 3};
    puts("timed poll ready");
    fflush(stdout);
    long result = syscall(SYS_ppoll, &input, 1, &timeout, NULL, 8);
    if (result < 0) {
        perror("ppoll");
        return 2;
    }
    if (expires) {
        if (result || input.revents || timeout.tv_sec || timeout.tv_nsec) return 3;
        puts("timed poll expired");
        return 0;
    }
    char byte;
    if (result != 1 || !(input.revents & POLLIN) || read(STDIN_FILENO, &byte, 1) != 1 || byte != 'X') return 4;
    puts("timed poll received input");
    return 0;
}
