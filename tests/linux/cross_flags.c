// The condition flags of an ARM guest at every place they can be seen (refactor/56-host-emit.md,
// "条件标志"): built for AArch64 and for AArch32 (ARM and Thumb, where the conditions stand in IT
// blocks), it prints a digest for each flag-setting form over operands at the boundaries of carry
// and overflow, and what it prints is what qemu prints for the same file.
//
// For each form and each pair of operands, from each of four values of NZCV before it:
//   - NZCV read back (MRS NZCV, MRS APSR) after it was written (MSR) and the form ran;
//   - every condition taken by a conditional select or an instruction in an IT block, in the block
//     of the form itself;
//   - every condition taken by a conditional branch: after the first, in blocks that read flags
//     they did not set.
// Then the boundaries:
//   - a fault between a compare and the instruction that uses its flags: the handler sees the
//     compare's flags in the signal frame, changes them, and the conditions after it follow the
//     handler's; and a fault after flags that nothing reads before they are written again
//     ("fault-dead"): the frame holds them all the same;
//   - a signal that arrives in a system call between a compare and a branch, the same way;
//   - a timer's signal that interrupts a loop of flag-setting instructions wherever it does: the
//     flags in the frame are those of the instruction before the interrupted one.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

typedef unsigned long Reg; // a general register

// out[0]: NZCV after the form, out[1]: conditions by select, out[2]: conditions by branch,
// out[3]: the form's result.
typedef void Form(Reg a, Reg b, Reg nzcv, Reg *out);

#if defined(__aarch64__)
#define NZCV_OF(uc) ((uc)->uc_mcontext.pstate)
#define PC_OF(uc) ((uc)->uc_mcontext.pc)
#define REG_OF(uc, n) ((uc)->uc_mcontext.regs[n])

#define SEL(n, cc) " csel x11, x12, xzr, " #cc "\n orr x10, x10, x11, lsl #" #n "\n"
#define BR(n, cc) " b." #cc " 1f\n b 2f\n1: orr x13, x13, #(1 << " #n ")\n2:\n"
#define ALL(M)                                                                                              \
    M(0, eq) M(1, ne) M(2, cs) M(3, cc) M(4, mi) M(5, pl) M(6, vs) M(7, vc) M(8, hi) M(9, ls) M(10, ge)     \
    M(11, lt) M(12, gt) M(13, le) M(14, al) M(15, nv)
// The conditions after whatever set the flags: x10 by select, x13 by branch; then the results.
#define TAIL                                                                                                \
    " mov x12, #1\n mov x10, #0\n mov x13, #0\n mrs x9, nzcv\n" ALL(SEL) ALL(BR)                            \
    " str x9, [x3]\n str x10, [x3, #8]\n str x13, [x3, #16]\n str x4, [x3, #24]\n ret\n"
#define FORM(name, insns)                                                                                   \
    Form name;                                                                                              \
    __asm__(".text\n.balign 16\n.type " #name ", %function\n" #name ":\n mov x4, #0\n msr nzcv, x2\n" insns \
            "\n" TAIL)

__asm__(".text\n.type flags_leaf, %function\nflags_leaf:\n add x4, x4, #0\n ret\n");

FORM(f_subs64, "subs x4, x0, x1");
FORM(f_subs32, "subs w4, w0, w1");
FORM(f_adds64, "adds x4, x0, x1");
FORM(f_adds32, "adds w4, w0, w1");
FORM(f_cmp64, "cmp x0, x1");
FORM(f_cmp32, "cmp w0, w1");
FORM(f_cmn64, "cmn x0, x1");
FORM(f_cmn32, "cmn w0, w1");
FORM(f_ands64, "ands x4, x0, x1");
FORM(f_ands32, "ands w4, w0, w1");
FORM(f_tst64, "tst x0, x1");
FORM(f_tst32, "tst w0, #0x80000000");
FORM(f_bics64, "bics x4, x0, x1");
FORM(f_negs64, "negs x4, x1");
FORM(f_negs32, "negs w4, w0");
FORM(f_adcs64, "adcs x4, x0, x1");
FORM(f_adcs32, "adcs w4, w0, w1");
FORM(f_sbcs64, "sbcs x4, x0, x1");
FORM(f_sbcs32, "sbcs w4, w0, w1");
FORM(f_ngcs64, "ngcs x4, x1");
FORM(f_adc64, "adc x4, x0, x1\n sbc w5, w0, w1\n add x4, x4, x5");
FORM(f_subs_imm, "subs x4, x0, #1");
FORM(f_adds_imm, "adds w4, w0, #1");
FORM(f_cmp_zero, "cmp x0, #0");
FORM(f_cmp_imm32, "cmp w1, #0xfff");
FORM(f_cmn_imm, "cmn x1, #1");
FORM(f_subs_shift, "subs w4, w0, w1, lsl #3");
FORM(f_adds_ext, "adds x4, x0, w1, sxtw");
FORM(f_cmp_ext, "cmp x0, w1, uxtb");
FORM(f_ccmp_eq, "cmp x0, x1\n ccmp x1, x0, #0, eq");
FORM(f_ccmp_hi, "ccmp w0, w1, #5, hi");
FORM(f_ccmn_lt, "ccmn x0, x1, #10, lt");
FORM(f_ccmn_imm, "ccmn w0, #1, #15, ge");
FORM(f_ccmp_imm, "ccmp x0, #31, #2, cs");
FORM(f_ccmp_chain, "cmp x0, x1\n ccmp x1, x0, #4, ne\n ccmn x0, x1, #2, ge\n ccmp w0, w1, #9, vc\n csel x4, x0, x1, gt");
FORM(f_carry_chain, "adds x4, x0, x1\n adcs x5, x1, x0\n sbcs x4, x5, x4\n adc x4, x4, x5\n sbcs w4, w4, w0\n cinc x4, x4, cs");
FORM(f_select_chain, "cmp w0, w1\n csinc x4, x0, x1, lt\n csinv x5, x4, x0, hi\n csneg x4, x5, x4, vs\n cset w5, ge\n add x4, x4, x5\n csetm x5, mi\n eor x4, x4, x5");
FORM(f_kept_over, "cmp x0, x1\n add x4, x0, x1\n mul x5, x4, x0\n lsl x4, x5, #3\n eor x4, x4, x1\n udiv x5, x4, x1\n add x4, x4, x5");
FORM(f_dead_then_live, "cmp x0, x1\n adds x4, x0, x1\n subs w4, w1, w0");
FORM(f_over_jump, "subs x4, x0, x1\n b 3f\n nop\n3:");
FORM(f_over_indirect, "adds w4, w0, w1\n adr x9, 3f\n br x9\n nop\n3:");
FORM(f_over_call, "cmp w0, w1\n mov x14, x30\n bl flags_leaf\n mov x30, x14");
FORM(f_over_cbz, "subs x4, x0, x1\n cbz x0, 3f\n add x4, x4, #1\n3: tbnz x1, #63, 4f\n add x4, x4, #2\n4:");
FORM(f_fcmp, "fmov d0, x0\n fmov d1, x1\n fcmp d0, d1");
FORM(f_fccmp, "fmov s0, w0\n fmov s1, w1\n fccmp s0, s1, #6, ne");
FORM(f_msr, "lsl x4, x0, #28\n msr nzcv, x4\n mrs x4, nzcv");

// A fault between a compare and its use (x2 is the address), the flags written again after it.
void fault_form(Reg a, Reg b, Reg address, Reg *out);
__asm__(".text\n.type fault_form, %function\nfault_form:\n mov x4, #0\n cmp x0, x1\n"
        ".globl fault_insn\nfault_insn:\n ldr x4, [x2]\n" TAIL);
void fault_dead_form(Reg a, Reg b, Reg address, Reg *out);
__asm__(".text\n.type fault_dead_form, %function\nfault_dead_form:\n mov x4, #0\n adds w5, w0, w1\n"
        ".globl fault_dead_insn\nfault_dead_insn:\n str x0, [x2]\n cmp x1, x0\n csinc x4, x4, x0, hi\n" TAIL);
// A signal in a system call between a compare and its use: tkill(x2, SIGUSR1).
void signal_form(Reg a, Reg b, Reg tid, Reg *out);
__asm__(".text\n.type signal_form, %function\nsignal_form:\n mov x4, #0\n mov x5, x0\n mov x6, x1\n mov x0, x2\n"
        " mov x1, #10\n mov x8, #130\n cmp x5, x6\n svc #0\n" TAIL);
// A loop a timer interrupts: the flags before each of its instructions are in spin_want.
void spin(volatile int *stop);
__asm__(".text\n.type spin, %function\nspin:\n mov x1, #5\n mov x2, #7\n mov x5, #0x4000000000000000\n"
        " mov x9, #0x90000000\n msr nzcv, x9\n"
        ".globl spin_loop\nspin_loop:\n cmp x1, x2\n add x3, x3, #1\n cmn x1, x2\n add x3, x3, #1\n"
        " subs x4, x1, x1\n add x3, x3, #1\n adds x4, x5, x5\n ldr w6, [x0]\n cbz w6, spin_loop\n ret\n");
enum { SPIN_INSNS = 10 };
static const unsigned char spin_want[SPIN_INSNS] = {9, 8, 8, 0, 0, 6, 6, 9, 9, 9};
#define INSN_BYTES 4

#else // AArch32, ARM or Thumb: unified syntax, the conditions in IT blocks

#define NZCV_OF(uc) ((uc)->uc_mcontext.arm_cpsr)
#define PC_OF(uc) ((uc)->uc_mcontext.arm_pc)
#define REG_OF(uc, n) ((&(uc)->uc_mcontext.arm_r0)[n])

#if defined(__thumb__)
#define FN(name) ".syntax unified\n.text\n.balign 4\n.thumb\n.thumb_func\n.type " #name ", %function\n" #name ":\n"
#else
#define FN(name) ".syntax unified\n.text\n.balign 4\n.arm\n.type " #name ", %function\n" #name ":\n"
#endif
#define SEL(n, cc) " it " #cc "\n orr" #cc " r6, r6, #(1 << " #n ")\n"
#define BR(n, cc) " b" #cc " 1f\n b 2f\n1: orr r7, r7, #(1 << " #n ")\n2:\n"
#define ALL(M)                                                                                              \
    M(0, eq) M(1, ne) M(2, cs) M(3, cc) M(4, mi) M(5, pl) M(6, vs) M(7, vc) M(8, hi) M(9, ls) M(10, ge)     \
    M(11, lt) M(12, gt) M(13, le)
#define TAIL                                                                                                \
    " mov r6, #0\n mov r7, #0\n mrs r5, apsr\n" ALL(SEL) ALL(BR)                                            \
    " str r5, [r3]\n str r6, [r3, #4]\n str r7, [r3, #8]\n str r4, [r3, #12]\n pop {r4, r5, r6, r7, r8, pc}\n"
#define FORM(name, insns)                                                                                   \
    Form name;                                                                                              \
    __asm__(FN(name)                                                                                        \
            " push {r4, r5, r6, r7, r8, lr}\n mov r4, #0\n msr apsr_nzcvq, r2\n" insns "\n" TAIL ".ltorg\n")

__asm__(FN(flags_leaf) " add r4, r4, #0\n bx lr\n");

FORM(f_subs, "subs r4, r0, r1");
FORM(f_adds, "adds r4, r0, r1");
FORM(f_cmp, "cmp r0, r1");
FORM(f_cmn, "cmn r0, r1");
FORM(f_ands, "ands r4, r0, r1");
FORM(f_tst, "tst r0, r1");
FORM(f_teq, "teq r0, r1");
FORM(f_eors, "eors r4, r0, r1");
FORM(f_orrs, "orrs r4, r0, r1");
FORM(f_bics, "bics r4, r0, r1");
FORM(f_mvns, "mvns r4, r1");
FORM(f_rsbs, "rsbs r4, r0, r1");
FORM(f_negs, "rsbs r4, r0, #0");
FORM(f_adcs, "adcs r4, r0, r1");
FORM(f_sbcs, "sbcs r4, r0, r1");
FORM(f_adc, "adc r4, r0, r1\n sbc r5, r0, r1\n add r4, r4, r5");
FORM(f_subs_imm, "subs r4, r0, #1");
FORM(f_adds_imm, "adds r4, r0, #1");
FORM(f_cmp_zero, "cmp r0, #0");
FORM(f_cmp_imm, "cmp r1, #0xff0");
FORM(f_cmn_imm, "cmn r1, #1");
FORM(f_subs_shift, "subs r4, r0, r1, lsl #3");
FORM(f_cmp_shift, "cmp r0, r1, asr #1");
FORM(f_tst_shift, "tst r0, r1, lsr #1");
FORM(f_lsls, "and r5, r1, #63\n lsls r4, r0, r5");
FORM(f_lsrs, "lsrs r4, r0, #1");
FORM(f_asrs, "and r5, r1, #63\n asrs r4, r0, r5");
FORM(f_rors, "rors r4, r0, r1");
FORM(f_muls, "mov r4, r0\n muls r4, r1, r4");
FORM(f_carry_chain, "adds r4, r0, r1\n adcs r5, r1, r0\n sbcs r4, r5, r4\n adc r4, r4, r5\n sbcs r4, r4, r0\n it cs\n addcs r4, r4, #1");
FORM(f_it_then_else, "cmp r0, r1\n ite lt\n movlt r4, r0\n movge r4, r1\n itt hi\n addhi r4, r4, #3\n eorhi r4, r4, r0\n ite vs\n mvnvs r4, r4\n rsbvc r4, r4, #7");
FORM(f_it_sets_flags, "cmp r0, r1\n ittet hi\n cmphi r1, r0\n addhi r4, r4, #1\n addls r4, r4, #2\n addhi r4, r4, #4\n itete eq\n cmneq r0, r1\n subsne r4, r4, r1\n tsteq r0, r1\n addne r4, r4, #8");
FORM(f_it_carry, "cmp r0, r1\n itt ne\n adcsne r4, r0, r1\n sbcsne r4, r4, r0");
FORM(f_kept_over, "cmp r0, r1\n add r4, r0, r1\n mul r5, r4, r0\n lsl r4, r5, #3\n eor r4, r4, r1\n add r4, r4, r5");
FORM(f_dead_then_live, "cmp r0, r1\n adds r4, r0, r1\n subs r4, r1, r0");
FORM(f_over_jump, "subs r4, r0, r1\n b 3f\n nop\n3:");
FORM(f_over_call, "cmp r0, r1\n bl flags_leaf");
FORM(f_over_cbz, "subs r4, r0, r1\n cmp r4, r4\n subs r4, r0, r1\n beq 3f\n add r4, r4, #1\n3:");
FORM(f_msr, "lsl r4, r0, #28\n msr apsr_nzcvq, r4\n mrs r4, apsr\n and r4, r4, #0xf0000000");

void fault_form(Reg a, Reg b, Reg address, Reg *out);
__asm__(FN(fault_form) " push {r4, r5, r6, r7, r8, lr}\n"
        " mov r4, #0\n cmp r0, r1\n.globl fault_insn\nfault_insn:\n ldr r4, [r2]\n" TAIL);
void fault_dead_form(Reg a, Reg b, Reg address, Reg *out);
__asm__(FN(fault_dead_form) " push {r4, r5, r6, r7, r8, lr}\n"
        " mov r4, #0\n adds r5, r0, r1\n.globl fault_dead_insn\nfault_dead_insn:\n str r0, [r2]\n"
        " cmp r1, r0\n it hi\n addhi r4, r4, r0\n" TAIL);
void signal_form(Reg a, Reg b, Reg tid, Reg *out);
__asm__(FN(signal_form) " push {r4, r5, r6, r7, r8, lr}\n"
        " mov r4, #0\n mov r5, r0\n mov r6, r1\n mov r0, r2\n mov r1, #10\n mov r7, #238\n cmp r5, r6\n svc #0\n" TAIL);
void spin(volatile int *stop);
__asm__(FN(spin) " push {r4, r5, r6, lr}\n mov r1, #5\n mov r2, #7\n"
        " mov r5, #0x40000000\n mov r6, #0x60000000\n msr apsr_nzcvq, r6\n"
        ".globl spin_loop\nspin_loop:\n cmp.w r1, r2\n add.w r3, r3, #1\n cmn.w r1, r2\n add.w r3, r3, #1\n"
        " subs.w r4, r1, r1\n add.w r3, r3, #1\n adds.w r4, r5, r5\n ldr.w r6, [r0]\n cmp.w r6, #0\n beq.w spin_loop\n"
        " pop {r4, r5, r6, pc}\n");
enum { SPIN_INSNS = 10 };
static const unsigned char spin_want[SPIN_INSNS] = {6, 8, 8, 0, 0, 6, 6, 9, 9, 6};
#define INSN_BYTES 4
#endif

extern const char fault_insn[], fault_dead_insn[], spin_loop[];

static const Reg edges[] = {
    0, 1, 2, 3, 0x7f, 0x80, 0xff, 0x7ffffffeul, 0x7ffffffful, 0x80000000ul, 0x80000001ul, 0xfffffffeul, 0xfffffffful,
#if defined(__aarch64__)
    0x100000000ul, 0x7ffffffffffffffeul, 0x7ffffffffffffffful, 0x8000000000000000ul, 0x8000000000000001ul,
    0xfffffffffffffffeul, 0xfffffffffffffffful, 0x3ff0000000000000ul, 0x7ff8000000000000ul, 0x7fc000003f800000ul,
#endif
};
enum { EDGES = sizeof(edges) / sizeof(edges[0]) };
static const Reg starts[4] = {0, 0xf0000000ul, 0x60000000ul, 0x90000000ul};

static uint64_t digest;
static void mix(uint64_t v) {
    for (int i = 0; i < 8; ++i) digest = (digest ^ ((v >> (8 * i)) & 0xff)) * UINT64_C(0x100000001b3);
}

static int run_form(const char *name, Form *form) {
    digest = UINT64_C(0xcbf29ce484222325);
    unsigned bad = 0;
    for (unsigned i = 0; i < EDGES; ++i) {
        for (unsigned j = 0; j < EDGES; ++j) {
            for (unsigned s = 0; s < 4; ++s) {
                Reg out[4] = {0, 0, 0, 0};
                form(edges[i], edges[j], starts[s], out);
                // A condition is the same by select and by branch.
                if (out[1] != out[2]) ++bad;
                mix(out[0] & 0xf0000000ul), mix(out[1]), mix(out[2]), mix(out[3]);
            }
        }
    }
    printf("%-16s %016llx%s\n", name, (unsigned long long)digest, bad ? " SELECT AND BRANCH DIFFER" : "");
    return bad != 0;
}

// The handlers: what the frame held, and what they make of it.
static volatile Reg seen_nzcv, flip_nzcv, fault_pc_delta;
static Reg valid_word[2] = {0x1234, 0};

static void on_fault(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)si;
    ucontext_t *uc = (ucontext_t *)ctx;
    Reg pc = (Reg)PC_OF(uc) & ~(Reg)1;
    seen_nzcv = (Reg)NZCV_OF(uc) & 0xf0000000ul;
    fault_pc_delta = pc == ((Reg)fault_insn & ~(Reg)1) ? 1 : pc == ((Reg)fault_dead_insn & ~(Reg)1) ? 2 : 99;
    REG_OF(uc, 2) = (Reg)valid_word; // the instruction runs again, on memory that is there
    NZCV_OF(uc) ^= flip_nzcv;
}

static void on_usr1(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)si;
    ucontext_t *uc = (ucontext_t *)ctx;
    seen_nzcv = (Reg)NZCV_OF(uc) & 0xf0000000ul;
    NZCV_OF(uc) ^= flip_nzcv;
}

static volatile int spin_stop;
static volatile unsigned spin_samples, spin_bad, spin_bad_at, spin_bad_nzcv;

static void on_alarm(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)si;
    ucontext_t *uc = (ucontext_t *)ctx;
    Reg delta = ((Reg)PC_OF(uc) & ~(Reg)1) - ((Reg)spin_loop & ~(Reg)1);
    if (delta < SPIN_INSNS * INSN_BYTES && delta % INSN_BYTES == 0) {
        unsigned at = (unsigned)(delta / INSN_BYTES), nzcv = (unsigned)(((Reg)NZCV_OF(uc) >> 28) & 0xf);
        if (nzcv != spin_want[at]) {
            if (!spin_bad) spin_bad_at = at, spin_bad_nzcv = nzcv;
            ++spin_bad;
        }
        ++spin_samples;
    }
    static unsigned ticks;
    if (spin_samples >= 200 || ++ticks >= 3000) spin_stop = 1;
}

static int run_boundary(const char *name, void (*form)(Reg, Reg, Reg, Reg *), Reg third, unsigned want_delta) {
    digest = UINT64_C(0xcbf29ce484222325);
    unsigned bad = 0;
    static const Reg flips[3] = {0, 0xf0000000ul, 0x50000000ul};
    for (unsigned i = 0; i < EDGES; ++i) {
        for (unsigned j = 0; j < EDGES; ++j) {
            for (unsigned f = 0; f < 3; ++f) {
                Reg out[4] = {0, 0, 0, 0};
                seen_nzcv = 0xdead, fault_pc_delta = 0, flip_nzcv = flips[f];
                form(edges[i], edges[j], third, out);
                if (seen_nzcv == 0xdead || fault_pc_delta != want_delta || out[1] != out[2]) ++bad;
                mix(seen_nzcv), mix(out[0] & 0xf0000000ul), mix(out[1]), mix(out[2]), mix(out[3]);
            }
        }
    }
    printf("%-16s %016llx%s\n", name, (unsigned long long)digest, bad ? " NO SIGNAL, OR NOT WHERE IT SHOULD BE" : "");
    return bad != 0;
}

int main(void) {
    int bad = 0;
#define RUN(f) bad |= run_form(#f, f)
#if defined(__aarch64__)
    RUN(f_subs64); RUN(f_subs32); RUN(f_adds64); RUN(f_adds32); RUN(f_cmp64); RUN(f_cmp32); RUN(f_cmn64);
    RUN(f_cmn32); RUN(f_ands64); RUN(f_ands32); RUN(f_tst64); RUN(f_tst32); RUN(f_bics64); RUN(f_negs64);
    RUN(f_negs32); RUN(f_adcs64); RUN(f_adcs32); RUN(f_sbcs64); RUN(f_sbcs32); RUN(f_ngcs64); RUN(f_adc64);
    RUN(f_subs_imm); RUN(f_adds_imm); RUN(f_cmp_zero); RUN(f_cmp_imm32); RUN(f_cmn_imm); RUN(f_subs_shift);
    RUN(f_adds_ext); RUN(f_cmp_ext); RUN(f_ccmp_eq); RUN(f_ccmp_hi); RUN(f_ccmn_lt); RUN(f_ccmn_imm);
    RUN(f_ccmp_imm); RUN(f_ccmp_chain); RUN(f_carry_chain); RUN(f_select_chain); RUN(f_kept_over);
    RUN(f_dead_then_live); RUN(f_over_jump); RUN(f_over_indirect); RUN(f_over_call); RUN(f_over_cbz);
    RUN(f_fcmp); RUN(f_fccmp); RUN(f_msr);
#else
    RUN(f_subs); RUN(f_adds); RUN(f_cmp); RUN(f_cmn); RUN(f_ands); RUN(f_tst); RUN(f_teq); RUN(f_eors);
    RUN(f_orrs); RUN(f_bics); RUN(f_mvns); RUN(f_rsbs); RUN(f_negs); RUN(f_adcs); RUN(f_sbcs); RUN(f_adc);
    RUN(f_subs_imm); RUN(f_adds_imm); RUN(f_cmp_zero); RUN(f_cmp_imm); RUN(f_cmn_imm); RUN(f_subs_shift);
    RUN(f_cmp_shift); RUN(f_tst_shift); RUN(f_lsls); RUN(f_lsrs); RUN(f_asrs); RUN(f_rors); RUN(f_muls);
    RUN(f_carry_chain); RUN(f_it_then_else); RUN(f_it_sets_flags); RUN(f_it_carry);
    RUN(f_kept_over); RUN(f_dead_then_live); RUN(f_over_jump); RUN(f_over_call); RUN(f_over_cbz); RUN(f_msr);
#endif

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_flags = SA_SIGINFO;
    sa.sa_sigaction = on_fault;
    sigaction(SIGSEGV, &sa, NULL);
    sa.sa_sigaction = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    void *hole = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hole == MAP_FAILED) return 3;
    bad |= run_boundary("fault", fault_form, (Reg)hole, 1);
    bad |= run_boundary("fault-dead", fault_dead_form, (Reg)hole, 2);
    bad |= run_boundary("signal", signal_form, (Reg)syscall(SYS_gettid), 0);

    sa.sa_sigaction = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval tick = {{0, 500}, {0, 500}}, off = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &tick, NULL);
    spin(&spin_stop);
    setitimer(ITIMER_REAL, &off, NULL);
    if (spin_bad) {
        printf("timer            %u of %u frames with other flags: first at instruction %u, NZCV %x\n", spin_bad,
               spin_samples, spin_bad_at, spin_bad_nzcv);
        bad = 1;
    } else if (spin_samples == 0) {
        printf("timer            no frame in the loop\n"); // told, not failed: nothing interrupted it there
    } else {
        printf("timer            frames in the loop hold the flags of the instruction before\n");
    }
    puts(bad ? "FLAGS_FAILED" : "FLAGS_OK");
    return bad;
}
