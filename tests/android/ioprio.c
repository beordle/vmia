// ioprio_set and ioprio_get as Linux's block/ioprio.c: the I/O priority is a thread's, a new thread
// and a fork child take their creator's; IOPRIO_WHO_PROCESS reads it as it was set (0, the class
// NONE, when it never was), IOPRIO_WHO_PGRP and IOPRIO_WHO_USER read what each thread they name
// has in effect (NONE is the best-effort class at the level its nice value gives, (nice + 20) / 5)
// and take the best of them, the real-time class needs CAP_SYS_NICE or CAP_SYS_ADMIN, and another
// user's thread is EPERM. Android's libcutils (set_sched_policy, android_set_ioprio) and
// ActivityManager use them. Prints PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(cond)                                                                                         \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #cond, errno);                            \
            exit(1);                                                                                        \
        }                                                                                                   \
    } while (0)

enum { WHO_PROCESS = 1, WHO_PGRP = 2, WHO_USER = 3 };
enum { CLASS_NONE = 0, CLASS_RT = 1, CLASS_BE = 2, CLASS_IDLE = 3 };
#define VALUE(class, data) (((class) << 13) | (data))

static long set(int which, int who, int value) { return syscall(SYS_ioprio_set, which, who, value); }
static long get(int which, int who) { return syscall(SYS_ioprio_get, which, who); }

static int thread_value = -1;
static void *thread_main(void *unused) {
    (void)unused;
    thread_value = (int)get(WHO_PROCESS, 0);
    return NULL;
}

int main(void) {
    // Unset: NONE as it was set, best effort at the level of nice 0 in effect.
    CHECK(get(WHO_PROCESS, 0) == VALUE(CLASS_NONE, 0));
    CHECK(get(WHO_PROCESS, getpid()) == VALUE(CLASS_NONE, 0));
    // A group of this test's own (a session leader, as vmia's first process is, has one already).
    CHECK(setpgid(0, 0) == 0 || (errno == EPERM && getpgrp() == getpid()));
    CHECK(get(WHO_PGRP, 0) == VALUE(CLASS_BE, 4));
    errno = 0;
    CHECK(get(7, 0) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(get(WHO_PROCESS, 0x3fffffff) == -1 && errno == ESRCH);

    // Checked values.
    errno = 0;
    CHECK(set(WHO_PROCESS, 0, VALUE(CLASS_NONE, 1)) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(set(WHO_PROCESS, 0, VALUE(7, 0)) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(set(9, 0, VALUE(CLASS_BE, 0)) == -1 && errno == EINVAL);
    CHECK(set(WHO_PROCESS, 0, VALUE(CLASS_IDLE, 0)) == 0);
    CHECK(get(WHO_PROCESS, 0) == VALUE(CLASS_IDLE, 0));
    CHECK(set(WHO_PROCESS, 0, VALUE(CLASS_BE, 6)) == 0);
    CHECK(get(WHO_PROCESS, 0) == VALUE(CLASS_BE, 6));

    // A thread's own: a new thread starts with its creator's, and its change is not the process's.
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, thread_main, NULL) == 0 && pthread_join(thread, NULL) == 0);
    CHECK(thread_value == VALUE(CLASS_BE, 6));

    // A fork child starts with its parent's; the group and the user take the best.
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (get(WHO_PROCESS, 0) != VALUE(CLASS_BE, 6)) _exit(2);
        if (set(WHO_PROCESS, 0, VALUE(CLASS_BE, 2))) _exit(3);
        pause();
        _exit(0);
    }
    for (int i = 0; i < 200 && get(WHO_PROCESS, child) != VALUE(CLASS_BE, 2); ++i) usleep(10000);
    CHECK(get(WHO_PROCESS, child) == VALUE(CLASS_BE, 2));
    CHECK(get(WHO_PGRP, 0) == VALUE(CLASS_BE, 2));
    CHECK(get(WHO_PGRP, getpgrp()) == VALUE(CLASS_BE, 2));
    CHECK(set(WHO_PGRP, 0, VALUE(CLASS_BE, 5)) == 0);
    CHECK(get(WHO_PROCESS, child) == VALUE(CLASS_BE, 5));
    CHECK(get(WHO_PROCESS, 0) == VALUE(CLASS_BE, 5));
    kill(child, SIGKILL);
    CHECK(waitpid(child, NULL, 0) == child);

    // A nice value moves the level in effect of a thread that set no class.
    int status;
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (setpgid(0, 0)) _exit(2);
        if (set(WHO_PROCESS, 0, VALUE(CLASS_NONE, 0))) _exit(3);
        if (get(WHO_PROCESS, 0) != VALUE(CLASS_NONE, 0)) _exit(4);
        if (get(WHO_PGRP, 0) != VALUE(CLASS_BE, 4)) _exit(5);
        if (setpriority(PRIO_PROCESS, 0, 10)) _exit(6);
        if (get(WHO_PGRP, 0) != VALUE(CLASS_BE, 6)) _exit(7);
        if (get(WHO_PROCESS, 0) != VALUE(CLASS_NONE, 0)) _exit(8);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Privileges: real time takes CAP_SYS_NICE; another user's thread is EPERM.
    if (geteuid() == 0) {
        CHECK(set(WHO_PROCESS, 0, VALUE(CLASS_RT, 3)) == 0);
        CHECK(get(WHO_PROCESS, 0) == VALUE(CLASS_RT, 3));
        CHECK(get(WHO_USER, 0) == VALUE(CLASS_RT, 3));
        pid_t root_child = fork();
        CHECK(root_child >= 0);
        if (!root_child) {
            pause();
            _exit(0);
        }
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            if (setgid(65534) || setuid(65534)) _exit(2);
            errno = 0;
            if (set(WHO_PROCESS, 0, VALUE(CLASS_RT, 0)) != -1 || errno != EPERM) _exit(3);
            errno = 0;
            if (set(WHO_PROCESS, root_child, VALUE(CLASS_BE, 0)) != -1 || errno != EPERM) _exit(4);
            if (set(WHO_PROCESS, 0, VALUE(CLASS_IDLE, 0))) _exit(5);
            _exit(0);
        }
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        errno = 0;
        CHECK(get(WHO_USER, 0x7ffffff0) == -1 && errno == ESRCH);
        kill(root_child, SIGKILL);
        CHECK(waitpid(root_child, NULL, 0) == root_child);
    } else {
        errno = 0;
        CHECK(set(WHO_PROCESS, 0, VALUE(CLASS_RT, 0)) == -1 && errno == EPERM);
    }
    printf("PASSED\n");
    return 0;
}
