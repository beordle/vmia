#ifndef ELF_RUNTIME_ARCH_AARCH32_LIFT_H
#define ELF_RUNTIME_ARCH_AARCH32_LIFT_H

// The AArch32 front end of the SSA IR (arch/ir/ir.h): lifts A32 and T32 (Thumb-2) instructions of a
// compat program into an IrBlock over AArch64CpuState (arch/aarch64/cpu_state.h), whose layout the
// architecture's mapping gives (R0..R12 the low halves of X0..X12, SP X13, LR X14; NZCV n, z, c, v;
// GE, Q and TPIDRURO in fields of their own). refactor/58-aarch32.md, section 3.
//
// The program counter is a key, not an address: bit 0 is the T bit (Thumb), as an interworking
// address has it, and bits 32..39 hold ITSTATE when the next instruction is inside an IT block (0
// elsewhere, and always in A32). A block is lifted for one key, so A32 and T32 blocks at one
// address are two blocks, and a block that starts in the middle of an IT block knows the
// conditions of what it lifts; every exit of a block (a jump, a branch, a trap, a fault's precise
// pc: IrBlock.insn_pc) names a key. ranges[] hold addresses (what the code is), pc the key.
// A block's values are 32 bits wide; it keeps the upper halves of X0..X14 zero.

#include "../aarch64/lift.h"
#include "../ir/ir.h"

#include <stddef.h>
#include <stdint.h>

enum {
    AARCH32_KEY_T = 1,      // bit 0: Thumb
    AARCH32_KEY_IT_SHIFT = 32,
};

static inline uint64_t aarch32_key(uint32_t address, int thumb, unsigned itstate) {
    return thumb ? (uint64_t)((address & ~1u) | 1u) | (uint64_t)(itstate & 0xffu) << AARCH32_KEY_IT_SHIFT
                 : (uint64_t)address;
}
static inline uint32_t aarch32_key_address(uint64_t key) { return (uint32_t)key & ~1u; }
static inline int aarch32_key_thumb(uint64_t key) { return (int)(key & 1u); }
static inline unsigned aarch32_key_itstate(uint64_t key) { return (unsigned)(key >> AARCH32_KEY_IT_SHIFT) & 0xffu; }

// The AArch32 guest's IR description: the same state as aarch64_ir_guest, its own names and
// helpers (arch/aarch32/cpu_state.c).
enum {
    AARCH32_HELPER_DSP = 0, // aarch32_dsp_op: a, b, c = operation | GE << 8 | its field << 16
    // 1, 2, 3: AArch64's AARCH64_HELPER_FP_OP, _SIMD_OP and _CRC32, under their own numbers: VFP's
    // arithmetic is AArch64's scalar floating point, as FPSCR's controls are FPCR's.
    AARCH32_HELPER_NEON = 4, // an AArch64 word (a) under Advanced SIMD's "standard FPSCR value"
    AARCH32_HELPER_VCVT,     // a = a value, b = AARCH32_VCVT_*: VFP's conversions to and from integers
    AARCH32_HELPER_COUNT,
};
// AARCH32_HELPER_VCVT's b: the direction, the float's size, the integer's (16 or 32 bits) and
// signedness, the fraction bits (fixed point) and the rounding (aarch64_fp_to_fixed's).
enum {
    AARCH32_VCVT_TO_INT = 1u << 0,
    AARCH32_VCVT_DOUBLE = 1u << 1,
    AARCH32_VCVT_UNSIGNED = 1u << 2,
    AARCH32_VCVT_INT16 = 1u << 3,
    AARCH32_VCVT_FBITS_SHIFT = 8,    // 8 bits
    AARCH32_VCVT_ROUNDING_SHIFT = 16, // 3 bits
};
extern const IrHelper *const aarch32_ir_helpers[AARCH32_HELPER_COUNT];
extern const IrGuest aarch32_ir_guest;

struct AArch64CpuState;
struct IrExit;
// What the exit `e` of an AArch32 block means for the thread, as aarch64_cpu_exit (the signal, its
// code and address in exit_info), with AArch32's alignment faults and instruction addresses.
int aarch32_cpu_exit(struct AArch64CpuState *s, const struct IrExit *e);

// AT_HWCAP and AT_HWCAP2 of an AArch32 program (arm64's compat hwcaps): what this front end executes.
// AT_PLATFORM is AARCH32_PLATFORM, arm64's COMPAT_ELF_PLATFORM.
#define AARCH32_PLATFORM "v8l"
uint64_t aarch32_hwcap(void);
uint64_t aarch32_hwcap2(void);

// Lifts the block at key `pc`. Bytes come from `src` by address (no T bit). Options as AArch64's:
// max_insns (0: AARCH64_LIFT_MAX_INSNS) and no_optimize; superblock and stop_at_call are ignored.
// 0, or -1 without memory.
int aarch32_lift_block(IrBlock *b, uint64_t pc, const AArch64LiftSource *src, const AArch64LiftOptions *options);

// The DSP operations of aarch32_dsp_op (AARCH32_HELPER_DSP), as they are numbered in `c`. The
// helper returns the 32-bit result, GE in bits 32..35 and Q (set by this operation) in bit 36.
enum {
    // Parallel add/subtract: family * 8 + kind. Family: 0 S, 1 Q, 2 SH, 3 U, 4 UQ, 5 UH; kind:
    // 0 ADD16, 1 ASX, 2 SAX, 3 SUB16, 4 ADD8, 7 SUB8.
    A32_DSP_PARALLEL = 0,
    A32_DSP_SEL = 48,
    A32_DSP_QADD, A32_DSP_QSUB, A32_DSP_QDADD, A32_DSP_QDSUB,
    A32_DSP_SSAT,   // field: the saturate bit position minus one (1..32 bits)
    A32_DSP_USAT,   // field: the bit count (0..31)
    A32_DSP_SSAT16, // field: bits minus one
    A32_DSP_USAT16, // field: bits
    A32_DSP_USAD8,
    A32_DSP_COUNT,
};
uint64_t aarch32_dsp(uint32_t a, uint32_t b, uint32_t op, uint32_t ge, uint32_t field);

#endif
