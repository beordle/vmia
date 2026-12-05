// Exercise the process timer separately from timerfd and from the sleep syscall.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t alarms;
static volatile sig_atomic_t signal_code;

static void handle_alarm(int signal, siginfo_t *info, void *context) {
    (void)signal;
    (void)context;
    ++alarms;
    signal_code = info->si_code;
}

static int disarmed(const struct itimerval *timer) {
    return timer->it_value.tv_sec == 0 && timer->it_value.tv_usec == 0 &&
           timer->it_interval.tv_sec == 0 && timer->it_interval.tv_usec == 0;
}

static int check_ownership(void) {
    struct itimerval disabled, before, active = {.it_value = {.tv_sec = 10}};
    if (setitimer(ITIMER_REAL, &active, &disabled) || !disarmed(&disabled)) return 1;

    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        struct itimerval timer;
        _exit(getitimer(ITIMER_REAL, &timer) || !disarmed(&timer));
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) return 1;

    struct itimerval invalid = {.it_value = {.tv_usec = 1000000}};
    if (setitimer(ITIMER_REAL, &invalid, NULL) != -1 || errno != EINVAL) return 1;
    if (syscall(SYS_setitimer, ITIMER_REAL, NULL, &before) || disarmed(&before)) return 1;
    if (getitimer(ITIMER_REAL, &disabled) || !disarmed(&disabled)) return 1;
    return 0;
}

static int check_alarm(void) {
    struct sigaction action = {.sa_sigaction = handle_alarm, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL)) return 1;
    struct itimerval timer = {.it_value = {.tv_usec = 50000}};
    if (setitimer(ITIMER_REAL, &timer, NULL)) return 1;

    struct timespec delay = {.tv_sec = 2};
    if (nanosleep(&delay, &delay) != -1 || errno != EINTR || alarms != 1 || signal_code != SI_KERNEL) return 1;
    if (getitimer(ITIMER_REAL, &timer) || !disarmed(&timer)) return 1;
    return 0;
}

int main(void) {
    if (check_ownership()) {
        fprintf(stderr, "ITIMER_REAL create, fork, validation or disarm failed\n");
        return 1;
    }
    if (check_alarm()) {
        fprintf(stderr, "ITIMER_REAL did not interrupt sleep with a kernel SIGALRM\n");
        return 1;
    }
    puts("ITIMER_REAL belongs to the process and interrupts sleep with SIGALRM");
    return 0;
}
