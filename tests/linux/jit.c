// Guest program for the engines under code that changes as it runs, as JIT compilers make it
// (tests/linux/run.sh, runtime/tools/wine_smoke.sh). Each mode prints "ok MODE" or "FAIL MODE: ..."
// and exits with 0 when it passed.
//
//   jit churn [N]   writes a function into a read-write-execute page and runs it, N times (default
//                   20000), each time with other code: every version is a translation of its own,
//                   which an engine that never reuses its code space runs out of. Meanwhile one
//                   thread spins in a loop that makes no system call and another runs generated
//                   code of its own, so that space is only reused once neither runs in it.

#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { PAGE = 4096 };

typedef int (*Generated)(void);

static int failed(const char *mode, const char *what, long detail) {
    printf("FAIL %s: %s (%ld)\n", mode, what, detail);
    return 1;
}

static void emit_return(unsigned char *code, int value) { // mov eax, value; ret
    code[0] = 0xb8;
    memcpy(code + 1, &value, sizeof(value));
    code[5] = 0xc3;
}

static unsigned char *map_code(size_t size) {
    void *code = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return code == MAP_FAILED ? NULL : code;
}

// Every call to generated code goes through one call site, as call_once in smoke.c.
__attribute__((noinline)) static int call_once(Generated run) { return run(); }

static atomic_int stop;
static atomic_long spins;

// A loop without system calls: an engine that wants the thread out of its code must interrupt it.
static void *spin(void *unused) {
    (void)unused;
    unsigned long x = 1;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        for (int i = 0; i < 1000; ++i) x = x * 6364136223846793005ul + 1442695040888963407ul;
        atomic_fetch_add_explicit(&spins, 1, memory_order_relaxed);
    }
    return (void *)(uintptr_t)(x & 1);
}

// Generated code that does not change, which runs all the time.
static atomic_long steady_wrong;
static void *steady(void *code) {
    emit_return(code, 1234);
    while (!atomic_load_explicit(&stop, memory_order_relaxed))
        if (call_once((Generated)code) != 1234) atomic_fetch_add(&steady_wrong, 1);
    return NULL;
}

static int run_churn(long rounds) {
    unsigned char *code = map_code(PAGE), *other = map_code(PAGE);
    if (!code || !other) return failed("churn", "mmap", 0);
    pthread_t spinner, runner;
    if (pthread_create(&spinner, NULL, spin, NULL) || pthread_create(&runner, NULL, steady, other))
        return failed("churn", "pthread_create", 0);
    long wrong = 0;
    for (long i = 0; i < rounds; ++i) {
        // Each version at another place in the page: a block of its own, at its own RIP.
        unsigned char *at = code + (i % 64) * 64;
        emit_return(at, (int)i);
        int got = call_once((Generated)at);
        if (got != (int)i && !wrong++) printf("churn: round %ld ran %d\n", i, got);
    }
    atomic_store(&stop, 1);
    pthread_join(spinner, NULL);
    pthread_join(runner, NULL);
    if (wrong) return failed("churn", "stale code ran", wrong);
    if (atomic_load(&steady_wrong)) return failed("churn", "the steady thread ran wrong code", atomic_load(&steady_wrong));
    printf("ok churn %ld\n", rounds);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "churn")) return run_churn(argc > 2 ? atol(argv[2]) : 20000);
    fprintf(stderr, "usage: jit churn [N]\n");
    return 2;
}
