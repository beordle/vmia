#ifndef ELF_RUNTIME_ARCH_X86_64_CPU_STATE_H
#define ELF_RUNTIME_ARCH_X86_64_CPU_STATE_H

// The x86-64 guest's state as the IR tiers keep it (refactor/37-ir.md, "guest 状态"): the structure
// the IR's GET and PUT read and write at fixed offsets (x86_ir_guest), private to those tiers like
// the shadow engine's X86ThreadState is to it. Both meet at GuestContext (abi/x86_64/context.h),
// the one form of the registers at a safe point that signal frames and snapshots use: this file
// is the only conversion between it and the IR's state.
//
// The arithmetic flags are kept as what they are flags of, not as six bits: nearly every
// instruction sets all of them and next to nothing reads them, so what sets them only stores values
// it has at hand, and what reads one works it out (refactor/37-ir.md, "标志位"). Written by a
// subtraction r = a - b, each value sign-extended from the operands' size:
//   ZF: flag_z == 0                         (r)
//   SF: bit 63 of flag_r                    (r)
//   PF: the low byte of flag_r has an even number of ones
//   OF: bit 63 of (flag_a ^ flag_r) & (flag_a ^ flag_b)
//   AF: bit 4 of flag_a ^ flag_b ^ flag_r
//   CF: cf, 0 or 1
// An addition stores b with its sign inverted, which makes OF's rule its own; ZF has a value of its
// own so that every combination of the six exists (POPF). RFLAGS is put together only where the
// guest sees it whole (PUSHF, SYSCALL's R11, GuestContext). The x87 and SSE state is FXSAVE's
// layout, which is also the legacy region of an XSAVE area.

#include "../ir/ir.h"
#include "../ir/ir_interp.h"
#include "../../abi/cpu_model.h"
#include "../../abi/guest_abi.h"
#include "../../abi/x86_64/context.h"

#include <stddef.h>
#include <stdint.h>

enum { X86_RAX, X86_RCX, X86_RDX, X86_RBX, X86_RSP, X86_RBP, X86_RSI, X86_RDI };

// RFLAGS bits.
enum {
    X86_FLAG_CF = 1u << 0,
    X86_FLAG_PF = 1u << 2,
    X86_FLAG_AF = 1u << 4,
    X86_FLAG_ZF = 1u << 6,
    X86_FLAG_SF = 1u << 7,
    X86_FLAG_TF = 1u << 8,
    X86_FLAG_IF = 1u << 9,
    X86_FLAG_DF = 1u << 10,
    X86_FLAG_OF = 1u << 11,
    X86_FLAG_AC = 1u << 18,
    X86_FLAG_ID = 1u << 21,
    X86_FLAGS_ARITH = X86_FLAG_CF | X86_FLAG_PF | X86_FLAG_AF | X86_FLAG_ZF | X86_FLAG_SF | X86_FLAG_OF,
    // What of RFLAGS user code sets (POPF) beyond the slots and keeps: AC and ID. TF is not
    // emulated (the IR tiers do not single-step): refactor/37-ir.md.
    X86_FLAGS_KEPT = X86_FLAG_AC | X86_FLAG_ID,
    // Always set in user mode: bit 1 and IF.
    X86_FLAGS_FIXED = 0x2u | X86_FLAG_IF,
};

// What the guest's helpers need of the engine (CPUID, RDTSC): no host is behind the IR.
typedef struct X86CpuEnv {
    const GuestCpuModel *cpu; // what CPUID shows (guest_cpu_x86_cpuid); NULL: the host's as it is
    // The host's CPUID, or NULL for zeros (then filtered by `cpu`); the time stamp counter, or NULL for 0.
    void (*host_cpuid)(void *ctx, uint32_t leaf, uint32_t subleaf, uint32_t regs[4]);
    uint64_t (*tsc)(void *ctx);
    void *ctx;
} X86CpuEnv;

// The vendor whose results the helpers give where the architecture leaves them to it: the guest's
// model's (GuestCpuModel.vendor), Intel's without one.
struct X86CpuState;
static inline GuestCpuVendor x86_cpu_vendor(const struct X86CpuState *s);

// How a block left, for the engine (x86_cpu_run_block).
typedef enum {
    X86_EXIT_MISS = 0,    // the guest goes on at rip, which may have no block yet
    X86_EXIT_SYSCALL,     // a system call: rip is after the instruction, RCX and R11 set as SYSCALL sets them
    X86_EXIT_TRAP,        // a signal: exit_info[0] the signal, [1] si_code, [2] si_addr, [3] trapno | error << 32
    X86_EXIT_PREEMPT,     // the engine asked the thread to stop between blocks (preempt)
    X86_EXIT_INVALIDATED, // the block was invalidated while it ran (code written)
    X86_EXIT_RETRY,       // the instruction at rip, which has not run, is for the interpreter (IR_TRAP_RETRY):
                          // a block lifted without X86LiftOptions.may_retry runs it
} X86ExitKind;

typedef struct X86CpuState {
    uint64_t gpr[16]; // in the hardware's order: rax rcx rdx rbx rsp rbp rsi rdi r8 .. r15
    uint64_t rip;
    uint64_t flag_z, flag_r, flag_a, flag_b; // the arithmetic flags but CF (above)
    uint32_t cf, df; // 0 or 1 each
    // FOP and FDP are of the last non-control x87 instruction (AMD's), not only of the last with an
    // unmasked exception (Intel's): x87.c. Of env's CPU model, for the IR to read.
    uint32_t x87_operands;
    // Not the guest's: how many more blocks of x87 code are to run without assuming anything of the
    // state (X86LiftOptions.versions), as one that did met what it does not do (x86_cpu_misfit).
    // After x87_operands, for the IR to look at both at once.
    uint32_t x87_hold;
    uint64_t rflags_rest; // RFLAGS without the slots' bits: X86_FLAGS_FIXED and what of X86_FLAGS_KEPT is set
    uint64_t fs_base, gs_base;
    _Alignas(16) unsigned char fx[512]; // FXSAVE's layout: FCW at 0, MXCSR at 24, ST at 32, XMM at 160
    // The upper halves of YMM0..YMM15 (XSAVE's AVX component, bits 128..255 of each register): zero
    // for a guest without AVX. Legacy SSE instructions leave them; VEX.128 ones zero them.
    _Alignas(16) unsigned char ymmh[16][16];
    // Not the guest's: the IR's scratch (IrGuest), xtmp and scratch, which nothing outlives the
    // instruction that writes it. xtmp: where an instruction puts a memory or general-register
    // operand for the SSE helper (x86_sse_helper) to read it from; scratch: an x87 instruction's
    // memory operand of more than 8 bytes, and what it stores (x87.h), a VEX instruction's staged
    // operands and windows (avx.h), XSAVE's area (832 bytes).
    _Alignas(16) unsigned char xtmp[16];
    _Alignas(16) unsigned char scratch[1024];
    uint32_t exit_kind;                 // X86ExitKind
    uint32_t preempt;                   // nonzero: stop between blocks
    uint64_t exit_info[4];
    // The selectors in ES, CS, SS, DS, FS and GS (the hardware's order), but CS, which `compat` says:
    // 1 in 32-bit code (0x23), 0 in 64-bit code (0x33). And the thread's TLS entries of the GDT,
    // which FS's and GS's name (abi/x86_64/user_desc.h).
    uint32_t selectors[6];
    uint32_t compat_tls[3][3];
    uint32_t compat;
    // Last: the one field whose size is the host's. Code made ahead of time has the offsets of the
    // machine that made it, which has 8-byte pointers where WebAssembly has 4.
    const X86CpuEnv *env;
} X86CpuState;
_Static_assert(offsetof(X86CpuState, compat) == 2116, "the slots are where they are on every host");
_Static_assert(offsetof(X86CpuState, env) > offsetof(X86CpuState, compat), "no slot after a host's pointer");

static inline GuestCpuVendor x86_cpu_vendor(const X86CpuState *s) {
    return guest_cpu_vendor(s->env ? s->env->cpu : NULL);
}

enum {
    X86_FX_FCW = 0,
    X86_FX_FSW = 2,
    X86_FX_FIP = 8,
    X86_FX_MXCSR = 24,
    X86_FX_ST = 32,
    X86_FX_XMM = 160,
};

// Offsets of the IR's slots.
#define X86_SLOT_GPR(r) ((uint32_t)(offsetof(X86CpuState, gpr) + 8u * (unsigned)(r)))
#define X86_SLOT_RIP ((uint32_t)offsetof(X86CpuState, rip))
#define X86_SLOT_FLAG_Z ((uint32_t)offsetof(X86CpuState, flag_z))
#define X86_SLOT_FLAG_R ((uint32_t)offsetof(X86CpuState, flag_r))
#define X86_SLOT_FLAG_A ((uint32_t)offsetof(X86CpuState, flag_a))
#define X86_SLOT_FLAG_B ((uint32_t)offsetof(X86CpuState, flag_b))
#define X86_SLOT_CF ((uint32_t)offsetof(X86CpuState, cf))
#define X86_SLOT_DF ((uint32_t)offsetof(X86CpuState, df))
#define X86_SLOT_X87_OPERANDS ((uint32_t)offsetof(X86CpuState, x87_operands))
#define X86_SLOT_X87_HOLD ((uint32_t)offsetof(X86CpuState, x87_hold))
#define X86_SLOT_RFLAGS_REST ((uint32_t)offsetof(X86CpuState, rflags_rest))
#define X86_SLOT_FS_BASE ((uint32_t)offsetof(X86CpuState, fs_base))
#define X86_SLOT_GS_BASE ((uint32_t)offsetof(X86CpuState, gs_base))
#define X86_SLOT_SELECTOR(i) ((uint32_t)(offsetof(X86CpuState, selectors) + 4u * (unsigned)(i)))
#define X86_SLOT_COMPAT ((uint32_t)offsetof(X86CpuState, compat))
#define X86_SLOT_MXCSR ((uint32_t)(offsetof(X86CpuState, fx) + X86_FX_MXCSR))
#define X86_SLOT_FTW ((uint32_t)(offsetof(X86CpuState, fx) + 4u))
#define X86_SLOT_MM(r) ((uint32_t)(offsetof(X86CpuState, fx) + X86_FX_ST + 16u * ((unsigned)(r) & 7u)))
#define X86_SLOT_XMM(r) ((uint32_t)(offsetof(X86CpuState, fx) + X86_FX_XMM + 16u * (unsigned)(r)))
#define X86_SLOT_YMMH(r) ((uint32_t)(offsetof(X86CpuState, ymmh) + 16u * (unsigned)(r)))
#define X86_SLOT_XTMP ((uint32_t)offsetof(X86CpuState, xtmp))
// The 16-byte slots counted as XMM registers are (X86_SLOT_XMM(r)): the upper half of YMMr is
// X86_SSE_REG_YMMH + r, xtmp X86_SSE_REG_XTMP, the first slots of the scratch the ones after it.
enum { X86_SSE_REG_YMMH = 22, X86_SSE_REG_XTMP = 38, X86_SSE_REG_SCRATCH = 39 };
// Where a VEX instruction puts its third vector operand (the mask of VBLENDVPS, the other source
// of FMA), 32 bytes: the scratch after the second operand's upper half (lift_avx.c).
#define X86_SLOT_VEX_THIRD ((uint32_t)offsetof(X86CpuState, scratch) + 32u)
#define X86_SLOT_SCRATCH ((uint32_t)offsetof(X86CpuState, scratch))
#define X86_SLOT_X87_OUTCOME X86_SLOT_SCRATCH // x86_x87_value_helper's
#define X86_SLOT_FCW ((uint32_t)(offsetof(X86CpuState, fx) + X86_FX_FCW))
#define X86_SLOT_FSW ((uint32_t)(offsetof(X86CpuState, fx) + X86_FX_FSW))
#define X86_SLOT_FOP ((uint32_t)(offsetof(X86CpuState, fx) + 6u))
#define X86_SLOT_FDP ((uint32_t)(offsetof(X86CpuState, fx) + 16u))
#define X86_SLOT_FIP ((uint32_t)(offsetof(X86CpuState, fx) + X86_FX_FIP))

// Whether the guest may load `selector` into segment register `index` (X86CpuState.selectors; CS by
// a far branch): the base it gives the segment, or X86_SEGMENT_REFUSED, for which the instruction
// raises #GP naming the selector: IR_TRAP_GENERAL with the info X86_TRAP_SELECTOR, whose error code
// x86_cpu_exit takes from the scratch, where this left it.
#define X86_SEGMENT_REFUSED (UINT64_C(1) << 63)
#define X86_TRAP_SELECTOR (UINT64_C(1) << 32)
uint64_t x86_cpu_segment(X86CpuState *s, unsigned index, uint16_t selector);

// The base of FS (`index` 4) or GS (5) given by itself, as ARCH_SET_FS, ARCH_SET_GS and an x86-64
// CLONE_SETTLS do: the segment register has the null selector then, so that a TLS descriptor it named
// before no longer says its base.
void x86_cpu_set_base(X86CpuState *s, unsigned index, uint64_t base);
// The FS base a host keeps for the thread beside its state: one that is not the state's was given so.
void x86_cpu_thread_tls(X86CpuState *s, uint64_t tls);

// How many of the 16 vector registers the guest's code sees now: FXSAVE, XSAVE and what restores
// their images leave the others, and their places in the image, alone in 32-bit code.
static inline unsigned x86_cpu_vector_registers(const X86CpuState *s) { return s->compat ? 8 : 16; }

// The layout for the IR (IrGuest).
extern const IrGuest x86_ir_guest;

// The helpers of the x86-64 front end by number (IrHelper.id; lift.c). A number is never reused:
// code made ahead of time calls helpers by it.
enum {
    X86_HELPER_RCL = 1,
    X86_HELPER_RCR = 2,
    X86_HELPER_CPUID = 3,
    X86_HELPER_RDTSC = 4,
    X86_HELPER_SSE = 5,
    X86_HELPER_X87 = 6,
    X86_HELPER_X87_STORE = 7,
    X86_HELPER_SSE_EXACT = 8,
    X86_HELPER_AVX = 9,          // avx.h: permutations across lanes, XRSTOR
    X86_HELPER_AVX_SCRATCH = 10, // avx.h: XSAVE's image, XGETBV, masked stores (writes only the scratch)
    X86_HELPER_VENDOR_AMD = 11,  // whether the guest's CPU is AMD's (x86_cpu_vendor), when the code runs
    X86_HELPER_SEGMENT = 12,     // what a selector names (x86_cpu_segment)
    X86_HELPER_BCD = 13,         // DAA, DAS, AAA, AAS, AAM and AAD (bcd.h)
    X86_HELPER_X87_VALUE = 14, // x87.h, "Values"
    X86_HELPER_ENTER = 15,     // the frame pointers a nested ENTER copies out of its own pushes (lift.c)
    X86_HELPER_COUNT
};
extern const IrHelper *const x86_ir_helpers[X86_HELPER_COUNT];

// The trap, error code, CR2 (the address of a page fault) and RF of the signal frame for the trap that
// stopped the state (X86_EXIT_TRAP), into the registers saved from it.
void x86_cpu_trap_context(const X86CpuState *s, GuestContext *ctx);

// A state as a new thread's would be: registers 0, the x87 and SSE control words at their reset
// values (FCW 0x37f, MXCSR 0x1f80), RFLAGS 0x202.
void x86_cpu_state_init(X86CpuState *s, const X86CpuEnv *env);
// Binds the execution environment without resetting architectural registers.
void x86_cpu_state_set_env(X86CpuState *s, const X86CpuEnv *env);
// The XSAVE area an engine of the IR keeps a thread's vector registers in (GuestContext.xsave):
// the legacy area, the header and AVX's upper halves at 576, the standard format's place.
enum { X86_CPU_XSAVE_BYTES = 832 };

// The XSAVE components the IR's state keeps for a guest of `cpu` in an area of `size` bytes
// (GuestContext.xsave_features): x87 and SSE, and AVX where the model's XCR0 has it and the area
// takes it.
uint64_t x86_cpu_xsave_features(const GuestCpuModel *cpu, size_t size);

// Atomically restores a snapshot thread's full architectural state (GPR/RIP/RFLAGS/XSAVE +
// fs_base/gs_base) into `xsave` (`xsave_size` bytes: X86_CPU_XSAVE_BYTES, or 576 for an engine
// without AVX) and binds `env`, trimming host-only XSTATE_BV bits the model lacks.
// Returns 0 on success or a negative Linux errno.
int x86_cpu_state_restore(X86CpuState *s, GuestContext *ctx, unsigned char *xsave, size_t xsave_size,
                          const X86CpuEnv *env, const GuestAbi *abi, const unsigned char *encoded,
                          size_t encoded_size, uint64_t fs_base, uint64_t gs_base);

uint64_t x86_cpu_state_rflags(const X86CpuState *s);
void x86_cpu_state_set_rflags(X86CpuState *s, uint64_t rflags);

// The state to and from GuestContext: the general registers, RIP and RFLAGS, and the x87 and SSE
// state from and to the legacy region of ctx->xsave (when it has one of at least 512 bytes;
// saving also marks both components present in its XSAVE header, and loading takes a component
// its header marks absent as in its initial state, as XRSTOR does: x87 as FNINIT leaves it, the
// XMM registers zero; MXCSR whatever). The segment bases are not in
// GuestContext: the engine keeps them with the thread (arch_prctl).
void x86_cpu_state_save(const X86CpuState *s, GuestContext *ctx);
void x86_cpu_state_load(X86CpuState *s, const GuestContext *ctx);

// Runs one block with the interpreter and says how it left (exit_kind, exit_info; rip is where the
// guest goes on, or the faulting instruction's). Returns an X86ExitKind, or -1 when the
// interpreter has no memory for the block.
int x86_cpu_run_block(X86CpuState *s, IrInterp *in, const IrBlock *b, const IrMemory *mem);

// The same for a block that left by `exit` (ir_interp_run's, or ir_interp_abandon's when the
// direct path faulted on the host).
int x86_cpu_exit(X86CpuState *s, const IrExit *exit);
// How often a thread's compiled code met what it assumes not to be so (x86_cpu_misfit).
typedef struct X86Misfits {
    uint64_t last; // when, in blocks the thread had run
    uint32_t held; // for how many blocks of x87 code not to assume, the last time
} X86Misfits;
// Compiled code left an instruction to the interpreter (IR_TRAP_RETRY) after the thread's `blocks`th
// block. That costs as much as assuming saves in some dozens of blocks: where it was so again soon
// after, blocks go on in their full versions (x87_hold), each time for longer.
void x86_cpu_misfit(X86CpuState *s, X86Misfits *m, uint64_t blocks);

// An instruction that cannot be fetched whole (IR_TRAP_FETCH) is a page fault at the first byte
// that cannot be executed, exit_info[2], which x86_cpu_exit reports as though nothing were mapped
// there: the worker, which has the memory, says with x86_cpu_fetch_fault what is (`access`: -1
// for nothing, else the mapping's GUEST_READ, GUEST_WRITE and GUEST_EXEC bits, core's
// guest_memory_access_at). x86_cpu_fetch_faulted says whether the exit was one.
int x86_cpu_fetch_faulted(const X86CpuState *s);
void x86_cpu_fetch_fault(X86CpuState *s, int access);

#endif
