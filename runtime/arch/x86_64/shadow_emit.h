#ifndef ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_H
#define ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_H

#include "shadow_abi.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t key; // x86_table_key(guest RIP), or X86_TABLE_EMPTY_KEY
    uintptr_t shadow_pc;
} X86BlockEntry;

_Static_assert(sizeof(X86BlockEntry) == 16, "X86BlockEntry size");
_Static_assert(X86_TABLE_BITS == 16, "translated code indexes the table with 16-bit movzx");
_Static_assert(offsetof(X86BlockEntry, key) == X86_ENTRY_KEY, "X86_ENTRY_KEY");
_Static_assert(offsetof(X86BlockEntry, shadow_pc) == X86_ENTRY_SHADOW, "X86_ENTRY_SHADOW");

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

// Where in its buffer a thread's XSAVE area is: XSAVE needs 64-byte alignment, which the thread
// state itself need not have.
static inline unsigned char *x86_xsave_area(X86ThreadState *state) {
    return (unsigned char *)(((uintptr_t)state->xsave_buffer + 63) & ~(uintptr_t)63);
}

// Bump whenever the code the translator emits for the same request changes: translations saved
// to disk (engine/shadow/x86_64_image.c) are only reused by the same translator.
#define X86_TRANSLATOR_VERSION 7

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
    int immutable;              // Non-zero for read-only RX code (allows direct jump patching)
} X86TranslateRequest;

// The most a block's translation takes: its code (header and literals included) and its cells.
enum { X86_MAX_BLOCK_BYTES = 16384, X86_MAX_BLOCK_EXITS = 4, X86_MAX_BLOCK_CELLS = X86_MAX_BLOCK_EXITS + 1 };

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
    // Whether the code reaches guest memory relative to its own address (a RIP-relative operand
    // kept as one, its disp32 adjusted), so that it is only valid at shadow_base. Every other
    // address in the code is absolute or relative to the request's trampolines, table slot and
    // cells, so code without guest-relative operands is valid at any address that keeps those at
    // the same distance.
    int guest_relative;
} X86TranslateResult;

// Assembly entrypoints in shadow_entry.S
extern void x86_64_shadow_enter_asm(X86ThreadState *state, uintptr_t shadow_pc) __attribute__((noreturn));
extern void x86_64_shadow_dispatch_indirect(void);
extern void x86_64_shadow_direct_trampoline(void);
extern void x86_64_shadow_syscall_trampoline(void);
extern void x86_64_shadow_trap_trampoline(void);

// Host callbacks implemented by Windows (or other OS) worker
uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip);
uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip);
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip);
// A policed instruction at guest_rip that does not run as it is (insn_policy.h). `info` is
// x86_trap_info. Returns the shadow PC to continue at, normally that of the next instruction.
uintptr_t x86_64_shadow_handle_trap(X86ThreadState *state, uint64_t guest_rip, uint64_t info);

int x86_64_translate_block(const X86TranslateRequest *req, X86TranslateResult *out);

#endif
