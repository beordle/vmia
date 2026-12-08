// Guest program for runtime/tools/wine_smoke.sh: what `vmia exec` (runtime/refactor/31-cli.md,
// section 5.1) gives a process it brings into a running instance, for a host where the test has no
// shell in the guest. Built as a static musl x86-64 executable. tests/linux/run.sh checks the
// same with Alpine's shell (exec-named).
//
//   exec pause            wait for a signal: the instance's first process
//   exec self CODE        print "ppid P", "own session" when it leads a session and a process group of
//                         its own, then exit with CODE
//   exec cat              copy standard input to standard output
//   exec where            print "CWD VARIABLE UID:GID": the working directory, $EXEC_TEST, the ids
//   exec kill             end of SIGKILL, which it sends itself
//   exec sleep MS CODE    sleep MS milliseconds, then exit with CODE

#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "pause")) {
        for (;;) pause();
    }
    if (!strcmp(mode, "self") && argc == 3) {
        printf("ppid %d\n", (int)getppid());
        if (getsid(0) == getpid() && getpgid(0) == getpid()) printf("own session\n");
        return atoi(argv[2]);
    }
    if (!strcmp(mode, "cat")) {
        char buffer[4096];
        ssize_t count;
        while ((count = read(0, buffer, sizeof(buffer))) > 0)
            if (write(1, buffer, (size_t)count) != count) return 1;
        return count < 0;
    }
    if (!strcmp(mode, "where")) {
        char cwd[4096];
        const char *variable = getenv("EXEC_TEST");
        printf("%s %s %d:%d\n", getcwd(cwd, sizeof(cwd)) ? cwd : "?", variable ? variable : "-", (int)getuid(),
               (int)getgid());
        return 0;
    }
    if (!strcmp(mode, "kill")) {
        fflush(stdout);
        kill(getpid(), SIGKILL);
        return 1;
    }
    if (!strcmp(mode, "sleep") && argc == 4) {
        long ms = atol(argv[2]);
        struct timespec time = {ms / 1000, (ms % 1000) * 1000000L};
        nanosleep(&time, NULL);
        return atoi(argv[3]);
    }
    fprintf(stderr, "usage: exec pause | self CODE | cat | where | kill | sleep MS CODE\n");
    return 2;
}
