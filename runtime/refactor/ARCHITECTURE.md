# 目标架构

本文定义重构完成后的结构，是各阶段细则里所有接口的唯一出处。细则只说明"怎么从现状走到这里"，不重新定义接口。

还没做完的、会改变目录或核心数据结构的建模改动，汇总在 [23-roadmap.md](23-roadmap.md)（总览）、[24-core-layout.md](24-core-layout.md)（目录）、[25-data-model.md](25-data-model.md)（数据结构）。

## 一句话

运行时由五层组成，每层只依赖它下面的层，**每一个扩展方向只需要改一层**。

```mermaid
flowchart TB
    W["worker<br/>进程入口：装配各层，启动第一个线程"]
    K["kernel<br/>Linux 语义：对象、syscall 处理函数、挂载表"]
    A["abi<br/>guest 架构相关：syscall 号表、结构体编码、信号帧"]
    E["engine<br/>执行 guest 指令：翻译缓存、分发、失效"]
    H["host<br/>宿主原语：内存、线程、文件、网络、时钟、同步"]
    W --> K
    W --> E
    K --> A
    K --> H
    E --> A
    E --> H
```

| 层 | 目录 | 知道什么 | 不知道什么 |
| --- | --- | --- | --- |
| kernel | `core/` | Linux 的对象模型和语义 | guest 是什么架构，宿主是什么系统，指令怎么执行 |
| abi | `abi/aarch64/`、`abi/x86_64/` | 某个 guest 架构的 Linux ABI：syscall 号、参数寄存器、结构体布局、信号帧布局 | 宿主，执行方式 |
| engine | `engine/`、`arch/` | 怎么把 guest 指令跑起来，guest 寄存器存在哪里 | Linux 语义，宿主是什么系统 |
| host | `host/darwin/`、`host/win32/`、`host/linux/`、`host/posix/` | 一个宿主系统的原语 | Linux 的任何常量和结构体 |
| worker | `worker/` | 怎么把上面四层装起来 | 具体语义 |

## Apple Silicon 的两条执行路径

```mermaid
flowchart LR
    ARM["Linux arm64 ELF"] --> Native["Darwin arm64 worker"]
    Native --> AEngine["AArch64 shadow engine"]
    Launch["arm64 启动器：实例的监督进程"] -->|实例的进程| Rosetta["Rosetta 中的 Darwin x86_64 worker"]
    Launch -->|实例的进程| Native
    X86["Linux amd64 ELF：实例根目录里的文件"] --> Rosetta
    Rosetta --> XEngine["x86-64 shadow engine"]
    AEngine --> Core["core：Linux syscall 语义"]
    XEngine --> Core
```

`darwin-x86_64` 是宿主平台，使用同一套 x86-64 Linux ABI 和 shadow engine，内核层和 arm64 worker 共用 `host/darwin/darwin_guest.c`（`DarwinGuestEngine` 是各自引擎的部分）。两个 worker 的每个进程都是实例的进程，由同一个启动器监督，文件经启动器的根目录。Rosetta 翻译的是整个 x86-64 Mach-O worker。两条路径可以在同一台 Mac 上测。[构建和验证](../README.md#native-macos-x86-64-worker)

## 扩展方向和它们落在哪一层

这张表是衡量设计是否到位的标准。任何一项如果需要改两层以上，说明接口划错了。

| 要增加的东西 | 只改哪一层 | 需要实现什么 |
| --- | --- | --- |
| 新的宿主系统（例如 Linux 宿主） | host | `Host` 接口族的一份实现 |
| 新的 guest 架构（例如 32 位 ARM，供 Android 使用） | abi，外加 arch 里的翻译器 | 一张 syscall 号表、一组结构体编码、一个信号帧编码 |
| 新的执行方式（例如跨架构翻译，或在 Linux 宿主上直接原生执行） | engine | `Engine` 接口的一份实现 |
| 新的文件系统（例如 overlay、Android 的 binderfs） | kernel | `KernelFsOps` 的一份实现，挂到挂载表 |
| 新的设备（例如 `/dev/binder`、`/dev/ashmem`、GPU） | kernel | 一张 `KernelFileOps`，注册到设备表 |
| 新的 syscall | kernel | 一个处理函数，在描述表里加一行；每个架构的号表各加一项 |
| 跨进程共享的新内核对象 | kernel 加实例服务 | 对象声明为实例级，经 `Instance` 接口访问 |

**Android 用户态作为 guest 的验收顺序。** 每一步只依赖前面的：Bionic 的动态 ELF；Binder 的客户端和服务端两个进程；Binder 对象、句柄和 FD 的传递；`init` 和系统服务；Zygote 的 fork（依赖各宿主的 fork，Windows 上见 [20-speculative-fork.md](20-speculative-fork.md)）；ART（guest 的 JIT，覆盖双映射和失效）；窗口、输入、合成和缓冲区交换。只带 ARM64 原生库的 APK 在 x86-64 宿主上要跨架构翻译。

**图形分两层。** 先用软件渲染或帧缓冲打通窗口、输入、帧同步和呈现；要加速时，把图形命令流和资源句柄交给宿主一侧的渲染服务（Metal、Direct3D、Vulkan）。GPU 句柄和文件、网络守同一套实例和权限的边界。加速时在图形 API 这一层切开：guest 只序列化调用，宿主翻译执行；对象号由 guest 自己选，创建对象不用往返；着色器按内容摘要缓存；缓冲区零拷贝。这样与宿主 GPU 的型号无关；直接转交 GPU 自己的命令流则要求宿主 GPU 和 guest 驱动配套，不采用。性能按帧时间、复制次数、同步等待和资源上传来量。

## 所有权和作用域

每一份内核状态都必须明确属于下面四个作用域之一。作用域决定它的生命周期、谁能访问、放在哪个对象里。

| 作用域 | 对象 | 生命周期 | 包含 |
| --- | --- | --- | --- |
| 线程 | `KernelTask` | 一个 guest 线程 | 信号掩码、备用栈、线程级待决信号、tid、`clear_child_tid`、robust list、线程名 |
| 进程 | `KernelProcess` | 一个 guest 进程 | 地址空间、FD 表、挂载表视图、cwd、umask、信号处置表、进程级待决信号、rlimit、capabilities、futex 表 |
| 打开文件描述 | `GuestFileDescription` | 引用计数 | 偏移、状态标志、后端对象 |
| 实例 | `Instance` 接口背后的服务 | 一个容器实例 | pid 分配、进程组和会话、Unix 域 socket 名字空间、SysV IPC、需要跨进程共享的文件内容 |

**实例级作用域的规则。** 一个 guest 进程对应一个宿主进程，所以进程内的内存对象在 `fork` 之后是两份互不相通的拷贝。凡是 Linux 语义要求父子进程或无关进程看到同一份状态的对象，都属于实例级，必须满足下面两条之一：

1. 由宿主可跨进程共享的资源承载（宿主管道、宿主文件、共享内存），或者
2. 由实例服务持有，进程经 `Instance` 接口访问。

今天已经存在的实例服务：macOS 的 supervisor（`macos/instance.c` 加 `core/job_control.c`）提供进程组和会话；rootfs 代理提供文件访问。Unix 域 socket 的名字空间已在实例共享内存里（14-unix-sockets.md），每个宿主相同。

这条规则直接决定了几个设计：

- macOS 的管道必须是宿主管道。Windows 的 `core/pipe.c` 内存管道只有在不支持 `fork` 时才正确。
- `core/vfs.c` 的内存 tmpfs 只有在不支持 `fork` 时才正确，所以 macOS 没有启用它，`/tmp` 走宿主挂载。
- 将来 Windows 支持 `fork`、或者支持 Android 的 binder，都不需要改 kernel 层的对象模型，只需要让对应对象的后端换成实例级的实现。

**fork 只带走调用线程。** 进程内存整份拷进子进程，线程只有调用 `fork` 的那一个。所以只有某个线程自己知道的东西——它栈帧上指着的堆块、它挂在队列上的等待者、它每线程的宿主资源——在子进程里没有主人。规则是：这类状态必须挂在一个子进程里仍有主人的地方。

- 系统调用持有、可能跨睡眠的内存归任务（`core/task/call_memory.h`：`kernel_call_alloc` 等），没跟过来的线程的任务由 worker 的 `kernel_task_release` 收走。读写和 socket 收发经过的中转缓冲是任务自己的一块（`kernel_transfer_take`/`kernel_transfer_give`，最多 `KERNEL_TRANSFER_KEPT`），在线程的调用之间复用：每次调用取还新块的代价取决于 C 库的分配器，musl 的会把这么大的块当场还给宿主，每次调用多一对 `munmap`/`mmap`。
- 进程内对象的等待队列由对象的 `after_fork` 在子进程里清空（`kernel_wq_forked`）；`tests/core/test_scope.c` 要求有 `wait_queue` 的进程级表都有它。
- 宿主侧每线程的资源由拥有它的模块登记，在 `pthread_atfork` 的子进程处理里放下（`host/posix/poll_wait.c` 的唤醒管道）。

`tests/linux/fork_blocked.c` 让每种阻塞调用各占一个线程再 fork，check K 看子进程结束时是否有无主的块。

## 接口

下面的签名是目标形态。类型名在各阶段第一次引入时创建，之后只增不改。

### kernel 向外暴露的入口

```c
// 唯一的 syscall 入口。engine 在 guest 执行 syscall 指令时调用。
// regs 是 engine 提供的 guest 寄存器视图，abi 层用它取参数和写返回值。
void kernel_syscall(KernelTask *task, GuestContext *regs);

// engine 在安全点调用：如果有可投递的信号，kernel 负责选信号、算掩码，
// 再经 abi 层在 guest 栈上构造信号帧并改写 regs。返回是否投递了信号。
int kernel_signal_deliver(KernelTask *task, GuestContext *regs);

// guest 访问内存出错时 engine 调用。kernel 按地址空间判断是 SIGSEGV 还是 SIGBUS 并排入。
void kernel_fault(KernelTask *task, GuestContext *regs, uint64_t address, int access);
```

kernel 不再有按架构区分的入口函数。架构差异全部在 `task->process->abi` 指向的表里。

### abi

```c
typedef struct GuestAbi {
    GuestMachine machine;
    size_t page_size; // guest 页大小（AT_PAGESZ）：x86-64 4K，aarch64 16K，与宿主无关（04-kernel.md 4e）
    // syscall 号到描述表下标的映射。
    const uint16_t *syscall_index;
    size_t syscall_count;
    // 从寄存器取 syscall 号和六个参数，写返回值。
    void (*syscall_args)(const GuestContext *regs, uint64_t *number, uint64_t args[6]);
    void (*syscall_return)(GuestContext *regs, int64_t value);
    void (*syscall_restart)(GuestContext *regs, uint64_t number); // 把 PC 退回 syscall 指令
    GuestRestart (*restart_kind)(uint64_t number);            // 被信号打断后：不重启、无处理函数时重启、按 SA_RESTART
    // 结构体编码。入参是 kernel 的规范类型，出参是这个架构的字节布局。
    size_t (*encode_stat)(const KernelStat *in, void *out);
    size_t (*encode_statfs)(const KernelStatfs *in, void *out);
    uint64_t (*open_flags_to_kernel)(uint64_t raw);
    uint64_t (*open_flags_from_kernel)(uint64_t kflags);
    // 信号帧：在 guest 栈上写入并改写 regs；rt_sigreturn 时读回。
    int (*signal_frame_push)(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery);
    int (*signal_frame_pop)(const GuestMemory *memory, GuestContext *regs, uint64_t *mask, LinuxStackT *altstack);
    // clone 的参数顺序在两个架构上不同。
    void (*clone_args)(const uint64_t args[6], KernelCloneArgs *out);
} GuestAbi;
```

`GuestContext` 是一个按架构定义的寄存器结构（通用寄存器、PC、SP、标志、浮点和向量寄存器、TLS 基址）。它由 abi 层定义，engine 负责在自己的线程状态和它之间转换。

已落地的部分在 `abi/guest_abi.h`（信号帧、syscall 的返回和重启，见 [04-kernel.md](04-kernel.md) 4b 的进展），x86-64 的实现在 `abi/x86_64/`。guest 看到的 CPU（具名基线、CPUID 和 ID 寄存器的视图、auxv 的 AT_HWCAP、快照的记录和检查）在 `abi/cpu_model.h`，见 [05-engine.md](05-engine.md)"guest 的 CPU 模型"；信号帧的布局和 `AT_MINSIGSTKSZ` 由同一个模型导出（`abi/signal_layout.h`）。

### syscall 描述表

所有 syscall 处理函数登记在一张与架构无关的表里：

```c
// 需要读写寄存器的少数处理函数（clone、execve、rt_sigreturn）用 task->regs。
typedef int64_t (*KernelSyscallFn)(KernelTask *task, const uint64_t args[6]);

typedef struct KernelSyscallDesc {
    const char *name;
    KernelSyscallFn handler;
    uint8_t lock;          // KSYS_LOCK_NONE / MM_READ / MM_WRITE / FD / ...
    uint8_t trace;         // TRACE_CAT_*
    uint8_t flags;         // KSYS_RESTARTABLE | KSYS_MAY_BLOCK | KSYS_NORETURN
} KernelSyscallDesc;
```

这张表同时是：分发的依据、加锁策略的依据、`SA_RESTART` 的依据、跟踪输出的名字来源、"哪些 syscall 还没实现"的清单。

### host

宿主原语按领域分成几张表，统一挂在一个 `Host` 结构上。host 层的任何函数都不出现 Linux 常量；错误以 kernel 定义的规范错误码返回。

```c
typedef struct Host {
    const HostClock *clock;     // 时钟、休眠、随机数
    const HostMem *mem;         // 保留、提交、保护、文件映射、丢弃、释放、粒度；可执行内存的分配和写入开关
    const HostThread *thread;   // 创建、退出、打断（让线程回到安全点）、故障上报、取 CPU 时间
    const HostProc *proc;       // 能否 fork、fork、等待子进程、终止
    const HostNet *net;         // socket 原语
    const HostIpc *ipc;         // 管道、匿名文件、共享内存：fork 后或跨进程仍然共享的对象
    const HostEvents *events;   // 等待一组宿主对象就绪
} Host;
```

同步原语（互斥锁、条件变量、单调时钟）不走函数表，由每个宿主提供同名函数的实现，见 `core/host_sync.h`。原因是它们被内嵌在内核对象里，而且调用频率极高。同样以链接期函数给出的还有宿主的时钟取样（`host_clock_sample`，`core/task/clock.h`）、随机数（`host_random_bytes`）和让出处理器（`host_thread_yield`）：它们没有状态，每个宿主只有一种实现，guest 的时钟、睡眠、`getrandom`、`/dev/urandom`、`sched_yield` 和 x86-64 的 `RDRAND` 都由 core 在它们之上回答（04-kernel.md 4a）；有调度器的线程（M:1、M:N）的 `sched_yield` 不让出宿主线程，而是结束自己的时间片（36-scheduler.md 第 6 节）。

三类事情不在 `Host` 里：宿主文件访问是文件系统的一种，见下；引擎相关的事情（失效、寄存器、安全点）在 `Engine` 里；跨进程的事情（给别的进程发信号、进程组、名字空间）在 `Instance` 里。

每张子表的成员在各阶段细则里第一次用到时给出：`HostClock`、`HostThread`、`HostMem`、`HostProc` 在 [04-kernel.md](04-kernel.md)，引擎需要的可执行内存和故障上报在 [05-engine.md](05-engine.md)，`HostIpc` 在 [03-files.md](03-files.md) 的 3d，`HostNet` 在 [06-hosts.md](06-hosts.md)。

### 文件系统和设备

所有文件系统实现同一个接口，登记在进程的挂载表里。路径解析先按最长前缀选挂载，再把剩余路径交给该挂载。

定义在 `core/fs.h`（已实现，这里是摘要）：

```c
typedef struct { uintptr_t handle; uint32_t aux; } KernelFsNode;   // 某个文件系统里的一个目录

typedef struct {                       // 打开的结果：新的打开文件，或者路径指向的已有打开文件
    GuestFdResource resource;          // （魔法链接 /proc/self/fd/N、/dev/stdin 打开的是原来那个）
    GuestFileDescription *existing;
} KernelOpened;

typedef struct KernelFsOps {           // fs 是挂载时给的实例；path 相对 dir，不含 "." ".."、重复或结尾的 "/"
    int (*open)(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode, KernelOpened *out);
    int (*stat)(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out);
    int (*statfs)(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out);
    int64_t (*readlink)(void *fs, KernelFsNode dir, const char *path, char *out, size_t cap);
    int (*mkdir)(void *fs, KernelFsNode dir, const char *path, uint32_t mode);
    int (*mknod)(void *fs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device);
    int (*unlink)(void *fs, KernelFsNode dir, const char *path, int remove_directory);
    int (*rename)(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path, unsigned flags);
    int (*link)(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path, int follow);
    int (*symlink)(void *fs, const char *target, KernelFsNode dir, const char *path);
    int (*chmod)(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow);
    int (*utimens)(void *fs, KernelFsNode dir, const char *path, const KernelTimespec times[2], int nofollow);
    int (*describe)(void *fs, KernelFsNode node, char *out, size_t cap);       // 文件系统内的路径
    int (*node_of)(void *fs, const GuestFdResource *file, KernelFsNode *out);  // 打开的目录 → 节点
    void (*node_release)(void *fs, KernelFsNode node);
} KernelFsOps;

typedef struct KernelMount {
    char prefix[64];                   // guest 里的挂载点
    const KernelFsOps *ops;
    void *fs;                          // 文件系统实例
    KernelFsNode root;
    unsigned flags;                    // 只读等
    const struct KernelMount *fallback;   // 主文件系统返回 ENOENT 时再问它；只支持只读的下层
} KernelMount;

typedef struct KernelFsContext {       // CLONE_FS 共享，在最后一个引用释放时回收
    KernelMount mounts[KERNEL_MOUNT_MAX];   // 最长前缀在前
    unsigned mount_count;
    KernelCwd cwd;                     // { mount, node, 记录的绝对路径 }
    KernelCwd root;
    uint32_t umask;
    ...
} KernelFsContext;

typedef struct KernelFiles {
    GuestFdTable *table;               // 由 CLONE_FILES 独立决定是否共享
    KernelFsContext *fs;
    const KernelBlockHooks *block;     // 在宿主里阻塞时释放进程锁
    ...
} KernelFiles;
```

与最初的草案相比有两处改动：每个函数多了文件系统实例参数 `fs`，否则每个节点都要自带实例指针；`open` 的结果可以是已有的打开文件，因为魔法链接在 Linux 上打开的是它指向的那个打开文件，而不是新的。

| 实现 | 位置 | 说明 |
| --- | --- | --- |
| procfs、sysfs、devfs、tmpfs、etc 默认文件 | `core/fs/` | 已从 `core/vfs.c` 拆出 |
| Darwin 代理文件系统 | `host/darwin/` | 每个函数对应一次 rootfs 代理请求 |
| Windows 镜像文件系统 | `host/win32/` | 只读的打包 rootfs |
| Windows 目录文件系统 | `host/win32/` | 现在的 `host_dir.c` |
| POSIX 目录文件系统 | `host/posix/` | Linux 宿主用，Darwin 的代理进程一侧也可以复用 |

现在"先问虚拟文件系统，返回 `PASSTHROUGH` 再问宿主"的约定，以及 Windows 上"先试宿主挂载再试镜像"的顺序，都变成挂载表里的几行配置。`KERNEL_VFS_PASSTHROUGH` 不再存在。

设备节点通过设备表登记：`(主设备号, 次设备号)` 或路径名对应一个"打开"函数，返回带 `KernelFileOps` 的对象。终端（`/dev/tty`、`/dev/ptmx`、`/dev/pts/N`）由宿主提供实现并登记，kernel 不再有针对它们的特殊分支。

打开的文件对象统一由 `KernelFileOps` 描述，socket 专有的操作在单独的 `KernelSocketOps` 里。`GuestFdResource.kind` 只用于调试输出。

### engine

```c
typedef struct Engine {
    // 把一个已规划的 ELF 镜像装入地址空间，返回入口和初始栈。
    const char *(*load)(KernelProcess *process, const KernelExecImage *image, GuestContext *initial);
    // 在当前宿主线程上运行一个 guest 线程，直到它退出。
    int (*run)(KernelTask *task, const GuestContext *initial);
    // 取得和写回一个停在安全点的线程的寄存器。
    void (*context_get)(KernelTask *task, GuestContext *out);
    void (*context_set)(KernelTask *task, const GuestContext *in);
    // 请求目标线程尽快到达安全点（用于信号投递）。
    void (*kick)(KernelTask *task);
    // 一段 guest 内存的内容或权限变了。
    void (*invalidate)(KernelProcess *process, uint64_t start, uint64_t size);
    // 当前线程即将在宿主里阻塞 / 阻塞结束。
    void (*block_enter)(KernelTask *task);
    void (*block_leave)(KernelTask *task);
    // execve 之后丢弃全部翻译结果和线程状态。
    void (*reset)(KernelProcess *process);
} Engine;
```

`Engine` 只有一种实现：影子翻译引擎（按需翻译；AOT 模式已退役，05-engine.md"AOT 退役"）。代码页对宿主只是数据，按页或按块翻译到影子区执行；同架构、跨架构都一样（guest 的可执行映射在宿主上只是可读，`core/mm/mm.c` 的 `host_access`）。

不再有原地执行引擎。原地执行没有安全点（快照、迁移做不到），执行不了指令策略和 guest CPU 模型，也让进程内沙箱（控制流完整性、内存限制、危险指令过滤）无从实现；它唯一的好处是速度，而翻译器已接近原生。决定、能力盘点和退役结果见 [01-engines.md](01-engines.md)：macOS 和 Windows 上的原地路径都已删除。

影子翻译引擎本身分两部分：

| 部分 | 位置 | 内容 |
| --- | --- | --- |
| 与架构、宿主都无关的引擎骨架 | `engine/shadow/` | 翻译缓存的管理（代码银行、页表或块表、淘汰）、直接跳转的回填、写监视和失效、线程状态的登记、syscall 和陷入的入口、与 kernel 的对接 |
| 架构相关的翻译器 | `arch/aarch64/`、`arch/x86_64/` | 指令翻译、进入和分发的汇编、线程状态结构 |

引擎骨架需要的宿主能力（可执行内存的分配和写入开关、写监视、每线程指针的存取、故障的捕获）来自 `HostMem` 和 `HostThread`。

现在这部分有三份各自独立的实现：`macos/fixed_native.c`、`windows/aarch64_worker.c`、`windows/x86_shadow.c`。前两份针对同一个翻译器，连函数名都相同（`allocate_bank`、`evict_page_from_table`、`translate_page_locked`、`enter_guest_pc_locked`、`arm_watch` 等）。

### 实例服务

```c
typedef struct Instance Instance;
struct Instance {
    KernelProcessTable *processes;    // the process table (core/process_table.h)
    KernelUnix *unix_sockets;         // AF_UNIX socket（core/net/unix.h，14-unix-sockets.md），名字在实例的挂载里
    // 待加入：signal_send（随 macOS 的远程实现）。SysV IPC 没有用 shared_object：它的记录在
    // KernelInstanceShared.sysv（28-sysv-ipc.md）
};
```

已实现的部分在 `core/instance.h`。

**A guest thread between its runs of guest code.** What happens when a system call returns
(a vfork child's exit, the signals the call left pending, a vfork child a signal killed, a
freeze for a snapshot, `exit_group` of a process that ends alone), at a safe point (the signals
another thread sent, a fault of the instruction, the end another thread's execve asked for) and
when a fault the guest cannot take ends the process, is decided once, in
`core/task/guest_thread.h` (`kernel_thread_syscall_end`, `kernel_thread_safe_point`,
`kernel_thread_die`). The host gives only `KernelThreadHost`: end the calling thread, the host
process, the host process of a signal, and a vfork child with a wait status. Every worker
calls it (Linux, Windows x64 and ARM64, macOS AArch64 and x86-64); both engines hand their safe
points to the host with the fault as `KernelGuestFault` (`core/guest.h`) and know no signal.

**The process table.** Every guest-visible process and thread id comes from one table per
instance (`core/process_table.h`, scope `KSCOPE_INSTANCE`): pids and tids, parents, process
groups, sessions, controlling terminals, states (running, stopped, zombie), wait statuses and
CPU times, `comm`, and each one's host identity (a host pid, a Windows process id, a host tid).
`core/task/sys_process.c` answers getpid, getppid, gettid, set_tid_address, clone's tid words,
wait4, waitid, setpgid and its kin, `PR_SET_CHILD_SUBREAPER` and the kill family from it; host
ids never reach the guest. The records are fixed-size and hold no pointers, so the table lives
in memory every process of the instance maps (`MAP_SHARED` on Linux, an inherited section on
Windows) and is its own snapshot format. A lock word names the guest pid that holds it and is
taken over when that process's host process is gone. The host supplies the rest
(`KernelProcessTableHost`): yielding, whether a host process lives, how a wait sleeps and is
woken (a shared futex, a named event), and how SIGCHLD reaches a parent. `core/instance_local.c`
sets an `Instance` up over the table, whether the host maps it in several processes or the
process is the instance's only one. macOS keeps host pids as guest pids; its supervisor holds
groups and sessions in a table of its own (`macos/instance_jobs.c`). Refactor/07-instance.md,
7.5, has the details.

### 快照

快照由 kernel 负责（`core/snapshot/snapshot.h`，细节见 [11-snapshot.md](11-snapshot.md)）：一个与宿主无关的流，按节组织，向前兼容。保存和恢复的逻辑都在 core，各层只提供自己的那一份：

| 层 | 提供什么 |
| --- | --- |
| kernel | 流格式；进程状态、信号、进程表、挂载表和 fd 表的保存与恢复；文件对象的 `KernelFileOps.snapshot` 和文件系统的 `KernelFsOps.snapshot`；冻结和拍摄（`kernel_signal_freeze`，`kernel_snapshot_take`）；跨宿主的映射规则（`restore_mount`、`KernelSnapshotRestore.remap`）；宿主文件种类的记录格式；guest 时钟的实例级偏移（`core/task/clock.h`） |
| abi | 寄存器记录的编码（`GuestAbi.context_encode`、`context_decode`），按 guest 架构的布局，与宿主的上下文结构无关 |
| engine | 把记录装回线程（`x86_shadow_thread_restore`，Linux 经 `LinuxEngine.restore`，Windows 直接调用）；翻译不保存 |
| host | 哪些页从未碰过、按地址映射内存（`MmSpace`）、宿主文件种类（标准流、宿主管道）的保存和恢复 |
| worker | 控制通道（Linux 的 FIFO，Windows 的命名管道）和 `--restore`；启动恢复的线程。Linux x86-64 和 Windows x64 worker 互相迁移 |

guest 能看到的单调时间都来自 `kernel_clock_monotonic_ns`（宿主时钟加偏移），所以恢复后时钟接着走。pid 和 tid 是进程表的编号，表的字节原样进入快照。

[共享目录的热插拔与跨宿主迁移提案](47-hostfs-handoff.md) 将普通共享目录视为外部依赖。原生 CLI 的 `vmia preflight` 可单独检查本地快照的挂载依赖，现有恢复流程不变。

## 并发模型

**锁属于 kernel。** `KernelProcess` 持有 `core/waiter.h` 定义的各级锁。syscall 分发器按描述表里的 `lock` 字段在调用处理函数之前加锁、之后解锁。处理函数在可能阻塞之前调用 `kernel_block_begin(task)`，它释放分发器加的锁并通知 engine；返回前调用 `kernel_block_end(task)`。

worker 和 engine 不再按 syscall 号决定加什么锁。现在 Windows 的 `fd_syscall()`（`windows/worker.c:1454`）和它旁边的"哪些 syscall 修改内存"的号码列表，就是这种知识放错了层的例子。

**锁粒度是可配置的。** 分发器支持两种模式：

| 模式 | 行为 | 等价于现在的 |
| --- | --- | --- |
| 粗粒度 | 所有锁类别映射到同一把进程锁 | macOS |
| 细粒度 | 内存读写锁、FD 表锁、信号锁分开 | Windows x64 |

迁移时每个平台保持自己现在的模式，不改变并发行为。全部迁移完成后，再评估把 macOS 切到细粒度。

## 对现状的映射

目录和文件的去向见 [19-layout.md](19-layout.md)（第 2.3 节的设计，第 5 节的执行记录）：它取代了下表最后一行和本节末尾关于目录的设想，`launcher/` 不单设目录，宿主相关的都在 `host/<os>/`，worker 的装配在 `worker/`。下表只列接口和语义的去向，路径是 19-layout 搬家之前的。

| 现在 | 目标 |
| --- | --- |
| `core/linux.c` 的两个大 `switch` | `abi/*/syscall_table.c` 的号表，加 `core/sys_*.c` 的处理函数 |
| `linux_aarch64_syscall`、`linux_x86_64_syscall` | `kernel_syscall` |
| `GuestHost`、`GuestOperation` | 删除（已完成：内存类操作进 `Host.mem`（`HostMem`），clone、fork、execve、futex、`arch_prctl`、线程基址、资源限制进 `Host.task`（`HostTask`），`events` 进 `Host.events`；描述符表和 sockets 在 `KernelProcess.files`、`KernelProcess.sockets`） |
| `HostHal` | `Host` 接口族 |
| `core/vfs.c` 的 `kernel_vfs_try_*` | `core/fs/` 下的 `KernelFsOps` 实现（已完成；入口暂留给未迁移的宿主） |
| `macos/darwin_guest.c`（2772 行） | 语义进 `core/sys_*.c`；宿主部分进 `host/darwin/` |
| `macos/signal_frame.c`，以 Darwin 的 `mcontext` 为寄存器容器 | `abi/aarch64/signal_frame.c`，以 `GuestContext` 为寄存器容器 |
| `macos/fixed_native.c`（1714 行）：引擎适配、信号语义、线程创建混在一起 | 引擎部分进 `engine/shadow/`；语义进 `core/`；宿主部分进 `host/darwin/` |
| `windows/worker.c` 和 `windows/aarch64_worker.c` 两个 worker | 一个 Windows worker（`host/win32/guest.c`），guest 架构由 ELF 头决定（已做：引擎表 `engines[]`，06-hosts.md 6.5） |
| `windows/x86_shadow.c` | `engine/shadow/` 加 `arch/x86_64/`（已完成：`engine/shadow/x86_64.c`，Windows 与 Linux 共用） |
| `macos/worker.c` 的原地执行部分、`guest_code.c`、`guest_jit.c`、`syscall_entry.c`、`entry.S` | 已删除，见 [01-engines.md](01-engines.md)"退役的进度" |
| `arch/x86_64/shadow_entry.S` 直接读 Windows 的 TEB（`gs:[0x30]`） | GS 指向线程块的跨宿主约定（已完成：`X86_THREAD_BLOCK_*`） |
| `macos/`、`windows/`、`linux/` | `host/darwin/`、`host/win32/`、`host/linux/` 和 `worker/`（已完成，[19-layout.md](19-layout.md)） |

目录搬家按 [19-layout.md](19-layout.md) 做：只搬不改的提交和改逻辑的提交分开，搬家提交列在仓库根的 `.git-blame-ignore-revs`。
