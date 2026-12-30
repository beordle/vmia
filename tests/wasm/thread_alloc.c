// Threads that allocate at once (guest/wasm32/musl-arch/vmia_thread_cache.c): every block keeps its bytes, also one that
// another thread frees, and threads that end leave nothing behind.
// thread_alloc THREADS ROUNDS prints "blocks right" and how long the rounds took.
#include <malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { HELD = 512, SHARED = 256 };
typedef struct { unsigned char *at; size_t size; unsigned char mark; } Block;
static _Atomic(Block *) shared[SHARED];
static _Atomic int wrong;
static int rounds;

static uint32_t next(uint32_t *seed) { *seed ^= *seed << 13; *seed ^= *seed >> 17; return *seed ^= *seed << 5; }

static void check(const Block *b, const char *when) {
    for (size_t i = 0; i < b->size; ++i)
        if (b->at[i] != b->mark) {
            if (!atomic_fetch_add(&wrong, 1)) printf("wrong %s: %zu of %zu is %d, not %d\n", when, i, b->size, b->at[i], b->mark);
            return;
        }
}

static void make(Block *b, uint32_t *seed) {
    uint32_t r = next(seed);
    size_t size = r % 64 == 0 ? next(seed) % 200000 : r % 8 == 0 ? next(seed) % 5000 : next(seed) % 200;
    b->size = size;
    b->mark = (unsigned char)next(seed);
    if (r % 5 == 0) {
        b->at = calloc(1, size);
        for (size_t i = 0; b->at && i < size; ++i) if (b->at[i]) { atomic_fetch_add(&wrong, 1); printf("calloc is not zero\n"); break; }
    } else if (r % 7 == 0) {
        size_t align = (size_t)16 << next(seed) % 6;
        b->at = aligned_alloc(align, size);
        if ((uintptr_t)b->at % align) { atomic_fetch_add(&wrong, 1); printf("not aligned\n"); }
    } else b->at = malloc(size);
    if (!b->at || malloc_usable_size(b->at) < size) { atomic_fetch_add(&wrong, 1); printf("no room for %zu\n", size); b->size = 0; return; }
    memset(b->at, b->mark, size);
}

static void *work(void *arg) {
    uint32_t seed = 2463534242u * (uint32_t)((uintptr_t)arg + 1);
    Block held[HELD] = {{0}};
    for (int i = 0; i < rounds && !wrong; ++i) {
        Block *b = &held[next(&seed) % HELD];
        uint32_t what = next(&seed) % 16;
        if (b->at) check(b, "in a thread");
        if (what == 0) { // Whoever comes next checks and frees it.
            Block *given = malloc(sizeof *given);
            make(given, &seed);
            Block *old = atomic_exchange(&shared[next(&seed) % SHARED], given);
            if (old) { check(old, "from another thread"); free(old->at); free(old); }
        } else if (what == 1 && b->at) {
            size_t size = next(&seed) % 3000, kept = size < b->size ? size : b->size;
            b->at = realloc(b->at, size ? size : 1);
            b->size = kept;
            check(b, "after realloc");
            b->size = size;
            memset(b->at, b->mark, size);
        } else {
            free(b->at);
            make(b, &seed);
        }
    }
    for (int i = 0; i < HELD; ++i) free(held[i].at);
    return NULL;
}

static void *brief(void *arg) { // Leaves every bin of its cache full.
    void *at[200];
    for (size_t size = 8; size < 4096; size += size / 4 + 4) {
        for (int i = 0; i < 200; ++i) at[i] = malloc(size);
        for (int i = 0; i < 200; ++i) free(at[i]);
    }
    return arg;
}

static void run(int threads, void *(*what)(void *)) {
    pthread_t t[64];
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 << 10);
    for (int i = 0; i < threads; ++i) if (pthread_create(&t[i], &attr, what, (void *)(uintptr_t)i)) { puts("no thread"); exit(1); }
    for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int threads = atoi(argv[1]);
    rounds = atoi(argv[2]);
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    run(threads, work);
    clock_gettime(CLOCK_MONOTONIC, &to);
    for (int i = 0; i < SHARED; ++i) if (shared[i]) { check(shared[i], "at the end"); free(shared[i]->at); free(shared[i]); }

    for (int i = 0; i < 20; ++i) run(threads, brief);
    size_t before = __builtin_wasm_memory_size(0);
    for (int i = 0; i < 200; ++i) run(threads, brief);
    size_t grown = (__builtin_wasm_memory_size(0) - before) * 64;
    if (grown > 4096) { printf("threads that ended kept %zu KiB\n", grown); return 1; }
    if (wrong) return 1;
    printf("blocks right, %ld ms\n", (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000);
    return 0;
}
