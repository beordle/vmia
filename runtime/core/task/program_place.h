#ifndef ELF_RUNTIME_CORE_TASK_PROGRAM_PLACE_H
#define ELF_RUNTIME_CORE_TASK_PROGRAM_PLACE_H

// A prepared program (core/task/program.h) into an address space that core/mm keeps, for a process's
// first program and for execve: the main thread's stack, the program, its interpreter, the vDSO (ARM's
// vectors page) and the initial stack, in the order and at the places core/mm/mm.h's layout gives.

#include "core/mm/mm.h"
#include "core/task/program.h"

typedef struct {
    GuestAddress sp, entry;
    GuestAddress vdso;       // 0: none (ARM)
    GuestAddress stack;      // where the main thread's stack starts, MM_STACK_BYTES long
    GuestAddress interpreter_base; // 0: none
    uint64_t base, brk;      // the program's own image, [base, brk): the heap grows from brk
    GuestMachine machine;
} KernelProgramPlaced;

// `view` holds no guest mapping, and its page size and bounds are those of a program of this machine:
// a 32-bit one's end at the ABI's TASK_SIZE, with a gap above its arena for the stack. The images are
// the ones `instance`'s processes share (core/task/image.h; NULL: copies of the process's own). `cpu`
// is what the auxiliary vector says of the guest's CPU, `random` its AT_RANDOM. Returns 0 with the
// files' contents released (kernel_program_loaded), or a negative Linux errno, after which the space is
// in no state to run.
int kernel_program_place(const MmSpace *view, struct Instance *instance, KernelProgram *program,
                         const GuestCpuAux *cpu, const unsigned char random[16], KernelProgramPlaced *out);

// The first part of it, for a program whose initial stack is not Linux's (a Mach-O one): the stack's
// memory, the program and its interpreter, with `sp` and `vdso` left 0 and the files' contents kept.
int kernel_program_place_images(const MmSpace *view, struct Instance *instance, KernelProgram *program,
                                KernelProgramPlaced *out);

#endif
