#ifndef ELF_RUNTIME_ARCH_X86_64_WINDOW_H
#define ELF_RUNTIME_ARCH_X86_64_WINDOW_H

// The x86-64 translator's window mode (X86TranslateRequest.window), which emits code for a guest
// window as arch/window.h has it. On x86-64 the base is the GS base, which the host sets to the
// window's base on each thread of the process before it runs translated code (rdgsbase in
// translated code needs FSGSBASE); translated code finds the thread's state through the host's FS
// instead (x86_window_state_offset).
//
//   - A memory operand of a guest instruction gets a gs: prefix; a RIP-relative one names its guest
//     address absolutely, or, beyond a disp32's reach, through a register (X86_WINDOW_FAR). LEA,
//     which accesses nothing, stays as it is.
//   - RSP holds the host address of the guest's stack pointer (arch/window.h): where an instruction
//     reads it as a value or sets it from one, RSP and the base are converted with rdgsbase, NOT and
//     LEA, which touch no flags. Arithmetic on RSP itself with 64-bit operands (sub rsp, imm;
//     and rsp, -16; lea rsp, [rsp + index + disp]) runs on the host address: its result is right,
//     its flags those of the host address, which the guest does not read (not checked). A narrower
//     one (add esp, 8; lea esp, [rsp + 8]; lea rsp, [esp + 8]) would cut the host address: it runs
//     on the guest's RSP in a borrowed register, from which RSP is set again, as does LEA into RSP
//     from another base. LEA from RSP into another register reads RSP as a value (the guest's).
//   - A string instruction addresses ES:RDI, which takes no prefix: RDI is a host address while it
//     runs, and the guest's again after.
//   - 32-bit code, a string instruction with 32-bit addresses (67: EDI cannot hold the host address
//     of its destination, which takes no prefix) and ENTER with a 16-bit operand (which compilers do
//     not emit) raise SIGILL.
//   - Faults (arch/window.h): each access made while the mode has a guest register borrowed, or
//     made a host address, gets a fault fixup that puts it back (window.c, Held). LEAVE keeps the
//     guest's RSP in r11 for it, the one rewrite that costs instructions for its fixup. A chunked
//     window's table load for a stack pointer past the guest's 47 bits (mov rsp, r) faults in the
//     table's guard with none, and ends the process; the CPU would fault at the stack's first use.

#include <stdint.h>

#include "../window.h"
#include "shadow_emit_internal.h"

// mov reg, fs:[x86_window_state_offset]: the thread's state, in place of the thread block that
// GS points to outside the mode.
void x86_window_load_thread_state(X86Emit *e, unsigned reg);

// Whether the mode addresses guest memory by adding a delta in a borrowed register (a chunked
// window's chunk's, a slot window's base) rather than with a gs: prefix.
static inline int x86_window_by_delta(const X86Emit *e) {
    return e->window == X86_WINDOW_CHUNKED || e->window == X86_WINDOW_SLOT;
}

// reg = the guest's stack pointer + disp, from RSP (reg is not RSP); touches no flags.
void x86_window_guest_rsp(X86Emit *e, unsigned reg, int32_t disp);

// reg = the guest's address of host address reg, with `scratch` (neither is RSP) taken for it;
// touches no flags.
void x86_window_subtract_base(X86Emit *e, unsigned reg, unsigned scratch);

// reg = the host address of guest address reg, the same way.
void x86_window_to_host(X86Emit *e, unsigned reg, unsigned scratch);

// A chunked window's tables (arch/window.h), which GS points to: r = the delta of the chunk of the
// address in r (r is not RSP), from the delta table, or with `reverse` from the reverse table (r a
// host address). Touches no flags; a guest address no chunk has faults in the table's guard.
// X86_WINDOW_SLOT has one delta for every address: the base at gs:[window_slot] (its negation with
// `reverse`), and no index.
void x86_window_chunk_delta(X86Emit *e, unsigned r, int reverse);
// The same in its two steps: r = the chunk (its index in the table), then r = the table's entry,
// the instruction that may fault.
void x86_window_chunk_index(X86Emit *e, unsigned r);
void x86_window_chunk_load(X86Emit *e, unsigned r, int reverse);
// r = the delta of the chunk of `guest`, an address the translation knows.
void x86_window_chunk_entry(X86Emit *e, unsigned r, uint64_t guest);

// A chunked window's instruction with a guest memory operand (X86_WINDOW_CHUNKED_OPERAND), from
// shadow_emit.c: the operand's guest address, then its host address, in borrowed registers, and
// the instruction with the host address for its operand.
void x86_emit_chunked_operand(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip);

// The instruction with `base` (a register it does not name) as the whole address of its memory
// operand, from shadow_emit.c; a linear window's with gs:.
void x86_emit_with_base(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned base);

// Emits a guest instruction that does not branch, as the mode wants it: what emit_plain emits
// otherwise, but for its memory operand, its reads and writes of RSP as a value and its string
// addressing. X86_WINDOW_PLAIN: it needs nothing of the mode, and goes as it is.
typedef enum {
    X86_WINDOW_PLAIN = 0,
    X86_WINDOW_EMITTED,
    X86_WINDOW_FAR,         // a RIP-relative operand beyond a disp32: the caller addresses it through a
                            // register, with gs: (emit_far_rip_rel)
    X86_WINDOW_CHUNKED_OPERAND, // a chunked window's memory operand: the caller emits it with
                            // x86_emit_chunked_operand
    X86_WINDOW_UNSUPPORTED, // the caller raises SIGILL at it
} X86WindowResult;
X86WindowResult x86_window_emit(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip);

#endif
