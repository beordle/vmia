#ifndef ELF_RUNTIME_RECOMPILER_READING_H
#define ELF_RUNTIME_RECOMPILER_READING_H

// What the reading form of the recompiler's C (emit_c.h, RcEmitC.reading) is written against: the
// guest's memory at its own addresses, and by name what the function does not hold in C yet.

#include "recompiler/emitted.h"

#define mem8(a) (*(uint8_t *)(uintptr_t)(a))
#define mem16(a) (*(uint16_t *)(uintptr_t)(a))
#define mem32(a) (*(uint32_t *)(uintptr_t)(a))
#define mem64(a) (*(uint64_t *)(uintptr_t)(a))
#define mem128(a) (*(IrV128 *)(uintptr_t)(a))
static inline unsigned char *rc_at(uint64_t a) { return (unsigned char *)(uintptr_t)a; }

// The rest of the machine: the state's bytes for what is not a variable, and the environment the
// helpers are given.
extern unsigned char *const st;
extern RcEnv *const env;

// A register the function reads as it was entered without it being one of its parameters: the
// stack pointer, a register it saves in a cell somebody else can see, one no function writes.
uint64_t rc_entry_u64(uint32_t offset);
IrV128 rc_entry_v128(uint32_t offset);
#define rc_entry(name, offset) rc_entry_u64(offset)
#define rc_entry_vector(name, offset) rc_entry_v128(offset)

// Leaving for code that is not a function of the program, by address: a call, and a jump (which
// does not come back; its value is for `return`).
void rc_call(uint64_t pc);
uint64_t rc_jump(uint64_t pc);
IrV128 rc_jump_vector(uint64_t pc);
void rc_syscall(void);
void rc_trap(unsigned trap, uint64_t pc);

#endif
