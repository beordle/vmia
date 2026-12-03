# 阶段 2：上下文对象、锁的归属、syscall 描述表

目的：建立后面所有阶段共用的骨架。

1. 把散落在各平台的全局变量收进两个 `core/` 定义的结构，让后续每一步"把语义收回 `core/`"时有地方放状态（2.1 到 2.7）。
2. 把"哪个 syscall 加哪把锁"的决定权从 worker 收回 `core/`（2.8）。
3. 用一张与架构无关的 syscall 描述表取代两个大 `switch`，之后收回的每个 syscall 都落在这张表里（2.9、2.10）。

本阶段**只搬数据和改调用方式，不改行为**，唯一的例外在 2.3 里单独说明。

前置：阶段 1 完成。下文的行号是阶段 1 之前的，执行时按函数名和字段名定位。

## 现状：状态在哪里

### 进程级状态

| 状态 | macOS | Windows x64 | Windows ARM64 |
| --- | --- | --- | --- |
| guest 内存区域表 | `execution.memory`（`worker.c:117`），`task.memory` 指向它 | `worker.image.memory` | `win_engine` 的 `memory` |
| FD 表 | `task.files`（`darwin_guest.c:65`） | `worker.files` | `win_engine.files` |
| VFS | `static KernelVfs vfs`（`darwin_guest.c:85`） | `worker.vfs` | 未初始化 |
| socket 表 | `static GuestSockets sockets`（`darwin_guest.c:84`） | `sockets`（`worker.c:381`） | 无 |
| 进程级待决信号 | `static KernelSignalState sigstate`（`darwin_guest.c:81`） | `worker.sigstate` | `win_engine.sigstate` |
| 宿主信号收件箱 | `host_pending_mask`、`host_pending_pid`（`darwin_guest.c:82-83`） | 无 | 无 |
| 信号处置表 | `task.signals[65]`，下标是信号号 | `worker.sigactions[64][4]`，下标是信号号减一 | 无 |
| rlimit | `task.rlimits[16][2]` | 无（走 `linux.c:627` 的默认值） | 无 |
| capabilities | `task.cap_effective` 等三项 | 无 | 无 |
| umask | `task.file_mask` | 无 | 无 |
| cwd | `task.cwd`，是 rootfs 代理的目录句柄 | `worker.cwd`，是字符串 | 无 |
| brk | `task.brk` | `worker.image` 里 | `win_engine` 里 |
| memfd 封印表 | `memfd_seals`、`memfd_seal_cursor`（`darwin_guest.c:1240-1241`） | 无 | 无 |
| futex 表 | `guest_futex.c:5-6` | `worker.futex` | `win_engine` 里 |
| 线程计数、下一个 tid | 影子引擎的 `engine`（`fixed_native.c:99-119`） | `worker.live_threads`、`next_tid` | `win_engine.next_tid`、`threads` |
| 锁 | 一把 `process_lock`，`task.lock`、`engine.lock`、`events.lock` 都是它的别名 | `fd_lock`、`memory_lock`、`signal_lock` | 一把全局锁 |

### 线程级状态

| 状态 | macOS | Windows x64 | Windows ARM64 |
| --- | --- | --- | --- |
| 信号掩码 | **两份**：线程局部的 `signal_mask`（`darwin_guest.c:80`）和 `DarwinThread.signal_mask`（`fixed_native.c:55`），后者在 907、925、961、970、979、1256、1389、1420 行手工同步 | `WindowsThread.signal_mask` | 无 |
| 线程级待决信号 | `DarwinThread.thread_pending`、`thread_pending_info[64]`、`rt_queue[256]`、`rt_count` | 无 | 无 |
| 备用信号栈 | `DarwinThread.altstack` | 无 | 无 |
| `sigsuspend` 保存的掩码 | `DarwinThread.has_saved_sigmask`、`saved_sigmask` | 无 | 无 |
| robust list | `DarwinThread.robust_list_head` | 无 | 无 |
| `clear_child_tid`、`set_child_tid` | `DarwinThread.clear_tid`、`set_tid` | `WindowsThread.clear_tid`、`set_tid` | `WinThread` 里只有部分（待确认） |
| tid | `DarwinThread.tid` | `WindowsThread.tid` | `WinThread` 里 |
| SROP 防伪 cookie | `signal_frame.c:10` 的线程局部变量 | 无 | 无 |

### `core/` 里应当属于进程或线程的全局变量

| 变量 | 位置 | 应属于 |
| --- | --- | --- |
| `guest_comm_name` | `linux.c:698` | 线程（`prctl(PR_SET_NAME)` 是按线程的） |
| `next_wd` | `linux.c:1043` | 每个 inotify 实例；目前是桩实现，放进程即可 |
| SysV 共享内存附着表 | `sysvipc.c:146-149` | 进程 |
| 跟踪掩码 | `linux.c:19-20` | 真正的全局，不动 |
| 有效 uid 缓存 | `linux.c:981` | 真正的全局，不动 |

## 目标结构

新增 `core/task.h`：

```c
typedef struct { uint64_t handler, flags, restorer, mask; } LinuxSigAction;  // 从 macos/darwin_guest.h:9 移来

enum { KERNEL_RT_QUEUE_CAP = 256, KERNEL_RLIMIT_COUNT = 16 };

typedef struct KernelProcess {
    GuestMachine machine;
    GuestMemory memory;
    GuestFdTable files;
    KernelVfs vfs;
    GuestSockets sockets;

    KernelSignalState signals;          // 进程级待决信号
    LinuxSigAction actions[64];         // 下标是信号号减一

    uint64_t rlimits[KERNEL_RLIMIT_COUNT][2];
    uint64_t cap_effective, cap_permitted, cap_inheritable;
    uint32_t umask;
    uint64_t brk;

    KernelLocks locks;                  // 2.8 加入
    const struct GuestAbi *abi;         // 2.10 加入
    const struct Engine *engine;        // 2.6 加入，前身是阶段 1.2 的 ExecHooks
    const struct Host *host;            // 宿主原语，见 ARCHITECTURE.md
    struct Instance *instance;          // 阶段 7 加入
    void *host_data;                    // 宿主私有的进程数据
} KernelProcess;

typedef struct KernelTask {
    KernelProcess *process;
    int32_t tid;

    uint64_t signal_mask;
    int has_saved_sigmask;
    uint64_t saved_sigmask;
    _Atomic uint64_t pending;           // 线程级待决信号位图
    LinuxSignalfdSiginfo pending_info[64];
    LinuxSignalfdSiginfo rt_queue[KERNEL_RT_QUEUE_CAP];
    unsigned rt_count;
    LinuxStackT altstack;

    uint64_t clear_child_tid;
    uint64_t set_child_tid;
    uint64_t robust_list;
    char comm[16];

    struct GuestContext *regs;          // 当前 syscall 的寄存器视图，只在 kernel_syscall 调用期间有效（2.10 加入）
    void *engine_data;                  // 引擎私有的线程数据
} KernelTask;
```

设计说明：

- **cwd 不放进 `KernelProcess`。** macOS 的 cwd 是代理的目录句柄，目录被重命名后仍然有效；Windows 的 cwd 是字符串。两者统一要等阶段 3c 定义了挂载表和 `KernelFsNode` 之后，本阶段让它留在平台私有数据里。
- **锁放进 `KernelProcess`，由 `core/` 决定何时加锁。** 两个平台的锁粒度不同（一把对三把），这个差异保留为一个配置，见 2.8。
- **线程计数和 tid 分配**留在各执行后端，阶段 4d 收回线程创建时再处理。
- `DarwinThread` 的首个成员必须是 `AArch64ThreadState`（`fixed_native.c:51` 的注释），所以 `KernelTask` 作为 `DarwinThread` 的一个成员嵌入，不能放在最前面。

**进展。** 2.1 和 2.6 已完成：`core/task.h` 定义 `KernelProcess` 和 `KernelTask`，`linux_*_syscall` 和 `GuestHost.operation` 收 `KernelTask *`，各 worker 在自己的线程对象里内嵌 `KernelTask`。与上面的目标结构不同的两点：`KernelProcess.memory` 是指针，映射归宿主的地址空间对象所有（`linux/memory.h` 等），它同时改映射和区域表；成员随用到它们的 syscall 收回时加入，不预先放空字段。2.3 的掩码合并随 4b 完成。

## 步骤

每个子步骤是一次不改行为的提交。2.1 到 2.7 建立上下文对象；2.8 到 2.10 建立后面所有阶段都要用到的三样东西：锁的归属、syscall 描述表、guest ABI 表。

### 2.1 新增类型

- 新增 `core/task.h`，内容如上。
- `LinuxSigAction` 的定义从 `macos/darwin_guest.h:9` 移到 `core/task.h`，`darwin_guest.h` 改为包含它。
- 新增 `core/host.h`，定义 [ARCHITECTURE.md](ARCHITECTURE.md) 里的 `Host` 和它的各张子表。子表此时大多是空结构，成员在用到它们的阶段加入。现有 `core/host_hal.h` 的 5 个函数分别移入 `HostClock`（`sample_clock`、`get_random`、`nanosleep_ns`、`yield_thread`）和 `HostProc`（`host_pid`），`host_hal.h` 删除，`windows/win_hal.c:74-80` 的表改成新的形式。macOS 一侧新增一份 `Host` 表，先只填这 5 个函数（取自 `darwin_guest.c` 里对应的现有代码）。
- 这一步不使用新类型，只确保三个目标都能编译。

### 2.2 macOS：进程级状态

在 `darwin_guest.c` 里定义 `static KernelProcess process;`，逐项替换：

| 原来 | 替换为 |
| --- | --- |
| `task.files` | `process.files` |
| `vfs` | `process.vfs` |
| `sockets` | `process.sockets` |
| `sigstate` | `process.signals` |
| `task.signals[n]` | `process.actions[n - 1]`。**下标从"信号号"变成"信号号减一"**，逐个调用点核对：`guest_sigaction`（1708）、`darwin_guest_get_sigaction`、`darwin_guest_reset_sigaction`、`darwin_guest_next_signal`（1767-1788）、`darwin_guest_on_exec`（272-281） |
| `task.rlimits` | `process.rlimits` |
| `task.cap_*` | `process.cap_*` |
| `task.file_mask` | `process.umask` |
| `task.brk` | `process.brk` |
| `task.memory`（指针） | `&process.memory`。`execution.memory`（`worker.c`）改为引用同一个对象：`darwin_guest_init` 不再接收 `GuestMemory *`，改为提供 `KernelProcess *darwin_guest_process(void)` |

`task` 结构里剩下 `rootfs`、`in_instance`、`cwd`、`executable`、`image_base`、`image_size`、`exec`、`lock`、`initial_pid`，改名为 `darwin`，表示平台私有数据，`process.host_data` 指向它。

`host_pending_mask`、`host_pending_pid`、`memfd_seals` 留在原处，分别在阶段 4b 和阶段 3d 处理。

### 2.3 macOS：线程级状态

- `DarwinThread`（`fixed_native.c:50-70`）加入成员 `KernelTask task;`，并把 `signal_mask`、`thread_pending`、`thread_pending_info`、`rt_queue`、`rt_count`、`altstack`、`has_saved_sigmask`、`saved_sigmask`、`robust_list_head`、`set_tid`、`clear_tid`、`tid` 改为访问 `task` 里的对应字段。
- **消除信号掩码的第二份拷贝。** 删除 `darwin_guest.c:80` 的线程局部 `signal_mask`。`guest_sigmask`（1718）、`darwin_guest_signal_mask`、`darwin_guest_inherit_signal_mask`、`exchange_signal_mask`（2763）改为读写当前线程的 `KernelTask.signal_mask`。`fixed_native.c` 里 8 处手工同步随之删除。
  - 需要一个"取当前线程的 `KernelTask`"的手段。`fixed_native.c:121` 已有线程局部的 `current_thread`，在 `fixed_native.h` 暴露 `KernelTask *fixed_native_current_task(void)`。
  - 这是本阶段唯一有行为差异的地方：`exchange_signal_mask` 原来只换线程局部那一份，`DarwinThread` 的那一份不变。合并后 `ppoll`、`pselect`、`epoll_pwait` 期间的临时掩码对信号投递真正生效。单独提交，并在提交说明里写明这是修正。

### 2.4 Windows x64

- `worker`（`windows/worker.c:111-132`）加入 `KernelProcess process;`，把 `files`、`vfs`、`sigstate`、`sigactions`、`image.memory` 和 brk 迁入。`sigactions[64][4]` 是四个 `uint64_t` 的原始拷贝，改为 `LinuxSigAction`，字段顺序一致（`handler, flags, restorer, mask`），下标本来就是信号号减一。
- `WindowsThread`（82-96）加入 `KernelTask task;`，迁入 `signal_mask`、`tid`。`clear_tid` 和 `set_tid` 现在是宿主指针（`uint32_t *`），`KernelTask` 里是 guest 地址，迁入时改为保存 guest 地址，使用处再转换。

### 2.5 Windows ARM64

`win_engine`（`aarch64_worker.c:68-91`）和 `WinThread`（38-45）做同样的迁移。这个 worker 覆盖的功能最少，可以最先做，用来验证类型设计。

### 2.6 改 syscall 入口的签名

现在（`core/guest.h:135-138`）：

```c
GuestSyscallResult linux_aarch64_syscall(const GuestMemory *memory, const GuestHost *host, const GuestSyscall *call);
GuestSyscallResult linux_x86_64_syscall(const GuestMemory *memory, const GuestHost *host, const GuestSyscall *call);
```

改为：

```c
GuestSyscallResult linux_aarch64_syscall(KernelTask *task, const GuestHost *host, const GuestSyscall *call);
GuestSyscallResult linux_x86_64_syscall(KernelTask *task, const GuestHost *host, const GuestSyscall *call);
```

`linux.c` 内部把 `memory` 换成 `&task->process->memory`，其余不变。`GuestHost` 这个参数保留到阶段 3 收尾时删除。

调用点：

| 架构 | 位置 |
| --- | --- |
| aarch64 | `macos/worker.c:570`（native）；`macos/fixed_native.c:1280`、`1330`、`1388`、`1432`、`1468`（shadow）；`windows/aarch64_worker.c:542` |
| x86-64 | `windows/worker.c:1494`（shadow）、`1634`（native，模式 (i)） |

同一步里，阶段 1.2 的 `ExecHooks` 改为 `Engine`：去掉全局的 `exec_hooks_set` 和 `exec_hooks`，改为 `process->engine`，各函数加上 `KernelTask *`（`block_enter`、`block_leave`、`thread_signal_pending`）或 `KernelProcess *`（`invalidate`）参数。`main` 和 `fixed_native_run` 里的 `exec_hooks_set` 改为给 `process->engine` 赋值，"后端激活时注册"的规则不变。

`GuestHost.operation` 的签名同步改为 `int64_t (*operation)(KernelTask *task, GuestOperation operation, const uint64_t args[6])`，三个平台的 `operation()` 加上这个参数。平台代码里取"当前线程"的地方逐步改用这个参数。

### 2.7 `core/` 里的全局变量

- `guest_comm_name`（`linux.c:698`）改为 `KernelTask.comm`，新线程从创建者复制。
- `next_wd`（`linux.c:1043`）移入 `KernelProcess`。
- SysV 附着表（`sysvipc.c:146-149`）留到阶段 6，它还牵涉宿主 `mmap`。

### 2.8 锁的归属

**现状。** 加什么锁是由 worker 按 syscall 号决定的：

| 平台 | 锁 | 谁决定加哪一把 |
| --- | --- | --- |
| macOS | 一把进程锁（`darwin_guest.c:74` 的 `task.lock`，由 `worker.c` 创建后传入，`darwin_guest.c:205-211`），带公平让出 | 引擎在调用 syscall 入口之前加锁；阻塞之前经 `host_block` 释放 |
| Windows x64 | `fd_lock`、`memory_lock`、`signal_lock` | `windows/worker.c:1454-1468` 的 `fd_syscall()` 是一张写死的 syscall 号列表；`1487-1492` 另有一张"会修改内存映射"的号码列表 |
| Windows ARM64 | `lock` 和 `fd_lock`（`aarch64_worker.c:72-73`） | 待确认具体规则 |

"哪个 syscall 需要哪把锁"是 Linux 语义的一部分，却写在平台代码的号码列表里。每增加一个 syscall，都要记得去改这些列表，改漏了不会有任何编译错误。

**做什么。**

1. `core/task.h` 增加：

```c
typedef enum {
    KSYS_LOCK_NONE,       // 不需要进程级的锁（getpid、clock_gettime）
    KSYS_LOCK_MM_READ,    // 读 guest 内存，地址空间布局不能变
    KSYS_LOCK_MM_WRITE,   // 修改地址空间布局（mmap、munmap、mprotect、brk、execve）
    KSYS_LOCK_FD,         // 修改 FD 表（open、close、dup、pipe）
    KSYS_LOCK_SIGNAL,     // 修改信号处置或待决队列
    KSYS_LOCK_ALL,        // 需要独占整个进程（fork、execve、exit_group）
} KernelLockClass;

typedef struct KernelLocks {
    int coarse;                 // 为真时所有类别映射到 big
    KernelMutex big;
    KernelRwLock mm;            // 需要在 host_sync.h 增加读写锁
    KernelMutex fd, signal;
} KernelLocks;

void kernel_lock_acquire(KernelTask *task, KernelLockClass cls);
void kernel_lock_release(KernelTask *task, KernelLockClass cls);
// 处理函数在可能长时间阻塞之前和之后调用。前者释放 dispatcher 加的锁并通知引擎，后者重新加锁。
void kernel_block_begin(KernelTask *task);
void kernel_block_end(KernelTask *task);
```

2. 把 Windows x64 的两张号码列表原样转成"syscall 号到锁类别"的表，放在 `core/`。这张表在 2.9 并入描述表。
3. 三个 worker 的 syscall 入口改为调用 `kernel_lock_acquire(task, cls)` 和 `kernel_lock_release`，不再自己判断。macOS 设置 `coarse = 1`，行为与现在完全相同。Windows x64 设置 `coarse = 0`。
4. 现有的 `guest_code_host_block`、`host_unblock`（阶段 1.2 之后是 `ExecHooks.host_block`）的调用点改为 `kernel_block_begin`、`kernel_block_end`，后者内部再调用 `engine->block_enter`、`block_leave`。
5. 锁的层级沿用 `core/waiter.h:23-34` 的 Level 1 到 Level 8。`KernelLocks` 里各把锁在这个层级里的位置写进 `waiter.h` 的同一段注释。

**不改行为。** 每个平台加锁的时机和粒度与原来一致。macOS 的公平让出逻辑（待确认具体位置）移入 `kernel_lock_acquire` 的粗粒度分支。

**完成标准。** `windows/worker.c` 里没有 `fd_syscall` 和按 syscall 号判断内存写入的代码；`macos/` 里没有直接对进程锁的 `pthread_mutex_lock`；三个 worker 的 syscall 入口对锁的处理是同样的两行。

### 2.9 syscall 描述表

**现状。** `core/linux.c` 里是两个巨大的 `switch`，aarch64 和 x86-64 各一个，一共 563 个 `case`。同一个 syscall 在两个架构上号码不同，所以每个处理逻辑都要在两处各接一次，x86-64 一侧漏接了不少（见缺陷清单的"两个架构的分发表不对齐"）。

**做什么。**

1. 新增 `core/syscall_table.h` 和 `core/syscall_table.c`，定义 ARCHITECTURE.md 里的 `KernelSyscallDesc`，以及一个与架构无关的枚举 `KernelSyscallId`（`KSYS_read`、`KSYS_openat` 等）和以它为下标的表 `kernel_syscalls[]`。
2. 新增 `abi/aarch64/syscall_numbers.c` 和 `abi/x86_64/syscall_numbers.c`：各是一张"Linux syscall 号到 `KernelSyscallId`"的数组。x86-64 特有的旧式调用（`open`、`stat`、`fork`、`pipe`、`dup2` 等）映射到专门的 `KSYS_legacy_*` 表项，这些表项的处理函数只做参数改写，再调用对应的新式处理函数。
3. 新的分发器 `kernel_syscall_dispatch`：查号表，取表项，`handler` 非空就按表项的 `lock` 加锁、调用、解锁；`handler` 为空就落回现有的 `switch`。
4. **本阶段只迁移已经完全在 `core/` 里实现、不经 `host->operation` 的 syscall**（563 个 `case` 里约 356 个中的简单部分，例如 `getuid` 一族、`uname`、`sched_yield`、futex、epoll、eventfd）。其余的在阶段 3 和阶段 4 收回语义时迁入：之后每个 `sys_*` 函数的落点都是这张表，不再往 `switch` 里加东西。
5. 2.8 的锁类别表并入 `KernelSyscallDesc.lock`。`fixed_native.c:1526-1533` 的可重启 syscall 列表并入 `flags` 的 `KSYS_RESTARTABLE`。`ELFRUN_TRACE` 的名字表改为读 `name`。
6. 新增 `tools/syscall_coverage.py`：读 Linux 的 `unistd.h` 号表（两个架构各一份，放在 `tools/data/`），对照两张号表和描述表，输出每个架构"已实现、返回 `ENOSYS`、未登记"三类的清单。CI 里运行它并把输出存档，不作为失败条件。

**进度的度量。** 从这一步起，重构的进度是一个可以数的数：描述表里 `handler` 非空的表项数，和 `switch` 里剩余的 `case` 数。阶段 4 结束时后者为零，`switch` 删除。

**完成标准。**

- 两个架构共用同一张描述表；一个 syscall 迁入描述表后，两个架构同时可用。
- `tests/core/test_syscall_table.c`：每个表项的 `name` 唯一；两张号表里没有指向空表项的映射。
- 标了 `KSYS_MAY_BLOCK` 的处理函数在阻塞之前必须调用 `kernel_block_begin`。调试构建里由分发器检查：处理函数持有分发器加的锁超过一个阈值时间就报告。
- 回归套件的失败名单不变。

### 2.10 guest ABI 表

**现状。** guest 架构的差异散落在三个地方：`core/linux.c` 的两个入口函数各自从 `GuestSyscall` 里取参数；`stat` 的布局由平台决定而不是由 guest 架构决定（`darwin_guest.c` 的 `emit_stat`，`windows/worker.c` 的 `fill_kernel_stat_*`）；`open` 标志的数值差异由 `linux.c` 里的条件判断处理。

**做什么。** 新增 `abi/guest_abi.h`，定义 ARCHITECTURE.md 里的 `GuestAbi` 和 `GuestContext`。本阶段只填三组成员，其余成员在用到它们的阶段加入：

| 成员 | 本阶段 | 加入的阶段 |
| --- | --- | --- |
| `syscall_index`、`syscall_args`、`syscall_return` | 是 | |
| `open_flags_to_kernel`、`open_flags_from_kernel` | 是，取自 `linux.c` 里现有的转换 | |
| `encode_stat`、`encode_statfs` | | 3b |
| `signal_frame_push`、`signal_frame_pop`、`syscall_restart` | | 4b |
| `clone_args` | | 4d |

`linux_aarch64_syscall` 和 `linux_x86_64_syscall` 合并成 `kernel_syscall(KernelTask *task, GuestContext *regs)`，内部经 `task->process->abi`。三个 worker 的调用点改为先把自己的寄存器保存区转换成 `GuestContext`。

**`GuestContext` 的开销。** syscall 是热路径，不能每次都复制全部寄存器（包括向量寄存器）。`GuestContext` 分成两部分：通用寄存器、PC、SP、标志是一个定长结构，引擎的线程状态里直接内嵌它，所以"转换"是取一个指针；浮点和向量寄存器经两个函数按需读写，只有信号帧和 `ptrace` 类操作会用到。

**完成标准。** `core/` 里没有 `machine == GUEST_MACHINE_X86_64` 这类判断（剩余的在阶段 3、4 随对应语义一起消除，本阶段结束时用 `grep` 记录剩余数量）；回归套件的失败名单不变；按 `PERFORMANCE_HANDOFF.md` 复测 syscall 密集的指标，没有下降。

## 完成标准

- `darwin_guest.c` 文件作用域的可变变量只剩：`process`、`darwin`（平台私有）、宿主信号收件箱、memfd 封印表。
- macOS 上只有一份信号掩码。
- `core/linux.c` 里除跟踪掩码和 uid 缓存外没有可变的文件作用域变量。
- 加什么锁由 `core/` 的描述表决定，worker 里没有 syscall 号列表。
- 两个架构共用一张 syscall 描述表和一个入口 `kernel_syscall`。
- 交叉编译检查和单元测试通过；两个平台的回归套件失败名单不变（2.3 的掩码修正可能让原先失败的 `ppoll`、`pselect` 相关用例通过，这是预期的）。
