// An execve between AArch64 and AArch32 in one process (refactor/58-aarch32.md, section 5.2): built
// for both, with the other's path as argv[1], it forks and runs it there, then becomes it itself.
// The program a process execs calls the kernel by its own ABI from its first call: a structure the
// kernel converts (writev's iovec, stat64) and the auxiliary vector are the new program's.
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int leaf(const char *self) {
    struct stat st;
    if (stat(self, &st) || st.st_size <= 0) return 2;
    const char *platform = (const char *)getauxval(AT_PLATFORM);
    char line[128];
    int n = snprintf(line, sizeof line, "leaf %s %s pointer bytes %zu\n",
#if defined(__aarch64__)
                     "aarch64", platform ? platform : "-",
#else
                     "aarch32", platform ? platform : "-",
#endif
                     sizeof(void *));
    struct iovec iov[2] = {{line, (size_t)n / 2}, {line + n / 2, (size_t)n - (size_t)n / 2}};
    return writev(1, iov, 2) == n ? 0 : 3;
}

int main(int argc, char **argv) {
    if (argc < 2) return leaf(argv[0]);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        execl(argv[1], argv[1], (char *)0);
        _exit(127);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return 4;
    printf("child status %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    fflush(stdout);
    execl(argv[1], argv[1], (char *)0);
    return 5;
}
