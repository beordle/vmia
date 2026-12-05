#include <stddef.h>
#include <stdint.h>

#ifndef BATCH_EPOCHS
#define BATCH_EPOCHS 16
#endif
#ifndef BATCH_CALLS
#define BATCH_CALLS 8192
#endif

enum { PAGE = 16384, LEAF_OFFSET = 64, LEAF_BYTES = 8, PROT_RX = 5, PROT_RWX = 7 };
static uint32_t *code;
static unsigned writers[2];
static unsigned lock, phase;
static int seal;
#ifdef BATCH_FAR_BSS
static volatile unsigned char large_bss[144u << 20];
#endif

static long call(unsigned number, uintptr_t a, uintptr_t b, uintptr_t c,
                 uintptr_t d, uintptr_t e, uintptr_t f) {
    register uintptr_t x0 __asm__("x0") = a;
    register uintptr_t x1 __asm__("x1") = b;
    register uintptr_t x2 __asm__("x2") = c;
    register uintptr_t x3 __asm__("x3") = d;
    register uintptr_t x4 __asm__("x4") = e;
    register uintptr_t x5 __asm__("x5") = f;
    register uintptr_t x8 __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return (long)x0;
}

static void stop(unsigned status) __attribute__((noreturn));
static void stop(unsigned status) {
    call(94, status, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static void *mapping(size_t size, unsigned permissions) {
    long address = call(222, 0, size, permissions, 0x22, -1, 0);
    if (address < 0) stop(71);
    return (void *)(uintptr_t)address;
}

static void change_permissions(unsigned first, unsigned count, unsigned permissions) {
    if (call(226, (uintptr_t)code + first * PAGE, count * PAGE, permissions, 0, 0, 0)) stop(72);
}

static void change_writers(size_t offset, size_t bytes, int begin) {
    unsigned first = (unsigned)(offset / PAGE);
    unsigned end = (unsigned)((offset + bytes + PAGE - 1) / PAGE);
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
    unsigned run_start = end;
    for (unsigned page = first; page <= end; ++page) {
        int change = 0;
        if (page < end) {
            unsigned count = writers[page];
            if (!begin && !count) stop(73);
            writers[page] = begin ? count + 1 : count - 1;
            change = begin ? !count : count == 1;
        }
        if (change) {
            if (run_start == end) run_start = page;
        } else if (run_start != end) {
            if (seal) change_permissions(run_start, page - run_start, begin ? PROT_RWX : PROT_RX);
            run_start = end;
        }
    }
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
}

static uint32_t *entry(unsigned page) {
    return code + (page * PAGE + LEAF_OFFSET) / sizeof(uint32_t);
}

static void emit_leaf(unsigned page, unsigned value) {
    uint32_t *target = entry(page);
    __atomic_store_n(target, 0x52800000u | (value << 5), __ATOMIC_RELAXED);
    __atomic_store_n(target + 1, 0xd65f03c0u, __ATOMIC_RELAXED);
    __asm__ volatile("dc cvau, %0; dsb ish; ic ivau, %0; dsb ish; isb" :: "r"(target) : "memory");
}

static unsigned invoke(uint32_t *target) __attribute__((noinline));
static unsigned invoke(uint32_t *target) {
    unsigned result = ((unsigned (*)(void))target)();
    __asm__ volatile("" ::: "memory");
    return result;
}

static void await(unsigned expected) {
    while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) < expected) __asm__ volatile("yield");
}

static void advance(unsigned next) {
    __atomic_store_n(&phase, next, __ATOMIC_RELEASE);
}

static void second_writer(void) {
    for (unsigned i = 1; i <= BATCH_EPOCHS; ++i) {
        unsigned base = (i - 1) * 4;
        await(base + 1);
        change_writers(PAGE + LEAF_OFFSET, LEAF_BYTES, 1);
        advance(base + 2);
        await(base + 3);
        emit_leaf(1, 200 + i);
        change_writers(PAGE + LEAF_OFFSET, LEAF_BYTES, 0);
        advance(base + 4);
    }
}

extern long spawn(void (*function)(void), void *stack);
__asm__(".text\n"
        ".p2align 2\n"
        ".global spawn\n"
        "spawn:\n"
        "str x0, [x1, #-16]!\n"
        "mov x0, #0xf00\n"
        "movk x0, #5, lsl #16\n"
        "mov x8, #220\n"
        "svc #0\n"
        "cbnz x0, 1f\n"
        "ldr x9, [sp], #16\n"
        "blr x9\n"
        "mov x0, #0\n"
        "mov x8, #93\n"
        "svc #0\n"
        "brk #0\n"
        "1: ret\n"
        ".global _start\n"
        "_start: mov x0, sp\n"
        "b run\n");

static void sync_range(uint32_t *start, size_t bytes) {
    uintptr_t first = (uintptr_t)start & ~(uintptr_t)63;
    uintptr_t end = (uintptr_t)start + bytes;
    for (uintptr_t line = first; line < end; line += 64)
        __asm__ volatile("dc cvau, %0" :: "r"(line) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t line = first; line < end; line += 64)
        __asm__ volatile("ic ivau, %0" :: "r"(line) : "memory");
    __asm__ volatile("dsb ish; isb" ::: "memory");
}

static uint32_t mov_result(unsigned value) {
    return 0x52800000u | (value << 5);
}

static void expect_leaf(uint32_t *target, unsigned value) {
    sync_range(target, 8);
    if (invoke(target) != value) stop(79);
}

static unsigned race_go, race_done;

static void racing_writer(unsigned index) {
    uint32_t *target = code + (256 + index * 64) / 4;
    while (!__atomic_load_n(&race_go, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
    for (unsigned value = 1; value <= 100; ++value) {
        __atomic_store_n(target, mov_result(value), __ATOMIC_RELAXED);
        expect_leaf(target, value);
    }
    __atomic_fetch_add(&race_done, 1, __ATOMIC_RELEASE);
}

static void writer_a(void) { racing_writer(0); }
static void writer_b(void) { racing_writer(1); }

static void race_writers(void) {
    for (unsigned index = 0; index < 2; ++index) {
        uint32_t *target = code + (256 + index * 64) / 4;
        target[0] = mov_result(0);
        target[1] = 0xd65f03c0u;
        expect_leaf(target, 0);
        unsigned char *stack = mapping(65536, 3);
        if (spawn(index ? writer_b : writer_a, stack + 65536) < 0) stop(82);
    }
    __atomic_store_n(&race_go, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&race_done, __ATOMIC_ACQUIRE) != 2) __asm__ volatile("yield");
}

static void watch_regions(void) __attribute__((noreturn));
static void watch_regions(void) {
    enum { NEXT_REGION = 1024 / sizeof(uint32_t) };
    uint32_t *first = entry(0);
    uint32_t *second = first + NEXT_REGION;
    uint32_t *edge = code + NEXT_REGION - 1;
    first[0] = mov_result(1);
    first[1] = 0xd65f03c0u; // ret
    second[0] = mov_result(2);
    second[1] = 0xd65f03c0u;
    edge[0] = mov_result(7);
    edge[1] = 0x11000400u; // add w0, w0, #1 (in the next translation region)
    edge[2] = 0xd65f03c0u;
    expect_leaf(first, 1);
    expect_leaf(second, 2);
    sync_range(edge, 12);
    if (invoke(edge) != 8) stop(87);

    // The first store releases the whole 16 KiB watch, so the second store will not trap.
    // Both translations must have been invalidated, even though no explicit cache flush follows.
    __atomic_store_n(first, mov_result(3), __ATOMIC_RELAXED);
    __atomic_store_n(second, mov_result(4), __ATOMIC_RELAXED);
    if (invoke(second) != 4 || invoke(first) != 3) stop(88);
    static const char text[] = "JIT regions: fallthrough and whole-page write watch OK\n";
    call(64, 1, (uintptr_t)text, sizeof(text) - 1, 0, 0, 0);
    stop(0);
}

static void adversarial(void) __attribute__((noreturn));
static void adversarial(void) {
    uint32_t *leaf = entry(0);
    emit_leaf(0, 1);
    expect_leaf(leaf, 1);
    *(volatile unsigned char *)((unsigned char *)leaf + 1) = 1;
    expect_leaf(leaf, 9);
    *(volatile uint16_t *)leaf = (uint16_t)mov_result(13);
    expect_leaf(leaf, 13);
    uint64_t pair = ((uint64_t)0xd65f03c0u << 32) | mov_result(17);
    __asm__ volatile("str %1, [%0]" :: "r"(leaf), "r"(pair) : "memory");
    expect_leaf(leaf, 17);
    uint32_t desired = mov_result(19);
    __asm__ volatile("1: ldaxr w9, [%0]; stlxr w10, %w1, [%0]; cbnz w10, 1b"
                     :: "r"(leaf), "r"(desired) : "x9", "x10", "memory");
    expect_leaf(leaf, 19);

    uint32_t *cross = code + PAGE / 4 - 1;
    cross[0] = mov_result(23);
    cross[1] = 0xd65f03c0u;
    expect_leaf(cross, 23);
    uint64_t low = ((uint64_t)mov_result(29) << 32) | 0xd503201fu;
    uint64_t high = ((uint64_t)0xd503201fu << 32) | 0xd65f03c0u;
    __asm__ volatile("stp %1, %2, [%0]" :: "r"(cross - 1), "r"(low), "r"(high) : "memory");
    expect_leaf(cross, 29);
    uint32_t vector[4] __attribute__((aligned(16))) = {0xd503201fu, mov_result(31), 0xd65f03c0u, 0xd503201fu};
    __asm__ volatile("ldr q0, [%1]; str q0, [%0]" :: "r"(cross - 1), "r"(vector) : "v0", "memory");
    expect_leaf(cross, 31);

    int pipes[2];
    if (call(59, (uintptr_t)pipes, 0, 0, 0, 0, 0)) stop(80);
    pair = ((uint64_t)0xd65f03c0u << 32) | mov_result(37);
    if (call(64, pipes[1], (uintptr_t)&pair, 8, 0, 0, 0) != 8 ||
        call(63, pipes[0], (uintptr_t)leaf, 8, 0, 0, 0) != 8) stop(81);
    expect_leaf(leaf, 37);
    call(57, pipes[0], 0, 0, 0, 0, 0);
    call(57, pipes[1], 0, 0, 0, 0, 0);

    uint32_t *writer = code + 128 / 4;
    writer[0] = 0xb9000001u; // str w1, [x0]
    writer[1] = 0xd65f03c0u;
    sync_range(writer, 8);
    ((void (*)(uint32_t *, unsigned))writer)(leaf, mov_result(41));
    expect_leaf(leaf, 41);
    race_writers();
    static const char text[] = "RWX watch: scalar, atomic, cross-page pair/SIMD, host read and generated store OK\n";
    call(64, 1, (uintptr_t)text, sizeof(text) - 1, 0, 0, 0);
    stop(0);
}

// The second guest thread runs in the same bank as the first rewrite, never entering a syscall.
static void precise_reads(void) __attribute__((noreturn));
static void precise_reads(void) {
    static const char backing[] = "jit-readback";
    long fd = call(279, (uintptr_t)backing, 1, 0, 0, 0, 0);
    if (fd < 0 || call(46, fd, 2 * PAGE, 0, 0, 0, 0)) stop(90);
    long rw = call(222, 0, 2 * PAGE, 3, 1, fd, 0);
    long rx = call(222, 0, 2 * PAGE, 5, 1, fd, 0);
    if (rw < 0 || rx < 0 || rw == rx || call(57, fd, 0, 0, 0, 0, 0)) stop(91);
    uint32_t *writer = (uint32_t *)(uintptr_t)rw;
    uint32_t *reader = (uint32_t *)(uintptr_t)rx;
    emit_leaf(0, 40);
    writer[0] = mov_result(41);
    writer[1] = 0xd65f03c0u;
    writer[PAGE / 4] = mov_result(42);
    writer[PAGE / 4 + 1] = 0xd65f03c0u;
    // Publish the initial instructions for native AArch64 as well as VMIA.
    __asm__ volatile("dc cvau, %0; dc cvau, %1; dsb ish; ic ivau, %2; ic ivau, %3; dsb ish; isb" ::
                     "r"(writer), "r"(writer + PAGE / 4), "r"(reader), "r"(reader + PAGE / 4) : "memory");

    int pipes[2];
    if (call(59, (uintptr_t)pipes, 0, 0, 0, 0, 0)) stop(92);
    expect_leaf(entry(0), 40);
    expect_leaf(reader, 41);
    expect_leaf(reader + PAGE / 4, 42);
    uint32_t payload[2] = {0xabcd, 0x1234};
    uint32_t data[2];
    struct { uintptr_t base; size_t length; } iov[] = {
        {(uintptr_t)&data[0], 4}, {(uintptr_t)&data[1], 4}, {(uintptr_t)(writer + PAGE / 4), 4},
    };
    // The final vector points at code, but short reads only cover the two ordinary buffers.
    for (unsigned n = 0; n < 128; ++n) {
        if (call(64, pipes[1], (uintptr_t)payload, sizeof(payload), 0, 0, 0) != sizeof(payload)) stop(93);
        long count = n & 1 ? call(63, pipes[0], (uintptr_t)data, sizeof(data), 0, 0, 0)
                           : call(65, pipes[0], (uintptr_t)iov, 3, 0, 0, 0);
        if (count != sizeof(data) || data[0] != payload[0] || data[1] != payload[1]) stop(94);
        expect_leaf(entry(0), 40);
        expect_leaf(reader, 41);
        expect_leaf(reader + PAGE / 4, 42);
    }

    payload[0] = mov_result(43);
    payload[1] = mov_result(44);
    if (call(64, pipes[1], (uintptr_t)payload, sizeof(payload), 0, 0, 0) != sizeof(payload) ||
        call(63, pipes[0], (uintptr_t)entry(0), 4, 0, 0, 0) != 4) stop(95);
    iov[0].base = (uintptr_t)writer;
    if (call(65, pipes[0], (uintptr_t)iov, 3, 0, 0, 0) != 4) stop(96);
    sync_range(entry(0), 4);
    __asm__ volatile("dc cvau, %0; dsb ish; ic ivau, %1; dsb ish; isb" :: "r"(writer), "r"(reader) : "memory");
    expect_leaf(entry(0), 43);
    expect_leaf(reader, 44);
    expect_leaf(reader + PAGE / 4, 42);
    // Successive writes to one backing page must leave the other offset warm in an instance.
    iov[0].base = (uintptr_t)writer;
    for (unsigned n = 0; n < 32; ++n) {
        payload[0] = mov_result(45 + n);
        if (call(64, pipes[1], (uintptr_t)payload, 4, 0, 0, 0) != 4 ||
            call(65, pipes[0], (uintptr_t)iov, 3, 0, 0, 0) != 4) stop(97);
        __asm__ volatile("dc cvau, %0; dsb ish; ic ivau, %1; dsb ish; isb" :: "r"(writer), "r"(reader) : "memory");
        expect_leaf(reader, 45 + n);
        expect_leaf(reader + PAGE / 4, 42);
    }

    long ready = call(19, 1, 0, 0, 0, 0, 0); // eventfd2
    long epoll = call(20, 0, 0, 0, 0, 0, 0);
    struct { uint32_t events; uint64_t data; } interest = {
        .events = 1, .data = ((uint64_t)0xd65f03c0u << 32) | mov_result(99),
    };
    if (ready < 0 || epoll < 0 || call(21, epoll, 1, ready, (uintptr_t)&interest, 0, 0)) stop(98);
    expect_leaf(entry(0), 43);
    // The data field of the returned epoll event overwrites the two instructions at the leaf.
    if (call(22, epoll, (uintptr_t)(entry(0) - 2), 1, 0, 0, 0) != 1) stop(99);
    sync_range(entry(0), 8);
    expect_leaf(entry(0), 99);
    struct { int32_t fd; int16_t events, revents; } *polled = (void *)(entry(0) + 4);
    polled->fd = (int32_t)epoll;
    polled->events = 1;
    polled->revents = -1;
    expect_leaf(entry(0), 99);
    uint64_t no_wait[2] = {0};
    if (call(73, (uintptr_t)polled, 1, (uintptr_t)no_wait, 0, 0, 0) != 1 ||
        polled->fd != epoll || polled->events != 1 || polled->revents != 1) stop(100);
    static const char text[] = "JIT reads: hot ordinary buffers, exact RWX and shared alias updates OK\n";
    call(64, 1, (uintptr_t)text, sizeof(text) - 1, 0, 0, 0);
    stop(0);
}

static const uint32_t reclaim_loop[] = {
    0x52800021u, // mov w1, #1
    0x889ffc01u, // stlr w1, [x0]
    0xd503203fu, // yield
    0x17ffffffu, // b to yield
};

static unsigned reclaim_started;

static void reclaim_spinner(void) {
    ((void (*)(unsigned *))entry(1))(&reclaim_started);
}

static void reclaim(void) __attribute__((noreturn));
static void reclaim(void) {
    unsigned char *stack = mapping(65536, 3);
    size_t words = sizeof(reclaim_loop) / sizeof(reclaim_loop[0]);
    uint32_t *spinner = entry(1);
    for (size_t word = 0; word < words; ++word) spinner[word] = reclaim_loop[word];
    sync_range(spinner, words * sizeof(*spinner));
    if (spawn(reclaim_spinner, stack + 65536) < 0) stop(85);
    while (!__atomic_load_n(&reclaim_started, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
    for (unsigned i = 1; i <= 4096; ++i) {
        emit_leaf(0, i);
        if (invoke(entry(0)) != i) stop(86);
    }
    static const char text[] = "JIT reclaim: rewrites and a running translation OK\n";
    call(64, 1, (uintptr_t)text, sizeof(text) - 1, 0, 0, 0);
    stop(0);
}

__attribute__((used, noreturn)) static void run(uintptr_t *stack) {
#ifdef BATCH_FAR_BSS
    large_bss[0] = 1;
    large_bss[sizeof(large_bss) - 1] = 2;
#endif
    const char mode = stack[0] > 1 ? *(const char *)stack[2] : 'r';
    seal = mode != 'w';
    code = mapping(2 * PAGE, PROT_RWX);
    if (mode == 'a') adversarial();
    if (mode == 's') watch_regions();
    if (mode == 'p') precise_reads();
    if (mode == 'g') reclaim();
    if (mode == 'u' || mode == 'v') {
        emit_leaf(0, 1);
        if (invoke(entry(0)) != 1) stop(83);
        if (mode == 'v') change_permissions(0, 1, PROT_RX);
        // Deliberately omit cache maintenance after changing the instruction.
        __atomic_store_n(entry(0), mov_result(42), __ATOMIC_RELAXED);
        if (invoke(entry(0)) != 42) stop(84);
        static const char text[] = "RWX watch: unannounced rewrite OK\n";
        call(64, 1, (uintptr_t)text, sizeof(text) - 1, 0, 0, 0);
        stop(0);
    }
    emit_leaf(0, 100);
    emit_leaf(1, 200);
    if (seal) change_permissions(0, 2, PROT_RX);
    if (invoke(entry(0)) != 100 || invoke(entry(1)) != 200) stop(74);
    if (mode == 'x') {
        emit_leaf(0, 999); // Writing after the last writer has closed its lease must fault.
        stop(75);
    }

    unsigned char *stack_base = mapping(65536, 3);
    if (spawn(second_writer, stack_base + 65536) < 0) stop(76);
    uint32_t random = 0x523710a9;
    for (unsigned i = 1; i <= BATCH_EPOCHS; ++i) {
        unsigned base = (i - 1) * 4;
        change_writers(LEAF_OFFSET, PAGE + LEAF_BYTES, 1);
        advance(base + 1);
        await(base + 2);
        emit_leaf(0, 100 + i);
        change_writers(LEAF_OFFSET, PAGE + LEAF_BYTES, 0);
        if (invoke(entry(0)) != 100 + i || invoke(entry(1)) != 199 + i) stop(77);
        advance(base + 3);
        await(base + 4);
        for (unsigned j = 0; j < BATCH_CALLS; ++j) {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            unsigned page = random & 1;
            if (invoke(entry(page)) != (page ? 200 : 100) + i) stop(78);
        }
    }
    static const char text[] = "batch JIT: overlapping writers, permission transitions and hot calls OK\n";
    call(64, 1, (uintptr_t)text, sizeof(text) - 1, 0, 0, 0);
    stop(0);
}
