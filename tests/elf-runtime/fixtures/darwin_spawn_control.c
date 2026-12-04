#include "process.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 4) return 125;
    if (fcntl(9, F_GETFD) < 0) {
        perror("check parent FD 9");
        return 125;
    }
    const int streams[] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    pid_t child;
    int error = worker_spawn(&child, argv[1], argv + 1, -1, -1, -1, streams, 0);
    if (error) {
        fprintf(stderr, "worker_spawn: %s\n", strerror(error));
        return 125;
    }
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno == EINTR) continue;
        perror("wait for native control");
        return 125;
    }
    return worker_exit_status(status);
}
