#ifndef ELF_RUNTIME_HOST_DARWIN_SHADOW_SHARE_H
#define ELF_RUNTIME_HOST_DARWIN_SHADOW_SHARE_H

// The shared banks of the AArch64 engine's shared translations on macOS (engine/shadow/share.h,
// ShadowSharedBanks; engine/shadow/aarch64.h, "Shared translations"; refactor/27-shared-translations.md,
// section 15). Compiled only: nothing here has run on a Mac.
//
// The banks' code is one Mach memory entry (mach_make_memory_entry_64, MAP_MEM_NAMED_CREATE), mapped
// read-execute at `base` and again, read-write, at an alias the engine's writes go through
// (darwin_shared_write, darwin_shared_patch); each bank's header (its first
// SHADOW_SHARED_HEADER_BYTES) is memory of the process's own, which the engine writes once as it
// starts. A view for another engine of the host process (a guest window's in-process fork) maps the
// same code again (mach_vm_remap, no copy) with a header of its own. Every mapping is inherited
// shared (VM_INHERIT_SHARE), so a host fork's child keeps them.
//
// The engine's code is not MAP_JIT memory: a hardened runtime runs it only with the entitlement
// com.apple.security.cs.allow-unsigned-executable-memory (or without the hardened runtime), which is
// to be checked on a Mac before sharing is turned on there.

#include "../../engine/shadow/share.h"

#include <mach/mach.h>
#include <stddef.h>
#include <stdint.h>

enum { DARWIN_SHARED_VIEWS = 128 };

typedef struct {
    uintptr_t base;
    size_t count;
    mach_port_t entry;       // the code's memory entry
    unsigned char *writable; // the code read-write, at base's offsets
    // Where the engines of this host process have the banks: base, and the views made since.
    uintptr_t places[1 + DARWIN_SHARED_VIEWS];
    size_t place_count;
} DarwinSharedBanks;

// Makes `count` banks: 0, or -1 (nothing made).
int darwin_shared_banks_make(DarwinSharedBanks *banks, size_t count);
// Another place of the banks for another engine of the process: its address, 0 when there is none.
uintptr_t darwin_shared_banks_view(DarwinSharedBanks *banks);
// What AArch64ShadowHost.write_code and patch_code do at an address of the banks (a header, or the
// code through the alias), with the instruction cache made to see it: 1 when `destination` is the
// banks', 0 when it is not (the caller writes it as its own).
int darwin_shared_write(const DarwinSharedBanks *banks, void *destination, const void *source, size_t size);
int darwin_shared_patch(const DarwinSharedBanks *banks, uint32_t *site, uint32_t instruction);

#endif
