// Threads that map, write, protect and unmap memory while another computes (vmia-mt.wasm: the
// process's threads on several workers, refactor/34-wasm.md section 4.0.1). Each one only uses what
// it mapped itself, so on Linux every access succeeds: the output is "MM_CHURN_OK THREADS", status 0.
// With PROTECT 2 the threads read one page of a mapping of 256 whose every other page is read-only
// (so the process has some hundreds of regions), while the main thread turns another page of it
// read-only and back 20000 times (90-known-defects.md: the false SIGSEGV of such readers). With
// PROTECT 3 the threads map, write, protect and unmap until the main thread has forked FORKS
// children, each of which writes memory it allocates and exits, and waited for each: their stacks
// are memory each fork gives the child while they write it (34-wasm.md 4.0.1: a call's return
// address the parent lost). With PROTECT 4 memory changes hands: the main thread gives it back (madvise) and hands it over by a
// flag, and a thread, which makes no system call, must find zeroes there and the main thread later
// what the thread wrote.
//
//   mm_churn [THREADS [PROTECT]]   (default 3 1; PROTECT 0: no mprotect; 2: readers and a flipper;
//                                   3: churn beside forks; 4: handed over)
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAX_THREADS = 16, ROUNDS = 20000, SIZE = 65536, FORKS = 600 };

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

// Memory of its own chunks, with nothing mapped on either side.
static char *apart_from_all(void) {
    enum { AROUND = 4 * SIZE };
    char *m = mmap(NULL, 2 * AROUND + SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) return NULL;
    m = (char *)(((unsigned long)m + AROUND + SIZE - 1) & ~(SIZE - 1ul));
    return mprotect(m, SIZE, PROT_READ | PROT_WRITE) ? NULL : m;
}

static struct { volatile char *memory; int turn, wrong; } hand[MAX_THREADS];
static volatile unsigned long elsewhere[MAX_THREADS][512];

// Whether both places are zero, and writes there: no loop, whose code looks at memory in its own way.
__attribute__((noinline)) static int take(volatile char *m, char mark) {
    int clean = !m[8] && !m[SIZE / 2 + 5000];
    m[8] = mark, m[SIZE / 2 + 5000] = mark;
    return clean;
}
__attribute__((noinline)) static int left(volatile char *m, char mark) { return m[8] == mark && m[SIZE / 2 + 5000] == mark; }

static void *handed(void *arg) {
    int me = (int)(long)arg;
    for (int i = 1; i <= ROUNDS; ++i) {
        for (unsigned long k = 0; __atomic_load_n(&hand[me].turn, __ATOMIC_ACQUIRE) != 2 * i - 1; ++k) ++elsewhere[me][k % 512];
        if (!take(hand[me].memory, (char)(i | 1))) hand[me].wrong = i;
        for (int k = 0; k < 60; ++k) // so that translated code knows where the memory is now
            if (!left(hand[me].memory, (char)(i | 1))) hand[me].wrong = i;
        __atomic_store_n(&hand[me].turn, 2 * i, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int hand_over(int threads) {
    pthread_t t[MAX_THREADS];
    for (int i = 0; i < threads; ++i) {
        if (!(hand[i].memory = apart_from_all())) return 3;
        if (pthread_create(&t[i], NULL, handed, (void *)(long)i)) return 7;
    }
    int status = 0;
    for (int i = 1; i <= ROUNDS; ++i)
        for (int k = 0; k < threads; ++k) {
            while (__atomic_load_n(&hand[k].turn, __ATOMIC_ACQUIRE) != 2 * i - 2) ;
            if (i > 1 && !left(hand[k].memory, (char)((i - 1) | 1))) status = 11;
            if (madvise((void *)hand[k].memory, SIZE, MADV_DONTNEED)) status = 12;
            __atomic_store_n(&hand[k].turn, 2 * i - 1, __ATOMIC_RELEASE);
        }
    for (int i = 0; i < threads; ++i) {
        pthread_join(t[i], NULL);
        if (hand[i].wrong) {
            fprintf(stderr, "thread %d found old bytes in round %d\n", i, hand[i].wrong);
            status = 13;
        }
    }
    return status;
}

static void *churn(void *arg) {
    if (protect == 3) { // a mapping of its own while the next thread's stack is made below it
        char *first = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (first == MAP_FAILED) exit(3);
        __atomic_store_n((int *)arg, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n((int *)arg, __ATOMIC_ACQUIRE) != 2) sched_yield();
        munmap(first, SIZE);
    }
    for (int i = 0; protect == 3 ? !stop : i < ROUNDS; ++i) {
        char *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            perror("mmap");
            exit(3);
        }
        if (!p) { // mprotect's return address lost: its ret came back here (34-wasm.md 4.0.1)
            char maps[4096]; // a frame of more than a page
            int fd = open("/proc/self/maps", O_RDONLY), n;
            while (fd >= 0 && (n = (int)read(fd, maps, sizeof maps)) > 0) (void)!write(2, maps, (size_t)n);
            exit(8);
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
    if (protect == 4) {
        int status = hand_over(threads);
        if (!status) printf("MM_CHURN_OK %d\n", threads);
        return status;
    }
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
    // PROTECT 3: each thread has mapped memory before the next one's stack is made, then lets it go:
    // a hole above each stack's top, in its chunk, that the threads map and unmap.
    int started[MAX_THREADS] = {0};
    for (int i = 0; i < threads; ++i) {
        if (pthread_create(&t[i], NULL, churn, &started[i])) return 7;
        while (protect == 3 && !__atomic_load_n(&started[i], __ATOMIC_ACQUIRE)) sched_yield();
    }
    for (int i = 0; protect == 3 && i < threads; ++i) __atomic_store_n(&started[i], 2, __ATOMIC_RELEASE);
    if (protect == 3) {
        int status = 0;
        for (int i = 0; i < FORKS && !status; ++i) {
            pid_t child = fork();
            if (child < 0) status = 9;
            if (!child) {
                char *bytes = malloc(1000);
                if (!bytes) _exit(1);
                memset(bytes, 1, 1000);
                _exit(bytes[999] != 1);
            }
            int wstatus;
            if (!status && (waitpid(child, &wstatus, 0) != child || !WIFEXITED(wstatus) || WEXITSTATUS(wstatus)))
                status = 10;
        }
        stop = 1;
        for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
        if (status) return status;
        printf("MM_CHURN_OK %d\n", threads);
        return 0;
    }
    volatile unsigned long x = 0;
    for (unsigned long i = 0; i < 100000000ul; ++i) x += i ^ (x >> 3);
    for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
    printf("MM_CHURN_OK %d\n", threads);
    return 0;
}
