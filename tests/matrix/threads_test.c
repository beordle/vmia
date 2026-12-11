#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { NTHREADS = 4, ITERS = 100000 };

static _Atomic int64_t g_sum = 0;
static __thread int t_local_id = 0;

static void *worker(void *arg) {
    int id = (int)(intptr_t)arg;
    t_local_id = id + 100;
    long tid = syscall(SYS_gettid);
    if (tid <= 0) return (void *)(intptr_t)1;
    int64_t local = 0;
    for (int i = 0; i < ITERS; ++i) {
        local += (id + 1);
        atomic_fetch_add_explicit(&g_sum, 1, memory_order_relaxed);
    }
    if (t_local_id != id + 100) return (void *)(intptr_t)2;
    return (void *)(intptr_t)(local == (int64_t)ITERS * (id + 1) ? 0 : 3);
}

int main(void) {
    pthread_t th[NTHREADS];
    for (int i = 0; i < NTHREADS; ++i) {
        int err = pthread_create(&th[i], NULL, worker, (void *)(intptr_t)i);
        if (err != 0) {
            fprintf(stderr, "pthread_create(%d) failed: %d\n", i, err);
            return 1;
        }
    }
    for (int i = 0; i < NTHREADS; ++i) {
        void *ret = NULL;
        int err = pthread_join(th[i], &ret);
        if (err != 0 || ret != NULL) {
            fprintf(stderr, "pthread_join(%d) failed: err=%d ret=%ld\n", i, err, (long)(intptr_t)ret);
            return 2;
        }
    }
    int64_t got = atomic_load(&g_sum);
    if (got != (int64_t)NTHREADS * ITERS) {
        fprintf(stderr, "sum mismatch: got=%lld expected=%lld\n",
                (long long)got, (long long)NTHREADS * ITERS);
        return 3;
    }

    // Dynamic mmap + mprotect + munmap PTE coherency check.
    size_t ps = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *p = mmap(NULL, ps * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 4;
    p[0] = 0x42;
    p[ps] = 0x99;
    if (mprotect(p, ps, PROT_READ) != 0) return 5;
    if (p[0] != 0x42) return 6;
    if (mprotect(p, ps, PROT_READ | PROT_WRITE) != 0) return 7;
    p[0] = 0x77;
    if (p[0] != 0x77 || p[ps] != 0x99) return 8;
    if (munmap(p, ps * 2) != 0) return 9;

    printf("THREADS_AND_MM_OK sum=%lld threads=%d\n", (long long)got, NTHREADS);
    return 0;
}
