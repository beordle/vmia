#ifndef VMIA_CORE_PROC_MEM_H
#define VMIA_CORE_PROC_MEM_H

// /proc/PID/mem (refactor/32-ptrace.md): process PID's memory at the file's offsets, which are its
// addresses. It is opened, as Linux's mem_open, by whoever may trace the process (or the process
// itself), and names the address space the process had then: once it runs another program, reads
// and writes do nothing (0). Reads and writes are a debugger's (FOLL_FORCE): what the guest may
// not read (PROT_NONE) or write (its code) too. They stop at the first byte they cannot move; one
// that moves nothing fails with EIO. The bytes come through the process's relay (core/task/remote.h).
//
// Its open file description is the process's until another process holds it (a fork child, a
// descriptor sent in SCM_RIGHTS), then the instance's: one position for all, as Linux's
// (core/fd/shared_status.h). A snapshot refuses the file.

#include "core/fs/fs.h"

#include <stdint.h>

// Opens it for process `pid` (canonical), with inode `ino` and owner `uid`, `gid`: 0, -EACCES (the
// caller may not trace it: PTRACE_MODE_ATTACH_FSCREDS), -ENOENT (it is gone), -ENOTDIR, -ENOMEM.
// `fs` is the procfs that opens it (kernel_proc_mem_of).
int kernel_proc_mem_open(const void *fs, int32_t pid, uint64_t ino, uint32_t uid, uint32_t gid, uint64_t kflags,
                         KernelOpened *out);
// The file of shared description `id`, which this process of `instance` holds (procfs's
// KernelFsOps.adopt_description): the pid of the process it names, or a negative Linux errno;
// then its inode and owner, which procfs knows (kernel_proc_mem_owner).
int32_t kernel_proc_mem_adopt(const void *fs, struct Instance *instance, KernelObjectId id, GuestFdResource *out);
// Whether `file` is a /proc/PID/mem that procfs `fs` opened (KernelFsOps.owns: the mount that makes it
// again in another process).
int kernel_proc_mem_of(const GuestFdResource *file, const void *fs);
void kernel_proc_mem_owner(const GuestFdResource *file, uint64_t ino, uint32_t uid, uint32_t gid);

#endif
