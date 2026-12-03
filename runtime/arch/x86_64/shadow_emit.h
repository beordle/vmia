#ifndef ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_H
#define ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_H

#include "shadow_abi.h"

#include <stddef.h>
#include <stdint.h>

_Static_assert(X86_TABLE_BITS == 16, "translated code indexes the table with 16-bit movzx");

// The lookup table's index and key for a guest RIP (shadow_abi.h); translated code computes the
// same (shadow_emit.c, emit_indirect_jump).
static inline size_t x86_table_index(uint64_t rip) {
    uint32_t low = (uint32_t)rip;
    return (size_t)((low + (__builtin_bswap32(low) & 0xffffu)) & 0xffffu);
}
static inline uint64_t x86_table_key(uint64_t rip) { return 0 - rip; }

typedef struct X86ThreadState {
    uint64_t fs_base;
    void *dispatch_sp;
    uint64_t scratch[4];
    uint64_t saved_rax;
    uint64_t saved_rcx;
    uint64_t saved_rdx;
    uint64_t saved_rbx;
    uint64_t saved_rsp;
    uint64_t saved_rbp;
    uint64_t saved_rsi;
    uint64_t saved_rdi;
    uint64_t saved_r8;
    uint64_t saved_r9;
    uint64_t saved_r10;
    uint64_t saved_r11;
    uint64_t saved_r12;
    uint64_t saved_r13;
    uint64_t saved_r14;
    uint64_t saved_r15;
    uint64_t saved_rflags;
    uint64_t xsave_mask;
    uint64_t saved_rip;
    unsigned char xsave_buffer[X86_XSAVE_BYTES + 63]; // see x86_xsave_area
    // Non-zero when a safe point is wanted (x86_shadow_request_safe_point): the dispatcher stops
    // there before it enters translated code again (shadow_entry.S, L_x86_restore_and_go).
    uint32_t safe_point;
    // Non-zero from when the engine hands the thread a translation to run until it is back in the
    // engine's code (shadow_entry.S clears it there): while it is set, the thread may run code
    // the engine had when it was set (epoch, below), which the engine does not reuse meanwhile.
    uint32_t running;
    // Guest registers that translated code keeps aside while a guest instruction runs that uses
    // RSP, so that they are never below it (shadow_emit.c, emit_scratch_save).
    uint64_t stage[2];
    // The engine's own (engine/shadow/x86_64.c): whether the thread single-steps toward a safe
    // point, and a fault of translated code it is to report, at host PC fault_pc (0: none).
    uint32_t stepping;
    uintptr_t fault_pc;
    int32_t fault_signal, fault_code;
    uint64_t fault_address;
    int fault_after;
    // The engine's list of threads (x86_shadow_thread_exit), and the engine's epoch when the
    // thread last left it (running).
    struct X86ThreadState *next_thread;
    int listed;
    uint64_t epoch;
    // The guest's PKRU, which RDPKRU and WRPKRU read and write when the guest's CPU has PKU
    // (engine/shadow/x86_64_system.c): the host's is never the guest's.
    uint32_t pkru;
} X86ThreadState;

_Static_assert(offsetof(X86ThreadState, fs_base) == X86_FS_BASE, "X86_FS_BASE");
_Static_assert(offsetof(X86ThreadState, dispatch_sp) == X86_DISPATCH_SP, "X86_DISPATCH_SP");
_Static_assert(offsetof(X86ThreadState, scratch) == X86_SCRATCH0, "X86_SCRATCH0");
_Static_assert(offsetof(X86ThreadState, saved_rax) == X86_SAVED_RAX, "X86_SAVED_RAX");
_Static_assert(offsetof(X86ThreadState, saved_rsp) == X86_SAVED_RSP, "X86_SAVED_RSP");
_Static_assert(offsetof(X86ThreadState, saved_r15) == X86_SAVED_R15, "X86_SAVED_R15");
_Static_assert(offsetof(X86ThreadState, saved_rflags) == X86_SAVED_RFLAGS, "X86_SAVED_RFLAGS");
_Static_assert(offsetof(X86ThreadState, xsave_mask) == X86_XSAVE_MASK, "X86_XSAVE_MASK");
_Static_assert(offsetof(X86ThreadState, xsave_buffer) == X86_XSAVE_BUFFER, "X86_XSAVE_BUFFER");
_Static_assert(offsetof(X86ThreadState, safe_point) == X86_SAFE_POINT, "X86_SAFE_POINT");
_Static_assert(offsetof(X86ThreadState, running) == X86_RUNNING, "X86_RUNNING");
_Static_assert(offsetof(X86ThreadState, stage) == X86_STAGE, "X86_STAGE");

// Where in its buffer a thread's XSAVE area is: XSAVE needs 64-byte alignment, which the thread
// state itself need not have.
static inline unsigned char *x86_xsave_area(X86ThreadState *state) {
    return (unsigned char *)(((uintptr_t)state->xsave_buffer + 63) & ~(uintptr_t)63);
}

// Bump whenever the code the translator emits for the same request changes: translations saved
// to disk (engine/shadow/x86_64_image.c) are only reused by the same translator.
#define X86_TRANSLATOR_VERSION 16

typedef struct {
    const unsigned char *bytes; // Guest bytes starting at guest_rip
    size_t max_bytes;           // Valid executable bytes available starting at guest_rip
    uint64_t guest_rip;         // Logical guest entry RIP
    uintptr_t shadow_base;      // Target host address where emitted block will be placed
    // Where the block's exits jump: x86_64_shadow_dispatch_indirect, _direct_trampoline,
    // _syscall_trampoline and _trap_trampoline, or stubs that jump to them.
    uintptr_t indirect_tramp;
    uintptr_t direct_tramp;
    uintptr_t syscall_tramp;
    uintptr_t trap_tramp;
    // The address of 8 bytes holding the lookup table's address (shadow_abi.h), for the inline
    // probe of indirect branches. Like the trampolines, it lies in the block's bank.
    uintptr_t table_slot;
    // The block's indirect branch cells (shadow_abi.h): the i-th is the 8 bytes just below
    // cell_top - 8 * i, at most X86_MAX_BLOCK_CELLS of them. The caller points each one it uses
    // to an empty header before the block runs.
    uintptr_t cell_top;
    // X86InsnAction for each X86InsnClass (arch/x86_64/insn_policy.h); NULL runs every instruction.
    const uint8_t *insn_actions;
    // The instruction set the guest is held to (abi/isa_policy.h); NULL holds it to none.
    const struct GuestIsaPolicy *isa;
    int immutable;              // Non-zero for read-only RX code (allows direct jump patching)
    // Non-zero when the host builds exception frames (for faults and single steps) on the
    // thread's own stack, right below the guest's red zone or even in it (Windows): translated
    // code then keeps nothing it still needs below RSP (x86_64_staging_jump). Elsewhere it keeps
    // guest registers below the red zone while it needs them, which costs less.
    int frames_on_stack;
    // A position-independent translation (an AOT image's, engine/shadow/x86_64_image.c) when not
    // NULL: room for X86_MAX_BLOCK_RELOCATIONS, where the translator lists every place in the code
    // that depends on the guest's or the bank's address (X86Relocation) but the block's header.
    // Its code takes the same form wherever the two are: a call pushes its return address from a
    // literal, and every RIP-relative operand is kept as one (a disp32 the relocation adjusts) or,
    // with far_rip_relative, rewritten to an address in a register; a block whose operand is out
    // of reach is not translated.
    struct X86Relocation *relocations;
    int far_rip_relative;
    // Optional, X86_MAX_BLOCK_INSNS + 1 entries: where each guest instruction's translation
    // starts, then where the last one ends (X86TranslateResult.boundary_count of them).
    struct X86InsnBoundary *boundaries;
} X86TranslateRequest;

// The most a block's translation takes: its code (header and literals included) and its cells;
// and the most guest instructions it covers.
enum {
    X86_MAX_BLOCK_BYTES = 16384,
    X86_MAX_BLOCK_EXITS = 4,
    X86_MAX_BLOCK_CELLS = X86_MAX_BLOCK_EXITS + 1,
    X86_MAX_BLOCK_INSNS = 64,
};

// A place in a position-independent block (X86TranslateRequest.relocations), from the start of its
// header: 8 bytes holding a guest address, 8 bytes holding an address in the block's bank, or the
// disp32 of a RIP-relative operand that reaches guest memory. Moving the guest by G and the bank by
// B adds G, B, or G - B there. The header (x86_table_key of the block's RIP, then the address of
// its entry) moves the same way, by -G and B.
typedef enum {
    X86_RELOCATION_GUEST64,
    X86_RELOCATION_BANK64,
    X86_RELOCATION_GUEST_DISP32,
    X86_RELOCATION_KINDS,
} X86RelocationKind;

typedef struct X86Relocation {
    uint16_t offset;
    uint8_t kind;
} X86Relocation;

enum { X86_MAX_BLOCK_RELOCATIONS = 2 * X86_MAX_BLOCK_INSNS + 4 * X86_MAX_BLOCK_EXITS + 8 };

// A guest instruction's place in the block and in its translation, from the block's guest RIP and
// from its header. The registers are the guest's at the first byte of each translation (none of
// them has changed yet), so a fault there is the guest instruction's own.
typedef struct X86InsnBoundary {
    uint16_t guest_offset;
    uint16_t shadow_offset;
} X86InsnBoundary;

// A branch out of the block to a known guest address.
typedef struct {
    uint64_t target_rip;
    // For an immutable block: the offset from the block's entry of the `jmp rel32` that
    // x86_64_shadow_resolve_direct patches to reach the target's translation directly.
    size_t patch_offset;
    int patchable;
} X86BlockExit;

typedef struct {
    // Emitted x86-64 shadow block (caller frees): its header (X86_BLOCK_HEADER_BYTES), then the
    // code its entry starts.
    unsigned char *code;
    size_t code_bytes;
    size_t guest_bytes;         // Guest byte span covered [guest_rip, guest_rip + guest_bytes)
    X86BlockExit exits[X86_MAX_BLOCK_EXITS];
    size_t exit_count;
    // When the block ends in a call: the address the callee returns to; otherwise 0.
    uint64_t return_rip;
    size_t cell_count; // how many of the request's cells the block uses
    size_t boundary_count; // filled in request->boundaries
    // Whether the code reaches guest memory relative to its own address (a RIP-relative operand
    // kept as one, its disp32 adjusted), so that it is only valid at shadow_base. Every other
    // address in the code is absolute or relative to the request's trampolines, table slot and
    // cells, so code without guest-relative operands is valid at any address that keeps those at
    // the same distance.
    int guest_relative;
    size_t relocation_count; // filled in request->relocations
} X86TranslateResult;

// Assembly entrypoints in shadow_entry.S
extern void x86_64_shadow_enter_asm(X86ThreadState *state, uintptr_t shadow_pc) __attribute__((noreturn));
extern void x86_64_shadow_dispatch_indirect(void);
extern void x86_64_shadow_direct_trampoline(void);
extern void x86_64_shadow_syscall_trampoline(void);
extern void x86_64_shadow_trap_trampoline(void);
// Where a thread that the engine stopped in translated code continues (x86_shadow_steer): rbx is
// its X86ThreadState, rsp its dispatch stack, and the state holds its general registers, RFLAGS and
// guest RIP; the vector registers are still live. It calls x86_64_shadow_safe_point.
extern void x86_64_shadow_interrupt_trampoline(void);
// The part of the dispatcher's return into translated code that comes after its safe-point check
// (shadow_entry.S): before restore_guest_flags it can start again at restore_check, with rbx the
// thread's state; after it, guest registers are live and the next instruction past restore_end is
// a block entry.
extern const unsigned char x86_64_shadow_restore_check[], x86_64_shadow_restore_guest_flags[],
    x86_64_shadow_restore_end[];

// Host callbacks implemented by Windows (or other OS) worker
uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip);
uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip);
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip);
// A policed instruction at guest_rip that does not run as it is (insn_policy.h). `info` is
// x86_trap_info. Returns the shadow PC to continue at, normally that of the next instruction.
uintptr_t x86_64_shadow_handle_trap(X86ThreadState *state, uint64_t guest_rip, uint64_t info);
// A safe point, or a fault the engine caught in translated code: called from the dispatcher with
// every guest register in `state`. Returns the shadow PC to continue at.
uintptr_t x86_64_shadow_safe_point(X86ThreadState *state);

int x86_64_translate_block(const X86TranslateRequest *req, X86TranslateResult *out);

// With frames_on_stack, translated code keeps nothing it still needs below the guest's RSP, except
// across the last two instructions of an indirect branch, which raise RSP back to the guest's and
// then jump through the slot just below it (`lea rsp, [rsp + 160]; jmp [rsp - 160]`; the
// dispatcher's return into translated code ends the same way). Whoever single-steps translated
// code must not step those (x86_shadow_steer): when `pc` is at either of them, this sets *rip to
// where the jump goes and *rsp to the guest's RSP after it, reading the slot, and returns 1;
// otherwise it returns 0. Without frames_on_stack the jump alone ends an indirect branch.
int x86_64_staging_jump(const unsigned char *pc, uint64_t *rip, uint64_t *rsp);

#endif
