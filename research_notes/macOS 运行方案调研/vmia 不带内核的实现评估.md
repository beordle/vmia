# vmia 不带 Linux 内核，怎么运行 XNU 和 macOS 用户态

前提：vmia 是纯用户态程序，不装内核模块，也不自带 hypervisor。所以 xnulinux（把 XNU 作为模块装进 Linux 内核）和 DroidVM（借手机里的 Gunyah）的做法都不能照搬。可用的零件有三样：
- xnulinux 为"纯 EL0 宿主"写好的 XNU 补丁和 FKI 接口（`fki-ko/fki.h` 的 `FKI_CAP_EL0` 一组原语）；
- vmia 现有的翻译引擎和宿主层；
- 22 号文档规划的两条提供者轴：[22-single-process.md](../../runtime/refactor/22-single-process.md)。

标【估计】的数字没有经过测量。

## 1. 纯 EL0 宿主要提供什么

| 原语 | 语义 |
| --- | --- |
| `fki_kmem_alloc`、`fki_kmem_alias`、`fki_high_map` / `unmap` / `flush` | 把 XNU 的"DRAM"和内核高地址（链接地址 `0xfffffff0…`）映射出来 |
| `fki_as_create`、`fki_as_map`、`fki_as_unmap`、`fki_as_flush` | 每个 macOS 进程一个地址空间；XNU 的 pmap 往里建映射，这些映射只是 XNU 页表的缓存 |
| `fki_utcb_create`、`fki_utcb_set_as`、`fki_utcb_set_pac`、`fki_utcb_run`、`fki_utcb_resume`、`fki_utcb_fpu_read` / `write` | 在指定地址空间里运行一个用户上下文，直到遇到系统调用、缺页或被打断，把寄存器和停止原因交回 XNU |
| linux64 host call（`linux64_abi.h`） | idle、IPI、时钟、磁盘、网络、输入、通道、hostcall 等 |

XNU 一侧，补丁 0001 里有 465 处 `linux64_el0_*`，另有 0011、0013、0014 三个专门补丁，已经把特权操作改成调用宿主：FPU 状态、icache 维护、用户页表同步、UTCB 入口、内核映射预取。从补丁说明看，这种模式在多 CPU 下真跑过，但宿主一侧没有公开。

## 2. 路线一：借宿主系统自带的虚拟化接口

可用的接口：macOS 的 HVF、Linux 的 KVM、Windows ARM64 的 WHP。对应 22 号文档里的地址空间提供者 (c) 和执行上下文提供者 (c)。

- **做法：** vmia 进程建一台只有一个 EL1 薄层的小 VM。薄层负责建立内核高地址映射，并为每个地址空间维护一套 stage-1 页表；XNU 和 macOS 进程都在这台 VM 里运行。也可以直接让 XNU 在 EL1 独占，那就和 DroidVM 一样，不再需要 EL0 补丁。
- **设备：** 不模拟硬件，XNU 的驱动直接调 vmia 的宿主层。
- **性能：** 系统调用和缺页都在 VM 内完成，接近原生；只有设备 I/O 会产生 VM exit（22 号文档估计每次 1–3 µs）。
- **代价：**
  - 要虚拟化权限：macOS 上是 `com.apple.security.hypervisor` 授权，Linux 上是 `/dev/kvm`；
  - 本质上是一台轻量虚拟机，快照、迁移要走另一套格式。

## 3. 路线二：完全不用虚拟化，"XNU 当库用"

对应地址空间提供者 (b)（同一个宿主进程里的窗口）和执行上下文提供者 (a)（宿主线程）。

1. **XNU 内核代码由 vmia 的 aarch64 翻译引擎执行。** 宿主进程映射不了内核高地址，所以引擎给 XNU 的每次内存访问加一个固定偏移：基址放在 x27，这个寄存器 aarch64 引擎已经虚拟化掉了，每次访问多 1 条 `add`（22 号文档 4.3 节）。地址运算和指针比较不受影响，只有实际访存被重定位。
2. **macOS 进程各占一个地址窗口。** XNU 的"物理内存"是一块 memfd，`fki_as_map` 就是把 memfd 的页 `mmap(MAP_FIXED)` 到对应进程的窗口里。写时复制和缺页由 XNU 自己的 pmap 和 `vm_fault` 处理，vmia 不需要实现 Mach 的虚拟内存语义。
3. **`fki_utcb_run` 就是让引擎切到这个窗口去执行，没有跨进程通信。** 停下的事件有三种：`svc #0x80`（系统调用）、宿主的 SIGSEGV（缺页）、kick（打断）。这三种都由 vmia 的执行上下文接口（`LinuxEngine` 的 `enter`、`resume`、`kick`）交还给 XNU。
4. **设备：** XNU 的驱动直接调用 vmia 宿主层的函数，没有任何虚拟硬件。
5. **GPU：** 照 reims-vgpu 的分法，macOS 进程里的 Metal 插件只序列化调用，vmia 一侧用 metal2vulkan 在宿主 Vulkan 上执行。同一进程内内存天然共享，不需要拷贝。
6. **PAC：** 引擎可以把 PAC 指令照原样执行（Apple Silicon 上，所有窗口共用宿主进程的密钥），也可以改写成普通指令（没有 PAC 的 arm64 上）。代价是不同 macOS 进程之间的 PAC 不隔离，UniXNU 也是这样处理的。

**另一种进程模型：** 每个 macOS 进程一个宿主进程，即地址空间提供者 (a)，也可行。但这样 `fki_utcb_run` 就成了跨进程的交接，每次系统调用多一次往返，和 gVisor 的 ptrace 平台、Darling 的 darlingserver 是同一类代价。单进程更合适。

## 4. 对比

| | 路线一：宿主虚拟化 | 路线二：XNU 当库 |
| --- | --- | --- |
| 权限 | 虚拟化授权或 `/dev/kvm` | 无，普通进程 |
| 宿主 | arm64 上的 macOS、Linux、Windows | 任何 arm64 宿主 |
| 用户代码速度 | 接近原生 | 翻译开销，加上每次访存多约 1 条指令 |
| 系统调用 | 在 VM 内完成 | 进程内切换，【估计】0.1–1 µs |
| 缺页 | 硬件处理 | 宿主信号 → XNU → `mmap`，【估计】每次几 µs，最可能成为瓶颈 |
| 内核代码 | 原生执行 | 被翻译执行，正确性风险更高 |
| 与 vmia 的契合度 | 一般，像一台小虚拟机 | 高：复用引擎、22 号文档的窗口设计、宿主层和快照 |

两条路线都只适用于 arm64 宿主。vmia 没有 arm64 到 x86 的翻译引擎，x86 宿主要跑 arm64 的 macOS 等于再写一个 Stela，不建议。

## 5. 建议

- **主线走路线二，路线一作为可选的加速后端**，接在同一套提供者接口上，有虚拟化权限时启用。
- **验证平台用 Apple Silicon Mac。** vmia 已有 macOS ARM64 worker 和 aarch64 引擎，许可上也最干净。当前用的这个容器是 x86 的，做不了这个验证。
- **第一阶段的目标是"XNU 在 vmia 里启动到 `bsd_init`"：**
  1. 用 xnulinux 的脚本编出 EL0 版 XNU，驱动先用 PureDarwin 版（`free-kc`），完全不碰 Apple 二进制；
  2. 给 aarch64 引擎加内核地址重定基，【估计】2,000–3,000 行；
  3. 实现 EL0 宿主原语，【估计】3,000–5,000 行；
  4. 跑起来，逐个排查卡住的地方。按 xnulinux 的经验，这一步以月计。
- **从第一天起就要放宽或接管这几项：** 锁超时、IPI 应答超时、时基（macOS 用户态写死 24 MHz）。原因是 XNU 不独占物理 CPU，DroidVM 和 xnulinux 都在这上面踩过坑（见 [DroidVM 虚拟机实现](DroidVM%20虚拟机实现.md) 第 1 节）。
