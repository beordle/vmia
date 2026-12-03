#ifndef ELF_RUNTIME_WINDOWS_CHILDREN_H
#define ELF_RUNTIME_WINDOWS_CHILDREN_H

// A Windows worker process's relatives: the guest processes it started (fork), which wait4 reaps
// and whose end sends it SIGCHLD, and the one that started it (getppid). Guest pids are Windows
// process ids; a child's exit code says how it ended (windows_exit_signal).

#include "../core/guest.h"
#include "../core/waiter.h"

#include <stdint.h>

// This process's parent: its pid, or 1 for a process that no guest started.
void windows_children_init(int32_t parent);
int32_t windows_parent_pid(void);

// A child started: the table owns `process` (a process handle with SYNCHRONIZE and
// PROCESS_QUERY_LIMITED_INFORMATION) from now on. 0, or a negative Linux errno.
int windows_child_add(void *process, int32_t pid);

// wait4(pid, status, options, rusage), its arguments in `args`: the pid of a child that ended, 0
// with WNOHANG while none has, -ECHILD, -EINTR or -EFAULT. Waiting, it releases what `block`
// says the worker holds.
int64_t windows_children_wait(const GuestMemory *memory, const uint64_t args[6], const KernelBlockHooks *block);

#endif
