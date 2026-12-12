#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int run(int share_fs) {
    if (chdir("/")) return 1;
    int fd = open("/dev/null", O_RDONLY);
    if (fd < 0) return 1;
    int flags = CLONE_FILES | SIGCHLD | (share_fs ? CLONE_FS : 0);
    int child = (int)syscall(SYS_clone, flags, 0, 0, 0, 0);
    if (child < 0) { perror("clone"); return 2; }
    if (!child) {
        if (close(fd) || chdir("/dev")) _exit(3);
        _exit(0);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) return 4;
    char cwd[128] = {0};
    if (fcntl(fd, F_GETFD) != -1 || errno != EBADF || !getcwd(cwd, sizeof(cwd)) ||
        strcmp(cwd, share_fs ? "/dev" : "/")) {
        fprintf(stderr, "shared clone fd=%d cwd=%s errno=%d\n", fd, cwd, errno);
        return 5;
    }
    return 0;
}

int main(void) {
    int error = run(0);
    if (!error) error = run(1);
    if (!error) puts("process clone shared files and optional fs passed");
    return error;
}
