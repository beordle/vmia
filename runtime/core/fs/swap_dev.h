#ifndef ELF_RUNTIME_CORE_FS_SWAP_DEV_H
#define ELF_RUNTIME_CORE_FS_SWAP_DEV_H

// /dev/vmia-swap (misc 10:242): a program moves data it does not need now out of its memory, and
// reads it back later (refactor/62-swap-device.md). The node is in /dev only where the host gave the
// instance somewhere to keep the bytes (Instance.swap, core/host_swap.h).
//
// Each open is an empty area of its own, which its descriptors share (dup, fork) and which goes
// with the last of them, however the program ends. It is read and written by offset only (pread,
// pwrite and their vectors): it has no position, no size to ask for and no mapping. The kernel keeps
// none of the bytes.

#include "core/fd/files.h"
#include "core/fs/swap_abi.h"
#include "core/host_swap.h"
#include "core/types.h"

#include <stdint.h>

struct Instance;

enum {
    KERNEL_SWAP_INO = 115,
    KERNEL_SWAP_MAJOR = 10,
    KERNEL_SWAP_MINOR = 242,
};

void kernel_swap_stat(KernelStat *out);
int kernel_swap_open(struct Instance *instance, uint64_t kflags, KernelOpened *out);

// For a host that can move the bytes between the guest's memory and the area itself, without a copy
// in the kernel's: the area that descriptor `fd` of `files` is open on, for a call that writes or
// discards (`writing`) or reads. 0 when the descriptor is not such a device (the call is the
// kernel's to answer), or the negative Linux errno the call returns. The caller holds what a call
// that looks up a descriptor holds (KSYS_LOCK_FILE), and may let go of it before it uses the area:
// a descriptor closed meanwhile makes the host's own operation fail, as ids are not used again.
int64_t kernel_swap_area(KernelFiles *files, int fd, int writing);

#endif
