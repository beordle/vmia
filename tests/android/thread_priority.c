// The nice value is a thread's (Linux's task_struct): setpriority(PRIO_PROCESS, tid) changes that
// thread alone, a new thread starts with its creator's, and getpriority(PRIO_PROCESS, 0) is the
// caller's. Android's HandlerThread sets its own thread's priority so, and system_server ends
// when it cannot (Process.setThreadPriority: "Given thread does not exist"). Without
// CAP_SYS_NICE a thread may still lower its nice value as far as RLIMIT_NICE allows (20 - nice <=
// the limit, kernel/sched/core.c can_nice): Android's init sets it to 40 for all, and an app's
// QueuedWork thread takes THREAD_PRIORITY_FOREGROUND (-2) so.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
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

// RLIMIT_NICE, in a child that gives up root (and with it CAP_SYS_NICE).
static void check_nice_limit(void) {
    if (geteuid() != 0) {
        printf("SKIPPED nice-limit: needs root to give it up\n");
        return;
    }
    pid_t child = fork();
    if (child == 0) {
        struct rlimit limit = {30, 30};
        if (setrlimit(RLIMIT_NICE, &limit) != 0) _exit(77); // raising the hard limit takes CAP_SYS_RESOURCE
        int bad = setresuid(65534, 65534, 65534) != 0;
        if (!bad && setpriority(PRIO_PROCESS, 0, -5) != 0) bad |= 2; // 20 - -5 = 25 <= 30
        errno = 0;
        if (!bad && (setpriority(PRIO_PROCESS, 0, -11) != -1 || errno != EACCES)) bad |= 4; // 31 > 30
        if (!bad && nice_of(0) != -5) bad |= 8;
        _exit(bad);
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
        printf("SKIPPED nice-limit: no CAP_SYS_RESOURCE to raise RLIMIT_NICE\n");
        return;
    }
    check("RLIMIT_NICE without CAP_SYS_NICE (bits of what failed)", WIFEXITED(status) ? WEXITSTATUS(status) : 100, 0);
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
    check_nice_limit();
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures != 0;
}
