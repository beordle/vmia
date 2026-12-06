# 分叉 gVisor 的可行性

问题：为了达成 vmia 的三个目标（跨宿主运行；快照跨操作系统、跨异构 CPU 还原；不依赖 hypervisor，可选接入 KVM/HVF/WHP），与其继续 vmia 的路线，不如直接分叉 gVisor 自己维护——工作量会不会小很多？

**依据的版本**

- gVisor：`github.com/google/gvisor` 主干，提交 `3cfd83e7a058f35eeb18e39cdd9bf8395015d587`（2026-12-06）。下文的 `gvisor:路径:行号` 都指这个提交，在线地址是 `https://github.com/google/gvisor/blob/3cfd83e7a058f35eeb18e39cdd9bf8395015d587/<路径>#L<行号>`。
- vmia：`main` 分支，提交 `78faa68`。

**出处标注**

- 【源码】：读过上面版本的源码，确认属实。
- 【文档】：来自 gVisor 或 vmia 仓库内的文档。
- 【推断】：根据源码、体系结构或平台常识推出，没有实测。
- 工作量全部是【推断】，依据写在第 5.3 节。

---

## 0. 结论

1. **分叉 gVisor 不会更省力，反而要多做很多。** 粗估要 **45–85 人月**，才能在 Windows 和 macOS 上回到 vmia 今天的水平：两种架构都能跑，Linux 与 Windows x64 能互相迁移快照，有统一的 CPU 模型。继续 vmia、做完三个目标，剩余约 **25–45 人月**。gVisor 在 Linux 宿主上的成熟度很高，但它几乎每一层都假设"宿主就是 Linux"：
   - 内存模型建立在 memfd 和 4K 粒度的共享映射上；
   - 执行靠 seccomp 截获或 KVM；
   - 文件服务靠 `openat` 和 `/proc/self/fd`；
   - 跨进程通信靠 futex 加共享内存。

   这些在 Windows 和 macOS 上要么没有等价物，要么语义差得多。移植它们，等于重写 vmia 已经写完的宿主层和执行层，还要额外背上 Go 运行时的适配。
2. **gVisor 当前不满足目标 2。** 它的快照只能由"同一个二进制"读回（类型指纹）；CPU 统一只靠"隐藏 CPUID 位"，不强制指令集；用户态的 `rdtsc`、`rdrand`、`xgetbv` 原生执行，不截获。CPUID faulting 失败时还会静默退回宿主 CPUID。这些都是【源码】确认的，见第 3 节。
3. **gVisor 当前也不满足目标 3 的"不依赖 hypervisor"的跨 OS 版本。** 它能在无 hypervisor 的 Linux 上运行（systrap、ptrace），这些机制在 Windows、macOS 上都不存在。要在那里跑，只能新增一个翻译型 platform，也就是把 vmia 的影子引擎搬进去。
4. **syscall 覆盖面确实更广，但差距是可数的。** 按 x86-64 表的条目算：gVisor 实现了 295 个（其中 67 个是"部分支持"），vmia 的表有 224 个。按名字比，gVisor 有而 vmia 表里没有的约 70 个，集中在 SysV IPC（x86-64 号表）、POSIX 定时器、`mq_*`、`ptrace`、`pidfd_*`、`process_vm_*`、新挂载 API、`landlock`、`io_*`（AIO）等。另外，gVisor 在 netstack、procfs、cgroupfs 等子系统上实现得更深。
5. **推荐：继续 vmia，按部件借用 gVisor 的东西，不分叉。** 最值得借的是：
   - gVisor 的 syscall 测试集（307 个 C++ 测试文件，约 16 万行，本身就是 Linux 程序，可以直接在 vmia 下运行）；
   - 若干语义实现，作为对照移植：SysV IPC、POSIX 定时器、ptrace、inotify、procfs 格式；
   - netstack，有条件地用：作为独立的网络服务进程，而不是嵌进 worker；
   - 快照的若干设计：时钟语义、后台还原、CPU 特性集记录。

   清单在第 6.3 节。

---

## 1. Sentry 及周边组件依赖的宿主机制

### 1.1 总体规模

- `pkg/sentry` 下非测试 Go 文件 786 个，约 23 万行。其中 188 个文件直接 import `golang.org/x/sys/unix`。【源码】
- 全仓库只有 4 个 `darwin` 文件，都是为了让工具链能通过类型检查的空壳，例如 `pkg/sighandling/sighandling_darwin.go` 直接返回 "not supported on Darwin"。gVisor 没有任何 Windows 构建。【源码】
- Sentry 用到的宿主 syscall 可以从它的自沙箱白名单读出来（`runsc/boot/filter/config/*.go`，加上 `pkg/sentry/platform/{systrap,kvm}/filters*.go`），共约 110 个。其中 `memfd_create`、`fallocate`、`futex`、`epoll_*`、`eventfd2`、`tgkill`、`rt_tgsigqueueinfo`、`clone`、`ptrace`、`membarrier`、`rseq`、`io_setup/io_submit`、`tee`、`preadv2/pwritev2`、`renameat2`、`statx`、`*xattr` 等都是 Linux 专有的。【源码】

### 1.2 逐项对照

难度分级：**低** = 有直接等价物，改接口即可；**中** = 有近似物，语义要补；**高** = 没有等价物，要改设计。

| 机制 | gVisor 里用在哪里 | Windows | macOS | 难度 |
| --- | --- | --- | --- | --- |
| **memfd 作为全部 guest 内存的后备文件**（MemoryFile） | `runsc/boot/loader.go:1291` 的 `memutil.CreateMemFD`；`pkg/sentry/pgalloc/pgalloc.go`：`MAP_SHARED` 映射（L962）、`MADV_HUGEPAGE`（L997）、`MADV_POPULATE_WRITE`（L1031）、`fallocate` 释放页；`pkg/sentry/platform/systrap/systrap.go:437` 也建 memfd【源码】 | 页文件支持的 section 可以代替 memfd，**但视图要按 64 KiB 对齐（地址和偏移都要）**。gVisor 的 `AddressSpace.MapFile` 要求按 4K 把 MemoryFile 的任意偏移映射到任意 guest 页（`pkg/sentry/platform/platform.go:389` 起）。私有匿名内存的写时复制也是在 Sentry 里按页换文件偏移实现的。在 Windows 上这个模型无法直接成立：vmia 已经撞上同一个限制，见 `runtime/refactor/90-known-defects.md` "Windows 的共享文件映射与 Linux 的差别" | `shm_open` 或 `mach_make_memory_entry` 可以代替 memfd，没有 `fallocate(PUNCH_HOLE)`、`MADV_POPULATE_WRITE`。Apple Silicon 的宿主页是 16K，而 gVisor arm64 的 guest 页随宿主页（`pkg/hostarch/hostarch_arm64.go:62` 的 `PageShift = hostPageShift()`） | **Windows 高（要重写 mm/pma 的后备模型），macOS 中** |
| **地址空间分离：应用在桩进程，Sentry 在另一个进程** | systrap：`subprocess_linux.go:87` 用 `clone` 建桩，L176 有 `PTRACE_DETACH`；`subprocess.go:1111` 的 `MapFile` 让桩代为 `mmap` memfd；`SupportsAddressSpaceIO() == false`（`systrap.go:374`），Sentry 经自己对 MemoryFile 的内部映射读写 guest 内存【源码】 | 能建进程，也能 `MapViewOfFile2` 进别的进程，但受 64K 粒度所限（见上）。没有任何"让另一个进程的 `syscall` 指令陷回来"的机制 | 能建进程。往别的进程里映射内存要 `task_for_pid`，需要特权或 entitlement；否则只能让桩自己 `mmap` | **高**（见第 2.3 节） |
| **seccomp `SECCOMP_RET_TRAP` 截获应用 syscall**（systrap） | `pkg/sentry/platform/systrap/README.md`；桩的过滤器在 `filters*.go`【源码】 | 没有。用户态无法截获一个进程的 syscall 指令；在 Windows 进程里执行 Linux 的 `syscall` 会直接进入 NT 内核【推断，平台常识】 | 没有 seccomp；`ptrace` 不支持 `PTRACE_SYSCALL`【推断】 | **无等价物** → 只能翻译或用 hypervisor |
| **ptrace 平台** | `pkg/sentry/platform/ptrace/` | 只有调试 API，不能截获 syscall | 被大幅阉割 | **无等价物** |
| **KVM 平台**（Sentry 自己进入 guest ring0，即 "bluepill"） | `pkg/sentry/platform/kvm/bluepill*.go`、`machine*.go`；靠信号处理函数改写 ucontext 进出 VM【源码】 | WHP 有 vCPU 和 exit 的模型，但 bluepill 依赖的"信号处理函数里切入 VM"要整体重做 | HVF 只能跑 arm64 guest；每个 vCPU 绑定线程的模型和 KVM 不同 | **高**（另写 platform，不是移植） |
| **futex，跨进程共享内存上的** | systrap 的 sysmsg 和上下文队列（`shared_context.go`、`sysmsg/`）；gofer 通道 flipcall（`pkg/flipcall/futex_linux.go`、`ctrl_futex.go`）【源码】 | `WaitOnAddress` 只在进程内有效；跨进程要命名事件或 keyed event（vmia 的 21-object-scope 用实例共享表加命名事件，见 ARCHITECTURE "process table"） | `__ulock_wait2` 加 `ULF_SHARED` 是私有 API；`os_sync_wait_on_address` 带 `OS_SYNC_WAIT_ON_ADDRESS_SHARED` 要较新的 macOS【推断】 | **中** |
| **epoll**（fdnotifier：宿主 fd 的就绪通知） | `pkg/fdnotifier/fdnotifier.go`、`poll_unsafe.go`；`fsimpl/host`、hostinet、gofer 的宿主 fd 都挂在这里【源码】 | IOCP 加 `WSAPoll`，或者 AFD 轮询；管道和控制台的就绪语义不同 | kqueue，语义接近 | **Windows 中高，macOS 低中** |
| **signalfd、eventfd、timerfd 用作宿主侧原语** | eventfd 在白名单里，用于 KVM 的 ioeventfd 和唤醒；`timer_create` 和 `setitimer` 用于 Sentry 自己的 CPU 时间采样【源码】 | 事件对象、可等待定时器 | kqueue `EVFILT_USER`、`EVFILT_TIMER` | 低中 |
| **宿主信号**：同步故障、打断、自身抢占 | `pkg/safecopy`：替换 SIGSEGV/SIGBUS 处理函数，在 Sentry 访问 guest 内存出错时恢复（`safecopy.go`、`sighandler_*.s`）；`pkg/sighandling`；systrap 用 `tgkill` 发 `SignalInterrupt`（`shared_context.go:151`）【源码】 | 没有信号。Go 运行时在 Windows 上自己装 VEH；safecopy 要改成优先于 Go 的 VEH，并识别 safecopy 的 PC 区间 | 有信号，但 `ReplaceSignalHandler` 在 darwin 上没有实现（`sighandling_darwin.go`）；Mach 异常端口和 Go 运行时的关系也要处理 | **中高** |
| **`clone`、`CLONE_FILES`、`PTRACE_O_TRACEFORK` 建桩进程** | `subprocess_linux.go:43`、`:87`、`:207`【源码】 | `CreateProcess`，桩要自带入口 | `posix_spawn` | 中（前提是保留分离模型） |
| **`/proc` 和 `openat` 系列**（gofer 与 directfs） | `pkg/sentry/fsimpl/gofer/directfs_inode.go`：L60 `openat(procSelfFD, "<fd>")` 当作 reopen，L762 `linkat` 经 `/proc/self/fd`，以及 `mknodat`、`fchownat(AT_EMPTY_PATH)`、`O_PATH` 等【源码】 | 没有 `/proc/self/fd`，没有 `O_PATH`；大小写、保留名、符号链接、权限位都要模拟。vmia 的 `host/win32/dir_fs.c` 加 `core/fs/namecodec.h` 已经做了这些 | 有 `openat` 系列，没有 `/proc/self/fd`（可用 `fcntl(F_GETPATH)` 加重开，但有竞态）、没有 `O_PATH`（macOS 13 起有 `O_SYMLINK` 和 `O_EVTONLY` 一类的替代）、没有 `AT_EMPTY_PATH` | **Windows 高，macOS 中** |
| **lisafs**（gofer 协议），`SCM_RIGHTS` 传宿主 fd | `pkg/lisafs/`、`pkg/unet`；gofer 把宿主 fd 捐给 Sentry【源码】 | 用 `DuplicateHandle` 代替 `SCM_RIGHTS`，要求有对方的进程句柄 | 有 `SCM_RIGHTS` | Windows 中，macOS 低 |
| **netstack**（`pkg/tcpip`） | 约 9.3 万行。核心只有 `errors_linux.go` 依赖 unix；宿主侧的链路层在 `pkg/tcpip/link/fdbased`（AF_PACKET、veth）【源码】 | 核心可移植；链路层要换成 TAP（wintun）或用户态 NAT 转接宿主 socket | 同左，可用 utun 或 vmnet | 核心低，链路层中 |
| **hostinet**（`--network=host`，直接用宿主 socket） | `pkg/sentry/socket/hostinet`，大量 Linux socket 选项和 `ioctl` 透传【源码】 | Winsock 语义差别大，vmia 的 `core/net/socket.c` 与 `host/win32/host_socket.c` 已经处理过 | BSD socket，接近 | Windows 高，macOS 中 |
| **自沙箱**（seccomp-bpf 白名单、namespaces、chroot、cgroups） | `runsc/boot/filter`、`runsc/sandbox`、`runsc/cgroup`【源码】 | 只能用 AppContainer 或 Job 对象（vmia 已用 AppContainer） | App Sandbox 或 `sandbox_init`（vmia 的 `host/darwin/sandbox.plist`） | 要重写；语义不对等 |
| **`runsc` 本身**（OCI 运行时、容器、`docker` 集成） | `runsc/` 约 6.2 万行【源码】 | 基本都不适用 | 基本都不适用 | 要重写一个启动器 |
| **`/proc/self/maps`、`/proc/self/mem`、`pagemap`** | MemoryFile 的零页扫描、KVM 的 vDSO 定位（`kvm/vdso_unsafe.go:59` 读 `[vdso]`）等【源码】 | 没有，要用 `VirtualQuery` 等替代 | 用 `mach_vm_region` 替代 | 中 |
| **vDSO**：Sentry 读宿主 vDSO，并给 guest 一个自己的 vDSO | `pkg/sentry/loader/vdso*`；KVM 平台还给宿主 vDSO 打补丁（`kvm/vdso_amd64.go:38`）【源码】 | guest 的 vDSO 是 gVisor 自带的，可以保留；Sentry 自己的时钟要改用 QPC | `mach_absolute_time` | 低中 |
| **Go 运行时的 linkname 依赖** | 全仓库 40 处 `go:linkname`，例如 `kvm/machine_unsafe.go:37` 的 `runtime.entersyscall`；还有 `tools/checklinkname` 专门盯住 Go 版本（`go.mod` 要求 Go 1.27.3）【源码】 | Windows 版 Go 运行时的内部结构不同，每一处都要重新核对 | 同左 | 中（且是持续负担） |

**小结【推断】：** Linux 专有依赖最深的，不在 syscall 处理函数里，而在三处地基：内存（MemoryFile 加 4K 共享映射）、执行（seccomp、ptrace、KVM）、文件（directfs、gofer）。Sentry 的 syscall 语义层（`pkg/sentry/kernel`、`vfs`、`mm` 的上半部分）本身宿主无关程度不错，但它的数据结构直接建在这三处地基上。例如 `mm` 的 pma 就是"MemoryFile 的一段 + 4K 映射"。

---

## 2. platform 层

### 2.1 接口【源码】

`pkg/sentry/platform/platform.go`：

- `Platform`（L42）：
  - `NewAddressSpace`、`NewContext`；
  - `SupportsAddressSpaceIO`：Sentry 能否直接经应用地址空间读写；
  - `MapUnit`、`Min/MaxUserAddress`；
  - `PreemptCPU`、`PreemptAllCPUs`；
  - `GlobalMemoryBarrier`；
  - `SeccompInfo`：platform 要往 Sentry 的 seccomp 白名单加什么；
  - `ConcurrencyCount`、`NumCPUs`。
- 可选接口 `TSCAdjustablePlatform`（L126）：只有 KVM 用它给 guest TSC 加偏移。
- `Context`（L224），一个应用线程：
  - `Switch(ctx, mm, ac, cpu)` 阻塞执行，直到 syscall、信号、故障或 `Interrupt`。返回 `nil` 表示一次 syscall；返回 `ErrContextSignal` 时 `SignalInfo` 带故障信息；返回 `ErrContextInterrupt` 表示被打断。
  - `PullFullState` 和 `FullStateChanged`：惰性的寄存器和 FPU 状态。
  - `Interrupt`、`Preempt`，以及 `Prepare{Sleep,Stop,Execve,Exit}`。
- `AddressSpace`（L378）：
  - `MapFile(addr, memmap.File, fr, at, precommit)`：**以文件的一段为单位映射**；
  - `Unmap`、`Release`、`PreFork`、`PostFork`、`PrepareForPtrace`、`UserModifiedGS`；
  - 可选的 `AddressSpaceIO`（`CopyIn/Out`、`SwapUint32`、`CompareAndSwapUint32`、`LoadUint32`）。

这套接口相当干净：Sentry 只把"在这个地址空间里运行这个寄存器上下文，直到需要内核介入"交给 platform。语义（syscall、信号、mm）全在 Sentry。**它与 vmia 的 `Engine` 接口（ARCHITECTURE.md "engine"）是同一种切法。**

### 2.2 三种（加一种）platform 对宿主的假设

| platform | 怎样执行应用代码 | 怎样拿回控制权 | 地址空间 | 宿主假设 |
| --- | --- | --- | --- | --- |
| systrap（默认） | 应用在桩进程的线程里原生执行 | seccomp `RET_TRAP` 产生 SIGSYS；SIGSEGV、SIGBUS、SIGFPE、SIGTRAP、SIGILL 进入桩里的 sysmsg 处理函数；信号帧在和 Sentry 共享的备用栈上（`systrap/README.md`）；双方经共享内存加 futex 交换；可选地把 `syscall` 指令改写为跳转（syscall patching，`AddressSpaceOptions.DisableSyscallPatching`） | 桩进程；Sentry 让桩代为 `mmap` memfd | Linux：seccomp、memfd、跨进程 futex、`clone`、`ptrace`（初始化）、`tgkill`、`ARCH_SET_CPUID` |
| ptrace | 原生执行于桩进程 | `PTRACE_SYSEMU` | 同上 | Linux ptrace |
| KVM | 应用在 guest ring3 原生执行；**Sentry 自己在 guest ring0**（bluepill） | VM exit，或 ring0 里的陷入 | guest 页表（`pkg/ring0/pagetables`） | `/dev/kvm`、信号、ucontext |
| slimvm（2026 年新增，`pkg/sentry/platform/slimvm/`，只有 amd64） | 与 KVM 类似的 VM 化 platform | — | — | 同属 hypervisor 一类【源码：目录与文件；细节未深入】 |

**结论【推断】：** 前两种在 Windows 和 macOS 上没有实现基础；第三、四种要换成 WHP 或 HVF 的全新实现，而且 bluepill "Sentry 进 ring0" 的技巧依赖 Linux 信号和 KVM 的具体行为，不可平移。

### 2.3 新增"翻译型" platform 的设想与冲突

设想：把 vmia 的影子引擎（`runtime/engine/shadow/*`、`runtime/arch/*/shadow_emit.c`、`shadow_entry.S`）包装成 gVisor 的一个 platform：`Switch` 在当前 OS 线程上进入翻译代码，guest 的 `syscall`、`svc` 和故障回到 `Switch` 的返回。

**冲突 1：分离地址空间，还是同址？**

- gVisor 的默认模型是**分离**：应用内存不在 Sentry 的地址空间里，Sentry 经 MemoryFile 的内部映射读写 guest 内存（systrap 的 `SupportsAddressSpaceIO() == false`）。
- vmia 是**同址**：guest 用自己的地址直接访问 worker 进程的内存。翻译后的代码不改写内存操作数（`22-single-process.md` 第 3 节），worker 的 C 代码经 `guest_copy_*` 和 `guest_memory_data()` 访问。

翻译型 platform 有两条路，都不便宜：

- **(A) 保留分离模型：翻译代码跑在桩进程里。**
  - 每次 syscall 都要跨进程往返。systrap 在 Linux 上靠共享内存加 futex 自旋，做到微秒级；Windows 没有跨进程 futex，只能用事件对象加自旋，估计每次往返 5–20 µs【推断】。vmia 今天 `getpid` 是 115 ns（`22-single-process.md` 第 6 节），这条路慢 1–2 个数量级。
  - 内存仍是 MemoryFile 的视图。Windows 上 64K 粒度的问题（第 1.2 节）原样存在。
  - 翻译器本身（C）要在桩里运行，桩还要实现代 Sentry 执行 `mmap` 等请求（相当于 systrap 的 `syscall_thread.go`）。
- **(B) 同址：翻译代码跑在 Sentry 进程里（像 KVM 平台那样让 Sentry 和应用"同处"）。**
  - **地址冲突。** Go 运行时在 `main` 之前就会占用地址：堆 arena 的提示地址在 `0xc000000000` 一带，还有 goroutine 栈、cgo 线程栈。guest 的固定地址程序（`ET_EXEC` 在 `0x400000`）、`MAP_FIXED` 和 `mmap` 提示地址都会撞上。解决办法要么是在 Go 启动前由 C 启动器预留整段 guest 区间（Go 的内存提示不可控，风险高），要么是让翻译器给 guest 访问加基址。后者正是 `22-single-process.md` 量过的"窗口"：Windows x64 只能用寄存器变体，解释器类负载慢 20%–60%。
  - **mm 要重写。** pma 的"MemoryFile + 4K 共享映射"在 Windows 上要换成私有内存。私有匿名内存的写时复制（gVisor 在 Sentry 里按页换 MemoryFile 偏移）也要改成 vmia 那样的"每 guest 进程一个宿主进程、fork 时拷贝或推测"（`20-speculative-fork`）。而这又与 gVisor"一个 Sentry 进程装下整个沙箱的所有 guest 进程"的模型冲突：gVisor 的 fork 不建宿主进程，只建新的 `MemoryManager`。也就是说，同址意味着所有 guest 进程共享一个宿主地址空间，正是 vmia 评估过、判定不划算的"单进程窗口"模型。
  - **故障路由。** 翻译代码里的 SIGSEGV（macOS）或 VEH 异常（Windows）要先于 Go 运行时的处理函数被识别并转成 `Switch` 的返回。gVisor 的 safecopy 在 darwin 上没有实现（`sighandling_darwin.go`）；Windows 上 Go 的 VEH 会把未知的访问违例当作致命错误。
  - **GC 与抢占。** 执行 guest 代码的线程必须对 Go 运行时表现为"在 syscall 里"（`entersyscall`、`exitsyscall`，KVM 平台的做法见 `kvm/machine_amd64.go:417`），否则 stop-the-world 会一直等一个永远不到达安全点的线程。这又要通过 linkname 碰运行时内部，绑死 Go 版本。

**结论【推断】：** 翻译型 platform 在技术上可以做，但做出来就是"vmia 的影子引擎、vmia 的每进程一个宿主进程模型、vmia 的 Windows 内存层"装进了一个以 Linux 为前提的 Sentry。要么接受 (A) 的 syscall 延迟，要么接受 (B) 的 mm 重写和"所有 guest 进程同一地址空间"带来的隔离、窗口代价。两者都没有让工作量变小。

---

## 3. 快照

### 3.1 gVisor 怎样组织状态【源码、文档】

- **stateify**：在类型上加 `// +stateify savable` 注解，由生成器产生 `StateSave`、`StateLoad`。全仓库约 1177 处。`pkg/state` 序列化整张 Go 对象图（指针、环、切片共享底层数组、接口按注册的类型名解析），并支持有顺序依赖的 `afterLoad` 回调（`pkg/state/README.md`）。
- **关键限制**（`pkg/state/README.md`）：*"Streams can only be loaded by the binary that saved them (more precisely, by a binary with the same registered types; this is checked with a schema fingerprint)."* 也就是说，快照不跨版本，也不跨"类型集合不同"的构建。
- **内存**单独存放：MemoryFile 的内容是另一个文件（pages file），支持压缩、跳过全零页、`O_DIRECT`、后台还原，缺页时优先加载（`g3doc/user_guide/checkpoint_restore.md`；`pkg/sentry/pgalloc/save_restore.go`）。
- **文件系统**：gofer 挂载在 `CompleteRestore` 时按路径重新打开，并校验文件类型和设备号（`fsimpl/gofer/save_restore.go:269`、`:370-381`）。宿主 fd（`fsimpl/host`）原则上不可保存：`beforeSave` 直接 `panic("host.inode is not savable")`，例外是捐入的、可按 key 重新绑定的 fd（`fsimpl/host/save_restore.go:47-99`）。
- **网络**：`--network=sandbox` 下 netstack 整体由 stateify 保存；`--network=host` 下已连接的 socket 恢复后返回 `ECONNRESET`，监听 socket 重新创建（文档 "Networking" 一节）。
- **时钟**：`CLOCK_MONOTONIC` 不计入停顿；`CLOCK_BOOTTIME` 和 `CLOCK_REALTIME` 跳过停顿时间（文档 "Clocks"；`pkg/sentry/kernel/timekeeper.go:69-120`）。和 vmia 的时钟偏移做法一致（`11-snapshot.md` "时钟"）。

### 3.2 CPUID、`rdtsc`、XCR0 的现状（源码核对）

| 问题 | 结论 | 出处 |
| --- | --- | --- |
| 是否用 CPUID faulting | **是。** systrap 和 ptrace 在桩里调用 `arch_prctl(ARCH_SET_CPUID, 0)`；CPUID 指令以 SIGSEGV 回到 Sentry，`platform.TryCPUIDEmulate` 按 Sentry 的 `FeatureSet` 回答。KVM 用 `MSR_MISC_FEATURES_ENABLES` 开启 | 【源码】`systrap/subprocess_amd64.go:181-182`、`subprocess_linux.go:144-146`、`systrap/systrap.go:220-221`、`platform/cpuid_amd64.go`（`TryCPUIDEmulate`）、`kvm/machine_amd64_unsafe.go:171-186` |
| CPUID faulting 不可用时 | **静默退回宿主 CPUID**：注释 "This may fail on older kernels or hardware, so we just disregard the result. Host CPUID will be enabled." 某些云虚拟机、AMD 较老的型号没有 CPUID faulting，此时 guest 看到的就是宿主 CPU | 【源码】`systrap/subprocess_amd64.go:172-176` |
| 还原时是否检查 CPU 特性集 | **是。** 快照记录 `featureSet`；还原时 `CheckHostCompatible` 要求它是宿主特性集的子集（忽略 VMX、SVM），并要求 **cache line 大小相同**；arm64 上的架构检查是空操作 | 【源码】`pkg/sentry/kernel/kernel.go:1129`、`pkg/cpuid/cpuid.go:254-272`、`cpuid_amd64.go:557-570`、`cpuid_arm64.go:129` |
| 怎样统一 CPU 特性 | 通过注解 `dev.gvisor.internal.cpufeatures` 给出**允许**的特性列表，只把交集暴露给 guest | 【文档】`checkpoint_restore.md` "Checkpoint & Restore with different CPU features"；【源码】`runsc/specutils/specutils.go:99` |
| 是否强制指令集 | **否**（systrap、ptrace）。CPUID 只是"不告诉"，guest 执行宿主有、模型没有的指令照样成功；不用 CPUID 而直接试探指令的程序（以及 JIT）会用上宿主特性，迁到缺这些特性的机器就 SIGILL | 【推断】原生执行没有指令级检查点；对照 vmia 的 `abi/cpu_model.h` 开头的注释 |
| `rdtsc` 是否截获 | **否**（systrap、ptrace）。没有设置 `PR_SET_TSC`，Sentry 对 guest 的 `prctl(PR_SET_TSC)` 也只报告未实现（落入 `EmitUnimplementedEvent`）。只有 KVM 平台有 TSC 偏移（`TSCAdjustablePlatform`、`kvm/vdso_*` 给 vDSO 的读数减偏移） | 【源码】`syscalls/linux/sys_prctl.go:354-370`、`platform/platform.go:126`、`kvm/vdso_amd64.go:38`、`kvm/machine_arm64_unsafe.go:292-313` |
| `rdrand`、`rdseed` | 原生执行，不截获（只能用 CPUID 隐藏） | 【推断】同上 |
| XCR0、`xgetbv` | **不截获**：用户态的 `xgetbv` 不受 CPUID faulting 影响，guest 读到的是宿主 XCR0。FPU 状态缓冲的大小取自宿主 CPUID（`fpu_amd64.go:98-105` 的 `HostFeatureSet().ExtendedStateSize()`）。还原时按 `SupportedXFeatureStates`（x87、SSE、AVX、AVX-512）校验并忽略 MPX 和 PKRU；AMX 还不支持 | 【源码】`pkg/sentry/arch/fpu/fpu_amd64.go:70-92`、`:98-133`；`pkg/cpuid/cpuid_amd64.go:425-504`（宿主 XCR0 只用来算 AMX 的大小） |
| aarch64 页大小 | guest 页大小**随宿主**（`PageShift = hostPageShift()`），所以 4K 宿主和 16K 宿主之间的快照不可互还 | 【源码】`pkg/hostarch/hostarch_arm64.go:62` |

**对比 vmia【源码】：**

- `abi/cpu_model.h` 用具名基线（x86-64-v1 至 v4、armv8 的几种），统一管理 CPUID 叶 1、7、0xd、0x80000001、XGETBV、AT_HWCAP 和 `/proc/cpuinfo`。
- 翻译器按指令查表，模型里没有的特性一律 SIGILL（`arch/*/insn_isa.c`）。
- `arch/x86_64/insn_policy.h` 对 CPUID、RDTSC、RDTSCP、RDRAND、RDSEED、XGETBV 各有 run、emulate、forbid 三种策略；emulate 的 RDTSC 读 guest 单调时钟（`engine/shadow/x86_64.c:465-492`）。
- 页大小固定为 guest ABI 的常量（`11-snapshot.md` "兼容" 第 5 条）。

**vmia 自己的缺口（这次调研发现）：** aarch64 翻译器对 `CNTVCT_EL0`、`CNTFRQ_EL0` 原样执行（`arch/aarch64/shadow_emit.c` 约 L979-1010 只模拟了 ID 寄存器和少数几个系统寄存器）。异构 aarch64 宿主的计数器频率不同（Apple 是 24 MHz，ARMv8.6 及以后是 1 GHz，部分 Windows on ARM 是 19.2 MHz【推断】），还原后 guest 自己基于计数器的计时会出错。建议纳入 `insn_policy` 的同类处理。【源码确认缺口，频率值为推断】

### 3.3 要做到"跨操作系统、跨异构 CPU"，gVisor 还缺什么【推断，依据如上】

1. **流格式。** stateify 流绑定二进制（类型指纹）。Windows 版和 Linux 版的 Sentry 只要有任何宿主相关的可保存字段（宿主 fd 号、宿主路径、平台状态），类型集合就不同，快照不互通。要么把所有可保存类型做成宿主无关（等于大规模审计 1177 个类型），要么另写一个稳定格式。vmia 的格式从设计上就是逐字段、带版本、不含宿主值的（`11-snapshot.md` "兼容"）。
2. **CPU 统一。**
   - 要有强制指令集，而不只是隐藏 CPUID。在原生执行的 platform 上做不到，只能在翻译型或 VM 型 platform 上做。
   - 要截获 `rdtsc`、`rdrand` 和 `xgetbv`。
   - FPU 缓冲要改成按 guest 模型而不是按宿主定大小。
   - CPUID faulting 不可用时要拒绝运行，而不是静默退化。
3. **页大小。** arm64 要固定 guest 页大小，并让 MemoryFile 和映射在 4K、16K 宿主上都能表达。
4. **宿主文件句柄。** gofer 按路径重新打开，并校验类型和设备号；跨 OS 时设备号必然不同，需要 vmia 那样的"按 guest 路径重新绑定"规则（`restore_mount`、`--remap`）。宿主 fd（`fsimpl/host`）基本不可保存。
5. **网络。** netstack 可以整体保存，但它对外的链路层（veth、AF_PACKET）在新宿主上要重新接上。外部 TCP 连接的对端状态本来就无法迁移，这一点两条路线一样。
6. **内存文件格式。** MemoryFile 的 pages file 与 Linux 的 memfd 布局（含大页对齐）相关。Windows 上 MemoryFile 若改成私有内存模型（第 1.2 节），保存格式也要随之改。
7. **平台状态。** systrap 的桩、syscall patching 的痕迹（被改写的 `syscall` 指令在 guest 内存里）在还原后由新 platform 重建；跨平台还原时要确保 guest 内存里没有平台专属的改写。gVisor 已有 `DisableSyscallPatching` 的机制，但"systrap 打过补丁的内存，在翻译型 platform 上还原"没有现成路径。

---

## 4. Go 运行时作为"内核"在 Windows、macOS 上

| 方面 | 问题 | 判断 |
| --- | --- | --- |
| 信号与异常 | Sentry 自身依赖信号：safecopy、平台打断、`SIGPROF` 抢占。Windows 没有信号，Go 用 VEH 和 `SuspendThread` 抢占；safecopy 和翻译代码的故障都要先于 Go 的 VEH 处理。macOS 上 Go 走 libSystem，`ReplaceSignalHandler` 未实现 | 可以做，属于运行时边缘的精细工作，容易随 Go 版本坏掉【推断】 |
| 原始 syscall | gVisor 普遍用 `RawSyscall` 和 `hostsyscall`。macOS 不承诺 syscall ABI，Go 自 1.12 起在 darwin 上强制经 libc；Windows 没有这个概念 | 每处宿主调用都要改成经宿主抽象层，约涉及 188 个文件【源码统计；工作量推断】 |
| 线程模型 | 每个 guest 任务是一个 goroutine，`Switch` 期间占住一个 OS 线程。KVM 平台用 `entersyscall`、`exitsyscall`（linkname）让调度器释放 P。翻译型 platform 必须照做，否则 GC 的 stop-the-world 会挂起 | 可以做，但依赖 linkname（40 处）和 `checklinkname`，每次升级 Go 都要复核【源码】 |
| GC 停顿 | Go 的 STW 通常不到 1 ms，但 Sentry 的对象图很大（每个 dentry、vma、socket 都是 Go 对象），并发标记会占 CPU；gVisor 线上会调 GOGC。对 GUI、音频、低延迟场景（vmia 有桌面、音频、摄像头的用例，见 `runtime/README.md`），尾延迟比 C 实现难控制 | 风险中等【推断】 |
| 内存占用 | Sentry 常驻在几十 MB 级，Go 堆加 MemoryFile；vmia 的 worker 是 C，没有 GC 堆 | 对桌面应用场景是劣势【推断】 |
| 性能 | 翻译型 platform 的 CPU 密集部分与 vmia 相同（同一个翻译器）。syscall 路径：同址方案多一次 `exitsyscall` 和 goroutine 调度（百纳秒级）；分离方案多一次跨进程往返（Windows 估计微秒到十几微秒） | 同址最多与 vmia 持平，分离方案明显更慢【推断】 |

---

## 5. 对照 vmia

### 5.1 vmia 的现状（据 `runtime/refactor/` 与源码）

**宿主与架构矩阵**（`runtime/worker/`）：`linux_x86_64`、`win32_x86_64`、`win32_aarch64`、`darwin_aarch64`、`darwin_x86_64`（经 Rosetta，`ARCHITECTURE.md` "Apple Silicon 的两条执行路径"）。**没有 `linux_aarch64` worker**（`host/linux` 只有 `shadow_x86_64.c`）。

**代码规模：** `core` 约 6.0 万行，`host` 约 2.7 万行，`arch` 加 `engine` 约 0.9 万行，`abi` 约 0.2 万行，`worker` 约 0.5 万行；共 156 个提交。

| 目标 | 已完成 | 还缺（出处） |
| --- | --- | --- |
| **1. 跨宿主运行** | 五个 worker 已有。core 是唯一的语义层，有 syscall 描述表（`core/syscall_table.c`）、挂载表、进程表、实例共享对象（Linux x86-64 和 Windows x64 上的 G1–G6 大部分）。影子引擎是唯一的执行方式（原地执行已退役，`01-engines.md`）。Windows fork 已经由快照实现 | `linux_aarch64` worker。macOS 实例共享内存（G11）和进程表（`23-roadmap.md` 1.1-8、1.3）。Windows ARM64 和 macOS 的改动多只做了编译验证（`90-known-defects.md` "原地执行退役之后"）。拆进程大锁（1.2）。worker 瘦身、删 `GuestHost`（1.3）。SysV、rlimit、pidfd、inotify 的实例化（1.1-7） |
| **2. 快照跨 OS、跨异构 CPU** | 宿主无关的流格式，节有版本。Linux x86-64 和 Windows x64 双向迁移有自动测试（`tests/migrate`）。黄金快照有兼容检查。具名 CPU 基线、指令集强制、CPUID、XGETBV、RDTSC、RDRAND 策略已经做了。guest 时钟偏移。信号帧随记录的模型。Windows x64 有多进程会话快照（共享格式 v2）。macOS aarch64 有桌面检查点（`runtime/README.md` "macOS desktop checkpoints"） | 格式 1（对象存储、惰性恢复，`11-snapshot.md` "格式 1"，尚未实现）。Linux 多进程快照（13-broker 第 9 节）。aarch64 跨宿主迁移（Windows ARM64 ↔ macOS）尚未接通，macOS guest 内存要先迁到 `MmSpace`（`11-snapshot.md` "尚缺"）。AF_UNIX、定时器、itimer、宿主文件共享映射等不保存。aarch64 的 `CNTVCT_EL0` 未虚拟化（本次发现）。Windows 固定地址程序 |
| **3. 不依赖 hypervisor，可选加速** | 已经不依赖 hypervisor。地址空间和执行上下文的两轴设计已经定好（`22-single-process.md`） | 把 engine 的全局状态改成每个地址空间一个 `ShadowSpace`（`24-core-layout.md` 第 2 节）。`MmSpace` 带基址和上限。`host/hv/` 的 KVM 原型，以及之后的 WHP、HVF（`23-roadmap.md` 1.4） |

### 5.2 兼容性：syscall 覆盖面

- **表的条目**【源码统计】：
  - gVisor 的 amd64 表（`pkg/sentry/syscalls/linux/linux64.go` 的 `AMD64`）有 385 个编号条目：`Supported` 182 个，`SupportedPoint` 46 个，`PartiallySupported` 59 个，`PartiallySupportedPoint` 8 个，共 **295 个有实现**；另有 90 个返回错误（`Error`、`ErrorWithEvent`、`CapError`）。
  - vmia 的 `core/syscall_table.c` 有 x86-64 条目 **224 个**（`BOTH` 186 个，`X86` 38 个；另有 aarch64 专有 19 个）。
- **按名字比，gVisor 有而 vmia x86-64 表没有的**（共 71 个）：
  - 内存策略和锁：`alarm`、`mlock`、`mlock2`、`mlockall`、`munlock`、`munlockall`、`mbind`、`get_mempolicy`、`set_mempolicy`；
  - SysV IPC：`shm*`、`sem*`、`msg*`；
  - POSIX 消息队列和定时器：`mq_open`、`mq_unlink`、`timer_*`（5 个）；
  - 进程相关：`times`、`ptrace`、`process_vm_readv`、`process_vm_writev`、`pidfd_open`、`pidfd_getfd`、`pidfd_send_signal`、`execveat`、`setns`、`personality`、`restart_syscall`；
  - 文件 I/O：`close_range`、`copy_file_range`、`sendfile`、`readahead`、`fadvise64`、`sync`、`syncfs`、`sync_file_range`；
  - AIO 和 io_uring：`io_setup`、`io_submit`、`io_getevents`、`io_cancel`、`io_destroy`、`io_uring_enter`；
  - 新挂载 API：`fsopen`、`fsconfig`、`fsmount`、`move_mount`、`open_tree`、`pivot_root`；
  - 安全：`landlock_*`、`keyctl`、`bpf`；
  - 系统管理：`sethostname`、`setdomainname`、`syslog`、`clock_settime`、`ioprio_get`、`ioprio_set`、`sched_getattr`、`sched_setattr`。
- **反过来**，vmia 有而 gVisor 不支持的：`fchmodat2`、`sched_setparam`。
- **表里有不等于实现得深。** vmia 的 `io_uring_setup` 有条目但不实现（`core/syscall.c:969`）。gVisor 的 59 个"部分支持"也各有缺口。真正的差距还在子系统的深度上：
  - netstack，完整的 TCP/IP 和它的快照；
  - procfs 和 sysfs 的覆盖面，以及 cgroupfs；
  - ptrace 和 seccomp 的完整语义；
  - 多年的 syscall 测试积累。

  **粗略地说，gVisor 在 syscall 广度上领先约 30%，在测试覆盖上领先更多**【推断】。这部分差距可以按需求逐项补，也可以直接借 gVisor 的测试集来度量（第 6.3 节）。

### 5.3 剩余工作量估计（人月，【推断】）

**依据：**

- 第 1、2 节逐项列出的移植点和受影响的代码量（gVisor 侧有 188 个 Sentry 文件直接调用宿主 syscall）；
- vmia 实现同类部件实际用掉的代码规模：`host/win32` 加 `host/darwin` 加 `host/posix` 约 2.7 万行 C，引擎约 0.9 万行；
- `23-roadmap.md`、`11-snapshot.md` 列出的剩余步骤及其行数估计（例如格式 1 的改动合计约 +4000 行）；
- 一个熟悉该领域的工程师每月约 1500–3000 行有测试的系统代码，真机验证另算。

区间宽，是因为 Windows 内存模型和 Go 运行时适配都有"做到一半才知道"的风险。

| 工作 | 分叉 gVisor | 继续 vmia |
| --- | --- | --- |
| 宿主抽象层：把 Sentry 的直接宿主调用收进接口；runsc 换成跨平台启动器 | 8–12（188 个文件；启动器、沙箱、控制通道重写） | 0（已经有 `Host` 接口族） |
| 内存：Windows 上的 MemoryFile 和 pma 模型；macOS 的 16K 页 | 8–14（mm 的后备模型重做，fork 语义改动） | 1–2（`MmSpace` 带基址；aarch64 macOS 迁到 `MmSpace`） |
| 执行：翻译型 platform（x86-64、aarch64）；与 Go 运行时的故障、抢占集成；Windows VEH 和 macOS 信号 | 8–14（翻译器可以从 vmia 拿，集成和 Go 侧是新增） | 0–1（已有；共享翻译层的收尾见 `16-shared-translation-layer`） |
| 文件：Windows 和 macOS 的宿主文件系统提供者（替代 gofer 和 directfs）；跨进程通道（替代 flipcall 的 futex） | 6–10 | 0（已有 `dir_fs`、代理文件系统、namecodec） |
| 事件和网络：fdnotifier 改用 IOCP、kqueue；netstack 的链路层或 hostinet 的 Winsock 语义 | 4–7 | 0–1 |
| 跨宿主运行的补全：`linux_aarch64`；macOS 实例（G11）和进程表；Windows ARM64 真机验证；拆大锁；worker 瘦身 | 已含在上面各行；外加真机验证 2–4 | 8–14 |
| 快照：稳定格式；宿主无关的类型；文件、挂载的重新绑定；平台状态 | 6–12（stateify 的类型指纹和 1177 个类型的审计，或者另写格式） | 6–10（格式 1、多进程、aarch64 迁移、定时器和 AF_UNIX 等） |
| CPU 统一：强制指令集；`rdtsc`、`rdrand`、`xgetbv` 截获；FPU 布局；arm64 计数器 | 3–5（翻译型 platform 上从 vmia 移植；原生 platform 上做不到） | 0.5–1（只差 aarch64 计数器和一些细节） |
| hypervisor 加速（可选）：KVM、WHP、HVF | 4–8（KVM 现成；WHP、HVF 要另写 platform） | 6–10（`host/hv/` 共用页表和 vCPU 循环，三个后端） |
| syscall 广度：补上第 5.2 节的约 70 个以及深度 | 0 | 4–8（按需求优先级挑着做；借 gVisor 的测试集度量） |
| **合计（达到三个目标）** | **约 45–85 人月** | **约 25–45 人月** |
| 持续成本 | 跟进上游：gVisor 几乎每天都有提交。一个改动 188 个以上文件、重写 mm 后备模型的分叉，实际上无法再 rebase，只能变成硬分叉，失去上游的修复和新特性；不然每季度要付出 1–2 人月的合并成本。Go 版本升级时还要复核 linkname | 自己维护，没有上游合并负担 |

分叉路线的"白拿"部分（syscall 广度、netstack、测试）大约值 6–12 人月，已经在上表里体现为"syscall 广度 0"。即便如此，总量仍然更大：这些部件建在必须重写的地基上，而 vmia 的地基恰好就是三个目标所需要的。

---

## 6. 结论

### 6.1 推荐：继续 vmia，按部件借鉴 gVisor，不分叉

理由：

1. **三个目标的难点恰好是 gVisor 的空白，而 vmia 的强项。** 跨宿主执行（翻译引擎），跨宿主内存和文件层（Windows 的 64K 粒度、名字编码），可迁移、可强制的 CPU 模型，宿主无关的快照格式——这几样 vmia 都已经做完或接近做完，gVisor 一样都没有。gVisor 的强项（Linux 宿主上的纵深防御、syscall 广度、容器生态）对这三个目标贡献有限。
2. **gVisor 的接口切法和 vmia 是同构的**（platform 对应 Engine，Sentry 对应 core，gofer 对应宿主文件系统提供者）。所以真正的差异在实现所基于的宿主假设上，分叉不会省下"设计"，只会把"重写地基"的工作从 C 换到 Go，还多出 Go 运行时适配。
3. **快照可移植性要求格式自己掌控。** stateify 绑定二进制，这与"跨构建、跨 OS 还原"的目标在设计上就冲突。

### 6.2 主要风险

**继续 vmia 的风险：**

- syscall 广度与深度的长尾。用 gVisor 测试集量化，并按应用需求排序，可以缓解。
- 真机验证的缺口：macOS、Windows ARM64 的大量改动只经过编译。
- 安全边界：guest 能写 worker（`16-isolation.md` 第 6 节）。gVisor 在这一点上远强于 vmia；如果"安全隔离"将来成为硬性要求，这是 vmia 要单独补的大项。

**分叉 gVisor 的风险：**

- Windows 内存模型要重写，工作量不确定；
- Go 运行时内部的 linkname 和故障处理绑定 Go 版本；
- 分叉不可 rebase；
- GC 带来的尾延迟和常驻内存对桌面场景不利；
- 快照格式不能跨构建。

### 6.3 可以直接借鉴、移植到 vmia 的部件

| 部件 | gVisor 位置 | 怎样用 | 价值 |
| --- | --- | --- | --- |
| **syscall 测试集** | `test/syscalls/linux/*.cc`（307 个文件，约 16 万行 gtest），以及 `test/syscalls/BUILD` 的分组 | 静态编译成 Linux 程序，在 vmia 各 worker 下运行，接进 `tests/`，与 LTP 并列。注意许可证（Apache-2.0）的署名要求 | **最高**：直接量化兼容性差距，也是回归网 |
| SysV IPC、POSIX 消息队列、POSIX 定时器的语义 | `pkg/sentry/kernel/{shm,semaphore,msgqueue,mq}`、`pkg/sentry/kernel/posixtimer.go`、`syscalls/linux/sys_timer.go` | 对照移植到 `core/ipc/`、`core/task/`，套用 vmia 的实例共享表（`21-object-scope.md`） | 高：补 x86-64 号表的缺口 |
| ptrace | `pkg/sentry/kernel/ptrace*.go` | 对照移植（调试器、strace 类工具） | 中 |
| seccomp-bpf 解释器与优化器 | `pkg/bpf/interpreter.go`、`pkg/seccomp` | vmia 已有 `core/task/seccomp.c`，可以对照其 BPF 语义和边界情况 | 中 |
| procfs 和 sysfs 的格式 | `pkg/sentry/fsimpl/proc/*`、`fsimpl/sys/*` | 对照文本格式，补 vmia 的 `core/fs/procfs.c`（`/proc/<pid>` 的 `vsize`、`rss` 等缺口，见 `90-known-defects.md`） | 中 |
| CPU 特性表 | `pkg/cpuid/features_amd64.go`、`static_amd64.go`（`Static` 和 `Fixed()`）、`hwcap_*` | 作为 `abi/cpu_model.c` 的对照表，核对特性名、`/proc/cpuinfo` 文本、XSAVE 分量的处理（例如 AMX 在 0xd 叶上的修正，`cpuid_amd64.go:488`） | 中 |
| 快照的设计经验 | `checkpoint_restore.md` 的 Clocks 一节、后台还原与缺页优先、跳过零页、`CheckHostCompatible` 的 cache line 检查 | 对照 `11-snapshot.md` 的格式 1、惰性恢复；**cache line 大小**这一条，vmia 的 `guest_cpu_model_check` 可以考虑加上（影响 `CLFLUSH` 的正确性） | 中 |
| netstack | `pkg/tcpip`（核心约 9.3 万行，只有 `errors_linux.go` 用到 unix） | **不嵌进 C 的 worker。** 可选的做法是独立的网络服务进程：Go 写的 netstack，加 wintun、utun 或用户态 NAT 链路，经实例通道或共享内存环给 worker 提供"虚拟网卡"；vmia 的 `core/net` 只需要一个新的 socket 后端。好处：TCP 语义一致；loopback 和内部连接可以随快照保存（netstack 自带 stateify，但服务进程要和 worker 的快照协同）。代价：多一个进程和一个 Go 运行时；对外连接照样不可迁移。tailscale 在 Windows、macOS、iOS 上就这样用 netstack【推断：公开项目 `tailscale/wgengine/netstack`，未在本次核对】 | 视需求：如果 vmia 现在基于宿主 socket 加 SOCKS5 出口的方案（`10-network.md`）够用，就不做 |
| KVM 平台的经验 | `pkg/sentry/platform/kvm/`（vCPU 池、地址空间切换、`immediate_exit`、TSC 偏移、vDSO 补丁）、`pkg/ring0/pagetables` | 作为 `host/hv/` 的 KVM 原型的参考：页表维护、vCPU 打断、VM exit 处理 | 中（等 1.4 开工时） |

**不建议借的：**

- stateify（Go 专用，而且绑定二进制）；
- gofer、lisafs（Linux 宿主专用，vmia 已有等价物）；
- systrap、ptrace platform（宿主不支持）；
- runsc（OCI 容器生态，与目标无关）。

---

## 附录 A：本次核对过的关键源码位置（gVisor `3cfd83e`）

- platform 接口：`pkg/sentry/platform/platform.go`（L42 `Platform`、L126 `TSCAdjustablePlatform`、L224 `Context`、L378 `AddressSpace`、L445 `AddressSpaceIO`）
- systrap：
  - `pkg/sentry/platform/systrap/README.md`
  - `systrap.go`：L220-221 CPUID 仿真，L374 不支持 AddressSpaceIO，L437 memfd
  - `subprocess_linux.go`：L43、L87、L144-146、L176、L207
  - `subprocess_amd64.go:172-182`
  - `subprocess.go:1111`
  - `shared_context.go:151`
- CPUID：`pkg/sentry/platform/cpuid_amd64.go`；`pkg/cpuid/cpuid.go:243-272`；`pkg/cpuid/cpuid_amd64.go:425-504`、`:550-570`；`pkg/cpuid/cpuid_arm64.go:128-130`；`pkg/sentry/kernel/kernel.go:1120-1131`；`runsc/specutils/specutils.go:99`
- KVM：`pkg/sentry/platform/kvm/machine_amd64_unsafe.go:171-186`、`machine_amd64.go:172`、`:417-420`、`machine_unsafe.go:37-41`、`vdso_unsafe.go`、`vdso_amd64.go:38`
- TSC：`pkg/sentry/syscalls/linux/sys_prctl.go:354-370`；`pkg/sentry/time/host_tsc.go`、`sampler.go:49`
- FPU：`pkg/sentry/arch/fpu/fpu_amd64.go:70-133`
- 页大小：`pkg/hostarch/hostarch_arm64.go:62`
- 内存：`pkg/sentry/pgalloc/pgalloc.go:962`、`:997`、`:1031`；`runsc/boot/loader.go:1291`；`pkg/sentry/memmap/memmap.go`（`MapInternal`、`DataFD`）
- 文件：`pkg/sentry/fsimpl/gofer/directfs_inode.go`、`save_restore.go:211-381`；`pkg/sentry/fsimpl/host/save_restore.go:44-99`；`pkg/flipcall/futex_linux.go`、`ctrl_futex.go`
- 快照：`pkg/state/README.md`；`g3doc/user_guide/checkpoint_restore.md`；`pkg/sentry/kernel/timekeeper.go:69-120`
- 自沙箱白名单：`runsc/boot/filter/config/*.go`
- syscall 表：`pkg/sentry/syscalls/linux/linux64.go`（`AMD64`）
- darwin 空壳：`pkg/sighandling/sighandling_darwin.go`、`pkg/sentry/platform/platforms/platforms_darwin.go`
- Go 版本：`go.mod`（`go 1.27.3`）；`tools/checklinkname/`

## 附录 B：统计方法

- gVisor syscall 计数：从 `linux64.go` 截出 `AMD64 = &kernel.SyscallTable{...}`，按 `^\s*[0-9]+:` 计条目，按 `syscalls.<Kind>` 分类。
- vmia：`core/syscall_table.c` 按 `X86(`、`BOTH(`、`A64(` 计数；名字差集用 `comm` 比较。
- 代码规模：非测试 `.go` 文件的 `wc -l`（含注释和空行）。vmia 统计的是 `.c`、`.h`、`.S` 文件。
