// Static AArch64 guest. Keep the measured loops identical on an arm64 Darwin host.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

extern uint64_t fields(uint64_t *p, long n);
extern uint64_t indexed(uint64_t *p, long n, long index);
extern uint64_t transfer(uint64_t *p, long n);
extern void pair_copy(uint64_t *p, long n);
extern int compare_bytes(const void *a, const void *b, size_t n);

#ifdef __APPLE__
#define LABEL(name) "_" #name
#else
#define LABEL(name) #name
#endif
#define LOOP(name) ".p2align 6\n" LABEL(name) ": 1:\n"
__asm__(".text\n"
        LOOP(fields)
        "ldr x3, [x0]\nldr x4, [x0, #8]\nldr x5, [x0, #16]\nldr x6, [x0, #24]\n"
        "subs x1, x1, #1\nb.ne 1b\nadd x0, x3, x4\nadd x0, x0, x5\nadd x0, x0, x6\nret\n"
        LOOP(indexed)
        "ldr x3, [x0, x2, lsl #3]\nsubs x1, x1, #1\nb.ne 1b\nmov x0, x3\nret\n"
        LOOP(transfer)
        "ldr x3, [x0]\nstr x3, [x0, #16]\nldr x4, [x0, #8]\nstr x4, [x0, #24]\n"
        "subs x1, x1, #1\nb.ne 1b\nmov x0, x4\nret\n"
        LOOP(pair_copy)
        "ldp x5, x3, [x0]\nstp x5, x3, [x0, #16]\nsubs x1, x1, #1\nb.ne 1b\nret\n"
        LOOP(compare_bytes)
        "cbz x2, 2f\nldrb w3, [x0]\nsub x2, x2, #1\nldrb w4, [x1]\n"
        "add x0, x0, #1\nadd x1, x1, #1\ncmp w3, w4\nb.eq 1b\n"
        "sub w0, w3, w4\nret\n2: mov w0, #0\nret\n");

#ifndef __APPLE__
#include <ucontext.h>
extern uint64_t reg_test(uint64_t a, uint64_t b), reverse_count(uint64_t a);
extern uint64_t step(uint64_t *fields), step_mid(uint64_t *fields, uint64_t unused, uint64_t cur, uint64_t end);
extern char step_store[], step_load[];
extern void pop_two(uint64_t *top);
extern char second_pop[];
extern uint64_t stack_run(uint64_t a, uint64_t b);
extern uint64_t range_test(uint64_t a, uint64_t b), range_mid(uint64_t a, uint64_t b);
extern uint64_t metadata(const uint8_t *p), meta_mid(const uint8_t *p, uint64_t v);
extern uint64_t bit_test(const uint32_t *p, unsigned bit), stack_pair(uint64_t a, uint64_t b);
extern const uint64_t *scan_two(const uint64_t *p, uint64_t key, uint64_t bias, uint64_t *out);
extern char meta_fault[], bit_fault[], scan_two_pc[], indirect_fault[];
extern uint64_t indirect(const uint8_t **p);
extern char update_store[], cursor_load[], cursor_store[];
extern uint64_t update(uint64_t *p), update_mid(uint64_t *p, uint64_t v);
extern uint64_t cursor(uint64_t **out, uint64_t *p);
extern uint64_t alias_update(uintptr_t *p);
extern char adjust_pc[];
extern uint64_t adjust(uint64_t *p), adjust_middle(uint64_t *p, uint64_t value);
extern void fault_pair(uint64_t *p);
extern char pair_pc[], compare_pc[];
extern void fault_compare(void *p);
extern void fault_load(uint64_t *p), fault_store(uint64_t *p);
extern char second_load[], second_store[], fault_return[];
extern uint64_t aliases(uint64_t **p);
extern long widths(uint64_t *p);
__asm__(".text\n"
        ".p2align 6\n"
        ".p2align 6\n"
        "reverse_count: rbit w1, w0; clz w0, w1; orr x0, x0, x1, lsl #32; ret\n"
        "reg_test: lsrv w2, w0, w1; lslv w3, w2, w1; ands w3, w3, w0; b.eq 2f\n"
        "madd w0, w2, w1, w3; cmp w0, #10; b.hi 2f; subs w0, w0, w1; ret\n"
        "2: mov x0, #-1; ret\n"
        ".p2align 6\n"
        "step: ldp x2, x3, [x0, #8]\n"
        "step_mid: mov x1, x0; cmp x2, x3; b.eq 1f; add x0, x2, #1\n"
        "step_store: str x0, [x1, #8]\n"
        "step_load: ldrb w0, [x2]; ret\n"
        "1: mov x0, #-1; ret\n"
        ".p2align 6\n"
        "pop_two: mov x9, sp; mov sp, x0; mov x5, #55; mov x6, #66\n"
        "ldp x3, x4, [sp], #16\n"
        "second_pop: ldp x5, x6, [sp], #16; brk #0\n"
        ".p2align 6\n"
        "stack_run: stp x0, x1, [sp, #-48]!; stp x1, x0, [sp, #16]; stp x0, xzr, [sp, #32]\n"
        "ldp x3, x4, [sp, #32]; ldp x6, x7, [sp, #16]; ldp x1, x2, [sp], #48\n"
        "add x0, x3, x4; add x0, x0, x7; sub x0, x0, x6; add x0, x0, x1; sub x0, x0, x2; ret\n"
        ".p2align 6\n"
        "range_test: and w0, w0, #255\n"
        "range_mid: add w1, w1, #3; cmp w0, #32; b.lo 1f; add x0, x0, x1; ret\n"
        "1: sub x0, x0, x1; ret\n"
        "indirect: ldr x1, [x0]\n"
        "indirect_fault: ldurb w1, [x1, #-1]; mov x0, x1; ret\n"
        "metadata: mov x2, #99; ldurb w1, [x0, #-1]\n"
        "meta_mid: ldurh w3, [x0, #-3]\n"
        "meta_fault: ldr w2, [x0]; add x0, x1, x3; add x0, x0, x2; ret\n"
        "bit_test: mov x2, #99\n"
        "bit_fault: ldr w2, [x0]; lsrv w2, w2, w1; tbnz w2, #0, 1f; mov x0, x2; ret\n"
        "1: add x0, x2, #17; ret\n"
        "stack_pair: stp x1, x0, [sp, #-16]!; ldp x0, x1, [sp], #16; sub x0, x0, x1; ret\n"
        ".p2align 6\n"
        "scan_two: scan_two_pc: ldr x4, [x0]; eor x5, x4, x1; add x6, x4, x2; add x7, x5, x2\n"
        "bic x4, x6, x4; bic x5, x7, x5; orr x4, x4, x5; tst x4, #0x8080808080808080\n"
        "b.ne 2f; add x0, x0, #8; b scan_two_pc\n"
        "2: mrs x8, nzcv; stp x4, x5, [x3]; stp x6, x7, [x3, #16]; str x8, [x3, #32]; ret\n"
        "update: ldr x1, [x0]\n"
        "update_mid: sub x1, x1, #1\n"
        "update_store: str x1, [x0]; mov x0, x1; ret\n"
        "cursor: add x2, x1, #8\n"
        "cursor_store: str x2, [x0]\n"
        "cursor_load: ldrb w0, [x1]; ret\n"
        "alias_update: ldr x0, [x0]; add x0, x0, #1; str x0, [x0]; ret\n"
        "adjust: mov x1, #99\n"
        "adjust_pc: ldr x1, [x0]\n"
        "adjust_middle: add w1, w1, #1; mov x0, x1; ret\n"
        "fault_compare: mov x4, #11; cmp x4, x4\n"
        "compare_pc: ldrb w4, [x0]; cmp w4, w1; b.ne fault_return; ret\n"
        "fault_pair: mov x5, #11\nmov x3, #33\n"
        "pair_pc: ldp x5, x3, [x0, #-8]\nret\n"
        "fault_load: mov x4, #99\nldr x3, [x0]\n"
        "second_load: ldr x4, [x0, #8]\nret\n"
        "fault_store: mov x3, #77\nstr x3, [x0]\n"
        "second_store: str x3, [x0, #8]\n"
        "fault_return: ret\n"
        "aliases: ldr x0, [x0]\nldr x0, [x0, #8]\nret\n"
        "widths: str xzr, [x0]\nmov x1, #-1\nstrb w1, [x0]\nstrh w1, [x0, #2]\n"
        "str w1, [x0, #4]\nldrb w2, [x0]\nldrh w3, [x0, #2]\nldr w4, [x0, #4]\n"
        "ldr xzr, [x0]\nadd x0, x2, x3\nadd x0, x0, x4\nret\n");

static volatile sig_atomic_t caught;
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    if (m->pc == (uintptr_t)second_load && m->regs[3] == 42 && m->regs[4] == 99 &&
        (uintptr_t)info->si_addr == m->regs[0] + 8) caught = 1;
    else if (m->pc == (uintptr_t)second_store && m->regs[3] == 77 &&
             (uintptr_t)info->si_addr == m->regs[0] + 8) caught = 2;
    else if (m->pc == (uintptr_t)compare_bytes + 12 && m->regs[3] == 42 &&
             (uintptr_t)info->si_addr == m->regs[1] && m->regs[2] == 0) caught = 3;
    else if (m->pc == (uintptr_t)pair_pc && m->regs[5] == 11 && m->regs[3] == 33 &&
             (uintptr_t)info->si_addr == m->regs[0]) caught = 4;
    else if (m->pc == (uintptr_t)compare_pc && m->regs[4] == 11 &&
             ((m->pstate >> 28) & 15u) == 6 && (uintptr_t)info->si_addr == m->regs[0]) caught = 5;
    else if (m->pc == (uintptr_t)adjust_pc && m->regs[1] == 99 &&
             (uintptr_t)info->si_addr == m->regs[0]) caught = 6;
    else if (m->pc == (uintptr_t)update_store && m->regs[1] == 122 &&
             (uintptr_t)info->si_addr == m->regs[0]) caught = 7;
    else if (m->pc == (uintptr_t)cursor_load && m->regs[2] == m->regs[1] + 8 &&
             (uintptr_t)info->si_addr == m->regs[1]) caught = 8;
    else if (m->pc == (uintptr_t)cursor_store && m->regs[2] == m->regs[1] + 8 &&
             (uintptr_t)info->si_addr == m->regs[0]) caught = 9;
    else if (m->pc == (uintptr_t)meta_fault && m->regs[1] == 42 && m->regs[2] == 99 &&
             m->regs[3] == 513 && (uintptr_t)info->si_addr == m->regs[0]) caught = 10;
    else if (m->pc == (uintptr_t)bit_fault && m->regs[2] == 99 &&
             (uintptr_t)info->si_addr == m->regs[0]) caught = 11;
    else if (m->pc == (uintptr_t)scan_two_pc && (uintptr_t)info->si_addr == m->regs[0] &&
             m->regs[4] == 0 && m->regs[5] == 0 && m->regs[6] == UINT64_C(0x3030303030303030) &&
             m->regs[7] == m->regs[6] && ((m->pstate >> 28) & 15u) == 4) caught = 12;
    else if (m->pc == (uintptr_t)indirect_fault &&
             (uintptr_t)info->si_addr == m->regs[1] - 1) caught = 13;
    else if (m->pc == (uintptr_t)step_store && m->regs[0] == m->regs[2] + 1 &&
             (uintptr_t)info->si_addr == m->regs[1] + 8) caught = 14;
    else if (m->pc == (uintptr_t)step_load && m->regs[0] == m->regs[2] + 1 &&
             (uintptr_t)info->si_addr == m->regs[2]) caught = 15;
    else if (m->pc == (uintptr_t)second_pop && m->sp == m->regs[0] + 16 &&
             m->regs[3] == 123 && m->regs[4] == 42 && m->regs[5] == 55 && m->regs[6] == 66 &&
             (uintptr_t)info->si_addr == m->sp) {
        m->sp = m->regs[9];
        caught = 16;
    } else _exit(10);
    m->pc = (uintptr_t)fault_return;
}

static int check_pages(void) {
    // The second pop faults with SP inside the inaccessible page.
    static _Alignas(16) unsigned char alternate[65536];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    if (sigaltstack(&stack, NULL)) return 46;
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL)) return 11;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int rw = PROT_READ | PROT_WRITE, flags = MAP_PRIVATE | MAP_ANONYMOUS;
    char *mem = mmap(NULL, page * 2, rw, flags, -1, 0);
    if (mem == MAP_FAILED) return 12;
    uint64_t *p = (uint64_t *)(mem + page) - 1;
    p[0] = 42;
    p[1] = 123;
    if (aliases(&p) != 123 || fields(p, 1) != 165) return 13;
    uint64_t *out = NULL;
    uintptr_t base = (uintptr_t)(mem + 7);
    if (alias_update(&base) != (uintptr_t)(mem + 8) || *(uint64_t *)(mem + 8) != (uintptr_t)(mem + 8)) return 24;
    if (update(p) != 41 || *p != 41 || update_mid(p, 43) != 42 || *p != 42) return 25;
    if (cursor(&out, p) != 42 || out != p + 1) return 26;
    if (reverse_count(0) != 32 || reverse_count(UINT64_C(0x100000004)) != UINT64_C(0x2000000000000002) ||
        reg_test(6, 1) != 8 || reg_test(3, 2) != UINT64_MAX || reg_test(7, 33) != UINT64_MAX) return 45;
    if (stack_run(101, 47) != 209 || range_test(0x11f, 5) != 23 ||
        range_test(0x120, UINT32_MAX) != 34 || range_mid(0x120, 5) != 0x128) return 39;
    uint64_t f[3] = {0, (uintptr_t)p, (uintptr_t)(p + 1)};
    if (step(f) != 42 || f[1] != (uintptr_t)p + 1) return 40;
    if (step_mid(f, 0, 0, 0) != UINT64_MAX || f[1] != (uintptr_t)p + 1) return 41;
    f[1] = (uintptr_t)&f[1];
    if (step(f) != (uint8_t)((uintptr_t)&f[1] + 1)) return 42;
    p[2] = (uintptr_t)p;
    p[3] = 0;
    if (mprotect(p + 1, page, PROT_NONE)) return 14;
    p[-1] = 123;
    pop_two(p - 1);
    if (caught != 16) return 47;
    f[1] = (uintptr_t)(p + 1);
    f[2] = 0;
    step(f);
    if (caught != 15 || f[1] != (uintptr_t)(p + 1) + 1) return 43;
    if (adjust(p) != 43 || adjust_middle(p + 1, UINT32_MAX) != 0) return 22;
    adjust(p + 1);
    if (caught != 6) return 23;
    cursor(&out, p + 1);
    if (caught != 8 || out != p + 2) return 27;
    cursor((uint64_t **)(p + 1), p);
    if (caught != 9) return 28;
    const uint8_t *next = (const uint8_t *)p + 1;
    if (indirect(&next) != 42) return 37;
    next += 8;
    indirect(&next);
    if (caught != 13) return 38;
    if (stack_pair(17, 42) != 25) return 30;
    for (unsigned bit = 0; bit < 64; ++bit) {
        unsigned v = 42u >> (bit & 31);
        if (bit_test((const uint32_t *)p, bit) != v + 17 * (v & 1)) return 31;
    }
    bit_test((const uint32_t *)(p + 1), 1);
    if (caught != 11) return 32;
    p[-1] = UINT64_C(0x2a02010000000000);
    if (metadata((const uint8_t *)p) != 597 || meta_mid((const uint8_t *)p, 1) != 556) return 33;
    *p = p[-1];
    metadata((const uint8_t *)(p + 1));
    if (caught != 10) return 34;
    const uint64_t ones = UINT64_C(0x0101010101010101);
    uint64_t out_regs[5];
    *p = p[-1] = 49 * ones;
    scan_two(p - 1, 0, -ones, out_regs);
    if (caught != 12) return 35;
    for (unsigned i = 0; i < 8; ++i) {
        uint64_t key = i ? 42 * ones : 0;
        *p = 49 * ones ^ ((uint64_t)(49 ^ (i ? 42 : 0)) << (8 * i));
        uint64_t v = *p ^ key, a = (*p - ones) & ~*p, b = (v - ones) & ~v;
        if (scan_two(p - 1, key, -ones, out_regs) != p || out_regs[0] != (a | b) ||
            out_regs[1] != b || out_regs[2] != *p - ones || out_regs[3] != v - ones ||
            out_regs[4] != (((a | b) >> 63) << 31)) return 36;
    }
    *p = 42;
    fault_compare(p + 1);
    if (caught != 5) return 21;
    fault_pair(p + 1);
    if (caught != 4) return 20;
    fault_load(p);
    if (caught != 1) return 15;
    compare_bytes(p, p + 1, 1);
    if (caught != 3 || mprotect(p + 1, page, PROT_READ)) return 16;
    step(p + 1);
    if (caught != 14 || p[2] != (uintptr_t)p) return 44;
    update(p + 1);
    if (caught != 7 || p[1] != 123) return 29;
    fault_store(p);
    if (caught != 2 || *p != 77 || p[1] != 123) return 17;
    if (munmap(p + 1, page) || mmap(p + 1, page, rw, flags | MAP_FIXED, -1, 0) != p + 1) return 18;
    if (fields(p, 1) != 77 || widths(p) != 255L + 65535 + UINT32_MAX || *p != UINT64_C(0xffffffffffff00ff))
        return 19;
    return munmap(mem, page * 2);
}
#endif

static uint64_t now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int main(void) {
#ifndef __APPLE__
    int rc = check_pages();
    if (rc) return rc;
#endif
    static unsigned char a[4096], b[4096];
    a[4095] = 255;
    if (compare_bytes(a, b, 0) || compare_bytes(a, b, 4096) != 255 || compare_bytes(b, a, 4096) != -255)
        return 2;
    uint64_t v[] = {1, 2, 3, 4};
    enum { n = 250000 };
    uint64_t t0 = now();
    if (fields(v, n) != 10) return 3;
    uint64_t t1 = now();
    if (indexed(v, n, 2) != 3) return 4;
    uint64_t t2 = now();
    if (transfer(v, n) != 2 || v[2] != 1 || v[3] != 2) return 5;
    uint64_t t3 = now();
    for (int i = 0; i < 256; ++i)
        if (compare_bytes(a, b, 4095)) return 6;
    uint64_t t4 = now();
    v[2] = v[3] = 0;
    pair_copy(v, n);
    if (v[2] != 1 || v[3] != 2) return 7;
    printf("memory cpu_us fields=%llu indexed=%llu transfer=%llu compare=%llu pair=%llu\n",
           (unsigned long long)((t1 - t0) / 1000), (unsigned long long)((t2 - t1) / 1000),
           (unsigned long long)((t3 - t2) / 1000), (unsigned long long)((t4 - t3) / 1000),
           (unsigned long long)((now() - t4) / 1000));
    return 0;
}
