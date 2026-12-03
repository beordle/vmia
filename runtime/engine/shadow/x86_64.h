#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_H

// The shadow (translation) engine for x86-64 guests on x86-64 hosts: guest code pages are data
// to the host; each basic block is translated (arch/x86_64/shadow_emit.c) into a code bank and
// runs from there. This file is the host-independent part: the code banks, the guest-RIP to
// translation tables, direct-branch patching, write watches on writable code and invalidation.
// A host supplies the few primitives it needs in X86ShadowHost, reports write faults on watched
// pages with x86_shadow_write_fault, and answers system calls (x86_64_shadow_handle_syscall).
//
// The same engine is the AOT engine when the host calls x86_shadow_translate_image before the
// guest starts: the whole image is translated up front (or read back from a cache), with its
// direct branches linked, and only code the guest makes at run time is translated later. Either
// way no guest instruction runs untranslated, so the instruction policy (insn_policy.h) holds for
// all of them, and every guest register is in the engine's X86ThreadState whenever the engine's
// own code runs (system calls, traps, lookups): the safe points a snapshot stops threads at.
//
// Each guest thread has an X86ThreadState. Translated code finds it through the GS segment: the
// GS base is a thread block with a pointer to itself at X86_THREAD_BLOCK_SELF and the state at
// X86_THREAD_BLOCK_STATE (arch/x86_64/shadow_abi.h). Windows' TEB has this shape; other hosts
// give each guest thread such a block.

#include "../../arch/x86_64/insn_policy.h"
#include "../../arch/x86_64/shadow_emit.h"
#include "../../abi/x86_64/context.h"
#include "../../core/guest.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    X86_SHADOW_FAULT_SEGV,     // the guest jumped to memory it cannot execute: SIGSEGV
    X86_SHADOW_FAULT_ILLEGAL,  // a forbidden instruction (insn_policy.h): SIGILL
    X86_SHADOW_FAULT_INTERNAL, // the engine could not translate a block
} X86ShadowFault;

// The granularity in which the engine commits code memory (X86ShadowHost.commit_code).
enum { X86_CODE_COMMIT_STEP = 64 * 1024 };

typedef struct {
    const GuestMemory *memory;
    // Address space for translated code at exactly `address`, or anywhere when `address` is 0;
    // NULL when that is not possible. With commit_code, it only needs to be reserved: the engine
    // commits what it uses. Without commit_code, all of it must be read-write-execute memory.
    void *(*allocate_code)(uintptr_t address, size_t size);
    // Makes [address, address + size) of memory from allocate_code read-write-execute, which
    // takes it from the commit limit. Both are multiples of X86_CODE_COMMIT_STEP. Returns 0, or
    // -1 when the memory is not available. Optional.
    int (*commit_code)(void *address, size_t size);
    // Makes one guest page read-only while code translated from it is live, and writable again.
    void (*protect_page)(uint64_t page, int writable);
    // Held around translation, so the guest memory map does not change meanwhile. Optional.
    void (*lock_memory)(void);
    void (*unlock_memory)(void);
    // A fault the guest has no handler for: the process dies of it. Does not return.
    void (*fault)(uint64_t guest_rip, X86ShadowFault fault);
    // The instruction policy, and what emulating it needs; all-zero runs every instruction.
    X86InsnPolicy policy;
    X86InsnHost insn;
    // A store for translated images, keyed by content (x86_shadow_translate_image). Optional:
    // all of cache_load, cache_release and cache_store, or none. cache_load returns 0 with a
    // read-only view of what cache_store stored under the key, `size` bytes at `data`, which
    // stays the same until cache_release(handle) ends it.
    int (*cache_load)(const unsigned char key[32], const void **data, size_t *size, void **handle);
    void (*cache_release)(void *handle);
    void (*cache_store)(const unsigned char key[32], const void *data, size_t size);
    // Puts the `size` bytes at `offset` in a loaded entry at `address`, memory from allocate_code,
    // readable, writable and executable and copy-on-write: the pages nothing writes stay shared
    // with every process that maps the same entry. offset and address are multiples of
    // X86_CODE_COMMIT_STEP; what follows `size` up to the host's next page boundary is
    // unspecified. Returns 0, or -1 when it cannot; the engine then leaves that memory unused.
    // Optional: without it, the engine copies the entry.
    int (*cache_map)(void *handle, uint64_t offset, void *address, size_t size);
    int trace;
} X86ShadowHost;

// Also registers this engine's ExecHooks (core/exec_hooks.h); invalidation goes through them.
// Fails when the host lacks what the instruction policy needs, or XSAVE (the guest's vector
// state is kept with it).
int x86_shadow_init(const X86ShadowHost *host);
// Translates an image (core/guest.h) ahead of time into a code bank of its own: every block in its
// read-only executable memory reachable from its entries through direct branches and call returns, with the direct branches between them
// linked. Uses the host's cache when it holds this image, fills it otherwise. Call before the
// guest runs the image. Returns the number of blocks translated or loaded.
size_t x86_shadow_translate_image(const GuestCodeImage *image);
// The translation of the block at guest_rip, translating it first if needed.
uintptr_t x86_shadow_lookup_or_translate(uint64_t guest_rip);
// Drops every translation (execve).
void x86_shadow_reset_all(void);
// A write to a watched page faulted: drops the translations from that page and makes it
// writable again. Returns 1 when the fault was the engine's (retry the write), 0 otherwise.
int x86_shadow_write_fault(uint64_t address);
// Sets up a thread's state to start at `rip` with stack `rsp`. dispatch_sp is the host stack the
// engine's own code runs on for this thread; it must be 16-byte aligned.
void x86_shadow_thread_init(X86ThreadState *state, void *dispatch_sp, uint64_t rip, uint64_t rsp);
// The engine's lock, which translation and invalidation hold. A host that forks holds it across
// the fork, so the child does not inherit it held by a thread the child does not have.
void x86_shadow_lock(void);
void x86_shadow_unlock(void);
// Sets up a thread created by clone: `parent`'s guest state at its system call, with RAX 0 (clone's
// result in the child) and stack `rsp` (the parent's when 0). The dispatch stack is `dispatch_sp`.
void x86_shadow_thread_clone(X86ThreadState *child, const X86ThreadState *parent, void *dispatch_sp, uint64_t rsp);

// The guest's registers at a system call (GuestSyscall.regs), which the kernel reads and changes,
// and back. The XSAVE area is the thread state's own.
void x86_shadow_save_context(GuestContext *regs, X86ThreadState *state);
void x86_shadow_load_context(X86ThreadState *state, const GuestContext *regs);

typedef struct {
    uint64_t blocks_translated;
    uint64_t direct_patches;
    uint64_t invalidations;
    uint64_t write_watch_faults;
    uint64_t shadow_bytes_used; // code and cells in the banks
    uint64_t traps;
    uint64_t image_blocks;     // translated ahead of time
    uint64_t image_cache_hits; // images loaded from the cache
    uint64_t image_cache_stores;
    // Bytes of code mapped from the cache (host.cache_map) rather than copied.
    uint64_t image_bytes_mapped;
    uint64_t bank_bytes_reserved;  // address space of the banks
    uint64_t bank_bytes_committed; // of that, what the host has made usable (commit charge)
    // Heap memory of the engine's records: blocks, links and watched pages. The lookup table
    // (X86_TABLE_SIZE entries) is a fixed X86_TABLE_SIZE * 16 bytes on top.
    uint64_t metadata_bytes;
    // Calls of the engine's lookup from its own code (system calls, traps, misses), and of those
    // the misses of translated code's inline probes (x86_64_shadow_dispatch_indirect).
    uint64_t lookups;
    uint64_t indirect_misses;
} X86ShadowStats;

X86ShadowStats x86_shadow_stats(void);
// Writes the statistics as one line to stderr, starting with "elfrun-x86-shadow: stats ".
void x86_shadow_print_stats(void);

#endif
