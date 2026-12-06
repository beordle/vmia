#ifndef ELF_RUNTIME_CORE_INSTANCE_CODE_SHARE_H
#define ELF_RUNTIME_CORE_INSTANCE_CODE_SHARE_H

// The memory the processes of an instance share for the execution engine's translations
// (refactor/27-shared-translations.md): which blocks are translated already, where their code is
// in the banks every process has at the same address, and how much of those banks is handed out.
// Its layout is the engine's (engine/shadow/x86_64_share.h); core only keeps it in the instance's
// shared memory (core/instance/instance.h, KernelInstanceShared) with the lock word that guards its
// changes, and knows nothing of what it holds.
//
// Host state, as the image table is: no snapshot saves it, and a restored process does not share.
// Zeroed is empty. Pointer-free. Its pages are touched only as translations are published, so the
// size is address space, not memory, on the hosts that share (Linux); Windows reserves it
// without committing it.

#include <stdatomic.h>
#include <stdint.h>

enum { KERNEL_CODE_SHARE_BYTES = 32 << 20 };

typedef struct KernelCodeShare {
    _Atomic uint32_t lock; // kernel_ptable_lock_word
    uint32_t reserved;
    _Alignas(64) unsigned char area[KERNEL_CODE_SHARE_BYTES];
} KernelCodeShare;

#endif
