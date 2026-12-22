// --debug tsc-hz=HZ makes the emulated RDTSC/RDTSCP tick at HZ (refactor/56-virtual-time.md): the
// cycle counts an anti-tamper shell reads between two RDTSCs become HZ times the real elapsed
// seconds, so a low HZ keeps them believable under translation. This measures the RDTSC rate
// against the kernel's own CLOCK_MONOTONIC (read by system call, bypassing the vDSO) across a
// known sleep, and checks it matches the HZ given on argv. It also checks the vDSO's
// clock_gettime(MONOTONIC) still agrees with the system call: rescaling the raw counter must not
// distort wall-clock time, because every clock divides the same counter back by the same HZ.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static int64_t kernel_mono_ns(void) {
    struct timespec t = {0, 0};
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int64_t vdso_mono_ns(void) {
    struct timespec t = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &t); // the vDSO fast path when the worker serves it
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int main(int argc, char **argv) {
    double want = argc > 1 ? atof(argv[1]) : 0;

    // The vDSO's MONOTONIC must track the kernel's, scaling or not: sample both close together.
    int64_t k_before = kernel_mono_ns();
    int64_t v = vdso_mono_ns();
    int64_t k_after = kernel_mono_ns();
    int vdso_ok = v >= k_before - 2000000 && v <= k_after + 2000000;

    // Measure the RDTSC rate across a 200 ms sleep, timed by the kernel's MONOTONIC.
    int64_t n0 = kernel_mono_ns();
    uint64_t t0 = rdtsc();
    struct timespec sleep = {0, 200 * 1000 * 1000};
    clock_nanosleep(CLOCK_MONOTONIC, 0, &sleep, NULL);
    uint64_t t1 = rdtsc();
    int64_t n1 = kernel_mono_ns();

    double elapsed_ns = (double)(n1 - n0);
    double measured_hz = elapsed_ns > 0 ? (double)(t1 - t0) * 1e9 / elapsed_ns : 0;

    printf("tsc_hz measured=%.0f want=%.0f vdso=%s\n", measured_hz, want, vdso_ok ? "ok" : "SKEW");

    int ok = vdso_ok;
    if (want > 0) {
        double ratio = measured_hz / want;
        if (ratio < 0.5 || ratio > 2.0) {
            printf("FAIL rate ratio=%.3f (measured %.0f vs want %.0f)\n", ratio, measured_hz, want);
            ok = 0;
        }
    }
    return ok ? 0 : 1;
}
