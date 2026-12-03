#ifndef ELF_RUNTIME_WINDOWS_X86_SHADOW_H
#define ELF_RUNTIME_WINDOWS_X86_SHADOW_H

#include "../arch/x86_64/shadow_emit.h"
#include "../core/guest.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern X86BlockEntry x86_shadow_table[X86_TABLE_SIZE];

// Also registers this backend's ExecHooks (core/exec_hooks.h); invalidation goes through them.
int x86_shadow_init(GuestMemory *memory, SRWLOCK *memory_lock, int trace);
uintptr_t x86_shadow_lookup_or_translate(uint64_t guest_rip);
void x86_shadow_reset_all(void);
LONG WINAPI x86_shadow_handle_veh(EXCEPTION_POINTERS *exception);

typedef struct {
    uint64_t blocks_translated;
    uint64_t direct_patches;
    uint64_t invalidations;
    uint64_t write_watch_faults;
    uint64_t shadow_bytes_used;
} X86ShadowStats;

X86ShadowStats x86_shadow_stats(void);

#endif
