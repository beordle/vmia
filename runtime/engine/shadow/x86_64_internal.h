#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_INTERNAL_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_INTERNAL_H

// Shared by the parts of the x86-64 shadow engine: x86_64.c (banks, blocks, lookup, linking,
// invalidation, traps) and x86_64_image.c (ahead-of-time translation and its cache).

#include "x86_64.h"

enum {
    X86_BANK_BYTES = 64u << 20, // one read-write-execute code bank
    X86_PAGE_SIZE = 4096,
    // Each bank starts with a stub per trampoline (`jmp [rip]` and its target), and blocks reach
    // the trampolines through them; the lookup table's address follows them, then an empty block
    // header for cells that point to no block yet. So what a block contains depends on the bank's
    // address and the guest's, not on where the host loaded the engine: a cached image stays
    // valid.
    //
    // Blocks fill the bank upwards from its header; indirect branch cells (shadow_abi.h) fill it
    // downwards from its end, at least a page away from any code, so that updating a cell never
    // looks like a write to code the CPU is running.
    X86_STUB_INDIRECT = 0,
    X86_STUB_DIRECT,
    X86_STUB_SYSCALL,
    X86_STUB_TRAP,
    X86_STUB_COUNT,
    X86_STUB_BYTES = 16,
    X86_BANK_TABLE_SLOT = X86_STUB_COUNT * X86_STUB_BYTES,
    X86_BANK_EMPTY_HEADER = X86_BANK_TABLE_SLOT + 8,
    X86_BANK_HEADER_BYTES = X86_BANK_EMPTY_HEADER + 8,
    X86_BANK_CELL_GAP = X86_PAGE_SIZE,
};

typedef struct X86Block {
    uint64_t guest_rip;
    size_t guest_bytes;
    uintptr_t shadow_pc; // the entry; the block's code starts X86_BLOCK_HEADER_BYTES before it
    size_t code_bytes;   // its header included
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

// Everything below needs the lock.
X86Block *x86_shadow_find_block(uint64_t guest_rip);
// Translates the block at guest_rip into the newest bank whose home is nearest it, or into a new
// bank next to that one when it has no room; `info` receives the translator's result without its
// code.
X86Block *x86_shadow_translate(uint64_t guest_rip, X86TranslateResult *info);
// Translates the block at guest_rip into bank `index`. NULL when that bank has no room.
X86Block *x86_shadow_translate_in(size_t index, uint64_t guest_rip, X86TranslateResult *info);
// Whether guest_rip is in executable guest memory, and how much of it follows.
int x86_shadow_exec_region(uint64_t guest_rip, size_t *avail_bytes, unsigned *permissions);
// Points the `jmp rel32` at patch_site to `target`, remembering how to undo it.
void x86_shadow_link(uintptr_t patch_site, const X86Block *target);
// Records a block or a link whose code is already in a bank (a cached image).
X86Block *x86_shadow_add_block(uint64_t guest_rip, size_t guest_bytes, uintptr_t shadow_pc, size_t code_bytes);
int x86_shadow_add_patch(uintptr_t patch_site, int32_t orig_rel32, uint64_t target_rip, size_t target_bytes);
const X86DirectPatch *x86_shadow_patches(void);
const X86Block *x86_shadow_blocks(void);

// Banks. Each has a home, the guest address it was opened for: a block goes into the bank whose
// home is nearest its guest address, so that blocks which branch to each other, which are usually
// near each other in guest memory, end up within reach of a direct `jmp rel32`.
typedef struct {
    unsigned char *base;
    size_t code_bytes; // [base, base + code_bytes): the header and blocks
    size_t cell_bytes; // [base + X86_BANK_BYTES - cell_bytes, base + X86_BANK_BYTES): cells
    uint64_t home;
    // Whether a block in the bank is only valid at the bank's address (X86TranslateResult).
    int guest_relative;
} X86BankUse;

size_t x86_shadow_bank_count(void);
int x86_shadow_bank(size_t index, X86BankUse *use);
// Adds a new, empty bank whose home is `hint`, preferably near it. Returns its index, or -1.
long x86_shadow_open_bank(uintptr_t hint);
// Adds use->base (X86_BANK_BYTES from host.allocate_code) as a bank with
// use->code_bytes of code and use->cell_bytes of cells: commits that much memory, writes its
// header and empties the cells. The code after the header is the caller's to fill.
// Returns its index, or -1.
long x86_shadow_adopt_bank(const X86BankUse *use);

X86ShadowStats *x86_shadow_stats_mut(void);

#endif
