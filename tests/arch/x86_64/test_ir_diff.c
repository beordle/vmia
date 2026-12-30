// The IR front end and interpreter (runtime/arch/x86_64/lift.h, runtime/arch/ir/ir_interp.h)
// against this CPU (refactor/34-wasm.md 5.5, the M2 criterion): random instructions of the
// x86-64-v3-crypto baseline (of x86-64-v2 on a CPU without all of v3-crypto), each run once
// natively and once lifted and interpreted, from the same registers, flags, YMM registers, MXCSR,
// x87 state and memory; both must end with the same of all of them, at the same next instruction,
// or with the same signal. Compared: the 16 general registers, RIP, the arithmetic flags and DF
// (but the ones the instruction leaves undefined, x86_lift_undefined_flags), the 16 YMM registers,
// MXCSR with its exception flags, the x87 state as FXSAVE64 stores it (control, status and tag
// words, FOP, FIP, FDP, ST(0)..ST(7) with their reserved bytes) and the memory the instruction can
// reach.
//
// x86-64-v3-crypto (refactor/37-ir.md, "AVX"): every VEX-encoded instruction of AVX, AVX2, FMA3,
// F16C, BMI1, BMI2, VAES-less AES-NI and PCLMULQDQ, in both vector lengths where it has them, with
// now and then an encoding that is #UD (another L, W or vvvv); gathers with random indices and masks
// (into the guard page too); masked loads and stores across the guard page; LZCNT, TZCNT, MOVBE,
// AES-NI, PCLMULQDQ; XSAVE, XSAVEOPT and XRSTOR with RFBM within the guest's XCR0 (7), valid and
// invalid headers. Not compared there: XSTATE_BV's bits of x87, SSE and AVX that XSAVE stores (the
// implementation's XINUSE), what XSAVEOPT does not store, and a faulting gather's destination and
// mask (this CPU gathers some elements before the fault; the IR none). Not generated: XGETBV (it
// says this CPU's XCR0, not the guest's). What the architecture leaves to the CPU and another CPU
// does otherwise than the interpreter (Intel's, measured), each said in the summary: MXCSR_MASK
// in XSAVE's image (as in FXSAVE's, below), MXCSR's bits this CPU's MXCSR_MASK has beyond the
// guest's (not generated: the guest refuses them), VPERMQ and VPERMPD with VEX.W0 where this
// CPU runs them (not generated), and which of XRSTOR's #GP and #PF comes first ("XRSTOR's two
// faults" below). An SSE or AVX exception that a (V)LDMXCSR in the block unmasked (#XM; the IR
// does not model it) is not compared, and counted.
//
// The x87 (refactor/37-ir.md, "x87"): every opcode D8..DF with every ModRM.reg, memory and register
// forms, FWAIT, FXSAVE and FXRSTOR, from a random x87 state: every class of value (denormals,
// pseudo-denormals, unnormals, pseudo-infinities, NaNs, the indefinite, values near the integer and
// float limits), random TOP and tags (stack faults), control words with every rounding and
// precision control and random masks (unmasked exceptions, #MF from pending ones), and memory
// operands of the instruction's type (environments and FXRSTOR images included). Bit for bit but
// for the transcendental class: FSIN, FCOS, FSINCOS, FPTAN, FPATAN, F2XM1, FYL2X and FYL2XP1
// compare their results within 2^-60 of their magnitude and not their C1, PE, UE, ES and B (they
// are not the hardware's bit for bit); F2XM1 and FYL2XP1 only in their domains (outside it the
// result is undefined). Known difference allowed: this CPU stores an m80 as 8 bytes and then 2, so
// across into the guard page it stores the first 8 before it faults; the IR stores all or nothing.
// On a host with five levels of page tables, an address canonical in 57 bits but not in 48 is a
// page fault natively and the interpreter's #GP or #SS ("Five levels of page tables" below).
//
// The interpreter's x87 is Intel's; on another CPU the fields the architecture leaves to the
// vendor are not compared (FOP and FDP, FCS and FDS, reserved bytes, MXCSR_MASK; "What the x87
// leaves to the vendor" below), as CPUID says, and the test prints which.
//
// Not generated (what the interpreter does not model, or what differs by design): MMX, SSE4.2's
// string comparisons, RCPPS and RSQRTPS (approximations, VEX's too), CPUID, RDTSC, SYSCALL, segment
// overrides, RIP-relative operands, SHLD and SHRD of 16 bits (undefined results).
//
// IR_DIFF_V2=1: the guest's CPU is x86-64-v2 on any CPU; IR_DIFF_V3_ONLY=1: only what is beyond it.
//
// IR_DIFF_SEED and IR_DIFF_COUNT set the seed and the number of instructions; IR_DIFF_VERBOSE=1
// prints each; IR_DIFF_ONLY=MAP:OPCODE[,...] only those; IR_DIFF_SINGLE no blocks of several;
// IR_DIFF_PRINT=1 the start of a mismatch (=2 also its IR); IR_DIFF_VENDOR=scramble counts every
// field of the vendor out and scrambles them in the native run (the masks' own check);
// IR_DIFF_NOT_INTEL=1 generates as on a host that is not GenuineIntel (the instructions of a run on
// an AMD CPU, to replay its seed on an Intel one; the comparison is this CPU's).

#include "../../core/check.h"
#include "arch/ir/ir_interp.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"
#include "arch/x86_64/insn_isa.h"
#include "arch/x86_64/x87.h"
#include "abi/isa_policy.h"

#include <cpuid.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

enum {
    CODE = 0x20000000,       // the instruction, then the two exits
    DATA = 0x20010000,       // memory the instruction reaches
    DATA_BYTES = 3 * 4096,   // followed by a page that cannot be accessed
    GUARD = DATA + DATA_BYTES,
};

// What both runs start from and end with. The layout is the trampoline's (below).
typedef struct {
    uint64_t gpr[16];
    uint64_t rflags;
    uint32_t mxcsr, pad;
    unsigned char xmm[16][16];
    _Alignas(16) unsigned char fx[512]; // FXSAVE64's image: the x87 state (FXRSTOR64 loads it first)
    unsigned char ymmh[16][16];         // the upper halves of the YMM registers (with AVX)
} Regs;

static Regs native_in;
uint64_t ir_diff_saved_rsp, ir_diff_ctx;
int ir_diff_which;
unsigned char ir_diff_avx; // this CPU has AVX2: the trampoline loads and stores the YMM registers' upper halves

// ir_diff_enter(Regs *in_out, void *code): loads *in_out, jumps to code, whose exits
// (ir_diff_exit0, ir_diff_exit1) save the registers back into *in_out and return.
void ir_diff_enter(Regs *regs, void *code);
void ir_diff_exit0(void);
void ir_diff_exit1(void);
__asm__(".intel_syntax noprefix\n"
        ".text\n"
        ".globl ir_diff_enter\n"
        "ir_diff_enter:\n"
        "  push rbx\n push rbp\n push r12\n push r13\n push r14\n push r15\n"
        "  mov [rip + ir_diff_saved_rsp], rsp\n"
        "  mov [rip + ir_diff_ctx], rdi\n"
        "  push rsi\n" // the code's address, for the jump
        "  fxrstor64 [rdi + 400]\n"
        "  ldmxcsr [rdi + 136]\n"
        "  movdqu xmm0, [rdi + 144 + 0*16]\n movdqu xmm1, [rdi + 144 + 1*16]\n"
        "  movdqu xmm2, [rdi + 144 + 2*16]\n movdqu xmm3, [rdi + 144 + 3*16]\n"
        "  movdqu xmm4, [rdi + 144 + 4*16]\n movdqu xmm5, [rdi + 144 + 5*16]\n"
        "  movdqu xmm6, [rdi + 144 + 6*16]\n movdqu xmm7, [rdi + 144 + 7*16]\n"
        "  movdqu xmm8, [rdi + 144 + 8*16]\n movdqu xmm9, [rdi + 144 + 9*16]\n"
        "  movdqu xmm10, [rdi + 144 + 10*16]\n movdqu xmm11, [rdi + 144 + 11*16]\n"
        "  movdqu xmm12, [rdi + 144 + 12*16]\n movdqu xmm13, [rdi + 144 + 13*16]\n"
        "  movdqu xmm14, [rdi + 144 + 14*16]\n movdqu xmm15, [rdi + 144 + 15*16]\n"
        "  cmp byte ptr [rip + ir_diff_avx], 0\n"
        "  je ir_diff_enter_sse\n"
        "  vinserti128 ymm0, ymm0, [rdi + 912 + 0*16], 1\n vinserti128 ymm1, ymm1, [rdi + 912 + 1*16], 1\n"
        "  vinserti128 ymm2, ymm2, [rdi + 912 + 2*16], 1\n vinserti128 ymm3, ymm3, [rdi + 912 + 3*16], 1\n"
        "  vinserti128 ymm4, ymm4, [rdi + 912 + 4*16], 1\n vinserti128 ymm5, ymm5, [rdi + 912 + 5*16], 1\n"
        "  vinserti128 ymm6, ymm6, [rdi + 912 + 6*16], 1\n vinserti128 ymm7, ymm7, [rdi + 912 + 7*16], 1\n"
        "  vinserti128 ymm8, ymm8, [rdi + 912 + 8*16], 1\n vinserti128 ymm9, ymm9, [rdi + 912 + 9*16], 1\n"
        "  vinserti128 ymm10, ymm10, [rdi + 912 + 10*16], 1\n vinserti128 ymm11, ymm11, [rdi + 912 + 11*16], 1\n"
        "  vinserti128 ymm12, ymm12, [rdi + 912 + 12*16], 1\n vinserti128 ymm13, ymm13, [rdi + 912 + 13*16], 1\n"
        "  vinserti128 ymm14, ymm14, [rdi + 912 + 14*16], 1\n vinserti128 ymm15, ymm15, [rdi + 912 + 15*16], 1\n"
        "ir_diff_enter_sse:\n"
        "  pop rax\n"
        "  mov [rip + ir_diff_code], rax\n"
        "  push qword ptr [rdi + 128]\n popfq\n"
        "  mov rax, [rdi + 0]\n mov rcx, [rdi + 8]\n mov rdx, [rdi + 16]\n mov rbx, [rdi + 24]\n"
        "  mov rsp, [rdi + 32]\n mov rbp, [rdi + 40]\n mov rsi, [rdi + 48]\n"
        "  mov r8, [rdi + 64]\n mov r9, [rdi + 72]\n mov r10, [rdi + 80]\n mov r11, [rdi + 88]\n"
        "  mov r12, [rdi + 96]\n mov r13, [rdi + 104]\n mov r14, [rdi + 112]\n mov r15, [rdi + 120]\n"
        "  mov rdi, [rdi + 56]\n"
        "  jmp [rip + ir_diff_code]\n"
        ".globl ir_diff_exit0\n"
        "ir_diff_exit0:\n"
        "  mov dword ptr [rip + ir_diff_which], 0\n"
        "  jmp ir_diff_save\n"
        ".globl ir_diff_exit1\n"
        "ir_diff_exit1:\n"
        "  mov dword ptr [rip + ir_diff_which], 1\n"
        "ir_diff_save:\n"
        "  mov [rip + ir_diff_rax], rax\n"
        "  mov rax, [rip + ir_diff_ctx]\n"
        "  mov [rax + 8], rcx\n mov [rax + 16], rdx\n mov [rax + 24], rbx\n"
        "  mov [rax + 32], rsp\n mov [rax + 40], rbp\n mov [rax + 48], rsi\n mov [rax + 56], rdi\n"
        "  mov [rax + 64], r8\n mov [rax + 72], r9\n mov [rax + 80], r10\n mov [rax + 88], r11\n"
        "  mov [rax + 96], r12\n mov [rax + 104], r13\n mov [rax + 112], r14\n mov [rax + 120], r15\n"
        "  mov rsp, [rip + ir_diff_saved_rsp]\n"
        "  pushfq\n pop qword ptr [rax + 128]\n"
        "  cld\n"
        "  stmxcsr [rax + 136]\n"
        "  movdqu [rax + 144 + 0*16], xmm0\n movdqu [rax + 144 + 1*16], xmm1\n"
        "  movdqu [rax + 144 + 2*16], xmm2\n movdqu [rax + 144 + 3*16], xmm3\n"
        "  movdqu [rax + 144 + 4*16], xmm4\n movdqu [rax + 144 + 5*16], xmm5\n"
        "  movdqu [rax + 144 + 6*16], xmm6\n movdqu [rax + 144 + 7*16], xmm7\n"
        "  movdqu [rax + 144 + 8*16], xmm8\n movdqu [rax + 144 + 9*16], xmm9\n"
        "  movdqu [rax + 144 + 10*16], xmm10\n movdqu [rax + 144 + 11*16], xmm11\n"
        "  movdqu [rax + 144 + 12*16], xmm12\n movdqu [rax + 144 + 13*16], xmm13\n"
        "  movdqu [rax + 144 + 14*16], xmm14\n movdqu [rax + 144 + 15*16], xmm15\n"
        "  cmp byte ptr [rip + ir_diff_avx], 0\n"
        "  je ir_diff_save_sse\n"
        "  vextracti128 [rax + 912 + 0*16], ymm0, 1\n vextracti128 [rax + 912 + 1*16], ymm1, 1\n"
        "  vextracti128 [rax + 912 + 2*16], ymm2, 1\n vextracti128 [rax + 912 + 3*16], ymm3, 1\n"
        "  vextracti128 [rax + 912 + 4*16], ymm4, 1\n vextracti128 [rax + 912 + 5*16], ymm5, 1\n"
        "  vextracti128 [rax + 912 + 6*16], ymm6, 1\n vextracti128 [rax + 912 + 7*16], ymm7, 1\n"
        "  vextracti128 [rax + 912 + 8*16], ymm8, 1\n vextracti128 [rax + 912 + 9*16], ymm9, 1\n"
        "  vextracti128 [rax + 912 + 10*16], ymm10, 1\n vextracti128 [rax + 912 + 11*16], ymm11, 1\n"
        "  vextracti128 [rax + 912 + 12*16], ymm12, 1\n vextracti128 [rax + 912 + 13*16], ymm13, 1\n"
        "  vextracti128 [rax + 912 + 14*16], ymm14, 1\n vextracti128 [rax + 912 + 15*16], ymm15, 1\n"
        "  vzeroupper\n"
        "ir_diff_save_sse:\n"
        "  fxsave64 [rax + 400]\n fninit\n"
        "  mov rcx, [rip + ir_diff_rax]\n mov [rax + 0], rcx\n"
        "  mov eax, 0x1f80\n push rax\n ldmxcsr [rsp]\n pop rax\n"
        "  pop r15\n pop r14\n pop r13\n pop r12\n pop rbp\n pop rbx\n"
        "  ret\n"
        ".data\n"
        "ir_diff_code: .quad 0\n"
        "ir_diff_rax: .quad 0\n"
        ".text\n"
        ".att_syntax prefix\n");

_Static_assert(offsetof(Regs, rflags) == 128 && offsetof(Regs, mxcsr) == 136 && offsetof(Regs, xmm) == 144 &&
                   offsetof(Regs, fx) == 400 && offsetof(Regs, ymmh) == 912,
               "layout");

// ---- Native faults ---------------------------------------------------------------------------

static sigjmp_buf fault_jump;
static volatile int fault_signal, fault_code;
static volatile uint64_t fault_rip, fault_addr;

static Regs fault_regs;

// The interpreter's direct path faults on this host, too: back to run_ir, which abandons the block.
static sigjmp_buf interp_jump;
static volatile int in_interp;
static volatile uint64_t interp_fault_addr;
static unsigned abandoned;

static void on_fault(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    if (in_interp) {
        in_interp = 0;
        fault_signal = sig;
        fault_code = info->si_code;
        interp_fault_addr = (uint64_t)(uintptr_t)info->si_addr;
        siglongjmp(interp_jump, 1);
    }
    const greg_t *g = uc->uc_mcontext.gregs;
    static const int order[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                  REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    fault_signal = sig;
    fault_code = info->si_code;
    fault_addr = (uint64_t)(uintptr_t)info->si_addr;
    fault_rip = (uint64_t)g[REG_RIP];
    for (int i = 0; i < 16; ++i) fault_regs.gpr[i] = (uint64_t)g[order[i]];
    fault_regs.rflags = (uint64_t)g[REG_EFL];
    fault_regs.mxcsr = uc->uc_mcontext.fpregs->mxcsr;
    memcpy(fault_regs.xmm, uc->uc_mcontext.fpregs->_xmm, sizeof fault_regs.xmm);
    memcpy(fault_regs.fx, uc->uc_mcontext.fpregs, 512);
    {
        // An XSAVE frame whose header says the x87 is in its initial state: FNINIT's.
        const unsigned char *frame = (const unsigned char *)uc->uc_mcontext.fpregs;
        uint32_t magic;
        uint64_t bv;
        memcpy(&magic, frame + 464, 4);
        memcpy(&bv, frame + 512, 8);
        if (magic == 0x46505853u && !(bv & 1)) {
            memset(fault_regs.fx, 0, 24);
            memset(fault_regs.fx + 32, 0, 128);
            fault_regs.fx[0] = 0x7f, fault_regs.fx[1] = 0x03;
        }
        // The YMM registers' upper halves, at 576 of the frame's XSAVE area (0 in their initial state).
        if (magic == 0x46505853u && (bv & 4)) memcpy(fault_regs.ymmh, frame + 576, sizeof fault_regs.ymmh);
        else memset(fault_regs.ymmh, 0, sizeof fault_regs.ymmh);
    }
    // Back on the host's own stack, with the host's MXCSR and DF.
    uint32_t mxcsr = 0x1f80;
    __asm__ volatile("ldmxcsr %0\n cld" ::"m"(mxcsr));
    siglongjmp(fault_jump, 1);
}

// ---- Random state ----------------------------------------------------------------------------

static uint64_t rng_state;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}
static unsigned rn(unsigned n) { return (unsigned)(rnd() % n); }

static uint64_t interesting(void) {
    static const uint64_t values[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000,
                                      0xffffffff, UINT64_C(0x100000000), UINT64_C(0x7fffffffffffffff),
                                      UINT64_C(0x8000000000000000), UINT64_MAX, 63, 64, 31, 32, 15, 16, 7, 8};
    switch (rn(4)) {
    case 0: return values[rn(sizeof values / sizeof values[0])];
    case 1: return rnd() & 0xff;
    case 2: return (uint64_t)(int64_t)(int32_t)rnd();
    default: return rnd();
    }
}

static void random_float_lane(unsigned char *p, unsigned size) {
    static const uint32_t f32s[] = {0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000,
                                    0x7fa00000, 0xffc00000, 0x00000001, 0x007fffff, 0x00800000, 0x4b000000, 0x4f000000,
                                    0xcf000000, 0x3f000000, 0x3fc00000, 0x40200000, 0x5f000000, 0xdf000000};
    static const uint64_t f64s[] = {0, UINT64_C(0x8000000000000000), UINT64_C(0x3ff0000000000000),
                                    UINT64_C(0xbff0000000000000), UINT64_C(0x7ff0000000000000),
                                    UINT64_C(0xfff0000000000000), UINT64_C(0x7ff8000000000000),
                                    UINT64_C(0x7ff4000000000000), UINT64_C(0x0000000000000001),
                                    UINT64_C(0x000fffffffffffff), UINT64_C(0x0010000000000000),
                                    UINT64_C(0x41e0000000000000), UINT64_C(0xc1e0000000000000),
                                    UINT64_C(0x43e0000000000000), UINT64_C(0x3fe0000000000000),
                                    UINT64_C(0x3ff8000000000000), UINT64_C(0x4004000000000000),
                                    UINT64_C(0x4330000000000000)};
    if (size == 4) {
        uint32_t v = rn(3) ? f32s[rn(sizeof f32s / 4)] : (uint32_t)rnd();
        if (rn(4) == 0) v = (uint32_t)((rnd() & 0x3ff) << 20) ^ 0x3f800000u ^ (uint32_t)(rnd() & 0xfffff);
        memcpy(p, &v, 4);
    } else {
        uint64_t v = rn(3) ? f64s[rn(sizeof f64s / 8)] : rnd();
        if (rn(4) == 0) v = ((rnd() & 0x3ff) << 52) ^ UINT64_C(0x3ff0000000000000) ^ (rnd() & UINT64_C(0xfffffffffffff));
        memcpy(p, &v, 8);
    }
}

static void random_xmm(unsigned char *x) {
    switch (rn(3)) {
    case 0:
        for (unsigned i = 0; i < 16; ++i) x[i] = (unsigned char)rnd();
        break;
    case 1:
        for (unsigned i = 0; i < 16; i += 4) random_float_lane(x + i, 4);
        break;
    default:
        for (unsigned i = 0; i < 16; i += 8) random_float_lane(x + i, 8);
        break;
    }
}

// ---- x87 values ------------------------------------------------------------------------------

static unsigned char *data; // DATA, mapped

static void put80(unsigned char *p, uint16_t se, uint64_t sig) {
    memcpy(p, &sig, 8);
    memcpy(p + 8, &se, 2);
}

// An extended value: every class the x87 tells apart (zeros, denormals, pseudo-denormals, normals,
// infinities, NaNs, the indefinite, unnormals, pseudo-infinities and pseudo-NaNs), and normals that
// round in interesting ways: integers, halves, values near the integer and float limits.
static void random_ext(unsigned char *p) {
    uint16_t sign = rn(2) ? 0x8000 : 0;
    uint64_t r = rnd(), j = UINT64_C(1) << 63;
    switch (rn(20)) {
    case 0: put80(p, sign, 0); break;
    case 1: put80(p, sign, r >> (1 + rn(63))); break;             // denormal
    case 2: put80(p, sign, j | r); break;                          // pseudo-denormal
    case 3: put80(p, sign | 0x7fff, j); break;                     // infinity
    case 4: put80(p, sign | 0x7fff, j | UINT64_C(1) << 62 | (rn(2) ? r >> 2 : 0)); break; // QNaN
    case 5: put80(p, sign | 0x7fff, j | ((r >> 2) | 1)); break;   // SNaN
    case 6: put80(p, 0xffff, UINT64_C(0xc000000000000000)); break; // indefinite
    case 7: put80(p, (uint16_t)(sign | (1 + rn(0x7ffe))), r >> 1); break; // unnormal
    case 8: put80(p, sign | 0x7fff, r >> 1); break;               // pseudo-infinity, pseudo-NaN
    case 9: { // an integer, sometimes plus a half
        unsigned k = rn(63);
        uint64_t sig = (j | r) & ~((UINT64_C(1) << (63 - k)) - 1);
        if (rn(2)) sig |= UINT64_C(1) << (62 - k);
        put80(p, (uint16_t)(sign | (0x3fff + k)), sig);
        break;
    }
    case 10: put80(p, (uint16_t)(sign | (0x3fff + 14 + rn(3))), j | (r & ~UINT64_C(0xffffffffffff) >> rn(2))); break;
    case 11: put80(p, (uint16_t)(sign | (0x3fff + 30 + rn(3))), j | (r >> rn(64))); break;
    case 12: put80(p, (uint16_t)(sign | (0x3fff + 61 + rn(4))), j | r); break;
    case 13: put80(p, (uint16_t)(sign | (rn(2) ? 1 + rn(80) : 0x7ffe - rn(80))), j | r); break; // extremes
    case 14: put80(p, (uint16_t)(sign | (0x3fff - 126 - rn(30))), j | r); break; // float underflow
    case 15: put80(p, (uint16_t)(sign | (0x3fff - 1022 - rn(60))), j | r); break;           // double underflow
    case 16: put80(p, (uint16_t)(sign | (0x3fff + 127 + rn(2))), rn(2) ? ~UINT64_C(0) << rn(40) : j | r); break;
    case 17: put80(p, (uint16_t)(sign | (0x3fff + 1023 + rn(2))), rn(2) ? ~UINT64_C(0) << rn(11) : j | r); break;
    case 18: put80(p, (uint16_t)(sign | 0x3fff), j | (rn(2) ? 0 : r >> rn(64))); break;     // 1 and above
    default: put80(p, (uint16_t)(sign | (0x3fff - 40 + rn(80))), j | r); break;
    }
}

// A value programs compute with: a double or a single of moderate size, as an extended value.
static void everyday_ext(unsigned char *p) {
    uint16_t sign = rn(2) ? 0x8000 : 0;
    uint64_t digits = rn(4) ? rnd() : rnd() << rn(63);
    unsigned kept = rn(3) == 0 ? 24 : 53;
    if (rn(12) == 0) put80(p, sign, 0);
    else put80(p, (uint16_t)(sign | (0x3fff - 30 + (rn(3) ? 28 + rn(5) : rn(60)))),
               (UINT64_C(1) << 63 | digits) & ~((UINT64_C(1) << (64 - kept)) - 1));
}

// An x87 state in FXSAVE64's layout (around the MXCSR and the XMM registers in `regs`).
static void random_x87(Regs *regs) {
    unsigned char *fx = regs->fx;
    memset(fx, 0, 512);
    uint16_t fcw = (uint16_t)(0x40 | (rn(6) ? 0x3f : rnd() & 0x3f) | rn(4) << 8 | rn(4) << 10 | (rn(8) ? 0 : 0x1000));
    if (rn(3) == 0) fcw = (uint16_t)((fcw & ~0x300) | 0x300);
    uint16_t fsw = (uint16_t)((rn(3) ? 0 : rnd() & 0x7f) | (rnd() & 0x4700) | rn(8) << 11);
    if (rn(4)) fsw &= (uint16_t)~(fsw & 0x3f & ~fcw); // mostly none pending
    memcpy(fx, &fcw, 2);
    memcpy(fx + 2, &fsw, 2);
    fx[4] = (uint8_t)(rn(3) == 0 ? 0xff : rn(3) == 0 ? 0 : rnd());
    uint16_t fop = (uint16_t)(rnd() & 0x7ff);
    uint64_t fip = rnd() & UINT64_C(0x7fffffffffff), fdp = rnd() & UINT64_C(0x7fffffffffff);
    memcpy(fx + 6, &fop, 2);
    memcpy(fx + 8, &fip, 8);
    memcpy(fx + 16, &fdp, 8);
    memcpy(fx + 24, &regs->mxcsr, 4);
    for (unsigned i = 0; i < 8; ++i) {
        random_ext(fx + 32 + 16 * i);
        uint64_t junk = rnd();
        memcpy(fx + 32 + 16 * i + 10, &junk, 6);
    }
    memcpy(fx + 160, regs->xmm, 256);
    if (rn(4)) { // as programs have it: masked, inexact already, half of the stack in use
        fcw = (uint16_t)(0x7f | (rn(8) ? rn(2) << 9 : 0x300) | (rn(6) ? 0 : rn(4) << 10));
        fsw = (uint16_t)((fsw & 0x7f00) | (rn(8) ? 0x20 : 0));
        unsigned top = fsw >> 11 & 7, used = 1 + rn(6);
        uint8_t valid = 0;
        for (unsigned i = 0; i < used; ++i) valid |= (uint8_t)(1u << ((top + i) & 7)), everyday_ext(fx + 32 + 16 * i);
        memcpy(fx, &fcw, 2);
        memcpy(fx + 2, &fsw, 2);
        fx[4] = valid;
    }
}

// The registers as compiled code leaves them in the state (x87.h, "Values"): doubles where they are
// ones, so that a block starts with some.
static void tag_doubles(unsigned char *fx) {
    for (unsigned i = 0; i < 8; ++i) {
        unsigned char *p = fx + 32 + 16 * i;
        uint64_t sig, se;
        memcpy(&sig, p, 8);
        memcpy(&se, p + 8, 8);
        unsigned exp = se & 0x7fff;
        int zero = !exp && !sig, inside = sig >> 63 && !(sig & 0x7ff) && exp >= X86_X87_DOUBLE_MIN && exp <= X86_X87_DOUBLE_MAX;
        if (se >> 16 || (!zero && !inside) || rn(8) == 0) continue;
        uint64_t bits = (se >> 15) << 63 | (zero ? 0 : (uint64_t)(exp - 0x3c00) << 52 | sig << 1 >> 12), tag = X86_X87_TAG_DOUBLE;
        memcpy(p, &bits, 8);
        memcpy(p + 8, &tag, 8);
    }
}

static int x87_transcendental(const X86Decoded *d, const unsigned char *bytes) {
    if (d->map != 0 || d->opcode != 0xd9) return 0;
    unsigned m = bytes[d->modrm_pos];
    return m == 0xf0 || m == 0xf1 || m == 0xf2 || m == 0xf3 || m == 0xf9 || m == 0xfb || m == 0xfe || m == 0xff;
}

// ---- Instructions ----------------------------------------------------------------------------

enum {
    G_MODRM = 1,   // has ModRM (the decoder knows; this says the generator picks one)
    G_FLOAT = 2,   // floating point: XMM registers and memory hold floats
    G_ROUND = 4,   // depends on MXCSR's rounding control (conversions, ROUND)
    G_NO66 = 8,    // no 66 prefix
    G_NOREX_W = 16,
    G_REG = 32,    // register form only
    G_MEM = 64,    // memory form only
    G_BRANCH = 128, // its target, if taken, is the second exit
    G_STACK_FLAGS = 256, // POPF: the stack's top is flags it may load
    G_X87 = 512,         // the x87 (and FXSAVE, FXRSTOR): random x87 state, x87 operands in memory
};

// VEX's (x86-64-v3): Spec.vex
enum {
    V_VEX = 1,     // VEX-encoded (the map and pp are VEX's)
    V_L0 = 2,      // VEX.L 0 only (1 is #UD, or another instruction)
    V_L1 = 4,      // VEX.L 1 only
    V_W0 = 8,      // VEX.W 0 only
    V_W1 = 16,     // VEX.W 1 only
    V_NOV = 32,    // VEX.vvvv unused (1111b; another value is #UD)
    V_GATHER = 64, // VSIB: the index is a vector register
    V_MASKED = 128, // VMASKMOV, VPMASKMOV: near the guard page more often
    V_XSAVE = 256,  // XSAVE, XSAVEOPT, XRSTOR (legacy-encoded): RFBM, an aligned area, XRSTOR's image
    V_NOV_MEM = 512, // VEX.vvvv unused in the memory form (VMOVSS, VMOVSD)
    V_V3 = 1024,     // legacy-encoded, beyond x86-64-v2
};

typedef struct {
    uint8_t map, opcode;
    uint8_t pp;      // 0 none, 0x66, 0xf3, 0xf2: the mandatory prefix
    uint16_t flags;
    int8_t reg;      // ModRM.reg, or -1 for any
    uint16_t vex;    // V_*
} Spec;

// x86-64-v3-crypto beyond x86-64-v2 (VEX and the rest), generated where this CPU has all of it.
#define VX(map, op, pp, flags, vex) {map, op, pp, flags, ANY, V_VEX | (vex)}
#define VXR(map, op, pp, flags, reg, vex) {map, op, pp, flags, reg, V_VEX | (vex)}

#define ANY -1
static const Spec specs[] = {
    // ALU
    {0, 0x00, 0, 0, ANY, 0}, {0, 0x01, 0, 0, ANY, 0}, {0, 0x02, 0, 0, ANY, 0}, {0, 0x03, 0, 0, ANY, 0}, {0, 0x04, 0, 0, ANY, 0},
    {0, 0x05, 0, 0, ANY, 0}, {0, 0x08, 0, 0, ANY, 0}, {0, 0x09, 0, 0, ANY, 0}, {0, 0x0b, 0, 0, ANY, 0}, {0, 0x0d, 0, 0, ANY, 0},
    {0, 0x10, 0, 0, ANY, 0}, {0, 0x11, 0, 0, ANY, 0}, {0, 0x13, 0, 0, ANY, 0}, {0, 0x15, 0, 0, ANY, 0}, {0, 0x18, 0, 0, ANY, 0},
    {0, 0x19, 0, 0, ANY, 0}, {0, 0x1b, 0, 0, ANY, 0}, {0, 0x1c, 0, 0, ANY, 0}, {0, 0x20, 0, 0, ANY, 0}, {0, 0x21, 0, 0, ANY, 0},
    {0, 0x23, 0, 0, ANY, 0}, {0, 0x25, 0, 0, ANY, 0}, {0, 0x28, 0, 0, ANY, 0}, {0, 0x29, 0, 0, ANY, 0}, {0, 0x2b, 0, 0, ANY, 0},
    {0, 0x2c, 0, 0, ANY, 0}, {0, 0x30, 0, 0, ANY, 0}, {0, 0x31, 0, 0, ANY, 0}, {0, 0x33, 0, 0, ANY, 0}, {0, 0x35, 0, 0, ANY, 0},
    {0, 0x38, 0, 0, ANY, 0}, {0, 0x39, 0, 0, ANY, 0}, {0, 0x3a, 0, 0, ANY, 0}, {0, 0x3b, 0, 0, ANY, 0}, {0, 0x3d, 0, 0, ANY, 0},
    {0, 0x80, 0, 0, ANY, 0}, {0, 0x81, 0, 0, ANY, 0}, {0, 0x83, 0, 0, ANY, 0}, {0, 0x84, 0, 0, ANY, 0}, {0, 0x85, 0, 0, ANY, 0},
    {0, 0x86, 0, 0, ANY, 0}, {0, 0x87, 0, 0, ANY, 0}, {0, 0x88, 0, 0, ANY, 0}, {0, 0x89, 0, 0, ANY, 0}, {0, 0x8a, 0, 0, ANY, 0},
    {0, 0x8b, 0, 0, ANY, 0}, {0, 0x8d, 0, G_MEM, ANY, 0}, {0, 0x63, 0, 0, ANY, 0}, {0, 0x69, 0, 0, ANY, 0}, {0, 0x6b, 0, 0, ANY, 0},
    {0, 0xa8, 0, 0, ANY, 0}, {0, 0xa9, 0, 0, ANY, 0}, {0, 0xb0, 0, 0, ANY, 0}, {0, 0xb3, 0, 0, ANY, 0}, {0, 0xb8, 0, 0, ANY, 0},
    {0, 0xbd, 0, 0, ANY, 0}, {0, 0xc6, 0, 0, 0, 0}, {0, 0xc7, 0, 0, 0, 0},
    // stack
    {0, 0x50, 0, G_NO66, ANY, 0}, {0, 0x53, 0, G_NO66, ANY, 0}, {0, 0x58, 0, G_NO66, ANY, 0}, {0, 0x5d, 0, G_NO66, ANY, 0},
    {0, 0x68, 0, G_NO66, ANY, 0}, {0, 0x6a, 0, G_NO66, ANY, 0}, {0, 0x8f, 0, G_NO66, 0, 0}, {0, 0xff, 0, G_NO66, 6, 0},
    {0, 0x9c, 0, G_NO66, ANY, 0}, {0, 0x9d, 0, G_NO66 | G_STACK_FLAGS, ANY, 0}, {0, 0xc9, 0, G_NO66, ANY, 0},
    // misc
    {0, 0x90, 0, 0, ANY, 0}, {0, 0x91, 0, 0, ANY, 0}, {0, 0x97, 0, 0, ANY, 0}, {0, 0x98, 0, 0, ANY, 0}, {0, 0x99, 0, 0, ANY, 0},
    {0, 0x9e, 0, 0, ANY, 0}, {0, 0x9f, 0, 0, ANY, 0}, {0, 0xd7, 0, 0, ANY, 0}, {0, 0xf5, 0, 0, ANY, 0}, {0, 0xf8, 0, 0, ANY, 0},
    {0, 0xf9, 0, 0, ANY, 0}, {0, 0xfc, 0, 0, ANY, 0}, {0, 0xfd, 0, 0, ANY, 0},
    // shifts and rotates
    {0, 0xc0, 0, 0, ANY, 0}, {0, 0xc1, 0, 0, ANY, 0}, {0, 0xd0, 0, 0, ANY, 0}, {0, 0xd1, 0, 0, ANY, 0}, {0, 0xd2, 0, 0, ANY, 0},
    {0, 0xd3, 0, 0, ANY, 0},
    // group 3, 4, 5
    {0, 0xf6, 0, 0, ANY, 0}, {0, 0xf7, 0, 0, ANY, 0}, {0, 0xfe, 0, 0, 0, 0}, {0, 0xfe, 0, 0, 1, 0}, {0, 0xff, 0, 0, 0, 0},
    {0, 0xff, 0, 0, 1, 0},
    // strings, with and without REP
    {0, 0xa4, 0, 0, ANY, 0}, {0, 0xa5, 0, 0, ANY, 0}, {0, 0xa6, 0, 0, ANY, 0}, {0, 0xa7, 0, 0, ANY, 0}, {0, 0xaa, 0, 0, ANY, 0},
    {0, 0xab, 0, 0, ANY, 0}, {0, 0xac, 0, 0, ANY, 0}, {0, 0xad, 0, 0, ANY, 0}, {0, 0xae, 0, 0, ANY, 0}, {0, 0xaf, 0, 0, ANY, 0},
    {0, 0xa4, 0xf3, 0, ANY, 0}, {0, 0xa5, 0xf3, 0, ANY, 0}, {0, 0xa6, 0xf3, 0, ANY, 0}, {0, 0xa7, 0xf2, 0, ANY, 0},
    {0, 0xaa, 0xf3, 0, ANY, 0}, {0, 0xab, 0xf3, 0, ANY, 0}, {0, 0xae, 0xf2, 0, ANY, 0}, {0, 0xaf, 0xf3, 0, ANY, 0},
    // control flow: the target, when taken, is the second exit
    {0, 0x70, 0, G_BRANCH, ANY, 0}, {0, 0x72, 0, G_BRANCH, ANY, 0}, {0, 0x74, 0, G_BRANCH, ANY, 0}, {0, 0x76, 0, G_BRANCH, ANY, 0},
    {0, 0x78, 0, G_BRANCH, ANY, 0}, {0, 0x7a, 0, G_BRANCH, ANY, 0}, {0, 0x7c, 0, G_BRANCH, ANY, 0}, {0, 0x7e, 0, G_BRANCH, ANY, 0},
    {0, 0x7f, 0, G_BRANCH, ANY, 0}, {0, 0x7d, 0, G_BRANCH, ANY, 0}, {0, 0xeb, 0, G_BRANCH, ANY, 0}, {0, 0xe3, 0, G_BRANCH, ANY, 0},
    {0, 0xe2, 0, G_BRANCH, ANY, 0}, {0, 0xe1, 0, G_BRANCH, ANY, 0}, {1, 0x85, 0, G_BRANCH, ANY, 0}, {1, 0x8c, 0, G_BRANCH, ANY, 0},
    // traps
    {0, 0xcc, 0, 0, ANY, 0}, {0, 0xf4, 0, 0, ANY, 0}, {1, 0x0b, 0, 0, ANY, 0},
    // 0F
    {1, 0x40, 0, 0, ANY, 0}, {1, 0x42, 0, 0, ANY, 0}, {1, 0x44, 0, 0, ANY, 0}, {1, 0x47, 0, 0, ANY, 0}, {1, 0x4a, 0, 0, ANY, 0},
    {1, 0x4c, 0, 0, ANY, 0}, {1, 0x4f, 0, 0, ANY, 0}, {1, 0x90, 0, 0, ANY, 0}, {1, 0x93, 0, 0, ANY, 0}, {1, 0x95, 0, 0, ANY, 0},
    {1, 0x96, 0, 0, ANY, 0}, {1, 0x9a, 0, 0, ANY, 0}, {1, 0x9c, 0, 0, ANY, 0}, {1, 0x9f, 0, 0, ANY, 0},
    {1, 0xa3, 0, G_REG, ANY, 0}, {1, 0xab, 0, G_REG, ANY, 0}, {1, 0xb3, 0, G_REG, ANY, 0}, {1, 0xbb, 0, G_REG, ANY, 0},
    {1, 0xba, 0, 0, 4, 0}, {1, 0xba, 0, 0, 5, 0}, {1, 0xba, 0, 0, 6, 0}, {1, 0xba, 0, 0, 7, 0},
    {1, 0xa4, 0, G_NO66, ANY, 0}, {1, 0xa5, 0, G_NO66, ANY, 0}, {1, 0xac, 0, G_NO66, ANY, 0}, {1, 0xad, 0, G_NO66, ANY, 0},
    {1, 0xaf, 0, 0, ANY, 0}, {1, 0xb0, 0, 0, ANY, 0}, {1, 0xb1, 0, 0, ANY, 0}, {1, 0xb6, 0, 0, ANY, 0}, {1, 0xb7, 0, 0, ANY, 0},
    {1, 0xbe, 0, 0, ANY, 0}, {1, 0xbf, 0, 0, ANY, 0}, {1, 0xb8, 0xf3, 0, ANY, 0}, {1, 0xbc, 0, 0, ANY, 0}, {1, 0xbd, 0, 0, ANY, 0},
    {1, 0xc0, 0, 0, ANY, 0}, {1, 0xc1, 0, 0, ANY, 0}, {1, 0xc7, 0, G_MEM | G_NO66, 1, 0}, {1, 0xc8, 0, G_NO66, ANY, 0},
    {1, 0xcb, 0, G_NO66, ANY, 0}, {1, 0x1f, 0, 0, 0, 0}, {1, 0xae, 0, G_MEM | G_NO66 | G_NOREX_W, 3, 0},
    // SSE: moves
    {1, 0x10, 0, G_FLOAT, ANY, 0}, {1, 0x10, 0x66, G_FLOAT, ANY, 0}, {1, 0x10, 0xf3, G_FLOAT, ANY, 0}, {1, 0x10, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x11, 0, G_FLOAT, ANY, 0}, {1, 0x11, 0xf3, G_FLOAT, ANY, 0}, {1, 0x11, 0xf2, G_FLOAT, ANY, 0}, {1, 0x12, 0, 0, ANY, 0},
    {1, 0x12, 0xf3, 0, ANY, 0}, {1, 0x12, 0xf2, 0, ANY, 0}, {1, 0x13, 0, G_MEM, ANY, 0}, {1, 0x14, 0, 0, ANY, 0},
    {1, 0x15, 0x66, 0, ANY, 0}, {1, 0x16, 0, 0, ANY, 0}, {1, 0x16, 0xf3, 0, ANY, 0}, {1, 0x17, 0x66, G_MEM, ANY, 0},
    {1, 0x28, 0, 0, ANY, 0}, {1, 0x29, 0x66, 0, ANY, 0}, {1, 0x2b, 0, G_MEM, ANY, 0}, {1, 0x6e, 0x66, 0, ANY, 0},
    {1, 0x6f, 0x66, 0, ANY, 0}, {1, 0x6f, 0xf3, 0, ANY, 0}, {1, 0x7e, 0x66, 0, ANY, 0}, {1, 0x7e, 0xf3, 0, ANY, 0},
    {1, 0x7f, 0x66, 0, ANY, 0}, {1, 0x7f, 0xf3, 0, ANY, 0}, {1, 0xd6, 0x66, 0, ANY, 0}, {1, 0xe7, 0x66, G_MEM, ANY, 0},
    {1, 0xc3, 0, G_MEM, ANY, 0}, {1, 0x50, 0, G_REG | G_FLOAT, ANY, 0}, {1, 0x50, 0x66, G_REG | G_FLOAT, ANY, 0},
    {1, 0xd7, 0x66, G_REG, ANY, 0}, {1, 0xf0, 0xf2, G_MEM, ANY, 0}, {1, 0xf7, 0x66, G_REG, ANY, 0},
    // SSE: floating point
    {1, 0x51, 0, G_FLOAT, ANY, 0}, {1, 0x51, 0x66, G_FLOAT, ANY, 0}, {1, 0x51, 0xf3, G_FLOAT, ANY, 0}, {1, 0x51, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x54, 0, G_FLOAT, ANY, 0}, {1, 0x55, 0x66, G_FLOAT, ANY, 0}, {1, 0x56, 0, G_FLOAT, ANY, 0}, {1, 0x57, 0x66, G_FLOAT, ANY, 0},
    {1, 0x58, 0, G_FLOAT, ANY, 0}, {1, 0x58, 0x66, G_FLOAT, ANY, 0}, {1, 0x58, 0xf3, G_FLOAT, ANY, 0}, {1, 0x58, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x59, 0, G_FLOAT, ANY, 0}, {1, 0x59, 0x66, G_FLOAT, ANY, 0}, {1, 0x59, 0xf3, G_FLOAT, ANY, 0}, {1, 0x59, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x5c, 0, G_FLOAT, ANY, 0}, {1, 0x5c, 0x66, G_FLOAT, ANY, 0}, {1, 0x5c, 0xf3, G_FLOAT, ANY, 0}, {1, 0x5c, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x5d, 0, G_FLOAT, ANY, 0}, {1, 0x5d, 0x66, G_FLOAT, ANY, 0}, {1, 0x5d, 0xf3, G_FLOAT, ANY, 0}, {1, 0x5d, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x5e, 0, G_FLOAT, ANY, 0}, {1, 0x5e, 0x66, G_FLOAT, ANY, 0}, {1, 0x5e, 0xf3, G_FLOAT, ANY, 0}, {1, 0x5e, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x5f, 0, G_FLOAT, ANY, 0}, {1, 0x5f, 0x66, G_FLOAT, ANY, 0}, {1, 0x5f, 0xf3, G_FLOAT, ANY, 0}, {1, 0x5f, 0xf2, G_FLOAT, ANY, 0},
    {1, 0xc2, 0, G_FLOAT, ANY, 0}, {1, 0xc2, 0x66, G_FLOAT, ANY, 0}, {1, 0xc2, 0xf3, G_FLOAT, ANY, 0}, {1, 0xc2, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x2e, 0, G_FLOAT, ANY, 0}, {1, 0x2e, 0x66, G_FLOAT, ANY, 0}, {1, 0x2f, 0, G_FLOAT, ANY, 0}, {1, 0x2f, 0x66, G_FLOAT, ANY, 0},
    {1, 0x7c, 0x66, G_FLOAT, ANY, 0}, {1, 0x7c, 0xf2, G_FLOAT, ANY, 0}, {1, 0x7d, 0x66, G_FLOAT, ANY, 0}, {1, 0xd0, 0xf2, G_FLOAT, ANY, 0},
    {1, 0xd0, 0x66, G_FLOAT, ANY, 0}, {1, 0xc6, 0, G_FLOAT, ANY, 0}, {1, 0xc6, 0x66, G_FLOAT, ANY, 0},
    // SSE: conversions
    {1, 0x2a, 0xf3, G_ROUND, ANY, 0}, {1, 0x2a, 0xf2, G_ROUND, ANY, 0}, {1, 0x2c, 0xf3, G_FLOAT, ANY, 0}, {1, 0x2c, 0xf2, G_FLOAT, ANY, 0},
    {1, 0x2d, 0xf3, G_FLOAT | G_ROUND, ANY, 0}, {1, 0x2d, 0xf2, G_FLOAT | G_ROUND, ANY, 0}, {1, 0x5a, 0, G_FLOAT, ANY, 0},
    {1, 0x5a, 0x66, G_FLOAT | G_ROUND, ANY, 0}, {1, 0x5a, 0xf3, G_FLOAT, ANY, 0}, {1, 0x5a, 0xf2, G_FLOAT | G_ROUND, ANY, 0},
    {1, 0x5b, 0, G_ROUND, ANY, 0}, {1, 0x5b, 0x66, G_FLOAT | G_ROUND, ANY, 0}, {1, 0x5b, 0xf3, G_FLOAT, ANY, 0},
    {1, 0xe6, 0x66, G_FLOAT, ANY, 0}, {1, 0xe6, 0xf3, 0, ANY, 0}, {1, 0xe6, 0xf2, G_FLOAT | G_ROUND, ANY, 0},
    {3, 0x08, 0x66, G_FLOAT | G_ROUND, ANY, 0}, {3, 0x09, 0x66, G_FLOAT | G_ROUND, ANY, 0}, {3, 0x0a, 0x66, G_FLOAT | G_ROUND, ANY, 0},
    {3, 0x0b, 0x66, G_FLOAT | G_ROUND, ANY, 0}, {3, 0x40, 0x66, G_FLOAT, ANY, 0}, {3, 0x41, 0x66, G_FLOAT, ANY, 0},
    // SSE: integers
    {1, 0x60, 0x66, 0, ANY, 0}, {1, 0x61, 0x66, 0, ANY, 0}, {1, 0x62, 0x66, 0, ANY, 0}, {1, 0x63, 0x66, 0, ANY, 0},
    {1, 0x64, 0x66, 0, ANY, 0}, {1, 0x65, 0x66, 0, ANY, 0}, {1, 0x66, 0x66, 0, ANY, 0}, {1, 0x67, 0x66, 0, ANY, 0},
    {1, 0x68, 0x66, 0, ANY, 0}, {1, 0x69, 0x66, 0, ANY, 0}, {1, 0x6a, 0x66, 0, ANY, 0}, {1, 0x6b, 0x66, 0, ANY, 0},
    {1, 0x6c, 0x66, 0, ANY, 0}, {1, 0x6d, 0x66, 0, ANY, 0}, {1, 0x70, 0x66, 0, ANY, 0}, {1, 0x70, 0xf2, 0, ANY, 0},
    {1, 0x70, 0xf3, 0, ANY, 0}, {1, 0x71, 0x66, G_REG, 2, 0}, {1, 0x71, 0x66, G_REG, 4, 0}, {1, 0x71, 0x66, G_REG, 6, 0},
    {1, 0x72, 0x66, G_REG, 2, 0}, {1, 0x72, 0x66, G_REG, 4, 0}, {1, 0x72, 0x66, G_REG, 6, 0}, {1, 0x73, 0x66, G_REG, 2, 0},
    {1, 0x73, 0x66, G_REG, 3, 0}, {1, 0x73, 0x66, G_REG, 6, 0}, {1, 0x73, 0x66, G_REG, 7, 0}, {1, 0x74, 0x66, 0, ANY, 0},
    {1, 0x75, 0x66, 0, ANY, 0}, {1, 0x76, 0x66, 0, ANY, 0}, {1, 0xc4, 0x66, 0, ANY, 0}, {1, 0xc5, 0x66, G_REG, ANY, 0},
    {1, 0xd1, 0x66, 0, ANY, 0}, {1, 0xd2, 0x66, 0, ANY, 0}, {1, 0xd3, 0x66, 0, ANY, 0}, {1, 0xd4, 0x66, 0, ANY, 0},
    {1, 0xd5, 0x66, 0, ANY, 0}, {1, 0xd8, 0x66, 0, ANY, 0}, {1, 0xd9, 0x66, 0, ANY, 0}, {1, 0xda, 0x66, 0, ANY, 0},
    {1, 0xdb, 0x66, 0, ANY, 0}, {1, 0xdc, 0x66, 0, ANY, 0}, {1, 0xdd, 0x66, 0, ANY, 0}, {1, 0xde, 0x66, 0, ANY, 0},
    {1, 0xdf, 0x66, 0, ANY, 0}, {1, 0xe0, 0x66, 0, ANY, 0}, {1, 0xe1, 0x66, 0, ANY, 0}, {1, 0xe2, 0x66, 0, ANY, 0},
    {1, 0xe3, 0x66, 0, ANY, 0}, {1, 0xe4, 0x66, 0, ANY, 0}, {1, 0xe5, 0x66, 0, ANY, 0}, {1, 0xe8, 0x66, 0, ANY, 0},
    {1, 0xe9, 0x66, 0, ANY, 0}, {1, 0xea, 0x66, 0, ANY, 0}, {1, 0xeb, 0x66, 0, ANY, 0}, {1, 0xec, 0x66, 0, ANY, 0},
    {1, 0xed, 0x66, 0, ANY, 0}, {1, 0xee, 0x66, 0, ANY, 0}, {1, 0xef, 0x66, 0, ANY, 0}, {1, 0xf1, 0x66, 0, ANY, 0},
    {1, 0xf2, 0x66, 0, ANY, 0}, {1, 0xf3, 0x66, 0, ANY, 0}, {1, 0xf4, 0x66, 0, ANY, 0}, {1, 0xf5, 0x66, 0, ANY, 0},
    {1, 0xf6, 0x66, 0, ANY, 0}, {1, 0xf8, 0x66, 0, ANY, 0}, {1, 0xf9, 0x66, 0, ANY, 0}, {1, 0xfa, 0x66, 0, ANY, 0},
    {1, 0xfb, 0x66, 0, ANY, 0}, {1, 0xfc, 0x66, 0, ANY, 0}, {1, 0xfd, 0x66, 0, ANY, 0}, {1, 0xfe, 0x66, 0, ANY, 0},
    {2, 0x00, 0x66, 0, ANY, 0}, {2, 0x01, 0x66, 0, ANY, 0}, {2, 0x02, 0x66, 0, ANY, 0}, {2, 0x03, 0x66, 0, ANY, 0},
    {2, 0x04, 0x66, 0, ANY, 0}, {2, 0x05, 0x66, 0, ANY, 0}, {2, 0x06, 0x66, 0, ANY, 0}, {2, 0x07, 0x66, 0, ANY, 0},
    {2, 0x08, 0x66, 0, ANY, 0}, {2, 0x09, 0x66, 0, ANY, 0}, {2, 0x0a, 0x66, 0, ANY, 0}, {2, 0x0b, 0x66, 0, ANY, 0},
    {2, 0x10, 0x66, 0, ANY, 0}, {2, 0x14, 0x66, G_FLOAT, ANY, 0}, {2, 0x15, 0x66, G_FLOAT, ANY, 0}, {2, 0x17, 0x66, 0, ANY, 0},
    {2, 0x1c, 0x66, 0, ANY, 0}, {2, 0x1d, 0x66, 0, ANY, 0}, {2, 0x1e, 0x66, 0, ANY, 0}, {2, 0x20, 0x66, 0, ANY, 0},
    {2, 0x21, 0x66, 0, ANY, 0}, {2, 0x22, 0x66, 0, ANY, 0}, {2, 0x23, 0x66, 0, ANY, 0}, {2, 0x24, 0x66, 0, ANY, 0},
    {2, 0x25, 0x66, 0, ANY, 0}, {2, 0x28, 0x66, 0, ANY, 0}, {2, 0x29, 0x66, 0, ANY, 0}, {2, 0x2a, 0x66, G_MEM, ANY, 0},
    {2, 0x2b, 0x66, 0, ANY, 0}, {2, 0x30, 0x66, 0, ANY, 0}, {2, 0x31, 0x66, 0, ANY, 0}, {2, 0x32, 0x66, 0, ANY, 0},
    {2, 0x33, 0x66, 0, ANY, 0}, {2, 0x34, 0x66, 0, ANY, 0}, {2, 0x35, 0x66, 0, ANY, 0}, {2, 0x37, 0x66, 0, ANY, 0},
    {2, 0x38, 0x66, 0, ANY, 0}, {2, 0x39, 0x66, 0, ANY, 0}, {2, 0x3a, 0x66, 0, ANY, 0}, {2, 0x3b, 0x66, 0, ANY, 0},
    {2, 0x3c, 0x66, 0, ANY, 0}, {2, 0x3d, 0x66, 0, ANY, 0}, {2, 0x3e, 0x66, 0, ANY, 0}, {2, 0x3f, 0x66, 0, ANY, 0},
    {2, 0x40, 0x66, 0, ANY, 0}, {2, 0x41, 0x66, 0, ANY, 0}, {2, 0xf0, 0xf2, 0, ANY, 0}, {2, 0xf1, 0xf2, 0, ANY, 0},
    {3, 0x0c, 0x66, G_FLOAT, ANY, 0}, {3, 0x0d, 0x66, G_FLOAT, ANY, 0}, {3, 0x0e, 0x66, 0, ANY, 0}, {3, 0x0f, 0x66, 0, ANY, 0},
    {3, 0x14, 0x66, 0, ANY, 0}, {3, 0x15, 0x66, 0, ANY, 0}, {3, 0x16, 0x66, 0, ANY, 0}, {3, 0x17, 0x66, G_FLOAT, ANY, 0},
    {3, 0x20, 0x66, 0, ANY, 0}, {3, 0x21, 0x66, G_FLOAT, ANY, 0}, {3, 0x22, 0x66, 0, ANY, 0}, {3, 0x42, 0x66, 0, ANY, 0},
    // x87: every opcode and ModRM.reg, memory and register forms; FWAIT; FXSAVE, FXRSTOR
#define X87_FORMS(op)                                                                                                  \
    {0, op, 0, G_X87 | G_MEM, 0, 0}, {0, op, 0, G_X87 | G_MEM, 1, 0}, {0, op, 0, G_X87 | G_MEM, 2, 0},                           \
        {0, op, 0, G_X87 | G_MEM, 3, 0}, {0, op, 0, G_X87 | G_MEM, 4, 0}, {0, op, 0, G_X87 | G_MEM, 5, 0},                       \
        {0, op, 0, G_X87 | G_MEM, 6, 0}, {0, op, 0, G_X87 | G_MEM, 7, 0}, {0, op, 0, G_X87 | G_REG, 0, 0},                       \
        {0, op, 0, G_X87 | G_REG, 1, 0}, {0, op, 0, G_X87 | G_REG, 2, 0}, {0, op, 0, G_X87 | G_REG, 3, 0},                       \
        {0, op, 0, G_X87 | G_REG, 4, 0}, {0, op, 0, G_X87 | G_REG, 5, 0}, {0, op, 0, G_X87 | G_REG, 6, 0},                       \
        {0, op, 0, G_X87 | G_REG, 7, 0}
    X87_FORMS(0xd8), X87_FORMS(0xd9), X87_FORMS(0xda), X87_FORMS(0xdb), X87_FORMS(0xdc), X87_FORMS(0xdd),
    X87_FORMS(0xde), X87_FORMS(0xdf), {0, 0x9b, 0, G_X87, ANY, 0},
    {1, 0xae, 0, G_X87 | G_MEM | G_NO66, 0, 0}, {1, 0xae, 0, G_X87 | G_MEM | G_NO66, 1, 0},
    // ---- x86-64-v3-crypto ----
    // legacy-encoded: LZCNT, TZCNT, MOVBE, AES-NI, PCLMULQDQ, XSAVE, XRSTOR, XSAVEOPT
    {1, 0xbc, 0xf3, 0, ANY, V_V3}, {1, 0xbd, 0xf3, 0, ANY, V_V3}, {2, 0xf0, 0, G_MEM | G_NO66, ANY, V_V3},
    {2, 0xf1, 0, G_MEM | G_NO66, ANY, V_V3}, {2, 0xf0, 0x66, G_MEM, ANY, V_V3}, {2, 0xf1, 0x66, G_MEM, ANY, V_V3},
    {2, 0xdb, 0x66, 0, ANY, V_V3}, {2, 0xdc, 0x66, 0, ANY, V_V3}, {2, 0xdd, 0x66, 0, ANY, V_V3}, {2, 0xde, 0x66, 0, ANY, V_V3},
    {2, 0xdf, 0x66, 0, ANY, V_V3}, {3, 0x44, 0x66, 0, ANY, V_V3}, {3, 0xdf, 0x66, 0, ANY, V_V3},
    {1, 0xae, 0, G_MEM | G_NO66, 4, V_XSAVE | V_V3}, {1, 0xae, 0, G_MEM | G_NO66, 5, V_XSAVE | V_V3},
    {1, 0xae, 0, G_MEM | G_NO66, 6, V_XSAVE | V_V3},
    // VEX, map 0F: moves
    VX(1, 0x10, 0, G_FLOAT, V_NOV), VX(1, 0x10, 0x66, G_FLOAT, V_NOV), VX(1, 0x10, 0xf3, G_FLOAT, V_NOV_MEM),
    VX(1, 0x10, 0xf2, G_FLOAT, V_NOV_MEM), VX(1, 0x11, 0, G_FLOAT, V_NOV), VX(1, 0x11, 0x66, G_FLOAT, V_NOV),
    VX(1, 0x11, 0xf3, G_FLOAT, V_NOV_MEM), VX(1, 0x11, 0xf2, G_FLOAT, V_NOV_MEM), VX(1, 0x12, 0, 0, V_L0),
    VX(1, 0x12, 0x66, G_MEM, V_L0), VX(1, 0x13, 0, G_MEM, V_L0 | V_NOV), VX(1, 0x13, 0x66, G_MEM, V_L0 | V_NOV),
    VX(1, 0x16, 0, 0, V_L0), VX(1, 0x16, 0x66, G_MEM, V_L0), VX(1, 0x17, 0, G_MEM, V_L0 | V_NOV),
    VX(1, 0x17, 0x66, G_MEM, V_L0 | V_NOV), VX(1, 0x12, 0xf3, 0, V_NOV), VX(1, 0x16, 0xf3, 0, V_NOV),
    VX(1, 0x12, 0xf2, 0, V_NOV), VX(1, 0x28, 0, 0, V_NOV), VX(1, 0x28, 0x66, 0, V_NOV), VX(1, 0x29, 0, 0, V_NOV),
    VX(1, 0x29, 0x66, 0, V_NOV), VX(1, 0x2b, 0, G_MEM, V_NOV), VX(1, 0x2b, 0x66, G_MEM, V_NOV),
    VX(1, 0x6e, 0x66, 0, V_L0 | V_NOV), VX(1, 0x7e, 0x66, 0, V_L0 | V_NOV), VX(1, 0x7e, 0xf3, 0, V_L0 | V_NOV),
    VX(1, 0xd6, 0x66, 0, V_L0 | V_NOV), VX(1, 0x6f, 0x66, 0, V_NOV), VX(1, 0x6f, 0xf3, 0, V_NOV),
    VX(1, 0x7f, 0x66, 0, V_NOV), VX(1, 0x7f, 0xf3, 0, V_NOV), VX(1, 0xe7, 0x66, G_MEM, V_NOV),
    VX(1, 0xf0, 0xf2, G_MEM, V_NOV), VX(1, 0x50, 0, G_REG | G_FLOAT, V_NOV), VX(1, 0x50, 0x66, G_REG | G_FLOAT, V_NOV),
    VX(1, 0xd7, 0x66, G_REG, V_NOV), VX(1, 0xf7, 0x66, G_REG, V_L0 | V_NOV), VX(1, 0xc4, 0x66, 0, V_L0),
    VX(1, 0xc5, 0x66, G_REG, V_L0 | V_NOV), VX(1, 0x77, 0, 0, V_NOV),
    VXR(1, 0xae, 0, G_MEM, 2, V_L0 | V_NOV), VXR(1, 0xae, 0, G_MEM, 3, V_L0 | V_NOV),
    // VEX, map 0F: floating point
    VX(1, 0x51, 0, G_FLOAT, V_NOV), VX(1, 0x51, 0x66, G_FLOAT, V_NOV), VX(1, 0x51, 0xf3, G_FLOAT, 0),
    VX(1, 0x51, 0xf2, G_FLOAT, 0), VX(1, 0x54, 0, G_FLOAT, 0), VX(1, 0x54, 0x66, G_FLOAT, 0), VX(1, 0x55, 0, G_FLOAT, 0),
    VX(1, 0x55, 0x66, G_FLOAT, 0), VX(1, 0x56, 0, G_FLOAT, 0), VX(1, 0x56, 0x66, G_FLOAT, 0), VX(1, 0x57, 0, G_FLOAT, 0),
    VX(1, 0x57, 0x66, G_FLOAT, 0), VX(1, 0x14, 0, G_FLOAT, 0), VX(1, 0x14, 0x66, G_FLOAT, 0), VX(1, 0x15, 0, G_FLOAT, 0),
    VX(1, 0x15, 0x66, G_FLOAT, 0), VX(1, 0x58, 0, G_FLOAT, 0), VX(1, 0x58, 0x66, G_FLOAT, 0), VX(1, 0x58, 0xf3, G_FLOAT, 0),
    VX(1, 0x58, 0xf2, G_FLOAT, 0), VX(1, 0x59, 0, G_FLOAT, 0), VX(1, 0x59, 0x66, G_FLOAT, 0), VX(1, 0x59, 0xf3, G_FLOAT, 0),
    VX(1, 0x59, 0xf2, G_FLOAT, 0), VX(1, 0x5c, 0, G_FLOAT, 0), VX(1, 0x5c, 0x66, G_FLOAT, 0), VX(1, 0x5c, 0xf3, G_FLOAT, 0),
    VX(1, 0x5c, 0xf2, G_FLOAT, 0), VX(1, 0x5d, 0, G_FLOAT, 0), VX(1, 0x5d, 0x66, G_FLOAT, 0), VX(1, 0x5d, 0xf3, G_FLOAT, 0),
    VX(1, 0x5d, 0xf2, G_FLOAT, 0), VX(1, 0x5e, 0, G_FLOAT, 0), VX(1, 0x5e, 0x66, G_FLOAT, 0), VX(1, 0x5e, 0xf3, G_FLOAT, 0),
    VX(1, 0x5e, 0xf2, G_FLOAT, 0), VX(1, 0x5f, 0, G_FLOAT, 0), VX(1, 0x5f, 0x66, G_FLOAT, 0), VX(1, 0x5f, 0xf3, G_FLOAT, 0),
    VX(1, 0x5f, 0xf2, G_FLOAT, 0), VX(1, 0xc2, 0, G_FLOAT, 0), VX(1, 0xc2, 0x66, G_FLOAT, 0), VX(1, 0xc2, 0xf3, G_FLOAT, 0),
    VX(1, 0xc2, 0xf2, G_FLOAT, 0), VX(1, 0x2e, 0, G_FLOAT, V_NOV), VX(1, 0x2e, 0x66, G_FLOAT, V_NOV),
    VX(1, 0x2f, 0, G_FLOAT, V_NOV), VX(1, 0x2f, 0x66, G_FLOAT, V_NOV), VX(1, 0x7c, 0x66, G_FLOAT, 0),
    VX(1, 0x7c, 0xf2, G_FLOAT, 0), VX(1, 0x7d, 0x66, G_FLOAT, 0), VX(1, 0x7d, 0xf2, G_FLOAT, 0),
    VX(1, 0xd0, 0x66, G_FLOAT, 0), VX(1, 0xd0, 0xf2, G_FLOAT, 0), VX(1, 0xc6, 0, G_FLOAT, 0), VX(1, 0xc6, 0x66, G_FLOAT, 0),
    // VEX, map 0F: conversions
    VX(1, 0x2a, 0xf3, G_ROUND, 0), VX(1, 0x2a, 0xf2, G_ROUND, 0), VX(1, 0x2c, 0xf3, G_FLOAT, V_NOV),
    VX(1, 0x2c, 0xf2, G_FLOAT, V_NOV), VX(1, 0x2d, 0xf3, G_FLOAT, V_NOV), VX(1, 0x2d, 0xf2, G_FLOAT, V_NOV),
    VX(1, 0x5a, 0, G_FLOAT, V_NOV), VX(1, 0x5a, 0x66, G_FLOAT, V_NOV), VX(1, 0x5a, 0xf3, G_FLOAT, 0),
    VX(1, 0x5a, 0xf2, G_FLOAT, 0), VX(1, 0x5b, 0, 0, V_NOV), VX(1, 0x5b, 0x66, G_FLOAT, V_NOV),
    VX(1, 0x5b, 0xf3, G_FLOAT, V_NOV), VX(1, 0xe6, 0x66, G_FLOAT, V_NOV), VX(1, 0xe6, 0xf3, 0, V_NOV),
    VX(1, 0xe6, 0xf2, G_FLOAT, V_NOV),
    // VEX, map 0F: integers
    VX(1, 0x60, 0x66, 0, 0), VX(1, 0x61, 0x66, 0, 0), VX(1, 0x62, 0x66, 0, 0), VX(1, 0x63, 0x66, 0, 0),
    VX(1, 0x64, 0x66, 0, 0), VX(1, 0x65, 0x66, 0, 0), VX(1, 0x66, 0x66, 0, 0), VX(1, 0x67, 0x66, 0, 0),
    VX(1, 0x68, 0x66, 0, 0), VX(1, 0x69, 0x66, 0, 0), VX(1, 0x6a, 0x66, 0, 0), VX(1, 0x6b, 0x66, 0, 0),
    VX(1, 0x6c, 0x66, 0, 0), VX(1, 0x6d, 0x66, 0, 0), VX(1, 0x70, 0x66, 0, V_NOV), VX(1, 0x70, 0xf3, 0, V_NOV),
    VX(1, 0x70, 0xf2, 0, V_NOV), VXR(1, 0x71, 0x66, G_REG, 2, 0), VXR(1, 0x71, 0x66, G_REG, 4, 0),
    VXR(1, 0x71, 0x66, G_REG, 6, 0), VXR(1, 0x72, 0x66, G_REG, 2, 0), VXR(1, 0x72, 0x66, G_REG, 4, 0),
    VXR(1, 0x72, 0x66, G_REG, 6, 0), VXR(1, 0x73, 0x66, G_REG, 2, 0), VXR(1, 0x73, 0x66, G_REG, 3, 0),
    VXR(1, 0x73, 0x66, G_REG, 6, 0), VXR(1, 0x73, 0x66, G_REG, 7, 0), VX(1, 0x74, 0x66, 0, 0), VX(1, 0x75, 0x66, 0, 0),
    VX(1, 0x76, 0x66, 0, 0), VX(1, 0xd1, 0x66, 0, 0), VX(1, 0xd2, 0x66, 0, 0), VX(1, 0xd3, 0x66, 0, 0),
    VX(1, 0xd4, 0x66, 0, 0), VX(1, 0xd5, 0x66, 0, 0), VX(1, 0xd8, 0x66, 0, 0), VX(1, 0xd9, 0x66, 0, 0),
    VX(1, 0xda, 0x66, 0, 0), VX(1, 0xdb, 0x66, 0, 0), VX(1, 0xdc, 0x66, 0, 0), VX(1, 0xdd, 0x66, 0, 0),
    VX(1, 0xde, 0x66, 0, 0), VX(1, 0xdf, 0x66, 0, 0), VX(1, 0xe0, 0x66, 0, 0), VX(1, 0xe1, 0x66, 0, 0),
    VX(1, 0xe2, 0x66, 0, 0), VX(1, 0xe3, 0x66, 0, 0), VX(1, 0xe4, 0x66, 0, 0), VX(1, 0xe5, 0x66, 0, 0),
    VX(1, 0xe8, 0x66, 0, 0), VX(1, 0xe9, 0x66, 0, 0), VX(1, 0xea, 0x66, 0, 0), VX(1, 0xeb, 0x66, 0, 0),
    VX(1, 0xec, 0x66, 0, 0), VX(1, 0xed, 0x66, 0, 0), VX(1, 0xee, 0x66, 0, 0), VX(1, 0xef, 0x66, 0, 0),
    VX(1, 0xf1, 0x66, 0, 0), VX(1, 0xf2, 0x66, 0, 0), VX(1, 0xf3, 0x66, 0, 0), VX(1, 0xf4, 0x66, 0, 0),
    VX(1, 0xf5, 0x66, 0, 0), VX(1, 0xf6, 0x66, 0, 0), VX(1, 0xf8, 0x66, 0, 0), VX(1, 0xf9, 0x66, 0, 0),
    VX(1, 0xfa, 0x66, 0, 0), VX(1, 0xfb, 0x66, 0, 0), VX(1, 0xfc, 0x66, 0, 0), VX(1, 0xfd, 0x66, 0, 0),
    VX(1, 0xfe, 0x66, 0, 0),
    // VEX, map 0F38
    VX(2, 0x00, 0x66, 0, 0), VX(2, 0x01, 0x66, 0, 0), VX(2, 0x02, 0x66, 0, 0), VX(2, 0x03, 0x66, 0, 0),
    VX(2, 0x04, 0x66, 0, 0), VX(2, 0x05, 0x66, 0, 0), VX(2, 0x06, 0x66, 0, 0), VX(2, 0x07, 0x66, 0, 0),
    VX(2, 0x08, 0x66, 0, 0), VX(2, 0x09, 0x66, 0, 0), VX(2, 0x0a, 0x66, 0, 0), VX(2, 0x0b, 0x66, 0, 0),
    VX(2, 0x0c, 0x66, G_FLOAT, V_W0), VX(2, 0x0d, 0x66, G_FLOAT, V_W0), VX(2, 0x0e, 0x66, G_FLOAT, V_W0 | V_NOV),
    VX(2, 0x0f, 0x66, G_FLOAT, V_W0 | V_NOV), VX(2, 0x13, 0x66, 0, V_W0 | V_NOV), VX(2, 0x16, 0x66, G_FLOAT, V_L1 | V_W0),
    VX(2, 0x17, 0x66, 0, V_NOV), VX(2, 0x18, 0x66, G_FLOAT, V_W0 | V_NOV), VX(2, 0x19, 0x66, G_FLOAT, V_L1 | V_W0 | V_NOV),
    VX(2, 0x1a, 0x66, G_MEM, V_L1 | V_W0 | V_NOV), VX(2, 0x1c, 0x66, 0, V_NOV), VX(2, 0x1d, 0x66, 0, V_NOV),
    VX(2, 0x1e, 0x66, 0, V_NOV), VX(2, 0x20, 0x66, 0, V_NOV), VX(2, 0x21, 0x66, 0, V_NOV), VX(2, 0x22, 0x66, 0, V_NOV),
    VX(2, 0x23, 0x66, 0, V_NOV), VX(2, 0x24, 0x66, 0, V_NOV), VX(2, 0x25, 0x66, 0, V_NOV), VX(2, 0x28, 0x66, 0, 0),
    VX(2, 0x29, 0x66, 0, 0), VX(2, 0x2a, 0x66, G_MEM, V_NOV), VX(2, 0x2b, 0x66, 0, 0),
    VX(2, 0x2c, 0x66, G_MEM | G_FLOAT, V_W0 | V_MASKED), VX(2, 0x2d, 0x66, G_MEM | G_FLOAT, V_W0 | V_MASKED),
    VX(2, 0x2e, 0x66, G_MEM | G_FLOAT, V_W0 | V_MASKED), VX(2, 0x2f, 0x66, G_MEM | G_FLOAT, V_W0 | V_MASKED),
    VX(2, 0x30, 0x66, 0, V_NOV), VX(2, 0x31, 0x66, 0, V_NOV), VX(2, 0x32, 0x66, 0, V_NOV), VX(2, 0x33, 0x66, 0, V_NOV),
    VX(2, 0x34, 0x66, 0, V_NOV), VX(2, 0x35, 0x66, 0, V_NOV), VX(2, 0x36, 0x66, 0, V_L1 | V_W0), VX(2, 0x37, 0x66, 0, 0),
    VX(2, 0x38, 0x66, 0, 0), VX(2, 0x39, 0x66, 0, 0), VX(2, 0x3a, 0x66, 0, 0), VX(2, 0x3b, 0x66, 0, 0),
    VX(2, 0x3c, 0x66, 0, 0), VX(2, 0x3d, 0x66, 0, 0), VX(2, 0x3e, 0x66, 0, 0), VX(2, 0x3f, 0x66, 0, 0),
    VX(2, 0x40, 0x66, 0, 0), VX(2, 0x41, 0x66, 0, V_L0 | V_NOV), VX(2, 0x45, 0x66, 0, 0), VX(2, 0x46, 0x66, 0, V_W0),
    VX(2, 0x47, 0x66, 0, 0), VX(2, 0x58, 0x66, 0, V_W0 | V_NOV), VX(2, 0x59, 0x66, 0, V_W0 | V_NOV),
    VX(2, 0x5a, 0x66, G_MEM, V_L1 | V_W0 | V_NOV), VX(2, 0x78, 0x66, 0, V_W0 | V_NOV), VX(2, 0x79, 0x66, 0, V_W0 | V_NOV),
    VX(2, 0x8c, 0x66, G_MEM, V_MASKED), VX(2, 0x8e, 0x66, G_MEM, V_MASKED),
    VX(2, 0x90, 0x66, G_MEM, V_GATHER), VX(2, 0x91, 0x66, G_MEM, V_GATHER), VX(2, 0x92, 0x66, G_MEM | G_FLOAT, V_GATHER),
    VX(2, 0x93, 0x66, G_MEM | G_FLOAT, V_GATHER),
    // FMA3
    VX(2, 0x96, 0x66, G_FLOAT, 0), VX(2, 0x97, 0x66, G_FLOAT, 0), VX(2, 0x98, 0x66, G_FLOAT, 0), VX(2, 0x99, 0x66, G_FLOAT, 0),
    VX(2, 0x9a, 0x66, G_FLOAT, 0), VX(2, 0x9b, 0x66, G_FLOAT, 0), VX(2, 0x9c, 0x66, G_FLOAT, 0), VX(2, 0x9d, 0x66, G_FLOAT, 0),
    VX(2, 0x9e, 0x66, G_FLOAT, 0), VX(2, 0x9f, 0x66, G_FLOAT, 0), VX(2, 0xa6, 0x66, G_FLOAT, 0), VX(2, 0xa7, 0x66, G_FLOAT, 0),
    VX(2, 0xa8, 0x66, G_FLOAT, 0), VX(2, 0xa9, 0x66, G_FLOAT, 0), VX(2, 0xaa, 0x66, G_FLOAT, 0), VX(2, 0xab, 0x66, G_FLOAT, 0),
    VX(2, 0xac, 0x66, G_FLOAT, 0), VX(2, 0xad, 0x66, G_FLOAT, 0), VX(2, 0xae, 0x66, G_FLOAT, 0), VX(2, 0xaf, 0x66, G_FLOAT, 0),
    VX(2, 0xb6, 0x66, G_FLOAT, 0), VX(2, 0xb7, 0x66, G_FLOAT, 0), VX(2, 0xb8, 0x66, G_FLOAT, 0), VX(2, 0xb9, 0x66, G_FLOAT, 0),
    VX(2, 0xba, 0x66, G_FLOAT, 0), VX(2, 0xbb, 0x66, G_FLOAT, 0), VX(2, 0xbc, 0x66, G_FLOAT, 0), VX(2, 0xbd, 0x66, G_FLOAT, 0),
    VX(2, 0xbe, 0x66, G_FLOAT, 0), VX(2, 0xbf, 0x66, G_FLOAT, 0),
    // AES, BMI1, BMI2
    VX(2, 0xdb, 0x66, 0, V_L0 | V_NOV), VX(2, 0xdc, 0x66, 0, V_L0), VX(2, 0xdd, 0x66, 0, V_L0), VX(2, 0xde, 0x66, 0, V_L0),
    VX(2, 0xdf, 0x66, 0, V_L0), VX(2, 0xf2, 0, 0, V_L0), VXR(2, 0xf3, 0, 0, 1, V_L0), VXR(2, 0xf3, 0, 0, 2, V_L0),
    VXR(2, 0xf3, 0, 0, 3, V_L0), VX(2, 0xf5, 0, 0, V_L0), VX(2, 0xf5, 0xf2, 0, V_L0), VX(2, 0xf5, 0xf3, 0, V_L0),
    VX(2, 0xf6, 0xf2, 0, V_L0), VX(2, 0xf7, 0, 0, V_L0), VX(2, 0xf7, 0x66, 0, V_L0), VX(2, 0xf7, 0xf3, 0, V_L0),
    VX(2, 0xf7, 0xf2, 0, V_L0),
    // VEX, map 0F3A
    VX(3, 0x00, 0x66, 0, V_L1 | V_W1 | V_NOV), VX(3, 0x01, 0x66, G_FLOAT, V_L1 | V_W1 | V_NOV), VX(3, 0x02, 0x66, 0, V_W0),
    VX(3, 0x04, 0x66, G_FLOAT, V_W0 | V_NOV), VX(3, 0x05, 0x66, G_FLOAT, V_W0 | V_NOV), VX(3, 0x06, 0x66, 0, V_L1 | V_W0),
    VX(3, 0x08, 0x66, G_FLOAT, V_NOV), VX(3, 0x09, 0x66, G_FLOAT, V_NOV), VX(3, 0x0a, 0x66, G_FLOAT, 0),
    VX(3, 0x0b, 0x66, G_FLOAT, 0), VX(3, 0x0c, 0x66, G_FLOAT, 0), VX(3, 0x0d, 0x66, G_FLOAT, 0), VX(3, 0x0e, 0x66, 0, 0),
    VX(3, 0x0f, 0x66, 0, 0), VX(3, 0x14, 0x66, 0, V_L0 | V_NOV), VX(3, 0x15, 0x66, 0, V_L0 | V_NOV),
    VX(3, 0x16, 0x66, 0, V_L0 | V_NOV), VX(3, 0x17, 0x66, G_FLOAT, V_L0 | V_NOV), VX(3, 0x18, 0x66, 0, V_L1 | V_W0),
    VX(3, 0x19, 0x66, 0, V_L1 | V_W0 | V_NOV), VX(3, 0x1d, 0x66, G_FLOAT, V_W0 | V_NOV), VX(3, 0x20, 0x66, 0, V_L0),
    VX(3, 0x21, 0x66, G_FLOAT, V_L0), VX(3, 0x22, 0x66, 0, V_L0), VX(3, 0x38, 0x66, 0, V_L1 | V_W0),
    VX(3, 0x39, 0x66, 0, V_L1 | V_W0 | V_NOV), VX(3, 0x40, 0x66, G_FLOAT, 0), VX(3, 0x41, 0x66, G_FLOAT, V_L0),
    VX(3, 0x42, 0x66, 0, 0), VX(3, 0x44, 0x66, 0, V_L0), VX(3, 0x46, 0x66, 0, V_L1 | V_W0),
    VX(3, 0x4a, 0x66, G_FLOAT, V_W0), VX(3, 0x4b, 0x66, G_FLOAT, V_W0), VX(3, 0x4c, 0x66, 0, V_W0),
    VX(3, 0xdf, 0x66, 0, V_L0 | V_NOV), VX(3, 0xf0, 0xf2, 0, V_L0 | V_NOV),
};
enum { SPEC_COUNT = sizeof specs / sizeof specs[0] };

typedef struct {
    unsigned char bytes[16];
    size_t len;
    X86Decoded d;
    const Spec *spec;
} Insn;

// Builds an instruction of `spec`: prefixes, opcode, ModRM (a register, or memory through a base
// and maybe an index, never RIP-relative), displacement and immediate, all random.
// What the interpreter does as Intel's CPUs do (refactor/37-ir.md, 11.6), and another vendor's do
// otherwise, is not generated on a host that is not GenuineIntel: there the native run is no oracle
// for it. Measured on an AMD EPYC 9754 (Zen 4c):
// - the x87: which of a memory fault and an unmasked x87 exception comes first (AMD touches the
//   memory operand of a store the exception cancels), and FXSAVE64's FIP, FOP and FDP (host_x87);
// - an operand-size prefix on a near branch: Intel ignores it in 64-bit mode, AMD truncates the
//   target to 16 bits (APM vol. 3, "Near Branches in 64-Bit Mode");
// - DPPS and DPPD with a NaN: the NaN each returns;
// - an operand-size prefix on MOVSXD (63): Intel reads two bytes, AMD faults on the guard page where
//   Intel does not (it reads more).
// On a GenuineIntel host all of it is generated and compared.
static int host_intel = 1; // set by host_x87_init before anything is generated
static unsigned vendor_skipped;

// This CPU's MXCSR_MASK (host_x87_init). The guest's is 0xffff (the CPU model has no misaligned
// SSE mode); AMD's with it has bit 17 (MM) too, which this CPU loads and the interpreter refuses
// (#GP). A value that ought to be refused keeps no bit only this CPU takes.
static uint32_t host_mxcsr_mask = 0xffff;
static uint32_t refused_alike(uint32_t mxcsr) {
    return mxcsr & ~(host_mxcsr_mask & 0xffff0000u);
}

// VPERMQ and VPERMPD are VEX.256.66.0F3A.W1 00 and 01 (Intel SDM vol. 2): with W0, Intel's CPUs and
// the interpreter #UD; an AMD EPYC 9V74 (Zen 4, GitHub's runner) runs them. Where this CPU runs
// them (host_vperm_w0, probed), W0 is not generated for them.
static int host_vperm_w0;
static unsigned vperm_w0_skipped;

static int vendor_only(const Spec *spec) {
    return !host_intel && ((spec->flags & G_X87) || (spec->map == 3 && (spec->opcode == 0x40 || spec->opcode == 0x41)));
}

static int host_v3; // this CPU has all of x86-64-v3-crypto: the guest's CPU is that, and it is generated
static unsigned v3_skipped;

// A VEX prefix for spec (an encoding that is not the instruction's, now and then: #UD both ways).
static size_t make_vex(const Spec *spec, unsigned char *p) {
    static const uint8_t pps[4] = {0, 0x66, 0xf3, 0xf2};
    unsigned pp = 0;
    while (pps[pp] != spec->pp) ++pp;
    int odd = rn(64) == 0;
    unsigned l = spec->vex & V_L0 ? 0 : spec->vex & V_L1 ? 1 : rn(2);
    unsigned w = spec->vex & V_W0 ? 0 : spec->vex & V_W1 ? 1 : rn(2);
    unsigned v = spec->vex & V_NOV ? 0 : rn(16);
    if (odd) {
        switch (rn(3)) {
        case 0: // not where this CPU may have another instruction: VAES, VPCLMULQDQ of 256 bits
            if (!((spec->map == 2 && spec->opcode >= 0xdc && spec->opcode <= 0xdf) || (spec->map == 3 && spec->opcode == 0x44))) l ^= 1;
            break;
        case 1:
            if (host_vperm_w0 && spec->map == 3 && spec->opcode <= 1) ++vperm_w0_skipped;
            else w ^= 1;
            break;
        default: v = rn(16); break;
        }
    }
    unsigned r = rn(2), x = rn(2), b = rn(2);
    if (spec->map == 1 && !x && !b && !w && rn(2)) {
        p[0] = 0xc5;
        p[1] = (unsigned char)(!r << 7 | (~v & 15) << 3 | l << 2 | pp);
        return 2;
    }
    p[0] = 0xc4;
    p[1] = (unsigned char)(!r << 7 | !x << 6 | !b << 5 | spec->map);
    p[2] = (unsigned char)(w << 7 | (~v & 15) << 3 | l << 2 | pp);
    return 3;
}

static int make(const Spec *spec, Insn *out) {
    unsigned char *p = out->bytes;
    size_t n = 0;
    if (vendor_only(spec)) {
        ++vendor_skipped;
        return 1;
    }
    if ((spec->vex & (V_VEX | V_V3)) && !host_v3) {
        ++v3_skipped;
        return 1;
    }
    if (spec->vex & V_VEX) {
        n = make_vex(spec, p);
        p[n++] = spec->opcode;
        goto body;
    }
    if (!(spec->flags & G_NO66) && spec->pp != 0x66 && spec->map == 0 && (host_intel || !(spec->flags & G_BRANCH || spec->opcode == 0x63)) &&
        rn(5) == 0)
        p[n++] = 0x66;
    if (spec->pp) p[n++] = spec->pp;
    if (rn(3) == 0 && spec->map == 0 && spec->opcode >= 0xa4 && spec->opcode <= 0xaf && !spec->pp) p[n++] = rn(2) ? 0xf3 : 0xf2;
    if (rn(2)) {
        unsigned rex = 0x40 | rn(16);
        if ((spec->flags & G_NOREX_W) || ((spec->flags & G_NO66) && spec->opcode == 0x9c)) rex &= ~8u;
        p[n++] = (unsigned char)rex;
    }
    if (spec->map >= 1) p[n++] = 0x0f;
    if (spec->map == 2) p[n++] = 0x38;
    if (spec->map == 3) p[n++] = 0x3a;
    p[n++] = spec->opcode;
body:;
    // The rest: enough random bytes for any ModRM, SIB, displacement and immediate; the decoder
    // says how many belong to the instruction.
    size_t body = n;
    for (size_t i = body; i < 16; ++i) p[i] = (unsigned char)rnd();
    X86Decoded d;
    if (x86_decode(p, 15, &d) != 0) return -1;
    if (d.has_modrm) {
        unsigned char modrm = p[d.modrm_pos];
        unsigned mod = modrm >> 6;
        if (spec->flags & G_REG) mod = 3;
        else if (spec->flags & G_MEM) mod = rn(3);
        else if (mod != 3 && rn(2)) mod = 3;
        if (spec->reg >= 0) modrm = (unsigned char)((modrm & ~0x38u) | (unsigned)spec->reg << 3);
        modrm = (unsigned char)((modrm & 0x3fu) | mod << 6);
        if (mod == 0 && (modrm & 7) == 5) modrm = (unsigned char)((modrm & ~7u) | 4); // SIB, not RIP-relative
        if ((spec->vex & V_GATHER) && rn(16)) modrm = (unsigned char)((modrm & ~7u) | 4); // VSIB
        p[d.modrm_pos] = modrm;
        // VMOVSS and VMOVSD from or to memory have no vvvv
        if ((spec->vex & V_NOV_MEM) && mod != 3 && rn(32)) p[d.opcode_pos - 1] |= 0x78;
        // XSAVE's RFBM is EDX:EAX: neither is part of the address
        if ((spec->vex & V_XSAVE) && ((modrm & 7) == 0 || (modrm & 7) == 2)) modrm = (unsigned char)((modrm & ~7u) | 3);
        p[d.modrm_pos] = modrm;
        if (mod != 3 && (modrm & 7) == 4 && x86_decode(p, 15, &d) == 0 && d.has_sib) {
            unsigned char sib = p[d.sib ? d.modrm_pos + 1 : d.modrm_pos + 1];
            if ((sib & 7) == 5 && mod == 0) sib = (unsigned char)((sib & ~7u) | 3); // a base, not disp32
            if ((spec->vex & V_XSAVE) && ((sib & 7) == 0 || (sib & 7) == 2)) sib = (unsigned char)((sib & ~7u) | 3);
            if ((spec->vex & V_XSAVE) && ((sib >> 3 & 7) == 0 || (sib >> 3 & 7) == 2)) sib = (unsigned char)((sib & ~0x38u) | 6 << 3);
            p[d.modrm_pos + 1] = sib;
        }
    }
    if (x86_decode(p, 15, &d) != 0) return -1;
    if (spec->flags & G_BRANCH) {
        // rel8 or rel32 to the second exit, 16 bytes after the first
        uint64_t rel = 16;
        for (unsigned i = 0; i < d.imm_size; ++i) p[d.imm_pos + i] = (unsigned char)(rel >> (8 * i));
    }
    out->len = d.len;
    out->d = d;
    out->spec = spec;
    return 0;
}

// The parts of an instruction's memory operand (never RIP-relative): 0 when it has none.
static int operand_parts(const Insn *in, int64_t *disp, int *base, int *index, int *scale) {
    const X86Decoded *d = &in->d;
    if (!d->has_modrm || (d->modrm >> 6) == 3) return 0;
    unsigned mod = d->modrm >> 6;
    *disp = 0;
    if (d->disp_size == 1) *disp = (int8_t)in->bytes[d->disp_pos];
    if (d->disp_size == 4) *disp = (int32_t)(in->bytes[d->disp_pos] | in->bytes[d->disp_pos + 1] << 8 |
                                             in->bytes[d->disp_pos + 2] << 16 | (uint32_t)in->bytes[d->disp_pos + 3] << 24);
    *base = -1, *index = -1, *scale = 0;
    if (d->has_sib) {
        unsigned b = (d->sib & 7u) | ((d->ext & 1u) << 3), x = ((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2);
        if (!((d->sib & 7u) == 5 && mod == 0)) *base = (int)b;
        if (x != 4) *index = (int)x;
        if (in->spec->vex & V_GATHER) *index = -1; // VSIB: a vector register (aim)
        *scale = d->sib >> 6;
    } else {
        *base = (int)((d->modrm & 7u) | ((d->ext & 1u) << 3));
    }
    return 1;
}

// The address of an instruction's memory operand with the registers in r (0: none).
static uint64_t ea_of(const Insn *in, const Regs *r) {
    int64_t disp;
    int base, index, scale;
    if (!operand_parts(in, &disp, &base, &index, &scale)) return 0;
    uint64_t ea = (uint64_t)disp + (base >= 0 ? r->gpr[base] : 0) + (index >= 0 ? r->gpr[index] << scale : 0);
    return in->d.has_67 ? ea & 0xffffffffu : ea;
}

// A gather's index register: elements that put its addresses around `want` (and its mask register
// with random selections).
static void aim_gather(const Insn *in, Regs *r, uint64_t want) {
    const X86Decoded *d = &in->d;
    unsigned vindex = ((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2), scale = d->sib >> 6;
    int qword_index = d->opcode & 1;
    unsigned char x[32];
    for (unsigned i = 0; i < 32; i += qword_index ? 8 : 4) {
        int64_t e = (int64_t)rn(0x100) - 0x80;
        if (rn(32) == 0) e = (int64_t)((GUARD - want) >> scale) + rn(4); // into the guard page
        if (rn(64) == 0) e = (int64_t)(int32_t)rnd();
        memcpy(x + i, &e, qword_index ? 8 : 4);
    }
    memcpy(r->xmm[vindex], x, 16);
    memcpy(r->ymmh[vindex], x + 16, 16);
    // Now and then a base far from canonical: #SS in SS (a base of RSP or RBP), else #GP
    if (!((d->sib & 7) == 5 && (d->modrm >> 6) == 0) && rn(32) == 0) r->gpr[(d->sib & 7) | ((d->ext & 1u) << 3)] ^= UINT64_C(1) << 62;
    unsigned mask = d->vvvv & 15;
    for (unsigned i = 0; i < 32; ++i)
        if (rn(2)) {
            if (i < 16) r->xmm[mask][i] ^= 0x80;
            else r->ymmh[mask][i - 16] ^= 0x80;
        }
}

// XRSTOR's image at addr: a valid one mostly (each kind of field in its range), random now and then.
static void xsave_image(const Insn *in, uint64_t addr) {
    unsigned reg = (in->bytes[in->d.modrm_pos] >> 3) & 7;
    if (reg != 5 || addr < DATA || addr + 832 > DATA + DATA_BYTES) return;
    unsigned char *p = data + (addr - DATA);
    Regs image;
    memset(&image, 0, sizeof image);
    random_x87(&image);
    memcpy(p, image.fx, 512);
    uint32_t mxcsr = rn(16) ? (uint32_t)(0x1f80 | (rnd() & 0xe07f)) & 0xffff : refused_alike((uint32_t)rnd());
    memcpy(p + 24, &mxcsr, 4);
    for (unsigned i = 0; i < 16; ++i) random_xmm(p + 160 + 16 * i);
    uint64_t header[8] = {rnd() & 7};
    // Now and then a header XRSTOR refuses: XCOMP_BV or the next 8 bytes not 0, or XSTATE_BV with a
    // component neither the guest's XCR0 nor this CPU's has (one only this CPU's has would be
    // restored here, refused by the IR's guest)
    if (rn(16) == 0) {
        unsigned k = rn(3);
        header[k] |= UINT64_C(1) << (k ? rn(64) : 32 + rn(31));
    }
    memcpy(p + 512, header, sizeof header);
    for (unsigned i = 0; i < 16; ++i) random_xmm(p + 576 + 16 * i);
}

// Registers that the instruction's memory operand uses get values that put it in DATA, mostly well
// inside, sometimes at the end (where the guard page faults); RSP, RSI and RDI point into DATA; RCX
// is small for the string instructions and loops.
static uint64_t aim(const Insn *in, Regs *r) {
    const X86Decoded *d = &in->d;
    r->gpr[4] = DATA + 0x800 + (rn(0x400) & ~7u);
    r->gpr[6] = DATA + 0x400 + rn(0x800);
    r->gpr[7] = DATA + 0x1000 + rn(0x800);
    if (rn(2)) r->gpr[1] = rn(6);
    if (d->map == 1 && d->opcode == 0xf7 && rn(4) == 0) r->gpr[7] = GUARD - rn(24); // MASKMOVDQU's selected bytes
    if (in->spec->flags & G_STACK_FLAGS) {
        uint64_t f = rnd() & 0xcd5;
        memcpy((void *)(uintptr_t)r->gpr[4], &f, 8);
    }
    int64_t disp;
    int base, index, scale;
    if (!operand_parts(in, &disp, &base, &index, &scale)) return 0;
    uint64_t want = DATA + 0x200 + rn(DATA_BYTES - 0x400);
    unsigned vex = in->spec->vex;
    if (rn(16) == 0) want = GUARD - 1 - rn(16);
    else if (d->map == 1 && (in->spec->flags & G_X87) && rn(8)) want &= ~(uint64_t)15; // FXSAVE, FXRSTOR
    else if ((vex & V_MASKED) && rn(3) == 0) want = GUARD - rn(40);       // masked lanes past the end
    else if ((vex & V_VEX) && rn(4) == 0) want &= ~(uint64_t)31;           // VMOVAPS and the like
    if (vex & V_XSAVE) {
        // XSAVE's area: aligned to 64 (mostly), sometimes running into the guard page
        want = rn(8) ? GUARD - 832 - 64 * rn(40) : want;
        if (rn(16)) want &= ~(uint64_t)63;
        if (rn(16) == 0) want = GUARD - 64 * (1 + rn(13));
        // RFBM: what this CPU's XCR0 has beyond the guest's (7) is not asked for
        r->gpr[0] = rn(8) ? (rnd() & 7) | (rnd() & ~(uint64_t)0xffffffff) : rnd() & 0xff;
        r->gpr[2] = rn(8) ? 0 : rnd() & ~(uint64_t)0xffffffff;
        if (r->gpr[0] & 0xf8 || (uint32_t)r->gpr[2]) r->gpr[0] &= ~(uint64_t)0xf8, r->gpr[2] &= ~(uint64_t)0xffffffff;
    }
    if (index >= 0) r->gpr[index] = rn(32);
    uint64_t rest = (uint64_t)disp + (index >= 0 ? r->gpr[index] << scale : 0);
    if (base >= 0) {
        if (base == index) {
            // base + index * scale = x * (1 + 2^scale)
            r->gpr[base] = (want - (uint64_t)disp) / (1 + (UINT64_C(1) << scale));
        } else {
            r->gpr[base] = want - rest;
        }
    }
    if (d->has_67) { // 32-bit addresses wrap at 4 GiB: keep the parts small enough
        for (int i = 0; i < 16; ++i)
            if (i == base || i == index) r->gpr[i] &= 0xffffffffu;
    }
    if (vex & V_GATHER) aim_gather(in, r, want);
    // (V)LDMXCSR: exceptions stay masked (the IR does not model #XM: refactor/37-ir.md, "SSE"), the
    // rest random (reserved bits now and then: #GP)
    if (d->map == 1 && d->opcode == 0xae && ((d->modrm >> 3) & 7) == 2) {
        uint64_t ea = ea_of(in, r);
        uint32_t mx = (uint32_t)(rnd() & 0xffff) | 0x1f80;
        if (rn(16) == 0) mx |= 1u << (16 + rn(16));
        if (mx >> 16 && !(refused_alike(mx) >> 16)) mx = (mx & 0xffff) | 1u << 31;
        if (ea >= DATA && ea + 4 <= DATA + DATA_BYTES) memcpy(data + (ea - DATA), &mx, 4);
    }
    if (vex & V_XSAVE) {
        // XSAVE and XSAVEOPT across into the guard page: with AVX asked for, so that this CPU
        // touches the area's end too (the IR's touch all 832 bytes whatever RFBM asks for)
        uint64_t ea = ea_of(in, r);
        if (((in->bytes[d->modrm_pos] >> 3) & 7) != 5 && ea + 832 > GUARD) r->gpr[0] |= 4;
        xsave_image(in, ea);
    }
    return ea_of(in, r);
}

// Whether an instruction can come before another in a block of the test: it leaves no flag
// undefined (the next could read it), and it neither ends the block nor runs as one of its own.
static int plain(const Insn *in) {
    const X86Decoded *d = &in->d;
    if (in->spec->flags & (G_BRANCH | G_STACK_FLAGS)) return 0;
    if (d->map == 0 && ((d->opcode >= 0xa4 && d->opcode <= 0xaf) || d->opcode == 0xcc || d->opcode == 0xf4)) return 0;
    // UD2; of 0F AE only LDMXCSR and STMXCSR may (FXSAVE, FXRSTOR and the fences come last, as before)
    if (d->map == 1 && (d->opcode == 0x0b || (d->opcode == 0xae && ((in->bytes[d->modrm_pos] >> 3) & 7) - 2u > 1))) return 0;
    return x86_lift_undefined_flags(in->bytes, d) == 0;
}

// The operands of the functions whose result outside a domain is undefined (F2XM1, FYL2XP1) in
// that domain, and those of the others mostly where they are interesting rather than huge.
static void x87_domain(const Insn *in, Regs *regs) {
    unsigned m = in->bytes[in->d.modrm_pos];
    unsigned top = (unsigned)(regs->fx[3] >> 3) & 7;
    unsigned char *st0 = regs->fx + 32;
    regs->fx[4] |= (uint8_t)(1u << top | 1u << ((top + 1) & 7));
    if (rn(8) == 0 && m != 0xf0 && m != 0xf9) return; // anything (outside the domain undefined)
    uint16_t sign = rn(2) ? 0x8000 : 0;
    uint64_t sig = UINT64_C(1) << 63 | rnd();
    switch (m) {
    case 0xf0: put80(st0, (uint16_t)(sign | (0x3fff - 1 - rn(70))), sig); break; // |x| < 1
    case 0xf9: put80(st0, (uint16_t)(sign | (0x3fff - 3 - rn(70))), sig); break; // |x| < 1/4
    case 0xf1: put80(st0, (uint16_t)(0x3fff - 40 + rn(80)), sig); break;        // x > 0
    default: put80(st0, (uint16_t)(sign | (0x3fff - 40 + rn(62))), sig); break;
    }
}

static void everyday_float(unsigned char *p, unsigned n) {
    random_float_lane(p, n);
    if (rn(3) == 0) return;
    uint64_t v = rnd();
    uint32_t v4 = (uint32_t)(v >> 63 << 31 | (127 - 4 + rn(9)) << 23 | (v & 0x7fffff & ~((1u << rn(23)) - 1)));
    v = (v & ~(UINT64_C(0x7ff) << 52) & ~((UINT64_C(1) << rn(52)) - 1)) | (uint64_t)(1023 - 4 + rn(9)) << 52;
    memcpy(p, n == 4 ? (void *)&v4 : (void *)&v, n);
}

// What an x87 instruction reads from memory, at addr: a value of its type.
static void x87_operand(const Insn *in, uint64_t addr) {
    const X86Decoded *d = &in->d;
    if (addr < DATA || addr + (d->map == 1 ? 512 : 108) > DATA + DATA_BYTES) return;
    unsigned char *p = data + (addr - DATA);
    unsigned reg = (in->bytes[d->modrm_pos] >> 3) & 7;
    if (d->map == 1) { // FXRSTOR's image
        Regs r;
        r.mxcsr = rn(16) ? (uint32_t)(0x1f80 | (rnd() & 0xe07f)) & 0xffff : (uint32_t)rnd();
        for (int i = 0; i < 16; ++i) random_xmm(r.xmm[i]);
        random_x87(&r);
        memcpy(p, r.fx, 512);
        return;
    }
    unsigned op = d->opcode & 7;
    switch (op) {
    case 0: everyday_float(p, 4); return;
    case 4: everyday_float(p, 8); return;
    case 2: case 6: { uint64_t v = interesting(); memcpy(p, &v, 8); return; }
    default: break;
    }
    if (op == 1 && reg == 0) everyday_float(p, 4);
    else if (op == 5 && reg == 0) everyday_float(p, 8);
    else if (op == 3 && reg == 5) random_ext(p);
    else if (op == 7 && reg == 4) { // packed decimal
        for (unsigned i = 0; i < 9; ++i) p[i] = (unsigned char)(rn(10) << 4 | rn(10));
        p[9] = rn(2) ? 0x80 : 0;
    } else if ((op == 1 && reg == 4) || (op == 5 && reg == 4)) { // FLDENV, FRSTOR
        Regs r;
        r.mxcsr = 0x1f80;
        random_x87(&r);
        uint32_t env[7];
        uint16_t fcw, fsw;
        memcpy(&fcw, r.fx, 2);
        memcpy(&fsw, r.fx + 2, 2);
        env[0] = 0xffff0000u | fcw;
        env[1] = 0xffff0000u | fsw;
        env[2] = (uint32_t)rnd();
        env[3] = (uint32_t)rnd();
        env[4] = (uint32_t)rnd();
        env[5] = (uint32_t)rnd();
        env[6] = (uint32_t)rnd();
        memcpy(p, env, 28);
        for (unsigned i = 0; i < 8; ++i) random_ext(p + 28 + 10 * i);
    } else if (op == 1 && reg == 5) { // FLDCW
        uint16_t cw = (uint16_t)(rn(4) ? (0x7f | rn(4) << 8 | rn(4) << 10) & ~(rn(4) ? 0 : 1u << rn(6)) : rnd());
        memcpy(p, &cw, 2);
    } else {
        uint64_t v = interesting();
        memcpy(p, &v, 8);
    }
}

// ---- Running --------------------------------------------------------------------------------

static unsigned char *code;
// What runs: one instruction, or a few in one block (the last is `in` where one is passed).
static unsigned char program[80];
static size_t program_len;
static unsigned program_count;
static unsigned char data_start[DATA_BYTES];

static void write_exit(unsigned char *at, void (*target)(void)) {
    // jmp [rip + 0]; .quad target
    at[0] = 0xff, at[1] = 0x25, at[2] = at[3] = at[4] = at[5] = 0;
    uint64_t t = (uint64_t)(uintptr_t)target;
    memcpy(at + 6, &t, 8);
}

typedef struct {
    Regs regs;
    int signal, code; // 0: no signal
    uint64_t addr;    // the signal's si_addr
    uint64_t rip;
    int no_empty; // what the x87's empty registers hold is not compared (assumed_runs)
    unsigned char memory[DATA_BYTES];
} Outcome;

static void run_native(const Regs *start, Outcome *out) {
    mprotect(code, 4096, PROT_READ | PROT_WRITE); // and no writes while the instructions run, which may hit it
    memset(code, 0xcc, 4096);
    memcpy(code, program, program_len);
    write_exit(code + program_len, ir_diff_exit0);
    write_exit(code + program_len + 16, ir_diff_exit1);
    __builtin___clear_cache((char *)code, (char *)code + 4096);
    mprotect(code, 4096, PROT_READ | PROT_EXEC);
    memcpy(data, data_start, DATA_BYTES);
    native_in = *start;
    fault_signal = 0;
    if (sigsetjmp(fault_jump, 1) == 0) {
        ir_diff_enter(&native_in, code);
        out->regs = native_in;
        out->signal = 0;
        out->rip = CODE + program_len + (ir_diff_which ? 16 : 0);
    } else {
        out->regs = fault_regs;
        out->signal = fault_signal;
        out->code = fault_code;
        out->addr = fault_addr;
        out->rip = fault_rip;
    }
    memcpy(out->memory, data, DATA_BYTES);
}

static size_t fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    (void)ctx;
    if (pc < CODE || pc >= CODE + 4096) return 0;
    size_t n = CODE + 4096 - pc < max ? (size_t)(CODE + 4096 - pc) : max;
    memcpy(buf, code + (pc - CODE), n);
    return n;
}

// The callbacks see what the native run sees: DATA, the guard page after it, and the code's page
// (readable, not writable: run_native).
static int mem_access(uint64_t addr, size_t size, int write) {
    if (addr + size < addr) return IR_FAULT_MAPERR;
    if (addr >= DATA && addr + size <= DATA + DATA_BYTES) return 0;
    if (addr + size > GUARD && addr < GUARD + 4096) return IR_FAULT_ACCERR;
    if (addr >= CODE && addr + size <= CODE + 4096) return write ? IR_FAULT_ACCERR : 0;
    return IR_FAULT_MAPERR;
}
static int mem_read(void *ctx, uint64_t addr, void *out, size_t size) {
    (void)ctx;
    int f = mem_access(addr, size, 0);
    if (!f) memcpy(out, (void *)(uintptr_t)addr, size);
    return f;
}
static int mem_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    (void)ctx;
    int f = mem_access(addr, size, 1);
    if (!f) memcpy((void *)(uintptr_t)addr, in, size);
    return f;
}

static GuestIsaPolicy policy;
static GuestCpuModel model;
static X86CpuEnv env;

// The next block is one for what an inline_float block leaves (X86_EXIT_RETRY).
static int retried;

// Blocks in two versions (X86LiftOptions.versions). The one that assumes leaves the x87's empty registers
// with contents of its own, so that there is none in a program that shows them: MMX, FXSAVE and its
// kind, FNSAVE, FLDENV (whose tags make them valid). `assumed_runs`: how often one ran to its end.
static unsigned assumed_runs, assumed_wrong;
static int shows_empty(void);

static int lift(IrBlock *b, uint64_t pc) {
    X86LiftSource src = {NULL, fetch};
    static unsigned lifts;
    // SSE floating point both ways: through the helper as the interpreter lifts it, and inline
    // behind guards as the compiled tiers do.
    // Every other pair, in the order ir_canonical_order gives the operations (before optimizing them,
    // as the digest of the WebAssembly translator does: engine/aot/ir_wasm.c), which must do the same.
    ++lifts;
    int canonical = (int)((lifts >> 1) & 1);
    X86LiftOptions options = {.policy = &policy, .max_insns = pc == CODE ? program_count : 1, .inline_float = (int)(lifts & 1), .may_retry = !retried,
                              .no_optimize = canonical};
    char why[200] = "no canonical order";
    options.versions = (lifts >> 2 & 3) && !shows_empty();
    if (x86_lift_block(b, pc, &src, &options) || (canonical && ir_canonical_order(b)) ||
        (canonical && (ir_optimize(b), b->oom)) || ir_check(b, why, sizeof why)) {
        fprintf(stderr, "lift failed: %s\n", b->oom ? "out of memory" : why);
        ir_print(b, stderr);
        ++check_failures;
        return -1;
    }
    return 0;
}

// A paged window (arch/window.h) of what the callbacks see, at the same addresses, in chunks of two
// pages: the data's last page shares its chunk with the guard page, the code's with nothing mapped,
// so that both are chunks whose pages differ (the interpreter checks their pages).
enum { PAGED_SHIFT = 13, PAGED_SIZE = GUARD + 2 * 4096 };
static GuestWindow paged;

static void paged_page(uintptr_t *slot, uintptr_t *load, uintptr_t *store, uint8_t *pages, uint64_t at, uint8_t bits) {
    pages[at >> GUEST_WINDOW_PAGE_SHIFT] = bits;
    uint64_t chunk = at >> PAGED_SHIFT, first = chunk << (PAGED_SHIFT - GUEST_WINDOW_PAGE_SHIFT);
    unsigned all = pages[first] & pages[first + 1];
    slot[chunk] = (uintptr_t)(chunk << PAGED_SHIFT);
    load[chunk] = all & GUEST_WINDOW_PAGE_READ ? slot[chunk] : 0;
    store[chunk] = (all & 6) == 6 ? slot[chunk] : 0;
}

static void paged_init(void) {
    uint64_t chunks = PAGED_SIZE >> PAGED_SHIFT;
    uintptr_t *slot = calloc(3 * chunks, sizeof *slot), *load = slot + chunks, *store = load + chunks;
    uint8_t *pages = calloc(PAGED_SIZE >> GUEST_WINDOW_PAGE_SHIFT, 1);
    const uint8_t rw = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE;
    for (uint64_t at = DATA; at < GUARD; at += 4096) paged_page(slot, load, store, pages, at, rw);
    paged_page(slot, load, store, pages, GUARD, GUEST_WINDOW_PAGE_MAPPED);
    paged_page(slot, load, store, pages, CODE, GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ);
    paged = (GuestWindow){.size = PAGED_SIZE, .shift = PAGED_SHIFT, .slot = slot, .load = load, .store = store, .pages = pages};
}

// The direct path: 0 none, 1 linear, 2 paged.
static void run_ir(const Regs *start, Outcome *out, IrBlock *b, IrInterp *interp, int direct_path) {
    memcpy(data, data_start, DATA_BYTES);
    static X86CpuState s; // not a register variable: siglongjmp comes back here
    x86_cpu_state_init(&s, &env);
    memcpy(s.gpr, start->gpr, sizeof s.gpr);
    x86_cpu_state_set_rflags(&s, start->rflags);
    s.rip = CODE;
    memcpy(s.fx, start->fx, 512); // as FXRSTOR64 loads it
    x86_x87_normalize(s.fx);
    tag_doubles(s.fx);
    memcpy(s.fx + X86_FX_MXCSR, &start->mxcsr, 4);
    memcpy(s.fx + X86_FX_XMM, start->xmm, sizeof start->xmm);
    memcpy(s.ymmh, start->ymmh, sizeof s.ymmh);
    retried = 0;
    out->no_empty = 0;
    if (lift(b, CODE)) return;
    // Through the callbacks, or directly: guest addresses are this process's own (delta 0) below
    // the guard page's end, and the host's faults there end the block (ir_interp_abandon); or
    // through the paged window's tables.
    IrMemory mem = {NULL, 0, direct_path == 1 ? GUARD + 4096 : 0, mem_read, mem_write, direct_path == 2 ? &paged : NULL};
    // A REP string instruction is a block that runs one iteration and goes back to itself.
    volatile int kind = -1;
    volatile unsigned rounds = 0;
    IrBlock *volatile running = b;
    if (sigsetjmp(interp_jump, 1) == 0) {
        do {
            // A block ends before a REP string instruction, which is a block of its own that
            // runs one iteration and goes back to itself.
            if (s.rip != b->pc && lift(b, s.rip)) break;
            in_interp = 1;
            const uint64_t at = s.rip;
            running = b;
            kind = x86_cpu_run_block(&s, interp, b, &mem);
            if (b->full && kind == X86_EXIT_RETRY && s.rip == at) { // or its first instruction met a value that does not fit
                ++assumed_wrong;
                kind = x86_cpu_run_block(&s, interp, running = b->full, &mem);
            } else if (b->full) {
                ++assumed_runs, out->no_empty = 1;
            }
            in_interp = 0;
            retried = kind == X86_EXIT_RETRY;
            if (retried) b->pc = 0; // lifted again
        } while ((kind == X86_EXIT_MISS || kind == X86_EXIT_RETRY) && s.rip >= CODE && s.rip < CODE + program_len && ++rounds < 100000);
    } else {
        IrExit exit;
        int fault = fault_signal == SIGSEGV && fault_code == SEGV_ACCERR ? IR_FAULT_ACCERR : IR_FAULT_MAPERR;
        if (fault_signal != SIGSEGV && fault_signal != SIGBUS) {
            fprintf(stderr, "the interpreter got signal %d\n", fault_signal);
            ++check_failures;
        }
        ++abandoned;
        if (running == b && b->full) out->no_empty = 1;
        ir_interp_abandon(interp, running, &s, fault, interp_fault_addr, &exit);
        kind = x86_cpu_exit(&s, &exit);
    }
    memcpy(out->regs.gpr, s.gpr, sizeof s.gpr);
    out->regs.rflags = x86_cpu_state_rflags(&s);
    memcpy(&out->regs.mxcsr, s.fx + X86_FX_MXCSR, 4);
    memcpy(out->regs.xmm, s.fx + X86_FX_XMM, sizeof out->regs.xmm);
    memcpy(out->regs.fx, s.fx, 512);
    x86_x87_export(out->regs.fx);
    memcpy(out->regs.ymmh, s.ymmh, sizeof s.ymmh);
    out->rip = s.rip;
    out->signal = kind == X86_EXIT_TRAP ? (int)s.exit_info[0] : 0;
    out->code = kind == X86_EXIT_TRAP ? (int)s.exit_info[1] : 0;
    out->addr = kind == X86_EXIT_TRAP ? s.exit_info[2] : 0;
    memcpy(out->memory, data, DATA_BYTES);
}

// ---- Five levels of page tables -----------------------------------------------------------------
//
// The interpreter's addresses are canonical in 48 bits (x86_cpu_exit: outside them #GP, or #SS in
// the stack's segment, SIGSEGV or SIGBUS with SI_KERNEL), the guest's four levels of page tables
// (GuestAbi.task_size). Where Linux runs this CPU with five (LA57, Intel's since Ice Lake server;
// /proc/cpuinfo says la57 then), an address is canonical in 57 bits: one that is in 57 but not in
// 48 is a page fault of an unmapped page natively (SIGSEGV, SEGV_MAPERR, at the address), and the
// interpreter's #GP or #SS on a host of four. Such a run is compared as the interpreter's fault,
// everything else bit for bit, and counted. Linux maps a page below 2^56 less a page (its
// TASK_SIZE_MAX there) only with five levels.
static int five_levels;

static int host_has_five_levels(void) {
    void *last = (void *)(uintptr_t)((UINT64_C(1) << 56) - 2 * 4096);
    void *at = mmap(last, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (at != MAP_FAILED) munmap(at, 4096); // a kernel without MAP_FIXED_NOREPLACE takes it as a hint
    return at == last;
}

static int canonical_in(uint64_t addr, unsigned bits) {
    return (uint64_t)((int64_t)(addr << (64 - bits)) >> (64 - bits)) == addr;
}

// Whether native's page fault is the interpreter's #GP or #SS of a four-level address.
static int fault_of_five_levels(const Outcome *n, const Outcome *v) {
    return five_levels && n->signal == SIGSEGV && n->code == SEGV_MAPERR && !canonical_in(n->addr, 48) &&
           canonical_in(n->addr, 57) && (v->signal == SIGSEGV || v->signal == SIGBUS) && v->code == SI_KERNEL;
}

// ---- XRSTOR's two faults ---------------------------------------------------------------------------
//
// An XRSTOR whose area runs into the guard page (the interpreter's page fault is in the area) and
// whose MXCSR (in the part before it, RFBM asking for SSE or AVX) has a reserved bit has two
// faults, #PF and #GP. The architecture orders classes
// of exceptions, not those within one, which is the implementation's (Intel SDM vol. 3, 6.9 and
// its table of priorities: both are "faults on executing an instruction"). Intel's CPUs read the
// header first, #PF, and so does the interpreter (refactor/37-ir.md, "AVX"); an AMD EPYC 9V74
// (Zen 4) gives the #GP. Such a run is compared as the interpreter's fault, and counted.
static unsigned xrstor_order_runs;

static int xrstor_fault_order(const Insn *in, const Regs *start, const Outcome *n, const Outcome *v) {
    if (!(in->spec->vex & V_XSAVE) || ((in->bytes[in->d.modrm_pos] >> 3) & 7) != 5 || program_count != 1) return 0;
    if (n->signal != SIGSEGV || n->code != SI_KERNEL || v->signal != SIGSEGV || (v->code != SEGV_MAPERR && v->code != SEGV_ACCERR))
        return 0;
    uint64_t ea = ea_of(in, start);
    if (ea < DATA || ea > GUARD - 28 || v->addr < ea || v->addr - ea >= 832) return 0;
    if (start->gpr[0] & 6) {
        uint32_t mxcsr;
        memcpy(&mxcsr, data_start + (ea - DATA) + 24, 4);
        if (refused_alike(mxcsr) >> 16 != 0) return 1;
    }
    if (ea <= GUARD - 576) {
        uint64_t hdr[8];
        memcpy(hdr, data_start + (ea - DATA) + 512, sizeof hdr);
        if ((hdr[0] & ~(uint64_t)7) || hdr[1] || hdr[2] || hdr[3] || hdr[4] || hdr[5] || hdr[6] || hdr[7]) return 1;
    }
    return 0;
}

// ---- Unmasked SSE and AVX exceptions ---------------------------------------------------------------
//
// The start's MXCSR masks every exception, and a (V)LDMXCSR's operand keeps them masked (aim,
// mask_ldmxcsr); but an instruction before it in the block may have moved or overwritten its
// operand. If it then unmasked one that the CPU raises (#XM, SIGFPE), the run is not compared: the
// IR does not model #XM (refactor/37-ir.md section 5, 90-known-defects.md). Counted.
static unsigned unmasked_runs;

static int is_ldmxcsr(const Insn *in) {
    return in->d.map == 1 && in->d.opcode == 0xae && in->d.has_modrm && in->d.modrm < 0xc0 && ((in->d.modrm >> 3) & 7) == 2;
}

// (V)LDMXCSR after the first of the block: the aim of one before it may have moved its operand (RSP,
// RSI, RDI, its base register): where it now reads, exceptions masked too.
static void mask_ldmxcsr(const Insn *seq, unsigned n, const Regs *start) {
    for (unsigned j = 1; j < n; ++j) {
        if (!is_ldmxcsr(&seq[j])) continue;
        uint64_t ea = ea_of(&seq[j], start);
        if (ea < DATA || ea > DATA + DATA_BYTES - 4) continue; // (not ea + 4: it may wrap)
        uint32_t mx;
        memcpy(&mx, data + (ea - DATA), 4);
        mx |= 0x1f80;
        if (mx >> 16 && !(refused_alike(mx) >> 16)) mx = (mx & 0xffff) | 1u << 31;
        memcpy(data + (ea - DATA), &mx, 4);
    }
}

static void print_program(void) {
    for (size_t i = 0; i < program_len; ++i) fprintf(stderr, "%02x ", program[i]);
}

// ---- What the x87 leaves to the vendor ------------------------------------------------------------
//
// The interpreter's x87 is Intel's (refactor/37-ir.md, "x87"; the WebAssembly worker shows the guest
// a GenuineIntel CPU): FIP is that of the last non-control instruction, FOP and FDP change only with
// an unmasked exception, FCS and FDS are stored as 0, and FXSAVE writes zeros to the reserved bytes
// of the register slots. Where this CPU is not that, the architecture leaves the field to the
// vendor, and the comparison does not count it (but every other bit):
//
// - FOP and FDP unless GenuineIntel and CPUID.(EAX=7,ECX=0):EBX[6] (FDP_EXCPTN_ONLY): Intel SDM
//   vol. 1, 8.1.8 and 8.1.9 (FDP, and FOP, of the last instruction that took an unmasked exception);
//   AMD APM vol. 1, 6.3.5 "Pointers and Opcode State" (of the last non-control x87 instruction,
//   whatever its exceptions).
// - FCS and FDS (in FNSTENV's, FNSAVE's and the 32-bit FXSAVE's images) unless
//   CPUID.(EAX=7,ECX=0):EBX[13]: Intel SDM vol. 1, 8.1.8 (deprecated: stored as 0000H); without
//   it they are the CS and DS of the instruction.
// - FIP (and FOP and FDP) unless GenuineIntel: APM vol. 5, FXSAVE and FXRSTOR (the pointers are
//   saved and restored only when FSW.ES is 1). CPUID Fn8000_0008_EBX[2] (XSaveErPtr) does not make
//   FXSAVE64 store FIP otherwise: measured on an AMD EPYC 9754 (Zen 4c), which has it, FIP is 0
//   after a non-control x87 instruction without an exception.
// - Reserved bytes, unless GenuineIntel: bytes 10..15 of each register slot of FXSAVE's image, its
//   high byte of the tag word, FOP's bits 11..15, the reserved halves of the 32-bit FXSAVE image's
//   pointers and its bytes 416..463 (Intel SDM vol. 1, table 10-2; AMD APM vol. 2, "FXSAVE and
//   FXRSTOR" image), and the reserved bits of FNSTENV's 28-byte image (SDM vol. 1, figure 8-9).
// - MXCSR_MASK in FXSAVE's image and in the legacy region of XSAVE's and XSAVEOPT's (the same
//   field), unless this CPU's is 0xffff, the interpreter's (SDM vol. 1, 11.6.6: the mask is the
//   implementation's; AMD's with misaligned SSE mode has bit 17: 0x2ffff on an EPYC 9V74, Zen 4).
typedef struct {
    int intel;      // GenuineIntel
    int fop_fdp;    // FOP and FDP as the interpreter's
    int fcs_fds;    // FCS and FDS stored as 0
    int fip;        // FIP saved and restored whatever FSW.ES
    int reserved;   // reserved bytes as the interpreter's (Intel writes zeros)
    int mxcsr_mask; // MXCSR_MASK 0xffff
} HostX87;
static HostX87 host_x87;
static int scramble;

static void host_x87_init(void) {
    unsigned a, b, c, d, max;
    __cpuid(0, max, b, c, d);
    host_x87.intel = b == 0x756e6547u && d == 0x49656e69u && c == 0x6c65746eu; // "GenuineIntel"
    host_intel = host_x87.intel && !getenv("IR_DIFF_NOT_INTEL");
    unsigned leaf7_ebx = 0;
    if (max >= 7) __cpuid_count(7, 0, a, leaf7_ebx, c, d);
    host_x87.fop_fdp = host_x87.intel && (leaf7_ebx >> 6 & 1);
    host_x87.fcs_fds = (leaf7_ebx >> 13 & 1) != 0;
    host_x87.fip = host_x87.intel;
    host_x87.reserved = host_x87.intel;
    _Alignas(16) unsigned char fx[512];
    memset(fx, 0, sizeof fx);
    __asm__ volatile("fxsave64 %0" : "+m"(fx));
    uint32_t mask;
    memcpy(&mask, fx + 28, 4);
    host_x87.mxcsr_mask = mask == 0xffff;
    host_mxcsr_mask = mask ? mask : 0xffbf; // 0: the default (Intel SDM vol. 1, 11.6.6)
    // IR_DIFF_VENDOR=scramble: every field above counts as the vendor's, and the native run's are
    // scrambled (scramble_vendor_fields), which the comparison must not see.
    if (getenv("IR_DIFF_VENDOR") && !strcmp(getenv("IR_DIFF_VENDOR"), "scramble")) {
        host_x87 = (HostX87){0};
        scramble = 1;
    }
    printf("x87 fields of the vendor (not compared):%s%s%s%s%s%s\n", host_x87.fop_fdp ? "" : " FOP FDP",
           host_x87.fcs_fds ? "" : " FCS FDS", host_x87.fip ? "" : " FIP", host_x87.reserved ? "" : " reserved",
           host_x87.mxcsr_mask ? "" : " MXCSR_MASK",
           host_x87.fop_fdp && host_x87.fcs_fds && host_x87.fip && host_x87.reserved && host_x87.mxcsr_mask ? " none" : "");
}

// The images an x87 instruction stores: FXSAVE's (64-bit pointers with REX.W, else 32-bit),
// FNSTENV's and FNSAVE's environment (28 bytes, or 14 with 66 and no REX.W); and XSAVE's and
// XSAVEOPT's area, of which only MXCSR_MASK is the vendor's here (the x87 state XSAVE stores is
// FNINIT's on a host that is not GenuineIntel: no x87 instruction is generated there).
enum { IMAGE_NONE, IMAGE_FX64, IMAGE_FX32, IMAGE_ENV28, IMAGE_ENV14, IMAGE_XSAVE };
static int stored_image(const Insn *in) {
    const X86Decoded *d = &in->d;
    if (!d->has_modrm || d->modrm >= 0xc0) return IMAGE_NONE;
    unsigned reg = d->modrm >> 3 & 7;
    if ((in->spec->vex & V_XSAVE) && reg != 5) return IMAGE_XSAVE;
    if (d->map == 1 && d->opcode == 0xae && reg == 0) return d->ext & 8 ? IMAGE_FX64 : IMAGE_FX32;
    if (d->map == 0 && (d->opcode == 0xd9 || d->opcode == 0xdd) && reg == 6)
        return d->has_66 && !(d->ext & 8) ? IMAGE_ENV14 : IMAGE_ENV28;
    return IMAGE_NONE;
}

// Marks in ignore (bits not compared, byte by byte; `room` bytes of it) the fields of an image of
// `kind` that host_x87 says are the vendor's.
static void ignore_bytes(unsigned char *ignore, size_t room, size_t at, size_t count, unsigned char bits) {
    for (size_t i = at; i < at + count && i < room; ++i) ignore[i] |= bits;
}
static void ignore_vendor_fields(unsigned char *ignore, size_t room, int kind) {
    const HostX87 *h = &host_x87;
    switch (kind) {
    case IMAGE_FX64:
    case IMAGE_FX32:
        if (!h->reserved) {
            ignore_bytes(ignore, room, 5, 1, 0xff);
            ignore_bytes(ignore, room, 7, 1, 0xf8);
            for (size_t i = 0; i < 8; ++i) ignore_bytes(ignore, room, 32 + 16 * i + 10, 6, 0xff);
            ignore_bytes(ignore, room, 416, 48, 0xff);
            if (kind == IMAGE_FX32) ignore_bytes(ignore, room, 14, 2, 0xff), ignore_bytes(ignore, room, 22, 2, 0xff);
        }
        if (!h->fop_fdp || !h->fip) {
            ignore_bytes(ignore, room, 6, 1, 0xff);
            ignore_bytes(ignore, room, 7, 1, 0x07);
            ignore_bytes(ignore, room, 16, kind == IMAGE_FX64 ? 8 : 4, 0xff);
        }
        if (!h->fip) ignore_bytes(ignore, room, 8, kind == IMAGE_FX64 ? 8 : 4, 0xff);
        if (!h->fcs_fds && kind == IMAGE_FX32) ignore_bytes(ignore, room, 12, 2, 0xff), ignore_bytes(ignore, room, 20, 2, 0xff);
        if (!h->mxcsr_mask) ignore_bytes(ignore, room, 28, 4, 0xff);
        break;
    case IMAGE_ENV28:
        if (!h->reserved) {
            ignore_bytes(ignore, room, 2, 2, 0xff), ignore_bytes(ignore, room, 6, 2, 0xff);
            ignore_bytes(ignore, room, 10, 2, 0xff), ignore_bytes(ignore, room, 26, 2, 0xff);
            ignore_bytes(ignore, room, 19, 1, 0xf8);
        }
        if (!h->fip) ignore_bytes(ignore, room, 12, 4, 0xff);
        if (!h->fcs_fds) ignore_bytes(ignore, room, 16, 2, 0xff), ignore_bytes(ignore, room, 24, 2, 0xff);
        if (!h->fop_fdp || !h->fip) {
            ignore_bytes(ignore, room, 18, 1, 0xff);
            ignore_bytes(ignore, room, 19, 1, 0x07);
            ignore_bytes(ignore, room, 20, 4, 0xff);
        }
        break;
    case IMAGE_XSAVE:
        if (!h->mxcsr_mask) ignore_bytes(ignore, room, 28, 4, 0xff);
        break;
    case IMAGE_ENV14:
        if (!h->fip) ignore_bytes(ignore, room, 6, 2, 0xff);
        if (!h->fcs_fds) ignore_bytes(ignore, room, 8, 2, 0xff), ignore_bytes(ignore, room, 12, 2, 0xff);
        if (!h->fop_fdp || !h->fip) ignore_bytes(ignore, room, 10, 2, 0xff);
        break;
    default: break;
    }
}

// The bits of DATA that the comparison does not count: the vendor's fields of the images the
// program stores (memory_ignore_any when there are any). An image whose address the block may
// have changed before the instruction that stores it (an earlier instruction that is not x87, or
// FNSTSW AX) cannot be found: the memory of that run is not compared where any field would be
// ignored, and counted.
static unsigned char memory_ignore[DATA_BYTES];
static int memory_ignore_any, memory_unlocated;
static unsigned unlocated_runs;

static int vendor_fields_differ(void) {
    const HostX87 *h = &host_x87;
    return !(h->fop_fdp && h->fcs_fds && h->fip && h->reserved && h->mxcsr_mask);
}

// XSAVE and XSAVEOPT: which components are in their initial configuration (XINUSE, the header's
// XSTATE_BV) is the implementation's to track (Intel SDM vol. 1, 13.6): the IR has x87 and SSE
// always in use, AVX while an upper half is not zero. Those bits of XSTATE_BV do not count.
static void ignore_xinuse(const Insn *seq, unsigned n, const Regs *start) {
    for (unsigned j = 0; j < n; ++j) {
        const Insn *in = &seq[j];
        if (!(in->spec->vex & V_XSAVE)) continue;
        uint64_t ea = ea_of(in, start);
        if (ea >= DATA && ea + 520 <= DATA + DATA_BYTES) memory_ignore[ea - DATA + 512] |= 7, memory_ignore_any = 1;
    }
}

// XSAVEOPT skips a component in its initial configuration (and one not modified since the XRSTOR
// that loaded it from there): where this CPU's XSTATE_BV or the IR's says it did not write one (each
// tracks XINUSE its own way), its bytes do not count.
static void ignore_xsaveopt(const Insn *in, const Regs *start, const Outcome *native, const Outcome *ir) {
    if (!(in->spec->vex & V_XSAVE) || ((in->bytes[in->d.modrm_pos] >> 3) & 7) != 6 || native->signal || ir->signal) return;
    uint64_t ea = ea_of(in, start);
    if (ea < DATA || ea + 832 > DATA + DATA_BYTES) return;
    size_t at = ea - DATA;
    unsigned bv = native->memory[at + 512] & ir->memory[at + 512] & 7;
    if (!(bv & 1)) memset(memory_ignore + at, 0xff, 24), memset(memory_ignore + at + 32, 0xff, 128);
    if (!(bv & 2)) memset(memory_ignore + at + 160, 0xff, 256);
    if (!(bv & 4)) memset(memory_ignore + at + 576, 0xff, 256);
    memory_ignore_any = 1;
}

static void ignore_stored_images(const Insn *seq, unsigned n, const Regs *start) {
    if (memory_ignore_any) memset(memory_ignore, 0, sizeof memory_ignore);
    memory_ignore_any = memory_unlocated = 0;
    ignore_xinuse(seq, n, start);
    if (!vendor_fields_differ()) return;
    int located = 1;
    for (unsigned j = 0; j < n; ++j) {
        const Insn *in = &seq[j];
        int kind = stored_image(in);
        if (kind != IMAGE_NONE) {
            uint64_t ea = ea_of(in, start);
            if (!located) {
                memory_unlocated = 1;
            } else if (ea >= DATA && ea < DATA + DATA_BYTES) {
                ignore_vendor_fields(memory_ignore + (ea - DATA), DATA + DATA_BYTES - ea, kind);
                memory_ignore_any = 1;
            }
        }
        int fnstsw_ax = in->d.map == 0 && in->d.opcode == 0xdf && in->d.modrm == 0xe0;
        if (!(in->spec->flags & G_X87) || fnstsw_ax) located = 0;
    }
    unlocated_runs += (unsigned)memory_unlocated;
}

// IR_DIFF_VENDOR=scramble: random values in the native outcome's fields of the vendor.
static void scramble_vendor_fields(Outcome *native) {
    unsigned char *fx = native->regs.fx;
    for (size_t i = 6; i < 24; ++i) fx[i] = (unsigned char)rnd(); // FOP, FIP, FDP
    for (size_t i = 0; i < 8; ++i)
        for (size_t j = 10; j < 16; ++j) fx[32 + 16 * i + j] = (unsigned char)rnd();
    if (!memory_unlocated)
        for (size_t k = 0; k < DATA_BYTES; ++k) native->memory[k] ^= (unsigned char)(rnd() & memory_ignore[k]);
}

// The first byte of [from, to) where a and b differ in bits memory_ignore does not mark; -1: none.
static long memory_differs(const unsigned char *a, const unsigned char *b, size_t from, size_t to) {
    for (size_t k = from; k < to; ++k)
        if ((a[k] ^ b[k]) & ~memory_ignore[k]) return (long)k;
    return -1;
}

// The transcendental class (refactor/37-ir.md, "x87"): FSIN and the like agree with the hardware
// to an ulp or so, not bit for bit. Their results compare within 2^-60 of their magnitude (and NaNs,
// infinities and zeros exactly); C1 and the precision and underflow flags (and so ES) do not count.
static unsigned transcendental_runs, transcendental_inexact;
static int program_has_x87;
static int close80(const unsigned char *a, const unsigned char *b) {
    if (!memcmp(a, b, 10)) return 1;
    long double x, y;
    memset(&x, 0, sizeof x), memset(&y, 0, sizeof y);
    memcpy(&x, a, 10), memcpy(&y, b, 10);
    uint16_t ea, eb;
    memcpy(&ea, a + 8, 2), memcpy(&eb, b + 8, 2);
    if ((ea & 0x7fff) == 0x7fff || (eb & 0x7fff) == 0x7fff || x == 0 || y == 0 || (ea >> 15) != (eb >> 15)) return 0;
    long double d = x > y ? x - y : y - x, m = x < 0 ? -x : x;
    ++transcendental_inexact;
    return d <= m * 0x1p-60L || d < 0x1p-16380L;
}

static void compare_x87(const Insn *in, const unsigned char *n, const unsigned char *v, int no_empty, char *what, size_t size, size_t *at,
                        int *bad) {
#define XDIFF(...) (*bad = 1, *at += (size_t)snprintf(what + *at, *at < size ? size - *at : 0, __VA_ARGS__))
    int loose = x87_transcendental(&in->d, in->bytes);
    transcendental_runs += (unsigned)loose;
    uint16_t fsw_mask = loose ? (uint16_t) ~(0x200 | 0x20 | 0x10 | 0x80 | 0x8000) : 0xffff;
    uint16_t a16, b16;
    memcpy(&a16, n, 2), memcpy(&b16, v, 2);
    if (a16 != b16) XDIFF(" fcw %04x vs %04x", a16, b16);
    memcpy(&a16, n + 2, 2), memcpy(&b16, v + 2, 2);
    if ((a16 & fsw_mask) != (b16 & fsw_mask)) XDIFF(" fsw %04x vs %04x", a16, b16);
    if (n[4] != v[4]) XDIFF(" ftw %02x vs %02x", n[4], v[4]);
    // The vendor's fields (host_x87): the trampoline's FXSAVE64 image.
    const HostX87 *h = &host_x87;
    int pointers = h->fop_fdp && h->fip;
    memcpy(&a16, n + 6, 2), memcpy(&b16, v + 6, 2);
    uint16_t fop_mask = (uint16_t)((pointers ? 0x7ff : 0) | (h->reserved ? 0xf800 : 0));
    if ((a16 & fop_mask) != (b16 & fop_mask)) XDIFF(" fop %03x vs %03x", a16, b16);
    uint64_t a64, b64;
    memcpy(&a64, n + 8, 8), memcpy(&b64, v + 8, 8);
    if (h->fip && a64 != b64) XDIFF(" fip %#lx vs %#lx", (unsigned long)a64, (unsigned long)b64);
    memcpy(&a64, n + 16, 8), memcpy(&b64, v + 16, 8);
    if (pointers && a64 != b64) XDIFF(" fdp %#lx vs %#lx", (unsigned long)a64, (unsigned long)b64);
    size_t slot = h->reserved ? 16 : 10;
    for (int i = 0; i < 8; ++i) {
        const unsigned char *x = n + 32 + 16 * i, *y = v + 32 + 16 * i;
        if (no_empty && !(n[4] >> (((n[3] >> 3) + i) & 7) & 1)) continue;
        if (memcmp(x, y, slot) && !(loose && !memcmp(x + 10, y + 10, slot - 10) && close80(x, y))) {
            uint64_t sx, sy;
            uint16_t ex, ey;
            memcpy(&sx, x, 8), memcpy(&sy, y, 8), memcpy(&ex, x + 8, 2), memcpy(&ey, y + 8, 2);
            XDIFF(" st%d %04x:%016lx vs %04x:%016lx", i, ex, (unsigned long)sx, ey, (unsigned long)sy);
        }
    }
#undef XDIFF
}

// The instructions of the program, for what faulted natively.
static Insn program_insns[5];

static int shows_empty(void) {
    for (unsigned j = 0; j < program_count; ++j) {
        const X86Decoded *d = &program_insns[j].d;
        unsigned form = d->modrm < 0xc0 ? d->modrm >> 3 & 7 : 8;
        if (d->map == 0 && ((d->opcode == 0xdd && form == 6) || (d->opcode == 0xd9 && form == 4))) return 1; // FNSAVE, FLDENV
        if ((d->map == 1 && ((d->opcode >= 0x10 && d->opcode < 0x80 && (d->opcode & 0xf0) != 0x40) || d->opcode >= 0xae)) ||
            d->map > 1)
            return 1;
    }
    return 0;
}

// The instruction at rip in the program (NULL: none).
static const Insn *insn_at(uint64_t rip) {
    uint64_t at = CODE;
    for (unsigned j = 0; j < program_count; ++j) {
        if (at == rip) return &program_insns[j];
        at += program_insns[j].len;
    }
    return NULL;
}

// Whether native's signal is #XM of an SSE or AVX instruction after a (V)LDMXCSR of the block
// unmasked it ("Unmasked SSE and AVX exceptions" above).
static int unmasked_simd(const Outcome *n) {
    const Insn *at = n->signal == SIGFPE ? insn_at(n->rip) : NULL;
    if (!at || (at->spec->flags & G_X87) || (n->regs.mxcsr & 0x1f80) == 0x1f80) return 0;
    for (const Insn *p = program_insns; p < at; ++p)
        if (is_ldmxcsr(p)) return 1;
    return 0;
}

static int compare(const Insn *in, const Regs *start, const Outcome *n, const Outcome *v, int verbose) {
    int bad = 0;
    char what[400];
    what[0] = 0;
    size_t at = 0;
#define DIFF(...) (bad = 1, at += (size_t)snprintf(what + at, at < sizeof what ? sizeof what - at : 0, __VA_ARGS__))
    if (n->signal != v->signal || (n->signal && n->code != v->code))
        DIFF(" signal %d/%d at %#lx vs %d/%d at %#lx", n->signal, n->code, (unsigned long)n->addr, v->signal, v->code,
             (unsigned long)v->addr);
    if (n->signal == v->signal) {
        uint32_t undefined = n->signal ? 0 : x86_lift_undefined_flags(in->bytes, &in->d);
        // A fault in the middle of REPE or REPNE CMPS or SCAS: this CPU reports the flags of
        // before the instruction, the interpreter those of the last comparison (the instruction
        // resumes with a comparison either way; refactor/37-ir.md).
        if (n->signal && in->d.map == 0 && (in->d.opcode & 0xf6) == 0xa6 &&
            (memchr(in->bytes, 0xf2, in->d.prefix_end) || memchr(in->bytes, 0xf3, in->d.prefix_end)))
            undefined = X86_FLAGS_ARITH;
        uint64_t m = (X86_FLAGS_ARITH | X86_FLAG_DF) & ~(uint64_t)undefined;
        if (n->rip != v->rip) DIFF(" rip %#lx vs %#lx", (unsigned long)n->rip, (unsigned long)v->rip);
        for (int i = 0; i < 16; ++i)
            if (n->regs.gpr[i] != v->regs.gpr[i])
                DIFF(" r%d %#lx vs %#lx", i, (unsigned long)n->regs.gpr[i], (unsigned long)v->regs.gpr[i]);
        if ((n->regs.rflags & m) != (v->regs.rflags & m))
            DIFF(" flags %#lx vs %#lx (from %#lx)", (unsigned long)(n->regs.rflags & m), (unsigned long)(v->regs.rflags & m),
                 (unsigned long)(start->rflags & m));
        // VCVTPS2PH to memory: this CPU sets MXCSR's flags of the conversion even when the store
        // faults; the IR's instruction does nothing then (refactor/37-ir.md, "AVX").
        const Insn *at_fault = n->signal ? insn_at(n->rip) : NULL;
        uint32_t mx_ignore = at_fault && (at_fault->spec->vex & V_VEX) && at_fault->d.map == 3 && at_fault->d.opcode == 0x1d ? 0x3f : 0;
        if ((n->regs.mxcsr ^ v->regs.mxcsr) & ~mx_ignore) DIFF(" mxcsr %#x vs %#x", n->regs.mxcsr, v->regs.mxcsr);
        compare_x87(in, n->regs.fx, v->regs.fx, v->no_empty, what, sizeof what, &at, &bad);
        // A gather that faults has gathered some of its elements first (and cleared their bits of the
        // mask); the IR's gathers all of them or none (refactor/37-ir.md, "AVX"): its destination
        // and mask do not count then.
        const Insn *faulted = n->signal ? insn_at(n->rip) : NULL;
        int gather_fault = faulted && (faulted->spec->vex & V_GATHER);
        unsigned gather_dst = gather_fault ? ((faulted->d.modrm >> 3) & 7u) | ((faulted->d.ext & 4u) << 1) : 0;
        unsigned gather_mask = gather_fault ? faulted->d.vvvv & 15u : 0;
        for (int i = 0; i < 16; ++i) {
            if (gather_fault && ((unsigned)i == gather_dst || (unsigned)i == gather_mask)) continue;
            if (memcmp(n->regs.ymmh[i], v->regs.ymmh[i], 16)) {
                uint64_t a[2], c[2];
                memcpy(a, n->regs.ymmh[i], 16);
                memcpy(c, v->regs.ymmh[i], 16);
                DIFF(" ymmh%d %016lx%016lx vs %016lx%016lx", i, (unsigned long)a[1], (unsigned long)a[0], (unsigned long)c[1],
                     (unsigned long)c[0]);
            }
        }
        for (int i = 0; i < 16; ++i)
            if (!(gather_fault && ((unsigned)i == gather_dst || (unsigned)i == gather_mask)) && memcmp(n->regs.xmm[i], v->regs.xmm[i], 16)) {
                uint64_t a[2], c[2];
                memcpy(a, n->regs.xmm[i], 16);
                memcpy(c, v->regs.xmm[i], 16);
                DIFF(" xmm%d %016lx%016lx vs %016lx%016lx", i, (unsigned long)a[1], (unsigned long)a[0], (unsigned long)c[1],
                     (unsigned long)c[0]);
            }
    }
    // This CPU stores an m80 (FSTP, FBSTP) as eight bytes and then two: across into the guard page
    // it stores the first eight before it faults. The IR stores all or nothing (refactor/37-ir.md,
    // "x87").
    // The vendor's fields of the images the program stores do not count (ignore_stored_images);
    // where they cannot be found, the memory is not compared (and the run counted).
    int split_m80 = n->signal == SIGSEGV && v->signal == SIGSEGV && program_has_x87 &&
                    memory_differs(n->memory, v->memory, 0, DATA_BYTES - 16) < 0;
    long k = memory_unlocated ? -1 : memory_differs(n->memory, v->memory, 0, DATA_BYTES);
    if (!split_m80 && k >= 0)
        DIFF(" memory at %#lx: %02x vs %02x", (unsigned long)(DATA + (unsigned long)k), n->memory[k], v->memory[k]);
#undef DIFF
    if (bad || verbose) {
        print_program();
        fprintf(stderr, "%s%s\n", bad ? "MISMATCH" : "ok", what);
    }
    return bad;
}

// Whether this CPU runs the instruction in bytes rather than #UD (it may write YMM0 and nothing else).
static sigjmp_buf probe_jump;
static void on_probe(int sig) {
    (void)sig;
    siglongjmp(probe_jump, 1);
}
static int host_runs(const unsigned char *bytes, size_t len) {
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_probe;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGILL, &sa, &old);
    memcpy(code, bytes, len);
    code[len] = 0xc3; // RET
    volatile int ran = 0;
    if (!sigsetjmp(probe_jump, 1)) {
        ((void (*)(void))(uintptr_t)code)();
        ran = 1;
    }
    sigaction(SIGILL, &old, NULL);
    return ran;
}

int main(void) {
    const char *seed = getenv("IR_DIFF_SEED"), *count_text = getenv("IR_DIFF_COUNT");
    int verbose = getenv("IR_DIFF_VERBOSE") ? atoi(getenv("IR_DIFF_VERBOSE")) : 0; // 2: each before it runs
    rng_state = seed ? strtoull(seed, NULL, 0) : UINT64_C(0x9e3779b97f4a7c15);
    if (!rng_state) rng_state = 1;
    unsigned count = count_text ? (unsigned)strtoul(count_text, NULL, 0) : 200000;

    code = mmap((void *)CODE, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    data = mmap((void *)DATA, DATA_BYTES + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (code != (void *)CODE || data != (void *)DATA) {
        fprintf(stderr, "cannot map the test's memory\n");
        return 1;
    }
    mprotect(data + DATA_BYTES, 4096, PROT_NONE);
    paged_init();

    static char alt[65536];
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);

    host_x87_init();
    five_levels = host_has_five_levels();

    // The guest's CPU is x86-64-v3-crypto, all of which the interpreter implements, where this CPU
    // has it (else x86-64-v2, and nothing beyond it generated): what the policy forbids is what this
    // host may run but the guest's CPU lacks.
    {
        unsigned a, b, c, d, b7 = 0, c7 = 0, ext_c = 0;
        __cpuid(1, a, b, c, d);
        unsigned c1 = c;
        if (__get_cpuid_max(0, NULL) >= 7) __cpuid_count(7, 0, a, b7, c7, d);
        if (__get_cpuid_max(0x80000000u, NULL) >= 0x80000001u) __cpuid(0x80000001u, a, b, ext_c, d);
        // FMA, MOVBE, OSXSAVE, AVX, F16C, PCLMULQDQ, AES; BMI1, AVX2, BMI2; LZCNT
        unsigned want1 = 1u << 12 | 1u << 22 | 1u << 27 | 1u << 28 | 1u << 29 | 1u << 1 | 1u << 25;
        unsigned want7 = 1u << 3 | 1u << 5 | 1u << 8;
        int os_avx = 0;
        if ((c1 & want1) == want1) {
            uint32_t lo, hi;
            __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
            os_avx = (lo & 6) == 6;
        }
        host_v3 = (c1 & want1) == want1 && (b7 & want7) == want7 && (ext_c & 1u << 5) && os_avx && !getenv("IR_DIFF_V2");
        ir_diff_avx = (unsigned char)host_v3;
        (void)c7;
    }
    if (host_v3) {
        static const unsigned char vpermq_w0[] = {0xc4, 0xe3, 0x7d, 0x00, 0xc0, 0x1b}, vpermpd_w0[] = {0xc4, 0xe3, 0x7d, 0x01, 0xc0, 0x1b};
        host_vperm_w0 = host_runs(vpermq_w0, sizeof vpermq_w0) || host_runs(vpermpd_w0, sizeof vpermpd_w0);
    }
    GuestCpuModel host;
    if (guest_cpu_model_init(&model, GUEST_X86_64, host_v3 ? GUEST_CPU_X86_64_V3_CRYPTO : GUEST_CPU_X86_64_V2, NULL, NULL)) {
        fprintf(stderr, "no CPU model\n");
        return 1;
    }
    host = model;
    guest_isa_policy_init(&policy, &model, &host, &x86_isa_translator);
    env.cpu = &model;

    // Every SETcc and CMOVcc, for what comes after an instruction that writes flags.
    static Spec conditions[32];
    for (unsigned c = 0; c < 32; ++c) conditions[c] = (Spec){.map = 1, .opcode = (c < 16 ? 0x90 : 0x30) + c, .reg = ANY};

    // IR_DIFF_ONLY=MAP:OPCODE[,...] (hex): only those instructions.
    unsigned only[SPEC_COUNT], only_count = 0;
    for (const char *o = getenv("IR_DIFF_ONLY"); o && *o;) {
        char *end;
        unsigned map = (unsigned)strtoul(o, &end, 16);
        unsigned opcode = *end == ':' ? (unsigned)strtoul(end + 1, &end, 16) : 0;
        for (unsigned k = 0; k < SPEC_COUNT; ++k)
            if (specs[k].map == map && specs[k].opcode == opcode) only[only_count++] = k;
        o = *end == ',' ? end + 1 : end + strlen(end);
    }

    // IR_DIFF_V3_ONLY=1: only the instructions beyond x86-64-v2 (the VEX ones, LZCNT and the rest).
    if (!only_count && getenv("IR_DIFF_V3_ONLY"))
        for (unsigned k = 0; k < SPEC_COUNT; ++k)
            if (specs[k].vex) only[only_count++] = k;
    unsigned x87_first = 0, x87_count = 0;
    for (unsigned k = 0; k < SPEC_COUNT; ++k)
        if (specs[k].flags & G_X87) {
            if (!x87_count) x87_first = k;
            ++x87_count;
        }

    IrBlock b;
    ir_block_init(&b, &x86_ir_guest);
    IrInterp interp;
    ir_interp_init(&interp);
    static Outcome native, ir;
    unsigned run = 0, mismatches = 0, faults = 0, wider_faults = 0;
    unsigned per_spec_runs[SPEC_COUNT] = {0}, per_spec_bad[SPEC_COUNT] = {0};
    for (unsigned i = 0; i < count; ++i) {
        unsigned k = rn(SPEC_COUNT);
        if (only_count) k = only[rn(only_count)];
        const Spec *spec = &specs[k];
        Insn in;
        if (make(spec, &in)) continue;
        // Sometimes a block of a few instructions: what the front end keeps between them (the
        // values of the state it knows, the writes it has not put, the dead ones it drops) has to
        // be right too. Only instructions that leave no flag undefined come before the last, and
        // none that ends a block.
        Insn seq[5];
        unsigned n = 1;
        seq[0] = in;
        // An x87 instruction mostly comes with others of its kind (and a transcendental one, which
        // compares loosely, alone).
        int x87 = (spec->flags & G_X87) != 0;
        if (rn(4) == 0 && plain(&in) && !x87_transcendental(&in.d, in.bytes) && !getenv("IR_DIFF_SINGLE"))
            for (unsigned want = 2 + rn(3), tries = 0; n < want && tries < 100; ++tries) {
                Insn next;
                const Spec *other = &specs[rn(SPEC_COUNT)];
                if (x87 && rn(4) && only_count) other = &specs[only[rn(only_count)]];
                else if (x87 && rn(4)) other = &specs[x87_first + rn(x87_count)];
                if (make(other, &next) || !plain(&next) || x87_transcendental(&next.d, next.bytes)) continue;
                seq[n++] = next;
            }
        // Or an integer instruction and a condition of the flags it left or kept, which the front end
        // reads from the values they are of.
        Insn reads;
        if (n == 1 && !x87 && spec->map == 0 && plain(&in) && rn(2) && !getenv("IR_DIFF_SINGLE") &&
            !make(&conditions[rn(sizeof conditions / sizeof conditions[0])], &reads))
            seq[n++] = reads;
        else if (n > 1 && rn(2)) { // the last may be anything
            Insn last;
            if (!make(&specs[rn(SPEC_COUNT)], &last) && !(last.spec->flags & (G_BRANCH | G_STACK_FLAGS)) &&
                !(last.d.map == 1 && last.d.opcode == 0xae) && !x87_transcendental(&last.d, last.bytes))
                seq[n++] = last;
        }
        program_len = 0;
        for (unsigned j = 0; j < n; ++j) {
            memcpy(program + program_len, seq[j].bytes, seq[j].len);
            program_len += seq[j].len;
        }
        program_count = n;
        memcpy(program_insns, seq, n * sizeof *seq);
        in = seq[n - 1];
        Regs start;
        memset(&start, 0, sizeof start);
        for (int r = 0; r < 16; ++r) start.gpr[r] = interesting();
        start.rflags = 0x202 | (rnd() & (X86_FLAGS_ARITH | (rn(8) == 0 ? X86_FLAG_DF : 0)));
        // DAZ, FTZ, a rounding direction other than to nearest, the sticky flags already set.
        start.mxcsr = 0x1f80 | (rn(4) == 0 ? 0x40 : 0) | (rn(4) == 0 ? 0x8000 : 0) | (rn(2) ? (uint32_t)rn(4) << 13 : 0) |
                      (rn(2) ? (uint32_t)rn(64) : 0);
        for (int r = 0; r < 16; ++r) random_xmm(start.xmm[r]);
        if (host_v3 && rn(4))
            for (int r = 0; r < 16; ++r) random_xmm(start.ymmh[r]);
        int any_x87 = 0;
        for (unsigned j = 0; j < n; ++j) any_x87 |= (seq[j].spec->flags & G_X87) != 0;
        program_has_x87 = any_x87;
        if (any_x87) random_x87(&start);
        else x86_x87_init(start.fx);
        memcpy(start.fx + 24, &start.mxcsr, 4);
        if (x87_transcendental(&in.d, in.bytes)) x87_domain(&in, &start);
        for (unsigned j = 0; j < DATA_BYTES; j += 8) {
            if (spec->flags & G_FLOAT) random_float_lane(data_start + j, rn(2) ? 4 : 8);
            else {
                uint64_t v = interesting();
                memcpy(data_start + j, &v, 8);
            }
        }
        memcpy(data, data_start, DATA_BYTES);
        uint64_t ea = 0;
        for (unsigned j = n; j-- > 0;) { // the first one's aim wins
            ea = aim(&seq[j], &start);
            if (ea && (seq[j].spec->flags & G_X87)) x87_operand(&seq[j], ea);
        }
        mask_ldmxcsr(seq, n, &start);
        memcpy(data_start, data, DATA_BYTES); // POPF's flags, written by aim
        ignore_stored_images(seq, n, &start);
        if (verbose > 1) {
            print_program();
            fprintf(stderr, "...\n");
        }
        run_native(&start, &native);
        run_ir(&start, &ir, &b, &interp, getenv("IR_DIFF_PATH") ? atoi(getenv("IR_DIFF_PATH")) : (int)(i % 3));
        ignore_xsaveopt(&in, &start, &native, &ir);
        if (scramble) scramble_vendor_fields(&native);
        ++run;
        ++per_spec_runs[k];
        if (native.signal) ++faults;
        if (fault_of_five_levels(&native, &ir)) {
            if (verbose) {
                print_program();
                fprintf(stderr, "page fault at %#lx natively, the interpreter's signal %d/%d (four levels)\n",
                        (unsigned long)native.addr, ir.signal, ir.code);
            }
            native.signal = ir.signal, native.code = ir.code, native.addr = ir.addr;
            ++wider_faults;
        }
        if (xrstor_fault_order(&in, &start, &native, &ir)) {
            native.signal = ir.signal, native.code = ir.code, native.addr = ir.addr;
            ++xrstor_order_runs;
        }
        if (unmasked_simd(&native)) {
            if (verbose) {
                print_program();
                fprintf(stderr, "#XM natively (MXCSR %#x): not compared\n", native.regs.mxcsr);
            }
            ++unmasked_runs;
            continue;
        }
        if (compare(&in, &start, &native, &ir, verbose)) {
            if (getenv("IR_DIFF_PRINT")) {
                fprintf(stderr, "  rflags %#lx mxcsr %#x; native rip %#lx, interpreter's %#lx\n", (unsigned long)start.rflags,
                        start.mxcsr, (unsigned long)native.rip, (unsigned long)ir.rip);
                for (int r = 0; r < 16; ++r)
                    fprintf(stderr, "  r%d %#lx -> %#lx, %#lx\n", r, (unsigned long)start.gpr[r], (unsigned long)native.regs.gpr[r],
                            (unsigned long)ir.regs.gpr[r]);
                for (int r = 0; r < 16; ++r) {
                    uint64_t x[2];
                    memcpy(x, start.xmm[r], 16);
                    fprintf(stderr, "  xmm%d %016lx%016lx\n", r, (unsigned long)x[1], (unsigned long)x[0]);
                }
                if (any_x87) {
                    uint16_t w[4];
                    memcpy(w, start.fx, 8);
                    fprintf(stderr, "  fcw %04x fsw %04x ftw %02x top %u\n", w[0], w[1], start.fx[4], (unsigned)(w[1] >> 11 & 7));
                    uint16_t nf, vf;
                    memcpy(&nf, native.regs.fx + 2, 2), memcpy(&vf, ir.regs.fx + 2, 2);
                    fprintf(stderr, "  after: fsw %04x, the interpreter's %04x\n", nf, vf);
                    for (int r = 0; r < 8; ++r) {
                        uint64_t sig;
                        uint16_t se;
                        memcpy(&sig, start.fx + 32 + 16 * r, 8), memcpy(&se, start.fx + 40 + 16 * r, 2);
                        fprintf(stderr, "  st%d %04x:%016lx\n", r, se, (unsigned long)sig);
                    }
                }
                if (ea >= DATA && ea + 16 <= GUARD) {
                    fprintf(stderr, "  memory at %#lx:", (unsigned long)ea);
                    for (int j = 0; j < 16; ++j) fprintf(stderr, " %02x", data_start[ea - DATA + (unsigned)j]);
                    fprintf(stderr, "\n");
                }
                if (in.spec->vex & V_XSAVE && ea >= DATA && ea + 576 <= GUARD) {
                    uint64_t h[3];
                    uint32_t mx;
                    memcpy(h, data_start + (ea - DATA) + 512, sizeof h);
                    memcpy(&mx, data_start + (ea - DATA) + 24, 4);
                    fprintf(stderr, "  xsave area at %#lx: XSTATE_BV %#lx, XCOMP_BV %#lx, %#lx, MXCSR %#x\n", (unsigned long)ea,
                            (unsigned long)h[0], (unsigned long)h[1], (unsigned long)h[2], mx);
                }
                if (atoi(getenv("IR_DIFF_PRINT")) > 1) ir_print(&b, stderr);
            }
            ++mismatches;
            ++per_spec_bad[k];
        }
    }
    for (unsigned k = 0; k < SPEC_COUNT; ++k)
        if (per_spec_bad[k])
            fprintf(stderr, "map %u opcode %02x pp %02x reg %d: %u of %u differ\n", specs[k].map, specs[k].opcode, specs[k].pp,
                    specs[k].reg, per_spec_bad[k], per_spec_runs[k]);
    printf("%u instructions (%u kinds) against this CPU, %u faulted natively (%u of the interpreter's on the host), %u differ\n",
           run, SPEC_COUNT, faults, abandoned, mismatches);
    printf("  blocks that assume: %u ran, %u did not hold\n", assumed_runs, assumed_wrong);
    if (five_levels)
        printf("five levels of page tables (LA57) on this host: %u page faults at addresses canonical in 57 bits but not "
               "48 compared as the interpreter's #GP or #SS\n",
               wider_faults);
    printf("%u transcendental x87 instructions, %u of their results within 2^-60 but not equal\n", transcendental_runs,
           transcendental_inexact);
    printf("the guest's CPU: %s\n", host_v3 ? "x86-64-v3-crypto (VEX, FMA, F16C, BMI, AES-NI, PCLMULQDQ, XSAVE generated)"
                                             : "x86-64-v2 (this CPU lacks some of x86-64-v3-crypto: none of it generated)");
    if (v3_skipped) printf("%u instructions of x86-64-v3-crypto not generated\n", v3_skipped);
    if (vendor_skipped)
        printf("not GenuineIntel: %u x87, DPPS and DPPD instructions not generated, nor a 66 prefix on near branches and MOVSXD "
               "(the interpreter's are Intel's; refactor/37-ir.md, 11.6)\n", vendor_skipped);
    if (unlocated_runs)
        printf("%u runs stored an x87 image the test could not find: their memory not compared\n", unlocated_runs);
    if (host_mxcsr_mask != 0xffff)
        printf("this CPU's MXCSR_MASK is %#x, the guest's 0xffff: MXCSR_MASK in XSAVE's image not compared, MXCSR's bits "
               "beyond 0xffff that this CPU takes not generated\n",
               host_mxcsr_mask);
    if (host_vperm_w0)
        printf("this CPU runs VPERMQ and VPERMPD with VEX.W0 (the interpreter's #UD, Intel's): %u not generated\n",
               vperm_w0_skipped);
    if (xrstor_order_runs)
        printf("%u XRSTOR with both #PF and #GP: this CPU's #GP compared as the interpreter's #PF (the order is the "
               "implementation's)\n",
               xrstor_order_runs);
    if (unmasked_runs) printf("%u runs with #XM natively that a (V)LDMXCSR unmasked: not compared\n", unmasked_runs);
    if (mismatches) ++check_failures;
    ir_interp_destroy(&interp);
    ir_block_destroy(&b);
    return check_result();
}
