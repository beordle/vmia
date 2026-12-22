#ifndef ELF_RUNTIME_ARCH_ARM_CPU_STATE_H
#define ELF_RUNTIME_ARCH_ARM_CPU_STATE_H

// The ARM (AArch32) guest's state as the IR tiers keep it: the structure the IR's GET and PUT read
// and write at fixed offsets (arm_ir_guest). Meets GuestContext (abi/arm/context.h) at safe points.
//
// The program counter carries the execution state (arm_pc): what an instruction means depends on
// its address, on whether the CPU is in Thumb state and on its place in an IT block, so all three
// are the key a block is found by. No other slot holds them, and a block that leaves anywhere,
// also in the middle of an IT block, leaves with the state it needs to go on.

#include "../ir/ir.h"
#include "../ir/ir_interp.h"
#include "../../abi/arm/context.h"
#include "../../abi/cpu_model.h"

#include <stddef.h>
#include <stdint.h>

// Bit 0 is Thumb state, as in an address BX takes; bits 39:32 are ITSTATE.
static inline uint64_t arm_pc(uint32_t address, int thumb, unsigned itstate) {
    return (uint64_t)(address & ~1u) | (thumb ? 1u : 0u) | (uint64_t)(itstate & 0xffu) << 32;
}
static inline uint32_t arm_pc_address(uint64_t pc) { return (uint32_t)pc & ~1u; }
static inline int arm_pc_thumb(uint64_t pc) { return (int)(pc & 1u); }
static inline unsigned arm_pc_itstate(uint64_t pc) { return (unsigned)(pc >> 32) & 0xffu; }

// FPSCR: the condition flags are slots of their own (fn, fz, fc, fv).
enum {
    ARM_FPSCR_QC = 1u << 27,
    ARM_FPSCR_DN = 1u << 25,
    ARM_FPSCR_FZ = 1u << 24,
    ARM_FPSCR_RMODE_SHIFT = 22,
    // QC, AHP, DN, FZ, RMode, and the sticky exceptions (IDC, IXC .. IOC). Len and Stride (VFP's
    // short vectors) are not there, as on every ARMv8 CPU.
    ARM_FPSCR_WRITABLE = 0x0fc0009f,
};

typedef struct ArmCpuEnv {
    const GuestCpuModel *cpu;
    uint64_t (*cntvct)(void *ctx);
    uint64_t cntfrq; // counter frequency in Hz (0: 1 GHz)
    void *ctx;
} ArmCpuEnv;

typedef enum {
    ARM_EXIT_MISS = 0,
    ARM_EXIT_SYSCALL,
    ARM_EXIT_TRAP,
} ArmExitKind;

typedef struct ArmCpuState {
    uint64_t r[16]; // zero-extended, so that a register is an address as it stands; r[15] is unused
    uint64_t pc;    // arm_pc
    uint32_t n, z, c, v; // 0 or 1 each
    uint32_t q;          // 0 or 1 (saturation, sticky)
    uint32_t ge;         // 4 bits
    uint32_t fpscr;      // without its condition flags
    uint32_t tpidruro;   // the thread pointer (__ARM_NR_set_tls)
    uint32_t fn, fz, fc, fv; // FPSCR's condition flags, 0 or 1 each
    uint32_t tpidrurw, reserved0;
    _Alignas(16) uint64_t d[32]; // D0..D31: Qn is D2n and D2n+1, Sn a half of D(n/2)
    // Exclusive monitor (LDREX, STREX and their sizes).
    uint64_t excl_addr, excl_val;
    uint32_t excl_size; // 0: no reservation
    uint32_t reserved1;
    // IR scratch (never outlives an instruction): what LDM, STM, VLDn, VSTn move.
    _Alignas(16) unsigned char scratch[256];
    uint32_t exit_kind; // ArmExitKind
    uint32_t reserved2;
    uint64_t exit_info[4]; // signal, si_code, si_addr, the instruction
    const ArmCpuEnv *env;
} ArmCpuState;

#define ARM_SLOT(field) ((uint32_t)offsetof(ArmCpuState, field))
#define ARM_SLOT_R(n) ((uint32_t)(ARM_SLOT(r) + 8u * (unsigned)(n)))
#define ARM_SLOT_D(n) ((uint32_t)(ARM_SLOT(d) + 8u * (unsigned)(n)))
#define ARM_SLOT_S(n) ((uint32_t)(ARM_SLOT(d) + 4u * (unsigned)(n))) // little-endian hosts

// Helpers by number (IrHelper.id): code made ahead of time calls them so; numbers are kept.
enum {
    ARM_HELPER_NEON = 0,     // NEON data processing: a the instruction, in its A32 encoding
    ARM_HELPER_NEON_LOAD,    // VLD2..4: the scratch to the registers, a ARM_STRUCTURES
    ARM_HELPER_NEON_STORE,   // VST1..4: the registers to the scratch
    ARM_HELPER_VFP,          // VFP data processing without an IR form
    ARM_HELPER_PARALLEL,     // SADD16 and its kin: a, b, c the operation; the result, GE from bit 32
    ARM_HELPER_SATURATE,     // SSAT, USAT, QADD ..: the result, Q in bit 32
    ARM_HELPER_USAD8,
    ARM_HELPER_CRC32,        // a the accumulator, b the data, c its size and polynomial
    ARM_HELPER_COUNTER,      // CNTVCT (a 0), CNTFRQ (a 1)
    ARM_HELPER_COUNT,
};

// The operand of ARM_HELPER_NEON_LOAD and STORE: `registers` registers in all, from `d`, hold
// structures of `n` elements of 1 << size bytes, whose elements are `spacing` registers apart.
#define ARM_STRUCTURES(d, n, spacing, size, registers) \
    ((uint64_t)((d) | (n) << 8 | (spacing) << 12 | (size) << 16 | (registers) << 20))

// Saturations of ARM_HELPER_SATURATE (its c, with the width from bit 8).
enum {
    ARM_SAT_SSAT, ARM_SAT_USAT, ARM_SAT_SSAT16, ARM_SAT_USAT16, // a, to `width` bits
    ARM_SAT_QADD, ARM_SAT_QSUB, ARM_SAT_QDADD, ARM_SAT_QDSUB,   // a op b (doubled b)
};

extern const IrHelper *const arm_ir_helpers[ARM_HELPER_COUNT];
extern const IrGuest arm_ir_guest;

// What the helpers of neon.c compute; 0, or -1 for an encoding that is not an instruction.
int arm_neon_data(ArmCpuState *s, uint32_t insn);
int arm_vfp_data(ArmCpuState *s, uint32_t insn);

void arm_cpu_state_init(ArmCpuState *s, const ArmCpuEnv *env);
uint32_t arm_cpu_state_fpscr(const ArmCpuState *s);
void arm_cpu_state_set_fpscr(ArmCpuState *s, uint32_t fpscr);
void arm_cpu_state_save(const ArmCpuState *s, GuestContext *ctx);
void arm_cpu_state_load(ArmCpuState *s, const GuestContext *ctx);

// How a block left (ir_interp.h), as the engine takes it: exit_kind and exit_info.
int arm_cpu_exit(ArmCpuState *s, const IrExit *exit);

#endif
