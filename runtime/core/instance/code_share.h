#ifndef ELF_RUNTIME_CORE_INSTANCE_CODE_SHARE_H
#define ELF_RUNTIME_CORE_INSTANCE_CODE_SHARE_H

// The memory the processes of an instance share for the execution engine's translations
// (refactor/27-shared-translations.md): which blocks are translated already, where their code is
// in the banks every process has at the same address, and how much of those banks is handed out.
// Its layout is the engine's (engine/shadow/share.h, ShadowShareArea); core only keeps it in the instance's
// shared memory (core/instance/instance.h, KernelInstanceShared) with the lock word that guards its
// changes, and knows nothing of what it holds.
//
// Two parts: KernelCodeShare, small, with the instance's other records, which every process can
// read (Windows commits them as the instance starts); and KernelCodeShareArea, the engine's index,
// last in the instance's memory, whose pages are taken only as translations are published (Windows
// reserves it, and commits it only for an instance that shares, host/win32's worker).
//
// Host state, as the image table is: no snapshot saves it, and a restored process shares what
// its own instance records (host/linux/engine.h; on other hosts nothing).
// Zeroed is empty. Pointer-free.

#include "core/instance/instance_limits.h"

#include <stdatomic.h>
#include <stdint.h>

enum { KERNEL_CODE_SHARE_BYTES = HOST_CODE_SHARE_BYTES }; // the host's (instance_limits.h)

typedef struct KernelCodeShare {
    _Atomic uint32_t lock; // kernel_ptable_lock_word: the area's changes, and `host`
    uint32_t reserved;
    // The host's own record of the banks: where a host that cannot hand them to its processes by
    // inheritance says how each process finds them (Windows: the broker's holds of their sections,
    // and their address).
    uint64_t host[8];
} KernelCodeShare;

typedef struct KernelCodeShareArea {
    _Alignas(64) unsigned char bytes[KERNEL_CODE_SHARE_BYTES];
} KernelCodeShareArea;

#endif
