// The nice value is a thread's (Linux's task_struct): setpriority(PRIO_PROCESS, tid) changes that
// thread alone, a new thread starts with its creator's, and getpriority(PRIO_PROCESS, 0) is the
// caller's. Android's HandlerThread sets its own thread's priority so, and system_server ends
// when it cannot (Process.setThreadPriority: "Given thread does not exist").
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

static int failures;
static void check(const char *what, long got, long want) {
    if (got == want) return;
    printf("FAIL %s: %ld, expected %ld\n", what, got, want);
    ++failures;
}

// The raw call: 20 - nice, which libc's getpriority undoes.
static long nice_of(pid_t tid) { return 20 - syscall(SYS_getpriority, PRIO_PROCESS, tid); }

static pid_t main_tid;
static void *inner(void *unused) {
    (void)unused;
    check("inherited from the creating thread", nice_of(0), 6);
    return NULL;
}
static void *outer(void *unused) {
    (void)unused;
    pid_t self = (pid_t)syscall(SYS_gettid);
    check("setpriority of the thread's tid", setpriority(PRIO_PROCESS, (id_t)self, 6), 0);
    check("the thread's own", nice_of(0), 6);
    check("the thread's, by tid", nice_of(self), 6);
    check("the main thread's, unchanged", nice_of(main_tid), 2);
    pthread_t thread;
    pthread_create(&thread, NULL, inner, NULL);
    pthread_join(thread, NULL);
    return NULL;
}

int main(void) {
    main_tid = getpid();
    check("setpriority of the caller", setpriority(PRIO_PROCESS, 0, 2), 0);
    pthread_t thread;
    pthread_create(&thread, NULL, outer, NULL);
    pthread_join(thread, NULL);
    check("the main thread's after", nice_of(0), 2);
    errno = 0;
    check("no such thread", setpriority(PRIO_PROCESS, 0x3fffffff, 1) == -1 && errno == ESRCH, 1);
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures != 0;
}
