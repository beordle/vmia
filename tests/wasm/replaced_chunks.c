// Read-only memory whose 64 KiB chunks vmia.wasm replaces by equal ones, again and again, while other
// threads read it (runtime/refactor/34-wasm.md, section 4.0.2; tests/wasm/replaced_chunks.mjs).
//
// Two mappings hold the same bytes. The main thread makes the second writable, writes into each of its
// chunks what is there already (which gives it chunks of its own) and makes it read-only again (which
// gives it the first one's). Its bytes never change, so whoever reads it must find the same ones: a
// thread that computes, and one whose system calls read it. A fourth thread takes chunks, writes other
// bytes into them and gives them back: a replaced chunk used again too early has its bytes.
// Prints "REPLACED_CHUNKS_OK", status 0, on Linux as well.
//
// What it catches: replaced chunks that are not used again (the pool grows by some thousands), and a
// thread that goes on in a later slice with the address of one. What it does not: a chunk used again too
// early, before the slices of then are over. Here mprotect replaces it, which holds the address space
// for writing, and on x86-64 whoever reads guest memory holds it for reading and looks at the
// generation after: no read is under way at that moment. Only a lazy restore replaces chunks under the
// read lock, and when it does so beside a read is not for a guest to choose; tests/wasm/chunk_pool.c
// has both on the pool itself, with the slice open. (AArch64's interpreter reads without the lock: there
// such a moment may come here, by chance.)
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { CHUNK = 65536, CHUNKS = 32, SIZE = CHUNK * CHUNKS, ROUNDS = 200, WORDS = CHUNK / 8, PAGE_WORDS = 512 };

static volatile uint64_t *twin;
static volatile int stop;
static _Atomic unsigned passes[2]; // of the two readers

static uint64_t value(size_t word) { return (word + 1) * UINT64_C(0x9e3779b97f4a7c15); }

static void fail(const char *what, size_t word, uint64_t got) {
    printf("%s: word %zu of chunk %zu is %#llx, not %#llx\n", what, word % WORDS, word / WORDS,
           (unsigned long long)got, (unsigned long long)value(word));
    exit(1);
}

static volatile uint64_t *map_chunks(void) { // whole chunks, whose other pages are nobody's
    char *at = mmap(NULL, SIZE + CHUNK, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (at == MAP_FAILED) exit(2);
    at = (char *)(((uintptr_t)at + CHUNK - 1) & ~(uintptr_t)(CHUNK - 1));
    if (mprotect(at, SIZE, PROT_READ | PROT_WRITE)) exit(2);
    volatile uint64_t *words = (volatile uint64_t *)at;
    for (size_t i = 0; i < SIZE / 8; ++i) words[i] = value(i);
    if (mprotect(at, SIZE, PROT_READ)) exit(2);
    return words;
}

static void *compute(void *arg) {
    (void)arg;
    for (; !stop; ++passes[0])
        for (size_t i = 0; i < SIZE / 8; i += 61) {
            uint64_t got = twin[i];
            if (got != value(i)) fail("a thread's read", i, got);
        }
    return NULL;
}

static void *call(void *arg) {
    static uint64_t back[WORDS];
    int ends[2];
    (void)arg;
    if (pipe(ends)) exit(2);
    for (size_t chunk = 0; !stop; chunk = (chunk + 1) % CHUNKS, ++passes[1]) {
        if (write(ends[1], (const void *)(twin + chunk * WORDS), CHUNK) != CHUNK) exit(2);
        for (size_t got = 0; got < CHUNK;) {
            ssize_t n = read(ends[0], (char *)back + got, CHUNK - got);
            if (n <= 0) exit(2);
            got += (size_t)n;
        }
        for (size_t i = 0; i < WORDS; ++i)
            if (back[i] != value(chunk * WORDS + i)) fail("a system call's read", chunk * WORDS + i, back[i]);
    }
    return NULL;
}

static void *use(void *arg) {
    (void)arg;
    for (int round = 0; !stop; ++round) {
        char *at = mmap(NULL, 8 * CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (at == MAP_FAILED) exit(2);
        memset(at, round | 1, 8 * CHUNK);
        munmap(at, 8 * CHUNK);
    }
    return NULL;
}

int main(void) {
    (void)map_chunks();
    twin = map_chunks();
    pthread_t threads[3];
    void *(*const runs[3])(void *) = {compute, call, use};
    for (int i = 0; i < 3; ++i)
        if (pthread_create(&threads[i], NULL, runs[i], NULL)) return 2;
    for (int round = 0; round < ROUNDS; ++round) {
        if (mprotect((void *)twin, SIZE, PROT_READ | PROT_WRITE)) return 2;
        for (size_t i = 0; i < SIZE / 8; i += PAGE_WORDS) twin[i] = value(i);
        if (mprotect((void *)twin, SIZE, PROT_READ)) return 2;
        if (round % 8) continue;
        unsigned before[2] = {passes[0], passes[1]}; // both read on beside this
        while (passes[0] == before[0] || passes[1] == before[1]) sched_yield();
    }
    stop = 1;
    for (int i = 0; i < 3; ++i) pthread_join(threads[i], NULL);
    printf("REPLACED_CHUNKS_OK\n");
    fflush(stdout);
    for (int i = 0; i < 30; ++i) nanosleep(&(struct timespec){.tv_nsec = 10 * 1000 * 1000}, NULL);
    return 0;
}
