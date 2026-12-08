// The upper bound of threaded code (runtime/refactor/32-no-jit.md, "原型"): the inner loop of
// kernels.c's k_loop, as the AArch64 compiler emits it,
//
//   88: eor  x11, x9, x10, lsr #2
//       add  x10, x10, #1
//       add  x9, x9, #3
//       cmp  x0, x10
//       add  x8, x11, x8
//       b.ne 88
//
// run as threaded code whose gadgets are specialised for these exact registers, so that the guest's
// registers stay in host registers from gadget to gadget and no gadget decodes an operand: what an
// engine gets for an instruction whose gadget it ships for that register combination. Two forms:
//
//   pinned-c    portable C: the guest registers are the gadgets' arguments (tail calls keep them in
//               argument registers), the compare and branch one gadget;
//   pinned-asm  AArch64 assembly (pinned_aarch64.S): the guest registers in the same host registers,
//               the flags in the host's NZCV, every instruction its own gadget, dispatch
//               `ldr x26, [x25], #8; br x26`.
//
// Compared with the decoder-driven engines of interp.c on the same loop, and with native.
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define MUSTTAIL __attribute__((musttail))

typedef struct POp POp;
typedef uint64_t (*PGadget)(const POp *op, uint64_t x0, uint64_t x8, uint64_t x9, uint64_t x10, uint64_t x11);
struct POp {
    PGadget fn;
    const POp *target;
};

#define ARGS const POp *op, uint64_t x0, uint64_t x8, uint64_t x9, uint64_t x10, uint64_t x11
#define NEXT(o) MUSTTAIL return (o)->fn((o), x0, x8, x9, x10, x11)

static uint64_t p_eor(ARGS) { x11 = x9 ^ (x10 >> 2); NEXT(op + 1); }
static uint64_t p_add10(ARGS) { x10 += 1; NEXT(op + 1); }
static uint64_t p_add9(ARGS) { x9 += 3; NEXT(op + 1); }
static uint64_t p_add8(ARGS) { x8 = x11 + x8; NEXT(op + 1); }
static uint64_t p_cmp_bne(ARGS) {
    if (x0 != x10) NEXT(op->target);
    NEXT(op + 1);
}
static uint64_t p_exit(ARGS) {
    (void)op; (void)x0; (void)x9; (void)x10; (void)x11;
    return x8;
}

// The guest's own order: eor, add, add, cmp, add, b.ne. The compare moves past the add after it
// (which does not read the flags) to fuse with the branch.
static const POp loop_ops[] = {
    {p_eor, 0}, {p_add10, 0}, {p_add9, 0}, {p_add8, 0}, {p_cmp_bne, loop_ops}, {p_exit, 0},
};

static uint64_t pinned_c(uint64_t n) {
    if (!n) return 0;
    return loop_ops[0].fn(loop_ops, n, 0, 0, 0, 0);
}

uint64_t k_loop(uint64_t n);
#if defined(__aarch64__)
uint64_t pinned_asm(uint64_t n); // pinned_aarch64.S
#endif

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double best(uint64_t (*fn)(uint64_t), uint64_t n, int rounds, uint64_t *result) {
    double b = 1e30;
    for (int r = 0; r < rounds; ++r) {
        double t0 = now();
        *result = fn(n);
        double t = now() - t0;
        if (t < b) b = t;
    }
    return b;
}

int main(int argc, char **argv) {
    uint64_t n = argc > 1 ? strtoull(argv[1], NULL, 0) : 3000000;
    int rounds = argc > 2 ? atoi(argv[2]) : 5;
    uint64_t want, got;
    double native = best(k_loop, n, rounds, &want);
    printf("%-10s %10s %8s %12s %s\n", "engine", "ms", "x native", "ns/guest-ins", "ok");
    double steps = 6.0 * (double)n;
    printf("%-10s %10.2f %8.2f %12.3f %s\n", "native", native * 1e3, 1.0, native * 1e9 / steps, "yes");
    double t = best(pinned_c, n, rounds, &got);
    printf("%-10s %10.2f %8.2f %12.3f %s\n", "pinned-c", t * 1e3, t / native, t * 1e9 / steps, got == want ? "yes" : "NO");
#if defined(__aarch64__)
    t = best(pinned_asm, n, rounds, &got);
    printf("%-10s %10.2f %8.2f %12.3f %s\n", "pinned-asm", t * 1e3, t / native, t * 1e9 / steps, got == want ? "yes" : "NO");
#endif
    return 0;
}
