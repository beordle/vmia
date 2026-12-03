# 阶段 5 和 6：`core/` 的宿主依赖，外围整理

## 阶段 5：`core/` 不直接依赖宿主

目的：`core/` 在 Linux、macOS、Windows 三个目标上用同一份代码编译，不含 `_WIN32` 分支，不调用任何宿主专有接口。完成后可以在 Linux 上直接为 `core/` 写单元测试。

前置：阶段 3 和阶段 4 完成（它们会删掉或移动一部分带条件编译的代码，先做阶段 5 会白做）。

### 现状

`core/` 里 `_WIN32` 出现的次数（提交 `2a9b31f`）：

| 文件 | 次数 | 用途 |
| --- | --- | --- |
| `socket.c` | 18 | Winsock 和 BSD socket 的差异：初始化、错误码、`ioctlsocket`、`closesocket`、对端凭据 |
| `signal.c` | 14 | 锁和条件变量 |
| `futex.c` | 10 | 锁、条件变量、单调时钟、带超时的等待 |
| `waiter.c` | 8 | 同上 |
| `epoll.c` | 7 | 锁、时钟 |
| `waiter.h` | 5 | `KernelMutex`、`KernelCond` 的类型定义和内联包装（15-20 行起） |
| `signal.h` | 3 | `KernelSignalState` 里的锁成员（59-64 行） |
| `epoll.h`、`errno_map.h`、`vfs.c` | 各 2 | 头文件选择、errno 映射表 |
| `futex.h` | 1 | |

非 Windows 分支并不是通用的 POSIX 代码，而是 macOS 专有：

| 位置 | 接口 | Linux 上的替代 |
| --- | --- | --- |
| `futex.c:167`、`waiter.c:22` | `CLOCK_UPTIME_RAW` | `CLOCK_MONOTONIC` |
| `futex.c:245`、`waiter.c:133` | `pthread_cond_timedwait_relative_np` | 用 `pthread_condattr_setclock(CLOCK_MONOTONIC)` 初始化条件变量，再用 `pthread_cond_timedwait` 传绝对时间 |
| `socket.c:704` | `getpeereid` | `getsockopt(SO_PEERCRED)` |

`core/sysvipc.c` 直接调用 POSIX `mmap` 和 `shm` 相关接口（158、642、649、675 行），Windows 构建不包含这个文件。

### 5.1 同步原语

新增 `core/host_sync.h`，只声明，不含任何 `#ifdef`：

```c
typedef struct KernelMutex KernelMutex;   // 大小和对齐由平台头文件给出
typedef struct KernelCond KernelCond;

void kernel_mutex_init(KernelMutex *m);
void kernel_mutex_destroy(KernelMutex *m);
void kernel_mutex_lock(KernelMutex *m);
void kernel_mutex_unlock(KernelMutex *m);
void kernel_cond_init(KernelCond *c);
void kernel_cond_destroy(KernelCond *c);
void kernel_cond_signal(KernelCond *c);
void kernel_cond_broadcast(KernelCond *c);
void kernel_cond_wait(KernelCond *c, KernelMutex *m);
// 相对超时，单调时钟。返回 0 或 -LINUX_ETIMEDOUT。
int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns);
// 单调时钟，纳秒。
int64_t kernel_monotonic_ns(void);
```

这些类型要作为结构体成员内嵌（`KernelSignalState`、futex 桶、等待队列），所以需要完整类型。做法：`core/host_sync.h` 包含一个由构建时 `-I` 路径决定的 `host_sync_types.h`，三个平台各提供一份：`macos/host_sync_types.h`、`windows/host_sync_types.h`、新增的 `linux/host_sync_types.h`。实现分别在 `macos/host_sync.c`、`windows/host_sync.c`、`linux/host_sync.c`。macOS 和 Linux 的实现大部分相同，可以共用一个 `posix/host_sync.c`，只有带超时的等待和时钟两个函数不同。

然后：

- `waiter.h:15-70` 的类型定义和内联包装删除，改为包含 `host_sync.h`。
- `signal.h:59-64` 的条件成员改为 `KernelMutex lock; KernelCond changed;`。Windows 现在没有 `changed`，统一后两边都有。
- `signal.c`、`futex.c`、`waiter.c`、`epoll.c` 里的 `_WIN32` 分支改为调用上述函数。`futex.c:150-175` 的取时钟函数和 `futex.c:225-250` 的带超时等待各自合并成一个调用。

**完成标准。** `grep -c _WIN32 core/signal.c core/futex.c core/waiter.c core/epoll.c core/waiter.h core/signal.h core/futex.h core/epoll.h` 全为 0。

### 5.2 socket

`core/socket.c` 同时包含 Linux 语义（地址结构和选项的编解码、errno）和对宿主 socket API 的直接调用。按约束 1 拆开：

- `core/socket.c` 保留：`sockaddr` 的 Linux 布局与规范表示的互转、选项号的映射、`msghdr` 的 guest 内存处理、`SOCK_NONBLOCK` 和 `SOCK_CLOEXEC`、errno。
- 新增 `HostNet` 接口，放宿主调用：`socket`、`bind`、`connect`、`listen`、`accept`、`send`、`recv`、`sendmsg`、`recvmsg`、`shutdown`、`getsockopt`、`setsockopt`、`getsockname`、`getpeername`、`peer_credentials`、`close`、`set_nonblocking`。参数用规范类型（地址用 `core/` 定义的 `KernelSockaddr`）。
- 实现：`posix/host_net.c`（macOS 和 Linux 共用，`peer_credentials` 分别用 `getpeereid` 和 `SO_PEERCRED`）、`windows/host_net.c`（Winsock，`WSAStartup` 从 `core/socket.c:297` 移到这里）。
- `GuestSockets.local_path`（`socket.h:26`）是 Unix 域 socket 的路径解析钩子，并入 `HostNet`。

**完成标准。** `core/socket.c` 不包含 `<sys/socket.h>`、`<winsock2.h>`，`_WIN32` 计数为 0。

**验证用例。** `net.udp-arm64`、`net.tcp-http`、`instance.unix`、`node.*` 里的 HTTP 用例；gVisor 的 socket 相关套件。

### 5.3 errno 映射和其余零散项

- `core/errno_map.h` 里的 `linux_errno_from_posix` 和 `linux_errno_from_win32` 是宿主 errno 到 Linux errno 的映射。它们只应被宿主一侧的代码调用。移到平台目录（`posix/errno_map.h`、`windows/errno_map.h`）；`core/` 里只留 `LINUX_E*` 常量。5.1 和 5.2 完成后 `core/` 应当已经没有调用点。
- `core/vfs.c` 的 2 处 `_WIN32`：读代码确认用途后，改为经 `HostHal` 的现有原语，或下沉到平台。
- `core/sysvipc.c`：共享内存段的创建和附着改为调用 `HostHal` 的内存原语加两个新原语（创建可跨进程共享的内存对象、按名字打开它）。Windows 可以先返回 `-ENOSYS`，至少让这个文件进入 Windows 的构建。
- `core/linux.c:981` 用 `getenv("ELFRUN_FAKEROOT")` 决定有效 uid。改为平台在初始化 `KernelProcess` 时传入。

### 5.4 Linux 宿主和单元测试

- 新增 `runtime/linux/`：`host_sync_types.h`，以及用 `posix/` 的共用实现。
- `tools/check_build.sh` 的检查 A 从"语法检查，有三个已知失败"升级为"全部 `core/*.c` 编译并链接成静态库，零警告"。
- 把现有的 `tests/elf-runtime/fixtures/fd_table.c` 这类直接编译 `core/` 的测试整理到 `tests/core/`，在 Linux 上直接运行。优先补这几项，它们是阶段 3 和 4 收回来的纯逻辑，不需要宿主：
  - `kernel_path_resolve` 和 `kernel_vfs_normalize`：`..`、重复斜杠、尾部斜杠、越过根。
  - `core/mm.c` 的区域表：插入、拆分、合并、`MAP_FIXED` 覆盖、`mremap` 校验。
  - `core/signal.c`：`kernel_signal_take` 的选择顺序、`SA_RESETHAND`、`SA_NODEFER`、掩码规则。
  - `stat`、`dirent64`、`sigaction` 等结构体在两个 guest 架构下的编码。
  - `sys_clone` 的标志校验。

**完成标准。** `grep -rn '_WIN32\|__APPLE__' runtime/core/` 无结果；`tests/core/` 在 Linux 上通过。

## 阶段 6：外围整理

与主线没有依赖，阶段 0 之后任何时候都可以做。

### 6.1 显示子系统移出 `core/`

- `core/wayland.c`（2127 行）是宿主一侧的 Wayland 合成器，包含 POSIX 头文件（`poll.h`、`sys/socket.h`、`sys/mman.h`、`pthread.h`），不属于 Linux 语义层，也不参与 worker 的构建，只被 `cli/vmia.c:27` 使用。
- 新建 `runtime/display/`，移入 `core/wayland.c`、`core/wayland.h`、`core/display_hal.h` 和 `macos/display_cocoa.m`、`macos/display_cocoa.h`。
- 更新 `build.sh` 里 `vmia` 的编译命令和 `sources.txt`。

### 6.2 拆分命令行工具

`cli/vmia.c`（1499 行）混合了四类职责。按职责拆成四个文件，`main` 和 `usage` 留在 `vmia.c`：

| 新文件 | 内容（现有函数） |
| --- | --- |
| `cli/images.c` | `resolve_image`、`cmd_images`、`extract_tar`、`register_image`、`cmd_import`、`cmd_pull`、`cmd_commit`、`pack_rootfs_c`、`cmp_pack_entry` |
| `cli/instances.c` | `start_instance_daemon`、`clone_container_rootfs`、`cmd_run`、`cmd_exec`、`cmd_ps`、`stop_one`、`cmd_stop`、`cmd_rm`、`parse_volume`、`pid_alive`、`meta_read` |
| `cli/runtime_locate.c` | `init_paths`、`ensure_macos_elfrun`、`run_x64_crossover`、`to_win_path` |
| `cli/gui.c` | `wayland_thread_fn`、`gui_runner_thread_fn`、`cmd_screenshot`、`on_winch`、`run_wait_pty` |

`ensure_macos_elfrun`（369-441 行）在找不到运行时的时候会调用 `runtime/build.sh` 现场构建。阶段 1 之后 `build.sh` 的参数变了，这里要同步。

### 6.3 文档

- `runtime/README.md` 的分层说明按最终结构重写：`core/`（Linux 语义）、`arch/`（指令翻译）、平台目录（宿主原语和执行后端的宿主适配）、`display/`、`cli/`。
- "Host-backed Linux ABI"一节的子系统表（19-26 行）更新"Host to use"一列，对应 `HostHal`、`HostFs`、`HostNet`、`ExecHooks` 四个接口。
- 本计划的各个文件在全部完成后移到 `archive/` 或删除。

### 6.4 归档目录里的旧探针

`experiments/macos-native-poc/` 是更早的概念验证，根 `README.md` 已标为归档。移到 `archive/macos-native-poc/`，与 `archive/exec-legacy/` 放在一起，删除 `experiments/` 目录。`suite.py` 的 `--backend macos-poc` 和 `--poc-dir`（1835、1837 行）及相关的 `check_interrupt`、`check_isolation`、`sandboxed_worker` 随之归档（待确认 `isolation.*` 用例是否还依赖它们）。
