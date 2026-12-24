// The user-mode work of a Darwin arm64 program that needs no file of macOS (as tests/linux's
// darwin_bare.c): what the cross engine makes of its loads and stores. Each line is a kernel's name and
// the nanoseconds the best of its rounds took. Built and run as tests/perf/README.md says.
#include <stdint.h>

static uint64_t call(uint64_t number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d,
                      x4 __asm__("x4") = e, x5 __asm__("x5") = f, x16 __asm__("x16") = number;
    __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16)
                     : "cc", "memory", "x6", "x7", "x17");
    return x0;
}

enum { SYS_exit = 1, SYS_write = 4, SYS_mprotect = 74, SYS_mmap = 197 };
enum { WORDS = 1 << 15, REGIONS = 24, NODES = 1 << 14, SIDE = 48 };

static uint64_t now(void) { // the counter, whose rate it says itself
    uint64_t t, hz;
    __asm__ volatile("isb\n mrs %0, cntvct_el0\n mrs %1, cntfrq_el0" : "=r"(t), "=r"(hz));
    return hz ? t / hz * 1000000000u + t % hz * 1000000000u / hz : 0;
}

static void *map(uint64_t size) { return (void *)call(SYS_mmap, 0, size, 3, 0x1002, ~0ull, 0); }

static uint64_t *words, *others, *constants, *region[REGIONS];
static double *left, *right, *product;
typedef struct Node { struct Node *next; uint64_t value, pad[2]; } Node;
static Node *nodes;
static uint64_t sum;

// One array, one word after the other.
static void sequential(void) {
    uint64_t s = 0;
    for (int k = 0; k < 40; ++k)
        for (uint64_t i = 0; i < WORDS; ++i) words[i] += s, s ^= words[i];
    sum += s;
}
// A list whose nodes lie about.
static void chase(void) {
    uint64_t s = 0;
    const Node *n = nodes;
    for (int i = 0; i < 1000000; ++i) s += n->value, n = n->next;
    sum += s;
}
// Many mappings at once, as a program's heap, stack, images and shared cache are.
static void scattered(void) {
    uint64_t s = 0;
    for (uint64_t i = 0; i < 1000000; ++i) {
        uint64_t *r = region[i % REGIONS];
        s += r[(i * 97) & 1023];
        r[(i * 31) & 1023] = s;
    }
    sum += s;
}
// The same over all of them: more pages than the software TLB has entries.
static void wide(void) {
    uint64_t s = 0;
    for (uint64_t i = 0; i < 1000000; ++i) {
        uint64_t *r = region[i % REGIONS];
        s += r[(i * 40503) & 0x1ffff];
        r[(i * 30011) & 0x1ffff] = s;
    }
    sum += s;
}
// Constants beside a table that is written: memory the program may only read is of no extent.
static void constant(void) {
    uint64_t s = 0;
    for (int k = 0; k < 40; ++k)
        for (uint64_t i = 0; i < WORDS; ++i) s += constants[i], words[s & 1023] = s;
    sum += s;
}
// Vector loads and stores.
static void vectors(void) {
    typedef uint64_t V __attribute__((vector_size(16)));
    for (int k = 0; k < 200; ++k)
        for (uint64_t i = 0; i < WORDS / 2; i += 2) {
            V a = ((V *)words)[i], b = ((V *)words)[i + 1];
            ((V *)others)[i] = a + b;
            ((V *)others)[i + 1] = a ^ b;
        }
    sum += others[5];
}
// Floating point: every load and store of a double beside arithmetic.
static void matrix(void) {
    for (int k = 0; k < 8; ++k)
        for (int i = 0; i < SIDE; ++i)
            for (int j = 0; j < SIDE; ++j) {
                double s = 0;
                for (int l = 0; l < SIDE; ++l) s += left[i * SIDE + l] * right[l * SIDE + j];
                product[i * SIDE + j] = s;
            }
    sum += (uint64_t)product[7];
}
// Calls: frames pushed and popped.
__attribute__((noinline)) static uint64_t fib(uint64_t n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
static void calls(void) { sum += fib(27); }
// Compares, exchanges and branches.
__attribute__((noinline)) static void sort(uint64_t *a, int64_t lo, int64_t hi) {
    while (lo < hi) {
        uint64_t pivot = a[(lo + hi) / 2];
        int64_t i = lo, j = hi;
        while (i <= j) {
            while (a[i] < pivot) ++i;
            while (a[j] > pivot) --j;
            if (i <= j) {
                uint64_t t = a[i];
                a[i++] = a[j], a[j--] = t;
            }
        }
        sort(a, lo, j);
        lo = i;
    }
}
static void sorting(void) {
    uint64_t seed = 1;
    for (int i = 0; i < WORDS; ++i) others[i] = seed = seed * 6364136223846793005ull + 1;
    sort(others, 0, WORDS - 1);
    sum += others[1];
}

static void line(const char *name, uint64_t v) {
    char text[64], digits[24];
    int n = 0, d = 0;
    while (name[n]) text[n] = name[n], ++n;
    text[n++] = ' ';
    do digits[d++] = (char)('0' + v % 10); while (v /= 10);
    while (d) text[n++] = digits[--d];
    text[n++] = '\n';
    call(SYS_write, 1, (uint64_t)text, (uint64_t)n, 0, 0, 0);
}

static void measure(const char *name, void (*kernel)(void)) {
    uint64_t best = ~0ull;
    for (int round = 0; round < 15; ++round) {
        uint64_t t = now();
        kernel();
        t = now() - t;
        if (t < best) best = t;
    }
    line(name, best);
}

__attribute__((used, noinline)) static void start(void) {
    words = map(WORDS * 8), others = map(WORDS * 8), nodes = map(NODES * sizeof(Node));
    left = map(SIDE * SIDE * 8), right = map(SIDE * SIDE * 8), product = map(SIDE * SIDE * 8);
    for (int i = 0; i < REGIONS; ++i) region[i] = map(1 << 20); // each on 2^20 bytes of its own
    for (int i = 0; i < SIDE * SIDE; ++i) left[i] = i * 0.5, right[i] = 1.0 / (i + 1);
    for (uint32_t i = 0; i < NODES; ++i) { // a cycle through all of them
        nodes[i].value = i;
        nodes[i].next = &nodes[(i * 5u + 3u) % NODES];
    }
    constants = map(WORDS * 8);
    for (int i = 0; i < WORDS; ++i) constants[i] = (uint64_t)i * 0x9e3779b97f4a7c15u;
    call(SYS_mprotect, (uint64_t)constants, WORDS * 8, 1, 0, 0, 0);
    measure("sequential", sequential);
    measure("chase", chase);
    measure("scattered", scattered);
    measure("wide", wide);
    measure("constant", constant);
    measure("vectors", vectors);
    measure("matrix", matrix);
    measure("calls", calls);
    measure("sort", sorting);
    call(SYS_exit, sum == 1, 0, 0, 0, 0, 0);
}

__asm__(".text\n .global _start\n _start:\n mov x0, sp\n and sp, x0, #-16\n b start\n");
