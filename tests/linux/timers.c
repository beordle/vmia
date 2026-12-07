// The process's real interval timer and its CPU times as Linux reports them: alarm(2) (its rounding
// of what is left, and its SIGALRM interrupting a loop that makes no system call), setitimer and
// getitimer with an interval, times(2) and getrusage(2). Every line is the same natively and under
// a worker: tests/linux/run.sh and runtime/tools/wine_smoke.sh compare them.

#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t fired;
static void on_alarm(int signal) { (void)signal, ++fired; }

// CPU time spent in a loop that makes no system call, until `fired` reaches `count`.
static void spin_until(int count) {
    while (fired < count) {}
}

int main(void) {
    signal(SIGALRM, on_alarm);
    // What alarm returns of the alarm it replaces: whole seconds, half and more rounded up, at
    // least 1 while one was set.
    printf("alarm 5: %u\n", alarm(5));
    printf("alarm 3: %u\n", alarm(3));
    printf("alarm 0: %u\n", alarm(0));
    struct itimerval short_one = {.it_value = {0, 300000}};
    setitimer(ITIMER_REAL, &short_one, NULL);
    printf("alarm after 0.3 s: %u\n", alarm(0));
    short_one.it_value.tv_usec = 600000;
    setitimer(ITIMER_REAL, &short_one, NULL);
    printf("alarm after 0.6 s: %u\n", alarm(0));
    // getitimer reads the interval back, and a value no larger than was set.
    struct itimerval every = {.it_interval = {0, 50000}, .it_value = {0, 50000}}, read_back;
    setitimer(ITIMER_REAL, &every, NULL);
    getitimer(ITIMER_REAL, &read_back);
    printf("getitimer interval %ld.%06ld, value in range %d\n", (long)read_back.it_interval.tv_sec,
           (long)read_back.it_interval.tv_usec,
           read_back.it_value.tv_sec == 0 && read_back.it_value.tv_usec > 0 && read_back.it_value.tv_usec <= 50000);
    // The interval timer and an alarm interrupt a loop with no system call.
    spin_until(4);
    setitimer(ITIMER_REAL, &(struct itimerval){0}, NULL);
    printf("interval fired %d\n", (int)fired);
    fired = 0;
    alarm(1);
    spin_until(1);
    printf("alarm fired\n");
    // times: the CPU the loops took, and a clock that goes on.
    struct tms first, second;
    clock_t before = times(&first);
    struct timespec pause = {0, 30000000};
    nanosleep(&pause, NULL);
    clock_t after = times(&second);
    printf("times user > 0 %d, clock goes on %d, children 0 %d\n", first.tms_utime > 0, after > before,
           first.tms_cutime == 0 && first.tms_cstime == 0);
    printf("times without a buffer %d\n", times(NULL) >= after);
    // getrusage: the same CPU, the thread's no more than the process's, and Linux's errors.
    struct rusage self, thread, children;
    printf("getrusage self %d thread %d children %d bad %d\n", getrusage(RUSAGE_SELF, &self),
           getrusage(RUSAGE_THREAD, &thread), getrusage(RUSAGE_CHILDREN, &children),
           getrusage(5, &self) == -1 && errno == EINVAL);
    printf("getrusage user > 0 %d, thread within %d\n", self.ru_utime.tv_sec > 0 || self.ru_utime.tv_usec > 0,
           thread.ru_utime.tv_sec <= self.ru_utime.tv_sec);
    return 0;
}
