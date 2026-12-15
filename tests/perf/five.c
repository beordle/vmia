// Guest benchmark for tests/perf/bench.py's "same source, five ways" set (`run --matrix five`;
// tests/perf/README.md, "Same source, five ways"; runtime/refactor/55-perf-matrix.md, section 8).
// The same C source is built for the host (native, and the unmodified static ELF vmia runs), for
// vmia's native wasm32 channel (vmia-cc, runtime/refactor/54-native-wasm-guest.md) and for plain
// WASI (zig's wasm32-wasi), and each build runs one workload, chosen when it is compiled
// (-DFIVE_FIB, -DFIVE_DISPATCH, -DFIVE_INTERP, -DFIVE_JCC, -DFIVE_ZSTD, -DFIVE_ZSTD_FORK): the wasm32
// channel's _start hands main no arguments, so nothing is chosen at run time.
//
// Each workload runs its kernel once at a sixteenth of its size (unmeasured: a JIT tiers the code
// up, a translator translates it), then once in full, timed in the program, and prints
//
//   NAME CHECK MS
//
// CHECK is a checksum of the result, the same on every way (bench.py compares it with native's);
// MS the timed pass in milliseconds. The process's start and end are not in MS; bench.py records
// the time from start to exit beside it.
//
//   fib, dispatch, interp, jcc   calls.c's kernels (cpu.*), included as they are
//   zstd                         Zstandard's decoder (runtime/third_party/zstd, vendored unchanged)
//                                decompressing its own sources (FIVE_CORPUS: five_corpus.h, which
//                                bench.py writes) again and again
//   zstd-fork                    the same work shared by four children of fork(): each decompresses
//                                its part and writes the last output and its checksum to the parent
//                                through a pipe; the parent reads everything and waits for each

#define _GNU_SOURCE
#if defined(__wasi__)
#define CALLS_NO_UNWIND  // WASI has no setjmp; five.c does not use calls.c's unwind
#endif
#define main calls_main
#include "calls.c"
#undef main

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(FIVE_ZSTD) || defined(FIVE_ZSTD_FORK)
#include "zstd_decoder.c"
#include "five_corpus.h"  // five_frame[], FIVE_CORPUS_SIZE (bench.py writes it)
#endif

#if defined(FIVE_ZSTD_FORK)
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(FIVE_FIB)
#define NAME "fib"
static uint64_t kernel(unsigned sixteenths) {
    // fib(n) takes about 1.618 times fib(n - 1)'s calls: fib(34) is about a sixteenth of 4 * fib(39).
    uint64_t sum = 0;
    if (sixteenths < 16) return fib(34);
    for (unsigned i = 0; i < 4; ++i) sum += fib(39);
    return sum;
}
#elif defined(FIVE_DISPATCH)
#define NAME "dispatch"
static uint64_t kernel(unsigned sixteenths) { return dispatch(2500000ull * sixteenths); }
#elif defined(FIVE_INTERP)
#define NAME "interp"
static uint64_t kernel(unsigned sixteenths) { return interp(500000ull * sixteenths); }
#elif defined(FIVE_JCC)
#define NAME "jcc"
static uint64_t kernel(unsigned sixteenths) { return jcc(10000000ull * sixteenths); }
#elif defined(FIVE_ZSTD) || defined(FIVE_ZSTD_FORK)
#define ROUNDS 160  // decompressions in the timed pass (zstd-fork: over all its children)
#define CHILDREN 4
static unsigned char *output;
static ZSTD_DCtx *dctx;

// A checksum of SIZE bytes (a multiple of 8 or not): cheap beside the decompression it checks.
static uint64_t digest(const unsigned char *p, size_t size, uint64_t seed) {
    uint64_t h = seed ^ 0x9e3779b97f4a7c15u;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdu;
        h ^= h >> 32;
    }
    for (; i < size; ++i) h = (h ^ p[i]) * 0x100000001b3u;
    return h;
}

static uint64_t decompress(unsigned rounds) {
    uint64_t check = 0;
    for (unsigned i = 0; i < rounds; ++i) {
        size_t n = ZSTD_decompressDCtx(dctx, output, FIVE_CORPUS_SIZE, five_frame, sizeof(five_frame));
        if (ZSTD_isError(n) || n != FIVE_CORPUS_SIZE) {
            fprintf(stderr, "five: decompression failed\n");
            exit(3);
        }
        check += digest(output, n, i);
    }
    return check;
}

#if defined(FIVE_ZSTD)
#define NAME "zstd"
static uint64_t kernel(unsigned sixteenths) { return decompress(ROUNDS * sixteenths / 16); }
#else
#define NAME "zstd-fork"
static int write_all(int fd, const void *data, size_t size) {
    const unsigned char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static uint64_t kernel(unsigned sixteenths) {
    if (sixteenths < 16) return decompress(ROUNDS / 16);  // the warm-up runs in the parent
    int fds[CHILDREN];
    pid_t pids[CHILDREN];
    for (int c = 0; c < CHILDREN; ++c) {
        int p[2];
        if (pipe(p)) exit(4);
        pid_t pid = fork();
        if (pid < 0) exit(4);
        if (pid == 0) {
            close(p[0]);
            uint64_t check = decompress(ROUNDS / CHILDREN);
            if (write_all(p[1], &check, sizeof(check)) || write_all(p[1], output, FIVE_CORPUS_SIZE)) _exit(5);
            close(p[1]);
            _exit(0);
        }
        close(p[1]);
        fds[c] = p[0];
        pids[c] = pid;
    }
    uint64_t sum = 0;
    unsigned char *got = malloc(FIVE_CORPUS_SIZE + sizeof(uint64_t));
    if (!got) exit(4);
    for (int c = 0; c < CHILDREN; ++c) {
        size_t have = 0;
        for (;;) {
            ssize_t n = read(fds[c], got + have, FIVE_CORPUS_SIZE + sizeof(uint64_t) - have);
            if (n <= 0) break;
            have += (size_t)n;
        }
        close(fds[c]);
        int status = 0;
        if (have != FIVE_CORPUS_SIZE + sizeof(uint64_t) || waitpid(pids[c], &status, 0) != pids[c] ||
            !WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "five: child %d failed\n", c);
            exit(6);
        }
        uint64_t check;
        memcpy(&check, got, sizeof(check));
        sum += check ^ digest(got + sizeof(check), FIVE_CORPUS_SIZE, (uint64_t)c);
    }
    free(got);
    return sum;
}
#endif
#else
#error "five.c: choose a workload (-DFIVE_FIB, -DFIVE_DISPATCH, -DFIVE_INTERP, -DFIVE_JCC, -DFIVE_ZSTD, -DFIVE_ZSTD_FORK)"
#endif

int main(void) {
#if defined(FIVE_ZSTD) || defined(FIVE_ZSTD_FORK)
    output = malloc(FIVE_CORPUS_SIZE);
    dctx = ZSTD_createDCtx();
    if (!output || !dctx) return 4;
#endif
    double start = now_ms();
    uint64_t warm = kernel(1);
    double first = now_ms() - start;
    start = now_ms();
    uint64_t check = kernel(16);
    double elapsed = now_ms() - start;
    printf("%s %016llx %.2f\n%s-warmup %016llx %.2f\n", NAME, (unsigned long long)check, elapsed, NAME,
           (unsigned long long)warm, first);
    return 0;
}
