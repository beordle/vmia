#ifndef ELF_RUNTIME_CORE_SYS_PROCESS_H
#define ELF_RUNTIME_CORE_SYS_PROCESS_H

// Process identity over the instance's process table (core/instance/process_table.h): getpid, getppid,
// gettid, clone's ids, exit, execve's ids, wait4, waitid, and where kill and its kin go. Every id
// the guest sees comes from the table; the worker hands over host identities (a host pid, a
// Windows process id, a host tid) and gets them back only to reach host processes and threads.

#include "core/fd/fd_table.h"
#include "core/instance/control.h"
#include "core/instance/process_table.h"
#include "core/task/program.h"
#include "core/task/sys_exec.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

// The process table of `process`'s instance, or NULL.
KernelProcessTable *kernel_process_table(const KernelProcess *process);

// The instance's first process: `task` is its first thread, `host` and `host_thread` what the
// host knows them by, `program` what it runs (kernel_process_show), or NULL when the host chooses
// it later. Gives the process its pid (1 in a new instance) and the thread its tid. 0 or a
// negative errno.
int kernel_process_start(KernelTask *task, int64_t host, int64_t host_thread, const KernelExec *program);

// A process that comes into the instance from outside it (vmia exec, core/instance/control.h),
// before its worker exists: its pid, with no parent in the instance and in a session of its own, as
// the first process has, which is how Linux shows a process that nsenter brings into a pid
// namespace. Its worker takes the pid as a fork child does (kernel_process_forked); a host that
// cannot start one lets go of it (kernel_ptable_discard). The pid, or a negative errno (-EAGAIN:
// the table is full).
int32_t kernel_process_reserve_outside(KernelProcessTable *table);

// vmia exec's request (`request`, `size`: ControlExec's bytes), in the instance that takes it,
// before the host starts the process's worker: the request is checked (kernel_control_exec_decode,
// and its --user) and the process's pid reserved (kernel_process_reserve_outside). The pid, or a
// negative errno with why in `message`, for the client.
int32_t kernel_process_admit_outside(KernelProcessTable *table, const void *request, size_t size, char *message,
                                     size_t capacity);

// In the worker of that process, once it is guest process task->process->pid (kernel_process_forked)
// with its mounts and standard streams, before its program: the request's credentials (--user's,
// else the instance's first process's, kernel_cred_initial), its working directory (-w, else the
// root), and its program, found in the request's PATH as execvp finds one (kernel_exec_search) into *program for
// kernel_program_prepare. 0, or a negative errno with what failed in `message` ("-w DIR", or
// "cannot run PROGRAM"): the worker reports it with the errno on its standard error, which is the
// client's, and ends with status 125, as a first process whose program cannot run does.
int kernel_process_enter_outside(KernelTask *task, KernelFiles *files, const ControlExec *exec, KernelExec *program,
                                 char *message, size_t capacity);

// The process runs `program` now: its name, executable and arguments go to the table, where
// other processes' /proc/PID reads them (kernel_ptable_set_program); its own /proc/self shows
// them from its own memory (kernel_program_show). kernel_process_start and kernel_process_exec
// call it; a host calls it itself for a first program it chooses after kernel_process_start.
// Nothing without a table.
void kernel_process_show(KernelProcess *process, const KernelExec *program);

// In a new process that fork made of its parent, which handed it `pid` (the clone's
// KernelCloneArgs.pid): `task`, the thread that forked, is its only thread now.
void kernel_process_forked(KernelTask *task, int32_t pid, int64_t host, int64_t host_thread);

// RLIMIT_NOFILE's soft limit of `process`, as its record has it (kernel_ptable_process_nofile),
// into `table`, its descriptors, which gives none at or above it: where a process starts in a
// worker of its own (an exec record's, a restore), and when another process changed its limit
// (prlimit: kernel_process_take_nofile). Nothing without a process table.
void kernel_process_sync_nofile(KernelProcess *process, GuestFdTable *table);
// As kernel_process_sync_nofile, when another process changed `process`'s limit since (prlimit
// marks it, kernel_ptable_take_nofile_change): what a thread of it does as it looks again before its
// next call (kernel_observe_refresh). Nothing else touches the table's soft limit, which a host may
// keep apart from the record (the Darwin guest's).
void kernel_process_take_nofile(KernelProcess *process, GuestFdTable *table);

// A fork child that runs in the host process that forks, in an address space of its own
// (refactor/22-single-process.md, section 15; the caller copies the memory, mm_fork_copy): `child`,
// zeroed but for its memory, its locks and its futex words (KernelProcess.futex_words: the
// parent's when the host gives none), becomes a copy of the process of `task` as Linux's fork makes
// one, as kernel_vfork_start makes a vfork child's: the dispositions (cleared with
// KERNEL_CLONE_CLEAR_SIGHAND), what the host ignores, the signal frames; a copy of the descriptor
// table of `task`'s process (its open file descriptions are shared, as fork shares them)
// in `table`, without the pidfd the clone made (KERNEL_PIDFD_CLONING), and of its file state (working
// directory, umask, mounts) in `files`. `child_task`, zeroed, becomes its first thread: the calling
// thread's mask, credentials, seccomp filters, name and alternate stack; nothing pending, no timers.
// The pid is the caller's to set (kernel_clone_task's). 0, or a negative Linux errno with nothing to
// release.
int kernel_process_fork_state(KernelTask *task, KernelProcess *child, KernelTask *child_task,
                              GuestFdTable *table, KernelFiles *files, uint64_t flags);
// What a fork child kernel_process_fork_state made holds, when it never ran or once it ended: its
// file state, descriptor table and dispositions. The descriptors close first: what the child holds
// of a pipe, its other end sees closed.
void kernel_process_fork_release(KernelProcess *child, GuestFdTable *table, KernelFiles *files);

// clone, fork and vfork with the table (sys_task.h). `create` is the host's GUEST_CLONE_THREAD
// or GUEST_FORK, with the KernelCloneArgs in args[0..4] and the new task's id in args[5]: it
// returns the host identity of what it made (a host thread; a host process in the parent), 0 in
// a fork child and as a vfork child starts, or a negative errno. Writes the tid words, and makes
// CLONE_PIDFD's descriptor in `files`, the calling thread's table (core/task/pidfd.h).
int64_t kernel_clone_task(KernelTask *task, GuestFdTable *files, const KernelCloneArgs *request, int kind,
                          int64_t (*create)(KernelTask *task, int kind, const uint64_t args[6], void *context),
                          void *context);

// execve in phases (refactor/35-exec-phases.md): A prepares `program` (kernel_exec_copy,
// kernel_program_prepare) and changes nothing; B, once the new program is known to be loadable,
// ends every other thread of the process, as Linux's de_thread ends them:
// kernel_signal_stop_others(task, KERNEL_STOP_END) (core/task/sys_signal.h); C, which cannot fail,
// is the host's: it replaces the image and returns to the dispatcher.
//
// B. 0 once `task` is the only thread, or -EINTR when another thread's execve ends `task` first:
// the dispatcher then ends it. Where the call may park (core/event/park.h), B parks rather than
// waits, KERNEL_PARK: `program` is then the park's, which keeps it for the call's run again
// (kernel_exec_prepared), and *program is empty. Otherwise `program` stays the caller's. The thread
// holds its call's locks again on return.
int kernel_exec_end_threads(KernelTask *task, KernelProgram *program);
// A, on execve's run again after B parked: 1 with the program it prepared moved into `program`,
// else 0, and the call prepares it.
int kernel_exec_prepared(KernelTask *task, KernelProgram *program);

// Names `task` after the program it starts, as Linux's execve does: the last component of the path
// it was given (kernel_task_set_comm). kernel_process_start and kernel_process_exec do it; a host
// that shows a process's first program by itself (kernel_process_show) calls it.
void kernel_task_name_after(KernelTask *task, const KernelExec *program);

// execve went past the point of no return in `task`: the process runs `program` now
// (kernel_process_show), and the thread is its first one, whose tid is the pid.
void kernel_process_exec(KernelTask *task, const KernelExec *program);
// The program the process runs is one of `abi`: its own machine's, or the 32-bit ABI's beside it
// (KernelProcess.compat32). Sets KernelProcess.abi, and with it whose structures the files write.
void kernel_process_follow_abi(KernelProcess *process, const struct GuestAbi *abi);
// That, and where its handlers return without SA_RESTORER (KernelProcess.vdso_sigreturn), once the
// program is loaded with its vDSO at `vdso` (0: none): AArch64's trampoline there; IA-32's two, the rt
// frame's and the old one's (vdso_sigreturn_legacy); ARM's two in the vectors page.
void kernel_process_program_installed(KernelProcess *process, const struct GuestAbi *abi, GuestAddress vdso);
// Whose structures its system calls read and write in core: x86-64's for a 32-bit ABI, whose calls
// are converted to x86-64's (core/syscall_compat32.h), else the process's machine's.
GuestMachine kernel_call_machine(const KernelProcess *process);

// A thread ends, its process's last one too: the futexes its robust list holds are released
// (kernel_futex_exit_robust_list), and a thread other than the first leaves the table. The host
// calls it for every thread that ends on its own (exit) or as another's execve or exit_group ends
// it, before it clears CLONE_CHILD_CLEARTID's word, as Linux's mm_release.
void kernel_task_exit(KernelTask *task);

// The process ends with wait status `status` (exit(code): code << 8), before the host ends it.
// A process the host kills is marked ended by the worker that owns its host child
// (kernel_ptable_host_exited).
void kernel_process_exit(KernelProcess *process, int32_t status);

// The thread sleeps in an interruptible wait (`sleeping`), or runs again: what /proc/ID/stat and
// status show of it to every process, S or R (kernel_ptable_set_sleeping). kernel_block_begin
// and kernel_block_end publish it around each sleep; a store to shared memory, no host call.
void kernel_task_sleeping(KernelTask *task, int sleeping);

// SIGCHLD's disposition changed (sigaction, execve): whether the process's children leave zombies.
void kernel_process_sigchld_changed(KernelProcess *process);

int64_t kernel_getpid(KernelTask *task);
int64_t kernel_getppid(KernelTask *task);
int64_t kernel_gettid(KernelTask *task);
int64_t kernel_wait4(KernelTask *task, const uint64_t args[6]);
int kernel_waitid_selector(uint64_t type, int32_t id, KernelWaitSelector *selector);
int64_t kernel_wait4_output(const GuestMemory *memory, uint64_t status, uint64_t usage, const KernelWaitResult *got);
// A null result clears siginfo and leaves rusage untouched.
int64_t kernel_waitid_output(const GuestMemory *memory, uint64_t address, uint64_t usage, const KernelWaitResult *got);
// waitid; P_PIDFD's descriptor is one of `files` (core/task/pidfd.h).
int64_t kernel_waitid(KernelTask *task, const GuestFdTable *files, const uint64_t args[6]);
// Fill the user and system timevals at the start of the Linux rusage layout.
void kernel_children_usage(KernelProcess *process, int64_t timevals[4]);
// prctl(PR_SET_CHILD_SUBREAPER, value) and prctl(PR_GET_CHILD_SUBREAPER, address).
int64_t kernel_child_subreaper(KernelTask *task, int set, uint64_t argument);
// setpgid, getpgid, getsid and setsid as JOB_SET_GROUP, JOB_GET_GROUP, JOB_GET_SESSION and
// JOB_SET_SESSION, with Linux's arguments.
int64_t kernel_job_control(KernelTask *task, enum GuestJobOperation operation, int32_t pid, int32_t pgid);

int kernel_process_may_signal(const KernelTask *sender, KernelProcessTable *table, int32_t session,
                              const KernelSignalTarget *target, int signal);

// Sends `info` to guest process or thread ids: `target` and `group` as kill and tgkill take them.
// Each receiver gets it through the process table (kernel_process_queue_signal).
int64_t kernel_process_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                              const LinuxSignalfdSiginfo *info);

// Queues `info` for `target`, to its thread `tid` (0: the process), in the table, whose doorbell
// reaches the host process that runs it (kernel_ptable_queue_signal). With a `sender`, the
// sender's pid is shown as the receiver sees it, and one for a process the sender's host process
// runs is pending before this returns (it adds the SIGNAL class's locks to what `sender` holds),
// unless the sender sleeps (between kernel_block_begin and kernel_block_end); otherwise, and
// without a sender (a reaper's), the receiver takes it when its relay runs, or as a system call of
// one of its threads ends (KERNEL_WORK_QUEUED, kernel_syscall_exit), whichever comes first.
// 0, -ESRCH or -EAGAIN.
int64_t kernel_process_queue_signal(KernelProcessTable *table, struct KernelTask *sender,
                                    const struct KernelSignalTarget *target, int32_t tid,
                                    const LinuxSignalfdSiginfo *info);

// The guest pid of a host process that the host reports (a lock's owner, a socket's peer, a
// signal's sender), for the process whose system call runs now: 0 for one outside the instance,
// as Linux reports a process of another pid name space. Without a table, `host` itself.
int32_t kernel_pid_of_host(int64_t host);

// The pid of the process whose system call runs now (kernel_current), or 0.
int32_t kernel_current_pid(void);

// ---- Futexes whose words hold tids --------------------------------------------------------------
//
// A PI futex's word and a robust futex's word hold their owner's tid, which libc writes as gettid
// gives it: the guest's tid, from the process table. The kernel reads them as such: a PI owner is
// looked up in the table, and the robust lists, whose heads the table keeps for each thread, are
// walked with the guest tid of the thread that ends. Nothing here is a host id, so a word means the
// same on every host and across a snapshot. These need KernelProcess.futex_words and a table;
// without them, the worker's operations answer.
//
// Who walks a robust list. Only something that has the dying process's memory can read the list
// (its head and most of its entries are in private memory; the words that matter to others are in
// shared memory), and the host kernel's own walk cannot stand in, for it compares the words with
// host tids. Each list is walked once, by whoever takes its head from the table first
// (kernel_ptable_take_robust_lists), always before the table ends the process, so before its
// parent's wait returns and before any of its tids is handed out again:
//   - a thread that ends by exit, or that another thread's execve ends (kernel_exec_end_threads
//     marks it, and the host ends it through kernel_task_exit like any other): kernel_task_exit,
//     before CLONE_CHILD_CLEARTID's word is cleared;
//   - the thread that calls execve: kernel_process_exec, while the old program's memory is there;
//   - every thread at once, as exit_group ends the process (the dispatcher, core/syscall.c);
//   - every thread at once, as a signal's default action ends it (core/task/sys_signal.c), in the host's
//     signal handler of the dying process, before the host's own default action; the Windows
//     worker's SIGKILL is such a signal (it arrives through the process's mailbox), and so is a
//     fatal fault of its engine or an exception nothing handles (host/win32/shadow_x86_64.c);
//   - the process's keeper, for whatever the process left (SIGKILL on the Linux worker, a crash of
//     the worker): a host process that shares the worker's address space, so the memory outlives
//     the worker (host/linux/host_process.h). It walks once the worker is gone (kernel_process_robust_gone),
//     and whoever reaps the worker waits for it first (kernel_instance_process_ending,
//     core/instance/instance.h).
// Where the host keeps no memory past a process's end (Windows), a process that the host ends
// from outside (TerminateProcess by another program) leaves its lists unwalked
// (refactor/90-known-defects.md).

// The words of `process`, when core/ keeps its PI futexes and robust lists; else NULL.
struct KernelFutexWords *kernel_futex_words(const KernelProcess *process);

// A futex PI command (kernel_futex_is_pi) of `task`.
int64_t kernel_futex_pi_call(KernelTask *task, const uint64_t args[6]);

// set_robust_list(head, size) and get_robust_list(tid, head_out, size_out).
int64_t kernel_set_robust_list(KernelTask *task, uint64_t head, uint64_t size);
int64_t kernel_get_robust_list(KernelTask *task, int32_t tid, uint64_t head_out, uint64_t size_out);

// reboot(2) (refactor/43-android-devices.md, "reboot(2)"): Linux's sys_reboot, the instance's own
// PID namespace standing for the machine. A restart, halt or power off ends the caller's namespace:
// its init is killed and ends as by SIGHUP (a restart) or SIGINT, as Linux's reboot_pid_ns ends a
// namespace's; the instance's own ends the instance so. Returns KERNEL_REBOOT_EXIT then (the
// calling thread ends, as do_exit(0)), else 0 or a negative Linux errno.
enum { KERNEL_REBOOT_EXIT = 1 };
int64_t kernel_reboot(KernelTask *task, const uint64_t args[4]);

// The process ends now, all its threads together (exit_group, a fatal signal's default action):
// every thread's robust list is walked. Takes no lock: callable from the host's signal handler.
void kernel_process_robust_exit(KernelProcess *process);

// Run by `keeper`, the keeper of host process `host` (core/instance/instance.h), once `host` is gone: walks
// the robust lists that the guest processes `host` ran left (a vfork child's too), in `process`,
// the memory and kernel state `host` left, then tells the instance its walk is done
// (kernel_instance_kept). Takes no lock: the dead process's threads may have held any.
void kernel_process_robust_gone(KernelProcess *process, int64_t host, int64_t keeper);

// ---- Terminals ----------------------------------------------------------------------------------
//
// Job control on a terminal is the process table's (kernel_ptable_job), in the guest's process
// groups and sessions, for every terminal a file names (KernelFileOps.terminal): the foreground
// group, the session it controls, and the checks that stop a background group. A host terminal's
// own groups never change: every guest process stays in its worker's host group and session, which
// stays the terminal's foreground, so the host stops none of them and the guest's ids never reach
// it. The host boundary needs no translation of a group or session id, and no host session's
// rules decide for the guest: a stop is the kernel's own (core/task/sys_signal.c, "Stops"), which no
// host drops as it drops SIGTSTP in a host group it sees as orphaned, as every worker's is when
// the instance runs in a session of its own on the host. A host never makes a
// terminal the guest opens its own controlling terminal (the Linux worker opens every file
// O_NOCTTY): which session a terminal controls is the table's alone.
//
// The signals a terminal generates. The host's line discipline stays in charge of the characters
// (echo, flushing, canonical input), so its modes are the guest's as they are; only where the
// signal goes is the table's: the terminal's foreground group, in guest ids.
//   - A pseudo-terminal the guest made is core's on the Linux and WebAssembly workers
//     (core/tty/pty.h): its line discipline is core's, and sends the signals itself. On a host
//     whose pseudo-terminals the guest still gets (macOS), the host's controls no host session,
//     so the host signals nobody when ^C, ^\ or ^Z reaches its replica: what a guest process
//     writes to the master passes kernel_terminal_typed, which sends the signal the replica's
//     modes give each character (ISIG, VINTR, VQUIT, VSUSP) to the foreground group
//     (kernel_ptable_signal_foreground).
//   - The host's own controlling terminal, which the instance's first session inherits
//     (kernel_terminal_inherit), signals the host's foreground group: every worker of the
//     instance. Each worker takes such a signal (SI_KERNEL) only when its process is in the
//     terminal's guest foreground group (kernel_terminal_signal_reaches), and drops it otherwise.
//     No worker has to forward anything, and the decision reads the table without its lock.
// Taking the terminal out of ISIG and generating the signals in the kernel was the other way: it
// would need the kernel to see each character as it is typed, which only a reader does, and a
// foreground job that does not read could not be interrupted. The session's hangups are the
// table's too (kernel_ptable_exit, JOB_TTY_DETACH), and so are an orphaned group's SIGHUP and
// SIGCONT. The instance's own pseudo-terminals on macOS are the table's the same way (their ids
// are the device numbers of /dev/pts/N); Windows, whose consoles have no job control and whose
// workers cannot stop a process, has no host terminal of this kind.

typedef enum { KERNEL_TERMINAL_READ, KERNEL_TERMINAL_WRITE, KERNEL_TERMINAL_CHANGE } KernelTerminalAccess;

// Whether `task` may read, write or change (tcsetattr, tcsetpgrp) the terminal `resource` is, as
// Linux's job control decides for a background group of the terminal's session: a read sends the
// group SIGTTIN, and a write (with TOSTOP) or a change SIGTTOU, and the call is interrupted
// (-EINTR: it starts again once the group is continued, or after a handler with SA_RESTART); a
// read that the caller ignores or blocks SIGTTIN for fails with -EIO, a write or change it ignores
// or blocks SIGTTOU for goes ahead. 0 for any other file, process or group.
int kernel_terminal_access(KernelTask *task, const GuestFdResource *resource, KernelTerminalAccess access);

// TIOCSPGRP, TIOCGPGRP, TIOCSCTTY, TIOCNOTTY and TIOCGSID on the terminal `resource` is, with the
// group or session in *value: -ENOSYS for a file that is not one of the table's terminals.
int64_t kernel_terminal_ioctl(KernelTask *task, const GuestFdResource *resource, uint32_t request, int32_t *value);

// The instance's first process takes the terminal `resource` is as its session's controlling
// terminal, as the host's own session has it (the worker's standard streams). Returns the
// terminal's id (for kernel_terminal_signal_reaches), 0 when it is not one.
uint32_t kernel_terminal_inherit(KernelTask *task, const GuestFdResource *resource);

// `task` opened the terminal `resource` is without O_NOCTTY: a session leader without a
// controlling terminal takes it, unless another session has it, as on Linux.
void kernel_terminal_opened(KernelTask *task, const GuestFdResource *resource);

// The id of the caller's controlling terminal (/dev/tty, KernelDevFs.open_terminal), -ENXIO
// without one, -ENOSYS without a table.
int64_t kernel_terminal_controlling(KernelTask *task);

// `task` wrote `count` bytes to the pseudo-terminal master `resource` is: each that its replica's
// modes make a signal (ISIG: VINTR, VQUIT, VSUSP) sends it to the replica's foreground group.
// Nothing for other files.
void kernel_terminal_typed(KernelTask *task, const GuestFdResource *resource, const void *bytes, size_t count);

// Whether a signal the host terminal `terminal` generated (SI_KERNEL) reaches `process`: whether it
// is in that terminal's foreground group. Always, without a table or a terminal. Takes no lock:
// callable from a signal handler.
int kernel_terminal_signal_reaches(const KernelProcess *process, uint32_t terminal);

#endif
