#ifndef ELF_RUNTIME_CORE_PROC_USERNS_H
#define ELF_RUNTIME_CORE_PROC_USERNS_H

#include "core/fs/fs.h"
#include "core/instance/user_namespace.h"

int kernel_proc_userns_open(GuestFdTable *files, int32_t pid, uint64_t ino, KernelUserNsFileKind kind,
                           unsigned flags, KernelOpened *out);

// An initial namespace's handle (KERNEL_INITNS_HANDLE) as process `pid`'s /proc/PID/ns/NAME.
int kernel_proc_initns_open(GuestFdTable *files, int32_t pid, uint32_t nstype, uint64_t ino, unsigned flags,
                            KernelOpened *out);
#endif
