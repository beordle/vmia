#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_INTERNAL_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_INTERNAL_H

// Shared by the parts of the x86-64 shadow engine: x86_64.c (banks, blocks, lookup, linking,
// invalidation, traps) and x86_64_image.c (ahead-of-time translation and its cache).

#include "x86_64.h"

enum {
    X86_BANK_BYTES = 64u << 20, // one read-write-execute code bank
    X86_PAGE_SIZE = 4096,
    // Each bank starts with a stub per trampoline (`jmp [rip]` and its target), and blocks reach
    // the trampolines through them; the lookup table's address follows them. So what a block
    // contains depends on the bank's address and the guest's, not on where the host loaded the
    // engine: a cached image stays valid.
    X86_STUB_INDIRECT = 0,
    X86_STUB_DIRECT,
    X86_STUB_SYSCALL,
    X86_STUB_TRAP,
    X86_STUB_COUNT,
    X86_STUB_BYTES = 16,
    X86_BANK_TABLE_SLOT = X86_STUB_COUNT * X86_STUB_BYTES,
    X86_BANK_HEADER_BYTES = X86_BANK_TABLE_SLOT + 16,
};

typedef struct X86Block {
    uint64_t guest_rip;
    size_t guest_bytes;
    uintptr_t shadow_pc;
    size_t code_bytes;
    int immutable;
    struct X86Block *next_bucket;
    struct X86Block *next_all;
} X86Block;

typedef struct X86DirectPatch {
    uintptr_t patch_site;
    int32_t orig_rel32;
    uint64_t target_rip;
    size_t target_bytes;
    struct X86DirectPatch *next;
} X86DirectPatch;

const X86ShadowHost *x86_shadow_host(void);
void x86_shadow_lock(void);
void x86_shadow_unlock(void);

// Everything below needs the lock.
X86Block *x86_shadow_find_block(uint64_t guest_rip);
// Translates the block at guest_rip; `info` receives the translator's result without its code.
X86Block *x86_shadow_translate(uint64_t guest_rip, X86TranslateResult *info);
// Whether guest_rip is in executable guest memory, and how much of it follows.
int x86_shadow_exec_region(uint64_t guest_rip, size_t *avail_bytes, unsigned *permissions);
// Points the `jmp rel32` at patch_site to `target`, remembering how to undo it.
void x86_shadow_link(uintptr_t patch_site, const X86Block *target);
// Records a block or a link whose code is already in a bank (a cached image).
X86Block *x86_shadow_add_block(uint64_t guest_rip, size_t guest_bytes, uintptr_t shadow_pc, size_t code_bytes);
int x86_shadow_add_patch(uintptr_t patch_site, int32_t orig_rel32, uint64_t target_rip, size_t target_bytes);
const X86DirectPatch *x86_shadow_patches(void);
const X86Block *x86_shadow_blocks(void);

// Banks. New blocks go into the last one, the current bank.
size_t x86_shadow_bank_count(void);
unsigned char *x86_shadow_bank(size_t index, size_t *used);
// Makes a new, empty bank current, preferably near `hint`. Returns it, or NULL.
unsigned char *x86_shadow_open_bank(uintptr_t hint);
// Makes `bank` (X86_BANK_BYTES from host.allocate_code) the current bank, with `used` bytes
// already holding code; rewrites its trampoline stubs.
int x86_shadow_adopt_bank(unsigned char *bank, size_t used);

X86ShadowStats *x86_shadow_stats_mut(void);

#endif
