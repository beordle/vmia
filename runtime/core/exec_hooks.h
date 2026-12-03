#ifndef ELF_RUNTIME_CORE_EXEC_HOOKS_H
#define ELF_RUNTIME_CORE_EXEC_HOOKS_H

// Callbacks that the active execution backend (the code that runs guest instructions) exposes to
// the kernel layer. The kernel calls them; it never names a backend.
//
// A backend registers its hooks when it becomes the one running guest code. On macOS the backend
// can change at runtime: a process started on the guest_code path may execve into fixed_native.
// Registration therefore happens where a backend is activated, not once in main. Until a backend
// registers, every hook is a no-op.
//
// Registration is not synchronized: it must happen while the process has a single guest thread
// (process start, or execve, which requires that).
//
// This is the precursor of the Engine interface (refactor/ARCHITECTURE.md); stage 2.6 moves it
// from a global into the process and adds task arguments.

#include "guest.h"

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
    // Nonzero when guest code only ever runs from translations: guest executable memory is data
    // to the backend, so it is mapped readable on the host and never host-executable.
    int translates_all;
    // A private file mapping made an ELF image's code for `image_machine` executable
    // (core/mm.c, elf_mapped_code): `image` is that code and its entry points, valid during the
    // call. A backend that translates ahead of time takes note, and translates it once the calling
    // thread has left the kernel: here the address space is locked for writing and the process's
    // kernel locks are held. Optional (NULL).
    void (*image_mapped)(const GuestCodeImage *image);
    GuestMachine image_machine;
} ExecHooks;

// hooks must stay valid for the life of the process. NULL restores the no-op hooks.
void exec_hooks_set(const ExecHooks *hooks);
const ExecHooks *exec_hooks(void);

static inline void exec_invalidate(uint64_t start, size_t size) { exec_hooks()->invalidate(start, size); }
static inline void exec_host_block(void) { exec_hooks()->host_block(); }
static inline void exec_host_unblock(void) { exec_hooks()->host_unblock(); }
// Whether the backend wants to hear of the ELF images for `machine` the guest maps.
static inline int exec_wants_images(GuestMachine machine) {
    return exec_hooks()->image_mapped && exec_hooks()->image_machine == machine;
}
// The code of an ELF image for exec_hooks()->image_machine became executable: core/mm.c calls it
// for the file mappings it makes, a host that maps a whole library its own way for that library.
static inline void exec_image_mapped(const GuestCodeImage *image) {
    if (exec_hooks()->image_mapped) exec_hooks()->image_mapped(image);
}

#endif
