#ifndef ELF_RUNTIME_CORE_HOST_HAL_H
#define ELF_RUNTIME_CORE_HOST_HAL_H

#include "types.h"
#include "waiter.h"

// Minimal OS-layer Hardware/Host Abstraction Contract (Playbook §3.2).
// Platforms (macos/, windows/) implement these thin primitives while
// Linux semantics live in runtime/core/.
typedef struct HostHal {
    int (*sample_clock)(uint32_t clock_id, int resolution, int64_t out_ts[2]);
    int (*get_random)(void *buf, size_t len);
    int (*nanosleep_ns)(int64_t duration_ns, const KernelBlockHooks *hooks);
    void (*yield_thread)(void);
    int64_t (*host_pid)(void);
} HostHal;

#endif
