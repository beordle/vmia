// A branch to code another process of the instance translated first: the worker shares
// translations between an instance's processes, and a process that has adopted enough blocks of
// a region has the rest of them put into its lookup table at once (the prefill). A branch to such
// a block was never linked to it, so it came back to the worker each time it was taken, about 30
// times the cost of the call (05-engine.md, "预填的共享块").
//
// shared_link N            runs warm() and f() once, then executes itself as "child N"
// shared_link child N      runs warm() (enough adopted blocks for the prefill), then N calls of f()
//                          through a pointer and N direct calls; prints the time of each and
//                          "shared_link ok"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

__attribute__((noinline)) long f(long x) { return x * 3 + 1; }

// Many blocks, each a case.
#define CASE(n) case n: v = v * (n + 3) + n; break;
__attribute__((noinline)) long warm(long v, int which) {
    switch (which) {
        CASE(0) CASE(1) CASE(2) CASE(3) CASE(4) CASE(5) CASE(6) CASE(7) CASE(8) CASE(9)
        CASE(10) CASE(11) CASE(12) CASE(13) CASE(14) CASE(15) CASE(16) CASE(17) CASE(18) CASE(19)
        CASE(20) CASE(21) CASE(22) CASE(23) CASE(24) CASE(25) CASE(26) CASE(27) CASE(28) CASE(29)
        CASE(30) CASE(31) CASE(32) CASE(33) CASE(34) CASE(35) CASE(36) CASE(37) CASE(38) CASE(39)
        CASE(40) CASE(41) CASE(42) CASE(43) CASE(44) CASE(45) CASE(46) CASE(47) CASE(48) CASE(49)
        CASE(50) CASE(51) CASE(52) CASE(53) CASE(54) CASE(55) CASE(56) CASE(57) CASE(58) CASE(59)
        CASE(60) CASE(61) CASE(62) CASE(63)
    default: v ^= which;
    }
    return v;
}

static long warm_all(void) {
    long v = 1;
    for (int i = 0; i < 64; ++i) v = warm(v, i);
    return v;
}

static long (*volatile through)(long) = f;

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "child")) {
        long n = atol(argv[2]);
        long v = warm_all();
        double t0 = now();
        for (long i = 0; i < n; ++i) v += through(i);
        double t1 = now();
        for (long i = 0; i < n; ++i) v += f(i);
        double t2 = now();
        printf("shared_link: %.2f ns an indirect call, %.2f ns a direct call (%ld)\n", (t1 - t0) * 1e9 / (double)n,
               (t2 - t1) * 1e9 / (double)n, v & 1);
        printf("shared_link ok\n");
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: shared_link N\n");
        return 2;
    }
    long v = warm_all() + f(1);
    if (v == 42) puts(""); // keep v
    execl("/proc/self/exe", argv[0], "child", argv[1], (char *)NULL);
    perror("execl");
    return 1;
}
