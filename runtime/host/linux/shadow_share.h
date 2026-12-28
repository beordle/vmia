#ifndef ELF_RUNTIME_HOST_LINUX_SHADOW_SHARE_H
#define ELF_RUNTIME_HOST_LINUX_SHADOW_SHARE_H

// Shared translation banks for Linux shadow engines (engine/shadow/share.h,
// refactor/27-shared-translations.md, refactor/30-persistent-translations.md).
//
// Both host/linux/shadow_x86_64.c and host/linux/shadow_aarch64.c share this single
// implementation of memfd allocation, dual RX/RW views, per-view mappings, cross-process
// futex locking, image identity lookup, and persistent translation cache load/save.
// Each architecture supplies only its bank layout and per-process header mapping via
// `linux_shadow_share_layout`.

#include "../../engine/shadow/share.h"
#include "engine.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *name; // diagnostic prefix (e.g. "vmia-x86-shadow")
    size_t banks;     // how many, SHADOW_SHARED_MAX_BANKS at most
    size_t code_end;  // bytes in a bank up to the end of shared code
    size_t cell_bytes; // bytes of copy-on-write cells at a bank's end (0 when none)
    size_t empty_cell; // offset of the empty block header in a bank's header (when cell_bytes > 0)
    // Maps the per-process headers (SHADOW_SHARED_HEADER_BYTES each) for `count` banks at `base`.
    // Returns 0 on success, -1 on failure.
    int (*map_headers)(unsigned char *base, size_t count);
    // Optional fatal error reporter (when NULL, falls back to aborting or returning error).
    void (*code_failure)(const char *reason);
    // Optional hook called at the start of linux_shadow_share_reserve (e.g. perf_map_open).
    void (*on_reserve)(void);
} LinuxShadowShareLayout;

// Defined once by the linked Linux shadow engine (shadow_x86_64.c or shadow_aarch64.c).
extern const LinuxShadowShareLayout linux_shadow_share_layout;

// Initializes the shared banks in this worker after the instance's shared state is attached.
void linux_shadow_share_start(const LinuxEngineConfig *config);

// Claims the shared banks for a newly opened address space: the base banks for the first space,
// or an additional view for subsequent guest-window spaces. Returns NULL if sharing is inactive.
const ShadowSharedBanks *linux_shadow_share_take(const LinuxAddressSpace *space);

// Releases `banks` if opening an engine failed before it took ownership.
void linux_shadow_share_release(const ShadowSharedBanks *banks);

// Returns the writable RW view of shared code at `address`, or NULL if `address` is not inside
// a shared bank's code range (at base or in any view).
unsigned char *linux_shadow_share_writable(const void *address);
int linux_shadow_share_readonly(const void *address);

#endif
