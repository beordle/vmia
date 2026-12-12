// Racing the signal relay with another vCPU detaching a thread must not
// leave the rest of a killed thread group parked in the guest.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int ready[2], word;

static void *park(void *arg) {
    (void)arg;
    assert(write(ready[1], ".", 1) == 1);
    for (;;) syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
    return NULL;
}

int main(void) {
    enum { THREADS = 12 };
    for (int round = 0; round < 8; ++round) {
        assert(pipe(ready) == 0);
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            close(ready[0]);
            pthread_t thread;
            for (int i = 1; i < THREADS; ++i) assert(pthread_create(&thread, NULL, park, NULL) == 0);
            park(NULL);
            _exit(1);
        }
        close(ready[1]);
        char c;
        for (int i = 0; i < THREADS; ++i) assert(read(ready[0], &c, 1) == 1);
        close(ready[0]);
        assert(kill(pid, SIGKILL) == 0);
        int status;
        pid_t done;
        for (int i = 0; ; ++i) {
            done = waitpid(pid, &status, WNOHANG);
            if (done == pid) break;
            assert(i < 500 && (done == 0 || errno == EINTR));
            usleep(10000);
        }
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    }
    puts("HV killed and reaped all parked thread groups");
}
