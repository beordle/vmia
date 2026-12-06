#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { SPIN_US = 220000, MIN_CPU_US = 200000, DESCENDANT_SPIN_US = 850000 };

static int64_t thread_cpu_us(void) {
    struct timespec time;
    assert(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) == 0);
    return (int64_t)time.tv_sec * 1000000 + time.tv_nsec / 1000;
}

static int64_t usage_cpu_us(struct rusage usage) {
    assert(usage.ru_utime.tv_sec >= 0 && usage.ru_stime.tv_sec >= 0);
    assert(usage.ru_utime.tv_usec >= 0 && usage.ru_utime.tv_usec < 1000000);
    assert(usage.ru_stime.tv_usec >= 0 && usage.ru_stime.tv_usec < 1000000);
    return (int64_t)(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000 +
           usage.ru_utime.tv_usec + usage.ru_stime.tv_usec;
}

static pid_t start_child(int code, int spin_us, int *release) {
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(gate[1]) == 0);
        char byte;
        ssize_t count;
        do { count = read(gate[0], &byte, 1); } while (count < 0 && errno == EINTR);
        assert(count == 0);
        int64_t start = thread_cpu_us();
        while (thread_cpu_us() - start < spin_us) {}
        _exit(code);
    }
    assert(close(gate[0]) == 0);
    *release = gate[1];
    return child;
}

static int64_t waitid_cpu_us(pid_t child, int flags, int code) {
    siginfo_t info = {0};
    struct rusage usage = {0};
    assert(syscall(SYS_waitid, P_PID, child, &info, WEXITED | flags, &usage) == 0);
    assert(info.si_pid == child && info.si_signo == SIGCHLD && info.si_code == CLD_EXITED && info.si_status == code);
    int64_t cpu_us = usage_cpu_us(usage);
    if (cpu_us < MIN_CPU_US) fprintf(stderr, "waitid flags %#x reported %lld us\n", flags, (long long)cpu_us);
    assert(cpu_us >= MIN_CPU_US);
    return cpu_us;
}

static void check_wait_rusage(void) {
    int release;
    pid_t child = start_child(21, SPIN_US, &release);
    siginfo_t info;
    struct rusage untouched, usage;
    memset(&info, 0x7b, sizeof(info));
    memset(&untouched, 0x7b, sizeof(untouched));
    memcpy(&usage, &untouched, sizeof(usage));
    assert(syscall(SYS_waitid, P_PID, child, &info, WEXITED | WNOHANG, &usage) == 0);
    assert(info.si_signo == 0 && info.si_pid == 0 && memcmp(&usage, &untouched, sizeof(usage)) == 0);
    assert(close(release) == 0);
    int64_t peek = waitid_cpu_us(child, WNOWAIT, 21);
    assert(waitid_cpu_us(child, WNOWAIT, 21) == peek);
    waitid_cpu_us(child, 0, 21);
    assert(waitpid(child, NULL, WNOHANG) == -1 && errno == ECHILD);

    child = start_child(27, SPIN_US, &release);
    assert(close(release) == 0);
    int status;
    assert(wait4(child, &status, 0, &usage) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 27);
    int64_t cpu_us = usage_cpu_us(usage);
    if (cpu_us < MIN_CPU_US) fprintf(stderr, "wait4 reported %lld us\n", (long long)cpu_us);
    assert(cpu_us >= MIN_CPU_US);
    puts("wait4 and waitid preserve child CPU time and leave rusage untouched without an event");
}

static int64_t children_cpu_us(void) {
    struct rusage usage;
    assert(getrusage(RUSAGE_CHILDREN, &usage) == 0);
    return usage_cpu_us(usage);
}

static void check_auto_reap(void (*handler)(int), int flags, int spin_us) {
    struct sigaction action = {.sa_handler = handler, .sa_flags = flags}, previous;
    assert(sigaction(SIGCHLD, &action, &previous) == 0);
    int64_t before = children_cpu_us();
    int release;
    pid_t child = start_child(32, spin_us, &release);
    assert(close(release) == 0);
    assert(waitpid(child, NULL, 0) == -1 && errno == ECHILD);
    assert(children_cpu_us() == before);
    assert(sigaction(SIGCHLD, &previous, NULL) == 0);
}

static void empty_handler(int signal) { (void)signal; }

static void check_descendants(int ignored) {
    int64_t before = children_cpu_us();
    int metrics[2];
    assert(pipe(metrics) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(metrics[0]) == 0);
        if (ignored) check_auto_reap(SIG_IGN, 0, DESCENDANT_SPIN_US);
        else {
            int release;
            pid_t leaf = start_child(17, DESCENDANT_SPIN_US, &release);
            assert(close(release) == 0);
            assert(waitpid(leaf, NULL, 0) == leaf);
            assert(children_cpu_us() >= MIN_CPU_US);
        }
        struct rusage self;
        assert(getrusage(RUSAGE_SELF, &self) == 0);
        int64_t times[2] = {usage_cpu_us(self), children_cpu_us()};
        assert(write(metrics[1], times, sizeof(times)) == sizeof(times));
        _exit(23);
    }
    assert(close(metrics[1]) == 0);
    int64_t times[2];
    assert(read(metrics[0], times, sizeof(times)) == sizeof(times));
    assert(close(metrics[0]) == 0);
    struct rusage usage;
    int status;
    assert(wait4(child, &status, 0, &usage) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 23);
    int64_t delta = children_cpu_us() - before;
    int64_t waited = usage_cpu_us(usage);
    assert(delta >= waited - 2 && delta <= waited + 2);
    assert(ignored ? times[1] == 0 : times[1] >= DESCENDANT_SPIN_US - 20000);
    // Exiting takes additional CPU, including shutting down the host worker. Keep the
    // allowance below the descendant's measured CPU time so a double charge still fails.
    int64_t sampled = times[0] + times[1];
    if (waited + 50000 < sampled || waited > sampled + 300000)
        fprintf(stderr, "wait4 reported %lld us for sample %lld us and descendants %lld us\n",
                (long long)waited, (long long)times[0], (long long)times[1]);
    assert(waited + 50000 >= sampled && waited <= sampled + 300000);
}

static void check_children_rusage(void) {
    int64_t before = children_cpu_us();
    int release;
    pid_t child = start_child(21, SPIN_US, &release);
    assert(close(release) == 0);
    int64_t peek = waitid_cpu_us(child, WNOWAIT, 21);
    assert(children_cpu_us() == before);
    int64_t waited = waitid_cpu_us(child, 0, 21);
    int64_t charged = children_cpu_us();
    assert(peek >= MIN_CPU_US && charged > before);
    assert(charged - before >= waited - 2 && charged - before <= waited + 2);
    assert(waitpid(child, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(children_cpu_us() == charged);
    check_auto_reap(SIG_IGN, 0, SPIN_US);
    check_auto_reap(empty_handler, SA_NOCLDWAIT, SPIN_US);
    check_descendants(0);
    check_descendants(1);
    puts("RUSAGE_CHILDREN counts only consumed exits, with descendants credited once");
}

int main(int argc, char **argv) {
    if (argc == 1) check_wait_rusage();
    else {
        assert(argc == 2 && strcmp(argv[1], "children") == 0);
        check_children_rusage();
    }
    return 0;
}
