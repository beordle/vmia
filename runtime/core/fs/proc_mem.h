#ifndef VMIA_CORE_PROC_MEM_H
#define VMIA_CORE_PROC_MEM_H

// /proc/PID/mem (refactor/32-ptrace.md): process PID's memory at the file's offsets, which are its
// addresses. It is opened, as Linux's mem_open, by whoever may trace the process (or the process
// itself), and names the address space the process had then: once it runs another program, reads
// and writes do nothing (0). A read stops at the first byte that cannot be read, a write at the
// first that cannot be written, as a debugger writes (FOLL_FORCE: its code too); one that does
// nothing fails with EIO. The bytes come through the process's relay (core/task/remote.h).
//
// A fork child's descriptor is a copy, with a position of its own (Linux's is the one description,
// shared). A snapshot refuses the file.

#include "core/fs/fs.h"

#include <stdint.h>

// Opens it for process `pid` (canonical), with inode `ino` and owner `uid`, `gid`: 0, -EACCES (the
// caller may not trace it), -ENOENT (it is gone), -ENOTDIR, -ENOMEM.
int kernel_proc_mem_open(int32_t pid, uint64_t ino, uint32_t uid, uint32_t gid, uint64_t kflags, KernelOpened *out);

#endif
