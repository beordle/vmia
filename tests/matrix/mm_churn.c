// Threads that map, write, protect and unmap memory while another computes (vmia-mt.wasm: the
// process's threads on several workers, refactor/34-wasm.md section 4.0.1). Each one only uses what
// it mapped itself, so on Linux every access succeeds: the output is "MM_CHURN_OK THREADS", status 0.
// With PROTECT 2 the threads read one page of a mapping of 256 whose every other page is read-only
// (so the process has some hundreds of regions), while the main thread turns another page of it
// read-only and back 20000 times (90-known-defects.md: the false SIGSEGV of such readers).
//
//   mm_churn [THREADS [PROTECT]]   (default 3 1; PROTECT 0: no mprotect; 2: readers and a flipper)
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

enum { MAX_THREADS = 16, ROUNDS = 20000, SIZE = 65536 };

static int protect = 1;
static volatile int stop;
static char before_mapped;
static volatile char *volatile shared_page = &before_mapped;

static void *reader(void *arg) {
    (void)arg;
    unsigned long sum = 0;
    while (!stop) sum += (unsigned char)shared_page[0];
    return (void *)sum;
}

static int flip(void) {
    char *m = mmap(NULL, 256 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return 3;
    for (int i = 0; i < 256; i += 2)
        if (mprotect(m + i * 4096, 4096, PROT_READ)) return 4;
    shared_page = m + 101 * 4096;
    for (int i = 0; i < ROUNDS; ++i)
        if (mprotect(m + 129 * 4096, 4096, PROT_READ) || mprotect(m + 129 * 4096, 4096, PROT_READ | PROT_WRITE)) return 4;
    return 0;
}

static void *churn(void *arg) {
    (void)arg;
    for (int i = 0; i < ROUNDS; ++i) {
        char *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            perror("mmap");
            exit(3);
        }
        p[0] = 1;
        p[SIZE - 1] = 2;
        if (protect && mprotect(p, 4096, PROT_READ)) {
            perror("mprotect");
            exit(4);
        }
        if (p[0] != 1 || p[SIZE - 1] != 2) exit(5);
        if (munmap(p, SIZE)) {
            perror("munmap");
            exit(6);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    int threads = argc > 1 ? atoi(argv[1]) : 3;
    if (argc > 2) protect = atoi(argv[2]);
    if (threads < 0 || threads > MAX_THREADS) return 2;
    pthread_t t[MAX_THREADS];
    if (protect == 2) {
        for (int i = 0; i < threads; ++i)
            if (pthread_create(&t[i], NULL, reader, NULL)) return 7;
        int status = flip();
        stop = 1;
        for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
        if (status) return status;
        printf("MM_CHURN_OK %d\n", threads);
        return 0;
    }
    for (int i = 0; i < threads; ++i)
        if (pthread_create(&t[i], NULL, churn, NULL)) return 7;
    volatile unsigned long x = 0;
    for (unsigned long i = 0; i < 100000000ul; ++i) x += i ^ (x >> 3);
    for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
    printf("MM_CHURN_OK %d\n", threads);
    return 0;
}
