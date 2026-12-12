#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { TEST_FD = 60 };
static char *program_path;

static int child_main(void *unused) {
    (void)unused;
    char *const args[] = {program_path, "child", NULL};
    execv(args[0], args);
    _exit(99);
}

int main(int argc, char **argv) {
    if (argc == 2) return fcntl(TEST_FD, F_GETFD) == -1 && errno == EBADF ? 0 : 2;
    program_path = argv[0];
    int source = open("/dev/null", O_RDONLY);
    if (source < 0 || dup2(source, TEST_FD) != TEST_FD || close(source) < 0 ||
        fcntl(TEST_FD, F_SETFD, FD_CLOEXEC) < 0) return 3;
    void *stack = aligned_alloc(16, 65536);
    if (!stack) return 4;
    int child = clone(child_main, (char *)stack + 65536,
                      CLONE_VM | CLONE_VFORK | CLONE_FILES | SIGCHLD, NULL);
    if (child < 0) { perror("clone"); return 5; }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        fcntl(TEST_FD, F_GETFD) != FD_CLOEXEC) {
        fprintf(stderr, "vfork child=%d status=%d fd=%d errno=%d\n",
                child, status, fcntl(TEST_FD, F_GETFD), errno);
        return 6;
    }
    free(stack);
    close(TEST_FD);
    puts("vfork CLONE_FILES exec separation passed");
    return 0;
}
