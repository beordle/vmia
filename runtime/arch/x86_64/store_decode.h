#ifndef ELF_RUNTIME_ARCH_X86_64_STORE_DECODE_H
#define ELF_RUNTIME_ARCH_X86_64_STORE_DECODE_H

// The x86-64 stores a write watch can replay (arch/guest_store.h): instructions that write memory
// and do nothing else, which a JIT uses to write and patch its code. Integer MOV from a register
// or an immediate, MOVNTI, and the SSE moves of an XMM register or a part of one to memory, with
// any addressing form of 64-bit addressing, RIP-relative included. Everything else is refused, and
// the engine lets the instruction run again on a writable page (the way without replay): a
// segment override (but a window's gs:, X86StoreRegs.window), a 32-bit address size, LOCK, VEX and EVEX forms, read-modify-writes, string
// stores, PUSH, CALL and stores of the x87 and MMX registers.

#include "../guest_store.h"

#include <stddef.h>
#include <stdint.h>

// The registers the instruction ran with.
typedef struct {
    uint64_t gpr[16]; // rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8 to r15: ModRM's numbering
    uint64_t rip;     // the instruction's own address
    // xmm0 to xmm15, or NULL where the host does not give them: SSE stores are then refused.
    const unsigned char (*xmm)[16];
    // Code of a guest window (arch/x86_64/window.h): a gs: operand names the guest address it
    // computes, and gpr[4] is the guest's RSP. Elsewhere a segment override is refused.
    int window;
} X86StoreRegs;

// Decodes the instruction at `code`, of which `max` bytes are readable. 0 with *out filled
// (writeback -1), or -1 when it is not a store this decodes.
int x86_store_decode(const unsigned char *code, size_t max, const X86StoreRegs *regs, ArchStore *out);

#endif
