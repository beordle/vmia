#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int ready[2], release[2];

typedef struct {
    pid_t child, thread;
} Child;

static void *create_child(void *unused) {
    (void)unused;
    pid_t parent = getpid();
    pid_t child = fork();
    assert(child >= 0);
    if (!child) _exit(getppid() == parent ? 37 : 99);
    Child created = {.child = child, .thread = (pid_t)syscall(SYS_gettid)};
    assert(write(ready[1], &created, sizeof(created)) == sizeof(created));
    char command;
    assert(read(release[0], &command, 1) == 1);
    siginfo_t info = {0};
    assert(waitid(P_ALL, 0, &info, WEXITED | WNOWAIT | __WNOTHREAD) == 0);
    assert(info.si_pid == child && info.si_code == CLD_EXITED && info.si_status == 37);
    return NULL;
}

int main(void) {
    assert(pipe(ready) == 0 && pipe(release) == 0);
    pthread_t creator;
    assert(pthread_create(&creator, NULL, create_child, NULL) == 0);
    Child created;
    assert(read(ready[0], &created, sizeof(created)) == sizeof(created));
    pid_t child = created.child;
    int status;
    assert(waitpid(child, &status, __WNOTHREAD | WNOHANG) == -1 && errno == ECHILD);
    siginfo_t info = {0};
    assert(waitid(P_PID, (id_t)child, &info, WEXITED | WNOHANG | __WNOTHREAD) == -1 && errno == ECHILD);
    assert(waitid(P_PID, (id_t)child, &info, WEXITED | WNOWAIT) == 0);
    assert(info.si_pid == child && info.si_code == CLD_EXITED && info.si_status == 37);
    assert(write(release[1], "r", 1) == 1);
    assert(pthread_join(creator, NULL) == 0);
    // Linux can clear the joining thread's futex before it reparents children.
    const struct timespec interval = {.tv_nsec = 1000000};
    int alive;
    for (unsigned attempt = 0; attempt < 2000; ++attempt) {
        alive = (int)syscall(SYS_tgkill, getpid(), created.thread, 0);
        if (alive < 0) break;
        nanosleep(&interval, NULL);
    }
    assert(alive == -1 && errno == ESRCH);
    // The first thread now owns the unreaped child.
    assert(waitpid(-1, &status, __WNOTHREAD) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 37);
    puts("wait ownership follows the creating thread and moves to its surviving sibling");
    return 0;
}
