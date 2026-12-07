// Guest microbenchmark for tests/perf/bench.py (mt.*): several threads of one process that need
// the translator at once. Prints, per case, the lines below (NS is nanoseconds):
//
//   mt [-b BUDGET_MS] [-t THREADS] CASE...
//
//   mt.cold-first NS ROUNDS   mt.cold: the first round, from fresh code memory of the process
//   mt.cold NS ROUNDS         the rounds after it, for the time budget: ns per function of a round
//   mt.poly-warmup NS         mt.poly: the first pass over the targets, ns per target
//   mt.poly NS CALLS          then ns per call of each thread
//   mt.recycle NS CALLS       mt.recycle: ns per call of each of the threads that run hot code
//   mt.recycle-emit NS FUNCS  and ns per function of the thread that makes new code
//
// Cases:
//
//   mt.cold     code no thread has run yet, needed by every thread at once: each round makes a new
//               region of FUNCTIONS functions (mapped read-write, written, made read-execute: code
//               that does not change), and every thread calls each function once, thread i from
//               function i * FUNCTIONS / THREADS on (so that they need different code at first and
//               then the code another thread needed before), checking each result; the region is
//               unmapped after the round. A round's time is from the threads' start to the last
//               one's end.
//   mt.poly     an indirect call with many more targets than a translator's tables hold: a region
//               of TARGETS small functions, each of which every thread then calls at random through
//               a table of pointers.
//   mt.recycle  code space that runs out: THREADS - 1 threads call a few functions that never
//               change in a loop (hot code), while one thread makes new regions as mt.cold does and
//               runs each once. bench.py runs it with a few small code banks
//               (--debug shadow-banks), so that the translator's code space fills and is reused
//               while the hot threads run.
//
// The generated code is x86-64 or AArch64, whichever the program is built for.

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum {
    FUNCTION_BYTES = 64,
    FUNCTIONS = 1024,       // per mt.cold round
    TARGETS = 1 << 17,      // mt.poly
    TARGET_BYTES = 16,
    HOT_TARGETS = 64,       // mt.recycle's hot code
    MAX_THREADS = 64,
};

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void die(const char *what) {
    fprintf(stderr, "mt: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void wrong(const char *what, uint64_t which, unsigned got, unsigned want) {
    fprintf(stderr, "mt: %s: %llu returned %u, expected %u\n", what, (unsigned long long)which, got, want);
    exit(1);
}

typedef unsigned (*Function)(unsigned);

// ---- Code of the host's architecture ----------------------------------------------------------------

// The constants of generated function `k`: what it adds, compares with and flips.
typedef struct { uint32_t add1, cmp1, flip1, add2, cmp2, flip2; } Constants;

static Constants constants(uint64_t k) {
    uint64_t h = (k + 1) * 0x9e3779b97f4a7c15u;
    return (Constants){(uint32_t)h & 0xfff, (uint32_t)(h >> 12) & 0x7ff, (uint32_t)(h >> 24) & 0xffff,
                       (uint32_t)(h >> 40) & 0xfff, (uint32_t)(h >> 52) & 0x7ff, 0x5a5a ^ (uint32_t)k};
}

// What function `k` returns for `x`: two conditional flips, so that it is three blocks of code.
static unsigned expected(uint64_t k, unsigned x) {
    Constants c = constants(k);
    uint32_t a = x + c.add1;
    if (!((int32_t)a < (int32_t)c.cmp1)) a ^= c.flip1;
    a *= 3;
    a += c.add2;
    if (!((int32_t)a > (int32_t)c.cmp2)) a ^= c.flip2;
    return a * 5;
}

#if defined(__x86_64__)
static void put32(unsigned char *at, size_t *n, uint8_t op, uint32_t v) {
    at[(*n)++] = op;
    memcpy(at + *n, &v, 4);
    *n += 4;
}

// Function `k` (expected), FUNCTION_BYTES long.
static void write_function(unsigned char *at, uint64_t k) {
    Constants c = constants(k);
    size_t n = 0;
    at[n++] = 0x89, at[n++] = 0xf8;                       // mov eax, edi
    put32(at, &n, 0x05, c.add1);                          // add eax, add1
    put32(at, &n, 0x3d, c.cmp1);                          // cmp eax, cmp1
    at[n++] = 0x7c, at[n++] = 0x05;                       // jl over the xor
    put32(at, &n, 0x35, c.flip1);                         // xor eax, flip1
    at[n++] = 0x6b, at[n++] = 0xc0, at[n++] = 0x03;       // imul eax, eax, 3
    put32(at, &n, 0x05, c.add2);                          // add eax, add2
    put32(at, &n, 0x3d, c.cmp2);                          // cmp eax, cmp2
    at[n++] = 0x7f, at[n++] = 0x05;                       // jg over the xor
    put32(at, &n, 0x35, c.flip2);                         // xor eax, flip2
    at[n++] = 0x6b, at[n++] = 0xc0, at[n++] = 0x05;       // imul eax, eax, 5
    at[n++] = 0xc3;                                       // ret
    while (n < FUNCTION_BYTES) at[n++] = 0xcc;
}

// A target of mt.poly: returns `value` (mov eax, imm32; ret).
static void write_target(unsigned char *at, unsigned value) {
    size_t n = 0;
    put32(at, &n, 0xb8, value);
    at[n++] = 0xc3;
    while (n < TARGET_BYTES) at[n++] = 0xcc;
}
#elif defined(__aarch64__)
static void put(unsigned char *at, size_t *n, uint32_t insn) {
    memcpy(at + *n, &insn, 4);
    *n += 4;
}

// w9 = value (movz, movk).
static void put_w9(unsigned char *at, size_t *n, uint32_t value) {
    put(at, n, 0x52800009u | (value & 0xffffu) << 5);
    put(at, n, 0x72a00009u | (value >> 16) << 5);
}

static void write_function(unsigned char *at, uint64_t k) {
    Constants c = constants(k);
    size_t n = 0;
    put_w9(at, &n, c.add1);
    put(at, &n, 0x0b090000u);  // add w0, w0, w9
    put_w9(at, &n, c.cmp1);
    put(at, &n, 0x6b09001fu);  // cmp w0, w9
    put(at, &n, 0x5400008bu);  // b.lt over the eor (to 4 instructions on)
    put_w9(at, &n, c.flip1);
    put(at, &n, 0x4a090000u);  // eor w0, w0, w9
    put(at, &n, 0x0b000400u);  // add w0, w0, w0, lsl #1  (*3)
    put_w9(at, &n, c.add2);
    put(at, &n, 0x0b090000u);
    put_w9(at, &n, c.cmp2);
    put(at, &n, 0x6b09001fu);
    put(at, &n, 0x5400008cu);  // b.gt over the eor
    put_w9(at, &n, c.flip2);
    put(at, &n, 0x4a090000u);
    put(at, &n, 0x0b000800u);  // add w0, w0, w0, lsl #2  (*5)
    put(at, &n, 0xd65f03c0u);  // ret
    while (n + 4 <= FUNCTION_BYTES * 2) put(at, &n, 0xd4200000u); // brk #0
}

static void write_target(unsigned char *at, unsigned value) {
    size_t n = 0;
    put(at, &n, 0x52800000u | (value & 0xffffu) << 5); // movz w0, #lo
    put(at, &n, 0x72a00000u | (value >> 16) << 5);     // movk w0, #hi, lsl #16
    put(at, &n, 0xd65f03c0u);                          // ret
    put(at, &n, 0xd4200000u);
}
#else
#error "mt.c: x86-64 or AArch64"
#endif

// AArch64's functions need more room than x86-64's.
#if defined(__aarch64__)
#define FUNCTION_STRIDE (FUNCTION_BYTES * 2)
#else
#define FUNCTION_STRIDE FUNCTION_BYTES
#endif

// A new region of `count` functions written by `write`, made read-execute: code that does not change.
static unsigned char *make_code(size_t count, size_t stride, void (*write)(unsigned char *, uint64_t), uint64_t first) {
    size_t size = count * stride;
    unsigned char *code = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) die("mmap");
    for (size_t i = 0; i < count; ++i) write(code + i * stride, first + i);
    __builtin___clear_cache((char *)code, (char *)code + size);
    if (mprotect(code, size, PROT_READ | PROT_EXEC)) die("mprotect");
    return code;
}

static void write_target_k(unsigned char *at, uint64_t k) { write_target(at, (unsigned)k); }

// ---- Threads ---------------------------------------------------------------------------------------

static unsigned threads = 4;
static pthread_barrier_t start_line, finish_line;
static atomic_int stop;

typedef struct {
    unsigned index;
    pthread_t thread;
    void *(*body)(void *);
    uint64_t calls; // done in the timed part
} Worker;

static Worker workers[MAX_THREADS];

static void *worker_main(void *arg) {
    Worker *w = arg;
    return w->body(w);
}

// Starts THREADS - 1 workers running `body` (worker 0 is the calling thread).
static void start_workers(void *(*body)(void *)) {
    for (unsigned i = 0; i < threads; ++i) workers[i] = (Worker){.index = i, .body = body};
    for (unsigned i = 1; i < threads; ++i)
        if (pthread_create(&workers[i].thread, NULL, worker_main, &workers[i])) die("pthread_create");
}

static void join_workers(void) {
    for (unsigned i = 1; i < threads; ++i) pthread_join(workers[i].thread, NULL);
}

// ---- mt.cold ---------------------------------------------------------------------------------------

static unsigned char *volatile cold_code;
static uint64_t cold_first; // the number of the region's first function

static void call_all(unsigned char *code, uint64_t first, unsigned index) {
    size_t from = (size_t)index * FUNCTIONS / threads;
    for (size_t i = 0; i < FUNCTIONS; ++i) {
        size_t k = (from + i) % FUNCTIONS;
        unsigned x = (unsigned)(k * 7 + index), got = ((Function)(void *)(code + k * FUNCTION_STRIDE))(x);
        if (got != expected(first + k, x)) wrong("new function", first + k, got, expected(first + k, x));
    }
}

static void *cold_worker(void *arg) {
    Worker *w = arg;
    for (;;) {
        pthread_barrier_wait(&start_line);
        if (atomic_load(&stop)) return NULL;
        call_all(cold_code, cold_first, w->index);
        pthread_barrier_wait(&finish_line);
    }
}

// One round: a new region, every thread through it. Returns its nanoseconds.
static uint64_t cold_round(uint64_t round) {
    cold_first = round * FUNCTIONS;
    cold_code = make_code(FUNCTIONS, FUNCTION_STRIDE, write_function, cold_first);
    uint64_t start = now_ns();
    pthread_barrier_wait(&start_line);
    call_all(cold_code, cold_first, 0);
    pthread_barrier_wait(&finish_line);
    uint64_t spent = now_ns() - start;
    munmap(cold_code, (size_t)FUNCTIONS * FUNCTION_STRIDE);
    return spent;
}

static void run_cold(uint64_t budget_ns) {
    start_workers(cold_worker);
    uint64_t first = cold_round(0), spent = 0, rounds = 0;
    printf("mt.cold-first %.1f 1\n", (double)first / FUNCTIONS);
    while (spent < budget_ns || rounds < 3) spent += cold_round(++rounds);
    printf("mt.cold %.1f %llu\n", (double)spent / (double)(rounds * FUNCTIONS), (unsigned long long)rounds);
    atomic_store(&stop, 1);
    pthread_barrier_wait(&start_line);
    join_workers();
}

// ---- mt.poly ---------------------------------------------------------------------------------------

static Function *targets;

static uint64_t xorshift(uint64_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static void *poly_worker(void *arg) {
    Worker *w = arg;
    // The first pass: each target once, from this thread's share on.
    pthread_barrier_wait(&start_line);
    size_t from = (size_t)w->index * TARGETS / threads;
    for (size_t i = 0; i < TARGETS; ++i) {
        size_t k = (from + i) % TARGETS;
        unsigned got = targets[k]((unsigned)k);
        if (got != (unsigned)k) wrong("target", k, got, (unsigned)k);
    }
    pthread_barrier_wait(&finish_line);
    // Then at random until told to stop.
    pthread_barrier_wait(&start_line);
    uint64_t seed = 0x9e3779b97f4a7c15u * (w->index + 1), calls = 0;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        for (int i = 0; i < 256; ++i) {
            size_t k = xorshift(&seed) % TARGETS;
            unsigned got = targets[k]((unsigned)k);
            if (got != (unsigned)k) wrong("target", k, got, (unsigned)k);
        }
        calls += 256;
    }
    w->calls = calls;
    pthread_barrier_wait(&finish_line);
    return NULL;
}

static void run_poly(void) {
    unsigned char *code = make_code(TARGETS, TARGET_BYTES, write_target_k, 0);
    targets = malloc(sizeof(*targets) * TARGETS);
    if (!targets) die("malloc");
    for (size_t k = 0; k < TARGETS; ++k) targets[k] = (Function)(void *)(code + k * TARGET_BYTES);
    start_workers(poly_worker);
    poly_worker(&workers[0]);
    join_workers();
    free(targets);
    munmap(code, (size_t)TARGETS * TARGET_BYTES);
}

// mt.poly's timing, in a thread of its own that takes part in the workers' barriers.
static void *poly_timer(void *arg) {
    uint64_t budget_ns = *(uint64_t *)arg;
    pthread_barrier_wait(&start_line);
    uint64_t start = now_ns();
    pthread_barrier_wait(&finish_line);
    printf("mt.poly-warmup %.1f\n", (double)(now_ns() - start) / TARGETS);
    pthread_barrier_wait(&start_line);
    start = now_ns();
    struct timespec pause = {(time_t)(budget_ns / 1000000000u), (long)(budget_ns % 1000000000u)};
    nanosleep(&pause, NULL);
    atomic_store(&stop, 1);
    pthread_barrier_wait(&finish_line);
    uint64_t spent = now_ns() - start, calls = 0;
    for (unsigned i = 0; i < threads; ++i) calls += workers[i].calls;
    printf("mt.poly %.2f %llu\n", (double)spent * threads / (double)calls, (unsigned long long)calls);
    return NULL;
}

// ---- mt.recycle ------------------------------------------------------------------------------------

static Function hot[HOT_TARGETS];

static void *recycle_worker(void *arg) {
    Worker *w = arg;
    pthread_barrier_wait(&start_line);
    if (w->index == 0) {
        // The thread that makes new code: rounds of mt.cold's regions, each function run once.
        uint64_t round = 0, start = now_ns();
        while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
            uint64_t first = (round + 1) * FUNCTIONS;
            unsigned char *code = make_code(FUNCTIONS, FUNCTION_STRIDE, write_function, first);
            call_all(code, first, 0);
            munmap(code, (size_t)FUNCTIONS * FUNCTION_STRIDE);
            ++round;
        }
        printf("mt.recycle-emit %.1f %llu\n", (double)(now_ns() - start) / (double)(round * FUNCTIONS),
               (unsigned long long)(round * FUNCTIONS));
    } else {
        uint64_t calls = 0;
        unsigned acc = 0;
        while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
            for (unsigned i = 0; i < 1024; ++i) {
                unsigned k = i % HOT_TARGETS, got = hot[k](k);
                if (got != k) wrong("hot function", k, got, k);
                acc += got;
            }
            calls += 1024;
        }
        w->calls = calls + (acc & 0); // the calls are what counts
    }
    pthread_barrier_wait(&finish_line);
    return NULL;
}

static void run_recycle(uint64_t budget_ns) {
    if (threads < 2) {
        fprintf(stderr, "mt: mt.recycle needs at least two threads\n");
        exit(2);
    }
    unsigned char *code = make_code(HOT_TARGETS, TARGET_BYTES, write_target_k, 0);
    for (unsigned k = 0; k < HOT_TARGETS; ++k) hot[k] = (Function)(void *)(code + k * TARGET_BYTES);
    // Worker 0 makes the new code; the calling thread times.
    for (unsigned i = 0; i < threads; ++i) workers[i] = (Worker){.index = i, .body = recycle_worker};
    for (unsigned i = 0; i < threads; ++i)
        if (pthread_create(&workers[i].thread, NULL, worker_main, &workers[i])) die("pthread_create");
    pthread_barrier_wait(&start_line);
    uint64_t start = now_ns();
    struct timespec pause = {(time_t)(budget_ns / 1000000000u), (long)(budget_ns % 1000000000u)};
    nanosleep(&pause, NULL);
    atomic_store(&stop, 1);
    pthread_barrier_wait(&finish_line);
    uint64_t spent = now_ns() - start, calls = 0;
    for (unsigned i = 1; i < threads; ++i) calls += workers[i].calls;
    for (unsigned i = 0; i < threads; ++i) pthread_join(workers[i].thread, NULL);
    printf("mt.recycle %.2f %llu\n", (double)spent * (threads - 1) / (double)calls, (unsigned long long)calls);
    munmap(code, (size_t)HOT_TARGETS * TARGET_BYTES);
}

// ---- Harness -------------------------------------------------------------------------------------

int main(int argc, char **argv) {
    uint64_t budget_ms = 200;
    int opt;
    while ((opt = getopt(argc, argv, "b:t:")) != -1) {
        if (opt == 'b') budget_ms = strtoull(optarg, NULL, 10);
        else if (opt == 't') threads = (unsigned)strtoul(optarg, NULL, 10);
        else {
            fprintf(stderr, "usage: mt [-b BUDGET_MS] [-t THREADS] CASE...\n");
            return 2;
        }
    }
    if (threads < 1 || threads > MAX_THREADS) {
        fprintf(stderr, "mt: 1 to %d threads\n", MAX_THREADS);
        return 2;
    }
    uint64_t budget_ns = budget_ms * 1000000u;
    for (int i = optind; i < argc; ++i) {
        atomic_store(&stop, 0);
        int recycle = !strcmp(argv[i], "mt.recycle"), poly = !strcmp(argv[i], "mt.poly");
        // mt.poly and mt.recycle time from a thread of their own, which takes part in the barriers.
        unsigned parties = threads + (poly || recycle);
        if (pthread_barrier_init(&start_line, NULL, parties) || pthread_barrier_init(&finish_line, NULL, parties))
            die("pthread_barrier_init");
        if (!strcmp(argv[i], "mt.cold")) {
            run_cold(budget_ns);
        } else if (poly) {
            pthread_t timer;
            if (pthread_create(&timer, NULL, poly_timer, &budget_ns)) die("pthread_create");
            run_poly();
            pthread_join(timer, NULL);
        } else if (recycle) {
            run_recycle(budget_ns);
        } else {
            fprintf(stderr, "mt: unknown case %s\n", argv[i]);
            return 2;
        }
        fflush(stdout);
        pthread_barrier_destroy(&start_line);
        pthread_barrier_destroy(&finish_line);
    }
    return 0;
}
