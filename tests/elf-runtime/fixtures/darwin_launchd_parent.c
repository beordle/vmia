#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
    // The boot instance already has its own credentials. Place launchd in a new PID namespace.
    uint64_t request[11] = {[0] = CLONE_NEWPID, [4] = SIGCHLD};
    pid_t init = (pid_t)syscall(SYS_clone3, request, sizeof(request));
    if (init < 0) {
        perror("clone3 for guest PID 1");
        return 1;
    }
    if (!init) {
        if (getpid() != 1 || getppid() != 0 || geteuid() != 0) _exit(2);
        execl("/sbin/launchd", "/sbin/launchd", (char *)NULL);
        perror("guest exec /sbin/launchd");
        _exit(3);
    }
    int status;
    if (waitpid(init, &status, 0) != init) {
        perror("wait for guest PID 1");
        return 4;
    }
    fprintf(stderr, "launchd guest PID 1 wait status %#x\n", status);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 125;
}
