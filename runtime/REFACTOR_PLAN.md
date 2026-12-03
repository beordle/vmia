# VMIA 运行时重构计划

本文给出 `runtime/` 的分阶段重构计划。结论来自阅读代码，未在 macOS 或 Windows 上构建验证；每个阶段的验收都依赖现有回归套件在真实宿主上运行。

## 目标与边界

目标只有一个：**Linux 语义只写一次，放在 `core/`；平台目录只提供宿主原语和执行后端。** 最近一次提交已经把 signal 排队、futex、epoll、pipe、虚拟 VFS、SysV IPC、netlink 收进 `core/`，本计划沿同一方向把剩下的部分做完。

本计划不做的事：

- 不整体改目录结构，不更换构建工具。
- 不改变进程模型。macOS 上一个 guest 进程对应一个宿主进程（`fork_guest` 调用真实的 `fork()`），内核状态按进程分布。
- 不把 VFS 重写成完整的 inode 层。"虚拟挂载 + 透传宿主"的设计保留，只调整由谁决定透传。
- 不解决 Windows 上的 `fork`。

## 现状

| 问题 | 证据 |
| --- | --- |
| 207 个 syscall case 仍以 `GuestOperation` + 原始 `args[6]` 转给平台 | `core/linux.c` 共 563 个 case；平台侧 `macos/darwin_guest.c` 67 个 case，`windows/worker.c` 49 个，`windows/aarch64_worker.c` 25 个 |
| 同一语义在三个 worker 里各写一遍 | 信号处置表：`macos/darwin_guest.c:1708` 的 `task.signals`、`windows/worker.c:984` 的 `worker.sigactions`；`open` 的标志校验和"先查虚拟挂载"的顺序在各平台的 open 实现里重复 |
| 文件对象按 `kind` 分支，而不是走 `ops` | `GuestFdResource` 同时有 `kind` 枚举和 `ops` 指针；`darwin_guest.c` 里有 60 多处 `GUEST_FILE_*` 判断 |
| 同一种 Linux 对象有两套实现 | Windows 用 `core/epoll.c` 和 `core/pipe.c`；macOS 用 `macos/fd_events.c`（kqueue）和宿主 `pipe()` |
| 进程状态是全局变量 | `darwin_guest.c:80-85` 的 `sigstate`、`sockets`、`vfs`；`macos/worker.c:94-115` 的 `active_application`、`process_lock`、`live_threads` |
| 执行后端没有共同接口 | `fixed_native.h`、`fixed_elf.h`、`guest_code.h` 各有一套 `install/run/invalidate/host_enter/leave/block/unblock`；`macos/worker.c` 用 `#ifdef ELF_RUNTIME_FIXED_ARM64` 和 `getenv` 选择 |
| `core/` 里散落宿主条件编译 | `_WIN32` 在 `signal.c`、`futex.c`、`epoll.c`、`socket.c`、`waiter.c` 等文件出现约 70 次 |
| `HostHal` 刚起步 | `core/host_hal.h` 只有 5 个函数，只有 `windows/win_hal.c` 实现 |
| 构建清单漂移 | `windows/build.py` 的源文件列表缺 `signal.c`、`vfs.c` 等，而 `windows/worker.c` 调用了它们；`build_x86_64_shadow.sh` 的列表是全的 |

## 设计约束

1. **语义归属。** 参数解码、guest 内存拷贝、标志校验、errno 选择、Linux 结构体编码都在 `core/`。平台函数的入参和出参只使用 `core/types.h` 里的规范类型（`KernelStat`、`KOPEN_*`、`KernelTimespec`）。
2. **所有权。** 进程对象拥有 FD 表、VFS、信号状态和处置表、内存映射表、cwd、umask、rlimit。线程对象拥有信号掩码、备用栈、tid、`clear_child_tid`、robust list。打开文件描述拥有它的后端资源，并在引用归零时释放。
3. **文件对象只走 `ops`。** `kind` 只用于调试输出，任何行为分支都不看它。
4. **跨进程可见的对象必须由宿主可共享的资源承载。** 管道、SysV 共享内存、作业控制都属于这一类。纯进程内对象（eventfd、timerfd、signalfd、epoll 实例）可以是 `core/` 里的内存对象。
5. **锁层级不变。** 沿用 `core/waiter.h` 定义的 Level 1 到 Level 8。
6. **每一步都可单独合并。** 行为以原生 Linux 上的同一个 ELF 为参照，合并前后套件结果不退化。

## 需要先定的决策

**D1：旧执行路径的去留。** 影子翻译引擎（`arch/aarch64/shadow_emit.c` + `macos/fixed_native.c`）在不链接 Unicorn 时已是默认路径。需要决定是否删除下列旧路径：

- 按应用生成的改写 profile（`rewrite_x18.py`、`-DELF_RUNTIME_NODE` 等编译开关、Windows 的 `static_profile.h`）
- Unicorn 后端（`fixed_elf.c`、`fixed_aot.c`、`unicorn-2.1.4-block-budget.patch`）
- 实验性的 native rebase（`core/elf_rebase.c`）

profile 路径是无翻译开销的原生执行。影子引擎相对它的开销，`PERFORMANCE_HANDOFF.md` 里只有与 Unicorn 的对比，没有与 profile 路径的对比。建议先补这组数据再决定。阶段 3 在决定前只做接口统一，不删代码。

**D2：管道和 epoll 的对象模型。** 建议保留两种后端，但收敛到同一个 `KernelFileOps` 接口：

- macOS 的管道继续用宿主 `pipe()`，因为 guest 进程是真实的宿主进程，`core/pipe.c` 的内存对象无法跨 `fork` 共享。
- Windows 没有 `fork`，继续用 `core/pipe.c`。
- 两边都通过一致性套件里同一批管道和 epoll 用例。

如果将来 Windows 要支持 `fork`，管道需要改成宿主可共享的资源，届时再评估。

## 阶段

### 阶段 0：基线和构建清单

- 在 macOS 和 Windows 上各跑一遍 `suite.py`、gVisor、musl libc-test、Open POSIX，把通过数记录进仓库，作为后续每一步的对照。
- 源文件清单只保留一份（例如 `runtime/sources.txt`，按 `core`、`arch/*`、平台分段），`build.sh`、`build_x86_64_shadow.sh`、`build_aarch64.sh` 都从它读取。
- 删除或修复 `windows/build.py`。
- 把 `vmia` 和 `dist/vmia` 两个二进制移出仓库，改由发布流程产出。
- 增加一个在 Linux 上只编译 `core/` 的检查，保证 `core/` 不依赖任何平台头文件。

### 阶段 1：显式的进程和线程对象

在 `core/` 新增两个结构，把现有全局变量搬进去，不改变任何行为：

```c
typedef struct KernelProcess {
    GuestMachine machine;
    GuestMemory memory;
    GuestFdTable files;
    KernelVfs vfs;
    GuestSockets sockets;
    KernelSignalState signals;
    LinuxSigAction actions[64];
    char cwd[KERNEL_VFS_PATH_MAX];
    uint32_t umask;
    const HostHal *host;
} KernelProcess;

typedef struct KernelTask {
    KernelProcess *process;
    int32_t tid;
    uint64_t signal_mask;
    LinuxStackT altstack;
    GuestAddress clear_child_tid;
    GuestAddress robust_list;
} KernelTask;
```

`linux_aarch64_syscall` 和 `linux_x86_64_syscall` 的签名改为接收 `KernelTask *`。平台各自保留一个进程实例和线程局部的 `KernelTask`。

### 阶段 2：逐类收回 `GuestOperation`

每一小步的做法相同：在 `core/` 里实现语义，按需给 `HostHal` 增加原语，删除三个 worker 里对应的 `case`，从 `GuestOperation` 枚举里删掉这些项。顺序按"风险从低到高"排列。

| 步骤 | 收回的操作 | `core/` 负责 | 宿主原语 |
| --- | --- | --- | --- |
| 2a | `CLOCK_*`、`GETTIMEOFDAY`、`TIME`、`NANOSLEEP`、`CLOCK_NANOSLEEP`、`GETRANDOM`、`GETPID`、`GETPPID`、`YIELD` | 参数校验、结构体读写、剩余时间回写 | 已有：`sample_clock`、`get_random`、`nanosleep_ns`、`yield_thread`、`host_pid` |
| 2b | `SIGACTION`、`SIGMASK`、`SIGPENDING`、`SIGALTSTACK`、`SIGSUSPEND`、`SIGTIMEDWAIT` | 处置表、掩码、SIGKILL/SIGSTOP 规则、exec 时重置 | `interrupt_thread`：让目标线程在安全点进入信号投递 |
| 2c | `TIMERFD_*`、`SIGNALFD`、`MEMFD_CREATE` 的封印、`RLIMIT`、`UMASK`、`CAPGET`、`CAPSET` | 全部 | 无，或仅需匿名内存 |
| 2d | `OPENAT`、`STATAT`、`STATX`、`ACCESSAT`、`READLINKAT`、`MKDIRAT`、`MKNODAT`、`UNLINKAT`、`RENAMEAT`、`LINKAT`、`SYMLINKAT`、`FCHMODAT`、`UTIMENSAT`、`CHDIR`、`FCHDIR`、`GETCWD`、`STATFS` | 路径拷贝和规范化、`O_*`/`AT_*` 校验、虚拟挂载优先、`/etc` 回退、`stat`/`statx`/`statfs` 编码 | `HostFs`：`open`、`stat`、`readlink`、`mkdir`、`unlink`、`rename`、`link`、`symlink`、`chmod`、`utimens`、`statfs`，以"目录资源 + 相对路径 + 规范标志"表达 |
| 2e | `FSTAT`、`FSTATFS`、`PREAD`、`PWRITE`、`LSEEK`、`FCNTL`、`IOCTL`、`GETDENTS`、`FTRUNCATE`、`FALLOCATE`、`FSYNC`、`FLOCK`、`FCHMOD` | 按 `ops` 分发、`fcntl` 命令语义、`dirent64` 编码 | 宿主文件、目录、PTY 各自实现一份 `KernelFileOps` |
| 2f | `MMAP`、`MPROTECT`、`MUNMAP`、`MREMAP`、`BRK`、`MADVISE`、`MINCORE`、`MSYNC` | 映射表、参数和权限校验、地址选择、通知执行后端失效 | `HostMem`：`reserve`、`commit`、`protect`、`map_file`、`release` |
| 2g | `EXECVE`、`FORK`、`CLONE_THREAD`、`WAIT`、`KILL`、`SETPGID`、`GETPGID`、`SETSID`、`GETSID`、`SET_TID_ADDRESS`、`ARCH_PRCTL` | 参数向量拷贝、shebang 解析、close-on-exec、信号重置、wait 状态编码 | `HostProc`：`spawn_thread`、`fork_process`、`replace_image`、`wait_child`、`send_signal` |

补充说明：

- 2e 同时把 `KernelFileOps` 拆成两张表：通用文件操作，以及只有 socket 实现的可选子表。做完后 `darwin_guest.c` 里的 `kind` 分支应全部消失。
- 2d 之后，`kernel_vfs_try_*` 返回 `KERNEL_VFS_PASSTHROUGH` 的约定只在 `core/` 内部使用，平台不再看到它。
- 2g 最依赖宿主，放在最后。`fork_process` 在 Windows 上可以先返回 `-ENOSYS`。
- 全部完成后，`GuestHost.operation` 和 `GuestOperation` 枚举一起删除。

### 阶段 3：执行后端接口

定义一个接口，`fixed_native`、`fixed_elf`、`guest_code` 和 Windows 的 `x86_shadow` 各自实现：

```c
typedef struct ExecBackend {
    const char *(*install)(KernelProcess *process, const ExecImage *image, GuestAddress *sp, GuestAddress *entry);
    int (*run)(KernelTask *task, GuestAddress sp, GuestAddress entry);
    void (*reset)(KernelProcess *process);
    void (*invalidate)(uint64_t start, size_t size);
    void (*host_enter)(void);
    void (*host_leave)(void);
    void (*host_block)(void);
    void (*host_unblock)(void);
} ExecBackend;
```

`macos/worker.c` 在启动时选定一个后端，之后只通过接口调用，去掉文件里的 `#ifdef` 和 `getenv` 分支。旧路径是否删除按 D1 的结论执行。

### 阶段 4：收敛 `core/` 里的宿主条件编译

新增 `core/host_sync.h`，封装互斥锁、条件变量和线程局部存储，由平台各提供一份实现。`core/` 里的 `_WIN32` 分支改为调用它。`core/socket.c` 里直接调用宿主 socket API 的部分下沉为 `HostNet` 原语。

### 阶段 5：外围整理

- `core/wayland.c` 和 `core/display_hal.h` 移到独立的 `display/` 目录，它们是宿主侧显示服务，不属于 Linux 语义。
- `cli/vmia.c` 按职责拆成镜像管理、实例管理、显示三个文件。
- 更新 `runtime/README.md` 的分层说明。

## 依赖关系

```mermaid
flowchart LR
    S0["阶段 0 基线和构建"] --> S1["阶段 1 进程和线程对象"]
    S1 --> S2["阶段 2 收回 GuestOperation"]
    S1 --> S3["阶段 3 执行后端接口"]
    S2 --> S4["阶段 4 宿主条件编译"]
    S0 --> S5["阶段 5 外围整理"]
```

阶段 2 的各小步之间，2e 依赖 2d，2g 依赖 2b 和 2f，其余可以并行。阶段 3 与阶段 2 互不依赖，可以由不同的人同时做。

## 验收

每个合并请求都要满足：

- macOS 和 Windows 上 `suite.py` 全部通过。
- gVisor、musl libc-test、Open POSIX 的通过数不低于阶段 0 记录的基线。
- 涉及执行路径的改动（阶段 2f、阶段 3），按 `PERFORMANCE_HANDOFF.md` 的重跑命令复测，Bun 和 Claude Code 的启动指标不退化。
- Linux 上只编译 `core/` 的检查通过。

## 风险

| 风险 | 应对 |
| --- | --- |
| 把文件操作收回 `core/` 后，macOS 上经 rootfs 代理的往返次数增加 | `HostFs` 原语的粒度按现有 `rootfs_at` 请求设计，一次 syscall 仍对应一次请求 |
| 2f 改动内存映射表，影响 JIT 代码发布和失效 | 2f 单独合并，合并前跑完 JIT 相关用例和性能复测 |
| 2b 改动信号投递，影响影子引擎的异步信号路径 | 先只搬处置表和掩码，投递时机和信号帧构造留在平台 |
| 三个 worker 的进度不一致 | 每一小步必须同时改完三个 worker 才能删除枚举项；`aarch64_worker.c` 覆盖的操作最少，可以最先完成 |
