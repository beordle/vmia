#ifndef ELF_RUNTIME_CORE_PROCESS_TABLE_H
#define ELF_RUNTIME_CORE_PROCESS_TABLE_H

// The kernel's process table (refactor/07-instance.md, "The process table"): every process and
// thread of one instance (scope KSCOPE_INSTANCE, core/scope.h), with the ids the guest sees and
// the host identity behind each. It is the only owner of guest pids and tids, parents and
// children, process groups, sessions and controlling terminals, exit statuses for wait4, and
// the routing of signals from guest ids to host processes and threads. No host id reaches the
// guest: what the host reports (a sender's pid, a lock owner) is translated back through it.
//
// Storage. The records (KernelPidTable) are fixed-size and hold no pointers, so the table can
// live in memory that every host process of the instance maps, at any address. Only processes of
// one build share it (kernel_ptable_check); a snapshot writes what it holds field by field
// (core/snapshot/snapshot_process_table.h), so its layout may change from one build to the next. The host
// provides the memory: Linux maps
// it MAP_SHARED before the first fork, Windows creates a section that each fork child inherits
// (host/win32/fork.c), and macOS's supervisor makes a shared memory object that each worker maps
// (host/darwin/instance_shared.c); in a process that is its instance's only one, any memory will
// do.
//
// Locking. One lock word in the records guards all of them; it is taken by an atomic exchange
// and held only while records change, never across a host call. It holds the guest pid of the
// holder, so a process that died holding it (killed by the host) does not wedge the instance: a
// waiter that has spun long enough asks the host whether the holder's host process is still
// alive (KernelProcessTableHost.alive) and takes the lock over when it is not. A host with
// independently dying workers binds lock_host to its native process, including after fork.
// A shared lock can outlive the guest PID record of its owner.
//
// Wake-ups. Each process record has an event counter that changes whenever one of its children
// changes state; a wait (wait4, waitid) sleeps on it through the host (wait), and the process
// that made the change wakes it (notify), together with the SIGCHLD the change sends.
//
// Every operation returns a value, or a negative Linux errno.

#include "core/abi_wire.h"
#include "core/task/cred.h"
#include "core/task/group_lists.h"
#include "core/instance/user_namespace.h"

#include <stdatomic.h>
#include <stdint.h>

struct KernelTask;

#include "core/instance/instance_limits.h"

#ifndef HOST_PID_SLOTS
#define HOST_PID_SLOTS 2048
#endif
#ifndef HOST_PROC_WATCHES
#define HOST_PROC_WATCHES 1024
#endif
#ifndef HOST_QUEUED_SIGNALS
#define HOST_QUEUED_SIGNALS 1024
#endif
#ifndef HOST_TRANSFER_BLOCK
#define HOST_TRANSFER_BLOCK (16 * 1024)
#endif

enum {
    KERNEL_PID_SLOTS = HOST_PID_SLOTS,      // records: processes, threads and zombies together
    KERNEL_PID_MAX = 32768,       // ids are 1 .. KERNEL_PID_MAX - 1, then wrap around
    KERNEL_PID_TERMINALS = 64,    // terminals bound to sessions
    KERNEL_DARWIN_LOGIN_BYTES = 255,
    KERNEL_HOSTNAME_BYTES = 256,
    KERNEL_DARWIN_MEMPATH_BYTES = 1024,
    // Signals sent to processes and not taken yet, all together (kernel_ptable_queue_signal): a
    // queued one (real-time, sigqueue'd) fails with EAGAIN beyond, as past RLIMIT_SIGPENDING.
    KERNEL_QUEUED_SIGNALS = HOST_QUEUED_SIGNALS,
    KERNEL_PID_COMM = 16,         // TASK_COMM_LEN
    KERNEL_PID_EXE = 256,         // the longest executable path a process shows others
    KERNEL_PID_CMDLINE = 256,     // what of its arguments it shows others
    KERNEL_PID_TABLE_MAGIC = 0x50544b45, // "EKTP"
    KERNEL_PID_TABLE_VERSION = 29,
    KERNEL_DARWIN_CONTAINERS = 1024,
    KERNEL_DARWIN_CONTAINER_TOKEN = 33, // 128 random bits as hex, plus NUL
    KERNEL_DARWIN_FILE_EXTENSIONS = 512,
    KERNEL_DARWIN_FILE_EXTENSION_TOKEN = 65, // 256 random bits as hex, plus NUL
    KERNEL_PROC_WATCHES = HOST_PROC_WATCHES,
    KERNEL_DARWIN_COALITION_TYPES = 2,
    KERNEL_DARWIN_COALITIONS = 4096,
    KERNEL_DARWIN_SANDBOX_SLOTS = 256,
    KERNEL_DARWIN_SANDBOX_POOL_BYTES = 4 * 1024 * 1024,
    KERNEL_DARWIN_ENTITLEMENTS_BYTES = 32768,
    KERNEL_PID_NS_DEPTH = 32,
    KERNEL_PID_NAMESPACES = 128,
    KERNEL_PID_EXITS = 64,        // reaped processes whose wait status pidfds can still read
};

// The values of KernelPidState, KernelPidKind, KERNEL_PID_* and KERNEL_PID_TABLE_* are recorded in
// snapshots (core/snapshot/snapshot_process_table.h): never renumber them.
typedef enum {
    KERNEL_PID_FREE = 0,
    KERNEL_PID_RUNNING,
    KERNEL_PID_STOPPED,
    KERNEL_PID_ZOMBIE, // a process that ended and that its parent has not waited for
} KernelPidState;

typedef enum {
    KERNEL_PID_PROCESS = 1, // a thread group: its id is the pid, and its first thread's tid
    KERNEL_PID_THREAD,      // another thread of process `tgid`
} KernelPidKind;

typedef struct {
    uint64_t id[KERNEL_DARWIN_COALITION_TYPES];
    uint32_t role[KERNEL_DARWIN_COALITION_TYPES];
} KernelDarwinCoalitionMembership;

typedef struct {
    uint64_t id, owner;
    uint64_t write_threshold, write_bytes;
    int64_t write_epoch_ns;
    int32_t owner_pid;
    uint32_t flags;
    uint8_t type, terminating;
    char name[32];
} KernelDarwinCoalition;

typedef struct {
    _Atomic uint32_t state; // 0=free, 1=pending, 2=done, 3=in_progress, 4=filling
    int32_t target_pid;
    KernelObjectId object;
    uint64_t address, size, mask, offset;
    uint32_t flags, copy, protection, maximum, inheritance;
    int32_t result;
} KernelDarwinRemoteMap;

enum { KERNEL_DARWIN_REMOTE_MAPS = 8 };

// personality(2)'s flag that an execve takes away (KernelPidRecord.personality).
enum { KERNEL_PER_READ_IMPLIES_EXEC = 0x0400000 };

enum {
    KERNEL_PID_EXECED = 1,       // called execve: its parent may no longer move it to a group
    KERNEL_PID_SUBREAPER = 2,    // PR_SET_CHILD_SUBREAPER: orphans below it come to it
    KERNEL_PID_REPORT_STOP = 4,  // stopped, not yet reported to a WUNTRACED wait
    KERNEL_PID_REPORT_CONT = 8,  // continued, not yet reported to a WCONTINUED wait
    KERNEL_PID_NOCLDWAIT = 16,   // ignores SIGCHLD (or SA_NOCLDWAIT): its children leave no zombie
    KERNEL_PID_HOST_GONE = 32,   // the host process behind it ended
    // A zombie whose parent's SIGCHLD is still on its way (sent once the lock is let go): no wait
    // returns it until the notice is out, as Linux's parent has the signal pending by the time its
    // wait sees the zombie.
    KERNEL_PID_NOTICE_PENDING = 64,
    // Another process changed its RLIMIT_NOFILE (prlimit): the first of its threads to make a call
    // sets its descriptors' soft limit from the record (kernel_ptable_take_nofile_change).
    KERNEL_PID_NOFILE_CHANGED = 128,
};

// What a new record's thread has to do at its first system call, and what kernel_ptable_observe adds:
// look again at everything (KERNEL_WORK_REFRESH of core/task/observe.h). And what
// kernel_ptable_queue_signal adds to the records of the threads a signal it queued may be for:
// signals wait in the table for the thread's process (KERNEL_WORK_QUEUED), which the thread takes
// as its system call ends (kernel_syscall_exit), not only when its host process's relay runs.
enum { KERNEL_PID_WORK_NEW = 1, KERNEL_PID_WORK_QUEUED = 1u << 31 };

typedef struct {
    uint32_t role;
    uint32_t suppression[9];
} KernelDarwinTaskPolicy;

// A host child whose end a host process is taking in (kernel_ptable_reap_begin): its host process,
// the guest process that ran in it (pid and identity; 0 for a host child that is no guest's) and
// the host's wait status of its end.
typedef struct {
    int64_t host;
    uint64_t identity;
    int32_t pid, status;
} KernelPidReaping;
// What the guest sees of a thread's scheduling (core/task/sys_sched.c): what it set, and what any
// process of the instance reads back by tid. The host schedules the worker's threads as it always
// does; no guest can tell which host CPU runs it, or at what priority. A new thread or process
// takes its creator's (Linux's sched_fork), but for what SCHED_RESET_ON_FORK resets.
enum { KERNEL_SCHED_OTHER = 0, KERNEL_SCHED_FIFO = 1, KERNEL_SCHED_RR = 2, KERNEL_SCHED_BATCH = 3,
       KERNEL_SCHED_IDLE = 5 };
typedef struct {
    // CPU affinity (sched_setaffinity), CPU n as bit n, already cut to the CPUs the guest is shown;
    // 0 for all of them, the default, which stays all of them on a machine with another count (a
    // restored snapshot).
    uint64_t cpus;
    uint16_t ioprio;       // ioprio_set: class << 13 | level; 0 for IOPRIO_CLASS_NONE, the default
    uint8_t policy;        // KERNEL_SCHED_*
    uint8_t priority;      // sched_priority: 1..99 under SCHED_FIFO and SCHED_RR, else 0
    uint8_t reset_on_fork; // SCHED_RESET_ON_FORK
    int8_t nice;           // -20..19, default 0 (setpriority, sched_setattr)
} KernelPidSched;

// The system call a thread sleeps in, as it published it when the sleep began (kernel_task_sleeping):
// /proc/ID/syscall. `number` is -1 for a sleep outside a system call; `sp` and `pc` are the
// guest's stack pointer and program counter where it made the call (0 when unknown). Written by
// the thread alone, without the lock, before it sets `sleeping`; a reader takes what is there.
typedef struct {
    int64_t number;
    uint64_t args[6];
    uint64_t sp, pc;
} KernelPidSleepCall;

// One process or thread. A process record stands for the thread group and for its first
// thread (whose tid is the pid); the other threads have records of their own.
typedef struct {
    int32_t id;         // pid or tid; 0 in a free record
    int32_t tgid;       // the process: `id` for a process record
    int32_t parent;     // process: the parent's pid, 0 for one without a parent in the instance
    int32_t parent_tid; // process: which thread may wait with __WNOTHREAD, 0 for the group leader
    int32_t pgid, sid;  // process: its group and session
    uint32_t terminal;  // process: its controlling terminal (a KernelPidTerminal id), 0 for none
    uint8_t state;      // KernelPidState
    uint8_t kind;       // KernelPidKind
    uint8_t exit_signal; // process: what its parent gets when it ends (SIGCHLD; 0 for nothing)
    uint8_t flags;      // KERNEL_PID_*
    int32_t status;     // process: its wait status, once it stopped, continued or ended
    _Atomic uint32_t events; // process: changes when one of its children does; waits sleep on it
    // 1 while the thread sleeps in an interruptible wait (kernel_task_sleeping): what /proc shows
    // as S, where a running thread shows R. Only the thread itself writes it, without the lock.
    _Atomic uint32_t sleeping;
    // What the thread's system calls have to do on the way in and out besides running
    // (KERNEL_WORK_*, core/task/observe.h): the word the thread reads before each call. Its owner
    // thread sets and clears the bits; anyone else, in any host process of the instance, only adds
    // KERNEL_WORK_REFRESH (kernel_ptable_observe), which the thread acts on at its next call, and
    // KERNEL_WORK_QUEUED (kernel_ptable_queue_signal), which it acts on as its call ends.
    _Atomic uint32_t work;
    // What the host needs to reach it: for a process, its host process; for a thread, its host
    // process and its host thread. Opaque to core/ (a host pid, a Windows process id...).
    int64_t host, host_thread;
    uint64_t user_ns, system_ns; // process: the host's CPU accounting during exit and after death
    uint64_t children_user_ns, children_system_ns; // process: CPU time credited by consuming guest waits
    uint64_t start_ns;  // when it was created, on the monotonic clock
    uint64_t identity; // each allocation of a numeric pid/tid has its own identity
    uint64_t group_identity; // process: the identity that founded its group, even after the leader exits
    char comm[KERNEL_PID_COMM]; // process: the program's name (/proc/PID/comm)
    // The thread's robust futex list (set_robust_list): the guest address of its head, 0 for none.
    // Its process walks it when the thread ends (core/task/sys_process.h, kernel_task_exit), or the
    // keeper of its host process when the process could not (killed by SIGKILL, a crash), and
    // get_robust_list reads it for any thread of the instance.
    uint64_t robust_list;
    // Process: RLIMIT_CORE (soft, hard), and whether it is dumpable (PR_SET_DUMPABLE: 1, or 0
    // after a change of identity), which decide whether a signal that dumps core reports a core
    // dump in its wait status (kernel_ptable_exit; refactor/90-known-defects.md, "Core dumps").
    uint64_t core_limit[2];
    uint32_t dumpable;
    KernelPidSched sched; // the thread's scheduling as the guest set it (core/task/sys_sched.c)
    uint32_t personality; // the thread's personality(2): what fork and clone copy, and execve keeps
    // The thread's cgroup in each hierarchy (core/fs/cgroup.h): its node + 1, 0 for the hierarchy's
    // root; its creator's at clone and fork.
    uint16_t cgroup[KERNEL_CGROUP_HIERARCHIES];
    uint32_t rlimits_set; // bitmask of resources 0..15 stored in rlimits[]
    uint64_t rlimits[16][2]; // per-process resource limits (soft, hard); RLIMIT_CORE uses core_limit
    int16_t oom_score_adj, oom_score_adj_min; // signal_struct values shared by a thread group
    uint32_t exiting; // signal delivery has stopped, but object teardown still precedes wait
    // Process: the signal whose default action ends it, as the kernel decided before its host
    // process went (kernel_ptable_dying), 0 for none. Its wait status is this, whatever the host
    // reports of that host process (kernel_ptable_host_exited).
    uint32_t fatal_signal;
    uint32_t leader_exited; // the first thread ended, but this record still represents its group
    // Process: the end of a host child its host process is taking in (kernel_ptable_reap_begin),
    // which the report of its own host process's end finishes if it went first; 0 for none.
    KernelPidReaping reaping;
    // The thread's credentials (core/task/cred.h; refactor/15-credentials.md): a process record holds
    // its first thread's. Only the thread itself changes them (kernel_cred_commit), under the lock.
    KernelCredentials cred;
    // Canonical IDs above never change across namespace boundaries. These indexes describe
    // the same objects in each ancestor namespace, outermost first, excluding the root.
    uint32_t pid_namespace;
    uint32_t mount_ns_inode;
    uint8_t sigchld_policy;
    // The thread's parent death signal (PR_SET_PDEATHSIG; 0 for none, at most
    // KERNEL_PDEATH_SIGNAL_MAX): what its process gets each time the thread that made the process
    // ends (Linux's forget_original_parent). A new thread or process starts without one; a change
    // of identity clears it (kernel_ptable_set_cred).
    uint8_t pdeath_signal;
    // That signal is due, from process `pdeath_from` whose real uid is `pdeath_uid`: set under the
    // table's lock as the thread ends, and sent once the lock is dropped (process_table.c, deliver).
    uint8_t pdeath_pending;
    int32_t pdeath_from;
    uint32_t pdeath_uid;
    uint8_t pidfd;     // process: a pidfd names it, so its wait status outlives its reaping (KernelPidExit)
    uint64_t caught_signals; // guest handlers, used to enforce namespace-init signal rules
    int64_t child_receiver; // native wake target for this process's child signal mailbox
    uint16_t ns_pid[KERNEL_PID_NS_DEPTH];
    uint16_t ns_pgid[KERNEL_PID_NS_DEPTH];
    uint16_t ns_sid[KERNEL_PID_NS_DEPTH];
    char darwin_login[KERNEL_DARWIN_LOGIN_BYTES]; // BSD session login, inherited across fork and exec
    KernelDarwinCoalitionMembership darwin_coalitions;
    int32_t darwin_responsible_pid;
    uint64_t darwin_responsible_identity; // attribution survives exit without aliasing a recycled PID
    uint64_t darwin_parent_identity; // original parent, even after reparenting
    uint32_t darwin_audit_version;
    uint32_t darwin_parent_version;
    uint8_t darwin_executable_uuid[16];
    uint32_t darwin_build_platform; // Mach-O deployment target, not a trust decision
    uint16_t darwin_dirty_flags; // activity tracking options and current dirty state
    uint16_t darwin_sandbox; // one-based immutable policy slot shared with fork descendants
    uint8_t darwin_sandbox_permissive; // --unsandboxed fallback: sandbox_check(pid, NULL, 0) reports 1
    uint8_t darwin_platform_binary;
    // Process-local app container. A pending token becomes a handle on consumption.
    uint16_t darwin_container_slot;
    char darwin_container_token[KERNEL_DARWIN_CONTAINER_TOKEN];
    uint64_t darwin_container_handle;
    KernelDarwinTaskPolicy darwin_task_policy;
    int8_t darwin_nice;
    uint8_t darwin_disk_policy, darwin_bg_disk_policy; // process policies inherited on fork
    uint8_t darwin_thread_disk_policy; // first thread's in a process record
    uint8_t darwin_vfs_policy[16]; // IOPOL_TYPE_VFS_* process policies inherited on fork
    uint8_t darwin_thread_vfs_policy[16]; // IOPOL_TYPE_VFS_* per-thread policies
    uint16_t id_next, id_prev; // its chain in KernelPidTable.id_heads: slot + 1, 0 for none
} KernelPidRecord;

typedef struct {
    uint32_t size;
    uint32_t xml_size;
    uint8_t has_cdhash, identity_verified;
    uint8_t cdhash[20];
    char identity[128];
    char team_id[32];
    uint8_t bytes[KERNEL_DARWIN_ENTITLEMENTS_BYTES];
    uint8_t xml_bytes[KERNEL_DARWIN_ENTITLEMENTS_BYTES];
} KernelDarwinEntitlements;
// A SIGCHLD published for a process (KernelProcessTableHost.child_signal_mailbox), and the thread
// it is for: the child's parent thread (KernelPidRecord.parent_tid, or the leader), which Linux's
// do_notify_parent signals and complete_signal tries first.
typedef struct {
    LinuxSignalfdSiginfo info; // ssi_signo 0: none
    int32_t thread;
} KernelChildSignal;

// A signal sent to a process of the instance, waiting in the table for the host process that runs
// the receiver to take it (kernel_ptable_queue_signal): for its thread `tid`, or the process (0).
typedef struct {
    uint32_t next; // the next one for the same process, by index + 1; 0 for none
    int32_t tid;
    LinuxSignalfdSiginfo info;
} KernelQueuedSignal;

// The signals queued for the process of a record's slot, oldest first, by index + 1.
typedef struct {
    uint32_t head, tail;
} KernelQueuedSignals;

typedef struct {
    uint32_t id, parent;
    KernelUserNamespaceId owner;
    uint32_t references;
    int32_t init; // canonical ID of the reaper, while alive
    uint16_t last;
    uint8_t depth, dead;
    uint8_t reboot; // reboot(2) in it: the signal its init ends as (Linux's pid_namespace.reboot)
} KernelPidNamespace;

// The program a process runs, as other processes see it in /proc/PID (core/fs/procfs.c): what
// Linux reads from the process's memory (its arguments) or its mm (its executable) lives in
// another host process here, so the process publishes a bounded copy when it starts a program
// (kernel_ptable_set_program), and a fork child starts with its parent's. The process itself
// shows its own, whole, from its own memory.
typedef struct {
    uint32_t cmdline_length; // bytes in `cmdline`
    uint32_t reserved;
    char exe[KERNEL_PID_EXE]; // the executable's absolute path; "" when it is longer
    // The arguments, each followed by a NUL, as /proc/PID/cmdline reads, cut after
    // KERNEL_PID_CMDLINE bytes (the last of which is then a NUL).
    char cmdline[KERNEL_PID_CMDLINE];
} KernelPidProgram;

// The wait status of a reaped process that a pidfd names (KernelPidRecord.pidfd), which Linux's
// pidfd keeps once the process is gone (PIDFD_GET_INFO's PIDFD_INFO_EXIT): by the identity of its
// pid's allocation. The table keeps the last KERNEL_PID_EXITS; a snapshot keeps none.
typedef struct {
    uint64_t identity; // 0 in an unused entry
    int32_t status;
    uint32_t pid_namespace; // the process's own (KernelPidRecord.pid_namespace)
} KernelPidExit;

// A terminal that is some session's controlling terminal, with that session's foreground group.
typedef struct {
    uint32_t id;
    int32_t sid;
    int32_t foreground;
    uint32_t reserved;
} KernelPidTerminal;

// A request of one thread of the instance to another process (core/task/remote.h): to read or write
// its memory, which the relay thread of the host process that runs it answers whether the process
// runs or not, or to read or write the registers of a thread stopped for its tracer, which that
// thread answers itself. In the slot of the requester's record: a thread has one request at a
// time, which it makes and waits for. Its bytes, in and out, are in the requester's transfer block
// (KernelTransferBlocks), which only the answerer writes while the request is its, under the
// table's lock.
enum {
    KERNEL_REMOTE_FREE = 0,
    KERNEL_REMOTE_POSTED,   // waiting for its answerer
    KERNEL_REMOTE_TAKEN,    // being answered
    KERNEL_REMOTE_ANSWERED, // its result is in, for the requester to take
};
enum { KERNEL_REMOTE_MEMORY = 1, KERNEL_REMOTE_THREAD = 2 }; // who answers (above)
typedef struct {
    uint32_t state;       // KERNEL_REMOTE_*
    uint32_t answerer;    // KERNEL_REMOTE_MEMORY or KERNEL_REMOTE_THREAD
    uint32_t op;          // what is asked (core/task/remote.h)
    uint32_t sequence;    // moves with each request of the slot
    int32_t requester;    // the requesting thread, and its process, whose waits the answer ends
    int32_t requester_tgid;
    int32_t target;       // the process (memory) or thread (registers) asked
    uint32_t space;       // memory: the address space asked about (kernel_ptable_space); 0 any
    int64_t target_host;  // the host process that answers a memory request
    int64_t result;       // bytes done, or a negative Linux errno
    uint64_t address;     // where in its memory, or which register set
    uint64_t length;      // how many bytes of its memory are asked for
    uint64_t size;        // bytes in the transfer block, in and then out
} KernelRemoteRequest;

// The transfer blocks, one per record slot: in the instance's memory after everything a host commits
// at once (core/instance/instance.h), so that a host that reserves memory before it commits it
// (Windows) commits a block only when its slot first makes a request (Instance.commit_reserved).
enum { KERNEL_TRANSFER_BLOCK = HOST_TRANSFER_BLOCK };
typedef struct {
    unsigned char bytes[KERNEL_PID_SLOTS][KERNEL_TRANSFER_BLOCK];
} KernelTransferBlocks;

// A thread's tracing (refactor/32-ptrace.md), in the slot of its record: what its tracer, in any host
// process of the instance, and the thread itself read and change, under the table's lock but for
// `wake`. A record that goes clears it; a tracer that goes detaches its tracees (they run on).
typedef struct {
    int32_t tracer;        // the tracer thread's tid; 0: not traced
    int32_t tracer_tgid;   // its process, whose waits report the stops
    uint32_t options;      // PTRACE_O_*
    uint8_t seized;        // made by PTRACE_SEIZE
    uint8_t stopped;       // in a ptrace-stop: its tracer may look at it and restart it
    uint8_t report;        // a stop (or, `exited`, the end) its tracer's wait has not reported yet
    uint8_t syscalls;      // restarted by PTRACE_SYSCALL: it stops at its next system call's entry or exit
    int32_t status;        // that stop's wait status, or its end's
    int32_t resume;        // the signal the tracer's restart passes on, 0 for none
    uint64_t message;      // PTRACE_GETEVENTMSG
    LinuxSignalfdSiginfo siginfo; // the signal of the stop (PTRACE_GETSIGINFO)
    // What the thread is still to stop with (KernelPtraceEvent, core/task/ptrace.h; 0: nothing) and
    // that stop's message: it stops at the next place it can (a system call's entry or return, a
    // safe point), in whichever host process runs it by then (a new program's, after an execve).
    int32_t event;
    // It ended, and its tracer, which is not its parent (or, for a thread, any tracer), is to be told
    // first (`report`, `status`): until its tracer's wait has, a process stays hidden from its
    // parent's and a thread's record stays.
    uint8_t exited;
    // Its tracer asked it to stop (PTRACE_INTERRUPT; an attach to a stopped thread): Linux's
    // JOBCTL_TRAP_STOP, which the thread takes as KERNEL_PTRACE_EVENT_STOP where it next can.
    uint8_t trap;
    // Restarted by PTRACE_LISTEN from a stop in a job-control stop: it stays stopped, and stops for
    // its tracer again as the job-control stop ends (Linux's JOBCTL_LISTENING, TRAP_NOTIFY).
    uint8_t listening;
    uint8_t step;          // restarted by PTRACE_SINGLESTEP: single-step one instruction
    uint64_t event_message;
    // The system call `event` came in, which the thread is in until that stop has been reported and
    // its exit stop made, -1 for none: an execve's, whose new program may run in another worker.
    int32_t event_call;
    // Moves as the tracer restarts the thread or lets it go; the stopped thread sleeps on it
    // (KernelProcessTableHost.wait), the tracer wakes it (KernelProcessTableHost.notify).
    _Atomic uint32_t wake;
} KernelPtraceRecord;

// The table itself: what the shared memory holds.
enum { KERNEL_PROC_FORK = 1, KERNEL_PROC_EXEC = 2, KERNEL_PROC_EXIT = 4 };

typedef struct {
    uint64_t revision;
    uint32_t events;
    int32_t status;
    int ended;
} KernelProcessLifecycle;

typedef struct {
    uint64_t observer, target;
    uint32_t interest;
    _Atomic uint32_t ready; // negative polling hint only, payload always read under the table lock
    KernelProcessLifecycle pending;
} KernelProcessWatch;

typedef struct {
    uint32_t offset, size;
    uint16_t references, reserved;
} KernelDarwinSandboxPolicy;

typedef struct {
    uint32_t owner;
    char path[KERNEL_PID_EXE];
    char identity[sizeof(((KernelDarwinEntitlements *)0)->identity)];
} KernelDarwinContainer;

typedef struct {
    int32_t issuer_pid;
    int32_t target_pid;
    uint32_t target_version;
    int32_t owner_pid;
    uint32_t owner_version;
    uint32_t writable;
    uint64_t handle;
    char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN];
    char path[KERNEL_DARWIN_MEMPATH_BYTES];
} KernelDarwinFileExtension;

typedef struct {
    uint32_t magic, version, size;
    uint32_t flags;        // KERNEL_PID_TABLE_*
    _Atomic uint32_t lock; // 0, or the process lock token (process_table.c)
    int32_t last;          // the last id handed out
    uint32_t used;         // records[used..] have never held a record (process_table.c, used_slots)
    // The instance's standard user (core/task/cred.h, KernelIdentity): the owner of host files that
    // record none, and the identity its first process started with.
    uint32_t standard_uid, standard_gid;
    uint64_t last_identity; // increases even when the pid allocator wraps
    KernelPidTerminal terminals[KERNEL_PID_TERMINALS];
    // The index of the live records (process_table.c, index_link), rebuilt from them when the lock
    // is taken over from a holder that is gone.
    uint64_t live_bitmap[(KERNEL_PID_SLOTS + 63) / 64];
    uint16_t id_heads[KERNEL_PID_SLOTS]; // by id's low bits: slot + 1, 0 for none
    KernelPidRecord records[KERNEL_PID_SLOTS];
    _Atomic uint64_t resident[KERNEL_PID_SLOTS]; // current EL0 translations, bytes per live address space
    uint32_t host_index[2048]; // lock-free O(1) hint: hash(host) -> slot + 1
    KernelPidProgram programs[KERNEL_PID_SLOTS]; // of the process record in the same slot
    KernelUserNamespaces user_namespaces; // owned by records, with the same interprocess lock
    // Supplementary group lists longer than credentials keep (KernelCredentials.group_list): held by
    // the records whose credentials name them, under the same lock.
    KernelGroupLists group_lists;
    uint32_t last_pid_namespace;
    uint32_t reboot; // reboot(2) in the instance's own namespace: the signal pid 1 ends as
    KernelPidNamespace pid_namespaces[KERNEL_PID_NAMESPACES];
    KernelChildSignal child_signals[KERNEL_PID_SLOTS]; // one pending standard SIGCHLD per recipient
    uint64_t darwin_boot_salt[2]; // generated on the first Mach-O exec in the instance
    char hostname[KERNEL_HOSTNAME_BYTES]; // optional guest hostname
    char darwin_mempath[KERNEL_DARWIN_MEMPATH_BYTES]; // the guest's Jetsam properties path
    unsigned process_watches_used;
    KernelProcessWatch process_watches[KERNEL_PROC_WATCHES];
    uint64_t last_darwin_coalition;
    KernelDarwinCoalition darwin_coalitions[KERNEL_DARWIN_COALITIONS];
    // Append-only during a boot. The count publishes immutable entries to path walkers.
    _Atomic uint32_t darwin_container_count;
    KernelDarwinContainer darwin_containers[KERNEL_DARWIN_CONTAINERS];
    unsigned darwin_sandbox_schema;
    int32_t darwin_init;
    uint64_t darwin_init_identity;
    _Atomic uint32_t darwin_remote_map_pending;
    KernelDarwinRemoteMap darwin_remote_maps[KERNEL_DARWIN_REMOTE_MAPS];
    KernelDarwinSandboxPolicy darwin_sandbox_policies[KERNEL_DARWIN_SANDBOX_SLOTS];
    uint8_t darwin_sandbox_pool[KERNEL_DARWIN_SANDBOX_POOL_BYTES];
    KernelDarwinEntitlements darwin_entitlements[KERNEL_PID_SLOTS]; // indexed by process record slot
    // Signals sent to processes, by the slot of the receiver's process record, from a pool:
    // queued[0..queued_used) have been handed out, the free ones are listed from queued_free.
    KernelQueuedSignals queued_lists[KERNEL_PID_SLOTS];
    uint32_t queued_free, queued_used;
    KernelQueuedSignal queued[KERNEL_QUEUED_SIGNALS];
    uint32_t exits_next; // where the next reaped status goes, round the ring
    uint32_t reserved;
    KernelPidExit exits[KERNEL_PID_EXITS];
    KernelPtraceRecord ptrace[KERNEL_PID_SLOTS]; // of the record in the same slot
    KernelPidSleepCall sleep_call[KERNEL_PID_SLOTS]; // of the thread whose record is in the same slot
    KernelRemoteRequest remote[KERNEL_PID_SLOTS]; // of the thread whose record is in the same slot
    // Of the process record in the same slot: which of its address spaces it has, moved by each
    // execve (kernel_ptable_space); 0 until something asks.
    uint32_t spaces[KERNEL_PID_SLOTS];
    // Requests posted and not yet answered: answerers look, and ends look for those of a process
    // that goes, only when there are some.
    _Atomic uint32_t remote_open;
    uint32_t reserved_remote;
    uint32_t darwin_file_extension_next;
    KernelDarwinFileExtension darwin_file_extensions[KERNEL_DARWIN_FILE_EXTENSIONS];
    // RLIMIT_NOFILE (soft, hard) of a process that has not set its own: the instance's first
    // process's, which it had from whoever started the instance (kernel_ptable_set_nofile), where
    // `nofile_given`; Linux's defaults where nobody gave one (kernel_ptable_nofile). {0, 0} is a
    // limit like any other (a caller at {0, 0} gives it), not its absence.
    uint64_t nofile[2];
    uint32_t nofile_given;
} KernelPidTable;

enum {
    KERNEL_PID_TABLE_SETUID = 1, // execve honors set-user-ID bits (--allow-setuid)
    KERNEL_PID_TABLE_DARWIN_EXTERNAL_ROOT = 2, // use Apple's network-root boot path for a broker-mounted root
    KERNEL_PID_TABLE_DARWIN_BOOT = 4, // this instance expects a Darwin PID 1
    KERNEL_PID_TABLE_DARWIN_UNSANDBOXED = 8, // --unsandboxed: allow unmodeled macOS Seatbelt profiles as no-op
};

// A change a parent hears about: wake its waits (`events`), and send it `info` when `signal`.
typedef struct {
    int32_t pid;        // the process to tell
    int64_t host;       // its host process
    int mailbox;       // the signal is already pending in the recipient's shared mailbox
    uint32_t channel;   // notify the receiver waiting for this handle, or its process relay
    int64_t child_receiver; // optional host wake target for SIGCHLD published in the table
    _Atomic uint32_t *events;
    int signal;         // 0: wake only
    LinuxSignalfdSiginfo info;
} KernelPidNotice;

// What the host does for the table. Each member may be NULL where the host has no use for it.
struct KernelSignalTarget;
typedef struct KernelProcessTableHost {
    // Whether a child's SIGCHLD goes to the shared mailbox (KernelPidTable.child_signals): a
    // published signal's notice only wakes the recipient (KernelPidNotice.mailbox), whose host
    // hands it over with kernel_signal_receive_children, never as a signal of its own.
    int child_signal_mailbox;
    // Lets other threads run while this one waits for the lock.
    void (*yield)(void);
    // Whether host process `host` is still there; a lock whose holder is gone is taken over.
    int (*alive)(void *context, int64_t host);
    // Sleeps until *events is no longer `seen`, or a signal `task` can take arrives (-EINTR).
    // Releases what the worker holds during a system call meanwhile. 0 or -EINTR. With a NULL
    // `task` signals do not end the sleep (it may still return 0 early; the caller looks again).
    // Besides wait4, the instance's channels sleep through it (core/instance/channel.h): it is the host's
    // "sleep on a word in shared memory", and notify its "wake the process sleeping on it".
    int (*wait)(void *context, struct KernelTask *task, _Atomic uint32_t *events, uint32_t seen);
    // Tells the table what the host knows of its child processes and has not told it yet (one
    // that a host signal killed: kernel_ptable_host_exited), before a wait looks.
    void (*collect)(void *context);
    // Wakes the waits of process `notice->pid` on notice->events. Its signal is in the table by
    // then: queued for the process (kernel_ptable_queue_signal), or in the child mailbox
    // (notice->mailbox), whose taker the host wakes. Called with the lock released. A child whose
    // end sends a signal becomes waitable once its notice went out (KERNEL_PID_NOTICE_PENDING).
    void (*notify)(void *context, const KernelPidNotice *notice);
    // Ring the instance relay after a watched lifecycle event is published.
    void (*lifecycle)(void *context);
    // Hands this process's kernel the SIGCHLD the table holds for it in the child mailbox
    // (child_signal_mailbox: kernel_signal_receive_children, core/task/sys_signal.h), before a
    // wait returns the child it found: the child's SIGCHLD, which went out before the child
    // became waitable, is then pending, as on Linux. NULL without a child mailbox.
    void (*receive)(void *context);
} KernelProcessTableHost;

// A process's view of the table: the shared records, and this host's part.
typedef struct KernelProcessTable {
    KernelPidTable *records;
    const KernelProcessTableHost *host;
    void *context; // the host's, passed to its members
    // The pid of the process this view is in, which holds the lock under its name: set once the
    // process has one (a fork child sets its own).
    int32_t self;
    // Hosts with native process IDs can name the lock owner even during registration or after
    // the guest record is removed. Set before taking the first shared lock and reset after fork.
    int32_t lock_host;
    // Rings the doorbell of host process `host`, whose relay then takes the signals queued for
    // the processes it runs (kernel_ptable_queue_signal): set by the instance
    // (kernel_local_instance_init, through its wake-ups, core/event/wake.h). NULL: nothing rings.
    void (*ring)(struct KernelProcessTable *table, int64_t host);
    // Process `pid` runs in host process `host` from now on (kernel_ptable_set_host): its doorbell,
    // found by the host process it is in, moves with it and rings, so that what was queued for it
    // meanwhile is taken. A vfork child's execve tells its new host process after that process may
    // have taken its doorbell under the host it ran on. NULL: nothing moves. Its context is ring's.
    void (*rehost)(struct KernelProcessTable *table, int32_t pid, int64_t host);
    void *ring_context;
    // The instance's transfer blocks in this process (KernelRemoteRequest), NULL where the table is
    // not an instance's (requests then fail with ENOSYS).
    KernelTransferBlocks *transfers;
    // This view is the instance's broker's, in a host process of its own that runs no guest: it
    // waits for no member's word (kernel_ptable_lock_member_word). Not set by a broker that is a
    // thread of the one host process: its requests are calls.
    uint8_t broker;
} KernelProcessTable;

// ---- Setting up ---------------------------------------------------------------------------------

// Formats zeroed memory as an empty table: writes the header only (core/instance/instance.h, "Zeroed is
// empty"). Memory that held a table is zeroed first.
void kernel_ptable_format(KernelPidTable *records);
// Whether `records` (another process's of the instance) is a table this code reads. 0 or -EINVAL.
int kernel_ptable_check(const KernelPidTable *records);
// Puts a copy of `record`, and of `program` for it, into `records` where lookups find it: what a
// restore builds a table from (core/snapshot/snapshot_process_table.h). Takes no lock: the table is not
// shared yet. 0, -EINVAL (no id, or a free record), -EEXIST or -EAGAIN (the table is full).
int kernel_ptable_insert(KernelPidTable *records, const KernelPidRecord *record, const KernelPidProgram *program);
// Reconstructs identities that predate the snapshot fields and advances the allocation counter.
int kernel_ptable_restore_identities(KernelPidTable *records);
void kernel_ptable_attach(KernelProcessTable *table, KernelPidTable *records, const KernelProcessTableHost *host,
                          void *context);
// Takes and releases `word` as the table takes its own lock, with recovery when the holder's host
// process is gone. For other instance state kept beside the table
// in the memory its processes share (core/instance/instance.h, KernelInstanceShared); held only while that
// state changes, never across a host call.
//
// Who may wait for a word decides what its holder may do (refactor/13-broker.md, section 3.1). The
// broker's own process waits for these words: for each that the end of a process lets go of what
// it held under (kernel_instance_process_gone), and for those a request is served under. So a
// thread that holds one never asks the broker anything: the broker may be waiting for that very
// word, in the reaping its one thread does between two requests, and each would wait for the
// other for good. kernel_ptable_may_ask_broker says whether the calling thread may, and a host's
// requests to a broker in another process assert it.
void kernel_ptable_lock_word(KernelProcessTable *table, _Atomic uint32_t *word);
int kernel_ptable_try_lock_word(KernelProcessTable *table, _Atomic uint32_t *word);
void kernel_ptable_unlock_word(_Atomic uint32_t *word);
// The same for a member's word: one whose state is kept by asking the broker under it (a tmpfs
// store's objects are the broker's holds, a socket's pin is the broker's copy of it). Its holder
// may ask the broker, so the broker's process never waits for it: it may try it, and leave what
// it would have done for the word's next holder, and kernel_ptable_lock_member_word asserts
// that the view is not the broker's (KernelProcessTable.broker).
void kernel_ptable_lock_member_word(KernelProcessTable *table, _Atomic uint32_t *word);
int kernel_ptable_try_lock_member_word(KernelProcessTable *table, _Atomic uint32_t *word);
void kernel_ptable_unlock_member_word(_Atomic uint32_t *word);
// kernel_ptable_lock_member_word without that assertion, for the one wait the broker's process
// still makes for a member's word (core/fs/tmpfs.c, lock_to_release; refactor/90-known-defects.md).
void kernel_ptable_wait_member_word(KernelProcessTable *table, _Atomic uint32_t *word);
// Whether the calling thread holds no word the broker's process may wait for (only members' words,
// or none): the condition of a request to a broker that another host process runs.
int kernel_ptable_may_ask_broker(void);
// Drains every other thread in this host process out of any shared instance lock word before
// terminating the host process (_exit / fatal signal), and blocks new outermost acquisitions. A
// change to the table is one critical section with the wake-ups it sends after its lock goes
// (deliver): those have gone out too, so that no waiter of another process sleeps on a change
// whose maker died before telling it.
void kernel_ptable_exit_begin(KernelProcessTable *table);
// Whether kernel_ptable_exit_begin has closed this host process's gate to new outermost locks.
int kernel_ptable_exit_begun(void);
// Resets process-local lock-drain tracking in the child immediately after host fork().
void kernel_ptable_after_fork(void);

// ---- Processes and threads ----------------------------------------------------------------------

// A new process: `pid` (0 hands out a free one; one a host chose, such as a supervisor whose ids
// are host pids, may lie above the range handed out), child of `parent_tid`, whose group, session and
// terminal it joins, or, with `parent_tid` 0, a process without a parent in the instance that leads a
// session of its own (an instance's first process). `host` may be 0 until the host process
// exists (kernel_ptable_set_host). Returns the pid, -EAGAIN when the table is full, -EEXIST, or
// -ESRCH for an unknown parent.
int32_t kernel_ptable_add_process(KernelProcessTable *table, int32_t pid, int32_t parent_tid, int exit_signal,
                                  int64_t host, int64_t host_thread, const char *comm);
enum {
    KERNEL_CHILD_CLEAR_SIGHAND = 1, // keep explicit SIG_IGN, clear other dispositions and SIGCHLD flags
    KERNEL_CHILD_INHERIT_PARENT = 2, // inherit the creator's parent, wait owner and exit signal
};
// The creator supplies the inherited process state, even if the child has a different parent.
int32_t kernel_ptable_add_child(KernelProcessTable *table, int32_t pid, int32_t creator_tid, int exit_signal,
                                int64_t host, unsigned options);
// A new thread of process `tgid`, made by its thread `creator_tid` (0: the process's first), with
// that thread's scheduling, personality and cgroups (copy_process): its
// tid, or -EAGAIN, -ESRCH.
int32_t kernel_ptable_add_thread(KernelProcessTable *table, int32_t tgid, int32_t creator_tid, int64_t host_thread);
enum { KERNEL_SIGCHLD_IGNORE = 1, KERNEL_SIGCHLD_AUTOREAP = 2, KERNEL_SIGCHLD_NOSTOP = 4 };
void kernel_ptable_sigchld(KernelProcessTable *table, int32_t pid, unsigned policy);
int kernel_ptable_needs_child_receiver(KernelProcessTable *table, int32_t pid);
// Sets a native wake target and returns whether a notice is already queued for it.
int kernel_ptable_child_receiver(KernelProcessTable *table, int32_t pid, int64_t host, int64_t receiver);
// Takes the SIGCHLD published for `pid` in this host process, and the tid of the thread it is for
// (`thread`, may be NULL), emptying the mailbox: 1, or 0 when it is empty.
int kernel_ptable_take_child_signal(KernelProcessTable *table, int32_t pid, LinuxSignalfdSiginfo *info,
                                    int32_t *thread);

// Whether `visible` names a task in the pid namespace of `caller_tid` (its threads and processes,
// zombies too): Linux's find_get_pid, which a pid given in SCM_CREDENTIALS must pass.
int kernel_ptable_task_exists(KernelProcessTable *table, int32_t caller_tid, int32_t visible);

// Create a namespace for a new child before its first instruction. IDs supplied to the
// process table are canonical. These lookups translate at guest ABI boundaries.
// A zero creator starts a namespace at a directly loaded, parentless init.
int kernel_ptable_new_pid_namespace(KernelProcessTable *table, int32_t child, int32_t creator);
int32_t kernel_ptable_pid_visible(KernelProcessTable *table, int32_t observer, int32_t target);
int32_t kernel_ptable_pid_resolve(KernelProcessTable *table, int32_t observer, int32_t visible);
void kernel_ptable_darwin_responsibility_on_exec(KernelProcessTable *table, int32_t pid, int disclaim);
int kernel_ptable_darwin_responsibility(KernelProcessTable *table, int32_t observer, int32_t target,
                                       uint64_t *pid, uint64_t *identity);
enum KernelDarwinDirtyOperation {
    KERNEL_DARWIN_DIRTY_TRACK = 1, KERNEL_DARWIN_DIRTY_SET, KERNEL_DARWIN_DIRTY_GET, KERNEL_DARWIN_DIRTY_CLEAR,
};
int kernel_ptable_darwin_dirty(KernelProcessTable *table, int32_t observer, int32_t target,
                              const KernelCredentials *caller, uint32_t operation, uint32_t flags);
enum KernelDarwinPriorityScope { DARWIN_PRIORITY_PROCESS, DARWIN_PRIORITY_GROUP, DARWIN_PRIORITY_USER };
int kernel_ptable_darwin_priority(KernelProcessTable *table, int32_t observer, const KernelCredentials *caller,
                                 enum KernelDarwinPriorityScope scope, uint32_t who, int set, int *nice);
// child == 0 selects the caller. Remote calls require a directly received
// self right and the identity and image version recorded at receive time.
int kernel_ptable_darwin_task_policy(KernelProcessTable *table, int32_t caller, int32_t child,
                                     uint64_t identity, uint32_t version, int suppression, int set,
                                     KernelDarwinTaskPolicy *policy);
enum KernelDarwinDiskScope { DARWIN_DISK_PROCESS, DARWIN_DISK_THREAD, DARWIN_DISK_BACKGROUND };
int kernel_ptable_darwin_disk_policy(KernelProcessTable *table, int32_t pid, int32_t tid,
                                    enum KernelDarwinDiskScope scope, int set, int32_t *policy);
int kernel_ptable_darwin_vfs_policy(KernelProcessTable *table, int32_t pid, int32_t tid,
                                   enum KernelDarwinDiskScope scope, int32_t type, int set, int32_t *policy);
// Caller has verified the platform app-container authority entitlement.
int kernel_ptable_register_darwin_container(KernelProcessTable *table, int32_t pid, uint32_t owner, const char *path);
int kernel_ptable_darwin_container_registered(KernelProcessTable *table, const char *path);
int kernel_ptable_issue_darwin_container(KernelProcessTable *table, int32_t issuer, int32_t pid, uint32_t version,
                                         const char *path, const char token[KERNEL_DARWIN_CONTAINER_TOKEN]);
int kernel_ptable_consume_darwin_container(KernelProcessTable *table, int32_t pid,
                                           const char token[KERNEL_DARWIN_CONTAINER_TOKEN], uint64_t handle);
int kernel_ptable_release_darwin_container(KernelProcessTable *table, int32_t pid, uint64_t handle);
int kernel_ptable_darwin_container_access(KernelProcessTable *table, int32_t pid, uint32_t uid, const char *path);
int kernel_ptable_issue_darwin_extension(KernelProcessTable *table, int32_t issuer, int32_t pid, uint32_t version,
                                         const char *path, int writable,
                                         const char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN]);
int kernel_ptable_consume_darwin_extension(KernelProcessTable *table, int32_t pid,
                                           const char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN], uint64_t handle);
int kernel_ptable_release_darwin_extension(KernelProcessTable *table, int32_t pid, uint64_t handle);
int kernel_ptable_install_darwin_sandbox(KernelProcessTable *table, int32_t pid, const uint8_t *bytes, size_t size);
void kernel_ptable_set_darwin_platform(KernelProcessTable *table, int32_t pid, int verified);
struct DarwinSandboxFile;
int kernel_ptable_prepare_darwin_exec(KernelProcessTable *table, int32_t pid, int interpreter,
                                     const struct DarwinSandboxFile *file, const char *subject_path,
                                     uint16_t *release_policy);
void kernel_ptable_finish_darwin_exec(KernelProcessTable *table, int32_t pid, uint16_t release_policy,
                                     const void *entitlements, uint32_t size,
                                     const void *xml_entitlements, uint32_t xml_size,
                                     const uint8_t *cdhash, const char *identity, const char *team_id,
                                     int identity_verified, uint32_t build_platform);
enum KernelDarwinSignatureQuery { KERNEL_DARWIN_SIGNING_BLOBS, KERNEL_DARWIN_SIGNING_METADATA };
int kernel_ptable_darwin_signature(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t version,
                                  uint32_t *status, KernelDarwinEntitlements *entitlements,
                                  enum KernelDarwinSignatureQuery query);
// A negative version selects a PID-only query. A NULL argument queries whether a policy is installed.
int kernel_ptable_check_darwin_sandbox(KernelProcessTable *table, int32_t observer, int32_t pid, int32_t version,
                                     unsigned operation, unsigned filter, const char *argument, const char *mount_path);
int kernel_ptable_capture_darwin_sandbox(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t version,
                                        uint8_t *out, size_t capacity, size_t *out_size, int *platform);
enum KernelDarwinSandboxPathOp {
    KERNEL_DARWIN_SANDBOX_FLAGS, KERNEL_DARWIN_SANDBOX_UNLINK, KERNEL_DARWIN_SANDBOX_CREATE,
    KERNEL_DARWIN_SANDBOX_READ_DATA, KERNEL_DARWIN_SANDBOX_WRITE_DATA,
    KERNEL_DARWIN_SANDBOX_WRITE_MODE, KERNEL_DARWIN_SANDBOX_WRITE_OWNER,
    KERNEL_DARWIN_SANDBOX_MAP_EXECUTABLE, KERNEL_DARWIN_SANDBOX_WRITE_TIMES, KERNEL_DARWIN_SANDBOX_IOCTL,
    KERNEL_DARWIN_SANDBOX_EXEC, KERNEL_DARWIN_SANDBOX_EXEC_INTERPRETER,
    KERNEL_DARWIN_SANDBOX_READ_XATTR, KERNEL_DARWIN_SANDBOX_WRITE_XATTR,
    KERNEL_DARWIN_SANDBOX_WRITE_ACL,
    KERNEL_DARWIN_SANDBOX_MOUNT, KERNEL_DARWIN_SANDBOX_UNMOUNT,
    KERNEL_DARWIN_SANDBOX_CHROOT,
};
// With no file path, checks whether the operation is unconditionally allowed.
int kernel_ptable_darwin_sandbox_file(KernelProcessTable *table, int32_t pid, enum KernelDarwinSandboxPathOp op,
                                     const struct DarwinSandboxFile *file);
int kernel_ptable_darwin_sandbox_path(KernelProcessTable *table, int32_t pid, enum KernelDarwinSandboxPathOp op,
                                     const char *path, const char *mount_path);
int kernel_ptable_darwin_sandbox_socket(KernelProcessTable *table, int32_t pid, unsigned operation,
                                       const char *path, unsigned socket);
enum KernelDarwinSandboxShmOp {
    KERNEL_DARWIN_SHM_READ, KERNEL_DARWIN_SHM_CREATE, KERNEL_DARWIN_SHM_WRITE, KERNEL_DARWIN_SHM_UNLINK,
};
int kernel_ptable_darwin_sandbox_shm(KernelProcessTable *table, int32_t pid,
                                    enum KernelDarwinSandboxShmOp op, const char *name);
enum KernelDarwinSandboxSysVOp {
    KERNEL_DARWIN_SYSV_MSG, KERNEL_DARWIN_SYSV_SEM, KERNEL_DARWIN_SYSV_SHM,
};
int kernel_ptable_darwin_sandbox_sysv(KernelProcessTable *table, int32_t pid, enum KernelDarwinSandboxSysVOp op);
int kernel_ptable_darwin_sandbox_host_port(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_sandbox_setugid(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_sandbox_fork(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_sandbox_codesign(KernelProcessTable *table, int32_t observer, int32_t target, int entitlements);
int kernel_ptable_darwin_sandbox_sysctl(KernelProcessTable *table, int32_t pid, const char *name, int write);
int kernel_ptable_darwin_sandbox_fsctl(KernelProcessTable *table, int32_t pid, uint32_t command);
int kernel_ptable_darwin_sandbox_camera(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_sandbox_info(KernelProcessTable *table, int32_t pid, const char *type);
struct DarwinSandboxIOClient;
int kernel_ptable_darwin_sandbox_iokit_open(KernelProcessTable *table, int32_t pid,
                                          const struct DarwinSandboxIOClient *client);
int kernel_ptable_darwin_sandbox_iokit_property(KernelProcessTable *table, int32_t pid, const char *key);
int kernel_ptable_darwin_sandbox_audit(KernelProcessTable *table, int32_t pid);
static inline uint32_t kernel_darwin_pid_version(uint64_t identity) {
    return identity ? (uint32_t)((identity - 1) % INT32_MAX) + 1 : 0;
}
static inline uint32_t kernel_darwin_process_version(const KernelPidRecord *process) {
    return process->darwin_audit_version ? process->darwin_audit_version : kernel_darwin_pid_version(process->identity);
}
// A watch binds to the process currently visible as `pid`, and survives its removal until the
// observer consumes the event. Updating a watch keeps its target. Return a positive watch number.
int kernel_ptable_watch(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t events,
                        const KernelCredentials *status_cred, unsigned previous);
// For a registered watch. A positive hint still needs the locked ownership and revision check.
static inline int kernel_ptable_watch_ready(const KernelProcessTable *table, unsigned watch) {
    return table && watch && watch <= KERNEL_PROC_WATCHES &&
           atomic_load_explicit(&table->records->process_watches[watch - 1].ready, memory_order_acquire);
}
int kernel_ptable_process_events(KernelProcessTable *table, int32_t observer, unsigned watch,
                                 KernelProcessLifecycle *event);
void kernel_ptable_ack_process_events(KernelProcessTable *table, int32_t observer, unsigned watch, uint64_t revision);
void kernel_ptable_unwatch(KernelProcessTable *table, int32_t observer, unsigned watch);
int32_t kernel_ptable_group_visible(KernelProcessTable *table, int32_t observer, int32_t target, int session);
int32_t kernel_ptable_group_resolve(KernelProcessTable *table, int32_t observer, int32_t visible);
uint32_t kernel_ptable_pidns_id(KernelProcessTable *table, int32_t pid);
// Select a regular PID for the initial standalone Mach-O before executing it.
int kernel_ptable_darwin_start_client(KernelProcessTable *table);
int kernel_ptable_darwin_start_init(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_join_init(KernelProcessTable *table, int32_t pid);
int kernel_ptable_darwin_is_init(KernelProcessTable *table, int32_t pid);
void kernel_ptable_caught_signal(KernelProcessTable *table, int32_t pid, int signal, int caught);
int kernel_ptable_init_signal_allowed(KernelProcessTable *table, int32_t sender, int32_t target, int signal);
static inline uint64_t kernel_pidns_ino(uint32_t id) {
    return id ? UINT64_C(0x200000000) + id : UINT64_C(0xeffffffc);
}
// What the host now knows of `id`: its host process (0 keeps the one it has) and thread (0 keeps
// the one it has, unless the host process changes).
int kernel_ptable_set_host(KernelProcessTable *table, int32_t id, int64_t host, int64_t host_thread);
// A process that never ran (the host could not make it) goes without a trace.
void kernel_ptable_discard(KernelProcessTable *table, int32_t pid);
// A thread other than the first ended: its record goes.
void kernel_ptable_remove_thread(KernelProcessTable *table, int32_t tid);
void kernel_ptable_remove_thread_status(KernelProcessTable *table, int32_t tid, int32_t status);
// Process `pid` runs a new program: `comm` (its name's last component; NULL keeps it), the
// executable's path `exe`, and its arguments, kept as far as they fit (KernelPidProgram).
// 0 or -ESRCH.
int kernel_ptable_set_program(KernelProcessTable *table, int32_t pid, const char *comm, const char *exe,
                              size_t argc, char *const argv[], const uint8_t *darwin_uuid);
// Thread or process `id` took the name `name` (PR_SET_NAME), cut to KERNEL_PID_COMM - 1 bytes.
void kernel_ptable_set_mountns(KernelProcessTable *table, int32_t tid, uint32_t inode);
// Which of the `count` mount namespaces `inodes` are held by a live task of a process other than
// `gone` (a task in it, or the process `creators[i]` that made it): held[i] set for those
// (core/fs/mount_space.h, kernel_mount_space_process_gone).
void kernel_ptable_mountns_held(KernelProcessTable *table, int32_t gone, const uint32_t *inodes,
                                const int32_t *creators, unsigned count, uint8_t *held);
int kernel_ptable_set_comm(KernelProcessTable *table, int32_t id, const char *name);
// Thread `tid` of process `pid` called execve, which ended the other threads: the process takes
// the program's name, and the thread becomes its first one, with the pid as its tid. Returns the
// pid.
int32_t kernel_ptable_exec(KernelProcessTable *table, int32_t pid, int32_t tid, const char *comm);
// Process `pid` ended with wait status `status`: its threads go, it becomes a zombie its parent
// is told about, and its children go to their reaper. A process whose parent reaps nothing
// (KERNEL_PID_NOCLDWAIT, or no parent) goes at once. As on Linux, a session leader's controlling
// terminal hangs up: its foreground group gets SIGHUP, and the session loses it; and
// a group that the exit orphans (no member keeps a parent in another group of its session) and
// that has a stopped member gets SIGHUP and SIGCONT (KernelProcessTableHost.signal). The same goes
// for kernel_ptable_host_exited. The table owns the core dump bit (0x80) of a status that a
// signal ends: it is set when the signal's default action dumps core and the process may dump
// one (KernelPidRecord.core_limit, dumpable), and cleared otherwise, whatever the host reported.
void kernel_ptable_exit(KernelProcessTable *table, int32_t pid, int32_t status);
// Stops signal delivery before tearing down a process's files. It is not yet waitable.
void kernel_ptable_begin_exit(KernelProcessTable *table, int32_t pid);
// A signal's default action ends process `pid` (core/task/sys_signal.c's default_action,
// core/task/guest_thread.h's kernel_thread_die): its
// wait status is that signal's, with the core dump bit the table decides (kernel_ptable_exit), when
// its host process goes. The host process need not die of the signal itself: a host may not let
// it (a caged Linux worker on a kernel without PIDFD_SELF_THREAD cannot signal itself, and exits).
// Takes no lock (it may run in a host signal handler).
void kernel_ptable_dying(KernelProcessTable *table, int32_t pid, int signal);
// Where process `pid` is between running and its zombie: KERNEL_PID_SETTLED when there is no such
// process or it is a zombie already (a record a snapshot keeps whole), KERNEL_PID_ENDING when it is
// on its way to one and does no more: it began to exit (kernel_ptable_begin_exit), a signal ends it
// (kernel_ptable_dying), its host process is gone (kernel_ptable_host_exited, under way), or its
// first thread ended with no other thread left (kernel_ptable_remove_thread): its host process
// ends next; KERNEL_PID_LIVE otherwise, a process whose first thread ended while others run
// included. An ending process becomes a zombie (or a freed record) by itself, or once its parent's
// worker takes in the end of its host process (kernel_ptable_collect), and both
// kernel_process_exit and kernel_instance_process_gone then notify Instance.task_exits.
typedef enum { KERNEL_PID_LIVE = 0, KERNEL_PID_ENDING = 1, KERNEL_PID_SETTLED = 2 } KernelPidEnding;
KernelPidEnding kernel_ptable_ending(KernelProcessTable *table, int32_t pid);
// Tells the table what this host process knows of the ends of its children and has not told it yet
// (KernelProcessTableHost.collect), as a wait does before it looks. A host takes them in on a
// thread of its own as well (Linux: the reaper; macOS: the relay, darwin_guest_service_children),
// but a snapshot's freeze holds macOS's relay back in every member, and an ending child whose end
// only its parent's worker takes in becomes a zombie only through this meanwhile
// (refactor/11-snapshot.md, "正在退出的成员等它成为僵尸").
void kernel_ptable_collect(KernelProcessTable *table);
// Save a host CPU sample before the worker exits, without publishing its wait status.
void kernel_ptable_exit_usage(KernelProcessTable *table, int32_t pid, uint64_t user_ns, uint64_t system_ns);
// The host process `host` ended with `status` (its host wait status, which is Linux's): what the
// worker that owns the host child sees when it reaps it. A process that did not end through
// kernel_ptable_exit (killed by the host, crashed) ends now; for one that did, only its CPU times
// are taken. Runs release_locks for each newly exiting process before publishing its exit, with
// the process table unlocked: everything the process held goes there (kernel_instance_process_gone),
// for once the exit is out its parent may wait, end, and take the caller with it. Returns its pid,
// or 0 when the table does not know the host process.
// `unfinished` (when not NULL) is the end of a host child that host process was taking in when it
// ended (kernel_ptable_reap_begin), 0 in its pid when none: the caller finishes it
// (kernel_ptable_reaped_exited).
int32_t kernel_ptable_host_exited(KernelProcessTable *table, int64_t host, int32_t status, uint64_t user_ns,
                                  uint64_t system_ns, void (*release_locks)(void *, int32_t), void *context,
                                  KernelPidReaping *unfinished);
// A host process reaps its host children itself (Linux: its reaper thread), and between taking a
// child's end from the host (which frees the child's host pid: no one else will see it) and the
// table's taking it in (kernel_ptable_host_exited) it may itself be killed, together with that
// child: KillProcessGroup kills a whole cgroup at once. So the reaper says what it is about to
// take in first: host process `reaper` takes in the end of its host child `child`, with host wait
// status `status`. kernel_ptable_reap_end, once the table has it, forgets it; the report of the
// reaper's own end hands it out (`unfinished` above) if it was still there.
void kernel_ptable_reap_begin(KernelProcessTable *table, int64_t reaper, int64_t child, int32_t status);
void kernel_ptable_reap_end(KernelProcessTable *table, int64_t reaper);
// The end of `reaping` that its reaper did not live to report (kernel_ptable_host_exited's
// `unfinished`): its guest process ends, as kernel_ptable_host_exited ends one, unless it is the
// same no more (another identity) or its end was taken in already. Returns its pid, or 0.
// `unfinished` as kernel_ptable_host_exited's, for a reaper killed while reaping.
int32_t kernel_ptable_reaped_exited(KernelProcessTable *table, const KernelPidReaping *reaping,
                                    void (*release_locks)(void *, int32_t), void *context,
                                    KernelPidReaping *unfinished);
// Process `pid` stopped by signal `signal`, or (`signal` 0) continued: its parent is told.
void kernel_ptable_stopped(KernelProcessTable *table, int32_t pid, int signal);
// Apply a job-control event from the native creator of this process allocation.
void kernel_ptable_observe_child_job(KernelProcessTable *table, int32_t pid, uint64_t identity, int signal);
// The signal process `pid` is stopped by, 0 when it runs (or is not there).
int kernel_ptable_stop_signal(KernelProcessTable *table, int32_t pid);
// Sets or clears one of KERNEL_PID_SUBREAPER and KERNEL_PID_NOCLDWAIT; returns whether it was set.
int kernel_ptable_flag(KernelProcessTable *table, int32_t pid, unsigned flag, int set);
// RLIMIT_CORE of process `pid`: its old value into `old` (unless NULL), then `limit` (unless
// NULL) set, as setrlimit checks it: -EINVAL for a soft limit above the hard one, -EPERM for a
// raised hard limit unless `may_raise` (CAP_SYS_RESOURCE). 0, or -ESRCH.
int kernel_ptable_core_limit(KernelProcessTable *table, int32_t pid, const uint64_t limit[2], uint64_t old[2],
                             int may_raise);
// RLIMIT_NOFILE the instance's processes start with: the first sets it, from what it was given
// (a native child inherits its parent's limits), before it forks; `hard` at least `soft`.
void kernel_ptable_set_nofile(KernelProcessTable *table, uint64_t soft, uint64_t hard);
// What kernel_ptable_set_nofile set, or Linux's defaults (GUEST_FD_DEFAULT_SOFT and _HARD) where
// nothing did.
void kernel_ptable_nofile(const KernelProcessTable *table, uint64_t out[2]);
// RLIMIT_NOFILE (soft, hard) of process `pid`: its own where it set one (setrlimit, prlimit, or
// inherited with its record from its parent), else the instance's. The record is where the limit
// is: a descriptor table keeps a copy of the soft one (kernel_process_sync_nofile). 0 or -ESRCH,
// with the instance's in `out`.
int kernel_ptable_process_nofile(KernelProcessTable *table, int32_t pid, uint64_t out[2]);
// Whether another process changed process `pid`'s RLIMIT_NOFILE since it last asked (prlimit sets
// KERNEL_PID_NOFILE_CHANGED): 1, the mark cleared and the limit (as kernel_ptable_process_nofile
// gives it) in `out`; else 0.
int kernel_ptable_take_nofile_change(KernelProcessTable *table, int32_t pid, uint64_t out[2]);
// The process thread `tid` belongs to (Linux's find_task_by_vpid, then its thread group): `tid`
// itself for a process, its group's pid for another thread, a zombie's own until it is waited for.
// -ESRCH when there is no such thread.
int32_t kernel_ptable_thread_group(KernelProcessTable *table, int32_t tid);
// Per-process resource limits (getrlimit / setrlimit / prlimit64) for `target_pid` (0 = caller).
int kernel_ptable_rlimit(KernelProcessTable *table, int32_t caller_pid, const KernelCredentials *caller_cred,
                         int32_t target_pid, uint32_t resource, const uint64_t limit[2], uint64_t old[2],
                         uint64_t default_stack, uint64_t default_nofile, uint64_t max_nofile);
// Scheduling priority (getpriority / setpriority), PRIO_PROCESS (0), PRIO_PGRP (1) or PRIO_USER (2)
// with `who` 0 for the calling thread's own: getpriority returns 20 - nice (1..40).
int kernel_ptable_getpriority(KernelProcessTable *table, int32_t caller_tid, int which, int32_t who);
int kernel_ptable_setpriority(KernelProcessTable *table, int32_t caller_tid, const KernelCredentials *caller_cred,
                              int which, int32_t who, int nice);
// ioprio_get (`set` negative: the best, the lowest value, of those `which` and `who` name, as for
// getpriority) and ioprio_set (to `set`, which the caller checked: 0, as kernel_ptable_set_sched
// lets `caller`). -EINVAL, -ESRCH, -EPERM.
int kernel_ptable_ioprio(KernelProcessTable *table, int32_t caller_tid, const KernelCredentials *caller, int which,
                         int32_t who, int set);
// The scheduling (KernelPidSched) of thread `tid` as `caller_tid` names it (0: the caller), live
// or a zombie not yet reaped: 0, or -ESRCH.
int kernel_ptable_get_sched(KernelProcessTable *table, int32_t caller_tid, int32_t tid, KernelPidSched *out);
// Which fields of KernelPidSched kernel_ptable_set_sched changes.
enum {
    KERNEL_SCHED_SET_CPUS = 1,
    KERNEL_SCHED_SET_POLICY = 2, // policy, priority and reset_on_fork
    KERNEL_SCHED_SET_NICE = 4,
    KERNEL_SCHED_SET_IOPRIO = 8,
};
// Sets the `fields` of thread `tid`'s scheduling to those of `want`, all or none, as `caller` may
// (NULL: the kernel itself, which may do anything). Linux's checks, without CAP_SYS_NICE: the
// caller's effective uid is the target's real or effective one (check_same_owner; ioprio_set's
// set_task_ioprio: its real or effective uid is the target's real one); no real-time policy and no
// lower nice value (RLIMIT_RTPRIO and RLIMIT_NICE are 0), and no way out of SCHED_IDLE. Values
// are the caller's to check. 0, or -ESRCH, -EPERM.
int kernel_ptable_set_sched(KernelProcessTable *table, int32_t caller_tid, const KernelCredentials *caller,
                            int32_t tid, const KernelPidSched *want, unsigned fields);
// A new thread `child` takes the scheduling and personality of thread `creator` that made it, not
// its process's (kernel_ptable_add_thread's default): kernel_clone_task. Ids are the instance's own.
int kernel_ptable_inherit_thread(KernelProcessTable *table, int32_t child, int32_t creator);
// personality(2) of thread `tid`: the old persona, then `persona` set unless it is 0xffffffff (a
// query). Linux keeps any value and acts on none of its flags here. -ESRCH for no such thread.
int64_t kernel_ptable_personality(KernelProcessTable *table, int32_t tid, uint32_t persona);
// Whether process `pid` is dumpable (PR_GET_DUMPABLE), after it is set to `set` unless that is
// negative (PR_SET_DUMPABLE). -ESRCH.
int kernel_ptable_oom_adj(KernelProcessTable *table, int32_t tid, uint64_t identity, int *value,
                          int write, int privileged);
int kernel_ptable_dumpable(KernelProcessTable *table, int32_t pid, int set);
// What a process gets that starts without a parent (or from a snapshot that does not say): no
// core dumps, but a hard limit any process may raise its soft one to, as Linux's init_task.
enum { KERNEL_PID_DUMPABLE_DEFAULT = 1 };
#define KERNEL_PID_CORE_LIMIT_DEFAULT {0, UINT64_MAX}
// Thread `tid` (or a process's first thread) sleeps in an interruptible wait (`sleeping`), or
// runs again. Takes no lock: the thread publishes it at once, in the record in slot `*slot`,
// which it looks for again (and keeps in `*slot`) when that is not its own; KERNEL_PID_SLOTS
// there says it has none, and it does nothing. A sleep that begins publishes `call` first, the
// system call it sleeps in (NULL: none known).
void kernel_ptable_set_sleeping(KernelProcessTable *table, int32_t tid, uint32_t *slot, int sleeping,
                                const KernelPidSleepCall *call);

// ---- What system calls have to do (core/task/observe.h) -----------------------------------------

// The work word of thread `tid`'s record (KernelPidRecord.work), or NULL when it has none. Takes no
// lock: the record stays in its slot while its thread lives.
_Atomic uint32_t *kernel_ptable_work(KernelProcessTable *table, int32_t tid);
// Something that decides what system calls have to do changed: each thread of process `pid` (0:
// of every process of the instance) looks again at its next call (KERNEL_WORK_REFRESH). Takes no
// lock: a record that comes or goes meanwhile looks again in any case.
void kernel_ptable_observe(KernelProcessTable *table, int32_t pid);

// ---- ptrace (refactor/32-ptrace.md) -------------------------------------------------------------

enum { KERNEL_PTRACE_TRACEME, KERNEL_PTRACE_ATTACH, KERNEL_PTRACE_SEIZE };
// Thread `tracer` (credentials `cred`) traces thread `target` from now on, `how` says how
// (TRACEME: `target` asks for its parent thread, `tracer` is unused), with `options`. 0, -ESRCH
// (no such thread), -EPERM (traced already, of the tracer's own process, ending, or not allowed:
// kernel_ptrace_may_attach). An attach sends the target SIGSTOP (as kernel_ptable_queue_signal).
int kernel_ptable_ptrace_attach(KernelProcessTable *table, int32_t tracer, int32_t target, int how, uint32_t options,
                                const KernelCredentials *cred);
// The tracer of thread `tid` (its tid; /proc/PID/status's TracerPid), 0 when it is not traced.
int32_t kernel_ptable_tracer(KernelProcessTable *table, int32_t tid);
// The tracing of thread `target` by thread `tracer`, for a request on it: 0, or -ESRCH when it is not
// traced by it, or (`stopped`) not in a ptrace-stop. With `stopped` the record is returned under the
// table's lock in *out, which kernel_ptable_ptrace_done lets go of; NULL `out` only checks.
int kernel_ptable_ptrace_get(KernelProcessTable *table, int32_t tracer, int32_t target, int stopped,
                             KernelPtraceRecord **out);
void kernel_ptable_ptrace_done(KernelProcessTable *table);
// How a tracer restarts a stopped thread (kernel_ptable_ptrace_resume).
enum {
    KERNEL_PTRACE_CONT,       // it runs on (PTRACE_CONT)
    KERNEL_PTRACE_SYSCALLS,   // and stops at its next system call's entry or exit (PTRACE_SYSCALL)
    KERNEL_PTRACE_SINGLESTEP, // it runs one instruction and stops with SIGTRAP (PTRACE_SINGLESTEP)
    KERNEL_PTRACE_LISTEN,     // it stays stopped in its job-control stop (PTRACE_LISTEN)
    KERNEL_PTRACE_DETACH,     // it runs on, traced no more (PTRACE_DETACH)
};
// Restarts stopped thread `target` of `tracer` as `how` says (KERNEL_PTRACE_CONT, ...), with
// `signal` (0: none) passed on. 0, -ESRCH (kernel_ptable_ptrace_get), or for KERNEL_PTRACE_LISTEN
// -EIO when the thread is not seized or not in a PTRACE_EVENT_STOP.
int kernel_ptable_ptrace_resume(KernelProcessTable *table, int32_t tracer, int32_t target, int how, int signal);
// Thread `target` of `tracer` is to stop (its record's `trap`): PTRACE_INTERRUPT, which needs a
// seized thread (else -EIO), or, with `attach`, a thread its tracer has just attached to that is in a
// job-control stop. 1 with its process in *tgid when its process's relay is to make it look
// (kernel_signal_trap); 0 when it needs not (it is stopped already, or not in a job-control stop);
// -ESRCH when it is not traced by `tracer`.
int kernel_ptable_ptrace_interrupt(KernelProcessTable *table, int32_t tracer, int32_t target, int attach,
                                   int32_t *tgid);
// Thread `tid`, when it is stopped for its tracer, looks again whether it is to stay stopped: it is
// to end (kernel_ptrace_end). It stays stopped for the tracer, as the table sees it, until it ends.
void kernel_ptable_ptrace_wake(KernelProcessTable *table, int32_t tid);
// The tracing of the thread whose work word (KernelPidRecord.work) is `work`; NULL for a word that
// is not one of the table's.
KernelPtraceRecord *kernel_ptable_trace_of(KernelProcessTable *table, const _Atomic uint32_t *work);
// Thread `tid` stops for its tracer with wait status `status` (and, for a signal-delivery-stop,
// `info`; `message` for PTRACE_GETEVENTMSG): its tracer's waits see it, and its process gets
// SIGCHLD (CLD_TRAPPED). 1 with the value of the record's `wake` as of the stop in *seen, for the
// thread to sleep on until it moves; 0 when it is not traced (any more).
int kernel_ptable_ptrace_stop(KernelProcessTable *table, int32_t tid, int32_t status, const LinuxSignalfdSiginfo *info,
                              uint64_t message, uint32_t *seen);
// The new thread or process `child` of thread `parent`, made as `event` says (FORK, VFORK, CLONE of
// KernelPtraceEvent), is traced as `parent` is when the parent's tracer asked for that event
// (PTRACE_O_TRACEFORK, ...), and is to stop as it starts: its record's `event` is `trap`, or
// `seized_trap` when the tracer seized the parent. 1 when it is traced, 0 when it is not.
int kernel_ptable_ptrace_inherit(KernelProcessTable *table, int32_t parent, int32_t child, int event, int32_t trap,
                                 int32_t seized_trap);
// Thread `tid`, when it is traced, is to stop with `event` (its record's) and `message`, or with
// `about` (a canonical id, not 0) as the tracer's pid namespace shows it for the message. With `now`
// the stop is made at once (kernel_ptable_ptrace_stop, with status (SIGTRAP | event << 8) << 8 |
// 0x7f): the thread, which runs something else meanwhile (a vfork child), takes it up when it is
// back. 1 when it is traced, else 0.
int kernel_ptable_ptrace_event(KernelProcessTable *table, int32_t tid, int32_t event, uint64_t message, int32_t about,
                               int32_t call, int now);
// Takes what thread `tid` is still to stop with (its record's `event`, `event_message`,
// `event_call`): the event, 0 for none.
int32_t kernel_ptable_ptrace_take_event(KernelProcessTable *table, int32_t tid, uint64_t *message, int32_t *call);

// ---- Requests to another process (core/task/remote.h) ----------------------------------------

// The transfer block of thread `tid`, for the request it is about to make; NULL when it has no
// record or the table no blocks.
unsigned char *kernel_ptable_remote_block(KernelProcessTable *table, int32_t tid);
// Thread `tid` makes `request` (its answerer, op, target, address and size; the input already in its
// transfer block) and sleeps until it is answered: the result, with request->size the bytes in the
// block now. -ESRCH when the target is not there, or (KERNEL_REMOTE_THREAD) not a thread stopped for
// `tid`, or it goes before it answers. A signal `task` can take ends the wait with -EINTR while
// nobody has taken the request yet (it is withdrawn); once taken, the wait goes on.
int64_t kernel_ptable_remote_call(KernelProcessTable *table, struct KernelTask *task, int32_t tid,
                                  KernelRemoteRequest *request);
// The address space process `pid` has now, which an execve replaces: its process identity
// (KernelPidRecord.identity) and the space's number (never 0), for a request of memory that must
// be of that space and no later one (KernelRemoteRequest.space: /proc/PID/mem). 0, or -ESRCH.
int kernel_ptable_space(KernelProcessTable *table, int32_t pid, uint64_t *identity, uint32_t *space);
// Whether some request waits for an answerer. Takes no lock.
int kernel_ptable_remote_waiting(KernelProcessTable *table);
// For the answerer of `kind`: the relay of host process `host` (KERNEL_REMOTE_MEMORY; with `tid`,
// for process `tid` alone, where the host process runs several in memories of their own), or
// stopped thread `tid` (KERNEL_REMOTE_THREAD). Takes the first request posted for it: 1 with a copy of it
// in *out, its slot in *slot, and its input (out->size bytes at most `capacity`) copied to `input`;
// 0 when none waits.
int kernel_ptable_remote_take(KernelProcessTable *table, unsigned kind, int64_t host, int32_t tid,
                              KernelRemoteRequest *out, uint32_t *slot, void *input, size_t capacity);
// Answers the request taken from `slot` (`taken`, as kernel_ptable_remote_take gave it) with `result`
// and `size` bytes of `output`; nothing when its requester is gone meanwhile.
void kernel_ptable_remote_answer(KernelProcessTable *table, uint32_t slot, const KernelRemoteRequest *taken,
                                 int64_t result, const void *output, size_t size);

// ---- Questions ----------------------------------------------------------------------------------

// The parent of process `pid` (getppid): 0 for none, -ESRCH.
int32_t kernel_ptable_parent(KernelProcessTable *table, int32_t pid);
void kernel_ptable_children_cpu(KernelProcessTable *table, int32_t pid, uint64_t *user_ns, uint64_t *system_ns);
// A copy of the record of `id`: 0, or -ESRCH.
int kernel_ptable_get(KernelProcessTable *table, int32_t id, KernelPidRecord *out);
// Darwin proc_info uses ids in the caller's PID namespace.
int kernel_ptable_darwin_pidinfo(KernelProcessTable *table, int32_t observer, int32_t pid, int include_zombie,
                                 const KernelCredentials *same_user, KernelPidRecord *out);
int kernel_ptable_darwin_pidpath(KernelProcessTable *table, int32_t observer, int32_t pid,
                                 char *out, size_t capacity);
enum KernelDarwinProcList {
    KERNEL_DARWIN_PROC_ALL = 1,
    KERNEL_DARWIN_PROC_PGRP = 2,
    KERNEL_DARWIN_PROC_UID = 4,
    KERNEL_DARWIN_PROC_RUID = 5,
    KERNEL_DARWIN_PROC_PPID = 6,
};
int kernel_ptable_darwin_listpids(KernelProcessTable *table, int32_t observer, unsigned type, uint32_t filter,
                                  int32_t *ids, unsigned capacity);
// Policy check for guest operations that already resolved their canonical process ids.
int kernel_ptable_darwin_proc_access(KernelProcessTable *table, int32_t observer, int32_t target,
                                     unsigned operation);
// pidfds (core/task/pidfd.h). A pidfd names process `pid`, whose allocation is `identity`: once it
// is reaped, its wait status stays (KernelPidExit). Nothing when `pid` is no longer that process.
void kernel_ptable_pidfd_made(KernelProcessTable *table, int32_t pid, uint64_t identity);
// The wait status of the reaped process whose allocation was `identity`, as process `observer`
// may have it: 0; -EREMOTE when the process was outside the observer's pid namespace; -ESRCH
// when the table does not have it (not reaped yet, named by no pidfd, or past the last
// KERNEL_PID_EXITS).
int kernel_ptable_reaped_status(KernelProcessTable *table, int32_t observer, uint64_t identity, int32_t *status);
// The ids of the processes (threads too with `threads`) from `after` up, in order, at most `max`:
// how many. For /proc.
// The counter is valid only during the life of the process leader.
_Atomic uint64_t *kernel_ptable_resident(KernelProcessTable *table, int32_t pid);
unsigned kernel_ptable_usage(KernelProcessTable *table, uint64_t *resident);
int kernel_ptable_list(KernelProcessTable *table, int32_t after, int threads, int32_t *ids, int max);
// The ids of the threads of process `pid`, its own first, in order, at most `max`: how many, or
// -ESRCH. For /proc/PID/task.
int kernel_ptable_threads(KernelProcessTable *table, int32_t pid, int32_t *ids, int max);
// What /proc/ID shows of process or thread `id`, read at once.
typedef struct {
    KernelPidRecord task;    // the record of `id`: the process's own, or one of its threads'
    uint64_t resident;
    KernelPidRecord process; // its process's
    KernelPidProgram program;
    int32_t threads;         // how many threads the process has
    int32_t foreground;      // the foreground group of its controlling terminal; -1 without one
    KernelPidSleepCall call; // what `task` last published it sleeps in; valid while task.sleeping
} KernelPidView;
// 0, or -ESRCH.
int kernel_ptable_view(KernelProcessTable *table, int32_t id, KernelPidView *out);
// The guest pid of host process `host`, or 0 when it is not one of the instance's. Takes no lock:
// callable from a signal handler.
int32_t kernel_ptable_pid_of_host(const KernelProcessTable *table, int64_t host);

// ---- Credentials --------------------------------------------------------------------------------

// PR_SET_PDEATHSIG and PR_GET_PDEATHSIG of thread `tid` (KernelPidRecord.pdeath_signal): with
// `signal` 0..KERNEL_PDEATH_SIGNAL_MAX sets it and returns 0, with -1 returns it; -LINUX_EINVAL for
// another signal, -LINUX_ESRCH without the record.
enum { KERNEL_PDEATH_SIGNAL_MAX = 64 };
int kernel_ptable_pdeath_signal(KernelProcessTable *table, int32_t tid, int signal);

// Thread `id` has credentials `cred` now (kernel_cred_commit). The table holds
// the namespace reference, and a failed update leaves the old credentials in place. A change is
// Linux's commit_creds: a process whose identity changes, or that gains capabilities, is no longer
// dumpable, and the thread loses its parent death signal.
int kernel_ptable_set_cred(KernelProcessTable *table, int32_t id, const KernelCredentials *cred);
// A list of the instance of `count` sorted groups, for setgroups of more than
// KERNEL_CRED_GROUPS_INLINE (core/task/group_lists.h): 0 with *list, holding a reference for the caller,
// which drops it (kernel_ptable_group_list_release) once credentials naming it are committed, or
// -LINUX_ENOMEM.
int kernel_ptable_group_list_add(KernelProcessTable *table, const uint32_t *groups, uint32_t count, uint32_t *list);
void kernel_ptable_group_list_release(KernelProcessTable *table, uint32_t list);
// The supplementary groups of thread `id` as its record has them now, canonical: the first
// `capacity` into `out`. Returns how many it has, or -LINUX_ESRCH.
int64_t kernel_ptable_cred_groups(KernelProcessTable *table, int32_t id, uint32_t *out, uint32_t capacity);
// Thread `id`, just made, starts with `cred` (Linux's copy_creds for a clone, or the identity an
// instance or `vmia exec` starts its first process with): what it was born with, no change.
int kernel_ptable_establish_cred(KernelProcessTable *table, int32_t id, const KernelCredentials *cred);
// Moves a process with only one task into a newly created child user namespace.
// The returned credentials are a copy of the committed process record.
int kernel_ptable_new_user_namespace(KernelProcessTable *table, int32_t pid, KernelCredentials *out);
int kernel_ptable_open_userns_file(KernelProcessTable *table, int32_t pid, const KernelUserNsFile *request,
                                  uint32_t *id);
int kernel_ptable_userns_target(KernelProcessTable *table, int32_t pid, const KernelCredentials *caller,
                               KernelUserNamespaceId *id);
int kernel_ptable_pidns_target(KernelProcessTable *table, int32_t pid, const KernelCredentials *caller, uint32_t *id);
// nsfs file ledger operations, with the process table lock already held.
int kernel_ptable_ns_file_relative_locked(KernelProcessTable *table, const KernelUserNsFile *file,
                                          const KernelCredentials *caller, int parent, uint32_t *id);
void kernel_ptable_ns_file_close_locked(KernelProcessTable *table, int32_t pid, uint32_t id);
// The instance's identity (KernelIdentity) into the table's header, and back: what a fork child
// and a restore find there.
void kernel_ptable_set_identity(KernelProcessTable *table, const KernelIdentity *identity);
void kernel_ptable_identity(const KernelProcessTable *table, KernelIdentity *out);
int kernel_ptable_darwin_login(KernelProcessTable *table, int32_t pid,
                              char login[KERNEL_DARWIN_LOGIN_BYTES], int set);
int kernel_ptable_hostname(KernelProcessTable *table, char hostname[KERNEL_HOSTNAME_BYTES], int set);
int kernel_ptable_darwin_mempath(KernelProcessTable *table, char mempath[KERNEL_DARWIN_MEMPATH_BYTES], int set);
int kernel_ptable_darwin_external_root(KernelProcessTable *table);
int kernel_ptable_create_coalition(KernelProcessTable *table, int32_t pid, unsigned flags, uint64_t *id);
int kernel_ptable_end_coalition(KernelProcessTable *table, int32_t pid, uint64_t id, int reap);
int kernel_ptable_name_coalition(KernelProcessTable *table, int32_t pid, uint64_t id, const char *name);
int kernel_ptable_set_coalition_write_limit(KernelProcessTable *table, int32_t pid, uint64_t id, int64_t mib);
uint64_t kernel_ptable_charge_coalition_write(KernelProcessTable *table, uint64_t id, uint64_t bytes);
int kernel_ptable_join_spawn_coalitions(KernelProcessTable *table, int32_t pid,
                                        const KernelDarwinCoalitionMembership *membership);
void kernel_ptable_darwin_boot_salt(KernelProcessTable *table, uint64_t salt[2]);

// ---- Robust futex lists -------------------------------------------------------------------------

// Sets the robust list head of thread `tid` (set_robust_list). 0, or -ESRCH.
int kernel_ptable_set_robust_list(KernelProcessTable *table, int32_t tid, uint64_t head);

// Takes the robust list heads of the threads of process `pid` (`host` 0), or of every thread whose
// host process is `host` (`pid` 0), and calls `each` with each tid and head: the lists a process
// leaves as it ends, each walked once, by whoever takes it first (core/task/sys_process.h, "Who walks a
// robust list"). A head taken reads 0 afterwards. Takes no lock: callable from a signal handler,
// when a fatal signal ends the process, and from a host process that keeps a dead one's memory.
void kernel_ptable_take_robust_lists(KernelProcessTable *table, int32_t pid, int64_t host,
                                     void (*each)(void *context, int32_t tid, uint64_t head), void *context);

// Whether a thread whose host process is `host` still has a robust list that nobody took.
int kernel_ptable_host_has_robust_lists(const KernelProcessTable *table, int64_t host);

// ---- Signals ------------------------------------------------------------------------------------

// Where a signal goes: a process, or one thread of it.
typedef struct KernelSignalTarget {
    int32_t id;
    int64_t host, host_thread;
    uint64_t identity, group_identity;
    int zombie; // signal delivery is a no-op after exit teardown begins
    // Who may signal it (kernel_cred_may_signal): its real and saved uids, and its session.
    uint32_t uid, suid;
    int32_t sid;
    int32_t tgid; // its process
} KernelSignalTarget;

// The installed Sandbox policy on a caller sending to a resolved process or thread.
int kernel_ptable_darwin_sandbox_signal(KernelProcessTable *table, int32_t caller, const KernelSignalTarget *target);

// The processes kill(pid) from process `caller` reaches: `pid` itself, 0 for the caller's group, -1
// for every process but the first one (pid 1) and the caller, or -pgid. Returns how many (at most
// `max`), or -ESRCH.
int kernel_ptable_kill_targets(KernelProcessTable *table, int32_t caller, int32_t pid, KernelSignalTarget *out,
                               int max);
// reboot(2) in the PID namespace of process `caller` (Linux's reboot_pid_ns; the instance's own
// namespace is one too, whose init is pid 1): its init will end as killed by `signal`, whatever
// kills it, and *init is that init, for the caller to kill. 0, or -LINUX_ESRCH when it has none.
int kernel_ptable_reboot(KernelProcessTable *table, int32_t caller, int signal, KernelSignalTarget *init);
// The signal a reboot of the instance's own namespace ends pid 1, and the instance, as; 0 for none.
int kernel_ptable_rebooted(KernelProcessTable *table);

// Control groups (core/fs/cgroup.h), in hierarchy slot `hierarchy`; `cgroup` is a node + 1, 0 the
// root. A live thread is one that has not ended: a thread record, or a process record whose first
// thread runs.
// The ids of the live threads in `cgroup` (`processes`: of their processes, each once, ascending),
// as process `observer`'s PID namespace sees them; how many, at most `max`.
int kernel_ptable_cgroup_list(KernelProcessTable *table, int32_t observer, unsigned hierarchy, uint16_t cgroup,
                              int processes, int32_t *out, int max);
// How many live threads are in each cgroup: counts[node + 1] += ..., counts[0] the root's.
void kernel_ptable_cgroup_count(KernelProcessTable *table, unsigned hierarchy, uint32_t *counts, unsigned length);
// Moves thread `target` (`whole`: all the threads of its process) into `cgroup`: `target` as thread
// `caller` sees it, 0 for `caller` itself (its process with `whole`). `v1` checks Linux's v1
// permission: the caller's effective uid is 0 or the target's real or saved uid (EACCES). 0,
// -LINUX_ESRCH for no such live thread.
int kernel_ptable_cgroup_attach(KernelProcessTable *table, int32_t caller, int32_t target, int whole, int v1,
                                unsigned hierarchy, uint16_t cgroup);
// The cgroup of thread `tid` in `hierarchy`, as above; 0 when there is no such thread.
uint16_t kernel_ptable_cgroup_of(KernelProcessTable *table, int32_t tid, unsigned hierarchy);
int kernel_ptable_group_targets(KernelProcessTable *table, int32_t group, KernelSignalTarget *out, int max);
// The thread tkill(tid) or tgkill(tgid, tid) reaches (`tgid` 0 for any). 0, or -ESRCH.
int kernel_ptable_thread_target(KernelProcessTable *table, int32_t tgid, int32_t tid, KernelSignalTarget *out);

// ---- wait4 and waitid ---------------------------------------------------------------------------

enum {
    KERNEL_WNOHANG = 1,
    KERNEL_WUNTRACED = 2, // WSTOPPED
    KERNEL_WEXITED = 4,
    KERNEL_WCONTINUED = 8,
    KERNEL_WNOWAIT = 0x01000000,
    KERNEL_WNOTHREAD = 0x20000000,
    KERNEL_WALL = 0x40000000,
    KERNEL_WCLONE = (int)0x80000000,
};

typedef struct {
    int32_t pid, status, uid;
    int32_t code;   // CLD_EXITED, CLD_KILLED, CLD_DUMPED, CLD_STOPPED or CLD_CONTINUED
    int32_t value;  // waitid's si_status: the exit code or the signal
    uint64_t user_ns, system_ns;
} KernelWaitResult;

typedef struct {
    enum { KERNEL_WAIT_ANY, KERNEL_WAIT_PID, KERNEL_WAIT_PGID } kind;
    int32_t id; // PGID zero selects the caller's group
} KernelWaitSelector;

// Callers reject INT32_MIN before converting the signed wait4 selector.
static inline KernelWaitSelector kernel_wait4_selector(int32_t pid) {
    if (pid == -1) return (KernelWaitSelector){KERNEL_WAIT_ANY, 0};
    if (pid >= 1) return (KernelWaitSelector){KERNEL_WAIT_PID, pid};
    return (KernelWaitSelector){KERNEL_WAIT_PGID, -pid};
}

// One look for a child of the thread `caller` (or its group without __WNOTHREAD) that `pid`
// selects (as wait4's: >0, -1, 0, -pgid) in a state
// `options` asks for (KERNEL_WEXITED for ended ones; wait4 always asks for it). A zombie found is
// reaped unless KERNEL_WNOWAIT; one whose SIGCHLD is still on its way (KERNEL_PID_NOTICE_PENDING)
// is not ready yet. Returns the child's pid, 0 when children can still match but none is ready,
// or -ECHILD when no child can supply a requested event.
// `*events` (may be NULL) is the caller's event counter as it was before the look, for
// kernel_ptable_wait.
int32_t kernel_ptable_wait_once(KernelProcessTable *table, int32_t caller, int32_t pid, int options,
                                KernelWaitResult *out, uint32_t *events);
// The same, sleeping until a child is ready unless KERNEL_WNOHANG: -EINTR when a signal `task`
// can take arrives first. With KERNEL_WNOHANG it still waits for a zombie whose notice is going
// out, since its SIGCHLD may already have arrived. Before it returns a child, the host hands over
// the signals it holds for this process (KernelProcessTableHost.receive).
int32_t kernel_ptable_wait(KernelProcessTable *table, struct KernelTask *task, int32_t caller, KernelWaitSelector selector,
                           int options, KernelWaitResult *out);

// ---- Process groups, sessions and terminals -----------------------------------------------------

// The job control operations: setpgid (target, argument = pgid), getpgid and getsid (target, 0 for
// the caller), setsid; and, for terminal `terminal`, what its ioctls and opens ask.
enum GuestJobOperation {
    JOB_EXEC, JOB_GET_PARENT, JOB_GET_GROUP, JOB_GET_SESSION, JOB_SET_GROUP, JOB_SET_SESSION,
    JOB_TTY_ATTACH, JOB_TTY_DETACH, JOB_TTY_GET_GROUP, JOB_TTY_SET_GROUP, JOB_TTY_GET_SESSION, JOB_TTY_CURRENT,
};

// Returns 0 or a negative Linux errno, the answer in *value. JOB_TTY_DETACH (TIOCNOTTY) from the
// session leader hangs the terminal up: its foreground group gets SIGHUP and SIGCONT, and every
// process of the session loses it.
int kernel_ptable_job(KernelProcessTable *table, int32_t caller, enum GuestJobOperation operation, int32_t target,
                      uint32_t terminal, int32_t argument, int32_t *value);
// Terminal `terminal` hung up: it is nobody's controlling terminal any more.
void kernel_ptable_hangup(KernelProcessTable *table, uint32_t terminal);
// The same for a terminal whose other side went (a pseudo-terminal's master closed): the leader of
// the session it controls gets SIGHUP and SIGCONT first, as Linux's tty_vhangup sends them
// (tty_signal_session_leader).
void kernel_ptable_hangup_session(KernelProcessTable *table, uint32_t terminal);
// Sends `signal` from the kernel to the foreground group of terminal `terminal`, the controlling
// terminal of some session (KernelProcessTableHost.signal): what a character typed at it
// generates. Nothing when no session has it.
void kernel_ptable_signal_foreground(KernelProcessTable *table, uint32_t terminal, int signal);
// Whether process `pid` is in a background group of terminal `terminal`, its controlling terminal,
// for job control's checks (kernel_terminal_access): 0 when not (another terminal, no foreground
// group, or the foreground one), 1 when it is, 2 when it is and its group is orphaned: no member
// has a parent in another group of the session, which would continue a stopped job.
int kernel_ptable_terminal_background(KernelProcessTable *table, int32_t pid, uint32_t terminal);
// Whether process `pid` is in the foreground group of terminal `terminal`, which its session
// controls. Takes no lock: callable from a signal handler.
int kernel_ptable_in_foreground(const KernelProcessTable *table, int32_t pid, uint32_t terminal);

// ---- Signals between processes ------------------------------------------------------------------
//
// A signal one process sends another goes through the table: it waits there for the receiver,
// addressed by its guest pid, and the doorbell of the host process that runs the receiver rings
// (KernelProcessTable.ring); that host process's relay takes what is queued for each process it
// runs (kernel_signal_receive, core/task/sys_signal.h) and posts it there. The host process is
// whichever the receiver's record names (KernelPidRecord.host): its own worker, or the worker
// whose thread runs it as a vfork child (core/task/vfork.h). A signal for a process that moved to
// another host process meanwhile (a vfork child's execve) waits for the new one, which takes what
// is queued for it as it starts.

// Queues `info` for guest process `pid`, for its thread `tid` (0: the process), marks the records of
// the threads that may take it (KERNEL_PID_WORK_QUEUED: `tid`'s, or every thread's of the process),
// and rings the doorbell of the host process that runs it. A standard signal already queued for the same
// receiver is not queued twice. 0, -ESRCH (no such live process), or -EAGAIN (no room: a
// kill(2)'s signal, whose info Linux may lose, then counts as sent).
int kernel_ptable_queue_signal(KernelProcessTable *table, int32_t pid, int32_t tid, const LinuxSignalfdSiginfo *info);
// Takes the oldest signal queued for guest process `pid`, and the thread it is for (0: the
// process): 1, or 0 when there is none.
int kernel_ptable_take_signal(KernelProcessTable *table, int32_t pid, int32_t *tid, LinuxSignalfdSiginfo *info);

#endif
