#ifndef ELF_RUNTIME_HOST_DARWIN_SHADOW_SHARE_H
#define ELF_RUNTIME_HOST_DARWIN_SHADOW_SHARE_H

// The shared banks of the AArch64 engine's shared translations on macOS (engine/shadow/share.h,
// ShadowSharedBanks; engine/shadow/aarch64.h, "Shared translations"; refactor/27-shared-translations.md,
// section 15).
//
// Two host-side backing modes are supported:
// - DARWIN_SHADOW_SHARE_DUAL_MAP (Route A, default): one Mach memory entry mapped read-execute at
//   `base` and read-write at `writable` (VM_INHERIT_SHARE across host fork). Requires
//   com.apple.security.cs.allow-unsigned-executable-memory under Hardened Runtime.
// - DARWIN_SHADOW_SHARE_JIT (Route B, fallback or explicit): MAP_JIT private banks with per-thread
//   hardware W^X (APRR). Requires only com.apple.security.cs.allow-jit; supports on-disk
//   share_cache persistence and inherits preloaded code across fork/exec without cross-process
//   shared writes.

#include "../../engine/shadow/share.h"

#include <mach/mach.h>
#include <stddef.h>
#include <stdint.h>

enum { DARWIN_SHARED_VIEWS = 128 };

typedef enum {
    DARWIN_SHADOW_SHARE_NONE = 0,
    DARWIN_SHADOW_SHARE_DUAL_MAP = 1,
    DARWIN_SHADOW_SHARE_JIT = 2,
} DarwinShadowShareMode;

typedef struct {
    DarwinShadowShareMode mode;
    uintptr_t base;
    size_t count;
    mach_port_t entry;       // Route A: the code's memory entry (MACH_PORT_NULL in Route B)
    unsigned char *writable; // Route A: RW alias at base's offsets; Route B: MAP_JIT base
    // Where the engines of this host process have the banks: base, and the views made since.
    uintptr_t places[1 + DARWIN_SHARED_VIEWS];
    size_t place_count;
} DarwinSharedBanks;

// Makes `count` banks using `requested` mode. When `requested` is DARWIN_SHADOW_SHARE_DUAL_MAP
// and the host rejects unsigned executable memory (e.g. Hardened Runtime without
// allow-unsigned-executable-memory), automatically falls back to DARWIN_SHADOW_SHARE_JIT if
// `allow_fallback` is non-zero. Returns 0 on success, or -1 (nothing made).
int darwin_shared_banks_make(DarwinSharedBanks *banks, size_t count, DarwinShadowShareMode requested,
                             int allow_fallback);
// Another place of the banks for another engine of the process: its address, 0 when there is none.
uintptr_t darwin_shared_banks_view(DarwinSharedBanks *banks);
// What AArch64ShadowHost.write_code and patch_code do at an address of the banks (a header, or the
// code through the alias), with the instruction cache made to see it: 1 when `destination` is the
// banks' in Route A, 0 when it is not (or in Route B, where the caller writes via MAP_JIT).
int darwin_shared_write(const DarwinSharedBanks *banks, void *destination, const void *source, size_t size);
int darwin_shared_patch(const DarwinSharedBanks *banks, uint32_t *site, uint32_t instruction);

#endif
