#ifndef ELF_RUNTIME_CORE_SYS_PROCESS_H
#define ELF_RUNTIME_CORE_SYS_PROCESS_H

// Process identity over the instance's process table (core/process_table.h): getpid, getppid,
// gettid, clone's ids, exit, execve's ids, wait4, waitid, and where kill and its kin go. Every id
// the guest sees comes from the table; the worker hands over host identities (a host pid, a
// Windows process id, a host tid) and gets them back only to reach host processes and threads.
//
// A process without a table (KernelProcess.instance NULL, or no `processes` in it: the macOS
// worker) leaves all of this to the worker's operations, with the host's ids.

#include "process_table.h"
#include "sys_exec.h"
#include "sys_task.h"
#include "task.h"

// The process table of `process`'s instance, or NULL.
KernelProcessTable *kernel_process_table(const KernelProcess *process);

// The instance's first process: `task` is its first thread, `host` and `host_thread` what the
// host knows them by, `program` what it runs (kernel_process_show), or NULL when the host chooses
// it later. Gives the process its pid (1 in a new instance) and the thread its tid. 0 or a
// negative errno.
int kernel_process_start(KernelTask *task, int64_t host, int64_t host_thread, const KernelExec *program);

// The process runs `program` now: its name, executable and arguments go to the table, where
// other processes' /proc/PID reads them (kernel_ptable_set_program); its own /proc/self shows
// them from its own memory (kernel_program_show). kernel_process_start and kernel_process_exec
// call it; a host calls it itself for a first program it chooses after kernel_process_start.
// Nothing without a table.
void kernel_process_show(KernelProcess *process, const KernelExec *program);

// In a new process that fork made of its parent, which handed it `pid` (the clone's
// KernelCloneArgs.pid): `task`, the thread that forked, is its only thread now.
void kernel_process_forked(KernelTask *task, int32_t pid, int64_t host, int64_t host_thread);

// clone, fork and vfork with the table (sys_task.h). `create` is the host's GUEST_CLONE_THREAD
// or GUEST_FORK, with the KernelCloneArgs in args[0..4] and the new task's id in args[5]: it
// returns the host identity of what it made (a host thread; a host process in the parent), 0 in
// a fork child and as a vfork child starts, or a negative errno. Writes the tid words.
int64_t kernel_clone_task(KernelTask *task, const KernelCloneArgs *request, int kind,
                          int64_t (*create)(KernelTask *task, int kind, const uint64_t args[6], void *context),
                          void *context);

// execve, once the new program is known to be loadable: every other thread of the process ends,
// as Linux's de_thread ends them. Each is marked exiting, gets SIGKILL and is interrupted
// (kernel_signal_end_others), and the host ends it where it next reaches the kernel: a system
// call's entry or end (the dispatcher returns GUEST_EXIT_THREAD for it), or a safe point of its
// engine. Meanwhile `task` lets go of its locks (kernel_block_begin) and waits for each to leave
// the thread list (kernel_task_unlink), interrupting the ones left again now and then; it holds
// its locks again on return. 0 once `task` is the only thread, or -EINTR when another thread's
// execve ends `task` first: the dispatcher then ends it.
int kernel_exec_end_threads(KernelTask *task);

// execve went past the point of no return in `task`: the process runs `program` now
// (kernel_process_show), and the thread is its first one, whose tid is the pid.
void kernel_process_exec(KernelTask *task, const KernelExec *program);

// A thread that is not its process's last one ends.
void kernel_task_exit(KernelTask *task);

// The process ends with wait status `status` (exit(code): code << 8), before the host ends it.
// A process the host kills is marked ended by the worker that owns its host child
// (kernel_ptable_host_exited).
void kernel_process_exit(KernelProcess *process, int32_t status);

// SIGCHLD's disposition changed (sigaction, execve): whether the process's children leave zombies.
void kernel_process_sigchld_changed(KernelProcess *process);

int64_t kernel_getpid(KernelTask *task);
int64_t kernel_getppid(KernelTask *task);
int64_t kernel_gettid(KernelTask *task);
int64_t kernel_wait4(KernelTask *task, const uint64_t args[6]);
int64_t kernel_waitid(KernelTask *task, const uint64_t args[6]);
// prctl(PR_SET_CHILD_SUBREAPER, value) and prctl(PR_GET_CHILD_SUBREAPER, address).
int64_t kernel_child_subreaper(KernelTask *task, int set, uint64_t argument);
// setpgid, getpgid, getsid and setsid as JOB_SET_GROUP, JOB_GET_GROUP, JOB_GET_SESSION and
// JOB_SET_SESSION, with Linux's arguments.
int64_t kernel_job_control(KernelTask *task, enum GuestJobOperation operation, int32_t pid, int32_t pgid);

// Sends `info` to guest process or thread ids through the host (HostProc.send_signal), which
// gets host identities: `target` and `group` as kill and tgkill take them.
int64_t kernel_process_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                              const LinuxSignalfdSiginfo *info);

// The guest pid of a host process that the host reports (a lock's owner, a socket's peer, a
// signal's sender), for the process whose system call runs now: 0 for one outside the instance,
// as Linux reports a process of another pid name space. Without a table, `host` itself.
int32_t kernel_pid_of_host(int64_t host);

// The pid of the process whose system call runs now (kernel_current), or 0.
int32_t kernel_current_pid(void);

#endif
