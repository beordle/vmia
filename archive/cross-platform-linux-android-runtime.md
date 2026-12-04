# 跨平台 Linux ELF 与 Android 运行时

设计与验证记录 · 2026-12-01 · 参考项目更新于 2026-12-02

目标是在原厂 macOS、Windows 和 Linux 上用普通应用权限运行现成的 Linux ELF，包括静态程序、依赖 `ld.so` 和 rootfs 的动态程序，以及有窗口的应用。先交付 macOS Apple Silicon 路径，同时按 **Windows 笔记本关闭硬件虚拟化** 的条件设计 Windows x86-64 后端。Windows 上运行 Android 用户态和 APK 是明确方向，Android 与 iOS 作为宿主另有各自的实现约束。

当前方案是 **同架构原生执行、用户态 Linux 内核、宿主进程隔离**。我们自己实现 ELF 装载、ABI 适配和 Linux 语义，各宿主只提供普通进程、硬件 MMU、线程、映射与 IPC。Mac 路径须在不使用 `Hypervisor.framework` 或 `Virtualization.framework` 的条件下验收。**即使漏改一条客机指令，宿主沙箱仍须约束客机能够使用的权限。**

## 一、整体结构

```mermaid
flowchart TB
    R[Linux 或 Android rootfs] --> L[ELF loader 与可执行映射管理]
    L --> E[执行后端 原生改写或跨架构翻译]
    E -->|Linux syscall 与异常| K[用户态 Linux 内核]
    K -->|返回寄存器与调度结果| E
    K --> P[宿主后端 内存映射 线程 IPC]
    K -->|受限 IPC| B[独立宿主服务 文件 网络 图形]
    B --> H[宿主文件系统 网络 窗口 GPU]
```

| 层 | 共用职责 | 宿主或 ISA 相关职责 |
| --- | --- | --- |
| 装载 | 解析 ELF 和 `PT_INTERP`，建立地址空间、初始栈与 `auxv`，维护 rootfs 内的程序入口 | 映射权限、地址保留、可执行代码发布、页粒度差异 |
| 执行 | 定义进入客机、退出、异常和寄存器状态的接口 | ARM64 与 x86-64 指令改写，宿主寄存器 ABI，跨架构翻译缓存 |
| Linux 内核 | `Process`、`Task`、PID/TID、地址空间、FD、信号、等待队列、VFS 和 syscall 语义 | 通过宿主后端调用内存、线程、事件和 IPC 原语 |
| 宿主服务 | 按工作空间策略授权资源，验证请求和句柄 | macOS App Sandbox、Windows AppContainer、Linux 沙箱及平台图形接口 |

一个工作空间暂定为一个信任域。同一个 Linux 地址空间由一个受限宿主进程承载，一个客机线程对应一个宿主线程。`fork` 等产生独立 Linux 地址空间的操作仍须保留其内存、进程和 FD 语义，即使父子程序互信。兼容布局下，普通内存访问直接由宿主页表和硬件 MMU 执行。

虚拟内核拥有 Linux 语义。例如 `clone` 由它分配 Linux TID、建立子线程上下文并处理 `CLONE_SETTLS` 和 TID 写入，宿主线程只提供执行载体。它决定 `FUTEX_WAIT` 比较、入队、唤醒和退出通知的顺序。宿主管理真实线程、地址空间和权限。当前部分虚拟内核状态仍在执行器进程内，客机原生代码可以破坏同进程状态。持有外部权限的服务运行在独立进程，IPC 请求和传入句柄都按沙箱外部输入处理。使信任域之间真正隔离的依据是宿主进程和资源权限。

## 二、ELF 装载、改写和性能

### ELF 与可执行映射

1. ELF loader 按 `PT_LOAD` 映射段、清零 `BSS`，为栈、代码、数据和改写跳板保留合适的地址范围。静态 ELF 进入自己的 `e_entry`。动态 ELF 从客机 rootfs 解析 `PT_INTERP`，建立 `argc`、`argv`、环境和 `auxv`，先进入对应的 musl、glibc 或 Bionic 链接器。
2. 客机链接器继续解析依赖、符号和重定位。运行时须管理 `execve`、`dlopen` 引出的文件映射以及 `mmap`、`mprotect` 授予执行权限的入口。文件里的原始 ELF 可以保留，进程使用经过处理的内存映像或 AOT 缓存。
3. 同架构代码保留兼容的指令，改写 Linux `svc` 或 `syscall`、冲突的寄存器访问和其他需要接管的路径。改写时处理原始指令边界、控制流目标、PC 相对指令和状态恢复。无法可靠处理的代码走受控的同架构翻译或解释路径。运行时生成的代码也须经过发布入口，覆盖浏览器、语言运行时和 Android ART 的 JIT 场景。

Windows 的 LiteBox 源码展示了两个不同时间点的入口。它能加载预改写 ELF，也能在 `mmap` 或文件映射取得执行权限时改写。x86-64 `syscall` 可以跳向用户态 trampoline，保存寄存器、切到宿主栈并进入 Linux shim。改写器明确以 x86-64 ELF 为目标，动态生成的 syscall 需要另做支持。 [LiteBox ELF loader](https://github.com/microsoft/litebox/blob/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd/litebox_shim_linux/src/loader/elf.rs) · [映射时改写](https://github.com/microsoft/litebox/blob/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd/litebox_shim_linux/src/syscalls/mm.rs) · [改写器](https://github.com/microsoft/litebox/blob/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd/litebox_syscall_rewriter/src/lib.rs)

### 同 ISA 的宿主 ABI 差异

- **macOS ARM64。** Linux 编译的程序可以使用 `x18` 保存临时值。Apple ABI 保留该寄存器，本机实测中断后可清零。仅替换 syscall 无法覆盖异步中断。原型把客机 `x18` 存入与栈区域关联的每线程内存槽，使用它的指令跳到原生 stub，客机 TLS 对 `TPIDR_EL0` 的读写走每线程状态。热点如果密集碰到 `x18`，可以按基本块批量改写，降低逐指令的跳转和访存次数。普通应用使用 Apple 公开的 `MAP_JIT` 与 W^X 受控发布路径，发布配置还需按实际签名、公证与权限验证。 [Apple ARM64 ABI](https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms) · [Apple Silicon JIT](https://developer.apple.com/documentation/apple-silicon/porting-just-in-time-compilers-to-apple-silicon)
- **Windows x86-64。** 重点验证 Linux TLS、异常上下文、宿主调用约定、固定地址与文件映射。LiteBox 的 Windows 后端为 Linux `FS_BASE` 维护线程状态，检测宿主行为引起的异常后恢复。Windows `GS_BASE` 承载自己的线程环境，后端按保留寄存器处理。Windows 映射后端需对照 `VirtualAlloc2` 和占位区方式的 `MapViewOfFile3`。 [LiteBox Windows 后端](https://github.com/microsoft/litebox/blob/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd/litebox_platform_windows_userland/src/lib.rs) · [MapViewOfFile3](https://learn.microsoft.com/windows/win32/api/memoryapi/nf-memoryapi-mapviewoffile3)
- **页粒度。** 实测 Mac 宿主页为 16 KiB。一个宿主页内若包含多个权限或映射语义不同的 4 KiB 客机页，硬件映射无法逐个表达。适配时先识别兼容布局，再为冲突的映射选择可验证的慢路径。`MAP_SHARED` 必须保留别名与共享写入。复制映像只适用于语义允许的私有映射。

### 跨架构

优先选择与宿主 ISA 相同的 rootfs、多架构 OCI 镜像或应用构建。Apple Silicon 上执行 x86-64 Linux ELF 走独立 DBT 后端，可从 FEXCore 的指令翻译、缓存和软件 TLB 设计出发。Kernarium 已有在 macOS 嵌入 FEXCore 的实现可读。Apple 对 Linux ELF 的官方 Rosetta 接入面向 `Virtualization.framework` 中的 Linux VM，本项目的宿主进程路线需自行接管 ELF 与 Linux ABI。Rosetta 可作为性能对照，跨架构性能须用目标工作负载单独验收。 [FEX](https://github.com/FEX-Emu/FEX) · [Kernarium 的 FEXCore 后端](https://github.com/imxieyi/Kernarium/blob/9bda5e8/darwin/cpu/x86_64/jit/README.md) · [Apple Rosetta for Linux](https://developer.apple.com/documentation/virtualization/running-intel-binaries-in-linux-vms)

## 三、虚拟内核与平台落地

### 进程、文件和隔离

- **线程。** 首版以 musl 的同进程 pthread 为主。每线程持有 TID、Linux TLS、虚拟 `x18`、寄存器、信号 mask 和 `clear_child_tid`。`clone` 设好父子返回值与 `SETTID` 后才放行子线程，退出时清零 `clear_child_tid` 并唤醒等待者。当前 `FUTEX_WAIT/WAKE` 和位集分支覆盖单一地址空间，退出通知使用非私有路径。处理等待、锁与分配的代码在正常宿主栈执行。
- **信号。** 当前已有线程组 TID 表以及每线程的 pending 和 mask。支持 `tgkill`、普通信号合并、同步等待、普通处理器和被信号打断的 futex。Mac 进入内核与恢复客机目前使用宿主信号和完整上下文保存。客机在 `x18` stub 里暂有活动 scratch 状态，交付需等安全入口。公开可检查的 Linux `ucontext`、`SA_SIGINFO`、替代栈、实时队列和 `SA_RESTART` 待实现。
- **进程。** 需要虚拟 PID、父子关系、等待和回收，支持 `execve` 替换映像、`FD_CLOEXEC`、共享 open file description 等行为。Windows 可用公开的 `CreateProcessW` 启动新的受限执行器，再由运行时恢复客机映射、寄存器和 FD。第一版可先做受控的单线程 `fork` 和明确的私有复制，后续优化写时复制与带线程进程的 fork。应验证 guest 共享映射在子进程仍共享。WSL1 的 `fork` 使用其内核驱动与 Windows NT 内部接口，给出了语义参照。 [CreateProcessW](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessw) · [WSL1 架构](https://learn.microsoft.com/en-us/previous-versions/windows/desktop/cmdline/wsl-architectural-overview)
- **文件与网络。** rootfs 提供 Linux 路径和 `ld.so`，VFS 负责路径解析、链接、元数据、FD 继承、`/proc`、`/dev` 等语义。Windows 与 macOS 的文件系统行为通过同一 VFS 层适配。宿主可访问的文件、真实网络连接和图形窗口放进能力受控的独立服务，执行器只持有会话需要的 IPC 与映射句柄。Linux 侧可用自己的原生沙箱能力加强这一层。
- **安全验收。** 在本地签名的 App Sandbox 中，直接执行未改写的 Darwin 打开文件调用。正常进程能打开同一新建文件，沙箱进程返回 `EPERM`。这证明了这项权限约束生效。完整产品还需验收 FD 或句柄继承、IPC 授权与权限撤销、工作空间之间的隔离、发布签名以及子进程继承的沙箱。Windows 候选为普通 Win32 子进程的 AppContainer。 [Apple App Sandbox](https://developer.apple.com/documentation/xcode/configuring-the-macos-app-sandbox) · [Windows AppContainer](https://learn.microsoft.com/en-us/windows/win32/secauthz/implementing-an-appcontainer)

### 宿主和客机组合

| 组合 | 方向与验收 |
| --- | --- |
| macOS ARM64 宿主 → Linux ARM64 | 第一优先级。用普通签名、Hardened Runtime 和 App Sandbox 跑通已知 ELF，随后扩展通用装载和外部资源边界。 |
| Windows x86-64 宿主 → Linux x86-64 | 与 Mac 共用内核语义和用例。借鉴 LiteBox 的用户态执行，目标是在关闭虚拟化的笔记本上运行 Win32 执行器和 AppContainer。Windows 组合仍待实机验证。 |
| Linux 宿主 → 同架构 Linux | 原生 Linux 是 ABI 行为对照，也是正式宿主。执行与隔离后端可以利用 Linux 公共接口，测试与核心语义共用。 |
| ARM64 宿主 → x86-64 Linux | 独立跨 ISA 路径，先验证 ELF、内存、TLS、线程，再测实际工作负载。Windows ARM64 和其他架构组合另行验证。 |
| Android ARM64 作为宿主 | 候选路径。用普通 APK 验证原生代码发布、SELinux/应用沙箱、生命周期和 4 KiB、16 KiB 页布局。 [Android 16 KiB 页支持](https://developer.android.com/guide/practices/page-sizes) |
| iOS 作为宿主 | 以默认无 JIT 的解释执行评估 Linux 兼容性。随包构建的 AOT 可以另行评估。第三方任意 ELF、桌面级性能和 App Store 分发分别验收。 [Andarium](https://github.com/imxieyi/Kernarium/blob/9bda5e8/README.md) · [App Store 审核指南](https://developer.apple.com/app-store/review/guidelines/) |

### Windows 无虚拟机运行 Android

思路类似 WSL1。自己在 Windows 普通进程里提供 Linux ABI，再把 Android 所需的接口逐层接上。WSL 开源代码包括 CLI、服务和部分 Linux 侧组件。WSL1 的核心 `Lxcore.sys` 是 Windows 镜像里的闭源驱动，用 Pico 进程接管 ELF 的 Linux 系统调用。产品实现路径应依靠自己的 loader、改写器和虚拟内核。 [微软开源公告](https://blogs.windows.com/windowsdeveloper/2025/05/19/the-windows-subsystem-for-linux-is-now-open-source/) · [微软 WSL1 技术说明](https://learn.microsoft.com/en-us/previous-versions/windows/desktop/cmdline/wsl-architectural-overview)

验收从一个 x86-64 Bionic 动态 ELF 开始，然后跑通 Binder 客户端与服务端。完整 APK 路径需要继续覆盖 Binder 对象、句柄和 FD 传递、`init` 和系统服务、Zygote 的 fork、ART、窗口与输入。遇到仅包含 ARM64 native 库的 APK 时，需要另接 ARM64 客机指令翻译后端。 [AOSP 软件栈](https://source.android.com/docs/core/architecture) · [Binder](https://source.android.com/docs/core/architecture/ipc/binder-overview) · [Zygote](https://source.android.com/docs/core/runtime/zygote)

### 图形路径

图形目标是桌面窗口和 Android 应用界面。先用软件渲染或画面缓冲打通窗口、输入、帧同步和画面呈现。需要加速时，把图形命令与资源句柄交给宿主渲染服务，分别接 Metal、Direct3D 或 Vulkan。文件、网络、窗口和 GPU 句柄遵循同一进程边界。CrossOver 的 Wine、DXVK、vkd3d、MoltenVK 和 Andarium 的 Vulkan 到 Metal 路径提供了分层参照。Android 图形还需覆盖 SurfaceFlinger、缓冲区交换与合成。性能以真实帧时间、复制次数、同步等待和资源上传为准。 [AOSP 图形架构](https://source.android.com/docs/core/graphics/architecture) · [Kernarium 图形说明](https://github.com/imxieyi/Kernarium/blob/9bda5e8/README.md)

## 四、第三方项目与可借鉴的实现

### Linux 语义、宿主兼容与虚拟化

| 项目 | 实现方式与对本项目的意义 |
| --- | --- |
| Cage / Lima | Cage 用 Lima 管理 Linux 虚拟机。Windows 路径可用 QEMU/WHPX，Apple Silicon 路径用 Apple VZ。Lima 的镜像、生命周期、文件共享与诊断值得借鉴。应用级运行时采用另一层级的执行机制。 [Cage Windows 文档](https://github.com/Lee-xeo/Claude-Cage/blob/6014aeb/docs/windows.md) · [Lima 配置文档](https://lima-vm.io/docs/) |
| PVM | Pagetable-based Virtual Machine 利用宿主 x86 页表和内核 switcher，在 Ring 3 运行适配过的 Linux 客机内核及应用，无需 VT-x 或 AMD-V。原版仍依赖宿主 KVM 软件框架与内核入口。这里借直接执行与硬件访存的思路，通过宿主进程接住应用地址空间。 [PVM 内核 RFC](https://lkml.indiana.edu/2402.3/02173.html) |
| iSH | i386 用户态指令解释执行，运行时用 `Task`、线程组、软件 MMU、FD、futex 实现 Linux 语义。每个客机任务由宿主 `pthread` 承载。适合借鉴用户态内核组织和 iOS 无 JIT 路线。 [iSH 设计](https://github.com/ish-app/ish/blob/ce96e698f1820b9d8db47e87c501ecb89119d7ce/README.md) · [任务实现](https://github.com/ish-app/ish/blob/ce96e698f1820b9d8db47e87c501ecb89119d7ce/kernel/task.c) |
| gVisor | Go 写的 Sentry 实现 Linux 语义，Systrap、KVM 等平台控制客机执行，Gofer 提供独立文件系统访问。它的 Task、VFS、syscall 对照测试和权限分层最值得借鉴。整体移植还要替换 Linux 的内存、事件和系统调用拦截依赖。 [架构](https://gvisor.dev/docs/architecture_guide/intro/) · [平台](https://gvisor.dev/docs/architecture_guide/platforms/) · [Linux 对照测试](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/test/syscalls/README.md) |
| LiteBox | Rust 用户态库 OS，已有 Windows x86-64 ELF runner。共享 Linux shim 和宿主平台分层、loader、trampoline、运行时映射改写都能参考。上游 Windows 客机与运行时共享同进程地址空间，外部权限须由独立宿主边界约束。 [LiteBox](https://github.com/microsoft/litebox/tree/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd) |
| Andarium / Kernarium | 将适配后的 User-mode Linux 内核编译为原生 ARM64 并与应用链接。Linux/Android 用户态代码走线程化解释、JIT，部分库有 AOT。iOS 侧可走无 JIT 路线，调试器获得的 JIT 路线属于另一种部署条件。可以借鉴执行后端、图形桥接和分发取舍。 [架构源码](https://github.com/imxieyi/Kernarium/blob/9bda5e8/docs/architecture.md#L346-L455) |
| CrossOver / Wine | Wine 用 `ntdll`、Unix 后端与 wineserver 分层实现 Windows ABI、进程和句柄管理。值得借鉴 syscall 入口、共享对象和宿主资源的分层。所读 CrossOver Wine 源码还会在特定可执行页写入后切换执行权限，让 Rosetta 重新翻译。用 Windows x64 Node 24.3.0 实测跑通 Maglev、TurboFan 和 Wasm。 [CodeWeavers 源码](https://www.codeweavers.com/crossover/source) · [本机 Wine 源码](../work/crossover/sources/wine/dlls/ntdll/unix/virtual.c#L6870) · [实测日志](../work/jit-research/crossover-node.log) |
| Cygwin | POSIX 兼容层在 Win32 上通过挂起创建子进程、复制内存和同步父子恢复来实现 `fork`。地址布局、栈、堆、DLL 映射和共享文件偏移适合直接做 Windows 验收条件。 [Cygwin 进程创建](https://cygwin.com/cygwin-ug-net/highlights.html#ov-hi-process) |
| WSL1 | 用 Windows 的 Pico 进程和内核驱动接管 Linux ABI、ELF 与进程语义，是 Windows 上兼容 Linux syscall 的参照。普通应用权限方案需要在自己的 worker 里实现这些客机语义。 [微软 WSL1 架构](https://learn.microsoft.com/en-us/previous-versions/windows/desktop/cmdline/wsl-architectural-overview) |
| elfuse / gvisor-macos | 两者都使用 `Hypervisor.framework`。elfuse 在轻量 VM 中运行 ELF，跨 ISA 借 Rosetta。gvisor-macos 给出 gVisor 依赖宿主虚拟化接口的一种移植。适合作为硬件虚拟化对照。 [elfuse `d3c0785`](https://github.com/sysprog21/elfuse/tree/d3c0785) · [gvisor-macos `989f0be`](https://github.com/killvxk/gvisor-macos/blob/989f0be/README-MACOS.md) |

所读 Kernarium 版本的 macOS 目标最低为 27.0，macOS 26.0.1 上记录的是源码结论，本机原型实测使用自己的 loader。 [Kernarium 平台配置](https://github.com/imxieyi/Kernarium/blob/9bda5e8/docs/architecture.md#L403-L417)

### 指令翻译、AOT 与客机 JIT

| 项目 | 实现方式与对本项目的意义 |
| --- | --- |
| FEX / FEXCore | 在 ARM64 Linux 用户态把 x86/x86-64 翻译成 ARM64。按**后备对象和页偏移**定位共享别名，写故障时让相关译块和线程查找缓存失效。源码另有离线代码缓存工具。FEX 2611.1 实测通过持续 RWX、RW/RX 别名和跨线程 200 次改写，原版 Linux x64 Node 24.3.0 也跑通 Maglev、TurboFan 和 Wasm。 [FEX 失效实现 `324f17b`](https://github.com/FEX-Emu/FEX/blob/324f17b1055d68fcc119676763a5cd0f6d73505a/Source/Tools/LinuxEmulation/LinuxSyscalls/SyscallsSMCTracking.cpp#L85-L115) · [离线编译器](https://github.com/FEX-Emu/FEX/tree/324f17b1055d68fcc119676763a5cd0f6d73505a/Source/Tools/FEXOfflineCompiler) · [Node 实测](../work/jit-research/fex-node.log) |
| Box64 | 用户态动态重编译 x86-64，能把部分库调用转发给宿主原生库。新版源码有页写保护、脏块复查与哈希校验，可参考如何减少频繁改写页的检查成本。实测包 0.3.0 通过持续 RWX，同一后备页的 RW/RX 双映射用例执行到旧代码。这个结果只覆盖该发布包。 [Box64 `50da984`](https://github.com/ptitSeb/box64/tree/50da984f1445908a92de56e2bee93ef6148464d2) · [脏块校验](https://github.com/ptitSeb/box64/blob/50da984f1445908a92de56e2bee93ef6148464d2/src/dynarec/dynablock.c#L560-L610) |
| QEMU user / TCG | 用户态翻译按页关联译块，写保护故障触发失效并解除旧块的直连跳转。QEMU 9.0.2 实测可跑上述 Linux x64 Node 和持续 RWX；双映射用例执行到旧代码，跨线程测试 200 次中有 199 次执行旧版本。可用来区分「应用能启动」与「别名失效完整」。 [TCG 译块失效](https://www.qemu.org/docs/master/devel/tcg.html) · [Node 实测](../work/jit-research/qemu-node.log) |
| Blink | x86-64 Linux 的 ELF loader、指令解释/JIT 和 syscall 适配都在用户态。已在 Mac 本地跑过静态和 Alpine 动态 x86-64 ELF，动态程序使用 `-m` 软件地址转换，执行后端仍可用 JIT。适合作为解释器和软件 MMU 的对照。项目采用 ISC 许可。 [Blink `f006a4f`](https://github.com/jart/blink/tree/f006a4f) · [许可证](https://github.com/jart/blink/blob/f006a4f/LICENSE) |
| Rosetta | Apple 的 Intel 到 Apple Silicon 翻译支持运行时生成的代码。Intel macOS 进程翻译和 Linux VM 内的 ELF 接入属于不同部署路径。这里作为动态翻译和性能对照。 [macOS 翻译环境](https://developer.apple.com/documentation/apple-silicon/about-the-rosetta-translation-environment) · [Linux VM 接入](https://developer.apple.com/documentation/virtualization/running-intel-binaries-in-linux-vms) |
| Node.js / V8 | V8 以解释器和多级 JIT 生成客机机器码。Linux ARM64 Node 24.3.0 的 JS-only 探针也申请了约 256 MiB 的 RWX 虚拟地址区间。用它检验代码生成、反复改写、线程与 Wasm，验收范围应同时包含显式 `RW → RX` 与已可执行页上的写入。 [V8 执行层级](https://v8.dev/blog/maglev) · [Linux Node 映射跟踪](../work/jit-research/linux-v8-js-mappings.log) |

### 浏览器执行和图形桥接

| 项目 | 实现方式与对本项目的意义 |
| --- | --- |
| gex | 把现成的 Linux ELF 指令提升至 IR 再生成 Wasm。Linux ABI、文件系统和进程状态与翻译器分离，基础块可按需翻译，热点可进一步编译，录制结果也可作为离线构建输入。用统一函数表接起这些执行层级，另有经 Wine 运行 Windows 程序的路径，以及 Wayland 和 WebGPU 图形桥接。值得借鉴同一 ABI 下的 AOT、按需回退和浏览器后端分层。 [gex `00ca812`](https://github.com/HeyPuter/gex/blob/00ca812/README.md) |
| unkernel | 将适配后的真实 Linux 内核编译为 Wasm，用 Zig 编写的 kwemu 执行原版 AArch64 用户态，沿用 Linux 页表。冷代码走解码后解释，热点翻译成 Wasm。可以作 4 KiB 页、别名、线程和信号的浏览器语义对照。本机已在其 Node/Wasm 后端复跑子页保护和跨线程映射用例。 [unkernel `ad23026`](https://github.com/pithings/unkernel/blob/ad23026/README.md) · [对照日志](../work/browser-unkernel-smoke/mmu-smoke.log) |
| Trynix | 浏览器里的 Nix 软件包运行入口，按需从二进制缓存取得依赖。公开页面提供 unkernel/AArch64 和 QEMU/x86-64 两条路径。值得参考根文件系统按需供给，以及分开记录冷启动、热运行和指令类别的基准。 [Trynix](https://trynix.dev/) · [基准方法](https://trynix.dev/bench/) |
| DXVK / vkd3d / MoltenVK | DXVK 将 Direct3D 8–11 调用转成 Vulkan，vkd3d 提供 Direct3D 12 到 Vulkan 的一条实现，MoltenVK 将 Vulkan 的可移植子集落到 Metal。它们给我们的窗口和图形路径提供 API 翻译、资源归属和帧同步的分层参照。 [DXVK](https://github.com/doitsujin/DXVK) · [Wine vkd3d 源码入口](https://www.codeweavers.com/crossover/source) · [MoltenVK](https://github.com/KhronosGroup/MoltenVK) |

同一组自修改代码夹具见 [持续 RWX 与双映射](../tests/elf-runtime/fixtures/guest-jit-update-x86_64.S) 和 [跨线程双映射](../tests/elf-runtime/fixtures/guest-jit-threaded-x86_64.c)。浏览器项目的性能仅按各自的 ISA、执行后端和工作负载解读。

## 五、已有实现与实验结果

本机为 **Apple M1 Max，macOS 26.0.1，16 KiB 页**。Mac 原型是一个 ARM64 Mach-O，普通本地签名可运行，当前依赖 `libSystem`。通过继承的文件描述符取得固定版本 Alpine 3.21.3 的 BusyBox、musl 和配套测试 ELF。测试适配器读取 ELF 的 `PT_INTERP` 来准备输入。运行时目前只接了已知映像及其配套改写表。

| 项目 | 结果与边界 |
| --- | --- |
| 动态 ELF | ARM64 Alpine BusyBox 经实际 musl 动态链接启动，`uname`、`wc` 和 SHA-256 通过。16 MiB 校验用例对照独立摘要，可发现退出码为零的静默计算错误。通用静态 ELF 入口夹具已构建，通用 loader、晚加载 `dlopen` 及共享文件映射仍待跑通。 |
| `x18` 异步中断 | 合成循环在执行中收到宿主信号，原始物理 `x18` 从 `12345` 读回 `0`，内存化路径保留 `12345`。原始 BusyBox 和 musl 的两份 ELF 共处理 162 个 `x18` 指令位置。 |
| 同架构热循环 | 早期原型在 App Sandbox 内做了九轮配对，ELF 与原生 Mach-O 使用相同汇编。计算耗时比为 **0.98×**，访存为 **0.94×**，覆盖纯热循环。密集 `x18` 合成循环的逐条 stub 耗时 **6.5×**，每轮多约 **2.8 ns**。系统调用频繁的应用、启动、GUI 和跨架构吞吐分别测量。 |
| 宿主隔离 | 相同测试文件的原始 Darwin 打开调用在对照进程中成功，在本地 App Sandbox 中返回 `EPERM`。 |
| Linux 线程语义 | 四个 musl pthread 分别保持 TLS 和虚拟 `x18`，`join`、父子 TID、清 TID、futex 超时及并发 wake/wait 通过。Mac 回归包含 1,280 轮 futex 等待和唤醒竞争。六项线程用例此前用同一批 ELF 和 musl 在 ARM64 Linux 通过。 |
| Linux 定向信号 | 目标 TID 接收，屏蔽后的同步等待、纯计算循环的异步处理器、futex `EINTR` 通过。处理器返回后恢复被打断的寄存器和虚拟 `x18`。三项信号用例使用相同 ELF 和 musl 在 ARM64 Linux 通过 **15/15**。 |
| 回归 | Mac 15 项用例各跑 10 轮，**150/150**。三项信号用例另外各跑 50 轮，**150/150**。这两组计数分别记录。 |

测试放在独立目录，采用 gVisor 式的原生 Linux 对照、LiteBox 式的小 ELF fixture，加上真实 Alpine rootfs 和宿主权限正反对照。两端尽量使用相同 ELF 和动态链接器。除了退出状态，还验证输出、`errno`、失败后的状态和地址别名。复跑命令、前置条件、平台适配器和源码见 [测试目录](../tests/elf-runtime/README.md) 与 [线程和信号验证](../tests/elf-runtime/THREADING.md)。

## 六、下一阶段的实施顺序

1. **扩通用 ELF loader。** 独立启动静态 ELF，自动从 rootfs 解析 `PT_INTERP`，再跑通过 `dlopen` 加载的独立 `.so`。补改写缓存和后续可执行映射管理。现成夹具已经定义了入口、参数、BSS、符号查找和 `.data` 状态的断言。
2. **补 Linux 进程和内存语义。** 把当前单一线程组扩到进程表、`fork/execve/wait`、`FD_CLOEXEC`、共享映射和跨进程同步。补 guest `ucontext`、定向信号重启语义、替代栈及 glibc。下一轮验证先在原生 Linux 运行同样的 fixture。
3. **接独立资源服务与 Windows 后端。** 用同一套测试验证 Win32 原生 x86-64 ELF 执行、AppContainer、Windows 映射和线程行为。Windows 验收机器保持硬件虚拟化关闭。Mac 隔离同时扩展到 IPC、句柄和真实外部资源的最小授权。
4. **走到 Android 用户态。** 在 Windows 上用 Bionic 动态 ELF、Binder 双进程和 Zygote fork 作为依次验收的节点。再在宿主窗口里呈现一个 APK 的画面并接通输入。
5. **单独推进跨架构与图形加速。** 用 FEXCore 类后端验证 x86-64 到 ARM64；Android 和 iOS 宿主按各自公开接口试验。性能报告按 CPU/访存、syscall、fork、JIT、跨 ISA 和帧延迟给出，不用一项纯计算微基准代替整机表现。
