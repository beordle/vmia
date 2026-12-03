#ifndef ELF_RUNTIME_LINUX_PROGRAM_H
#define ELF_RUNTIME_LINUX_PROGRAM_H

// Loading a program into guest memory, for a process's first program and for execve: the ELF
// image, its interpreter (PT_INTERP), the vDSO, the main thread's stack with argv, envp and auxv.
//
// Two steps, so that execve can fail without changing the process: core prepares the program
// (core/program.h), install replaces the guest's memory with it.

#include "engine.h"
#include "memory.h"
#include "../core/program.h"

typedef struct {
    KernelProgram program;    // prepared by kernel_program_prepare (core/program.h)
    GuestCodeImage images[3]; // after install: what LinuxProgram.images points to
} LinuxPreparedProgram;

// Maps the prepared program into `space`, which holds no guest mappings, and builds the initial
// stack, whose auxiliary vector describes the guest's CPU with `cpu`. Returns 0 with `out` ready
// for LinuxEngine.enter, and the files' contents released (kernel_program_loaded), or a negative
// Linux errno, after which the space is in no state to run.
int linux_program_install(LinuxAddressSpace *space, LinuxPreparedProgram *prepared, const GuestCpuAux *cpu,
                          LinuxProgram *out);

void linux_program_release(LinuxPreparedProgram *prepared);

#endif
