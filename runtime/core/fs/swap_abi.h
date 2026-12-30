#ifndef ELF_RUNTIME_CORE_FS_SWAP_ABI_H
#define ELF_RUNTIME_CORE_FS_SWAP_ABI_H

// What a guest program and /dev/vmia-swap (core/fs/swap_dev.h) agree on. A guest may include this
// file as it is.

#include <stdint.h>

#define VMIA_SWAP_DEVICE "/dev/vmia-swap"

struct vmia_swap_range {
    uint64_t offset;
    uint64_t size;
};

// The range's bytes are not needed any more; reading them gives zeros. Numbered as Linux's _IOC
// numbers it: _IOW(0xB8, 0, struct vmia_swap_range).
#define VMIA_SWAP_DISCARD 0x4010B800u

#endif
