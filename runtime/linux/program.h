#ifndef ELF_RUNTIME_LINUX_PROGRAM_H
#define ELF_RUNTIME_LINUX_PROGRAM_H

// Loading a program into guest memory, for a process's first program and for execve: the ELF
// image, its interpreter (PT_INTERP), the vDSO, the main thread's stack with argv, envp and auxv.
//
// Two steps, so that execve can fail without changing the process: prepare reads and checks
// everything, install replaces the guest's memory with it.

#include "engine.h"
#include "memory.h"
#include "../core/sys_exec.h"

typedef struct {
    KernelExec exec;         // the program file, argv and envp (core/sys_exec.h)
    ElfImage image;          // planned from exec.data
    unsigned char *interpreter_data;
    size_t interpreter_size;
    ElfImage interpreter;    // planned when image.interpreter is set
    GuestCodeImage images[2]; // after install: what LinuxProgram.images points to
} LinuxPreparedProgram;

// Plans the program in `prepared->exec` (filled by the caller) and reads its interpreter through
// `files`. Changes nothing else. Returns 0 or a negative Linux errno; on error the caller still
// releases `prepared`.
int linux_program_prepare(KernelFiles *files, LinuxPreparedProgram *prepared);

// Maps the prepared program into `space`, which holds no guest mappings, and builds the initial
// stack. Returns 0 with `out` ready for LinuxEngine.enter, or a negative Linux errno, after which
// the space is in no state to run.
int linux_program_install(LinuxAddressSpace *space, LinuxPreparedProgram *prepared, LinuxProgram *out);

void linux_program_release(LinuxPreparedProgram *prepared);

#endif
