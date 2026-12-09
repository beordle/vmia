// Whether a worker the supervisor spawns (host/darwin/process.c, worker_spawn) inherits a descriptor
// it was not given: runs CONTROL ARG... as worker_spawn runs a worker, while this process holds
// descriptor 9 open. A worker gets no arguments but its name, so a script it runs gives CONTROL its
// own. Exits with CONTROL's status.
#include "process.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 4) return 125;
    if (fcntl(9, F_GETFD) < 0) {
        perror("check parent FD 9");
        return 125;
    }
    char script[] = "/private/tmp/vmia-spawn-control.XXXXXX";
    int fd = mkstemp(script);
    if (fd < 0) {
        perror("make the control script");
        return 125;
    }
    FILE *file = fdopen(fd, "w");
    int failed = !file || fprintf(file, "#!/bin/sh\nexec '%s' '%s' '%s'\n", argv[1], argv[2], argv[3]) < 0 ||
                 fclose(file) || chmod(script, 0700);
    if (failed) {
        perror("write the control script");
        unlink(script);
        return 125;
    }
    const int streams[] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    pid_t child;
    int error = worker_spawn(&child, script, -1, -1, -1, -1, -1, streams);
    if (error) {
        fprintf(stderr, "worker_spawn: %s\n", strerror(error));
        unlink(script);
        return 125;
    }
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno == EINTR) continue;
        perror("wait for native control");
        unlink(script);
        return 125;
    }
    unlink(script);
    return worker_exit_status(status);
}
