// Guest microbenchmark for tests/perf/bench.py (jit.*): code the program writes at run time and
// then runs, in the two ways a JIT does it. Prints two lines per case:
//
//   CASE-warmup NS_PER_OP OPS    the first WARMUP operations, from fresh code memory
//   CASE NS_PER_OP OPS           the steady state after them, for the time budget
//
//   jit [-b BUDGET_MS] [-w WARMUP] CASE...
//
// Cases (an "operation" is one line of this table):
//
//   jit.patch      a few bytes of code change, and run at once: an inline cache. Four 16 KiB pages
//                  of code; the first 4 KiB of each holds eight stubs (`mov eax, imm32; ret`), the
//                  other three 4 KiB a function each that never changes. One operation patches the
//                  immediate of one stub, calls it and checks its result, and calls the three
//                  functions of the same page.
//   jit.patch-mt   jit.patch while another thread calls the unchanging functions of the same pages
//                  in a loop: what a change of protection costs the threads that run the code.
//   jit.emit       a batch of new code: 4 KiB, 64 functions of 64 bytes, written into a 1 MiB
//                  region (round robin, so that space is reused as a JIT's code space is), then
//                  each function called once and checked.
//   jit.dual       jit.patch through two mappings of one object, as a dual-mapped JIT does: the
//                  stubs of one memfd written through its read-write mapping and run through its
//                  read-execute one; the unchanging functions in another memfd, mapped the same way
//                  and never written after the start.
//
// The code is x86-64 or AArch64, whichever the program is built for. On AArch64 the program makes
// the new code visible the way the architecture requires (DC CVAU, IC IVAU: __builtin___clear_cache).

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum {
    PAGE = 16384,     // the largest host page the engines watch (aarch64 macOS)
    SUBPAGE = 4096,
    PAGES = 4,        // of patched code
    STUBS = 8,        // per page, in its first SUBPAGE
    STUB_GAP = 64,
    EMIT_REGION = 1 << 20,
    EMIT_BATCH = 4096,
    EMIT_FUNCTION = 64,
};

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void die(const char *what) {
    fprintf(stderr, "jit: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void wrong(const char *what, uint64_t op, unsigned got, unsigned want) {
    fprintf(stderr, "jit: %s: operation %llu returned %u, expected %u\n", what, (unsigned long long)op, got, want);
    exit(1);
}

typedef unsigned (*Function)(unsigned);

// ---- Code of the host's architecture ----------------------------------------------------------------

#if defined(__x86_64__)
// mov eax, imm32; ret. The immediate is at offset 1.
static size_t write_stub(unsigned char *at, unsigned value) {
    at[0] = 0xb8;
    memcpy(at + 1, &value, 4);
    at[5] = 0xc3;
    return 6;
}
// Changes what a stub returns: the four bytes of its immediate.
static void patch_stub(unsigned char *at, unsigned value) { memcpy(at + 1, &value, 4); }
// A function of `bytes` (at least 8): eax = edi (or `start`, when `constant`), then adds of 1, then
// ret; returns how many adds.
static unsigned write_adder(unsigned char *at, size_t bytes, int constant, unsigned start) {
    size_t n = 0;
    unsigned adds = 0;
    if (constant) {
        at[n++] = 0xb8; // mov eax, imm32
        memcpy(at + n, &start, 4);
        n += 4;
    } else {
        at[n++] = 0x89; // mov eax, edi
        at[n++] = 0xf8;
    }
    while (n + 3 + 1 <= bytes) {
        at[n++] = 0x83; // add eax, 1
        at[n++] = 0xc0;
        at[n++] = 0x01;
        ++adds;
    }
    at[n++] = 0xc3;
    while (n < bytes) at[n++] = 0xcc;
    return adds;
}
#elif defined(__aarch64__)
static size_t write_stub(unsigned char *at, unsigned value) {
    uint32_t code[2] = {0x52800000u | (value & 0xffffu) << 5, 0xd65f03c0u}; // movz w0, #value; ret
    memcpy(at, code, sizeof(code));
    return sizeof(code);
}
static void patch_stub(unsigned char *at, unsigned value) {
    uint32_t insn = 0x52800000u | (value & 0xffffu) << 5;
    memcpy(at, &insn, 4);
}
static unsigned write_adder(unsigned char *at, size_t bytes, int constant, unsigned start) {
    size_t n = 0;
    unsigned adds = 0;
    uint32_t insn = constant ? 0x52800000u | (start & 0xffffu) << 5 : 0x2a0003e0u; // movz w0, #start; mov w0, w0
    memcpy(at + n, &insn, 4);
    n += 4;
    while (n + 8 <= bytes) {
        insn = 0x11000400u; // add w0, w0, #1
        memcpy(at + n, &insn, 4);
        n += 4;
        ++adds;
    }
    insn = 0xd65f03c0u; // ret
    memcpy(at + n, &insn, 4);
    n += 4;
    for (; n + 4 <= bytes; n += 4) memcpy(at + n, &(uint32_t){0xd4200000u}, 4); // brk #0
    return adds;
}
#else
#error "jit.c: x86-64 or AArch64"
#endif

// The value a stub can return (AArch64's movz takes 16 bits).
static unsigned stub_value(uint64_t op) { return (unsigned)(op * 2654435761u >> 7) & 0xffffu; }

// After writing [start, end) through `written`, before running it at `run` (the same address unless
// two mappings).
static void publish(unsigned char *run, size_t size) { __builtin___clear_cache((char *)run, (char *)run + size); }

// ---- jit.patch, jit.patch-mt, jit.dual ---------------------------------------------------------

typedef struct {
    unsigned char *stubs_write, *stubs_run;     // PAGES * PAGE bytes
    unsigned char *adders_write, *adders_run;   // the same layout: the adders in subpages 1..3
    unsigned adds; // what each adder adds
} PatchSpace;

static PatchSpace space;

static unsigned char *stub_at(unsigned char *base, unsigned page, unsigned stub) {
    return base + (size_t)page * PAGE + (size_t)stub * STUB_GAP;
}
static unsigned char *adder_at(unsigned char *base, unsigned page, unsigned which) {
    return base + (size_t)page * PAGE + (size_t)(which + 1) * SUBPAGE;
}

static void fill_patch_space(void) {
    for (unsigned page = 0; page < PAGES; ++page) {
        for (unsigned stub = 0; stub < STUBS; ++stub) write_stub(stub_at(space.stubs_write, page, stub), 0);
        for (unsigned which = 0; which < 3; ++which)
            space.adds = write_adder(adder_at(space.adders_write, page, which), 256, 0, 0);
    }
    publish(space.stubs_run, PAGES * PAGE);
    if (space.adders_run != space.stubs_run) publish(space.adders_run, PAGES * PAGE);
}

static void *map_rwx(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) die("mmap");
    return p;
}

static void setup_patch(void) {
    unsigned char *code = map_rwx(PAGES * PAGE);
    space = (PatchSpace){code, code, code, code, 0};
    fill_patch_space();
}

// One object mapped twice: read-write, and read-execute.
static void dual_map(size_t size, unsigned char **write, unsigned char **run) {
    int fd = (int)syscall(SYS_memfd_create, "jit", 0);
    if (fd < 0) die("memfd_create");
    if (ftruncate(fd, (off_t)size)) die("ftruncate");
    *write = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    *run = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    if (*write == MAP_FAILED || *run == MAP_FAILED) die("mmap");
    close(fd);
}

static void setup_dual(void) {
    dual_map(PAGES * PAGE, &space.stubs_write, &space.stubs_run);
    dual_map(PAGES * PAGE, &space.adders_write, &space.adders_run);
    fill_patch_space();
}

static void run_patch(uint64_t first, uint64_t count) {
    for (uint64_t op = first; op < first + count; ++op) {
        unsigned page = (unsigned)(op % PAGES), stub = (unsigned)(op / PAGES % STUBS), value = stub_value(op);
        patch_stub(stub_at(space.stubs_write, page, stub), value);
        unsigned char *run = stub_at(space.stubs_run, page, stub);
        publish(run, 8);
        unsigned got = ((Function)(void *)run)(0);
        if (got != value) wrong("patched stub", op, got, value);
        for (unsigned which = 0; which < 3; ++which) {
            got = ((Function)(void *)adder_at(space.adders_run, page, which))((unsigned)op);
            if (got != (unsigned)op + space.adds) wrong("unchanged function", op, got, (unsigned)op + space.adds);
        }
    }
}

static atomic_int helper_stop;
static pthread_t helper;
static atomic_ullong helper_calls;

static void *call_adders(void *unused) {
    (void)unused;
    unsigned long long calls = 0;
    while (!atomic_load_explicit(&helper_stop, memory_order_relaxed)) {
        unsigned page = (unsigned)(calls % PAGES), which = (unsigned)(calls / PAGES % 3);
        unsigned got = ((Function)(void *)adder_at(space.adders_run, page, which))((unsigned)calls);
        if (got != (unsigned)calls + space.adds) wrong("unchanged function (other thread)", calls, got,
                                                       (unsigned)calls + space.adds);
        ++calls;
    }
    atomic_store(&helper_calls, calls);
    return NULL;
}

static void setup_patch_mt(void) {
    setup_patch();
    atomic_store(&helper_stop, 0);
    if (pthread_create(&helper, NULL, call_adders, NULL)) die("pthread_create");
}

static void teardown_patch_mt(void) {
    atomic_store(&helper_stop, 1);
    pthread_join(helper, NULL);
}

// ---- jit.emit ----------------------------------------------------------------------------------

static unsigned char *emit_region;
static unsigned emit_adds;

static void setup_emit(void) { emit_region = map_rwx(EMIT_REGION); }

static void run_emit(uint64_t first, uint64_t count) {
    for (uint64_t op = first; op < first + count; ++op) {
        unsigned char *batch = emit_region + (size_t)(op % (EMIT_REGION / EMIT_BATCH)) * EMIT_BATCH;
        unsigned base = stub_value(op) & 0x7fff;
        for (unsigned f = 0; f < EMIT_BATCH / EMIT_FUNCTION; ++f)
            emit_adds = write_adder(batch + f * EMIT_FUNCTION, EMIT_FUNCTION, 1, base + f);
        publish(batch, EMIT_BATCH);
        for (unsigned f = 0; f < EMIT_BATCH / EMIT_FUNCTION; ++f) {
            unsigned got = ((Function)(void *)(batch + f * EMIT_FUNCTION))(0);
            if (got != base + f + emit_adds) wrong("new function", op, got, base + f + emit_adds);
        }
    }
}

// ---- Harness -------------------------------------------------------------------------------------

typedef struct {
    const char *name;
    void (*setup)(void);
    void (*run)(uint64_t first, uint64_t count);
    void (*teardown)(void);
} Case;

static const Case cases[] = {
    {"jit.patch", setup_patch, run_patch, NULL},
    {"jit.patch-mt", setup_patch_mt, run_patch, teardown_patch_mt},
    {"jit.emit", setup_emit, run_emit, NULL},
    {"jit.dual", setup_dual, run_patch, NULL},
};

static void measure(const Case *c, uint64_t budget_ns, uint64_t warmup) {
    c->setup();
    uint64_t start = now_ns();
    c->run(0, warmup);
    uint64_t warm_ns = now_ns() - start;
    printf("%s-warmup %.1f %llu\n", c->name, (double)warm_ns / (double)warmup, (unsigned long long)warmup);
    // The steady state: batches of growing size until the budget is spent.
    uint64_t done = warmup, ops = 0, batch = 16, spent = 0;
    start = now_ns();
    while (spent < budget_ns) {
        c->run(done, batch);
        done += batch;
        ops += batch;
        spent = now_ns() - start;
        if (batch < 4096) batch *= 2;
    }
    printf("%s %.1f %llu\n", c->name, (double)spent / (double)ops, (unsigned long long)ops);
    fflush(stdout);
    if (c->teardown) c->teardown();
}

int main(int argc, char **argv) {
    uint64_t budget_ms = 200, warmup = 256;
    int opt;
    while ((opt = getopt(argc, argv, "b:w:")) != -1) {
        if (opt == 'b') budget_ms = strtoull(optarg, NULL, 10);
        else if (opt == 'w') warmup = strtoull(optarg, NULL, 10);
        else {
            fprintf(stderr, "usage: jit [-b BUDGET_MS] [-w WARMUP] CASE...\n");
            return 2;
        }
    }
    if (!warmup) warmup = 1;
    for (int i = optind; i < argc; ++i) {
        const Case *c = NULL;
        for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); ++k)
            if (!strcmp(cases[k].name, argv[i])) c = &cases[k];
        if (!c) {
            fprintf(stderr, "jit: unknown case %s\n", argv[i]);
            return 2;
        }
        measure(c, budget_ms * 1000000u, warmup);
    }
    return 0;
}
