#ifndef ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_H
#define ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_H

#include "shadow_abi.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t guest_rip;
    uintptr_t shadow_pc;
} X86BlockEntry;

_Static_assert(sizeof(X86BlockEntry) == 16, "X86BlockEntry size");
_Static_assert(offsetof(X86BlockEntry, guest_rip) == X86_ENTRY_GUEST, "X86_ENTRY_GUEST");
_Static_assert(offsetof(X86BlockEntry, shadow_pc) == X86_ENTRY_SHADOW, "X86_ENTRY_SHADOW");

typedef struct X86ThreadState {
    uint64_t fs_base;
    void *dispatch_sp;
    uintptr_t table_base;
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
    _Alignas(16) unsigned char saved_xmm[16][16];
    uint64_t saved_rip;
} X86ThreadState;

_Static_assert(offsetof(X86ThreadState, fs_base) == X86_FS_BASE, "X86_FS_BASE");
_Static_assert(offsetof(X86ThreadState, dispatch_sp) == X86_DISPATCH_SP, "X86_DISPATCH_SP");
_Static_assert(offsetof(X86ThreadState, table_base) == X86_TABLE_BASE, "X86_TABLE_BASE");
_Static_assert(offsetof(X86ThreadState, scratch) == X86_SCRATCH0, "X86_SCRATCH0");
_Static_assert(offsetof(X86ThreadState, saved_rax) == X86_SAVED_RAX, "X86_SAVED_RAX");
_Static_assert(offsetof(X86ThreadState, saved_rsp) == X86_SAVED_RSP, "X86_SAVED_RSP");
_Static_assert(offsetof(X86ThreadState, saved_r15) == X86_SAVED_R15, "X86_SAVED_R15");
_Static_assert(offsetof(X86ThreadState, saved_rflags) == X86_SAVED_RFLAGS, "X86_SAVED_RFLAGS");
_Static_assert(offsetof(X86ThreadState, saved_xmm) == X86_SAVED_XMM, "X86_SAVED_XMM");

typedef struct {
    const unsigned char *bytes; // Guest bytes starting at guest_rip
    size_t max_bytes;           // Valid executable bytes available starting at guest_rip
    uint64_t guest_rip;         // Logical guest entry RIP
    uintptr_t shadow_base;      // Target host address where emitted block will be placed
    uintptr_t indirect_tramp;   // Address of x86_64_shadow_dispatch_indirect
    uintptr_t direct_tramp;     // Address of x86_64_shadow_direct_trampoline
    uintptr_t syscall_tramp;    // Address of x86_64_shadow_syscall_trampoline
    int immutable;              // Non-zero for read-only RX code (allows direct jump patching)
} X86TranslateRequest;

typedef struct {
    unsigned char *code;        // Emitted x86-64 shadow block (caller frees)
    size_t code_bytes;
    size_t guest_bytes;         // Guest byte span covered [guest_rip, guest_rip + guest_bytes)
} X86TranslateResult;

// Assembly entrypoints in shadow_entry.S
extern void x86_64_shadow_enter_asm(X86ThreadState *state, uintptr_t shadow_pc) __attribute__((noreturn));
extern void x86_64_shadow_dispatch_indirect(void);
extern void x86_64_shadow_direct_trampoline(void);
extern void x86_64_shadow_syscall_trampoline(void);

// Host callbacks implemented by Windows (or other OS) worker
uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip);
uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip);
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip);

int x86_64_translate_block(const X86TranslateRequest *req, X86TranslateResult *out);

#endif
