// The vDSO's clocks (core/task/vdso.h): clock_gettime, gettimeofday, time and clock_getres answered
// from the time data page agree with the system calls, never step back, and fall back for what
// the page does not serve. With the argument "fast", also that they did not make a system call:
// a call through the vDSO costs well under one through the kernel.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void report(const char *name, int ok, const char *detail) {
    printf("%s %s%s%s\n", ok ? "ok" : "FAIL", name, ok ? "" : ": ", ok ? "" : detail);
    if (!ok) ++failures;
}

static int64_t ns(struct timespec t) { return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

static struct timespec kernel_time(clockid_t clock) {
    struct timespec t = {0, 0};
    syscall(SYS_clock_gettime, clock, &t);
    return t;
}

// The vDSO's reading of `clock` between two of the kernel's readings of `reference`: not before
// the first by more than `behind` ns, nor after the second by more than `ahead`.
static void check_between(const char *name, clockid_t clock, clockid_t reference, int64_t behind, int64_t ahead) {
    int ok = 1;
    char detail[160] = "";
    for (int i = 0; i < 200 && ok; ++i) {
        struct timespec v;
        int64_t first = ns(kernel_time(reference));
        int result = clock_gettime(clock, &v);
        int64_t second = ns(kernel_time(reference));
        if (result || v.tv_nsec < 0 || v.tv_nsec >= 1000000000 || ns(v) < first - behind || ns(v) > second + ahead) {
            snprintf(detail, sizeof(detail), "kernel %lld, vDSO %lld (%d), kernel %lld", (long long)first,
                     (long long)ns(v), result, (long long)second);
            ok = 0;
        }
        if (i % 50 == 49) usleep(2000);
    }
    report(name, ok, detail);
}

static void check_order(const char *name, clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    int64_t previous = ns(t), back = 0;
    for (int i = 0; i < 2000000; ++i) {
        clock_gettime(clock, &t);
        if (ns(t) < previous) back = previous - ns(t);
        previous = ns(t);
        if (i % 100000 == 0) getppid(); // a system call: the keeper refreshes the page meanwhile
    }
    char detail[64];
    snprintf(detail, sizeof(detail), "stepped back %lld ns", (long long)back);
    report(name, !back, detail);
}

static void check_calls(void) {
    struct timeval tv;
    struct timespec before = kernel_time(CLOCK_REALTIME);
    int result = gettimeofday(&tv, NULL);
    struct timespec after = kernel_time(CLOCK_REALTIME);
    int64_t value = (int64_t)tv.tv_sec * 1000000000 + (int64_t)tv.tv_usec * 1000;
    report("gettimeofday", !result && tv.tv_usec >= 0 && tv.tv_usec < 1000000 && value >= ns(before) - 1000000 &&
                           value <= ns(after) + 2000000, "outside the kernel's readings");

    time_t stored = 0;
    before = kernel_time(CLOCK_REALTIME);
    time_t now = time(&stored);
    after = kernel_time(CLOCK_REALTIME);
    report("time", now == stored && now >= before.tv_sec - 1 && now <= after.tv_sec + 1, "outside the kernel's");
    report("time-null", time(NULL) >= before.tv_sec - 1, "time(NULL)");

    static const clockid_t clocks[] = {CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_BOOTTIME, CLOCK_REALTIME_COARSE,
                                       CLOCK_MONOTONIC_COARSE, CLOCK_MONOTONIC_RAW, CLOCK_PROCESS_CPUTIME_ID};
    int same = 1;
    char detail[96] = "";
    for (size_t i = 0; i < sizeof(clocks) / sizeof(*clocks); ++i) {
        struct timespec vdso = {-1, -1}, kernel = {-2, -2};
        int a = clock_getres(clocks[i], &vdso);
        long b = syscall(SYS_clock_getres, clocks[i], &kernel);
        if (a != (int)b || ns(vdso) != ns(kernel)) {
            snprintf(detail, sizeof(detail), "clock %d: vDSO %lld, kernel %lld", (int)clocks[i], (long long)ns(vdso),
                     (long long)ns(kernel));
            same = 0;
        }
    }
    report("getres", same, detail);
    report("getres-null", clock_getres(CLOCK_MONOTONIC, NULL) == 0, "a NULL resolution");

    struct timespec t;
    errno = 0;
    report("gettime-invalid", clock_gettime(12345, &t) == -1 && errno == EINVAL, "expected EINVAL");
    errno = 0;
    report("getres-invalid", clock_getres(-77, &t) == -1 && errno == EINVAL, "expected EINVAL");
    struct timespec cpu;
    report("gettime-cputime", clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu) == 0 && ns(cpu) > 0,
           "a clock the page does not serve");
}

static void check_fork(void) {
    pid_t child = fork();
    if (!child) {
        struct timespec v;
        int64_t first = ns(kernel_time(CLOCK_MONOTONIC));
        clock_gettime(CLOCK_MONOTONIC, &v);
        int64_t second = ns(kernel_time(CLOCK_MONOTONIC));
        _exit(ns(v) >= first - 1000000 && ns(v) <= second + 2000000 ? 0 : 1);
    }
    int status = -1;
    waitpid(child, &status, 0);
    report("fork", WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child's vDSO clock");
}

// The fastest of a few rounds of `count` calls, in ns per call.
static double per_call(int vdso, int count) {
    double best = 1e18;
    for (int round = 0; round < 5; ++round) {
        struct timespec t, start = kernel_time(CLOCK_MONOTONIC);
        for (int i = 0; i < count; ++i) {
            if (vdso) clock_gettime(CLOCK_MONOTONIC, &t);
            else syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
        }
        double each = (double)(ns(kernel_time(CLOCK_MONOTONIC)) - ns(start)) / count;
        if (each < best) best = each;
    }
    return best;
}

int main(int argc, char **argv) {
    check_between("monotonic", CLOCK_MONOTONIC, CLOCK_MONOTONIC, 1000000, 2000000);
    check_between("realtime", CLOCK_REALTIME, CLOCK_REALTIME, 1000000, 2000000);
    check_between("boottime", CLOCK_BOOTTIME, CLOCK_BOOTTIME, 1000000, 2000000);
    check_between("monotonic-coarse", CLOCK_MONOTONIC_COARSE, CLOCK_MONOTONIC, 20000000, 2000000);
    check_between("realtime-coarse", CLOCK_REALTIME_COARSE, CLOCK_REALTIME, 20000000, 2000000);
    check_between("monotonic-raw", CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_RAW, 1000000, 2000000);
    check_order("order-monotonic", CLOCK_MONOTONIC);
    check_order("order-realtime", CLOCK_REALTIME);
    check_calls();
    check_fork();
    if (argc > 1 && !strcmp(argv[1], "fast")) {
        double vdso = per_call(1, 200000), kernel = per_call(0, 50000);
        char detail[96];
        snprintf(detail, sizeof(detail), "vDSO %.1f ns, system call %.1f ns", vdso, kernel);
        report("fast", vdso * 2 < kernel, detail);
    }
    printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures != 0;
}
