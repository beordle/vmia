#ifndef ELF_RUNTIME_CORE_EXEC_HOOKS_H
#define ELF_RUNTIME_CORE_EXEC_HOOKS_H

// Callbacks that the execution backend running guest code from a guest memory (the code that runs
// guest instructions) exposes to the kernel layer. The kernel calls them; it never names a backend.
//
// A backend's hooks belong to the memory it runs code from (GuestMemory.exec): every address space
// has its own backend, with its own state (exec_backend, the first argument of each hook), so that
// one host process can hold several. Until a backend is set, every hook is a no-op.
//
// Every backend runs guest code only from its translations: guest executable memory is data to it,
// mapped readable on the host and never host-executable (core/mm/mm.c).
//
// Setting the hooks is not synchronized: it must happen while the memory has a single guest thread
// (process start, or execve, which requires that).

#include "core/guest.h"
#include <stddef.h>
#include <stdint.h>

typedef struct ExecHooks {
    // The contents or permissions of guest memory in [start, start + size) changed. The backend
    // drops whatever it derived from that range (translations, patched sites, write watches).
    void (*invalidate)(void *backend, uint64_t start, size_t size);
    // A new shared view [start, start + size) of an object was mapped: through it the guest may
    // write code the backend translated from another view of the object, which invalidate's range
    // does not name. Called once the view's region is recorded (the backend may look at what it
    // shows), wherever it was placed. Optional: NULL calls invalidate with the new view's range.
    void (*shared_view)(void *backend, uint64_t start, size_t size);
    // The guest says that it wrote code in [start, start + size) and will run it: ARM's cacheflush
    // (core/syscall_aarch32.c), as AArch64's dc cvau / ic ivau would. A backend that keeps translations
    // of writable code until told (arch/ir/ir_cache.h, IrCodeSync: ir_code_sync_note) drops them.
    // Optional: NULL calls invalidate with the range.
    void (*code_sync)(void *backend, uint64_t start, size_t size);
    // The current thread is about to block in the host, and has stopped blocking. Called with the
    // process lock held. Between the two the backend must not rely on host scopes that the
    // blocked thread would otherwise keep open (for example writable code pages).
    void (*host_block)(void *backend);
    void (*host_unblock)(void *backend);
    // Write a validated, writable guest range while holding its process lock. The backend may
    // need to revoke executable translations and temporarily release write watches. Returns the
    // number of bytes copied. A backend without a hook uses an ordinary copy.
    size_t (*copy_out)(void *backend, const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                       const void *src, size_t size);
} ExecHooks;

// `hooks` (which must stay valid while they are set), with `backend` as their first argument, run
// guest code from `memory` from now on. NULL: none does.
void exec_hooks_set(GuestMemory *memory, const ExecHooks *hooks, void *backend);
// A second executor runs guest code of another instruction set from `memory` (refactor/60-native-bridge.md,
// section 5.1): `hooks`, with `backend`, are told of every change the first is told of (invalidate,
// shared_view, code_sync), after it. The memory's backend stays the one exec_hooks_set named: the
// stores into guest memory (copy_out) and the host's blocking are its alone, and it may be set
// again (an execve's, a fork's) without the second being lost. NULL: none does. As exec_hooks_set,
// while the memory has a single guest thread.
void exec_hooks_also(GuestMemory *memory, const ExecHooks *hooks, void *backend);
size_t exec_copy_out(const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                     const void *src, size_t size);

// Whether the host may store into writable guest memory as it is, without copy_out: the backend
// of `memory` has no copy_out hook, and sees the stores it must see (to pages it translated) by
// faulting on them. A host system call that stores there fails with EFAULT instead of faulting:
// whoever makes one stores through exec_copy_out after it (core/fd/file_io.c).
static inline int exec_plain_stores(const GuestMemory *memory) {
    return !memory || !memory->exec || !memory->exec->copy_out;
}
static inline void exec_invalidate(const GuestMemory *memory, uint64_t start, size_t size) {
    if (memory->exec) memory->exec->invalidate(memory->exec_backend, start, size);
    if (memory->exec_also) memory->exec_also->invalidate(memory->exec_also_backend, start, size);
}
static inline void exec_hooks_shared_view(const ExecHooks *hooks, void *backend, uint64_t start, size_t size) {
    if (!hooks) return;
    if (hooks->shared_view) hooks->shared_view(backend, start, size);
    else hooks->invalidate(backend, start, size);
}
static inline void exec_shared_view(const GuestMemory *memory, uint64_t start, size_t size) {
    exec_hooks_shared_view(memory->exec, memory->exec_backend, start, size);
    exec_hooks_shared_view(memory->exec_also, memory->exec_also_backend, start, size);
}
static inline void exec_hooks_code_sync(const ExecHooks *hooks, void *backend, uint64_t start, size_t size) {
    if (!hooks) return;
    if (hooks->code_sync) hooks->code_sync(backend, start, size);
    else hooks->invalidate(backend, start, size);
}
static inline void exec_code_sync(const GuestMemory *memory, uint64_t start, size_t size) {
    exec_hooks_code_sync(memory->exec, memory->exec_backend, start, size);
    exec_hooks_code_sync(memory->exec_also, memory->exec_also_backend, start, size);
}
static inline void exec_host_block(const GuestMemory *memory) {
    if (memory && memory->exec) memory->exec->host_block(memory->exec_backend);
}
static inline void exec_host_unblock(const GuestMemory *memory) {
    if (memory && memory->exec) memory->exec->host_unblock(memory->exec_backend);
}

#endif
