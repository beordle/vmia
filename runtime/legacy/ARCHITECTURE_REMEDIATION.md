# VMIA 架构整改与会话 Checkpoint 设计

**状态** 实施方案。现状以 2026-12-05 的工作区为基线，包含尚未提交的实现。各任务完成状态以对应平台的验收结果为准。

VMIA 的 Linux 客机规则由 `runtime/core` 持有，指令与寄存器约定由 `runtime/arch` 定义，宿主层承接执行、映射、资源和进程通知。当前已经共用 ELF 装载、映射区间和 FD 表，但许多 syscall 到了 worker 仍要重新解释。先把会被普通运行、`fork`、`exec` 和 checkpoint 共同使用的状态边界收好，再把会话协调接到现有入口。

**首个交付目标**是 Linux、macOS、Windows 各自在同宿主保存和恢复同一个 guest 测试程序。保存时有两个 guest 进程、每个进程两个线程。新 worker 恢复原客机身份、线程和共享对象。失败时保留源会话或清理整个未提交的目标会话。Windows 第一条验收路径选已有 `fork` 和 `wait` 的 x86-64 desktop worker，Windows ARM64 独立列结果。

## 1. 当前能力和整改清单

### 1.1 现有能力

| 路径 | 已有能力 | 会话恢复缺口 |
| --- | --- | --- |
| Linux | `vmia checkpoint` / `restore` 能在新 worker 恢复单线程，支持本地延迟映射和 `--eager`。客机寄存器从 Linux trap frame 提取。 | standalone checkpoint 模式拒绝 `fork`，VM-sharing `clone` 尚无执行路径，宿主和客机 TLS 桥接使用进程全局变量。需建立每线程 trap、TLS 和安全点，并接入会话身份与对象。 |
| macOS Apple Silicon | `elfrun` 独立入口可以从磁盘恢复单线程 ARM64 静态 PIE。已验证原 PC、堆地址、TLS 和新 stdin 响应。ARM64 正常执行已有线程入口。 | 当前快照限制到单线程、私有映射和标准流。实例启动传入的快照 FD 是 `-1`。需要连接实例 broker、可恢复等待和多 worker 放行。 |
| Windows x86-64 | desktop worker 有线程执行、`fork`、`wait`，能用共享映射传递子进程启动状态。 | `ForkSnapshot` 含宿主句柄及 shadow 执行结构。FD 按槽导入。`wait` 用宿主 PID。需要持久记录、客机身份及暂停启动。 |
| Windows ARM64 | 与 macOS 共用 ARM64 shadow 指令层，已有独立 worker 和部分线程、FD 操作。 | 支持范围单独跟踪。完成共用 API 的编译和已有回归后，再扩展会话用例。 |
| macOS Wayland / GPU | Qt Quick 可以在原 worker 里完成 GPU 卸载和重挂。Qt 释放 EGL 和场景图，保留 QML 对象及 Wayland 窗口。 | 当前热插拔、单进程磁盘恢复、Wayland 连接交接分别有自己的生命周期。完整 GUI 恢复有独立验收。 |

代码入口见 [Linux runtime](linux/runtime.c#L278)、[Linux 快照](linux/checkpoint.c#L87)、[macOS 独立入口](macos/launcher.c#L83)、[macOS 实例入口](macos/instance.c#L153)、[Windows fork](windows/worker.c#L880)、[Windows ARM64 worker](windows/aarch64_worker.c#L379) 和 [Qt GPU 插件](gui/qt_gpu/recovery.cpp#L98)。

### 1.2 重复实现和所有权问题

| 问题 | 证据和影响 | 整改出口 |
| --- | --- | --- |
| `GuestHost.operation` 带裸 `args[6]` 进入多个后端大 `switch`。 | 同一 Linux 操作在不同 worker 再做参数解释。Windows 同宿主两种 ISA 也重复做 `pipe` 参数校验和客机写回。 | 按子系统逐条迁到共用的有类型入口，边迁边删除旧逻辑。首批选 `mmap`、`mprotect`、`munmap`。 |
| `core/mm` 共用区间算法，映射规则仍分散。 | macOS 的拆段、`MAP_FIXED` 和共享别名基线通过。相同 ARM64 ELF 对比原生 Linux，未知 `PROT` 位在 VMIA macOS 返回 `EACCES`，原生 Linux 返回 `EINVAL`。 | 客机 flags、范围、偏移、替换规则和 guest errno 一处决定。宿主区域预留、保护切换、file view 和代码失效留在宿主。 |
| Darwin 和 Windows 的 `epoll` / `eventfd` 有两套客机对象生命周期。 | Darwin 用 `EventQueue`、`EventCounter`，Windows 走 `KernelEpoll`、`KernelEventfd`。同一探针经 `dup` 别名对 `eventfd` 做 `F_SETFL(O_NONBLOCK)`，VMIA macOS 返回 `EINVAL`，原生 Linux 成功且原 FD 能看到变化。 | 收敛打开描述上的标志、watch 识别、移除和触发规则。Darwin 的 kqueue 注册、其他宿主 readiness 接线归各自后端。 |
| Windows `fork` 按 FD 槽重建打开描述。 | 源进程的两个 FD 可共享一个描述，归档文件位置却按槽保存，恢复时每槽重新打开。按代码推导，子进程中两个别名会有各自的偏移，尚待 Windows 样例实测。 | 文件描述符槽引用会话打开描述 ID。通过现有 FD table 恢复别名，并复用在运行时继承和磁盘恢复里。 |
| `exec`、退出与 `wait` 的 guest 行为分散。 | 三端分别关闭 `CLOEXEC`、重置信号和安装新映像。`GuestJobs` 目前删除退出记录，Windows desktop 有另一张基于宿主 PID 的进程表。 | 以 `GuestJobs` 持有会话进程关系和退出结果，FD 与信号模块分别持有各自的 `exec` 规则。宿主层绑定活的 worker 并报告退出。 |
| VFS 共用虚拟对象，查找顺序由各 worker 组合。 | 三端各自组合虚拟路径、rootfs 和 `/etc` fallback。行为修改牵涉 `open`、`stat`、路径解析等多个入口。 | 将客机挂载、路径查找顺序和 fallback 归到 VFS。各 provider 单独保留包内、挂载目录和 broker 文件访问。 |
| 快照发布与校验在 Linux 和 macOS 重复。 | 两条路径都有临时文件、`fsync`、无覆盖发布、region 校验。它们还拥有不同的单进程磁盘格式和恢复 I/O。 | 抽取可共用的发布契约及校验规则。既有 reader 保持兼容，统一会话格式独立演进。 |
| 一些接口和产物容易被误认成正式路径。 | `desktop_checkpoint` 是编辑器文本和窗口位置的格式，当前无调用方。`gpu_device_checkpoint_*` 只接了模型测试。Windows `windows_events_notify` 已为空操作，仍有调用。macOS 两个构建脚本重复维护 GUI 源清单，根目录与 `dist/` 下的 `vmia` 是相同的 Git blob。 | 逐项核对调用和发布约定，收敛唯一的源码清单、产物入口和命名。先让各包安装和运行回归通过，再清退已过渡的符号与产物。 |

相关实现见 [公共 syscall 接口](core/guest.h#L121)、[映射操作](core/mm.c#L82)、[Darwin 映射](macos/darwin_guest.c#L2119)、[Linux 映射](linux/memory.c#L77)、[Windows 映射](windows/memory.c#L65)、[Darwin FD events](macos/fd_events.c#L20)、[公共 epoll](core/epoll.c#L24)、[Windows FD 导入](windows/worker.c#L3031)、[VFS 查找入口](core/vfs.c#L1397)、[编辑器格式](core/desktop_checkpoint.h#L15)、[GPU 快照模型](core/gpu_device.c#L52) 和 [独立打包](build_standalone_macos.sh#L33)。

## 2. 目标目录和依赖方向

| 位置 | 持有的状态和规则 | 调用边界 |
| --- | --- | --- |
| `runtime/core` | 客机 syscall 语义、进程身份与关系、FD 与打开描述、映射与 backing、客机等待与完成结果、会话协调和快照记录校验 | 向宿主发有类型的映射、执行、资源请求，处理宿主返回的结果。 |
| `runtime/arch` | 客机 ISA、寄存器值和架构布线、可共用的指令解码与翻译逻辑 | 约定可捕获的架构状态。每个宿主负责从自己的现场导入导出。 |
| `runtime/linux`、`runtime/macos`、`runtime/windows` | worker 入口、宿主进程和线程、trap 与安全点、映射操作、文件和事件后端、JIT 或原生运行细节 | 从现有入口调用共用规则，接收恢复上下文，报告就绪和宿主事件。 |
| `runtime/gui` | Wayland 协议对象、显示和输入、GPU backend 与设备代际交接 | 在会话边界提供资源的暂停、交接或重建。 |
| `runtime/cli`、`runtime/bundle`、`runtime/perf` | 命令与安装包、输入工件、测量与报告 | 走现有生产入口。按可观察行为和性能分别验证。 |

先在现有目录里改小切面。共用规则通过具体的内存、FD、等待和进程对象表达。跨 worker 管理挂在各宿主已有 supervisor、broker 或会话控制链上，Core 里的会话协调逻辑只有一个实现。

### 内存映射

公共层生成规范化请求，校验长度、权限、标志、溢出、对齐、文件偏移和客机区间状态。宿主层按请求执行映射和保护变更，控制宿主页粒度、地址空间、写监控和 JIT 代码失效。区间修改先保证元数据容量，并在宿主操作成功后通过共同的区间提交路径更新。遇到后端可能部分成功的操作，须有可检验的撤销、预留后提交或明确的会话失败路径。

映射记录携带客机地址、权限、共享属性、backing ID 和偏移。拆段保留同一 backing 和正确偏移。验证目标宿主是否能以原客机地址表达这些边界，覆盖数个客机保护区间落到一个宿主页的情况。对 Linux 延迟映射，快照文件是恢复字节的提供者，客机仍观察到原来的私有匿名或文件语义。

### FD、等待和生命周期

`GuestFdTable` 管 FD 槽，打开描述管偏移和状态标志，底层对象管实际数据和生命周期。状态变更及继承沿同一条引用路径。`CLOEXEC` 属于槽，`O_NONBLOCK` 和适用的状态标志属于打开描述。`epoll` watch 需同时尊重注册时的 FD 编号和打开描述身份，并保留 pending、edge、oneshot 与关闭语义。kqueue、宿主 poll、Windows event、fd、`HANDLE` 和具体锁留在各后端。

`GuestJobs` 保存每个进程的客机身份、父子、进程组、POSIX session、退出结果和回收状态。VMIA checkpoint 会话可以包含多个 POSIX session。把宿主实例句柄与客机 PID/TID 分开。`getpid`、`gettid`、`wait`、信号、`/proc` 和 futex/robust owner 一起审计。`exec` 成功提交后的状态变化由所属模块维护。失败的 `exec` 保留旧映像、FD 和信号状态。

### VFS 和宿主资源

把挂载查询、相对路径、dirfd、符号链接、虚拟路径和 fallback 的客机规则放在同一处。Darwin broker 和沙箱授予的权限、Linux tar backing、Windows pack 和路径编码各用已有 provider。分批迁移 `open`、`stat`、`readlink`，并连着跑同一组 VFS 测试。持久快照的文件身份必须独立于宿主句柄和本地 inode 值。

## 3. 会话 Checkpoint 数据模型

快照由整组 guest 状态与对象图组成。一份成功的快照随后可以在新的会话实例里重建。首版验收要求源 worker 全部退出，再从持久文件启动新 worker。VMIA 会话中的对象由协调者追踪其逻辑身份，宿主句柄在本轮恢复中新建。

| 记录 | 主要字段 | 引用和约束 |
| --- | --- | --- |
| 会话 | 格式版本、快照 ID、rootfs 或 bundle 身份、捕获时的时钟信息、根进程和对象目录 | 会话范围内 ID 唯一，引用必须存在且类型匹配。 |
| 进程 | guest PID、父 PID、进程组、POSIX session、映像与 CPU 契约、FD 表、地址空间、信号和回收状态 | PID 原值恢复，重启后的 ID 分配器避开现存 PID/TID。已退出但未被回收的进程保存退出记录。 |
| 线程 | guest TID、所属进程、架构寄存器、PC、SP、TLS、信号 mask、适用的 clear-tid、robust 信息、等待或待返回结果 | 线程所属进程唯一。PC、栈与扩展寄存器按 ISA 和映射校验。 |
| FD 槽 | FD 编号、槽标志、打开描述 ID | 同一槽号在一个进程内唯一。`CLOEXEC` 逐槽保存。 |
| 打开描述 | 描述 ID、访问模式、适用的状态标志和偏移、底层对象 ID | 继承及 `dup` 指向同一描述。对同一路径的独立 `open` 保持各自偏移。 |
| 对象 | 对象 ID、类型、恢复参数或内容 | 只保存一次。管道端引用同一管道队列。共享内存的各映射引用同一份 backing。 |
| 映射 | 进程与 region、客机 VA、大小、保护、客机 flags、backing 或私有页载荷、对象内偏移 | 校验重叠、地址范围和权限。共享页从对应对象统一导入。 |
| 等待 | 线程、操作种类、等待对象或地址、条件、时钟与期限、必要的队列顺序、完成或待返回状态 | 私有 futex 用进程和客机地址标识，共享 futex 用 backing ID 和字节偏移。恢复逻辑等待，重新注册宿主等待。 |

首版对象范围为私有匿名页、已核验的映像和只读 bundle 文件、会话内部的管道、可序列化的共享内存，以及用显式绑定提供的标准流。只读文件重开需要校验对象身份。会话内部管道需保存未读字节、读写端状态及 EOF 顺序。共享内存需保存内容和全部别名。标准流绑定的端点按启动参数提供。

外部连接、由外部进程持续修改的共享对象以及尚无捕获实现的特殊 FD，经可达资源检查后让该次保存失败并指出具体对象。GUI 连接走第 6 节的同会话交接分支。对象级逻辑随现有对象实现演进，首版使用明确的有限类型表。

### 格式和 CPU 契约

格式固定字节序和字段宽度。头和目录标明版本、偏移、长度及记录数。先校验整数溢出、文件界限、重叠、重复 ID、类型和引用，再创建宿主资源。必需记录类型或版本无法解释时，恢复在放行前拒绝。V1 会话格式与旧的 Linux/macOS 单进程格式分别识别，旧快照仍由原 reader 读取。Windows `ForkSnapshot` 继续服务进程创建，迁移可复用的导入细节。

每个进程保存启动时客机实际可观察的 ISA 契约。AArch64 覆盖公布的能力及相应浮点、向量扩展状态。x86-64 覆盖实际暴露的 CPUID、可用的扩展状态，以及执行模式和 TLS。用 `arch/guest_registers.h` 的语义字段作编码输入，扩展寄存器按 ISA、记录版本和长度保存。源端遇到尚无法捕获的必需状态应在发布前失败。目标端先校验可继续提供的指令子集，再校验可以导入的每一类状态。Linux 原生路径要包含客机直接观察到的 CPU 能力，单独修改 auxv 无法收紧直接执行的指令。

`ucontext_t`、`CONTEXT`、shadow 执行结构、JIT 指针、宿主地址、pthread 对象、宿主句柄和事件注册都在目标重新生成。目标平台还需校验原客机地址、页边界和宿主恢复能力。首批兼容矩阵覆盖各自同宿主恢复，记录真实的 CPU 能力，跨宿主组合逐项再验证。见 [公共寄存器类型](arch/guest_registers.h#L6)、[Linux XSAVE 处理](linux/registers.c#L115) 和 [Windows fork 使用 shadow 状态](windows/worker.c#L880)。

## 4. 保存和恢复事务

### 保存与回滚

1. 会话协调者开始一次冻结，关闭 `clone`、`fork`、`exec` 和退出的提交边界。已跨过边界的操作进入本轮可见结果，其余停在提交前。记录冻结编号及参与 worker 和线程，防止迟到确认被下一轮接收。宿主 worker 意外退出按冻结失败处理。
2. 平台经正常 trap、翻译停点或受控中断，将每个线程停在可恢复的 guest PC 或已登记的阻塞点。`KernelBlockHooks` 继续负责睡眠前后的锁交接。等待状态由管道、futex、`wait` 等对象在自己的同步边界发布。冻结有明确期限，当前不可安全停下的操作返回具体原因。
3. 等到跨 worker 的资源更改、guest 内存写入和操作完成记录都稳定，检查可达资源。管道读取等操作以消费字节和客机可观察完成状态为一个提交点。未完成的操作可重新挂队，完成但未返回的操作保留结果及必要的写回，避免重复副作用。
4. 写入同文件系统的临时文件，按平台完成数据同步和无覆盖发布。提交后才报告快照路径。普通保存提交后解冻原会话，替换模式由调用者在成功保存后走现有关闭路径。冻结、捕获、写入或发布失败时清理临时内容，释放冻结状态，让源会话继续。冻结中的宿主进程意外死亡仍交给原会话的故障处理。错误带阶段、PID/TID、FD 或对象 ID、资源类型和原因。

相对超时保存冻结时的剩余时间，在目标同类时钟上重新计时。绝对 `CLOCK_REALTIME` 到期时间原值保留，重建时已到期的等待按该操作的超时规则处理。绝对单调时钟期限要求源和目标时钟可比。首批用同一宿主启动周期内的单调时钟，通过快照时钟信息校验。超过这个能力边界的对象在放行前给出诊断。源会话放弃冻结时继续使用原期限。

[L4–L7 等待与线程接口](core/waiter.h#L105) · [管道阻塞实现](core/pipe.c#L436) · [Linux 旧格式发布](linux/checkpoint.c#L99) · [macOS 旧格式发布](macos/launcher.c#L83)。

### 恢复与提交

1. 读取头、目录和状态记录。校验格式、rootfs 和文件身份、CPU 契约、图引用以及地址约束。延迟装页路径校验所有偏移和长度，并保持快照 backing 可用。数据页 I/O 故障有独立错误和会话处理路径。
2. 建立未发布的 guest 进程关系和 PID/TID 绑定。先分配需要跨进程共享的资源，再为各 worker 导入资源引用。对有双向引用的对象，先分配各自身份和空壳，然后连接。外部打开失败在这个阶段回滚。
3. 经现有入口启动暂停的 worker。预留原客机 VA，建立私有与共享映射，安装 FD 槽和客机进程状态。创建暂停的宿主线程，导入寄存器，重建等待队列并在对象锁下重新核对 readiness。内存映射、寄存器入口和等待同步继续走各自现有执行实现。
4. 所有 worker 和线程报告就绪后，提交会话并释放同一个运行门闩。平台可用各自的同步原语实现，门闩的提交状态由 Core 统一判定。任一准备步骤失败则倒序释放对象，取消并回收已启动的暂停 worker。统一放行后的普通 guest 退出和宿主故障按运行态规则处理。

整个过程中，宿主地址和句柄只在平台适配和显式传递中使用。快照内的引用保持为客机身份或会话对象 ID。现有的 [macOS worker 启动](macos/instance.c#L153)、[macOS 线程入口](macos/fixed_native.c#L881)、[Linux trap 恢复](linux/runtime.c#L452) 和 [Windows worker 导入](windows/worker.c#L2943) 是接入点。

## 5. 各宿主第一批改动

| 宿主 | 接入点与缺口 | 交付检查 |
| --- | --- | --- |
| Linux | 先给每个 guest 线程独立的 host/guest TLS、trap frame、信号栈、停点和恢复上下文。在现有 seccomp 路径接入 `CLONE_THREAD` 和会话管理。把宿主 `fork` / `wait4` 的结果归到客机 PID 路由。保留延迟与全量装页。 | 普通多线程运行先通过。单进程旧格式继续读。两个进程四线程在新 worker 里通过共同夹具。 |
| macOS | 从实例 broker 发起冻结和恢复。继续走 `worker_spawn`，由 ARM64 worker 在既有 shadow / trap 入口导入客机寄存器。按 worker 分配宿主线程、JIT 与 signal/dispatch 栈。支持原客机地址的初始共享映射与旧格式回归。 | 独立 `elfrun` 冒烟和 fd/mapping 回归通过。实例中新 worker 可停在统一提交点并按原 PID/TID 运行。 |
| Windows x86-64 | 从 desktop worker 的进程和线程创建路径接暂停启动。将 host process handle 和 guest PID 分离。把 `ForkSnapshot` 里可复用的 FD 和映射导入移到对应对象代码，并另建持久快照字段编码。 | 原来的 `fork`、`exec`、`wait` 和 stdio 继承通过。共同夹具通过，并另测 packed file 的 `dup`/`fork` 偏移和失败清理。 |
| Windows ARM64 | 用现有共享 ABI、FD 和内存边界校验接口接入。ISA 线程入口单独适配，guest 支持范围以运行矩阵记录。 | 必须区分构建、现有 fixture 运行和会话验收状态。Windows x86-64 的结果单独保留。 |

## 6. 图形会话和 GPU

分两次交付。先完成通用进程和资源恢复。图形切片在 macOS 由同一个 broker 和 compositor 保持会话，替换 Qt guest worker，并用现有 GPU 热插拔重新建立 renderer。此切片的磁盘快照与 broker 持有的 Wayland 连接租约配对，依赖当前宿主 GUI 会话存活。独立重建 compositor 需要另外定义 Wayland 服务端状态和对象恢复。

1. 先走既有 `prepare(ticket)` / `prepared(ticket, success)`，让 Qt 释放 GPU 资源，再卸下旧 renderer。`prepared` 证明 GPU 侧已清理。进程快照另设停点，明确 Wayland 请求和事件的读写边界。
2. 固定 Wayland 传输的读取所有权。冻结时 broker 保留同一个 Unix stream endpoint，compositor 暂停输入投递或按序排队。旧 worker 退出后，新 worker 导入相同连接到原客机 FD 和别名。旧连接绑定的 Qt 客户端对象 ID 与 server 端对象仍对应。
3. 新 worker 放行后先用真实 Cocoa 按键，经 Wayland 到 Qt guest，验证快照里的状态变化和输入 ACK。此时 GPU 仍处于 absent。
4. 再走现有 GPU attach，建立新 vtest 连接、新 renderer 和新的 IOSurface 传递端点。把新代际首帧与窗口和当前 renderer 关联。退役代际或缓存的旧帧不能计为恢复第一帧。

设备代际由现有 `GpuDevice` 规则持有，Wayland ticket 只代表该次协议握手，Cocoa 记录当前显示端点与提交。保持这三份状态各自单一权威。GPU checkpoint 记录当前只有模型级测试，实际接入以会话提交和资源回滚边界为准。应用独有的 GPU 内容由应用的设备丢失恢复行为决定。见 [GPU 模型](core/gpu_device.c#L52)、[真实 renderer 生命周期](gui/macos_gpu/renderer.c#L143)、[Wayland 握手](gui/wayland/wayland.c#L5181)、[Darwin FD 传递](macos/ipc.c#L14) 和 [Cocoa 提交标记](gui/cocoa/display_cocoa.m#L2466)。

## 7. 性能口径和扩展边界

- Linux 本地 SQLite 的对照说明小工作集可以从延迟装页获益，顺序扫大工作集应保留全量基线。统一报告首次有效响应前实际读了多少页，并明确统计的是已驻留文件页、故障数还是存储读取字节。各指标分开列。继续使用同一快照交错测量 eager/lazy、冷/热缓存和不同工作集。[SQLite 对照](../../tests/legacy/elf-runtime/linux_checkpoint_sqlite.py) · [页统计方法](../../tests/legacy/elf-runtime/linux_checkpoint_bench.py)
- macOS 现有五次 Qt Quick 对照包含冷启动和**同一进程热插拔**。新 worker 启动到首次 Wayland 按键 ACK 中位数约 1.99 秒。原 worker GPU 卸下后仍可处理按键，单次输入响应中位数约 8.5 毫秒。请求 GPU attach 到首个 Cocoa layer 提交中位数约 488 毫秒。这些数各自使用对应的起点。新 worker 从磁盘恢复到接输入、到新代际首帧，单独采样。[现有 GUI 测试入口](../tests/gui/e2e/README.md)
- 图形报告用同一单调时钟记录 worker spawn、第一条有效输入 ACK、attach 请求和新代际首个 layer 提交。首帧注明是 Cocoa 提交，获得实际显示证据后可另列显示时间。报告快照文件大小、读取页数或字节、冷热缓存、样本数和分位数。**一秒内可交互是按键 ACK 的实测目标**，GPU 重挂耗时与同一轮的总首帧时间分别记录。
- 对象存储和跨宿主持久恢复排在本地会话后。后续方案先证明定位数据区间、请求合并、预取、缓存和页读取失败处理能复用本地的字节读取边界。外部系统的恢复时间只在明确其状态范围、存储来源、缓存状态和首次响应定义后参与对照。
- gVisor 的后续对照明确标注版本和 Linux 平台模式，单独核对 systrap 下的内存恢复机制以及测量时的数据来源。GCS、宿主文件缓存和本地文件分别记录。`solo` 作为单独的代码调研，先记录可独立复用的接口和成本。两项调研都排在本地会话验收之后。

## 8. 并行工作包

`01` 至 `15` 是派工编号。先由共同接口的 owner 落语义与最小测试契约，再让各平台接线。任何包都能先梳理现有码路和补自己负责的观察用例，合并顺序以表内依赖为准。

| 编号 | 工作包及主要落点 | 合并依赖 | 可交付结果 |
| --- | --- | --- | --- |
| 01 | 共同基线与夹具，`tests/elf-runtime` | 无 | 确认可运行的宿主/ISA 矩阵，收录映射、FD、进程关系和 legacy 快照的对照。新增会话 fixture 的行为与证据采集，标注平台实际运行结果。 |
| 02 | 映射语义，`core/mm` 与三端映射入口 | 01 的映射用例约定 | 统一客机参数与错误规则，接回各端并移除对应重复规则。完成拆段、替换、共享别名和失败一致性回归。 |
| 03 | FD 槽和打开描述，`core/fd_table` | 01 的 FD 用例约定 | 暴露同一描述的引用安装能力，明确定义偏移、状态标志、引用释放与资源身份。普通 `dup`、`dup2`、`CLOEXEC` 回归。 |
| 04 | FD 事件与阻塞，`core/fd_events`、`core/epoll`、宿主事件提供者 | 03 | 修复已测的 eventfd 标志分叉，整理 watch 和 readiness 边界。完成 edge、oneshot、FD 复用及丢失唤醒的回归。 |
| 05 | 客机身份和生命周期，`core/job_control`、信号/exec 接口及宿主进程管理 | 01 的进程关系用例约定 | guest PID/TID、回收状态与宿主绑定走单一来源。覆盖父子、`wait`、`exec` 成功与失败。 |
| 06 | 会话共享资源，pipe、共享映射、文件打开描述和宿主导入 | 02、03、04、05 的边界 | 通过普通 `fork` 证明打开描述偏移、管道队列和共享 backing 的跨 worker 一致性。给三种对象提供冻结后可捕获的状态。 |
| 07 | Linux 线程、停点和恢复入口，`runtime/linux` | 05 的身份和 04 的阻塞接口 | 正常 `CLONE_THREAD`、逐线程 TLS 和客机上下文。支持暂停 worker 与重新挂队，保留旧格式 lazy/eager。 |
| 08 | Darwin 实例停点与恢复入口，`runtime/macos` | 05 的身份和 04 的阻塞接口 | 多线程冻结、broker worker 切换和 pause-before-run 接入，复用 ARM64 执行入口，与 standalone 旧快照并行回归。 |
| 09 | Windows desktop 停点与恢复入口，`runtime/windows` | 03、04、05 的接口 | x86-64 暂停启动与原客机 PID/TID 绑定，现有 `fork` 重用同一 FD/映射资源导入。ARM64 维护独立能力和运行矩阵。 |
| 10 | 会话协调器、格式和发布，`runtime/core` 与各平台 worker 控制接线 | 可先接 01 的替身用例。生产合并依赖 02–09 | 版本化编码、预校验、冻结、逆序回滚与统一放行。先用替身测试精确故障时序，再接三端现有 launcher 和 worker。 |
| 11 | VFS 路由与 provider，`core/vfs` 和三端文件入口 | 01 的 VFS 基线。共享文件恢复接入依赖 03 和 06 的文件身份约定 | 按 `open`、`stat`、`readlink` 分批迁移。验证挂载、dirfd、符号链接、whiteout 和 fallback，保存后重开稳定文件。 |
| 12 | macOS Wayland 交接与 GPU，`runtime/gui` 与实例 broker | GUI 测点可先行。完整交接依赖 08 和 10 | 同宿主 Qt worker 替换、真实按键 ACK、attach 后新代际首帧和失败回滚。 |
| 13 | 构建和闲置代码，构建脚本、产物和未接入模块 | 01 的打包回归约定 | 统一 macOS GUI 源清单，核对 `vmia` / `dist/vmia` 发布约定，清退确认无消费者的符号和实验格式。 |
| 14 | 恢复指标与报告，`runtime/perf`、Linux/GUI benchmark | 现有基线可先行。会话指标依赖 10，图形指标依赖 12 | eager/lazy 比较、真实输入和首帧分段、页与字节指标。采样脚本和原始结果可复跑。 |
| 15 | 三端集成、故障注入和发布判定 | 01–10。GUI 有独立验收 | 运行两个进程四线程、保存失败回滚、目标失败零条指令及 CPU 能力拒绝。每端保留可重跑证据和旧入口兼容性结果。 |

**首批并行**开 `01`、`02`、`03`、`05`、`13` 和 `14` 的基线部分。`10` 可先落纯记录与协调测试，接口跟 `03`、`05`、`06` 的 owner 评审。Linux、macOS、Windows 三个执行包在身份和暂停入口对齐后独立推进。VFS 可并行梳理路径与补基线，变更先按操作分批合并。

### 文件冲突和交接

| 共享文件 | 并行边界 |
| --- | --- |
| `core/guest.h`、`core/linux.c` | `02` 先签内存请求约定。`03`、`04`、`05` 按 syscall 家族提交最小改动。同一段 dispatch 由一人做最后接线。 |
| `core/fd_table`、`core/pipe`、`core/waiter` | `03` 负责打开描述与安装接口，`04` 负责 watch 和阻塞 API，`06` 负责跨 worker 对象。等待描述在对象实现里生成，避免每个后端再设计一套。 |
| `darwin_guest.c`、`linux/runtime.c`、`windows/worker.c` | 各宿主集成 owner 负责主分支接线。其他包先提交独立 helper、用例和窄 diff。同个大 `switch` 或 `exec` 提交段按依赖顺序合并。 |
| 构建入口和测试总入口 | `13` 负责源清单，`01` 负责共用 fixture 注册。平台包补自己运行说明和证据，不重复增加发现入口。 |

交接时提供改变的语义、接口位置、运行命令、结果以及尚待实机确认的组合。平台差异以失败类型和可观察行为记录。代码清理以消费者迁移完成为准。

## 9. 验收与发布门槛

### 共同 guest 程序

同一份源码按支持的 guest ISA 构建。先 `fork`，然后父子各创建一个线程，避开 Windows 当前多线程 `fork` 限制。用 pipe、共享页和 futex 建立确定性握手，确认保存前每个线程所在阶段。由宿主测试驱动记录 worker PID 与 guest PID/TID，保存成功后关闭原 worker，再恢复整组。

| 检查 | 成功条件 |
| --- | --- |
| 进程和线程 | 新宿主 worker 替换原 worker。每个 guest PID/TID、父子关系、原 PC 的后续行为、四份 TLS 和应用进度匹配。 |
| 打开描述 | 父子交替读取同一描述，得到连续且唯一的字节序列。另开同一文件的 FD 独立推进。两处 `dup` 可见相同状态标志，并可保留各自 `CLOEXEC`。 |
| 映射 | 父子通过不同客机地址看到同一共享 backing 的写入。私有页、已分段权限和客机指针继续有效。 |
| 管道和等待 | 保存前写入的消息只消费一次。另一个线程在空管道或 futex 上阻塞，恢复后由真实写入或唤醒解除。已完成待返回的操作向 guest 返回一次。 |
| `wait` | 父进程用原 guest PID 回收子进程，得到预期退出状态。单独用例覆盖保存时已退出但未回收的子进程与第二次回收的结果。 |
| CPU 契约 | 让测试目标缺少一个快照所需能力。恢复返回具体能力错误，线程入口和外部标记显示执行了零条 guest 指令。 |
| 保存失败 | 覆盖不支持的资源、无法停下的线程、成员变化和写入失败。源会话继续，目的快照未发布，消息及 FD 仍可按原语义使用。 |
| 恢复失败 | 注入最后一个 worker 启动或映射失败。所有已导入对象及暂停 worker 被清理，未观察到 guest 执行。 |
| 格式兼容 | 旧 Linux 和 macOS 快照由原入口恢复。新格式覆盖未知必需记录、截断、越界、重复 ID、坏引用和根文件身份错误。 |
| 同宿主 GUI | 同一个 Qt Quick 场景、原 worker 退出、GPU 缺席时真实按键获 ACK。随后原窗口提交来自新代际 renderer 的第一帧。单列两段时间。 |

### 发布顺序

1. **边界收敛。** 映射、FD 与进程身份的普通运行基线通过。删除已迁移的重复分支，确认 worker 仍走原入口。
2. **跨进程和线程。** 三个目标后端先跑两进程四线程的普通执行与共享对象用例。用同一套 observable 行为核对 PID、偏移、共享页和管道。
3. **会话 checkpoint。** 本地持久保存和整组恢复通过，CPU 和事务失败用例齐全。按实际宿主与 ISA 标注结果。Windows 原生或实机结果和兼容层结果分别记录。
4. **图形和性能。** 同宿主 Qt Quick 路径通过后再做按需恢复的端到端对照。记录可交互和首帧两组结果，为对象存储与跨宿主的下一阶段提供基线。

现有回归入口见 [ELF runtime suite](../../tests/legacy/elf-runtime/README.md)、[映射 fixture](../../tests/legacy/elf-runtime/fixtures/mapping_model.c)、[FD events fixture](../../tests/legacy/elf-runtime/fixtures/fd_events.c)、[Linux 单线程 checkpoint](../../tests/legacy/elf-runtime/linux_checkpoint.py)、[macOS 单线程 checkpoint](../../tests/legacy/elf-runtime/macos_checkpoint.py)、[Windows standalone](../../tests/legacy/elf-runtime/windows_standalone.py) 和 [GUI e2e](../tests/gui/e2e/README.md)。

### 基线复跑命令

从仓库根目录运行。环境变量指向本机架构匹配的产物，构建方式见各入口。会话用例接通后在同一测试驱动注册，各宿主共享断言和结果字段。

~~~sh
python3 tests/legacy/elf-runtime/suite.py --list
python3 tests/legacy/elf-runtime/macos_checkpoint.py "$MAC_ELFRUN" "$ARM64_CHECKPOINT_FIXTURE"
python3 tests/legacy/elf-runtime/linux_checkpoint.py "$LINUX_TEMPLATE"
python3 tests/legacy/elf-runtime/linux_checkpoint_sqlite.py "$LINUX_TEMPLATE" "$SQLITE_AMALGAMATION"
python3 tests/legacy/elf-runtime/windows_standalone.py "$WINDOWS_VMIA_EXE"
python3 tests/gui/e2e/qt_quick_hotplug.py "$MAC_VMIA_APP" work/qt-hotplug --direct
~~~
