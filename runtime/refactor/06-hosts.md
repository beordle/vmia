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
- 宿主自己的 `AF_UNIX` 已经没有了：每个宿主的 `AF_UNIX` 都是实例的（`core/net/unix_socket.c`），`GuestSockets.local_path`、`local_inode` 和 `KernelHostNet.peer_owner` 删了。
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
3. `worker/main.c`（阶段 5.3 产出）加上 Linux 的装配。不做沙箱和 launcher：Linux 宿主当时的用途是开发和验证。（后来它成了与其他宿主同等的 `vmia`，见 [31-cli.md](31-cli.md)；它只跑可信程序。）这一点写进 `runtime/README.md`。
4. `tests/elf-runtime/suite.py` 增加 `--backend linux-runtime`。
5. CI 的 `check` 任务增加：在 Linux 上跑回归套件和 gVisor 测试。x86-64 的 CI 机器跑 x86-64 guest；aarch64 guest 需要 aarch64 的 CI 机器，没有的话只在本地跑。

**提前完成的部分：Linux x86-64 worker。** Linux 宿主是让回归套件进 CI 的前提，所以 x86-64 的这一半在阶段 2 之前先做了，放在 `linux/`（与 `macos/`、`windows/` 平级；阶段 5 统一整理三个 worker 时再归入 `worker/` 和 `engine/`）。

| 部分 | 文件 | 做法 |
| --- | --- | --- |
| 执行 | `linux/shadow.c`，`engine/shadow/` | 影子引擎（05-engine.md；AOT 模式已退役）。翻译器在 `syscall` 处结束块，经跳板交给 `linux_x86_64_syscall`。早先的原地引擎（Syscall User Dispatch + FSGSBASE）已退役，理由和测量见 05-engine.md |
| 线程指针 | 同上 | FS 基址留给宿主，guest 的 FS 基址在 `X86ThreadState` 里，翻译后的代码从那里读。GS 基址指向线程块 `LinuxGuestThread`，形状同 Windows TEB |
| 地址空间 | `linux/memory.c`，`core/mm/mm.c` 的 `mm_record_*`、`mm_find_free` | guest 地址就是宿主地址。宿主先改映射，再把结果记进 `GuestMemory`；区域记账是宿主无关的，有单元测试（`tests/core/test_mm.c`），以后 Windows 的 `memory.c` 也可以改用它。布局同 Linux：栈在顶端，PIE 主程序在 2/3 处，`brk` 在它上方增长，其他映射自顶向下 |
| 进程 | `linux/worker.c` | `Host.mem`、`Host.task` 的实现。标准流和管道是宿主描述符，阻塞调用（读写、futex、睡眠）把 guest 的指针直接交给宿主内核：地址相同，坏指针由宿主内核报 `EFAULT`，与 Linux 一致 |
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

### 6.3.1 Darwin 程序在 Linux worker 上（AArch64 和 x86-64 宿主）

core 的 Darwin personality（[48-personality.md](48-personality.md)）在 Linux worker 上由同一份代码运行，不按宿主架构分开：
`host/linux/program.c` 的 `install_darwin`（commpage、Darwin 初始栈）和 `worker/linux_x86_64.c` 的 `linux_darwin_host`、
`linux_activate_program`、`darwin_arena`；commpage、线程、Mach 中继和它的暂停见 48-personality.md 第 8 节。`/dev/console` 只在进程
成为 Darwin 进程后才有。Mach-O 只给 machine 是 AArch64 的进程（`prepare_program`）；x86-64 进程 `execve` 一个
Mach-O 得到 `ENOEXEC`。两种宿主只差执行它的引擎：

- AArch64 宿主：shadow 引擎。
- x86-64 宿主：`linux_cross_engine` 上的 `cross_guest_aarch64_darwin`（`worker/cross_guest.h`）。寄存器经
  `abi/aarch64/registers.h` 按地址交给 core，因为该 worker 包含的 `GuestContext` 是 x86-64 的。

`cross_guest_aarch64_darwin` 与 Linux 程序的 `cross_guest_aarch64` 的差别都在这张表里，Linux AArch64 guest 的语义不变：

- **指令**（`AArch64LiftOptions.darwin`）：PAC 指令只剥去签名、不验证；AMX（`arch/aarch64/amx.h`）的内存访问经 IR 的
  load 和 store，所以缺页是精确的，寄存器由 helper 改；半精度、DotProd、SHA3 与其余 AdvSIMD 由 `advsimd.c` 同一份代码
  按 `features` 计算。Linux 程序看见的 CPU 模型没有这些特性，得到 SIGILL。
- **数据地址的最高字节被忽略**（`CrossGuest.data_tags`）：回调和按页解析先去掉它。带标记的页在软件 TLB 里各有一项，
  所以带标记的访问同样走快路径、原子操作仍是宿主的原子操作；地址空间改变时按去掉标记的页号一并忘记
  （`ir_jit_set_data_tags`）。
- **翻译共享**：键里多一位 `CrossGuest.variant`，同一个文件被两种程序翻译时互不混用。第一个程序是 Darwin 的实例，
  同一个根下共用一个缓存文件（`linux_cross_engine_name_darwin`），因为代码几乎都来自 dyld 共享缓存。

**GPU。** Darwin guest 的 GPU 经宿主 Vulkan。驱动要在进 Landlock 之前打开，而那时还不知道程序是什么，所以只在
`--debug darwin-gpu`，或有 `--gui` 且根里有 `System/Library`（根是包时无从查看，也算）时打开（`darwin_gpu_wanted`），
并放行 Vulkan 驱动的只读路径和 `$VMIA_HOME/cache/vk`。后者是 worker 在状态目录里唯一可写的目录：编译好的着色器。
同一用户的实例共用它，一个被攻破的 worker 能写坏别的实例的着色器缓存；`--debug no-translation-cache` 不用它。
宿主只有软件渲染器时，驱动在这个进程里编译和运行着色器：`start_darwin_gpu` 给它两个默认值，`GALLIVM_PERF=nopt,no_quad_lod`
（少做优化，细节层次按像素组算）和，处理器多于 8 个时，`LP_NUM_THREADS=8`。它们是那个库的设置，不是 vmia 的：vmia 不读，
调用者环境里已有的值不动。效果没有在这里量过。

**验证。** `tests/linux/darwin_bare.c`（检查 L 的 `irjit-darwin-bare`，x86-64 宿主）是一个不需要任何 macOS 文件的 Mach-O：
系统调用与进位标志、fork 与 execve、信号帧、带标记地址、签名指针、`bsdthread_create`、AMX、半精度、点积和 `EOR3`。
同一检查的 `irjit-darwin-calls` 在这里跑 AArch64 宿主也跑的 `darwin_calls.c`。
半精度、DotProd 和 SHA3 另用 `tests/linux/cross_aarch64_simd.c` 的全部指令字核对过一次（让 Linux 程序也按 `darwin` 翻译的临时
构建，对照 `qemu-aarch64 -cpu neoverse-n1` 和 `-cpu max`，8.2 版）：两边都执行的指令字中只差标量半精度定点 `FCVTZS` 的
16 条，那里 qemu 把负结果符号扩展到了 32 位，架构要求高位为 0。`max` 有而这里没有的（RDM、FCMA、FHM、BF16、I8MM 等）得到
SIGILL。
没有 macOS 系统文件，动态链接的 macOS 程序、GUI 和 Vulkan 不在自动检查里。

**没有做的。** AMX 只有 load/store、extract 和部分乘加，未实现的操作码（MAC16、VECINT、VECFP、MATINT、MATFP、GENLUT）
是空操作；64 位 `CASP` 是两次 64 位比较交换，不是一次 128 位原子操作；在原进程里从 Linux 程序 `execve` 成 Darwin 程序
时，地址空间沿用 Linux 程序的 arena。

## 6.4 Darwin 宿主：macOS 和 iOS 共用一个（布局、清单、iOS worker）

**为什么写在这里而不是 22 号文档。** 22-single-process.md 讲"一个宿主进程里跑多个 guest 进程"的机制（窗口、进程内 fork 和 execve），iOS 只是用它；这一节讲宿主层怎样分：哪些代码是 Darwin 的、哪些只因为 macOS 能建进程才存在、iOS worker 由什么拼成。这是本阶段"宿主层"的事。

### 6.4.1 布局（已定）

- **只有一个 Darwin 宿主 `host/darwin/`**，macOS 和 iOS 共用，没有 `host/ios/` 或 `host/darwin_ios/` 的副本。两者的差别不是平台，而是宿主**能做什么**。
- **能力在运行时决定**（`host/darwin/host_abilities.h`，`DarwinHostAbilities`），与 [32-no-jit.md](32-no-jit.md) 第 4.1 节"能不能生成代码"同一个思路：
  - `create_processes`：能建宿主进程（宿主 fork、supervisor、spawn worker）。macOS worker 能，iOS worker 不能；不能时每个 guest 进程都在本宿主进程里（`core/task/inprocess.h`），实例的服务是本进程的一个线程（`instance_service_start`）。所有宿主 fork 的入口（`fork_guest`、vfork 子进程 execve 的 `fork_inline_exec`、`fork_host_child`）先问它，不能就是 `ENOSYS`。
  - `generate_code`：能映射可写后再执行的内存（`MAP_JIT`）。默认探测一次（`darwin_host_probe_code`：一个匿名 `MAP_JIT` 映射是否成功）。不能时 `fixed_native.c` 给引擎的 `AArch64ShadowHost` 没有 `allocate_code`、`release_code`、`write_code`、`patch_code`——正是 32 号文档选线程化层的那一处。引擎这时选线程化层（32 号文档 M1，已进引擎）；共享的代码 bank 不开（线程化层还不共享，M4）。
  - `owns_process`：worker 的宿主进程就是实例的，实例结束时 `_exit`。iOS worker 是 app 里的库，不是：实例的结束（根进程退出、致命停止、信号的默认动作）经 `darwin_host_end` 交给嵌入者的钩子，调用的线程从此等待；默认动作不再向宿主进程 `raise` 信号（那会杀掉或停住 app），停止信号什么都不停。
  - worker 在 `darwin_guest_init` 之前声明一次（`darwin_host_set_abilities`）；不声明就是 macOS worker 的值（能建进程、拥有进程、代码生成按探测）。
- **编译期条件只用在 iOS SDK 根本没有的接口上，集中在一处**：`pthread_jit_write_protect_np`（iOS SDK 标为不可用）只出现在 `host_abilities.c` 的 `darwin_jit_write_protect` 里，`#if TARGET_OS_OSX`。整个 Darwin 宿主没有别的 `TARGET_OS_*`。
- **sources.txt**：`[macos-guest]` 改名 `[darwin-guest]`（两个 macOS worker 和 iOS worker 都要它）；`[macos-worker]` 拆成 `[darwin-aarch64]`（`fixed_native.c`、`shadow_share.c` 和两个 AArch64 worker 共用的 `aarch64_guest.c`）、`[macos-worker]`（`worker/darwin_aarch64.c`）、`[ios-worker]`（`worker/ios_aarch64.c`）。新目标 `ios-aarch64-worker`：`core abi host-darwin darwin-guest-services abi-aarch64 arch-aarch64 shadow-common shadow-share shadow-aarch64 darwin-guest darwin-aarch64 ios-worker`，一个 app 链接的静态库。比最初的设想多 `darwin-guest-services`（`darwin_guest.c` 调用的随机数和时钟）和 `darwin-aarch64`（引擎的宿主），macOS 的 AArch64 worker 也要这两段。`[macos-launcher]`（launcher、supervisor、spawn）不在 iOS 目标里。
- **实例的服务是一个部分，两种传输**（`host/darwin/instance_service.{h,c}`，从 `instance_serve` 里拆出）：sandbox 里的 worker 在 broker 通道上要的东西——宿主目录（`rootfs.h`）、Unix socket 的名字（`local_namespace.h`）、jobs（`instance_jobs.h`：共享记录、终端、串口、hold、经代理的连接）。macOS 的 supervisor 在自己的进程里提供它，旁边是它 spawn 的 worker；iOS worker 在自己进程的一个线程里提供它，用同一个通道、同样的消息，所以 `darwin_guest.c` 不分两种情况。这就是 Darwin 上的"进程内 broker"（13-broker.md 第 13 节的线程传输；Darwin 的 broker 是 `InstanceJobs`，不是 core 的 `KernelBroker`）。代价是 iOS 上每个文件操作多一次进程内的 socket 往返；以后可以在不建进程的宿主上让 `darwin_guest.c` 直接挂 `DirFs`（Linux worker 的做法），那是性能工作，不是正确性。服务原来自己读的设置改为参数：代理（`instance_jobs_init` 的 `egress`；macOS 的 supervisor 自己读 `ELFRUN_EGRESS`、`VMIA_PROXY`）、socket 名字的目录（`local_namespace_init` 的 `base`）、`/tmp`（`rootfs_init` 已有的 `scratch`）。

### 6.4.2 清单：只因为 macOS 能建进程才存在的调用

按调用点列出。"共用"：两个宿主走同一条路径；"仅 macOS"：只有能建进程（有宿主子进程、有 supervisor）时才走到，iOS 上由能力挡住或根本不在 iOS 目标里；"iOS 要替代"：iOS 上需要另一种做法，还没做；"编译期"：iOS SDK 没有的接口。

| 调用 | 位置 | 归类 | 说明 |
| --- | --- | --- | --- |
| `fork()` | `darwin_guest.c` `fork_host_child`（`fork_guest`、`fork_inline_exec` 用） | 仅 macOS | `create_processes` 挡住（`ENOSYS`）；iOS 上 fork 和 vfork 子进程的 execve 总是进程内的（`kernel_inprocess_fork`、`_exec`；iOS worker 总是打开它） |
| `waitpid`、`waitid`、`EVFILT_PROC` 看宿主子进程 | `darwin_guest.c` "Host children"（`collect_host_children`、`collect_child_jobs`、`watch_host_child`） | 仅 macOS | 只有宿主 fork 才有宿主子进程；iOS 上表是空的 |
| fork 子进程里的 `_exit`（等闸门失败、装入失败）、`signals_after_fork` | `darwin_guest.c` | 仅 macOS | 只在宿主 fork 的子进程里运行 |
| `before_fork`、`after_fork`、`fixed_native_fork_child`（`MAP_JIT` 不跨 fork） | `fixed_native.c` | 仅 macOS | 同上 |
| 宿主的 `execve` | 无 | — | guest 的 execve 总是 core 的：`replace_program`（同进程）或 `kernel_inprocess_exec` |
| `posix_spawn`（worker） | `process.c` `worker_spawn` | 仅 macOS | `[macos-launcher]`，不在 iOS 目标里 |
| supervisor 的 `fork()`、`kill(-pid)`、`waitpid`、`waitid` | `instance.c`（`instance_private_start`、`terminate_members`、`reap_finished`） | 仅 macOS | 同上；服务部分已拆到 `instance_service.c` |
| launcher | `launcher.c` | 仅 macOS | 同上 |
| `kill(host, 0)`（宿主进程是否还在） | `instance_shared.c` `alive` | 共用 | 先比 `getpid()`；iOS 上只有自己，走不到 `kill` |
| 成员结束的 `EVFILT_PROC` | `instance_jobs.c` `register_process` | 共用 | iOS 上只登记自己（`instance_service_start(getpid())`），不会触发 |
| `sysctl(KERN_PROC_PID)`、`proc_pid_rusage`（宿主子进程的起始时间、CPU 时间） | `instance_jobs.c` `native_child`、`child_cpu_times`（`JOB_FORK`、`JOB_WAIT_USAGE`） | 仅 macOS；编译期风险 | 只对宿主子进程。`<libproc.h>` 据我们所知不在 iOS SDK 里；zig 带的是 macOS 的头，这里能编译不代表真 iOS SDK 能。到时把这两个函数挪到 `[macos-launcher]` 一侧（只有 supervisor 需要），**没有验证** |
| `posix_openpt`、`grantpt`、`unlockpt`（guest 打开 `/dev/ptmx`） | `instance_jobs.c` `open_master`（`JOB_TTY_OPEN`），`darwin_file.c` 的 `JOB_TTY_*` | iOS 要替代 | iOS 的 sandbox 是否允许 app 打开伪终端没有验证；不允许时 guest 的 `/dev/ptmx`、`openpty`、`script`、`ssh -t` 要 core 里的伪终端（像 Linux worker 那样由 core 做行规程，`kernel_terminal_typed`） |
| `posix_openpt`（worker 给 guest 的标准流） | `worker/ios_aarch64.c` `open_terminal` | 运行时决定 | 能打开就是终端，否则三条管道（没有 termios、`TIOCGWINSZ`；`vmia_ios_set_terminal_size` 回 `ENOTTY`） |
| `raise(host)`（信号的默认动作） | `darwin_guest.c` `default_action` | 仅 macOS | `owns_process` 挡住：iOS 上是 `darwin_host_end(128+信号)`，停止信号不停 |
| 根进程结束时的 `_exit` | `fixed_native.c`（`exit_thread`、`exit_group`、`fatal_guest_stop`、`terminate_by_signal`、`run_main`、`enter_thread`、快照发布后），`aarch64_guest.c` `replace_program` | 共用 | 全部经 `darwin_host_end` |
| 捕获全部宿主信号；`SIGSEGV`、`SIGBUS`、`SIGILL`、`SIGTRAP` 的处理函数；`SIGURG` 踢线程 | `darwin_guest.c`、`fixed_native.c` | 共用 | 在 app 里这些是整个进程的，外壳要知道（6.4.5） |
| `mmap(MAP_JIT)` | `fixed_native.c` `allocate_code` | 仅 macOS | `generate_code` 挡住；iOS 要线程化层（32 号文档 M1） |
| `pthread_jit_write_protect_np` | `host_abilities.c`（原来 `fixed_native.c` 五处和 `jit_publish.h`） | 编译期 | iOS SDK 标为不可用；唯一的 `#if TARGET_OS_OSX` |
| `sys_icache_invalidate` | `fixed_native.c`、`shadow_share.c`、`jit_publish.h` | 共用 | iOS 有；只在写代码时调用 |
| `mach_make_memory_entry_64` 加可执行、可写两个别名 | `shadow_share.c`（`--debug shadow-share=auto|dual|jit|off`） | 仅 macOS | 共享的是代码银行，要 `generate_code`；iOS 上该共享的是线程化数组（数据），32 号文档第 4.3 节 |
| `mach_vm_map`、`mach_vm_remap`、`mach_vm_deallocate`、`mach_vm_read_overwrite`、`mach_vm_copy`（都是 `mach_task_self()`） | `window_memory.c`、`fixed_native.c` | 共用 | 只对自己的任务，没有 `task_for_pid` 或别的任务端口。zig 的头里没有 `<mach/mach_vm.h>`，用的是 `tools/macos-sdk-stubs` 的声明；iOS SDK 是否声明没有验证（`vm_*` 的同名函数在 arm64 上等价） |
| 分块窗口的保留（`darwin_space_init_chunked`；iOS worker 的 arena 8 GiB） | `window_memory.c`、`worker/ios_aarch64.c` | 共用；iOS 要权限 | app 的虚拟地址空间比 Mac 进程小得多：要 `com.apple.developer.kernel.extended-virtual-addressing`；arena 的合适大小要在设备上量 |
| `__ulock_wait2`、`__ulock_wake`（私有接口） | `darwin_guest.c`（进程的信号事件） | iOS 要替代 | App Store 不收私有符号；换成 `os_sync_wait_on_address`（iOS 17.4、macOS 14.4；`instance_shared.c` 已经在用）。没有做 |
| `sysctlbyname("hw.ncpu"、"hw.memsize"、"kern.clockrate")` | `fixed_native.c`、`host/posix/host_socket.c` | 共用 | iOS 允许 |
| `sysctl.proc_translated`、`mach_vm_region_recurse` 等 | `shadow_x86_64.c`、`memory_x86_64.c` | 仅 macOS | x86-64（Rosetta）worker，不在 iOS 目标里 |
| `/private/tmp/elfrun-tmp.XXXXXX`（guest 的 `/tmp`） | `rootfs.c` | 共用，路径由调用者给 | iOS worker 给 `<state_dir>/tmp` |
| `/private/tmp/elfrun-run.XXXXXX`（控制 socket） | `instance.c` | 仅 macOS | — |
| `confstr(_CS_DARWIN_USER_TEMP_DIR)`（memfd 的文件）、`TMPDIR` | `darwin_guest.c`、`host/posix/host_memory.c` | 共用 | iOS 上都是容器的 `tmp/` |
| IOKit（串口枚举）、串口 | `serial_discovery.c`、`serial_control.c`（打开与认端口在 `host/posix/serial.c`，与 Linux 共用） | 仅 macOS | iOS worker 拒绝串口；`serial_control.c` 在 `[darwin-guest]` 里，但 iOS 上没有端口 |
| sandbox 的 entitlements（`sandbox.plist`、`codesign`） | `build.sh` | 仅 macOS | iOS 的签名和权限是 app 外壳的 |
| `getenv("ELFRUN_*")` | `fixed_native.c`、`rootfs.c`、`core/trace.c`、`darwin_guest.c` | 共用 | iOS worker 不设，取默认值；`darwin_guest_set_settings` 给出流和网络设置后，`darwin_guest.c` 不再读环境。其余调试开关等 macOS 的命令行改用 RunSpec 时（31-cli.md）一起换 |

macOS 的 `worker_spawn` 在调用 `posix_spawn` 时把缺失的宿主标准流接到
`/dev/null`。宿主运行时随后可能创建 tmpfs 文件，若 0–2 号描述符空缺，
文件会占用标准流编号，诊断输出便可能写坏共享内存。来宾会看到这些流
指向 `/dev/null`。`darwin_worker_stdio.c` 在旧实现上返回 2，在新实现上
返回 0；完整系统中的功能标记表可用 `darwin_featureflags_shm.c` 只读检查。

### 6.4.3 iOS worker（`worker/ios_aarch64.{h,c}`，只编译过）

从一个 RunSpec 在 app 自己的进程里拼出实例，没有 launcher、没有 supervisor、不建进程、不读环境：

- 内存：只有分块窗口（`darwin_space_init_chunked`），每个 guest 进程一个窗口；fork 和 vfork 子进程的 execve 总是进程内的（`aarch64_guest_start_inprocess`）。
- 实例的服务：`instance_service_init` 加 `instance_service_start(getpid())`，一个阻塞了全部宿主信号的线程；worker 用通道的另一端，和 macOS worker 用 fd 3 一样。
- 标准流：`--tty` 且运行时 `posix_openpt` 成功时是终端（replica 的三个描述符给 guest，master 给外壳），否则三条管道。`darwin_guest_set_settings` 把它们和 egress、DNS 规则交给内核层。
- 结束：`darwin_host_end` 的钩子记下状态；读输出的线程把剩下的输出读完后调 `exited`。
- 两个 AArch64 worker 共用的部分（引擎在内核层眼中的样子、进程内操作、第一个程序）移到了 `host/darwin/aarch64_guest.{h,c}`；macOS worker 只剩它自己的：supervisor 给的描述符、从环境读的设置、窗口和宿主 fork 的选择、快照。
- 给外壳的 C 接口（`worker/ios_aarch64.h`；`runtime/` 里没有 Objective-C 或 Swift）：`vmia_ios_start`（RunSpec 加回调，第一个程序装好后返回）、`vmia_ios_write`、`vmia_ios_close_input`、`vmia_ios_set_terminal_size`（`TIOCSWINSZ` 加 `SIGWINCH`，经 `darwin_guest_terminal_signal`）、`vmia_ios_signal`、`vmia_ios_stop`（SIGKILL）、`vmia_ios_wait`；输出和结束经 `VmiaIosCallbacks`。
- 从 RunSpec 取：`--root`（只读与否）、`--upper`、`-v`（与 macOS 同一张挂载表，31-cli.md"挂载"）、`-w`、程序和参数、`-e`（没有调用者的环境可传；有终端时给 `TERM`）、`--user`、`--egress`、`--dns`、`--tty`、`state_dir`（容器里的短路径）。拒绝其余（`--cpu`、快照、`-p`、显示、音频、串口、`--trace`、`--debug`、`--name`），各有一句原因。
- 代码生成：能力按探测。设备上没有 `MAP_JIT`，引擎走线程化层（32 号文档 M1）；安全点、快照恢复和跨单元分派的进展见 32 号文档 M2。模拟器里 `MAP_JIT` 可能可用，那时走今天的 JIT。

### Darwin 的锁

macOS 的两个 worker（AArch64 和 Rosetta 下的 x86-64）和 iOS worker 都用 core 的 `KERNEL_LOCKS_FINE`，和其他 worker 是同一个模型（`core/event/kernel_lock.h`，现在是唯一的模型）。原来的一把进程锁（worker 建、传给 `darwin_guest_init` 和 `fixed_native_run`，每个系统调用从头到尾持有，`fixed_native.c` 里它同时是引擎锁）删了。

- **系统调用。** 分发器按 `core/syscall_table.c` 的类别拿锁，worker 在 `kernel_syscall_exit` 之后 `kernel_lock_release`。`fixed_native.c` 自己应答的几个调用自己拿：clone（线程和进程内 fork）按 ALL，`get_robust_list`、`sched_getaffinity`（线程表）按 SIGNAL，`sysinfo` 按 MM_READ。线程结束时放掉调用的锁、拿 SIGNAL（线程表、进程的线程数），再 `exit_thread`。vfork 子进程结束（退出、execve、被信号杀死）时把锁扩成 ALL（`kernel_lock_widen`），和 Linux worker 的 `end_killed_vfork` 一样。
- **睡眠。** `darwin_guest.c` 的每个睡眠（socket、管道、futex、等子进程、vfork 子进程 exec 的等待）都经 `kernel_block_hooks` 或 `kernel_block_begin_current/end_current`，`guest_futex.c` 不再收锁参数。
- **`darwin_guest.c` 自己的锁**，都是叶子，在 core 的锁之后拿：`children_lock`（宿主子进程表和子进程事件）、`threads_lock`（线程链表；改链表还要 SIGNAL，读它找信号接收者只要 `threads_lock`）、`limits_lock`（`setrlimit` 的交换）。顺序是 core → `children_lock` → `threads_lock`。宿主 fork 时 fork 的线程持有调用的 ALL，再拿 `children_lock`、`threads_lock` 跨过 `fork`；子进程里重建它们，并由 `kernel_locks_after_fork` 重建 core 的锁、拿回 fork 调用持有的那些。中继线程投递子进程的信号时按进程拿 SIGNAL（一个临时 `KernelTask` 记录），`darwin_guest_process_free` 等中继放下这个进程（`relaying`）。`instance_shared.c` 的导入有自己的锁（`import_lock`），fork 子进程里重建。
- **引擎的锁。** `darwin_guest.c` 不拿引擎的锁。x86-64 引擎读 guest 代码时拿 `mm` 的读侧（`lock_memory`；线程已持有 `KERNEL_HELD_MEMORY` 时不拿），引擎状态在它自己的锁下。AArch64 引擎的宿主锁（`AArch64ShadowHost.lock`，`fixed_native.c` 的 `lock_engine`）是 `mm` 的读侧（同样，已持有地址空间时不拿）再加 `engine.lock`（公平互斥锁）。`engine.lock` 是叶子：在 core 的锁之后拿，持有它时不拿 core 的锁。只碰引擎状态、不读 guest 内存的地方（线程挂上和结束、`aarch64_shadow_reset`、结束的进程的引擎空间）只拿 `engine.lock`（`lock_engine_state`），因为调用者可能持有那个地址空间 `mm` 的写侧。等别的线程翻译（`AArch64ShadowHost.wait`）时整个宿主锁都放掉，`mm` 的读侧也放：留着它会挡住一个写者，而正在翻译的线程发布前要重新拿 `mm`，排在那个写者后面。
- **安全点。** 引擎的两个入口（`aarch64_shadow_handle_async_signal`、`aarch64_shadow_handle_trap` 的信号路径）先在宿主锁下离开翻译代码（推迟的故障在这里算出 guest 地址），放掉宿主锁，把寄存器和故障交给 `AArch64ShadowHost.safe_point`：宿主在那里调用 core 的 `kernel_thread_safe_point`（`core/task/guest_thread.h`），由它拿 SIGNAL 类的锁投递信号、引发故障、为快照停驻、结束被结束的线程；回来后再拿宿主锁回到翻译代码。引擎自己不再碰内核的锁和信号。原来它们在宿主锁下做这些：`engine.lock` 是叶子以后不能这样，冻结时停在 `kernel_signal_park` 里的线程会一直挡住引擎。Windows ARM64 的引擎适配层（`host/win32/shadow_aarch64.c`）用的是同一个形状，见 6.5。
- **引擎钩子。** `ExecHooks` 的四个（`invalidate`、`copy_out`、`host_block`、`host_unblock`）和写作用域（`host_enter`、`host_leave`）原来靠调用者持有进程锁，现在 `fixed_native.c` 在调用引擎前拿宿主锁。宿主信号处理里的写监视故障也一样。

**ARM64 Shadow 的线程退出。** 来宾在系统调用中结束线程时，宿主正在引擎分配的
调度栈上运行。macOS 上实测，`pthread_join` 成功后，退出中的宿主线程仍可能
执行最后的清理代码。如果此时释放调度栈并交给下一条线程，两条线程就可能同时
使用同一片地址。2026-12-13 在 M1 Max 上用临时探针在 join 后立即查看线程状态，
两轮各统计前 5888 和 12032 次回收，旧版分别有 3 和 1 次仍在调度栈上，修改后均为 0。
没有读取到寄存器的样本不能说明线程是否仍在运行。

`fn_thread_start` 在原生 pthread 栈上保留返回点。客体线程摘除并释放内核锁后，
通过 `siglongjmp` 回到这个线程自己的入口帧，保留运行时信号掩码。普通线程在
原生栈上登记回收并正常返回，进程首线程仍由进程释放路径登记。只有 join 成功后
才释放线程状态和两块栈。worker 初始线程及 fork 后留存的线程不进入 join 队列。
检查 I 的 `darwin_thread_exit.c` 在原生和 Shadow 上连续创建、汇合 64 批短线程，
逐个核对返回值，并由 `darwin_concurrent.py` 检查超时和退出期间的故障记录。
压力用例不能保证复现这一竞争。iOS 只做了编译检查。

**锁竞争回归。** 检查 I 的 `darwin_engine_contention.c` 在 macOS 原生和 AArch64 Shadow
中启动四个并发读取线程，主线程在只读、读写之间切换同一页 256 次。读取线程
检查映射内容并调用 `fstat` 反复进出引擎。全部线程必须按时退出，最终可写，测试
不按机器速度设性能阈值。2026-12-13 在 M1 Max 上实测，另覆盖 kevent 与并发
mprotect、子进程退出、信号投递和映射变化。未在 iOS 与 Windows 上运行本次回归。

跟踪显示，写者等待的部分时段与其他线程从拿到地址空间读锁到离开引擎的时段重叠。
试过在引擎互斥锁忙时释放读锁后重试，以及仅使用宿主默认互斥策略。各方案在应用或
并发回归中出现耗时回升，因此保留原有的锁顺序、写者优先和公平互斥策略。

**写锁长尾。** 2026-12-13 在 M1 Max 上用临时探针跟踪六次桌面应用 Helper 启动。
对每次 `mprotect`，按同一把锁匹配写者进入等待、最后一个读者准备唤醒和写者拿到锁的时刻。
33 次至少 100 µs 的等待共 33.94 ms，其中 27.97 ms 与最后一个读者从调用
`pthread_mutex_unlock(&engine.lock)` 前到释放地址空间读锁并准备唤醒的区间重叠。
只计到引擎互斥锁解锁前会漏掉这段时间。唤醒到写者拿锁共 0.33 ms。探针不能区分
宿主互斥锁交接和这期间读者被抢占的时间。

试过在引擎解锁前释放读锁，应用中写锁累计等待的中位数从 9.66 ms 降到 0.67 ms，
但四读一写的 256 次切换中位数从 2.87 ms 升到 7.62 ms（原生 0.37 ms）。
限制为没有等待者、或仅剩自己一个读者时才提前释放也未取得稳定收益。保留原释放顺序。
用 `tests/perf/darwin_engine.py` 在同机交替跑原生、基线和候选构建，复核批内平均和
单次调用 P99。该脚本记录整个调用，不能直接量出内部写锁等待。

### macOS 宿主窗口与文件代理调度

`--gui=host` 下，分片文件服务要响应来宾主线程的同步请求。私有实例的管理进程
和初始 worker 在宿主没有指定角色时请求普通应用角色（`TASK_DEFAULT_APPLICATION`），
不声明前台身份。文件服务线程以 `QOS_CLASS_USER_INITIATED` 创建。只有线程属性的
QoS 提示时，命令行进程的实际优先级仍可能停在 31。其他 GUI 模式、非 GUI 实例
和 iOS 的文件服务沿用默认属性。角色或优先级请求失败时仍按原方式启动。

在本机 Apple Silicon 上，fork 后的子线程可读到父线程的 QoS 或 pthread 请求值，
但内核重新按 31 调度。宿主窗口实例中，子进程在重建引擎前，只为存活的普通分时
线程从默认 31 请求与文件服务相当的 37。下次 fork 即使线程库仍记着 37，也要
重新提交。保留其他策略和优先级，不修改来宾的调度接口。这个请求对该主线程持续有效，
没有按窗口焦点调整。31 和 37 是本机观察的 Darwin 值，其他内核版本的映射未验证。

检查 I 的 `darwin_gui_qos.c` 验证非默认分时优先级不变，并在第二次 fork 后直接核对
内核基础优先级。该回归不使用负载或耗时作为通过条件。

### Mach 消息与子进程事件

macOS 的唤醒线程同时处理信号、共享管道、Mach 消息和子进程事件。`KernelInstanceShared`
首页带有管理进程在成员退出时单调递增的 `death_epoch`，中继平时只无锁原子读取该版本号，
仅当 `death_epoch` 前进或本进程刚刚通过 `kqueue` 收到直系宿主子进程退出（`host_exits_seen`
前进）时才向管理进程导入退出状态，避免高频消息或 250 毫秒空闲唤醒期间反复向管理进程同步查询
`JOB_INSTANCE_DEATH_EPOCH`；仅当仍存在存活直系宿主子进程时才以 1 毫秒合并本地 `waitid`
停顿/继续扫描（若因合并跳过则下一次最多等 1 毫秒补查）。空闲时保持原来的等待周期。
宿主 kqueue 收到退出事件后清除扫描期限并唤醒本进程。显式 `wait4`/`waitid` 等待仍会同步向管理进程触发一次
`JOB_INSTANCE_DEATH_EPOCH` 校验，退出码和 CPU 时间仍由管理进程确认。

短消息优先复用刚释放的共享槽。分配器仍在锁内确认槽位空闲，队列仍按优先级和
入队序号选择消息。这样深度为一的往返不会依次触碰 4096 个不同的载荷区。
通知列表只初始化计数和标志，每次追加都完整写入一项。只有计数范围内的项可读。

每个进程在共享门铃里留一个直接等待位置。单个已导出接收端口的首位等待者可以
在这里登记通道句柄，登记后在 ABI 锁内复查队列。异进程发送方发布消息后，只有
目标 PID 和完整通道句柄（含代次编号）都匹配，才把等待位置从句柄改为 `UINT32_MAX`，并
唤醒接收线程。该线程重新取得 ABI 锁后释放位置并执行原有的消息导入和端口检查。
保留已通知状态直到退出等待，可以避免第二个等待者把值改回同一个句柄而丢掉唤醒。
本地消息、端口销毁和任务中断仍使用原阻塞器的回调结束等待。

直接等待只尝试一次，最迟在 100 毫秒或原截止时间复查，避免宿主信号恰好在睡眠前
到达时无限等待。后续等待、端口集、其他等待者和不支持共享字等待的宿主沿用中继。
`test_wake` 覆盖提前通知、重复通知、通道不匹配、超时和中断。`test_channel` 覆盖
交替使用两个通道时的槽位复用和顺序。

分析接收耗时时，分别统计首次通知前的等待、通知后恢复和重新取得 ABI 锁。
跨进程请求用回复通道配对，另记对端导入、交付和发送回复的时刻。Claude Helper
的六次跟踪中，本地消息 0 的等待总时间有 99.5% 发生在首次通知前。另六组对照
中，提高共享门铃中继线程优先级后，接收累计耗时中位数从 3.79 毫秒变为
4.01 毫秒，三组下降，保留原有调度策略。

独立 Mach-O 首进程在选择程序前会以 PID 1 注册唤醒槽位。确认程序类型后，
进程表把 PID 改为宿主进程号，`kernel_wake_rebind_pid` 在首个来宾线程运行前
同步更新该槽位与 PID 索引，保留中继、订阅位和宿主等待地址。超过索引上限的
PID 仍按完整编号搜索。完整系统的初始进程保持 PID 1，不走这段重绑定。
`test_wake` 覆盖旧编号失效、新编号可直接唤醒和大编号。macOS 上单独编译执行
其中的重绑定和定向唤醒检查，没有执行完整 Linux 核心套件。

用相同的 `tests/perf/darwin_ipc.c` 在完整系统停机后交替执行 4 轮
“原生、旧、新、新、旧、原生”。每次取 10 批、每批 32 次的中位数，再对每组
8 次取中位数。跨进程 Mach 往返分别为 10.45、47.35、21.95 微秒。
跨线程旧、新分别为 21.30、22.25 微秒，未显示改善。不能据此推算完整系统耗时。

每个 Darwin 进程保存 256 个 Mach 端口槽位提示，共 512 字节。只有槽位在表内且
当前端口全名一致时才命中。碰撞、释放、重用或恢复后提示失效均可回到逐页查找。
提示不持有端口引用，也不写入快照。首次查找与未命中仍可能扫描全部槽位。

Darwin 的 Mach `host_info`（消息 200）由 core 选择返回长度。宿主只读取基本信息
或优先级，随即释放宿主端口。基本信息沿用当前 `hw.memsize` 的宿主硬件视图，
没有单独的虚拟 CPU 配额。容量至少为 12 个整数时返回完整结构，包含 64 位
`max_mem`。容量为 5 到 11 时仅返回旧版的前 5 个整数。优先级始终需要 8 个整数。
容量不足返回 `KERN_FAILURE` 的 MIG 状态消息。成功时按实际长度放置 trailer，
收发缓冲区可以分开。其他 flavor 仍未实现。检查 I 在 macOS 与 Shadow 上用
`darwin_host_info.c` 核对长度、边界哨兵、CPU 数及物理内存，未覆盖旧版 macOS。

Darwin 的 `posix_spawn` 和 `SETEXEC` 在文件操作全部成功后执行 `guest_fd_close_on_exec`，
再替换映像。这样 `dup2` 可以先保留指定的端点，其余带关闭标志的端点不会延长管道寿命。
检查 I 的 `darwin_ipc.c` 核对端口重用、跨进程及跨线程收发和描述符关闭。
`darwin_abi_smoke.sh mach` 另测队列容量、阻塞唤醒、端口传递和程序替换。
微基准只覆盖短消息和管道，不测完整桌面启动、复杂消息或大批并发进程。

Mach 导出端口弹出消息时只腾出本地容量。共享通道还有消息、待转交接收权或
待发 no-senders 通知时，`mach_refill` 让下次轮询重查活跃端口。稍后的入队由
接收进程的活动序号触发。导出、转移和通知注册仍用 `mach_poll_dirty` 重建列表。
分配时缓存端口名对应的槽位，回收临时远端权利时记录空槽。命中后仍核对完整名字
或空槽，失效时回退扫描。端口名独立递增。

开启记录后，`mach.wake` 和 `mach.locked` 分别标记等待返回和重新取得 ABI 锁。
直接等待的 code 为 1，中转等待为 0。两者沿用原等待编号。测量范围及遗漏样本
见 `tests/perf/README.md`。检查 I 对照原生和 Shadow 的连续收发及大端口表，
另核对 Shadow 记录中的等待标记。未验证快照恢复及持续饱和下的尾延迟。

DarwinGuestSpace 默认允许 worker 直接修改区域数组。这类地址空间保留顺序扫描，
不建立 AVL 树、空洞或引用索引，也不按顺序提前结束扫描。HV 的独立子页后端
单独维护宿主映射，加载完成后的 VMA 修改经过 core/mm，因此启用索引。
fork 子进程使用相同的后端初始化路径。该选择在首个映射前确定。
同一账户可写层的启动对照中，主线索引版在启动初期出现 lsd、
loginwindow 和 opendirectoryd 崩溃，旧版与全局关闭索引的实验版运行
213 秒都没有这三类服务退出。仅按 fixed_backing 回退的实验仍出现崩溃。这个对照只确定关联，具体映射竞争仍需
单独定位。完整启动复测结果记录在 DARWIN_HANDOFF.md。

工作队列处理 kevent 时，出错回执和系统调用本身返回 EFAULT 是两条路径。
前者记为 KEVENT_ERROR，后者用 KEVENT_FAULT 标出读取变更、应用变更、
写回执、读写长度、写事件或派发的阶段。每线程只保留最近一次，按调用序号
关联到环形记录，不记载荷。检查 I 用无访问权限页核对原生和 Shadow 的返回，
并在 Shadow 验证读取变更失败的日志。其他阶段没有单独注入故障。

Darwin 文件操作中的 `chdir`（5）从操作记录偏移 8 读取路径，`fchdir`（6）取文件描述符。
它们与关闭、复制、打开等操作依次执行，后面的相对路径基于更新后的工作目录。
普通派生只改变子进程的工作目录。单线程 `SETEXEC` 在有目录操作时复制文件系统上下文，
完成全部操作后再与描述符表一起提交。若后续操作失败，原进程保留原目录和描述符。
这不改变多线程 `SETEXEC` 的限制，也没有实现文件端口操作或带创建标志的打开。
检查 I 的 `darwin_spawn_cwd.m` 先检查失败回滚，再用 Foundation 的 `NSTask`
启动 `/bin/pwd`，另测 `fchdir → close → chdir → open` 顺序以及目录不存在的错误。

在 macOS 26.0.1 上单独用 `-O0` 编译 Darwin 系统调用文件时，恢复子进程注册端口的
聚合赋值产生 0x186e00 字节栈帧，最小 `NSTask` 在子进程探测栈时终止。现在直接清零
已有的 ABI 状态后设置通道指针。该调试构建的目录用例连续三次通过。

### 6.4.4 验证了什么、没验证什么

- **编译**：检查 G 把 `ios-aarch64-worker` 的每个文件用 `zig cc -target aarch64-ios -std=c11 -O2 -Wall -Wextra -Werror` 编译。zig 不带 iOS SDK（`-target aarch64-ios` 连 `stdio.h` 都找不到）：G 用 zig 自带的 Darwin（macOS）头文件（zig 0.15 的 `lib/libc/include/any-macos-any`，更新的版本叫 `any-darwin-any`，G 取存在的那个）加 `tools/macos-sdk-stubs`，目标是 `aarch64-ios.18.0`，所以头文件里的 iOS 可用性标注按 18.0 生效（`pthread_jit_write_protect_np` 就是这样发现的），目标文件的 `LC_BUILD_VERSION` 是 iOS（platform 2，最低 18.0）。最低版本写在目标里，不随 zig 的默认值变：zig 0.15.2 的默认值更低，`mkfifoat`（iOS 16）会因此报错。没有用"`-target aarch64-macos` 加一个宏"的退路。全部目标文件归档成 `libvmia-ios.a`。设了 `IOS_SDK` 时改用真的 SDK。
- **链接**：zig 没有 iOS 的 libSystem，不能链接 iOS 可执行文件。G 把同一组文件加一个调用接口每个函数的 `main` 链接成 aarch64-macos 的可执行文件，证明库里不缺运行时自己的符号（不证明 iOS 的 libSystem 有库要的每个符号）。
- **iOS SDK 实验**（2026-12-13）。用 Xcode 的 iphoneos 和 iphonesimulator 26.1 SDK 从源码打包 ARM64 XCFramework，并分别链接 `tests/ios/smoke.c`。只在模拟器上运行。Darwin worker 用 `DarwinGuestSettings.mach` 提供 Mach-O 所需的宿主操作，实例服务按需接入 GPU 服务。iOS 只装载 Linux ELF，保留自己的 GLES 后端。
- **线程**。guest 的线程各有宿主 pthread。no-JIT 执行时，在回跳和跨单元查找处响应线程中断（见 32 号文档 M2）。模拟器验证了四线程计数、TLS、join、定向信号、futex 和进程内 fork。嵌入式线程化引擎实验采用 pthread 默认互斥策略，仍由同一把锁保护引擎。其他宿主保留原策略。真机吞吐、等待时间和长期公平性待测。
- **文件服务线程按需启动**。Darwin 的实例服务循环串行接收文件通道。轮到某一分片的第一条通道时先初始化锁、唤醒管道和屏蔽信号的服务线程，成功后才交付描述符。创建失败时释放本次资源，依次尝试其他分片及原有直接服务队列。实例停止后先唤醒全部已启动分片，再逐一等待并关闭资源。guest 线程与宿主 pthread 的一一映射不变。检查 G 和 live-ios-sim 的 thread_contention.c 增加了四线程并发打开和读取。模拟器另分段测量启动、执行、退出、共享文件关闭，整个同步清理仍计入 SDK 耗时。未在 iOS 真机或独立 macOS 监督进程上验证。
- **进程内实例的共享内存**。宿主不能创建进程且不独占宿主进程时，InstanceJobs 为每个实例创建一份新的匿名共享映射。服务与 worker 通过本进程的启动设置借用它，JOB_INSTANCE_SHARE 仍校验成员并返回 PID 和恢复状态，通道上不传地址。匿名映射失败或有独立监督进程时沿用文件描述符传递与按次映射。不会跨实例重用内容。此处只处理实例共享记录，guest 自己的共享文件与页表语义不变。
- **嵌入式实例的销毁**。主线程与输出线程退出后，停止信号和唤醒转发线程。唤醒线程先读取通知字再看停止标记，通知字改变可避免遗漏并发停止。停止请求不依赖已经退出的 guest PID。文件服务保持到回调退出、释放描述符和分离本地视图之后，最后由服务同步解除映射。文件请求直连的 pthread 键和初始化状态属于宿主进程，键值只持有调用线程的连接，线程退出自动关闭。启动失败与正常退出共用释放逻辑。live-ios-sim 的 smoke --lifecycle 在同一进程交替启动不存在的 ELF 与有效命令，检查描述符数量。另用强制匿名映射失败的独立测试构建验证文件回退。未在真机和独立 macOS 监督进程上运行。
- **子线程退出栈**。模拟器并发混合回归中，匿名和文件映射都出现过宿主 PC 为零的异常。追踪显示，回收方已从 pthread_join 返回并开始释放引擎调度栈时，退出线程的 SP 仍在该区间。嵌入式 worker 在 fn_thread_start 保存本线程的原生栈上下文。exit_thread 释放内核锁并完成进程清理后，回到同一 pthread 的入口登记回收并正常返回，让宿主在线程原生栈上终止。入口由宿主提供的根线程和独立进程路径保持原样。live-ios-sim 在同一个 shell 中循环创建访存和多线程子进程，覆盖持续回收。模拟器有限次数的并发测试不能排除所有调度竞态。
- **管道输出与退出通知**。诊断描述符可能保持 stderr 写端打开。非终端模式的输出线程将实例私有管道的读端与 stdout、stderr 一同交给 poll。写端在实例锁下发布，实例结束时在同一把锁下置位 ended 并关闭写端。先退出的实例由读线程检查 ended 时发现，正在等待的线程由管道挂断唤醒。读线程在报告退出前非阻塞地读完已就绪的数据，退出回调只执行一次。建立通知管道失败时保留 200 ms 超时。PTY 沿用原有等待队列。live-ios-sim 验证两路输出均大于读缓冲时的最后一段和回调顺序。本地另测无输出、关闭两路流和非零退出码。用单独的测试构建模拟通知管道创建失败，验证超时回退。未在真机上测量。

- **线程和锁的第二轮实验**。iOS 继续用 `start_guest_thread` 为每个 guest 线程创建一个宿主 pthread。Linux `getpid` 和 `gettid` 在系统调用表中已经属于 `KSYS_LOCK_NONE`。嵌入式线程化执行在释放引擎的代码页引用之前调用 `kernel_syscall_fast`。只有 core 确认 ID 可直接读取且没有跟踪、过滤、信号等待处理事项，才直接把结果写回 x0。这样省去引擎的退出和重入两次加锁，返回仍经过中断检查和指令查找。调试、线程退出、代码同步和已有中断都走完整路径。文件表、地址空间和信号锁的保护范围保持不变。移除了 Darwin 宿主重复处理 `gettid` 的分支，跟踪时由 core 记录进程和线程 ID 查询。
- **私有 futex 的失败等待**。嵌入式 Darwin 的 AArch64 线程化路径在保存寄存器后检查 `kernel_syscall_quiet`。只在无超时的 `FUTEX_WAIT_PRIVATE` 或非零掩码的 `FUTEX_WAIT_BITSET_PRIVATE` 上尝试提前返回。没有跟踪、过滤、记录、信号、退出和延迟恢复等工作时，尝试取得地址空间读锁。读锁保护映射检查和一次原子读取。值不同就返回 `-EAGAIN`，省去退出和重新进入引擎以及获取等待队列锁。取锁失败、地址异常或值相等都走完整路径，入队前仍在桶锁保护下重新比较。唤醒、共享等待和 PI 操作维持原路径。
- **测试**。`tests/core/test_futex.c` 直接检查提前返回和回退时的锁状态。`tests/ios/dispatch.c` 在同一个静态 Linux ELF 中分别测量值不匹配、跨单元调用返回、跨单元往返跳转。检查 G 编译测试，在 Linux AArch64 上原生运行。`live-ios-sim` 用模拟器运行，按返回值判断正确性，不设置耗时阈值。
- **结束实例**。信号转发线程可能持有信号锁。在那里直接退出 pthread，会让根线程等锁，外壳再等根线程。嵌入模式通过 `kernel_process_end_request` 请求结束，guest 线程在安全点退出，由最后一个线程报告状态。模拟器上计数程序在第 1 次输出后保存并退出，新进程恢复后从第 2 次输出继续到结束。
- **Linux 上的进程内配置**：Linux worker 的窗口模式（`ELFRUN_WINDOW=1`：分块窗口、进程内 fork 和 execve、进程内 broker 线程）就是 iOS 要的配置；`tests/linux/run.sh` 已有的窗口测试（`shadow-inprocess-window*`、`fork_file`、busybox sh 的管道和子 shell）在检查 L 里通过。为看共享的 core 还有哪些地方依赖"另一个宿主进程"，把整个 `tests/linux/run.sh` 在 `ELFRUN_WINDOW=1` 下跑了一部分（机器过载，跑到 118 个通过后停下，**不完整**），不通过的（不带窗口时检查 L 全部通过）：
  - `shadow-smoke`、`_pie`、`_dynamic`：`fcntl-getlk`、`fcntl-setlkw`（另一个 guest 进程的记录锁看不见、`F_SETLKW` 不等：锁的持有者按宿主进程记），`sigchld-wnohang`（子进程丢了，可能是负载下的时序）；
  - `shadow-pidfd`：线程的 pidfd（`thread-poll-ended`、`clone-thread-running`、`clone-thread-ended`）；
  - `shadow-scope-inet-rights`、`shadow-scope-status-rights`、`net`、`net-tcp-scm`、`net-http-tcp-scm`：经 `SCM_RIGHTS` 传的 TCP socket 和 signalfd（`tcp-connected-scm`、`signalfd-scm`）；
  - `syscall-filter-worker`、`-unsafe`：宿主的系统调用过滤器是整个宿主进程的（22 号文档第 15.6 节已知）。
  这些都是 core 和 Linux 宿主在进程内配置下的语义缺口，iOS 上会同样出现。之后整个套件在 `--debug window=chunked` 下跑完了一遍（`LINUX_TEST_RUN_OPTIONS`，22 号文档第 15.6.2 节）：signalfd、CPU 时间、`PROT_NONE` 页的 fork、别的进程的内存由谁应答、停住的 tracee 收到 SIGKILL 已修；系统调用过滤器那两项是测试的假设（找 broker 的子进程），过滤器本身是对的；线程的 pidfd 不再失败；剩下的和计划在第 15.6.2 节。

### 6.4.5 iOS app 外壳要提供的

- **生命周期和挂起**：app 进入后台不久就被挂起，guest 的线程、定时器、网络连接都停住；回到前台时继续（时钟的跳变由 core 的时钟和 timerfd 处理，网络连接可能已经断了）。长任务要 `beginBackgroundTask` 或告诉用户。外壳可调用 `vmia_ios_snapshot` 保存支持快照的实例，挂起前可用的时间还需真机验证。一个 app 进程只能跑一个实例；实例结束后要再跑，只能请用户重启 app（还没有拆掉实例的代码，guest 的线程不回收）。
- **内存警告**：收到内存警告时没有可以丢的缓存接口（翻译的银行、页缓存都不归外壳管），外壳至少要提示用户，必要时 `vmia_ios_stop`。要 `com.apple.developer.kernel.extended-virtual-addressing`（分块窗口的 arena）和 `com.apple.developer.kernel.increased-memory-limit`。
- **终端界面**：外壳画终端（例如 SwiftTerm），把按键交给 `vmia_ios_write`，把 `output` 回调的字节交给终端模拟器，尺寸变化交给 `vmia_ios_set_terminal_size`。没有 core 的伪终端之前，若运行时拿不到宿主伪终端，guest 看到的是管道（没有回显、行编辑、`TIOCGWINSZ`），^C 要外壳自己翻成 `vmia_ios_signal(2)`。
- **网络权限**：直连不需要权限；访问本地网络（局域网地址、Bonjour）要 `NSLocalNetworkUsageDescription`，第一次访问时系统弹框。guest 监听的端口只在 app 前台时可达。
- **沙盒里的路径**：rootfs 放在 app 容器里（随 app 带的只读镜像在 bundle 里；可写的放 `Library/Application Support/`，并标记不进备份）；`state_dir` 用 `tmp/` 或 `Library/Caches/` 下尽量短的路径（guest 的 `/tmp` 和 Unix socket 的名字都在它下面，见 6.4.2 的长度限制）。
- **信号和崩溃报告**：worker 捕获整个进程的全部信号（guest 的信号、写监视的 `SIGSEGV`、踢线程的 `SIGURG`）。外壳的崩溃报告工具要在实例启动前装好、之后不替换处理函数；app 自己不能再用这些信号。
- **签名的代码**：没有 JIT；线程化层和 AOT 集合（32 号文档第 4.8 节）随 app 签名发布。App Store 的边界见 32 号文档第 4.9、8 节。
- **地址空间和内存预算**（查的资料，没有在真机上验证）：默认约 7 GB 的虚拟地址空间，有 `com.apple.developer.kernel.extended-virtual-addressing` 后约 63 GB，iOS worker 的 8 GiB arena 不申请就放不下。物理内存没有公开的上限，各设备实测约 3–6 GB：guest 的总内存按 `os_proc_available_memory()` 定预算。
- **故障走信号，不走 Mach 异常**：iOS 上进程内的 Mach 异常处理不可行，`SIGSEGV`/`SIGBUS` 的处理函数可用。Darwin worker 今天就走信号，以后也不要改成异常端口。
- **privacy manifest**：`stat`、开机时间、磁盘空间是 required-reason API，要在 privacy manifest 里声明理由。
- **挂起的时间**：切到后台约 5 秒就被挂起。

### 6.4.6 还没做的

1. 在真机上验证线程化层、信号响应和持续负载下的调度。
2. `__ulock_*` 换成 `os_sync_wait_on_address`（App Store 不收私有符号）。
3. core 的伪终端，或确认 iOS 允许 `posix_openpt`。
4. Unix socket 的宿主名字放不进容器路径（core 的 Unix socket，或相对路径的 bind）。
5. 在真机上检查应用签名、内存预算和后台挂起时的行为。
6. 拆掉一个实例而不结束进程（第二个实例）。
7. 不建进程的宿主上直接挂 `DirFs`，省掉每个文件操作的一次 socket 往返（性能）。
8. Darwin worker 取 RunSpec 的 `--cpu`、`--insn-policy`、`-w`（macOS 也没有）。
9. 进程内配置下剩下的语义缺口（22 号文档第 15.6.2 节）：宿主文件的 POSIX 记录锁（等 34-wasm.md 第 7 节的 park 合并后在它上面做），Windows 的每线程 CPU 时间原语；在 Linux 的窗口模式下修，iOS 上同样得到。

### 6.4.7 一个通用 vmia：Apple Silicon 上的 x86-64 guest 交给它自己的 x86_64 slice

macOS 的发布归档（`vmia-macos-arm64.tar.gz`，名字沿用）里只有一个 `vmia`：通用（fat）Mach-O，两个 slice。arm64 slice（target `darwin-vmia`）跑 AArch64 guest，worker 是它在 `ELFRuntimeWorker.app` 里的副本；x86_64 slice（target `darwin-x86_64-vmia`）跑 x86-64 guest，它自己就是自己实例的 worker，在 Apple Silicon 上由 Rosetta 运行，在 Intel Mac 上原生运行。浏览器页面的 guest 是 x86-64 的，它的快照要在 Mac 上恢复，就得交给 x86_64 slice。以前归档里是两个文件（`vmia` 和旁边的 `vmia-x86_64`），arm64 的按同目录的文件名找另一个；现在不再找旁边的文件。

- **机器从哪里来：core 已经读的那两处。** guest 的机器是第一个程序 ELF 头的 `e_machine`（`elf_machine`），或快照头里的机器（`kernel_snapshot_machine`），和 Windows 选引擎（6.5 节）是同样的来源。快照的读法放进 core：`kernel_snapshot_source_machine` 从任何 `SnapshotSource`（本地文件、HTTP Range）只读头部，会话快照读第一个成员（一个实例的进程是同一个机器）。程序的读法放在 `host/posix/program_machine.c`（`posix_program_machine`）：宿主只负责打开根（`DirFs` 或映射的 rootfs pack，只读），找程序用的是 core 自己的 `kernel_exec_search`（PATH、根内的链接、`#!` 解释器），所以和 guest 第一个程序被找到的方式一致；`-v` 目录挂在各自的位置，`-w` 是工作目录，`--upper` 先找（不处理 overlay 的 whiteout）。`--platform linux/amd64` 直接说是 x86-64：`RunHost.handoff_platform` 让 arm64 的 `run_spec_check` 接受它。
- **宿主只知道怎样以另一个 slice 启动自己。** `host/darwin/launch.c` 的 `hand_over`（只在 `__aarch64__` 构建里）在 `instance_run` 一开始、启动任何东西之前（`-d` 的 fork、名字的 socket、supervisor 都还没有）问上面的机器；是 x86-64 时，取自己的可执行文件（`_NSGetExecutablePath`，再 `realpath`），用这条命令行原来的词（`instance_role` 记下的 `argv`，第 0 个换成这个路径），`posix_spawn` 带 `POSIX_SPAWN_SETEXEC`（和 `execv` 一样替换本进程：同一个 pid、同样的描述符和环境）和 `posix_spawnattr_setbinpref_np(CPU_TYPE_X86_64)`，内核就装 x86_64 slice，Rosetta 运行它。之后的一切都是它的：supervisor、worker、`--name` 的控制 socket、`-d`。所以 `vmia exec NAME` 和 `vmia snapshot NAME` 进一个 x86-64 实例不用改：客户端（`host/posix/launch_client.c`）连的是 x86-64 vmia 应答的 socket，exec 的成员由它的 supervisor 用它自己做 worker。决定不在 worker 里做：worker 是 supervisor 在 App Sandbox 里起的，等它读到程序时实例已经起来了（`-d` 已经分离），换不了可执行文件。
- **slice 不靠内核猜。** 不指定时内核对通用文件选本机的 slice，但被 Rosetta 翻译的进程（`P_AFFINITY`）启动的子进程优先 x86_64。vmia 不依赖这条规则：凡是启动自己的地方都指定 slice（`host/darwin/slice.h` 的 `darwin_spawn_slice`）：交接指定 x86_64；worker（`host/darwin/process.c`）和 framebuffer 查看器（`spawn_framebuffer_viewer`）指定启动者自己的（`DARWIN_SLICE_SELF`）。所以 x86_64 slice 起的 worker 一定还是 x86_64 slice。`binpref` 只列一个 CPU，内核运行不了它时返回错误，不会换成别的 slice。
- **没有 Rosetta 或没有 x86_64 slice。** 没装 Rosetta 时内核不运行 x86_64 slice，`posix_spawn` 得到 `EBADARCH`；可执行文件没有 x86_64 slice（自己用 `build_macos.sh` 构建的只有 arm64 的 vmia）时内核满足不了偏好，得到 `EBADEXEC`。对于默认 `--engine auto`（或未传 `--engine`）的普通 `vmia run`（非 `restore`），`hand_over` 返回 `-2`，由本 arm64 slice 自动切到原生 `ir-jit` 直接运行 x86-64 ELF（`refactor/56-host-emit.md` 第 7 节）；对于显式 `--engine shadow` 或 `vmia restore`，照旧报 `softwareupdate --install-rosetta --agree-to-license` 或无 x86_64 部分并以状态 125 退出。
- **Intel Mac。** 内核只能运行 x86_64 slice，它就是整个 vmia：`hand_over` 不在这个构建里，AArch64 与 32 位 ARM guest 由 x86_64 worker 用 IR 的 JIT 翻译运行（58-aarch32.md 第 8 节；托管 runner 上单个进程的 AArch64 busybox 能运行，shell 的子进程段错误已修、待那里确认，见 90-known-defects.md；32 位 ARM 只编译过）。x86_64 slice 的代码里没有只对 Rosetta 成立的前提：`host/darwin/rosetta_cpu.c` 只在 `sysctl.proc_translated` 为 1 时起作用，真 CPU 上走 `guest_host_cpu_probe` 的普通路径、用 CPU 自己的 XSAVE；代码页的别名映射、`tools/macho_low.py` 的布局（一页的 page zero、`__VMIALOW`、非 PIE）、没有 hardened runtime 都不依赖 Rosetta。这是新的宿主声明，只由 GitHub 托管的 `macos-15-intel`、`macos-26-intel` runner 上的 `tests/release/macos_cross.sh` 检查（虚拟机，没有物理 Intel Mac）。
- **guest 的 4 GiB 以下：x86_64 slice 的布局给它留着。** guest 要用 4 GiB 以下的地址（`ET_EXEC` 程序：GNU ld 链在 0x400000，zig 的 lld 链在 0x1000000；`MAP_32BIT`；快照里这些地址上的映射）。以前只靠 `-pagezero_size 0x1000` 加 `host/darwin/memory_x86_64.c` 的构造函数（`main` 之前把 [0x10000, 4 GiB) 里空着的每一段映射成不可访问的保留，tag `VM_MEMORY_APPLICATION_SPECIFIC_1 + 7`，即 247）：CI 在 `macos-15`、`macos-26`、`macos-15-intel`、`macos-26-intel` 上每次都是 "Darwin cannot map this ELF at its linked address [0x1000000, 0x100b000)"（`xsave` fixture），而且报的是第三种说法（那里没有宿主的区域）。诊断步骤的 `vmmap` 说明了原因：每个进程的映像以下什么都没有，连构造函数的保留都没有，映像在 0xe99000、0x2caf000、0xc2f3000 这样随机的位置。XNU 加载位置无关（`MH_PIE`）的可执行文件时把 page zero 连同滑动一起延长（`bsd/kern/mach_loader.c`："For PIE, extend page zero rather than moving it"），进程能映射的最低地址被抬到滑动之后（最多 256 MiB），映像以下谁也映射不了；映像本身又占着它滑到的地方。所以现在由 `tools/macho_low.py` 在链接之后、签名之前改 x86_64 slice 的 Mach-O 头：链接器按默认的 4 GiB page zero 链接（映像在 0x100000000），工具把 `__PAGEZERO` 缩成一页，在它后面插一个段 `__VMIALOW`，[0x10000, 4 GiB)，不可访问、不占文件，再去掉 `MH_PIE`。没有滑动，映像就在链接的位置（4 GiB），rebase 都是空操作；`__VMIALOW` 由内核在加载时映射，早于 dyld、malloc 和 Rosetta 放任何东西，于是它们不带地址的分配都落到 4 GiB 以上；构造函数用一次 `VM_FLAGS_OVERWRITE` 把这个段换成 247 的保留（换不了就去掉它，再由原来的循环保留）。地址都不变，指针、符号、导出表都不用改；变的只有 `__PAGEZERO` 之后各段的序号，dyld 信息的 rebase 和 bind 操作码按序号指段（低 4 位），工具原地加一（长度不变，惰性绑定的桩里存着流内偏移），再按 dyld 的数法（每个 `LC_SEGMENT_64` 都算）核对每个操作码指的段名前后相同（`llvm-objdump --rebase` 按有节的段数，读不了这样的文件）。段按地址排（dyld 的 "segment load commands out of order" 检查），`__LINKEDIT` 仍在最后。链式 fixup（`LC_DYLD_CHAINED_FIXUPS`，每段一张表）工具拒绝：zig 0.15.2 输出的是 `LC_DYLD_INFO_ONLY`，Xcode 的构建（`build_macos_rosetta.sh`）加 `-no_fixup_chains`。zig 的 Mach-O 链接器不接受 `-image_base`、`-segaddr`、`-no_pie`（试过），所以不能交给链接器。guest 在保留里的映射先 `darwin_x86_low_claim`（只有保留和空处才行，空处也先保留上，再由一次 `MAP_FIXED` 换掉），去掉时 `darwin_x86_low_release` 一步换回保留，不留宿主能拿走的空洞；引擎靠近低地址程序的代码银行同样从保留里拿。检查 G 的通用 vmia 构建跑这个工具（结果不对或 rebase、bind 指的段变了就失败），`tests/release/verify_archive.py` 查发布包的 x86_64 slice。`tests/release/macos_cross.sh` 的诊断步骤打印一个 x86-64 实例各进程 4 GiB 以下的 `vmmap`（247 是保留，其余是宿主的）。**只编译过**：非 PIE 的 x86_64 可执行文件和低地址的零填充段在 Rosetta 和 Intel Mac 上的加载（Wine 的 macOS 预加载器用的是同一种做法：非 PIE、低地址的保留段），等合入 main 后的 macOS CI。
- **Rosetta 上的 CPU：执行的，不是 CPUID 说的。** CI 第一次在 `macos-15` 上跑时每个 x86-64 步骤都是 "cannot start the x86_64 shadow engine"。原因（GitHub 的 macOS 15.8.3 和 26.7.3 runner，M1 虚拟机，指令探针测得）：Rosetta 的 CPUID 不报 AVX、AVX2、FMA、F16C、BMI1、BMI2、LZCNT、MOVBE 和 OSXSAVE，但这些都能执行；ADX、SHA、VAES、AVX-512 是 SIGILL；macOS 15 上 XGETBV、XSAVE、XSAVEOPT、XSAVEC、XSAVES 全是 SIGILL，CPUID 0xd 全是 0；macOS 26 上 XGETBV（XCR0 0x7）和 XSAVE/XRSTOR（YMM 高半能往返）能执行，XSAVEOPT、XSAVEC 不能，CPUID 0xd.1 是 0。FXSAVE 两个版本都能执行。引擎的宿主 CPU 记录只从 CPUID 来时 OSXSAVE 为 0、XCR0 为 0，`guest_vector_state` 得 0，`x86_shadow_init` 返回 NULL；Linux 默认的 `x86-64-v3-crypto` 快照又因为 CPUID 没有 FMA 等被拒绝。现在的做法是一个机制，不按 macOS 版本分别处理：
  - 记录：`rosetta_cpu.c` 在 x86_64 slice 启动时（构造函数，只在被翻译时）逐条执行上面那些特性的一条指令（捕获 SIGILL），Darwin 24（macOS 15）起把执行了的加进记录（`guest_host_cpu_set_refine`）；ADX、SHA 执行不了就去掉。XSAVE 家族不探测、一律算模拟：记录有 XSAVE、OSXSAVE、XSAVEOPT，XCR0 是 x87、SSE 和（AVX 能执行时）AVX，标准格式的布局，`GuestHostCpu.xsave_emulated` 为 1。
  - 引擎不用宿主的 XSAVE 家族：`xsave_emulated`（或 `--debug shadow-emulate-xsave`）时 `X86ShadowSpace.emulate_xsave`，线程状态只保留 x87、SSE、AVX，`shadow_entry.S` 用 FXSAVE 加 16 条 `vextractf128` 存（`X86_SAVE_FXSAVE`），恢复是 FXRSTOR 加 `vinsertf128`，XSTATE_BV 清掉的分量按 XRSTOR 的规则放初始状态（FNINIT、XMM 清零、VZEROUPPER）。保存区还是 XSAVE 的标准格式，信号帧、快照、gdb 读的都不变。
  - guest 的 XSAVE 家族由引擎做：翻译器把 XSAVE、XSAVEOPT、XSAVEC、XSAVES、XRSTORS（`x86_insn_xsave_family`）在 ISA 检查之后变成 `X86_SYSTEM_XSAVE` 出口，XRSTOR 本来就是系统指令；`x86_64_system.c` 在内存里按 CPU 的规则写或读镜像（标准或压缩格式；这三个分量两种格式偏移相同；XSAVEOPT 当 XSAVE 写，guest 分不出来；XSAVES/XRSTORS 是 #UD），32 位代码的 FXSAVE/XSAVE 和 FNSTENV/FNSAVE 也不用宿主的 XSAVE。guest 的 XGETBV 一律模拟，XCR0 取记录的；模拟的 CPUID 从记录的特性字开始（`guest_host_cpu_x86_cpuid`，在 Linux 上和 CPUID 一样），0xd 从记录的布局来。guest 的 XCR0 超出 x87/SSE/AVX（`--cpu x86-64-v4`）时引擎不启动并说原因。
  - 代价：只有离开"无向量区"的系统调用、信号、陷入和安全点才保存/恢复向量状态，`getpid` 这类由无向量区回答的调用不保存（`shadow_entry.S`、`x86_64_syscall.c`）；guest 自己的 XSAVE/XRSTOR（glibc 的惰性绑定蹦床每次首次调用一次）从内联指令变成一次引擎出口。`tests/release/macos_cross.sh` 在每个 Mac runner 上打印 getpid、信号往返、XSAVE+XRSTOR 每秒次数，macOS 26 和 Intel 上再用 `--debug shadow-host-xsave` 对比宿主 XSAVE。Linux 上强制模拟路径测得的比值见下面"验证了什么"。YMM 高半是否为零的追踪（干净时跳过 16 条移动）没有做：要么在翻译器里记 VEX.256 指令，要么读回寄存器，等 Mac 上的数字说明值得再做。
- **`ELFRuntimeWorker.app` 只有 arm64。** 它是 AArch64 worker，只有 arm64 slice 启动它（`worker_path`）；x86_64 slice 是自己的 worker（自己进 Seatbelt），bundle 里的 x86_64 slice 永远不会运行，所以不放。
- **读不到的留给 arm64 worker。** 根是 URL 上的 pack、post-copy 的 `tcp://` 快照（服务端只服务一个连接）、找不到程序、不是 ELF：都不交出去，arm64 worker 照旧运行或报错（x86-64 的 ELF 是 "Exec format error"）。arm64 实例里的 guest `execve` 一个 x86-64 程序也是 `ENOEXEC`，和没有 binfmt_misc 的 Linux 一样；反过来 x86-64 vmia 不会再交回给 arm64（只在 `__aarch64__` 构建里交，不会循环）。
- **命令行在两个 vmia 里各解析一次。** arm64 的命令行检查（`run_spec_check`、`--debug` 的开关表）先于交接，所以只有 x86-64 worker 才有的 `--debug` 开关（`shadow-trace` 等）在 arm64 这边就被拒绝；`--sandbox` 的取值是 x86-64 vmia 的（只有 `none`）。从别的机器的 URL 恢复且没有 `--yes` 时，确认问题在两个 vmia 里各问一次（`install.sh --restore` 用的是 `--yes`）。
- **构建。** `tools/build_macos_cross.sh`（默认 `--arch universal`）先分别构建、签名两个 slice，再用 `tools/macho_fat.py` 拼成通用文件：大端的 `fat_header` 和每个 slice 一个 `fat_arch`，slice 按 CPU 类型排（x86_64 在前，和 lipo 一样），偏移对齐到 16 KiB（2^14，Apple Silicon 的页）。签名是每个 slice 自己的（`LC_CODE_SIGNATURE` 的偏移从 slice 开头算），拼接不改 slice 的字节，签名照样有效，`codesign --verify` 逐个 slice 检查。没有用 lipo：Linux runner 上不多一个依赖；容器里的 `llvm-lipo-18 -info`、`-verify_arch x86_64 arm64` 读回结果（检查 G 在有 llvm-lipo 时也这样做）。Mac 上的 `release_artifact.sh` 用 `build_macos.sh` 和 `build_macos_rosetta.sh` 构建两个 slice，同样用 `macho_fat.py` 拼。`--arch arm64`、`--arch x86_64` 仍然只构建一个。`tools/build_macos_cross.sh --arch x86_64` 在 Linux 上用 zig 链接 `darwin-x86_64-vmia`（和 arm64 一样的 SDK 头文件桩、`.tbd` 框架桩、`darwin-objc-absent`），`tools/macho_low.py`（和 `build_macos_rosetta.sh` 一样：默认 4 GiB 的 page zero 会占掉 x86-64 guest 的低地址，见上一条），rcodesign ad hoc 签名，不带权限（Rosetta 没有 Hypervisor.framework，worker 自己进 Seatbelt）。以前说 zig 的 Mach-O 链接器不接受 `arch/x86_64/shadow_entry.S` 的分支重定位，现在（zig 0.15.2）能链接：检查 G 整个链接它（含汇编），反汇编看到 `call`/`jmp` 落在正确的符号上（`_x86_64_shadow_safe_point`、`_x86_64_shadow_restore_and_go` 等），`tools/macho_low.py` 之后 `__PAGEZERO` 是 0x1000。

验证了什么（Linux x86-64 容器，2026-12-14）：

- 检查 G 链接两个 slice 并拼成通用 vmia；`build_macos_cross.sh` 得到的 `vmia` 由 `llvm-lipo-18 -info` 读作 `x86_64 arm64`，`-verify_arch x86_64 arm64` 通过；x86_64 slice 的 `__PAGEZERO` 是 0x1000，rcodesign 读回两个 slice 各自的签名（arm64：ADHOC 和 hypervisor 权限；x86_64：ADHOC、无权限），`ELFRuntimeWorker` 只有 arm64（`tests/release/verify_archive.py --inspect-only`）。
- `posix_program_machine` 和 `kernel_snapshot_source_machine` 在 Linux 上跑（`tests/linux/program_machine.c`，检查 L 的 `shadow-program-machine`）：目录根和 pack 根里的 x86-64 程序、`-v` 目录里的 AArch64 ELF 头、`#!` 脚本、PATH 查找、upper 优先、不是程序、找不到、URL 上的 pack 不读、x86-64 快照、不是快照。
- Rosetta 的路径在 Linux 上强制（`--debug shadow-emulate-xsave`，`--cpu x86-64-v3-crypto`）：`tests/linux/xsave.c`（XSAVE、XSAVEOPT、XRSTOR 的往返和初始状态、部分保存、信号保留 YMM、未对齐的 #GP、CPUID 0xd、XGETBV）输出和宿主 XSAVE 时逐字相同，静态和 glibc 惰性绑定的都 PASSED（检查 L 的 `shadow-xsave*`）；smoke、x87、sse_float 在模拟下也通过；快照双向：模拟下取的在宿主 XSAVE 下恢复、反过来也行，都接着数下去；`--cpu x86-64-v4` 被拒绝并说原因。代价（Intel Xeon @ 2.30GHz，4 核虚拟机，三轮交替，每项 30 万次）：信号往返 宿主 XSAVE 101k–117k/s，模拟 94k–136k/s（原生 510k–629k/s）；guest 的 XSAVE+XRSTOR 一对 宿主 XSAVE 0.97M–1.08M/s，模拟 1.04M–1.52M/s（原生 5.8M–6.9M/s：引擎里 XRSTOR 本来就是一次出口，模拟只多 XSAVE 的那一次）；getpid 两者都是 4M–26M/s（无向量区回答，不保存）。差别在这台虚拟机的噪声之内。Rosetta 上的 FXSAVE 和 16 条向量移动、Rosetta 自己的 XSAVE 各花多少只有 Mac 上的诊断步骤能给出。
- `tests/release/macos_fixtures.sh` 在 Linux 上做出 Mac 要恢复的快照：浏览器页面的代码路径（`vmia.wasm` 在 Node 里，`--snapshot-out`）和 Linux vmia 的，两者先用 Linux vmia 恢复并接着数下去（原生运行是基准）。

**由 CI 在 GitHub 托管的 runner 上检查，模拟 XSAVE 之后还没有记录到运行结果**（`suites.yml` 的 `macos-cross`、`release.yml` 的 `verify-macos`，各在 `macos-15`、`macos-26`、`macos-15-intel`、`macos-26-intel` 上跑 `tests/release/macos_cross.sh`；指令探针是它的固定诊断步骤）：通用 vmia 和两个 slice 的签名；`arch -arm64`、`arch -x86_64` 各自的 `--version`；`hand_over` 本身（x86-64 实例的进程被翻译：`ps -o flags` 的 `P_TRANSLATED`；AArch64 实例的不是）；x86-64 的 busybox、pack、`--platform`、`vmia exec`、快照恢复；Intel 上原生运行 x86_64 slice、拒绝 AArch64 程序；guest 的 XSAVE 家族（`xsave` fixture，输出要和 Linux vmia 的一样）。这些 runner 是虚拟机，不是用户自己的 Mac。另外 `ci.yml` 的 `macos-xcode` 在 `macos-15` 上用 Xcode 的 clang 编译 `build_macos.sh` 和 `build_macos_rosetta.sh`（只编译）。

**没运行过**：没有 Rosetta 时的 `EBADARCH` 和提示（runner 上装着 Rosetta）、没有 x86_64 slice 时的 `EBADEXEC`、物理 Intel Mac、模拟的 XSAVE 家族和 FXSAVE 保存路径在 Rosetta 上（只在 Linux 上用 `--debug shadow-emulate-xsave` 跑过），所以 `x86-64-v3-crypto` 快照在 Rosetta 上恢复还只是设计上成立。

## 6.5 Windows：一个 worker，两个引擎

Windows x64 和 Windows ARM64 是同一个宿主（`host/win32/`），差别只在 guest 的指令集：x64 上跑 x86-64 guest（x86-64 影子引擎，代码银行、VEH 和异常分流），ARM64 上跑 AArch64 guest（AArch64 影子引擎，可选的低地址窗口）。所以只有一个 Windows worker：

- **`host/win32/guest.{h,c}`**：与引擎无关的部分。命令行之后的启动（`RunSpec`、实例、挂载、CPU 模型、vDSO、装载）、进程和线程（`KernelProcess`、线程表、clone、vfork、进程内 fork、execve、退出）、系统调用的入口（`windows_guest_syscall`：分发器按类别加锁，收尾交给 core 的 `kernel_thread_syscall_end`）、安全点（`windows_guest_safe_point`，即 core 的 `kernel_thread_safe_point`：信号、推迟的故障、被结束的线程）、快照和经快照的 fork（新 worker 进程）、踢线程。都在 core 的锁上。
- **`WindowsGuestEngine`**（`guest.h`）：引擎适配层交给它的一张表：引擎空间的开、关、exec 时重置，线程的建立、clone、恢复、运行、结束、踢，fork 时线程寄存器的保存和装回，guest ABI（系统调用号、vDSO、`arch_prctl` 之类的 `operation`），CPU 和设置。快照部分不对齐，表里的记录是字节数组，适配层 memcpy 进对齐的局部变量。
- **`host/win32/shadow_x86_64.c`**、**`host/win32/shadow_aarch64.c`**：两个适配层，各自只有引擎的事，表名是 `windows_guest_engine_x86_64` 和 `windows_guest_engine_aarch64`。
- **按 ELF 头选引擎。** `guest.c` 有一张引擎表 `engines[]`：一个构建链接宿主处理器能运行其翻译代码的引擎（x64：x86-64；ARM64：AArch64），worker 按 guest 的机器从中取一个（`choose_engine`），之后的一切（引擎设置、页大小、窗口、装载器、vDSO）都是它的。机器从哪里来：新启动的 worker 是第一个程序的 ELF 头（core 的 `elf_machine`）。为了读到这个文件，挂载先以宿主自己的机器做，找到程序后再把进程的文件上下文和 /proc 设成程序的机器（`kernel_files_set_machine`、`kernel_builtin_set_machine`，如 Linux 在 execve 时设 personality）。恢复是快照头里的机器（`kernel_snapshot_machine`，`windows_snapshot_machine` 处理会话快照的成员）。fork、vfork 的 execve 和 `vmia exec` 起的 worker 用 fork 记录里父进程的机器（`ForkProcess.machine`）。表里没有的机器（ARM64 构建遇到 x86-64 程序，反过来也一样）是第一个程序的失败（125，"not a program the guest can run"），快照则拒绝恢复。哪天一个构建链接了两个引擎（跨架构翻译），选择不用改。

**ARM64 的锁**和 macOS 的 AArch64 worker 一样（6.4 "Darwin 的锁"）：引擎的宿主锁是 `mm` 的读侧（线程已持有 `KERNEL_HELD_MEMORY` 时不拿）加引擎自己的 SRW 锁，引擎锁是叶子；等别的线程翻译时两把都放，用一个唤醒计数等；线程挂上、结束和 `aarch64_shadow_reset` 只拿引擎锁。引擎把安全点交给宿主（`AArch64ShadowHost.safe_point`），适配层在那里给 guest 窗口的 SIGSEGV 分出 `SEGV_ACCERR`、`SEGV_MAPERR`，再调用 `windows_guest_safe_point`。原来的一把进程锁（`KERNEL_LOCKS_HOST`，每个系统调用从头到尾持有，同时是引擎锁）和 `fd_events.c` 的 `LegacyLocks` 删了；之后没有 worker 再用 `KERNEL_LOCKS_HOST`，core 里这个模式连同 `KernelLocks.mode`、`KernelLocks.host`、`kernel_lock_host` 一起删了，`kernel_locks_init` 不再带模式。

合并之后 ARM64 得到了原来只有 x64 有的：实例（`--name`、`vmia exec`、进程表）、vfork、execve（包括多线程进程的）、经快照的 fork。低地址窗口（固定地址的程序）下 fork 拒绝（`ENOSYS`），因为新 worker 进程里窗口的位置不能保证相同。x64 的 `/proc/cpuinfo` 现在列出 CPU 特性，和 Linux worker 相同。

**验证**：x64 只在 wine 下跑过（检查 S、N、M）。ARM64 只链接过（检查 D），**没有运行过**。

**execve** 走 core 的 `kernel_execve`（`core/task/execve.h`），和 Linux、macOS、WebAssembly worker 是同一段代码：`WorkerExec` 实现 `KernelExecHost` 的 `check`、`start_elsewhere`（多线程进程在进程内 exec，vfork 的子进程把 exec 记录交给新 worker）、`build`（`windows_image_exec_build`）和 `replace`。`replace` 提交新映像后用引擎表的 `thread_context` 把入口寄存器写进 `task->regs`，之后 execve 和别的系统调用一样经 `kernel_thread_syscall_end` 结束，适配层在系统调用后总是装回上下文。`first_safe_point`（可选）让第一个程序启动前已经可投递的信号在第一条指令前到达；x86-64 有，AArch64 还没有。gdb（`--debug gdb=PORT`，`core/vdebug/gdb_rsp`）两个引擎都接了：退出、线程结束、fork 出的 worker 都通知它。只编译过，wine 下没有跑 gdb。

## 6.6 Android 宿主（未做）

宿主是一个普通的 ARM64 APK。Android 就是 Linux 内核，所以这个宿主最大限度复用 `host/linux/` 和 `host/posix/`：差别在 libc（Bionic）和应用受的约束，不在内核接口。下面几条都要在设备上确认：

- **页大小。** 设备有 4 KiB 和 16 KiB 两种页，写监视和映射布局两种都要处理（与 macOS 的 16 KiB 页同一套做法）。
- **seccomp。** 应用进程带系统强制的过滤器；worker 自己用到的宿主系统调用必须都在允许的集合里。
- **SELinux 的应用域。** 不能 `execve` 应用可写目录里的文件，所以 worker 只能作为 APK 里的原生库加载，guest 程序由我们自己的装载器读入（今天已是如此）。
- **可执行的匿名内存。** 要确认是否允许、W^X 下怎样发布翻译；不允许时走线程化层（[32-no-jit.md](32-no-jit.md)），与 iOS 相同。
- **x18。** Android 的 AArch64 平台把 x18 留给影子调用栈。6.3 节为 Linux aarch64 列的 `-ffixed-x18` 在这里更严：worker 调用的 Bionic 和系统库也不能依赖 x18 的值被保留。
- **建进程。** 应用进程能否 fork 出子进程决定 `create_processes` 的取值；不能时沿用 iOS 的进程内配置（6.4 节，[22-single-process.md](22-single-process.md)）。
- **生命周期。** 后台的应用可能被系统回收：实例在进入后台时拍快照（[11-snapshot.md](11-snapshot.md)），回来时恢复。

## 本阶段完成后的状态

- 运行时有三个宿主：Darwin、Win32、Linux。
- 整个回归套件可以在 CI 上运行。
