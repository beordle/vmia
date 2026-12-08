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
//     guest's RSP in r11 for it, the one rewrite that costs instructions for its fixup (but in the
//     variants with window words below, which read [rbp] before they set RSP). A chunked
//     window's table load for a stack pointer past the guest's 47 bits (mov rsp, r) faults in the
//     table's guard with none, and ends the process; the CPU would fault at the stack's first use.
//
// Hosts whose GS is their own thread block (Windows' TEB) have two variants of a linear window,
// which find the base in the thread block's window words (shadow_abi.h, X86_WINDOW_WORD_*) and the
// thread's state through GS as outside a window:
//   - X86_WINDOW_SLOT: memory operands go the chunked window's way, the delta the base loaded from
//     its word.
//   - X86_WINDOW_REG: r15 holds the base while translated code runs, and the guest's r15 waits in
//     its word, which the dispatcher fills and empties (x86_window_reg_slot). [base + disp] becomes
//     [r15 + base + disp], [index * scale + disp32], [disp32] and a RIP-relative operand whose guest
//     address is a disp32 take r15 for their base: no instruction more. [base + index * scale + disp]
//     makes the base a host address in place (lea, then ~r15 + 1 back) where the instruction names it
//     nowhere else, else goes through a register held in a window word. Where RSP or a string
//     instruction needs the base, r15 stands in for rdgsbase. An instruction that names r15 as a
//     general register (window.c, all_gpr_fields: which ModRM, VEX.vvvv and opcode fields do)
//     takes its word in r15's place where it has a memory form that does the same (mov rax, r15;
//     add r15, 8; push r15), the guest's r15 in r15 itself where it addresses no guest memory
//     (lea r15, [rax + 1]), or else runs with another register in r15's place (r8 to r11 or r14,
//     held in a window word meanwhile), loaded from the word and stored back where it may write it
//     (x86_window_r15_plan). Faults: X86_RESTORE_HOLD and X86_RESTORE_UNBASE put back what these
//     hold; the guest's r15 is its word until the instruction has run.
// These hosts build an exception frame on the thread's stack right below RSP, so in both variants the
// registers the mode borrows around an access to the guest's memory (ENTER, LEAVE, RSP as a value,
// string instructions, XLAT, MOV moffs, MASKMOVDQU) wait in the window words (X86_WINDOW_WORD_HOLD*),
// not in slots below the red zone as the GS and chunked windows keep them; RSP as a value runs on the
// guest's RSP in one borrowed register and sets RSP from it, and LEAVE reads [rbp] into r11 while RSP
// is the guest's, then sets RSP and RBP.

#include <stdint.h>

#include "../window.h"
#include "shadow_emit_internal.h"

// mov reg, fs:[x86_window_state_offset]: the thread's state, in place of the thread block that
// GS points to outside the mode.
void x86_window_load_thread_state(X86Emit *e, unsigned reg);

// Whether the mode addresses guest memory by adding a delta in a register (a chunked window's
// chunk's, a slot window's base, a reg window's r15) rather than with a gs: prefix.
static inline int x86_window_by_delta(const X86Emit *e) {
    return e->window == X86_WINDOW_CHUNKED || e->window == X86_WINDOW_SLOT || e->window == X86_WINDOW_REG;
}

// X86_WINDOW_REG: mov r, gs:[window_slot + word], or with `store` the other way (shadow_abi.h,
// X86_WINDOW_WORD_*). Touches no flags.
void x86_window_word(X86Emit *e, int store, unsigned r, int32_t word);

// X86_WINDOW_REG: what a guest instruction that names r15 as a general register takes. NONE: it
// does not. MEMORY: `bytes` (`length` of them) is it with r15's window word for its r/m operand,
// which it reads and writes as it would r15, all else the same (`zero_high`: then the word's high
// half is to be cleared, as a 32-bit result clears a register's). DIRECT: it accesses none of the
// guest's memory and reads no RSP as a value, and runs as it is with the guest's r15 in r15 (from
// its word, the base again after). RENAMED: `bytes` (`decoded`) is it with `tmp` in r15's place,
// which runs with the guest's r15 in tmp as any other instruction does in the mode, tmp's own value
// held meanwhile; with `base_only`, r15 is in its guest memory operand's address and nothing else
// (its base, its index or both), and tmp may take the whole address. `writes`: it may write r15;
// `loads` (DIRECT, RENAMED): it reads it (else it sets it whole).
enum { X86_R15_NONE, X86_R15_MEMORY, X86_R15_DIRECT, X86_R15_RENAMED };
typedef struct {
    int how;
    int writes;
    int loads;
    int zero_high;
    size_t length;
    int base_only;
    unsigned tmp;
    unsigned char bytes[15];
    X86Decoded decoded;
} X86R15Plan;
void x86_window_r15_plan(const X86Emit *e, const unsigned char *raw, const X86Decoded *d, X86R15Plan *plan);

// Emits the instruction with its memory operand [base + index * 2^scale + displacement] (index -1:
// none, never RSP), all else as it is but its segment and address-size prefixes, which the caller
// has taken care of: X86_OPERAND_KEEP the displacement as encoded (with a base now, where it had
// none), X86_OPERAND_DISP32 `disp`, X86_OPERAND_NONE none. Its REX, VEX, XOP or EVEX prefix takes the
// registers' high bits (a two-byte VEX becoming three). 0, with nothing emitted, where it cannot be:
// it would need a REX it cannot have (a byte register AH to BH), or be longer than 15 bytes.
enum { X86_OPERAND_KEEP, X86_OPERAND_DISP32, X86_OPERAND_NONE };
int x86_window_emit_operand(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned base, int index,
                            unsigned scale, int disp_mode, int32_t disp);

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
