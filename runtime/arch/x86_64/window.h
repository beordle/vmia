#ifndef ELF_RUNTIME_ARCH_X86_64_WINDOW_H
#define ELF_RUNTIME_ARCH_X86_64_WINDOW_H

// The x86-64 translator's window mode (X86TranslateRequest.window), which emits code for a guest
// window as arch/window.h has it. On x86-64 the base is the GS base, which the host sets to the
// window's base on each thread of the process before it runs translated code (rdgsbase in
// translated code needs FSGSBASE); translated code finds the thread's state through the host's FS
// instead (x86_window_state_offset).
//
//   - A memory operand of a guest instruction gets a gs: prefix; a RIP-relative one names its guest
//     address absolutely. LEA, which accesses nothing, stays as it is.
//   - RSP holds the host address of the guest's stack pointer (arch/window.h): where an instruction
//     reads it as a value or sets it from one, RSP and the base are converted with rdgsbase, NOT and
//     LEA, which touch no flags. Arithmetic on RSP itself (sub rsp, imm; and rsp, -16) runs on the
//     host address: its result is right, its flags those of the host address, which the guest does
//     not read (not checked).
//   - A string instruction addresses ES:RDI, which takes no prefix: RDI is a host address while it
//     runs, and the guest's again after.
//   - 32-bit code, a string instruction with 32-bit addresses (67: EDI cannot hold the host address
//     of its destination, which takes no prefix) and ENTER with a 16-bit operand (which compilers do
//     not emit) raise SIGILL.

#include <stdint.h>

#include "../window.h"
#include "shadow_emit_internal.h"

// Where a thread's state pointer is, from the host's FS base: an initial-exec thread-local the
// host keeps pointed at the state of the thread that runs (set by the host before it translates
// anything in the mode).
extern int32_t x86_window_state_offset;

// mov reg, fs:[x86_window_state_offset]: the thread's state, in place of the thread block that
// GS points to outside the mode.
void x86_window_load_thread_state(X86Emit *e, unsigned reg);

// reg = the guest's stack pointer + disp, from RSP (reg is not RSP); touches no flags.
void x86_window_guest_rsp(X86Emit *e, unsigned reg, int32_t disp);

// reg -= the window's base, with `scratch` (neither is RSP) taken for it; touches no flags.
void x86_window_subtract_base(X86Emit *e, unsigned reg, unsigned scratch);

// Emits a guest instruction that does not branch, as the mode wants it: what emit_plain emits
// otherwise, but for its memory operand, its reads and writes of RSP as a value and its string
// addressing. X86_WINDOW_PLAIN: it needs nothing of the mode, and goes as it is.
typedef enum {
    X86_WINDOW_PLAIN = 0,
    X86_WINDOW_EMITTED,
    X86_WINDOW_UNSUPPORTED, // the caller raises SIGILL at it
} X86WindowResult;
X86WindowResult x86_window_emit(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip);

#endif
