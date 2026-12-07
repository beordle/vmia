#ifndef ELF_RUNTIME_CORE_EXEC_HOOKS_H
#define ELF_RUNTIME_CORE_EXEC_HOOKS_H

// Callbacks that the active execution backend (the code that runs guest instructions) exposes to
// the kernel layer. The kernel calls them; it never names a backend.
//
// A backend registers its hooks when it starts running guest code. Until it does, every hook is a
// no-op.
//
// Every backend runs guest code only from its translations: guest executable memory is data to it,
// mapped readable on the host and never host-executable (core/mm/mm.c).
//
// Registration is not synchronized: it must happen while the process has a single guest thread
// (process start, or execve, which requires that).
//
// This is the precursor of the Engine interface (refactor/ARCHITECTURE.md); stage 2.6 moves it
// from a global into the process and adds task arguments.

#include "core/guest.h"

#include <stddef.h>
#include <stdint.h>

typedef struct ExecHooks {
    // The contents or permissions of guest memory in [start, start + size) changed. The backend
    // drops whatever it derived from that range (translations, patched sites, write watches).
    void (*invalidate)(uint64_t start, size_t size);
    // The current thread is about to block in the host, and has stopped blocking. Called with the
    // process lock held. Between the two the backend must not rely on host scopes that the
    // blocked thread would otherwise keep open (for example writable code pages).
    void (*host_block)(void);
    void (*host_unblock)(void);
    // Write a validated, writable guest range while holding its process lock. The backend may
    // need to revoke executable translations and temporarily release write watches. Returns the
    // number of bytes copied. A backend without a hook uses an ordinary copy.
    size_t (*copy_out)(const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                       const void *src, size_t size);
} ExecHooks;

// hooks must stay valid for the life of the process. NULL restores the no-op hooks.
void exec_hooks_set(const ExecHooks *hooks);
const ExecHooks *exec_hooks(void);
size_t exec_copy_out(const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                     const void *src, size_t size);

// Whether the host may store into writable guest memory as it is, without copy_out: the backend
// has no copy_out hook, and sees the stores it must see (to pages it translated) by faulting on
// them. A host system call that stores there fails with EFAULT instead of faulting: whoever makes
// one stores through exec_copy_out after it (core/fd/file_io.c).
static inline int exec_plain_stores(void) { return !exec_hooks()->copy_out; }
static inline void exec_invalidate(uint64_t start, size_t size) { exec_hooks()->invalidate(start, size); }
static inline void exec_host_block(void) { exec_hooks()->host_block(); }
static inline void exec_host_unblock(void) { exec_hooks()->host_unblock(); }

#endif
