#ifndef ELF_RUNTIME_LINUX_PROGRAM_H
#define ELF_RUNTIME_LINUX_PROGRAM_H

// Loading a program into guest memory, for a process's first program and for execve: the ELF
// image, its interpreter (PT_INTERP), the vDSO, the main thread's stack with argv, envp and auxv.
//
// Two steps, so that execve can fail without changing the process: core prepares the program
// (core/task/program.h), install replaces the guest's memory with it.

#include "engine.h"
#include "memory.h"
#include "core/instance/instance.h"
#include "core/task/program.h"

typedef struct {
    KernelProgram program; // prepared by kernel_program_prepare (core/task/program.h)
} LinuxPreparedProgram;

// Maps the prepared program into `space`, which holds no guest mappings, and builds the initial
// stack, whose auxiliary vector describes the guest's CPU with `cpu`. The images are the ones
// `instance`'s processes share (core/task/image.h; NULL: copies of the process's own). Returns 0
// with `out` ready for LinuxEngine.start, and the files' contents released (kernel_program_loaded),
// or a negative Linux errno, after which the space is in no state to run.
int linux_program_install(LinuxAddressSpace *space, Instance *instance, LinuxPreparedProgram *prepared,
                          const GuestCpuAux *cpu, LinuxProgram *out);

void linux_program_release(LinuxPreparedProgram *prepared);

#endif
