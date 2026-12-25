# 阶段 7：实例级服务

目的：给"跨进程共享的内核状态"一个明确的归属和一个统一的接口。完成后，每一种内核对象的作用域都写在代码里，新增跨进程对象有固定的做法。

前置：阶段 5 完成（`worker_main` 里已经有 `instance_connect`，但它背后还是现有的几套机制）。

## 为什么需要这个阶段

一个 guest 进程是一个宿主进程。`core/` 里的对象都活在某一个宿主进程的内存里，`fork` 之后父子各有一份，互不相通。Linux 语义里有不少状态要求多个进程看到同一份：

| 状态 | Linux 语义 | 现在怎么处理 |
| --- | --- | --- |
| 管道、socket 的内容 | 父子进程、无关进程共享 | macOS 用宿主管道和宿主 socket，正确。Windows 用进程内的 `core/pipe.c`，因为 Windows 不支持 `fork`，暂时不出错 |
| 文件偏移 | `fork` 后父子共享同一个打开文件描述的偏移 | macOS 靠宿主 fd 在 `fork` 时共享，正确 |
| 进程组、会话、控制终端 | 实例内全局 | macOS：supervisor 持有 `GuestJobs`（`core/job_control.c`），worker 经 rootfs 代理的通道调用（`instance_job_call`，`darwin_guest.c:266`、`1645`） |
| Unix 域 socket 的路径名字空间 | 实例内全局 | macOS：`macos/local_namespace.c`，同样由代理进程提供（`rootfs_serve` 的参数里带着它） |
| pid 的分配和可见性 | 实例内全局 | macOS：直接用宿主 pid |
| 信号的跨进程投递 | 实例内全局 | macOS：宿主 `kill`，外加经 supervisor 的进程组投递 |
| SysV 消息队列、信号量、共享内存 | 系统级全局 | 实例级（已完成，28-sysv-ipc.md）：记录在 `KernelInstanceShared.sysv`，段是实例 tmpfs 的无名文件 |
| tmpfs 的内容（`/tmp`、`/dev/shm`） | 系统级全局 | 实例级：记录在 `KernelInstanceShared.tmpfs`，字节在 broker 保管的宿主内存对象里（03-files.md"tmpfs"）；每个 worker 都有 `/dev/shm`；macOS 没有实例共享内存，用进程自己的 |
| `eventfd`、`timerfd`、`epoll` 实例 | `fork` 后父子共享同一个对象 | 进程内对象，`fork` 后变成两份。`eventfd` 在父子间用作通知时会出错（待确认现在是否有用例覆盖） |
| `flock` 和 `fcntl` 记录锁 | 系统级全局 | 交给宿主文件锁 |
| futex（`MAP_SHARED` 上的） | 映射同一页的进程共享 | Linux worker 交给宿主 futex，正确；Windows x64 按对象号和偏移在实例的共享 futex 表里配对，正确；macOS 不跨进程（[21-object-scope.md](21-object-scope.md) G1，等 G11） |

这些机制各自是对的或者暂时够用，问题在于**没有一个地方写着"这个对象是什么作用域"**。于是每加一个对象，都要重新想一遍 `fork` 之后会怎样；Windows 将来支持多进程时，没有清单可以对照。

## 目标

1. `core/` 里每个内核对象类型声明自己的作用域。
2. 实例级的对象经一个接口访问：`Instance`（定义见 [ARCHITECTURE.md](ARCHITECTURE.md)）。
3. `Instance` 有两个实现：进程内的默认实现（没有 supervisor 时用），和经 IPC 访问 supervisor 的实现。

## 步骤

### 7.1 作用域清单

**做什么。** 在 `core/scope.h` 定义：

```c
typedef enum {
    KSCOPE_TASK,          // 属于一个线程
    KSCOPE_PROCESS,       // 属于一个进程，fork 时复制
    KSCOPE_DESCRIPTION,   // 属于一个打开文件描述，fork 后父子共享
    KSCOPE_INSTANCE,      // 属于一个实例，实例内所有进程共享
} KernelScope;
```

给 `KernelFileOps` 增加一个只读成员 `KernelScope scope` 和一个可选函数 `int (*after_fork)(void *obj, int in_child)`。每一张 `ops` 表填写：

| 对象 | 作用域 | `fork` 之后 |
| --- | --- | --- |
| 宿主文件、宿主目录、宿主管道、宿主 socket、终端 | `DESCRIPTION` | 宿主 fd 已经共享，不需要处理 |
| `core/pipe.c` 的内存管道 | `PROCESS` | 在支持 `fork` 的宿主上不允许使用，见 7.3 |
| `eventfd`、`timerfd` | 按 Linux 应当是 `DESCRIPTION`，现在的实现是 `PROCESS` | 见 7.3 |
| epoll 实例 | `DESCRIPTION` | macOS 的 kqueue 不随 `fork` 继承，现有的 `darwin_fd_events_after_fork` 负责重建，改为这个对象的 `after_fork` |
| `signalfd`、`inotify` | `PROCESS`（它们观察的是本进程的状态） | 子进程里重新绑定到子进程的信号状态 |
| procfs、sysfs 的文件 | `PROCESS` | 无 |
| tmpfs 的文件 | `INSTANCE` | 见 7.3 |
| memfd | `DESCRIPTION` | macOS 用宿主临时文件承载，已经共享 |

`sys_fork` 在子进程里遍历 FD 表，对每个对象调用 `after_fork`。现在散落在平台代码里的"`fork` 之后要重建什么"的知识全部收到这张表里。

**检查。** 新增单元测试 `tests/core/test_scope.c`：遍历所有登记的 `ops` 表，断言每一张都填了 `scope`；作用域为 `PROCESS` 且没有 `after_fork` 的对象必须在一张明确的豁免名单里，名单里的每一项写明理由。

### 7.2 `Instance` 接口和两个实现

**做什么。**

1. 新增 `core/instance.h`，内容是 ARCHITECTURE.md 里的 `Instance`。`KernelProcess` 增加 `Instance *instance`。
2. **进程内实现** `core/instance_local.c`：直接持有一个 `GuestJobs`、一张本地 socket 名字表、一个 pid 计数器。单进程运行（没有 supervisor）时用它。Windows 现在就属于这种情况。
3. **远程实现** `host/darwin/instance_remote.c`：把现有三处调用收进来：
   - `instance_job_call`（`macos/instance_jobs.h`）→ `Instance.job_control` 和 `Instance.signal_send`。
   - `rootfs_request_socket`（`macos/rootfs_ipc.c:125`）→ `Instance.local_bind`。
   - `darwin_guest.c` 里直接调用宿主 `kill` 的地方 → `Instance.signal_send`。
4. `core/` 里的调用方只通过 `task->process->instance`。阶段 4f 给 `HostProc` 留的 `job_control` 原语删除，它本来就不是宿主原语。

**传输层不动。** 现在作业控制和本地 socket 都搭在 rootfs 代理的通道上。本步骤只是在 worker 一侧把它们从"文件系统请求"里分出来，归到 `Instance` 名下。supervisor 一侧的服务循环（`rootfs_serve`，`macos/rootfs_ipc.c:221`）不改。把实例服务拆成独立通道是可选的后续工作。

**完成标准。**

- `core/` 里没有 `instance_job_call`、没有直接的 `kill`。
- Windows 上 `setpgid`、`getpgid`、`setsid`、`getsid` 经进程内实现可用（单进程内的语义）。
- 单元测试：用进程内实现跑 `core/job_control.c` 的现有用例。

### 7.3 把作用域不对的对象改对

按 7.1 的清单，逐个处理现在作用域与 Linux 语义不一致的对象。每个对象一次提交。

| 对象 | 现在 | 改为 | 做法 |
| --- | --- | --- | --- |
| `eventfd` | 进程内计数器 | `DESCRIPTION` | 在支持 `fork` 的宿主上用 `HostIpc` 的共享内存加一个宿主管道做通知；不支持 `fork` 的宿主继续用进程内实现。由 `HostProc` 的能力标志 `can_fork` 选择 |
| `timerfd` | 进程内 | `DESCRIPTION` | 同上。优先级低，`fork` 之后共享 `timerfd` 的程序很少，先在 7.1 的豁免名单里写明 |
| 内存管道 | `PROCESS` | 保持，但只在 `can_fork` 为假时使用 | `sys_pipe2` 调用 `HostIpc.pipe_create`；Windows 的实现返回内存管道，其他宿主返回宿主管道。这就是决策 D2 的落点 |
| tmpfs | `PROCESS` | `INSTANCE`（已完成） | 记录在实例共享内存里（`KernelInstanceShared.tmpfs`，`core/fs/tmpfs.h`），文件的字节在宿主内存对象里，由 broker 按 key 保管（13-broker.md"Memory objects"）；`MAP_SHARED` 映射对象本身（03-files.md"tmpfs"） |
| SysV IPC | `PROCESS`（macOS 原型：宿主文件上的定长区，轮询） | `INSTANCE`（已完成） | 28-sysv-ipc.md：记录在实例共享内存（`KernelInstanceShared.sysv`，锁字），等待用唤醒点，段是实例 tmpfs 的无名文件、按 memfd 映射（`GuestHost.map_file`），附着数在对象表的持有上；没有用 `shared_object` 和 `HostIpc` |

**完成标准。** 7.1 的测试里豁免名单只剩 `timerfd`（如果决定暂缓）和有明确理由的条目。

### 7.4 Windows 多进程

Windows x64 的 `fork` 已经实现（影子引擎），不走 `HostProc.fork`，而是快照：父进程把自己写进一个匿名 section（`windows/fork.c`），以 `elfrun --fork SECTION` 启动新的 worker，子进程在同样的地址上重建 guest 内存、寄存器、fd、信号处置和 worker 的记账。guest 内存全部分配在 `windows_guest_alloc` 的专用地址区间里，所以父进程用过的地址在子进程里一定空着。`vfork` 是延后的 `fork`：子进程在父进程的线程上运行，到 `execve` 或退出时才生成真正的进程，系统调用经 `GuestAbi.syscall_restart` 在新进程里重做（`core/task/vfork.c` 与 Linux 共用）。

还缺的东西：

| 需要的东西 | 现状 |
| --- | --- |
| 复制 FD 表里的对象 | 管道（宿主命名管道，`windows/host_pipe.c`）、宿主文件、标准流已继承；其余对象要 7.1 的作用域清单 |
| 实例级状态 | 7.2 的远程实现，需要一个 Win32 的 supervisor |
| tmpfs 换成可共享的承载 | 已完成：实例级 tmpfs；`fork` 子进程按 inode 重新打开 tmpfs 描述符（`PART_TMPFS_FILES`），共享映射按继承的 section 重新映射 |
| ARM64 和静态引擎 | 没有快照；静态引擎的 guest 栈在宿主线程栈上，要先搬进 guest 区间 |

### 7.5 The process table

**What.** One table per instance holds every process and thread the guest can name
(`core/process_table.h`, `core/process_table.c`); `core/task/sys_process.c` answers the system calls
from it. It replaces the instance's pid counter, `core/job_control.c` (setpgid, setsid and
terminal job control are operations on the same records now) and `host/posix/host_instance.c`.

**Finding a record.** The table holds an index of its live records (`index_link`): a bitmap of the
slots in use, which scans walk instead of every slot ever used, and hash chains by id, so that
looking for an id nothing has costs no more than finding one (`kill` of a missing pid 50,000 times
beside 2,000 ended threads: native 5.7 ms, 137 ms before, 15.5 ms now; medians of 4 interleaved runs
on this container's 4 vCPUs). Both change under the table's lock. A process killed while it held the
lock may leave the index half changed, so whoever takes the lock over makes it again from the records
(`index_rebuild`; `tests/core/test_process_table.c`, `check_dead_holder`). Only the check whether a
lock's holder is gone looks for a record without the lock, and it reads the slots (`find_unlocked`).

**Listing.** `kernel_ptable_list` makes one pass over the live records with the lock held. It used to
look at every slot ever used once for each id it returned; processes that kept reading `/proc` then
held the lock nearly all the time, and one that ended could wait tens of seconds for it (the lock is
not fair). `tests/external/gvisor`'s `ProcTask.ProcRootNeverListsZeroTID` and
`ProcPidStatTest.ReapedTaskNeverReportsPIDZero` (check U) timed out so now and then. 2,048 forks beside
four threads that list `/proc`, on this container's 4 vCPUs: 2.2 to 2.4 s in each of 4 runs, against
2.5 s, 2.6 s, 15 s and more than 70 s before the index above, and 23 s, 39 s and twice more than 70 s
with it (native 0.2 s).

**Layout.** `KernelPidTable`: a header (magic, version, size), the lock word, the last id handed
out, 64 controlling-terminal records and 1024 process/thread records of 104 bytes each
(`KernelPidRecord`: id, thread group, parent, process group, session, terminal, state, kind,
exit signal, flags, wait status, an event counter, uid, host process and host thread, user and
system time, start time, `comm`, and the thread's robust list head), and beside each slot what its process runs
(`KernelPidProgram`: the executable's path and the command line, 256 bytes each), which the
process publishes at its start and at each `execve` and a fork inherits; other processes'
`/proc/<pid>` reads it there rather than from that process's memory. Beside each slot too, the
system call its thread sleeps in (`KernelPidSleepCall`: number, six arguments, stack pointer and
program counter), which the thread writes before it sets `sleeping` (`kernel_task_sleeping`, from
`KernelTask.call`, the call the dispatcher runs) and `/proc/ID/syscall` and
`/proc/ID/task/TID/syscall` show, as Linux's `proc_pid_syscall`: how a person finds what a hung
process of the instance waits for, from `vmia exec` (`tests/linux/proc_syscall.c`, check L). The
call stays the thread's while its signals are delivered after it (`kernel_thread_syscall_end`),
so a SIGSTOP that ends a `pause` shows `pause` with the PC it returns to (`KernelTask.call_pc`: the
restart moves the guest's PC back before the stop parks the thread, Linux's after). As Linux's
`collect_syscall`, only the number is the call's: the arguments (`GuestAbi.syscall_arguments`),
SP and PC are the registers as they are now, so a stop that comes after a handler's frame was set
up on the way back shows the handler's entry, its arguments and its frame's SP (entering a handler
clears `call_pc`). A stop at a safe point outside a call shows `-1 SP PC` of where the guest was
(`KernelTask.regs`); a zombie reads `-1 0x0 0x0`, as Linux's whose stack is gone, and so does a
group's first thread that exited before the others (`KernelPidRecord.leader_exited`). Nothing in it is a pointer,
so it works mapped at any address in any process, and the bytes are the snapshot:
`kernel_ptable_check` accepts a copy whose header matches (version 2, with the program array and the robust list heads). Ids run from 1 to 32767, then wrap to 300, skipping any id still in use as a
pid, tid, process group or session. A record is looked up from slot `id & 1023`, with a scan
when that slot holds another.

**Scope and access.** `KSCOPE_INSTANCE`. A process reaches it as
`process->instance->processes`; `KernelLocalInstance` (`core/instance_local.c`) sets one up over
records the host maps, which a single-process host simply does not share.

**Lock.** A spin lock on the shared word, which holds the guest pid of the holder. A waiter
yields to the host after a while; every 1024 yields it asks the host whether the holder's host
process is alive (`KernelProcessTableHost.alive`) and takes the lock over from a dead one. A
zombie is dead: its reaper may be the waiter itself, which reaps nothing until it has the lock
(the Linux worker's zygote reaps its workers, and a worker that ended holding the lock deadlocked
the instance). The Linux host asks a pidfd, which reads ended once the process has, reaped or not,
and needs no /proc, which a caged worker cannot open (`linux_host_alive`); `kill(pid, 0)` alone
reaches a zombie.
Critical sections are short and never block; notifications are sent after the lock is released.
The table lock is separate from the process's kernel locks (`core/kernel_lock.h`): the process
calls take only MMR in `core/syscall_table.c` (getpid, getppid and gettid none), and wait4 and
waitid are marked BLOCK, so their sleep lets go of what the caller holds (`kernel_block_begin`).

**A reaper that ends while reaping.** A host process learns of its host child's end from
`waitid(WNOWAIT)`, reaps it with `wait4` and then reports it (`kernel_instance_process_gone`,
`kernel_ptable_host_exited`). Killed between the two (a cgroup's processes are killed together:
Android's `KillProcessGroup` kills the service, its children and their reapers at once), it used to
take the report with it: the child's record stayed alive forever, listed in `cgroup.procs` and never
reaped by its guest parent, and init waited out its whole retry window. Before `wait4` the reaper
now writes on its own record which child it is reaping (`kernel_ptable_reap_begin`: the child's guest
pid and host identity, with the wait status of `waitid`) and clears it once the report is made
(`kernel_ptable_reap_end`). When the reaper's own end is reported, the marker is handed back as
unfinished (`kernel_ptable_host_exited`'s last argument) and the child's end is finished as if it had
been reported (`kernel_ptable_reaped_exited`), and so on down a chain of reapers that ended together.
The record is matched by pid and identity, not by host pid, which the host may have given again.
Linux host only (`host/linux/host_process.c` `linux_reap_child`); the Darwin and Windows reapers do
not mark yet. Unit test: `tests/core/test_process_table.c` (reaper, child, grandchild).

**Wakeups.** Each process record has an event counter, bumped whenever something its waits
care about changes (a child exits, stops or continues; an orphan is reparented to it). wait4 and
waitid look at the table, then sleep until the counter moves (`KernelProcessTableHost.wait`) or
a signal arrives; the changer calls `notify` with the parent's pid, host identity and SIGCHLD
siginfo (guest `si_pid`). On Linux the counter is a shared futex and the host sends SIGCHLD
itself; on Windows a manual-reset event named after the waiter's Windows process id and a post
to its signal mailbox.

The table keeps an exited child eligible only for waits that request `WEXITED`. An event-only
wait can still block on a matching live child. Windows reports stops and continues after the
guest threads park or resume through core's signal handling. Darwin obtains native events from
the host and tracks its own direct fork children to check whether a stop or continue can still
occur while an earlier child's exit remains available for reaping.
Each child also records its creating thread for `__WNOTHREAD`. A surviving thread takes over
when that thread leaves, while the parent's process ID still supplies `getppid` and SIGCHLD
routing. The process table records ownership in snapshots. The Darwin adapter tracks the same
ownership for its direct native children, which remain waitable on the host after guest exit.

For waits served by core, consuming an exit credits the parent's CPU totals with the child's own
time and the time previously credited to that child. Core stores the totals in the process table
and snapshots. `WNOWAIT`, stop and continue reports, and automatic reaping leave the totals alone.
Linux `wait4` supplies host CPU time including host-reaped descendants. The Linux adapter uses
`/proc/PID/stat` child times to remove that contribution before core applies the guest totals.
The subtraction has the resolution of the Linux host's clock ticks. The remaining Linux usage
counters still come from the host. Darwin uses its native waits and sets `SA_NOCLDWAIT` on the host
for guests that ignore `SIGCHLD` or request automatic reaping.

The process table classifies a child by its exit signal. `__WCLONE` selects children whose
exit signal differs from `SIGCHLD`, including silent children, and `__WALL` selects both
classes. The parent's `SIGCHLD` disposition controls automatic reaping for `SIGCHLD` children.
Exec and adoption by a different process set the child's exit signal to `SIGCHLD`. Ownership
transfer between threads of one parent keeps the child's current signal. Darwin translates the
wait filters for its native fork children, which all use `SIGCHLD`.

The gVisor `CloneSIGCHLD` and `CloneWCLONE` cases require a concurrent guest process using
`CLONE_VM | CLONE_FILES | CLONE_FS | CLONE_SIGHAND` without `CLONE_THREAD` or `CLONE_VFORK`.
This requires a separate process record, thread group, pending signals and lifecycle, with
references to each resource the flags share. The signal dispositions must be shareable
independently of pending signals. Descriptor slots and filesystem context also need independent
owners, with final release after the last user. The worker must keep mappings and translation
state coherent across both processes. Exec has to detach the executing process from the shared
address space and signal dispositions while the other process continues. The existing vfork
path keeps the calling thread suspended until the child exits or execs.
Enable this clone combination once the shared resource owners and separate exit paths are in
place. The shared test for processes with copied address spaces checks the exit classification
separately from sharing these resources.

`CLONE_SIGHAND` now has its own disposition table in core. The Linux and Windows x86-64
workers use it for `CLONE_VM | CLONE_VFORK | CLONE_SIGHAND`. Other threads of the parent can
observe changes while the child runs, and an ordinary fork copies the active table. Exec resets
handled signals on the executing process's copy. Each process keeps its own pending signals
and each thread keeps its own mask. The host signal receiver uses an atomic handler cache
that can be read without following the shared table's lifetime.

The Linux and Windows x86-64 workers and the macOS ARM64 inline vfork path support
`CLONE_FILES`. Both processes use the same descriptor slots and close-on-exec bits while
the caller retains the table. For POSIX locks managed by core, the table's owner determines
conflicts and release. Queries report the PID that set the lock. On Linux and Windows, exec
takes a private copy of the slots before preparing the handoff. The copy retains the open
descriptions and applies `FD_CLOEXEC` independently. If handoff preparation fails, core
restores the shared table before returning to the old image.

`CLONE_FS` retains a filesystem context for cwd, root, umask and the worker's mount view.
The context owns its directory references until its last user exits and has no reference to
any process's descriptor table. A regular fork from an inline child takes the caller's cwd
and umask into its private filesystem context. On Windows these values travel with the fork
record. On Linux the new worker takes ownership of its copy after the host fork.
Darwin's inline child supports the shared filesystem operations and still lacks the nested
host fork. Exec of a child sharing this context requires preserving its identity across
workers, since Linux exec retains the shared filesystem context. That handoff is pending.

The Darwin inline path uses the caller's FD table for pipe creation and file mappings.
The host process's event registry serves every table in it (with `CLONE_FILES` the shared
one, without it the child's own): each call names its caller's table. The child
uses the same address-space adapter as the parent, so userspace allocation works during
the clone. An instance worker runs plain vfork inline. After exec preflight it forks a
native worker, binds the existing guest PID to that worker and gives it private FD slots
and the child's filesystem context. The calling parent thread resumes when the new
image is installed or the native worker exits. A shared `CLONE_FS` context still needs
cross-worker ownership before it can survive this handoff.

Darwin's any-child and process-group waits probe both sources. Core selects and reaps
children without a host process, applying the guest's wait filters and `WNOWAIT`.
The Darwin adapter samples native `wait4` and `waitid` while holding the worker lock,
then sleeps and rechecks both sources when neither has an event. Native waits still
collect host resource usage. A guest process group selector carries its own type, so
`waitid(P_PGID, 1, ...)` can select group 1 directly.

On Darwin, an inline child's process-table notice posts `SIGCHLD` to its local parent
with the guest PID, UID and exit status before the zombie becomes waitable. The caller's
saved parent mask governs delivery while the thread still runs the child. The guest
disposition controls automatic reaping in the process table. Native children continue
to report through XNU. For an instance worker with guest process identities, the
Darwin adapter watches native children before it lets them run. XNU supplies
terminal status and reaping events through kqueue, including when
`SA_NOCLDWAIT` suppresses its own `SIGCHLD`. Guest waits consume and unregister
ordinary children under the same worker lock as the event collector. When XNU
reaps a child on its own, the collector delivers the corresponding Linux
notification if the guest disposition calls for it. Core retains the PID and UID
seen by the parent for this observer until native collection, independently of
whether the guest process remains waitable. The watch is keyed by the process
allocation identity and ends on collection, cancellation, or the parent's exit.
`process.vfork-exec-autoreap` checks normal exit, `SIGKILL`, and delivery to a
parent that waits for automatic reaping before reading its pending signal.

Linux binds shared lock ownership to the native PID of the broker, zygote, or
worker before it touches the instance. Each new host process sets its own
identity after fork. Recovery can check that owner after the process table has
automatically released its guest PID. This removes the shared FIFO lock hang
between the parent's pipe close and the zygote's child reaper in
`process.vfork-exec-autoreap`.

On Linux worker, native waits supply the status and usage. Core publishes one
pending child `SIGCHLD` per guest parent before the child's record can disappear,
and applies `SIG_IGN` and `SA_NOCLDSTOP` when creating the notice. The Linux
host wakes the parent's signal watch using a native thread identity. The watch
imports the notice into the guest's pending signals. A guest wait also imports
the notice before returning, including when automatic reaping makes it return
`ECHILD`. Native child signals carry no guest identity and do not enter this
path. The pending record survives a host exec handoff, which binds the new
worker's wake target.

The syscall dispatcher binds the caller's active file state for the duration of dispatch.
Procfs consumes that state for local `fd`, `fdinfo` and `cwd` lookups, including directory
listings. An inline child can therefore inspect a shared descriptor table and its own
working directory through the same procfs mount as its parent.

**Ownership of host processes.** A host process belongs to the worker that started it.
- `CLONE_PARENT` in core creates a process whose parent, wait owner and exit signal are those
  of the creator. The child copies the creator's resources and credentials. On the Linux and
  Windows workers, the host collector reports status by native identity and the instance's
  process table delivers it to the guest parent.
- Linux: the instance broker is the host's child subreaper and collects orphaned workers.
  Each worker reaps its own host children on a thread of its own
  (`reap_host_children`) and tells the table (`kernel_ptable_host_exited`, `kernel_ptable_stopped`);
  a guest process ends in the table only once its host process is gone, with the host's wait
  status, so its files and locks are released when its parent's wait returns. Senders' pids in
  host signals are translated to guest pids (`catch_signal`).
- Windows x64: the table is in a section the first worker creates and every fork child inherits
  through the snapshot's handle list. Before `ExitProcess` the worker closes guest descriptors
  and samples live CPU counters. The broker publishes the terminal status after host death.
  Core keeps the larger user and system counters from the worker and broker samples so a late
  host query that undercounts cannot replace the earlier sample.
- macOS initially assigns PID 1 before the worker has opened the program.
  ELF and `boot-darwin` keep it. When the first program is a standalone
  Mach-O, dyld would treat it as launchd. Before starting dyld the worker
  switches that record, its leader IDs and the bootstrap thread to the native
  worker PID. The process identity stays the same. A subsequent `vmia exec` uses
  `KERNEL_PID_MAX + host PID` so native PID wrap cannot alias a guest thread
  that only the shared allocator knows about. Only snapshot restore may bind
  a replacement worker to an existing shared PID.
- macOS: native fork normally uses the host PID as the guest PID. A vfork exec handoff
  keeps the allocated guest PID. The supervisor registers the host identity of an
  authenticated worker's direct child. Ordinary waits and SIGCHLD use the native child.
  For `CLONE_PARENT` and custom exit signals, the supervisor retains XNU's
  `NOTE_EXITSTATUS` against the registered process allocation until the guest parent
  imports it. The native creator reaps its own host child. Core applies the guest wait
  filters and delivers the corresponding signal to the guest parent.
  While the native creator lives, its wait collector also forwards confirmed stop and
  continue events. Core publishes the corresponding SIGCHLD in the guest parent's
  shared mailbox. After the native creator exits, XNU denies waitid to other observers
  and its process signal event lacks the corresponding wait status.
  `waitid` takes resource usage from native `wait4` on reaping. For `WNOWAIT` and live
  events the supervisor samples CPU counters from the same direct host child.

**What moved.** `windows/children.c` lost its child list and its wait4: it holds handles and
reports deaths. The Linux worker's wait4 passthrough, getpid/getppid/gettid and
set_tid_address answers are gone, as are the Windows worker's. kill, tkill, tgkill and their
siginfo forms resolve guest ids to host identities in core (`kernel_process_signal`), so
process groups and `kill(-1)` work on every host with a table. `F_GETLK` reports guest pids.

**同一进程内的等待点索引。** `KernelWake` 的 256 个桶只保存本进程的指针，不改变实例共享区。每个桶中，同一 `KernelWakePoint` 的监听项连续排列，依次保留各自的输入和输出序号。本地通知只查目标所在的桶。移除临时监听时，查看相邻两项即可判断当前进程是否还有该点的监听。

跨进程通知只提供门铃序号。中继持写锁检查本进程 arm 过的点（`KernelWake.armed`，一个最多 512 个点的开放寻址集合），每点找到它的监听组检查一次，代价与 arm 过的点数成正比，不与本进程的监听项总数成正比：一个服务进程（Wine 的 wineserver）监听每个客户的管道和 socket，几千项，而一次门铃通常只关于一个点。`kernel_wake_arm` 不论位原来是否已置都把点记进集合：门铃号可以从已退出的进程那里接过来，它留在点上的位还在，只在 0 变 1 时登记会漏掉这样的点，它的门铃来了也没人看（推理所得，没有测试能稳定造出接手的门铃号）。集合里的点可能已过时（位已清、监听已摘），检查时找不到监听就丢掉，不读点的内存；监听在位已置时才挂上的，挂上时登记。集合满了置 `armed_full`，下一次检查退回遍历全部监听并重新登记。一个组中有任意队列非空时，必须保留订阅，点留在集合里。全部为空时，先清掉本进程的位，再检查一次。若有线程并发入队，则恢复订阅并通知这一组的所有队列。不同进程的订阅位各自保留。监听自己的点没动时（输入、输出序号都等于已见的），`notify_watch` 只读两次计数，不做原子交换。`test_wake.c` 使用多于桶数的等待点，交错注册两组监听，覆盖哈希冲突、独立通知、空队列清理和最后一次取消。

**Darwin 消息通道的唤醒。** 普通消息、一次性回复以及携带接收权的消息入队后，
通道在锁内记录接收者，释放锁后通知接收者的 relay。再向 `host_requests` 广播会让每个
worker 检查信号、进程事件和端口，导致它们争用共享进程表。发送路径只用通道已有的通知。
分配器范围内的 PID 直接查表。宿主分配的 PID 可能超过索引范围，此时按完整 PID 在
doorbell 数组中查找，不能等下一次周期轮询。

发送者等待队列空间时在 `channel_space` 上临时注册。最后一个临时监听移除后，
relay 已无法通过监听列表清掉该进程的订阅位。为此，`kernel_wake_unwatch_and_disarm`
在持有监听列表写锁时检查是否还有同一唤醒点的其他监听，只在没有时清除本进程的位。
这个接口只用于没有独立订阅的长期唤醒点，普通文件描述符的关闭路径不额外扫描列表。

释放槽位时，`channel_space` 通知阻塞发送者，`channel_writable` 通知非阻塞发送失败后
等待 `MACH_NOTIFY_SEND_POSSIBLE` 的进程。后者先订阅再检查可写性。发送与可写判断共用每个通道的容量和全局预留量，
避免释放一个槽位后仍按较小的旧容量继续等待。仅注册端口失效通知
的进程只需订阅 `channel_notify`，通道中止时才唤醒。端口失效和可写通知仍按事件种类
广播给订阅者，尚未按单个端口索引。进程退出和其他实例级服务仍使用原有通知。

`tests/core/test_wake.c` 检查大 PID 定向唤醒、进程退出以及多个发送者相继取消监听。
`tests/elf-runtime/fixtures/darwin_channel_wake.c` 在 Shadow 中通过 fork 继承注册的发送权，
验证满队列恢复、顺序和失效通知（检查 I）。本次在 Apple Silicon 上单独运行新增用例，未运行完整 Linux 核心测试或其他宿主测试。

**Mach 非阻塞收取。** 对于已有消息的通道，过去先取得共享锁判断就绪，释放后又
取得同一把锁收取。普通轮询现在只用 `kernel_channel_may_receive` 排除空通道。
它沿用原来的空队列判断，不能用来发送通知。收取仍在锁内核对句柄、接收权转移、
备用消息、对象所属和关闭状态。每次交付后先核对端口、通道和所属进程，再用相同的
判断避免队列刚排空时多做一次非阻塞收取。端口通知等需要确切结果的调用仍走
`kernel_channel_ready`。单测 `test_channel.c` 覆盖排空、接收权转移、备用消息、
关闭和句柄复用。Apple Silicon 上单独运行了相关用例，未跑完整 Linux 通道测试。

**进程事件轮询。** 每次 workqueue 调度都会遍历进程监听。每个 `KernelProcessWatch`
用一个原子标志表示有事件或目标已经退出，写入者在进程表锁内发布。工作队列没有本地
待处理事件且标志为零时可跳过加锁。有本地事件时仍须核对订阅掩码的变更，有新事件
时仍须在锁内验证观察者、读取内容、按版本确认。即使未订阅退出也要发布目标结束，
以便回收监听。`tests/core/test_process_table.c` 覆盖过期确认、退出和复用监听槽位。

**Darwin 工作队列槽位。** 只有成功注册新事件时才从空闲栈移走槽位。查找空位不消耗
有效条目。删除不存在的监听，或校验失败的新增请求，都不会改变可用容量。此前，
两个有效监听交替释放和注册，每次释放后再发一次相同的删除请求，即可在标识符
8193 上收到 ENOSPC。`tests/elf-runtime/fixtures/darwin_workqueue_slots.c` 在检查 I 中
验证这个序列，并检查失败删除仍返回 ENOENT。

**Tests.** `tests/core/test_process_table.c`: allocation and wrap-around, fork, exit, wait
(pid, -pgid, -1, WNOHANG, WNOWAIT, `__WCLONE`), `SA_NOCLDWAIT`, stop and continue, reparenting to
pid 1 and to a subreaper, process groups and sessions, terminals, signal routing, execve from a
non-main thread, the serialized table, taking the lock over from a dead holder, and eight real
processes over `MAP_SHARED` memory with futex waits.

Futex words that hold tids (PI futexes, robust lists) and terminal job control are the table's
too, in guest ids (core/task/sys_process.h, "Futexes whose words hold tids" and "Terminals"): the
Linux worker no longer hands them to the host kernel, which would read them as host ids.

A process that SIGKILL or a crash of its worker ends has its robust lists walked by its keeper
(core/instance.h, "Keepers"; linux/host_process.h) before its parent's wait can return it.

**Not done.** See 90-known-defects.md, "The process table": terminal job control has the gaps
listed there (a worker that leads its host session cannot stop, no SIGWINCH from a guest
pseudo-terminal, none on Windows); a Windows worker that another
program terminates leaves its robust lists unwalked.

## 本阶段完成后的状态

- 每个内核对象的作用域有声明、有测试。
- 实例级状态只经 `Instance` 访问。
- 决策 D2（两种管道后端）和"macOS 不启用内存 tmpfs"不再是两条孤立的平台配置，而是同一条规则的两个结果：**进程级的对象只能用在不会 `fork` 的宿主上**。

## 进展

**打开文件自己报告名字（7.1 的前置）。** `readlink("/proc/self/fd/N")` 依次问：挂载表（`KernelFsOps.describe_file`，连同每个挂载的下层 `KernelMount.fallback`）；打开文件自己（`KernelFileOps.describe`，管道、socket 和内核的匿名对象给出 Linux 的 `pipe:[ino]`、`socket:[ino]`、`anon_inode:[eventfd]` 等形式）；最后才是 `KernelProcFs.describe_host_fd`，现在只有 macOS worker 设置它。Linux worker 和 Windows worker 的 `describe_host_file` 已删除，`windows/mounts.c` 的全局指针 `described` 随之删除。

**生成的文件的名字。** procfs、sysfs、tracefs 打开时把生成的文件（blob）记下它在文件系统里的路径（`kernel_blob_name`），它们的 `describe_file` 先问 `kernel_blob_describe`；文件挂载（`/etc/hosts`、`/etc/resolv.conf`、`/etc/hostname`、GPU 的清单，`core/fs/filemount.c`）的文件就是挂载点本身，`fm_describe_file` 给出 `/`，`describe_in` 再加上挂载点的路径。原先这些文件谁都不认领，`readlink` 落到打开文件自己的 `anon_inode:[fd-3]`，而原生给出路径（`/etc/hosts`、`/proc/version`、`/proc/PID/status`、`/sys/devices/system/cpu/online`）；经 `/proc/self/fd` 找文件路径的程序（Wine 解析路径时就这样做）因此找不到文件。进程目录里不是一次生成的文本的文件也一样：`oom_score_adj`（`OomFile.path`）、`uid_map`、`gid_map`、`setgroups`（`kernel_proc_userns_name`、`kernel_proc_userns_describe`）和 `fdinfo/N`（`ProcFdInfo` 的 pid、tid、fd，经线程目录打开的带上 `task/TID`）由 `procfs_describe_file` 按打开时的进程命名，`/proc/self/oom_score_adj` 是 `/proc/PID/oom_score_adj`；原先它们是 `anon_inode:[fd-3]`。测试：`tests/linux/fd_paths.c`（check L，`fd_paths-native`、`shadow-fd_paths`、`shadow-fd_paths-window`、`shadow-fd_paths-alpine`），自己的和 fork 出的子进程经 `/proc/PARENT/fd` 看的都与 Linux 给的名字相同（`/proc/self/...` 按 pid，线程目录里的 `status` 和 `fdinfo/0` 也测）；worker 下只有原生跳过的路径（`--skippable`）可以打不开，别的打不开算失败。没做的：经 `SCM_RIGHTS`、exec 的交接或快照恢复在另一个进程里重做的 blob（`kernel_generated_adopt`）不带路径，仍是 `anon_inode:[fd-3]`，恢复的 `fdinfo` 不记得是经线程目录打开的。`/proc/net/*` 和 `/sys/class/net/IF/*` 按打开它们的路径命名（`/proc/net/dev`、`/sys/class/net/lo/address`），Linux 给的是 `/proc/PID/net/dev` 和 `/sys/devices/virtual/net/lo/address`：Linux 的 `/proc/net` 是指向 `self/net` 的符号链接，`/sys/class/net/IF` 是指向 `/sys/devices/...` 的符号链接，这里两者都是目录，而 `/proc/PID/net` 和 `/sys/devices/virtual/net` 不存在，按 Linux 的名字命名就会给出 guest 里打不开的路径；要先把这两处的布局改成 Linux 的（目录在 `/proc/PID/net`、`/sys/devices/...`，原处是符号链接），名字随之就对了。命名空间的句柄（`/proc/PID/ns/*` 打开的）照旧。

**7.1 已完成（macOS 除外）。** `core/scope.h` 定义 `KernelScope`；`KernelFileOps` 有 `scope` 和可选的 `after_fork`。`core/`、`host/posix/`、`windows/` 的每一张表都填了作用域。`kernel_files_after_fork`（`core/fs.h`）对每个打开文件描述各调用一次 `after_fork`，子进程里失败的描述被关闭；Linux worker 在 `fork_host` 的父子两侧调用，Windows x64 worker 在 `spawn_child` 成功之后和 `restore_fork` 收养描述符之后调用。`tests/core/test_scope.c` 从源代码里找出所有表（所以 Windows 的表在 Linux 上也受检查），豁免名单逐条写明理由，名单里多余的条目同样算失败。目前这两个宿主上没有对象需要 `after_fork`。

**7.2 的本地部分已完成。** `core/instance.h` 定义 `Instance`（每个函数带实例自身作参数，见 ARCHITECTURE.md）；`KernelProcess.instance`；`core/linux.c` 的 setpgid、getpgid、getpgrp、getsid、setsid 经 `task->process->instance`，进程没有实例时仍交给 worker 的操作（macOS）。`core/instance_local.c` 持有 `GuestJobs`、本地 socket 名字表和 pid 计数器；`core/job_control.c` 因此从 `[core-macos]` 移到 `[core]`。Windows x64 worker 用它：第一个进程有父进程时加入父进程的进程组和会话，没有时自己领导一个会话；fork 子进程以同样的方式建立自己的实例（单进程语义：不认识其他 worker 进程，对它们的操作是 ESRCH）。Linux worker 用 `host/posix/host_instance.c`，作业控制直接是宿主的。Windows ARM64 worker 还没有实例（仍是 ENOSYS）。本地名字表还没有调用方：Windows 没有路径名的 AF_UNIX socket。（后来：`Instance.local_bind` 和这张表已删除，AF_UNIX socket 及其名字是实例共享内存里的内核状态，见 14-unix-sockets.md。）

(Superseded by 7.5 for processes: the pid counter, `GuestJobs` and `host/posix/host_instance.c` are gone; every worker but macOS answers process ids from the instance's process table.)

**macOS 剩下的步骤**（另一个执行者正在把 macOS worker 迁到挂载表上，合并之后做）：

1. 文件全部经挂载表打开后，删除 `macos/darwin_guest.c` 里的 `darwin_vfs_describe_fd`、它的前置声明和 `vfs.proc.describe_host_fd = darwin_vfs_describe_fd;`；memfd 的 `/memfd:NAME (deleted)` 改由 memfd 对象的 `KernelFileOps.describe` 给出（不在任何挂载里，`describe_file` 不会认领它）。然后删除 `KernelProcFs.describe_host_fd`（`core/fs/kernfs.h`）和 `procfs_readlink` 里对它的调用。
2. 给 macOS 自己的 `KernelFileOps` 表填 `scope`，从 `tests/core/test_scope.c` 的 `skipped_directories` 删掉 `macos`。`darwin_fd_events_after_fork` 改为 epoll 对象的 `after_fork`，`darwin_guest.c` 的两处 fork 路径改为调用 `kernel_files_after_fork`。
3. 远程实现 `host/darwin/instance_remote.c`：`instance_job_call` → `Instance.job_control`（`GUEST_SETPGID` 等四个操作从 `darwin_guest.c` 的 `operation` 里删除，worker 设置 `KernelProcess.instance`）；`rootfs_request_socket` → `Instance.local_bind`；宿主 `kill` → 新增的 `Instance.signal_send`。
