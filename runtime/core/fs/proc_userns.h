#ifndef ELF_RUNTIME_CORE_PROC_USERNS_H
#define ELF_RUNTIME_CORE_PROC_USERNS_H

#include "core/fs/fs.h"
#include "core/instance/user_namespace.h"

int kernel_proc_userns_open(GuestFdTable *files, int32_t pid, uint64_t ino, KernelUserNsFileKind kind,
                           unsigned flags, KernelOpened *out);
// The path a uid_map, gid_map or setgroups file that kernel_proc_userns_open just made was opened
// by in its procfs `fs` ("PID/uid_map", without the leading slash), which /proc/PID/fd names it by
// (kernel_proc_userns_describe). Nothing for any other file, a namespace's handle (/proc/PID/ns/*)
// included.
void kernel_proc_userns_name(KernelOpened *opened, const void *fs, const char *path);
// KernelFsOps.describe_file of procfs `fs` for such a file it named: "/" and its path. -ENOENT for
// any other.
int kernel_proc_userns_describe(const void *fs, const GuestFdResource *file, char *out, size_t cap);

// An initial namespace's handle (KERNEL_INITNS_HANDLE) as process `pid`'s /proc/PID/ns/NAME.
int kernel_proc_initns_open(GuestFdTable *files, int32_t pid, uint32_t nstype, uint64_t ino, unsigned flags,
                            KernelOpened *out);
#endif
