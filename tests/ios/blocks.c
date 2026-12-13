// Static Linux AArch64 guest. Compare a straight-line chain with the same
// operations reached through direct branches to two other translation units.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern uint64_t straight(uint64_t n, uint64_t v, uint64_t m);
extern uint64_t nearby(uint64_t n, uint64_t v, uint64_t m);
extern uint64_t linked(uint64_t n, uint64_t v, uint64_t m);
extern uint64_t edges(void);

#define FIRST "eor x1, x1, x1, lsr #30; mul x1, x1, x2; add x1, x1, #3\n"
#define SECOND "eor x1, x1, x1, lsr #27; mul x1, x1, x2; sub x1, x1, #1\n"
#define THIRD "eor x1, x1, x1, lsr #31; add x1, x1, x2\n"
#define END_LOOP "subs x0, x0, #1; b.ne 1b; mov x0, x1; ret\n"
__asm__(".text\n"
        ".p2align 10\n"
        "straight: 1:\n" FIRST SECOND THIRD END_LOOP
        ".p2align 10\n"
        "nearby: 1:\n" FIRST "b 2f; brk #0\n"
        "2:\n" SECOND "b 3f; brk #0\n"
        "3:\n" THIRD END_LOOP
        ".p2align 10\n"
        "linked: 1:\n" FIRST "b 2f\n"
        ".p2align 10\n"
        "2:\n" SECOND "b 3f\n"
        ".p2align 10\n"
        "3:\n" THIRD END_LOOP
        ".p2align 10\n"
        "edges: mov x0, #1; mov x1, #2; cmp x0, x1; b.ge 9f\n"
        "   add x0, x0, #1; add x0, x0, x0; b 4f\n"
        "   sub x0, x0, #3\n"
        "4: mul w0, w0, w0; add x0, x0, #1; b 5f\n"
        ".p2align 10\n"
        "5: sub w0, w0, #18; add w0, w0, #0; b 6f\n"
        ".p2align 10\n"
        "6: add x2, x0, #1; sub x2, x2, #1; cmp x0, x2; b.ne 9f\n"
        "   mov x3, #0xffffffff; cmp w3, wzr; b.ge 9f; cmp x0, x3; b.ne 9f; ret\n"
        "9: brk #0\n");

// Enter the middle of a block, exercise forward/backward exits, both
// operand orders, W zero extension, and simultaneous live destinations.
extern int block_edges(const uint64_t *p);
__asm__(".text\n"
        ".p2align 10\n"
        "block_edges: mov x1, #0; mov x2, #17; mov x3, #2\n"
        "1: ldrb w4, [x0, x1]; cmp w4, w2; b.ne 9f\n"
        "   subs x3, x3, #1; b.ne 1b; b.cc 9f\n"
        "   ldr x4, [x0]; cmp x2, x4; b.hs 9f; b.pl 9f; b.vc 9f\n"
        "   ldr x4, [x0]; cmp x4, x4; b.ne 9f\n"
        "   ldr xzr, [x0]; cmp xzr, x2; b.hs 9f\n"
        "   mov x4, x2; cmp x4, #17; b.ne 9f; b 2f\n"
        "   ldr w4, [x0]\n"
        "2: cmp w4, w2; b.ne 9f; b 3f\n"
        "   cmp xzr, x2\n"
        "3: b.ne 9f; mov x1, #-1; mov x2, #5; mov x3, #7\n"
        "   mov w4, w1; mov w5, w2; mov w6, w3; mov w1, w4; mov w2, w6; mov w3, w5; b 4f\n"
        "4: mov x7, #0xffffffff; cmp x1, x7; b.ne 9f; cmp x2, #7; b.ne 9f; cmp x3, #5; b.ne 9f\n"
        "   mov x5, x3; mov x5, x2; mov x6, x5; cmp x6, #7; b.ne 9f\n"
        "   mov x7, x3; b 5f; mov x7, x2\n"
        "5: mov x8, x7; mov x9, x8; cmp x9, #5; b.ne 9f; mov w0, #1; ret\n"
        "9: mov w0, #0; ret\n");

static int check_rotates(void) {
    for (uint64_t i = 1; i <= 128; ++i) {
        uint64_t src = i * UINT64_C(0x9e3779b97f4a7c15), a, b;
        __asm__ volatile("ror %w0, %w2, #17; eor %w0, %w0, %w2, ror #1; eor %w1, %w0, %w2, lsr #31"
                         : "=&r"(a), "=r"(b) : "r"(src));
        uint32_t w = (uint32_t)src, t = (w >> 17 | w << 15) ^ (w >> 1 | w << 31);
        if (a != t || b != (t ^ (w >> 31))) return 21;
        a = src;
        __asm__ volatile("ror %0, %0, #0; eor %0, %0, %0, ror #63; eor %0, %0, %0, lsr #9" : "+r"(a));
        uint64_t x = src ^ (src << 1 | src >> 63);
        if (a != (x ^ (x >> 9))) return 22;
        __asm__ volatile("ror %0, %1, #7; eor %0, %0, %1, ror #19; eor %1, %0, %1, lsr #3"
                         : "=&r"(a), "+r"(src));
        uint64_t orig = i * UINT64_C(0x9e3779b97f4a7c15);
        x = (orig >> 7 | orig << 57) ^ (orig >> 19 | orig << 45);
        if (a != x || src != (x ^ (orig >> 3))) return 23;
    }
    return 0;
}

// Both hot edges are unconditional and cross a unit. A signal must see the
// committed x0 for its interruption PC and may redirect the continuation.
extern void spin(_Atomic int *flag);
extern void spin_local(_Atomic int *flag);
extern char even_pc[], odd_pc[], local_pc[], resume_pc[];
__asm__(".text\n"
        ".p2align 10\n"
        "spin: mov x2, x0; mov x0, #0; mov w1, #1; stlr w1, [x2]\n"
        "even_pc: add x0, x0, #1; b odd_pc\n"
        ".p2align 10\n"
        "odd_pc: sub x0, x0, #1; b even_pc\n"
        "resume_pc: ret\n"
        ".p2align 10\n"
        "spin_local: mov w3, #1; cmp w3, wzr; stlr w3, [x0]\n"
        "local_pc: ldr w3, [x0]; cmp w3, wzr; b.ne local_pc; brk #0\n");

static _Atomic int ready;
static volatile sig_atomic_t caught;

static void interrupt(int sig, siginfo_t *info, void *context) {
    (void)sig;
    (void)info;
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    int zero = m->pc == (uintptr_t)even_pc || m->pc == (uintptr_t)odd_pc + 4;
    int one = m->pc == (uintptr_t)odd_pc || m->pc == (uintptr_t)even_pc + 4;
    if (m->pc >= (uintptr_t)local_pc && m->pc <= (uintptr_t)local_pc + 8) {
        if (m->regs[3] != 1 || ((m->pstate >> 28) & 15u) != 2) _exit(24);
        caught = 2;
    } else {
        if ((!zero && !one) || m->regs[0] != (uint64_t)one) _exit(5);
        caught = 1;
    }
    m->pc = (uintptr_t)resume_pc;
}

static void *kick(void *arg) {
    long tid = *(long *)arg;
    while (!atomic_load(&ready)) {}
    usleep(10000);
    if (syscall(SYS_tgkill, getpid(), tid, SIGUSR1)) _exit(6);
    return NULL;
}

static int check_interrupt(void) {
    long tid = syscall(SYS_gettid);
    pthread_t sender;
    struct sigaction action = {.sa_sigaction = interrupt, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL) || pthread_create(&sender, NULL, kick, &tid)) return 7;
    alarm(10);
    spin(&ready);
    alarm(0);
    if (pthread_join(sender, NULL) || caught != 1) return 1;
    atomic_store(&ready, 0);
    if (pthread_create(&sender, NULL, kick, &tid)) return 7;
    alarm(10);
    spin_local(&ready);
    alarm(0);
    return pthread_join(sender, NULL) || caught != 2;
}

// Replace the destination while retaining the same guest entry and branch.
static int check_republish(void) {
    size_t len = (size_t)sysconf(_SC_PAGESIZE);
    uint32_t *code = mmap(NULL, 2 * len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) return 8;
    uint32_t *to = code + len / 4;
    code[0] = 0x91000400; // add x0, x0, #1
    code[len / 4 - 1] = 0x91000400; // add x0, x0, #1 then fall through into the replaced page
    code[1] = 0x14000000u | (uint32_t)(len / 4 - 1); // b to
    __builtin___clear_cache((char *)code, (char *)to);
    if (mprotect(code, len, PROT_READ | PROT_EXEC)) return 9;
    for (unsigned v = 1; v <= 4; ++v) {
        if (mprotect(to, len, PROT_READ | PROT_WRITE)) return 10;
        to[0] = 0x91000000u | (v << 10); // add x0, x0, #v
        to[1] = 0x91000400; // add x0, x0, #1
        to[2] = 0xd65f03c0; // ret
        __builtin___clear_cache((char *)to, (char *)(to + 3));
        if (mprotect(to, len, PROT_READ | PROT_EXEC)) return 11;
        for (int i = 0; i < 10; ++i) {
            if (((long (*)(long))(to - 1))(40) != 42 + v) return 30;
            if (((long (*)(long))code)(40) != 42 + v) return 12;
        }
    }
    return munmap(code, 2 * len);
}

// Enter both at the producer and directly at the consumer. Killing a W
// definition also kills the high half, but MOVK and BFM read the old Rd.
extern uint64_t dead_writes(uint64_t, uint64_t);
extern uint64_t last_use(uint64_t, uint64_t);
extern uint64_t middle(uint64_t, uint64_t);
extern uint64_t still_live(uint64_t, uint64_t);
__asm__(".text\n.p2align 7\n"
        "dead_writes: mov x2, x1; add x3, x2, #1; mov w2, #7; mov w3, #3\n"
        "movk x2, #1, lsl #32; bfi x2, x3, #8, #8; mov x0, x2; ret\n"
        "last_use: bic w0, w1, w0\n"
        "middle: eor x1, x0, x1; mov w0, #11; add x0, x1, x0; ret\n"
        "still_live: bic w0, w1, w0; eor x1, x0, x1; cbz x1, 1f; mov x0, #23; 1: ret\n");

static uint64_t now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

// A writable linkage slot must be re-read on each call. Check the two
// scratch registers, the return PC and the branch through the stub.
extern int via_slot(uint64_t x, int which);
__asm__(".data\n.p2align 3\ncall_slot: .quad 0\n.text\n"
        ".p2align 10\n"
        "via_slot: mov x9, x30; adr x10, 1f; adr x11, 2f; cmp w1, #0; csel x10, x10, x11, eq\n"
        "  adrp x12, call_slot; add x12, x12, :lo12:call_slot; str x10, [x12]\n"
        "  mov x0, x0; bl call_stub\n"
        "3: adr x13, 3b; cmp x30, x13; b.ne 9f; cmp x16, x12; b.ne 9f; cmp x17, x10; b.ne 9f; ret x9\n"
        "9: mov w0, #-1; ret x9\n"
        ".p2align 10\n"
        "call_stub: adrp x16, call_slot; ldr x17, [x16, :lo12:call_slot]\n"
        "  add x16, x16, :lo12:call_slot; br x17\n"
        ".p2align 10\n"
        "1: add w0, w0, #3; ret\n"
        "2: add w0, w0, #7; ret\n");

extern uint64_t chained_tests(uint64_t x, unsigned middle);
__asm__(".text\n.p2align 10\n"
        "chained_tests: cbnz w1, 1f; sub w2, w0, #32; cmp w2, #94; b.hi 2f\n"
        "1: and x2, x0, #255; add w1, w1, #1; cmp x2, #32; b.eq 3f\n"
        "  add x0, x2, x1; ret\n"
        "2: b.ls 4f; mov x0, x2; ret\n"
        "3: b.ne 4f; mov x0, x1; ret\n"
        "4: brk #0\n");

// The taken edge must skip a protected page. On fallthrough the saved
// pointer outlives the overwrite of the original base by the first load.
extern uint64_t saved_load(uint64_t *p);
extern uint64_t guarded_load(uint64_t *p);
__asm__(".text\n.p2align 10\n"
        "saved_load: mov x2, x0; ldr w0, [x0]; tbnz w0, #12, 1f; ldr x0, [x2, #8]; 1: ret\n"
        "guarded_load: ldr x1, [x0]; tbz x1, #63, 1f; ldr x1, [x0, #8]; 1: mov x0, x1; ret\n");

static int check_guarded(void) {
    size_t len = (size_t)sysconf(_SC_PAGESIZE);
    uint8_t *pages = mmap(NULL, 2 * len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED || mprotect(pages + len, len, PROT_NONE)) return 27;
    uint64_t *p = (uint64_t *)(pages + len) - 1;
    *p = 4097;
    if (saved_load(p) != 4097 || guarded_load(p) != 4097) return 28;
    --p;
    *p = UINT64_C(1) << 63;
    if (saved_load(p) != 4097 || guarded_load(p) != 4097) return 29;
    return munmap(pages, 2 * len);
}

int main(void) {
    int guarded = check_guarded();
    if (guarded) return guarded;
    for (unsigned i = 0; i < 512; ++i) {
        if (via_slot(i, i & 1) != (int)i + (i & 1 ? 7 : 3)) return 25;
        uint64_t v = UINT64_C(0xabcdef0000000000) | i;
        uint64_t want = i - 32u > 94 ? i - 32u : i == 32 ? 1 : i + 1;
        if (chained_tests(v, 0) != want || chained_tests(v, 1) != ((i & 255) == 32 ? 2 : (i & 255) + 2))
            return 26;
    }
    const uint64_t m = UINT64_C(0xbf58476d1ce4e5b9);
    uint64_t input = UINT64_C(0x8000000000000011);
    if (dead_writes(0, input) != UINT64_C(0x100000307) || last_use(1, input) != UINT64_C(0x800000000000000c) ||
        middle(input, 7) != UINT64_C(0x8000000000000021) || still_live(0, 17) != 17 || still_live(0, input) != 23) return 24;
    if (block_edges(&input) != 1) return 20;
    int rotates = check_rotates();
    if (rotates) return rotates;
    if (edges() != UINT32_MAX) return 2;
    int error = check_interrupt();
    if (error) return error;
    error = check_republish();
    if (error) return error;
    uint64_t v = 37;
    for (int i = 1; i <= 100; ++i) {
        v = (v ^ (v >> 30)) * m + 3;
        v = (v ^ (v >> 27)) * m - 1;
        v = (v ^ (v >> 31)) + m;
        if (straight(i, 37, m) != v || nearby(i, 37, m) != v || linked(i, 37, m) != v) return 3;
    }
    enum { n = 1000000 };
    uint64_t start = now();
    uint64_t a = straight(n, 37, m);
    uint64_t mid = now();
    uint64_t c = nearby(n, 37, m);
    uint64_t far_start = now();
    uint64_t b = linked(n, 37, m);
    uint64_t stop = now();
    if (a != b || a != c || a != UINT64_C(0xa06fd1f5b8670d34)) return 4;
    printf("blocks cpu_ns/1000 straight=%llu linked=%llu nearby=%llu result=%llx\n",
           (unsigned long long)((mid - start) / (n / 1000)), (unsigned long long)((stop - far_start) / (n / 1000)),
           (unsigned long long)((far_start - mid) / (n / 1000)),
           (unsigned long long)a);
    return 0;
}
