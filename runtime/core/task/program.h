#ifndef ELF_RUNTIME_CORE_PROGRAM_H
#define ELF_RUNTIME_CORE_PROGRAM_H

// A program ready to load, for a process's first program and for execve: the ELF file and its
// interpreter (PT_INTERP) read through the mount table and planned (core/task/elf.c). What is left to a
// host is where the planned images go in its address space, and the initial stack
// (guest_initial_stack).
//
// Preparing changes nothing in the process, so execve can fail without harm; a host replaces the
// old program only once the new one is prepared.

#include "core/task/sys_exec.h"
#include "core/fs/builtin.h"
#include "core/task/image.h"

typedef struct {
    GuestMachine machine; // GUEST_X86_64, GUEST_I386, GUEST_AARCH64 or GUEST_AARCH32 (resolved when prepared with GUEST_ANY)
    KernelExec exec;  // the program file, argv and envp (sys_exec.h)
    ElfImage image;   // planned from exec.contents
    KernelFileBytes interpreter_contents;
    GuestFileDescription *interpreter_file; // open, with a reference, until loaded
    ElfImage interpreter; // planned when image.interpreter is set
    // What the personality whose program it is planned beside it: a heap block, freed with the
    // program. NULL: a Linux program.
    void *personality;
} KernelProgram;

// The files a host loads the program's images from (core/task/image.h, kernel_image_fill).
static inline KernelImageFile kernel_program_image(const KernelProgram *program) {
    return (KernelImageFile){.bytes = &program->exec.contents, .file = program->exec.file};
}
static inline KernelImageFile kernel_program_interpreter_image(const KernelProgram *program) {
    return (KernelImageFile){.bytes = &program->interpreter_contents, .file = program->interpreter_file};
}

// Plans the program in `program->exec`, filled by kernel_exec_open, kernel_exec_file or
// kernel_exec_copy, for `machine`, and reads and plans its interpreter through `files`. Returns 0,
// -LINUX_ENOEXEC for a program that is not a `machine` ELF executable, -LINUX_ELIBBAD for such an
// interpreter, or the errno of reading it. The caller releases `program` either way.
int kernel_program_prepare(KernelFiles *files, GuestMachine machine, KernelProgram *program);
// The machine to prepare `exec` for in `process` (KernelProcess): its own; GUEST_ANY for a worker
// of two (dual_isa); a 32-bit machine (GUEST_I386, GUEST_AARCH32) for its file where the worker runs those
// (KernelProcess.compat).
// kernel_program_prepare with GUEST_ANY takes 64-bit files alone.
struct KernelProcess;
GuestMachine kernel_program_machine(const struct KernelProcess *process, const KernelExec *exec);
void kernel_program_release(KernelProgram *program);

// The host has loaded `program`: the files' contents go (and the interpreter's file), while what
// /proc shows of it stays (kernel_program_show). A running process holds no copy of its program
// file, and its fork children none either.
void kernel_program_loaded(KernelProgram *program);

// Makes `program` what /proc/self shows: its path, arguments and executable.
void kernel_program_show(KernelBuiltinMounts *vfs, const KernelProgram *program);

#endif
