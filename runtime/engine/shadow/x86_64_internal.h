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
    // Banks are only ever added (x86_shadow_steer reads them without the lock). Each image
    // translated ahead of time takes one; the last X86_RUNTIME_BANKS are left to code translated
    // at run time.
    X86_MAX_BANKS = 256,
    X86_RUNTIME_BANKS = 16,
};

const X86ShadowHost *x86_shadow_host(void);

// What makes a bank, also for a bank built apart from the engine (x86_64_image.c) that it adopts
// later (x86_shadow_adopt_bank). None needs the lock.
//
// Address space for a bank, preferably near guest address `hint` (0: anywhere); NULL when there
// is none.
void *x86_shadow_allocate_bank(uintptr_t hint);
// Points the cells at [from, to) from the bank's start to its empty header, which no key matches.
void x86_shadow_empty_cells(unsigned char *bank, size_t from, size_t to);
// Commits what a bank needs to hold `code` bytes of code and `cells` bytes of cells, in steps of
// X86_CODE_COMMIT_STEP, given that [0, *committed_low) and the last *committed_high bytes are
// committed already, and updates those; the gap between the two parts stays reserved only.
// Returns 0, or -1 when the host cannot commit the memory.
int x86_shadow_commit(unsigned char *bank, size_t *committed_low, size_t *committed_high, size_t code, size_t cells);
// Whether a bank with `used` bytes of code and `cells` bytes of cells has room for `code` more
// bytes of code and `more_cells` more bytes of cells.
static inline int x86_shadow_fits(size_t used, size_t cells, size_t code, size_t more_cells) {
    return used + code + X86_BANK_CELL_GAP + cells + more_cells <= X86_BANK_BYTES;
}
// The request that translates the block at guest_rip, whose bytes are at `bytes` (`avail` of
// them), to `shadow_base` in `bank`, which has `cell_bytes` of cells.
X86TranslateRequest x86_shadow_request(const unsigned char *bank, size_t cell_bytes, uintptr_t shadow_base,
                                       uint64_t guest_rip, const unsigned char *bytes, size_t avail, int immutable);
// The rel32 that points the `jmp rel32` at `site`, which runs at site_address, to `target`, and the
// one it has now: 1 when they differ and the jump reaches, 0 when it is not to be patched.
int x86_shadow_rel32(const unsigned char *site, uintptr_t site_address, uintptr_t target, int32_t *orig_rel32,
                     int32_t *rel32);

// The engine's lock without the host's memory lock, for code that runs while the guest's memory
// is locked for writing (ExecHooks).
void x86_shadow_lock_engine(void);
void x86_shadow_unlock_engine(void);
// Under the engine's lock: sleeps until x86_shadow_wake_locked (spurious wake-ups allowed), and
// wakes the sleepers.
void x86_shadow_wait_locked(void);
void x86_shadow_wake_locked(void);

// Images the guest maps (x86_64_image.c). The hook (ExecHooks.image_mapped) notes the image;
// x86_shadow_translate_mapped, which needs no lock held, translates the noted images;
// x86_shadow_forget_mapped_locked, under the engine's lock, drops them (execve).
void x86_shadow_image_mapped(const GuestCodeImage *image);
void x86_shadow_translate_mapped(void);
void x86_shadow_forget_mapped_locked(void);
// Under the engine's lock: forgets the images x86_shadow_each_image lists (execve).
void x86_shadow_forget_images_locked(void);

// An image translated ahead of time: a bank of blocks translated from read-only code, and the
// direct branches between them already linked. The records are those of a cached entry (the
// format is x86_64_image.c's), which name guest code by its offset from the image's start, so
// that they hold wherever the image is.
typedef struct {
    uint64_t guest_offset; // the block's RIP, from the image's start
    uint64_t code_offset; // of the block's header, from the bank's start
    uint32_t guest_bytes;
    uint32_t code_bytes; // its header included
} X86ImageBlock;

typedef struct {
    uint64_t site_offset; // of the linked `jmp rel32`, from the bank's start
    uint64_t target_offset; // the target block's RIP, from the image's start
    uint32_t target_bytes;
    int32_t orig_rel32; // what undoes the link
} X86ImagePatch;

typedef struct {
    uint64_t start, end; // the image's code
    unsigned char *bank;
    const X86ImageBlock *blocks; // by guest offset, each in [start, end)
    size_t block_count;
    const X86ImagePatch *patches;
    size_t patch_count;
    // How the blocks were translated (X86TranslateRequest): position independent, with every
    // RIP-relative operand rewritten when far_rip_relative. find_instruction translates a block
    // again the same way.
    int far_rip_relative;
    // Frees what blocks and patches point to, once the engine is done with them.
    void (*release)(void *owner);
    void *owner;
} X86Image;

// Everything below needs the lock.
//
// Adds an image whose bank the engine adopts (x86_shadow_adopt_bank) before it lets go of the
// lock. The engine records
// each of its blocks only when it first looks for it: installing an image costs the same however
// large it is, and memory for the records only the blocks the guest runs. Returns 0, or -1 without
// memory, after which the caller still owns what `image` points to.
int x86_shadow_add_image(const X86Image *image);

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
// Whether an image translated ahead of time may take a bank of its own: it leaves the last ones
// to code translated at run time.
int x86_shadow_image_bank_free(void);
// Adds use->base (X86_BANK_BYTES from host.allocate_code) as a bank with
// use->code_bytes of code and use->cell_bytes of cells: commits that much memory, writes its
// header and empties the cells. The code after the header is the caller's to fill.
// Returns its index, or -1.
long x86_shadow_adopt_bank(const X86BankUse *use);

X86ShadowStats *x86_shadow_stats_mut(void);

#endif
