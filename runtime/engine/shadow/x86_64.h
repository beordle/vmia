#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_H

// The shadow (translation) engine for x86-64 guests on x86-64 hosts: guest code pages are data
// to the host; each basic block is translated (arch/x86_64/shadow_emit.c) into a code bank and
// runs from there. This file is the host-independent part: the code banks, the guest-RIP to
// translation tables, direct-branch patching, write watches on writable code and invalidation.
// A host supplies the few primitives it needs in X86ShadowHost, reports write faults on watched
// pages with x86_shadow_write_fault, and answers system calls (x86_64_shadow_handle_syscall).
//
// Each guest thread has an X86ThreadState. Translated code finds it through the GS segment: the
// GS base is a thread block with a pointer to itself at X86_THREAD_BLOCK_SELF and the state at
// X86_THREAD_BLOCK_STATE (arch/x86_64/shadow_abi.h). Windows' TEB has this shape; other hosts
// give each guest thread such a block.

#include "../../arch/x86_64/shadow_emit.h"
#include "../../core/guest.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const GuestMemory *memory;
    // Read-write-execute memory for translated code at exactly `address`, or anywhere when
    // `address` is 0. Returns NULL when that is not possible.
    void *(*allocate_code)(uintptr_t address, size_t size);
    // Makes one guest page read-only while code translated from it is live, and writable again.
    void (*protect_page)(uint64_t page, int writable);
    // Held around translation, so the guest memory map does not change meanwhile. Optional.
    void (*lock_memory)(void);
    void (*unlock_memory)(void);
    // The guest jumped to an address it cannot execute (the process dies of SIGSEGV), or a
    // block could not be translated. Does not return.
    void (*fault)(uint64_t guest_rip, int translation_failed);
    int trace;
} X86ShadowHost;

// The lookup table translated code probes; X86ThreadState.table_base points here.
extern X86BlockEntry x86_shadow_table[X86_TABLE_SIZE];

// Also registers this engine's ExecHooks (core/exec_hooks.h); invalidation goes through them.
int x86_shadow_init(const X86ShadowHost *host);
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

typedef struct {
    uint64_t blocks_translated;
    uint64_t direct_patches;
    uint64_t invalidations;
    uint64_t write_watch_faults;
    uint64_t shadow_bytes_used;
} X86ShadowStats;

X86ShadowStats x86_shadow_stats(void);

#endif
