#ifndef ELF_RUNTIME_HOST_NOMMU_MEM_OPS_H
#define ELF_RUNTIME_HOST_NOMMU_MEM_OPS_H

// Shared HostMem syscall table (mmap, map_file, munmap, mprotect, mremap, madvise,
// mincore, msync, brk) for all no-MMU workers (WebAssembly and ESP32) whose
// KernelProcess.memory points to the embedded NommuSpace.memory.

#include "core/host.h"

extern const HostMem nommu_host_mem;

#endif
