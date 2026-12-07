#ifndef ELF_RUNTIME_ARCH_AARCH64_DECODE_H
#define ELF_RUNTIME_ARCH_AARCH64_DECODE_H

// The AArch64 front end (refactor/32-no-jit.md, section 4.5): what one guest instruction is to the
// engine, decided once, for both back ends: the translator (shadow_emit.c), which writes host
// code for it, and the threaded tier (threaded.c), which writes an operation for it. Its only
// inputs are the instruction, its pc and the instruction set the guest is held to; what it decides
// does not depend on the window a page is translated for (a back end applies that).
//
// The classification is the translator's own, as it was: the kinds below are the ways
// shadow_emit.c's translate_insn went, in its order, and RegPlan the registers each names
// (which the translator wraps when one is virtual). The front end does not rewrite anything.

#include "../../abi/isa_policy.h"
#include "../../abi/cpu_model.h"

#include <stdint.h>

// How an instruction uses one of its register fields (RegPlan).
enum { RU_NONE = 0, RU_READ = 1, RU_WRITE = 2, RU_RW = 3 };

typedef struct {
    unsigned shift;
    unsigned reg;
    unsigned access;
} RegField;

// The general registers an instruction names, but the zero register and SP (field 31), with how
// it uses each.
typedef struct {
    RegField fields[4];
    unsigned count;
} RegPlan;

// The addressing forms of a load or store (shadow_emit.c, "Guest windows").
typedef enum {
    WINDOW_UNSIGNED, // LDR, STR and their kinds, an unsigned offset
    WINDOW_IMM9,     // LDUR, LDTR and the pre- and post-indexed LDR, STR (bits 11:10)
    WINDOW_REGISTER, // LDR, STR, a register offset
    WINDOW_PAIR,     // LDP, STP, LDNP, STNP, LDPSW
    WINDOW_RCPC,     // LDAPUR, STLUR
    WINDOW_STRUCT,   // LD1..LD4, ST1..ST4, LDnR
    WINDOW_PLAIN,    // the rest: [Xn] alone (exclusives, acquire and release, atomics)
} WindowForm;

typedef enum {
    AARCH64_DECODED_ILLEGAL,     // the guest's CPU lacks it (insn_isa.h, forbid): SIGILL
    AARCH64_DECODED_LEGACY,      // a hint the guest's CPU lacks: a NOP
    AARCH64_DECODED_LSE_EMULATE, // an LSE atomic the host lacks, or a CASP of the engine's registers
    AARCH64_DECODED_NOTHING,     // no effect at all (a result to the zero register)
    AARCH64_DECODED_NOP,         // a prefetch or a cache clean: no effect for the guest
    AARCH64_DECODED_COPY,        // runs as it is
    AARCH64_DECODED_PLAIN,       // runs as it is, on the registers of `plan`
    AARCH64_DECODED_DATA_SP,     // ADD, SUB (immediate, extended register), logical immediate: `plan`;
                                 // it may read SP as a value or set it from one (`logical`)
    AARCH64_DECODED_ADR,         // ADR, ADRP: rd = `address`
    AARCH64_DECODED_B,           // `target`
    AARCH64_DECODED_BL,
    AARCH64_DECODED_BCOND,       // B.cond, BC.cond
    AARCH64_DECODED_CBZ,         // CBZ, CBNZ
    AARCH64_DECODED_TBZ,         // TBZ, TBNZ
    AARCH64_DECODED_BR,          // BR, BLR, RET: through rn
    AARCH64_DECODED_BLR,
    AARCH64_DECODED_RET,
    AARCH64_DECODED_SVC,         // SVC #0
    AARCH64_DECODED_TRAP,        // to the engine: `trap`, an FN_TRAP_* kind
    AARCH64_DECODED_BARRIER,     // DSB (`isb` clear) or ISB
    AARCH64_DECODED_READ_TLS,    // MRS TPIDR_EL0 (rd 31: NOTHING)
    AARCH64_DECODED_WRITE_TLS,   // MSR TPIDR_EL0
    AARCH64_DECODED_READ_VALUE,  // MRS of CTR_EL0 or an ID register: rd = `value`
    AARCH64_DECODED_IC_IVAU,
    AARCH64_DECODED_DC_ZVA,
    AARCH64_DECODED_LITERAL,     // LDR literal (not PRFM) from `address`
    AARCH64_DECODED_MEM,         // a load or store at [Xn] of `form`, `plan`, `writeback`
    AARCH64_DECODED_SVE_SME,     // SVE or SME: as it is, but a trap in a window
} AArch64DecodedKind;

typedef struct {
    AArch64DecodedKind kind;
    uint32_t insn;
    uint64_t pc;
    unsigned rd, rn, rm, ra; // the fields at bits 0, 5, 16 and 10
    RegPlan plan;
    uint64_t target;  // B, BL, B.cond, CBZ, TBZ
    uint64_t address; // ADR, LDR literal
    uint64_t value;   // READ_VALUE
    unsigned trap;    // TRAP: FN_TRAP_*
    int logical;      // DATA_SP: a logical immediate
    int isb;          // BARRIER
    WindowForm form;  // MEM
    int writeback;    // MEM: the base register is written back
} AArch64Decoded;

// Decodes `insn`, at guest pc `pc`, for a guest held to `isa` (NULL: none) whose CPU model is
// `cpu` (NULL: the armv8 baseline; what MRS of an ID register reads).
void aarch64_decode(uint32_t insn, uint64_t pc, const GuestIsaPolicy *isa, const GuestCpuModel *cpu,
                    AArch64Decoded *out);

// The bytes an LD1..LD4, ST1..ST4 or LDnR (multiple or single structures) transfers, which its
// post-index with no register adds; 0 for an encoding that does not exist.
unsigned aarch64_struct_bytes(uint32_t insn);

static inline int64_t aarch64_sign_extend(uint64_t val, unsigned bits) {
    uint64_t sign = UINT64_C(1) << (bits - 1);
    return (int64_t)((val ^ sign) - sign);
}

#endif
