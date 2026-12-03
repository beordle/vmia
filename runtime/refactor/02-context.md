# 阶段 2：显式的进程对象和线程对象

目的：把散落在各平台的全局变量收进两个 `core/` 定义的结构，让后续每一步"把语义收回 `core/`"时有地方放状态。本阶段**只搬数据，不改行为**。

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

    const struct HostHal *host;         // 宿主原语表
    void *host_data;                    // 平台私有的进程数据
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

    void *backend_data;                 // 执行后端私有的线程数据
} KernelTask;
```

设计说明：

- **cwd 不放进 `KernelProcess`。** macOS 的 cwd 是代理的目录句柄，目录被重命名后仍然有效；Windows 的 cwd 是字符串。两者统一要等阶段 4 定义了 `HostFs` 的目录句柄之后，本阶段让它留在平台私有数据里。
- **锁不放进 `KernelProcess`。** 两个平台的锁划分不同（一把对三把），统一锁模型不在本阶段范围内。
- **线程计数和 tid 分配**留在各执行后端，阶段 3d 收回线程创建时再处理。
- `DarwinThread` 的首个成员必须是 `AArch64ThreadState`（`fixed_native.c:51` 的注释），所以 `KernelTask` 作为 `DarwinThread` 的一个成员嵌入，不能放在最前面。

## 步骤

每个子步骤是一次不改行为的提交。

### 2.1 新增类型

- 新增 `core/task.h`，内容如上。
- `LinuxSigAction` 的定义从 `macos/darwin_guest.h:9` 移到 `core/task.h`，`darwin_guest.h` 改为包含它。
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

`host_pending_mask`、`host_pending_pid`、`memfd_seals` 留在原处，分别在阶段 3b 和阶段 4 处理。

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

`linux.c` 内部把 `memory` 换成 `&task->process->memory`，其余不变。`GuestHost` 这个参数保留到阶段 3、4 结束时删除。

调用点（阶段 1 之后只剩一部分）：

| 架构 | 位置 |
| --- | --- |
| aarch64 | `macos/fixed_native.c:1280`、`1330`、`1388`、`1432`、`1468`；`windows/aarch64_worker.c:542` |
| x86-64 | `windows/worker.c:1494`（另一处 `1634` 在模式 (i) 里，已随阶段 1 归档） |

`GuestHost.operation` 的签名同步改为 `int64_t (*operation)(KernelTask *task, GuestOperation operation, const uint64_t args[6])`，三个平台的 `operation()` 加上这个参数。平台代码里取"当前线程"的地方逐步改用这个参数。

### 2.7 `core/` 里的全局变量

- `guest_comm_name`（`linux.c:698`）改为 `KernelTask.comm`，新线程从创建者复制。
- `next_wd`（`linux.c:1043`）移入 `KernelProcess`。
- SysV 附着表（`sysvipc.c:146-149`）留到阶段 5，它还牵涉宿主 `mmap`。

## 完成标准

- `darwin_guest.c` 文件作用域的可变变量只剩：`process`、`darwin`（平台私有）、宿主信号收件箱、memfd 封印表。
- macOS 上只有一份信号掩码。
- `core/linux.c` 里除跟踪掩码和 uid 缓存外没有可变的文件作用域变量。
- 交叉编译检查通过；两个平台的回归套件失败名单不变（2.3 的掩码修正可能让原先失败的 `ppoll`、`pselect` 相关用例通过，这是预期的）。
