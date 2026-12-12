#ifndef ELF_RUNTIME_CORE_TASK_EXECVE_H
#define ELF_RUNTIME_CORE_TASK_EXECVE_H

// execve, once for every host (refactor/35-exec-phases.md): the order of its phases, what each may
// do and what follows a failure in each are Linux's, here; a host says only how its images are made
// and replaced (KernelExecHost).
//
//   A  prepare: the program read and checked (kernel_exec_copy, kernel_program_prepare, the host's
//      check); can fail, changes nothing; a call parked in B takes it back (kernel_exec_prepared).
//   vfork child: its program runs in another process (start_elsewhere), or this thread becomes
//      that process and goes on to C; there is no B, the child has one thread.
//   B  the other threads end (kernel_exec_end_threads): can fail (the caller was killed), can park.
//   build: what can fail of the new image, made beside the old one, the other threads gone.
//   C  the point of no return: the process runs the new program (kernel_process_exec), its
//      close-on-exec descriptors close, its signal handlers reset, and the host replaces the image.
//      A failure there ends the process with SIGSEGV, as Linux's force_fatal_sig does.

#include "core/fd/files.h"
#include "core/task/program.h"
#include "core/task/task.h"

typedef struct KernelExecHost {
    // Optional, in A: custom binary format preparation (e.g. Mach-O on Darwin). NULL uses ELF.
    int (*prepare)(void *context, KernelFiles *files, KernelProgram *program);
    // Optional, in A: whether this host can run `program` at all. 0, or a negative errno (ENOEXEC).
    int (*check)(void *context, const KernelProgram *program);
    // A vfork child's program runs in a process of its own. 1 with *result the call's value (the
    // thread is the parent's again: kernel_vfork_join's value, or a negative errno), or 0: this
    // thread runs that process now (a host fork of the worker's), whose files are *files (the vfork
    // child's moved into it), and goes on to C. It may take `program` (leaving it empty). NULL: a
    // host that cannot (ENOSYS).
    int (*start_elsewhere)(void *context, KernelTask *task, KernelProgram *program, KernelFiles **files,
                           int64_t *result);
    // Optional, after B: makes what can fail of the new image, beside the old one. 0 or a negative
    // errno, with the old image as it was.
    int (*build)(void *context, KernelTask *task, KernelProgram *program);
    // C: the old image goes and the new one is the process's, and the call's registers (task->regs)
    // become the new program's entry state, which the thread's engine state is too. The call then
    // ends as any other does (kernel_syscall_exit, returning 0 in them): a tracer sees its exit stop
    // after PTRACE_EVENT_EXEC, with the new program's registers, and the thread goes on into the
    // program from there. It may take `program`.
    // 0, or a negative errno when the process cannot go on: then the host's default action of
    // SIGSEGV runs (it need not return), or a process that ends alone ends, and the call returns 0
    // with task->exiting set: the dispatcher ends the thread rather than start the program.
    int (*replace)(void *context, KernelTask *task, KernelProgram *program);
} KernelExecHost;

// execve(args[0] path, args[1] argv, args[2] envp) of `task`, whose files are `files` and memory
// `memory`. 0 as the new program starts, a negative errno with the old one going on, or what
// start_elsewhere answers; KERNEL_PARK when B parked.
int64_t kernel_execve(KernelTask *task, KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                      const KernelExecHost *host, void *context);

#endif
