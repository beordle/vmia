# 阶段 6：宿主层收尾，Linux 成为第一等宿主

目的有两个：

1. `core/` 用同一份代码在所有宿主上编译，不含 `_WIN32` 或 `__APPLE__` 分支，不调用任何宿主专有接口。
2. 增加 Linux 宿主。它不只是"能编译"：整个运行时能在 Linux 上运行 guest 程序。

前置：阶段 3、4、5 完成。它们会删掉或移动大部分带条件编译的代码，先做本阶段会白做。同步原语已经在阶段 0.7 处理。`core/epoll.c` 里 Windows 的 WSAPoll 自唤醒和 `core/task/signal.c` 里 POSIX 的 signalfd 通知管道在本阶段处理：它们都是"等待宿主对象就绪"，移到 `Host.events`。

## 为什么要做 Linux 宿主

- **验证。** 现在所有行为验证都需要 macOS 或 Windows 机器。有了 Linux 宿主，回归套件和 gVisor 的 syscall 测试可以在任何容器和 CI 里跑，覆盖 `core/`、`abi/` 和引擎骨架的全部代码。
- **检验分层。** 第三个宿主是对 `Host` 接口族最直接的检验。如果加它需要改 `core/`，说明前面的接口划错了。
- **对照。** 在 Linux 上，同一个 guest 程序可以直接由宿主内核运行，也可以经 VMIA 运行。两者的输出和 `strace` 结果可以逐条对比，这是找语义缺陷最便宜的办法。

## 现状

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
| `socket.c:704` | `getpeereid` | `getsockopt(SO_PEERCRED)`（已在 `socket.c` 的 `peer_ids` 里按宿主选择，6.1 移到 `host_net.c`） |

`core/ipc/sysvipc.c` 直接调用 POSIX `mmap` 和 `shm` 相关接口（158、642、649、675 行），Windows 构建不包含这个文件。

## 6.1 socket

**已完成（M4 的第一步，34-wasm.md 第 13 节）。** `core/net/socket.c` 只剩 Linux 的语义：选项、标志、`MSG_*` 的行为、复位和对端 FIN 何时报告、部分进度、等待。宿主只提供一张原语表 `KernelHostNet`（`core/net/host_net.h`），链接时由宿主定义 `kernel_host_net`：

- **边界上说 Linux 的话。** 地址是 Linux 布局的 `KernelSockaddr`（`sockaddr_in`、`sockaddr_in6`、`sockaddr_un`），选项按 Linux 的层和号（`LINUX_SOL_SOCKET`、`LINUX_SO_*`、`LINUX_TCP_*`），标志是 `LINUX_MSG_*`，就绪是 `GUEST_EVENT_*`，错误是负的 Linux errno。宿主自己换成自己的，再换回来；`SO_SNDBUF`、`SO_RCVBUF` 读回的是请求的大小（Linux 报的两倍由 core 算）。
- **原语。** `open`（已配置：非阻塞、不被子进程继承、无 `SIGPIPE`，`AF_INET6` 双栈）、`configure`、`close`、`pair`、可选的 `move`（POSIX 的 `dup2`：guest 的宿主句柄不变）；`bind`、`connect`、`disconnect`、`listen`、`accept`、`name`、`shutdown`；`send`、`receive`（可带到达时间）；`get_option`、`set_option`、`apply`（`core/net/sockopt.c` 保管的选项落到宿主上）、`take_error`、可选的 `tcp_info`、`peer_owner`、`describe`；`poll`、`wait`（`KernelParkNativeWait`：停下的调用和原地睡的等待都用它）；队列的事实（`stream_queued`、`datagram_queued`、`stream_fin`、`stream_received_fin`、`stream_end`、`receive_capacity`）和几个设置（`set_linger`、`set_udp_receive_buffer`、`set_receive_timestamp`）。
- **宿主的差异由 core 补，宿主只声明。** 宿主的 socket 和 Linux 的不同之处（复位只由取走它的那次接收或 `SO_ERROR` 报一次、`SO_ERROR` 不报复位、连接失败的错误读过还在、收发会取走挂着的错误、挂断只在读兴趣下可见、`SO_REUSEADDR` 的含义、fork 是否复制宿主 socket、poll 能否报 `POLLRDHUP`）写成 `quirks` 里的 `KERNEL_NET_*` 位；只有某个宿主才有的原语（Darwin 的 `stream_hangup_error`、`stream_close_wait`、`udp_poll`、`udp_has_input`）在别的宿主上为 NULL。`core/net/socket.c` 里没有 `_WIN32`、`__APPLE__`、`__linux__`，也不含宿主头文件。
- **实现。** `host/posix/host_net.c`（Linux 和 macOS 共用；对端凭据 Linux 用 `SO_PEERCRED`，BSD 用 `getpeereid`）、`host/win32/host_net.c`（Winsock；`WSAStartup` 在这里，只做一次；没有 socketpair，`pair` 是宿主回环上的一条连接；`move` 为 NULL，换宿主 socket 时 core 关掉旧的、改登记）。第三种是浏览器的中继（34-wasm.md M4），接口已按它留好（句柄是中继那边的号，`wait` 是调度器的 native，缺的选项回 `-ENOPROTOOPT`），还没有写。
- `GuestSockets.local_path`、`local_inode` 返回 Linux errno（Darwin 宿主在 `host/darwin/darwin_guest.c` 换算）。它们属于实例级的名字空间，改为经 `Instance.local_bind` 仍是阶段 7 的事。
- `core/net/socket.c` 回到 `sources.txt` 的 `[core]`，`[core-host-sockets]` 一节删除；它也按 wasm32 编译（检查 V）。

**完成标准（已达到）。** `core/net/socket.c` 不包含 `<sys/socket.h>`、`<winsock2.h>`，`_WIN32` 计数为 0；`tools/layout_known.txt` 里它的条目已删。

**验证用例。** `net.udp-arm64`、`net.tcp-http`、`instance.unix`、`node.*` 里的 HTTP 用例；gVisor 的 socket 相关套件；`tests/linux/net_park.c`（宿主 TCP、UDP 的等待，和本机 Linux 的输出逐字比较）。macOS 和 Windows 的实现只编译过。

## 6.2 errno 映射和其余零散项

- ~~`core/errno_map.h` 里的 `linux_errno_from_posix` 和 `linux_errno_from_win32` 移到宿主目录。~~ 已完成：`host/posix/errno_map.h`（`linux_errno_from_posix`，`host/posix`、`host/linux`、`host/darwin` 和 Linux、macOS 的 worker 用）和 `host/win32/errno_map.h`（`linux_errno_from_win32`、`linux_errno_from_wsa`，`host/win32` 和 Windows 的 worker 用）；`core/errno_map.h` 已删，`core/` 和单元测试只用 `core/linux_errno.h` 的 `LINUX_E*`。`tools/layout_known.txt` 里它的两条已删。
- `core/vfs.c` 的 2 处 `_WIN32`：读代码确认用途后，改为经 `Host` 的现有原语，或下沉到宿主目录。
- `core/ipc/sysvipc.c`：共享内存段的创建和附着改为调用 `HostIpc` 的两个原语（创建可跨进程共享的内存对象、按名字打开它）和 `HostMem` 的映射原语。Windows 用具名的文件映射对象实现。段的登记属于实例级，见阶段 7。
- ~~`core/linux.c:981` 用 `getenv("ELFRUN_FAKEROOT")` 决定有效 uid。~~ 已由凭据模型取代（15-credentials.md）：每个 worker 启动时调用 `kernel_identity_setup`（`--user`、`ELFRUN_USER`），`ELFRUN_FAKEROOT` 已删除。

## 6.3 Linux 宿主

**前置探针（闸门）。** 先确认下面三件事，任何一件不成立就停下来报告，本步骤降级为"只编译 `core/` 和跑单元测试"（阶段 0.8 已经做到）：

| 要确认的事 | 方法 |
| --- | --- |
| aarch64 影子引擎能在 Linux aarch64 上运行 | 翻译器保留 x18 作为线程状态指针。Linux 的 AAPCS64 允许平台保留 x18，但宿主的 libc 和编译器必须不使用它。用 `-ffixed-x18` 编译整个 worker，并确认静态链接的 libc 不触碰 x18 |
| x86-64 影子引擎的每线程指针不依赖 Windows 的 TEB | 已完成：GS 基址指向线程块的约定（`arch/x86_64/shadow_abi.h` 的 `X86_THREAD_BLOCK_*`），Linux 用 `arch_prctl(ARCH_SET_GS)` 指向 `LinuxGuestThread`；`tests/linux/run.sh` 在两个引擎下跑同一组程序 |
| 写监视可以用 `mprotect` 加 `SIGSEGV` 实现 | 与 Darwin 的做法相同 |

**做什么。**

1. `host/linux/` 实现 `Host` 接口族。`HostClock`、`HostThread`、`HostNet`、`HostEvents` 大部分与 Darwin 共用 `host/posix/`；`HostMem` 用 `mmap`、`mprotect`、`madvise`；`HostProc` 用 `fork`、`waitpid`。
2. 文件系统用 `host/posix/` 的目录文件系统：`KernelFsOps` 的每个函数是对 `openat`、`fstatat` 等的包装，根是一个目录 fd，用 `openat2` 的 `RESOLVE_IN_ROOT` 把解析限制在 rootfs 之内（内核低于 5.6 时退回逐级解析）。
3. `worker/main.c`（阶段 5.3 产出）加上 Linux 的装配。不做沙箱和 launcher：Linux 宿主的用途是开发和验证，不是产品。这一点写进 `runtime/README.md`。
4. `tests/elf-runtime/suite.py` 增加 `--backend linux-runtime`。
5. CI 的 `check` 任务增加：在 Linux 上跑回归套件和 gVisor 测试。x86-64 的 CI 机器跑 x86-64 guest；aarch64 guest 需要 aarch64 的 CI 机器，没有的话只在本地跑。

**提前完成的部分：Linux x86-64 worker。** Linux 宿主是让回归套件进 CI 的前提，所以 x86-64 的这一半在阶段 2 之前先做了，放在 `linux/`（与 `macos/`、`windows/` 平级；阶段 5 统一整理三个 worker 时再归入 `worker/` 和 `engine/`）。

| 部分 | 文件 | 做法 |
| --- | --- | --- |
| 执行 | `linux/shadow.c`，`engine/shadow/` | 影子引擎（05-engine.md；AOT 模式已退役）。翻译器在 `syscall` 处结束块，经跳板交给 `linux_x86_64_syscall`。早先的原地引擎（Syscall User Dispatch + FSGSBASE）已退役，理由和测量见 05-engine.md |
| 线程指针 | 同上 | FS 基址留给宿主，guest 的 FS 基址在 `X86ThreadState` 里，翻译后的代码从那里读。GS 基址指向线程块 `LinuxGuestThread`，形状同 Windows TEB |
| 地址空间 | `linux/memory.c`，`core/mm/mm.c` 的 `mm_record_*`、`mm_find_free` | guest 地址就是宿主地址。宿主先改映射，再把结果记进 `GuestMemory`；区域记账是宿主无关的，有单元测试（`tests/core/test_mm.c`），以后 Windows 的 `memory.c` 也可以改用它。布局同 Linux：栈在顶端，PIE 主程序在 2/3 处，`brk` 在它上方增长，其他映射自顶向下 |
| 进程 | `linux/worker.c` | `GuestHost` 的实现。标准流和管道是宿主描述符，阻塞调用（读写、futex、睡眠）把 guest 的指针直接交给宿主内核：地址相同，坏指针由宿主内核报 `EFAULT`，与 Linux 一致 |
| 验证 | `tests/linux/run.sh`，`check_build.sh` 的检查 L | 同一个测试程序编成 `ET_EXEC` 和静态 PIE，先在宿主内核上原生运行确认预期就是 Linux 的行为，再经 worker 运行 |

**根文件系统和动态链接（已完成）。** 第 2 条的目录文件系统是 `host/posix/dir_fs.c`，打开的宿主文件是 `host/posix/host_file.c`（`KernelFileOps`）；Linux 与 macOS 共用，现在只有 Linux worker 用它。没有用 `openat2` 的 `RESOLVE_IN_ROOT`：macOS 没有它，而且它把绝对符号链接解析到宿主目录本身，与挂载表无关。解析逐级进行：目录描述符组成栈，`..` 出栈而不问宿主，符号链接由这里读出展开，绝对目标回到根；起点被宿主移出根之外时，往上走之前先确认它仍在根内。根就是宿主 `/` 时不做逐级解析，整个路径交给宿主。

worker 的装配：`ELFRUN_ROOT`（默认 `/`）挂在 `/`，`/proc`、`/dev`、`/sys` 是 core 的虚拟文件系统，宿主 `/dev` 作 devfs 的后备，etc 默认文件作 `/` 的后备（rootfs 里没有 `resolv.conf` 时）。所有文件 syscall 经 `core/sys_file.c`（`GuestHost.kernel_files`），worker 不再处理任何文件操作。程序和 `PT_INTERP` 指名的解释器都经挂载表读入，解释器的基址经 `AT_BASE` 交给它，AOT 模式下两个镜像都预翻译并缓存。`tests/linux/run.sh` 用宿主的 glibc 动态链接程序（smoke、`/bin/echo`、`/bin/ls`）、受限根和可选的 Alpine minirootfs（`VMIA_TEST_ROOTFS`）验证。

**线程、`fork`、`vfork`、`execve`（已完成）。** 标志校验和参数顺序在 `core/task/sys_task.c`（`kernel_clone_decode`，两个架构共用，Windows worker 也改用它），`*_SETTID` 的写入在 `core/linux.c`；`execve` 要运行什么在 `core/task/sys_exec.c`（经挂载表打开、执行权限、Linux 规则的 `#!`、拷出 argv 和 envp；macOS 的 `parse_shebang` 改用同一个 `kernel_exec_shebang`）。worker 这边：

- 线程：每个 guest 线程一个 pthread，调度栈在线程自己的栈帧里；引擎接口是 `attach`、`clone`、`enter`、`detach`（`linux/engine.h`）。进程锁兼作新线程的起跑闸门：`clone` 返回之前子线程不运行 guest 代码。最后一个线程退出时进程退出。
- 地址空间：`LinuxAddressSpace` 带读写锁。改映射的函数在写锁下把宿主映射和 `GuestMemory` 一起改完；引擎在另一个线程上翻译代码时持读锁（`X86ShadowHost.lock_memory`，与 Windows 的 `memory_lock` 同一个模型）。
- `fork`：宿主 `fork`，引擎锁经 `pthread_atfork` 保持一致。
- `vfork`：子进程在父进程的线程和内存里运行。父进程的寄存器（`GuestAbi.context_save`，含向量状态）、fd 表副本、信号处置和掩码由 `core/task/vfork.c` 保存和恢复，worker 自己只存宿主那一份（当前目录、umask、`clear_child_tid`）；子进程 `execve`（准备成功之后）或退出时 worker 才真正 `fork`，新进程继续作子进程，原进程恢复父进程的状态，`vfork` 返回子进程的 pid。`posix_spawn` 因此能报告子进程里 `execve` 的错误。
- `execve`：`linux/program.c` 分两步，准备（规划 ELF、读解释器，不改进程）和安装（栈、镜像、`brk`、vDSO、初始栈）；之间 worker 清空 guest 内存、关闭 close-on-exec、把已处理的信号复位为默认。`/proc/self/exe` 是指向可执行文件打开描述的魔术链接。新程序准备好之后，进程的其他线程先结束（`kernel_exec_end_threads`，如 Linux 的 `de_thread`）：它是 `kernel_signal_stop_others(task, KERNEL_STOP_END)`（core/task/sys_signal.h），与快照的冻结（`KERNEL_STOP_PARK`，见 11-snapshot.md）共用标记、经 `HostThread.interrupt` 打断、放锁等待、每 10 ms 再打断和离开线程表时的唤醒；worker 只在线程到达内核时（分发器的 `GUEST_EXIT_THREAD` 或引擎的安全点）结束被标记的线程。

还没有做的：guest 信号投递（信号帧在 `abi/` 里，阶段 2.5）；其余见 90-known-defects.md。这些都只改 `linux/`，`core/` 的改动只有缺陷修复。

**没有原地执行引擎。** 原地执行在所有宿主上退役（[01-engines.md](01-engines.md)），Linux aarch64 宿主同样只用影子引擎。

**完成标准。**

- `grep -rn '_WIN32\|__APPLE__\|__linux__' runtime/core/ runtime/abi/` 无结果。
- 检查 A 没有已知失败的文件，`core/` 全部文件零警告。
- Linux 宿主上回归套件的失败名单写进 `BASELINE.md`，并且与 macOS 的失败名单逐项对比，差异都有解释。
- 加 Linux 宿主的过程中，`core/` 和 `abi/` 的改动只有缺陷修复。如果为了适配 Linux 宿主改了这两层的接口，在提交说明里写明改了什么、为什么原来的接口不够。

## 本阶段完成后的状态

- 运行时有三个宿主：Darwin、Win32、Linux。
- 整个回归套件可以在 CI 上运行。
