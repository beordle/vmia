// execve(2) of a file in no format this system runs (another system's program): ENOEXEC, and the
// caller goes on.
//
//   exec_format FILE    0 when execve of FILE is ENOEXEC
//   exec_format pause   waits for a signal

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "pause")) return pause();
    char *const args[] = {argv[1], NULL}, *const env[] = {NULL};
    execve(argv[1], args, env);
    if (errno != ENOEXEC) perror("execve");
    return errno != ENOEXEC;
}
