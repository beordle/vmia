// execve, once for every host (core/task/execve.h).

#include "execve.h"
#include "core/event/park.h"
#include "core/task/sys_exec.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/vfork.h"
#include "../linux_errno.h"

enum { SIGSEGV_ = 11 };

int64_t kernel_execve(KernelTask *task, KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                      const KernelExecHost *host, void *context) {
    KernelProgram program = {0};
    int64_t error = 0;
    // A: prepared now, or taken back from B's park.
    if (!kernel_exec_prepared(task, &program)) {
        error = kernel_exec_copy(files, memory, args[0], args[1], args[2], kernel_compat_call(task) ? 4 : 8,
                                 &program.exec);
        if (!error) error = host->prepare ? host->prepare(context, files, &program)
                                          : kernel_program_prepare(files, kernel_program_machine(task->process, &program.exec), &program);
        if (!error && host->check) error = host->check(context, &program);
    }
    if (!error && kernel_vfork_active(task->process)) {
        int64_t result = -LINUX_ENOSYS;
        if (!host->start_elsewhere || host->start_elsewhere(context, task, &program, &files, &result)) {
            kernel_program_release(&program);
            return result;
        }
        // This thread is the vfork child's process now: its only thread, with nothing to end.
    } else if (!error) {
        // B. Parked, the park keeps the program (and *program is empty).
        error = kernel_exec_end_threads(task, &program);
    }
    if (!error && host->build) error = host->build(context, task, &program);
    if (!error) error = kernel_files_unshare_table(files);
    if (error) {
        kernel_program_release(&program);
        return error;
    }
    // C: the point of no return.
    kernel_process_exec(task, &program.exec);
    guest_fd_close_on_exec(files->table);
    kernel_signal_on_exec(task);
    task->process->vdso_sigreturn = 0; // the new program's vDSO's, which the host sets
    task->process->vdso_sigreturn_legacy = 0;
    if (task->process->dual_isa && program.machine) {
        task->process->machine = program.machine;
        files->machine = program.machine;
    }
    error = host->replace(context, task, &program);
    kernel_program_release(&program);
    // The old program is gone and the new one is not there: the process ends, as Linux's force_sigsegv
    // ends it. A process that ends alone ends here, and this thread with it as the call returns
    // (task->exiting).
    if (error) {
        kernel_signal_fatal(task->process, SIGSEGV_);
        if (kernel_process_ending(task->process) >= 0) kernel_process_end_apply(task->process);
    }
    return 0;
}
