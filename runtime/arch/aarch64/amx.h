#ifndef ELF_RUNTIME_ARCH_AARCH64_AMX_H
#define ELF_RUNTIME_ARCH_AARCH64_AMX_H

// Pure-C Apple Silicon AMX (0x00201000..0x002013ff) software emulator.
// Used on non-Apple hosts (Linux, Windows, Wasm) and in portable / --debug amx-emu mode.
// On Apple Silicon hosts, shadow_emit.c passes AMX through natively to hardware for full speed.

#include <stddef.h>
#include <stdint.h>

typedef struct AArch64AmxState {
    uint8_t x[8][64];
    uint8_t y[8][64];
    uint8_t z[64][64];
    uint8_t active;
} AArch64AmxState;

// A load's or a store's operand: the address below bit 56, and whether it is of two registers.
#define AARCH64_AMX_ADDRESS UINT64_C(0x00ffffffffffffff)
enum { AARCH64_AMX_PAIR_BIT = 62 };

// Whether an instruction reads (1) or writes (2) memory; 0 for neither. Of LDZI and STZI, which take
// one row whatever the pair bit, *pair is 0.
int aarch64_amx_memory(uint32_t insn, int *pair);

typedef int (*AArch64AmxMemRead)(void *ctx, uint64_t addr, void *dst, size_t len);
typedef int (*AArch64AmxMemWrite)(void *ctx, uint64_t addr, const void *src, size_t len);

// Execute one Apple AMX instruction (`(insn & 0xfffffc00u) == 0x00201000u`).
// `regs` is guest x0..x30 (31 entries). Returns 0 on success or -1 on memory fault.
int aarch64_amx_exec(AArch64AmxState *amx, uint32_t insn, const uint64_t regs[31],
                     AArch64AmxMemRead read_mem, AArch64AmxMemWrite write_mem, void *mem_ctx);

#endif
