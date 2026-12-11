#ifndef ELF_RUNTIME_CORE_FS_VMIA_CTL_H
#define ELF_RUNTIME_CORE_FS_VMIA_CTL_H

// Guest-to-core extensible control device (/dev/vmia, misc 10:240).
//
// Line-oriented request/response protocol over plain read(2)/write(2):
//   write(fd, "status\n", 7) -> read(fd, ...) -> "OK ws=... rev=... gpu=...\n"
//   write(fd, "commit\n", 7) -> read(fd, ...) -> "OK rev=...\n" | "ERR ...\n"
//   write(fd, "version\n", 8) -> "OK vmia 1\n"
//   write(fd, "help\n", 5)    -> "OK commands: version status commit gpu help\n"
//
// Driven by the auto-injected zero-libc static guest command /usr/bin/vmia (guest/ctl/vmia.c),
// or directly from any shell script / AI agent inside the guest.

#include "../fd/files.h"
#include "../types.h"

#include <stdint.h>

struct Instance;

enum {
    KERNEL_VMIA_CTL_INO = 112,
    KERNEL_VMIA_CTL_MAJOR = 10,
    KERNEL_VMIA_CTL_MINOR = 240,
};

void kernel_vmia_ctl_stat(KernelStat *out);
int kernel_vmia_ctl_open(struct Instance *instance, uint64_t kflags, KernelOpened *out);

#endif
