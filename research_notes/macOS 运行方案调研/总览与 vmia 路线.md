# 在非 Apple 环境运行 macOS：现有方案怎么做的，vmia 应该怎么做

调研对象是 2026 年秋天以来几个公开项目的源码，加上 Stela 的公开报道（它的源码已被作者删除）。每个项目都由一个子代理通读本地克隆，再由笔者核对关键处。标【推断】的是笔者的判断，没有标的都能在源码或文档里找到出处。

本地克隆位置（浅克隆，只读参考）：

| 项目 | 路径 | 许可 |
| --- | --- | --- |
| xnulinux | `/home/user/afk-surf/xnulinux` | fki.ko GPL-2.0；xnu.ko、补丁、kext APSL-2.0；部分 BSD-2-Clause-Patent |
| UniXNU（主仓库与 DarwinBoot、ArmCpu、XnuPrelink 等组件） | `/home/user/UniXNU/*` | BSD-2-Clause-Patent |
| macOS-DroidVM | `/home/user/Droid-VM/macOS-DroidVM` | 没有 LICENSE 文件，源码头部写 BSD-2-Clause-Patent |
| WSM / WSML | `/home/user/mxhm11cr/WSM`、`/home/user/akitaonrails/WSM-Linux` | Apache-2.0；WSML 未声明 |
| reims-vgpu | `/home/user/steelbrain/reims-vgpu` | GPL-2.0-or-later OR LGPL-3.0-or-later |
| metal2vulkan（UniXNU 组织下的版本） | `/home/user/UniXNU/metal2vulkan` | GPL-2.0-or-later OR LGPL-3.0-or-later |
| Stela | `/home/user/tylertms/stela`，仓库里只剩一句下架说明 | 已下架 |

---

## 0. 结论

1. **没有人重写 macOS 的用户态。** 所有能跑到桌面的方案都直接用 Apple 原版的用户态：dyld 共享缓存、框架、WindowServer、守护进程。来源是用户自己从 Apple 下载的 IPSW 或安装器。能不能跑 Mac App，取决于能不能把 Apple 原版用户态"骗"起来，而不是能不能模拟出系统调用。Darling 式重写框架的路线，在这批项目里一个都没有。
2. **内核用的是 Apple 开源的 XNU 源码，自己编译，再接一层新的"机器层"。** xnulinux、UniXNU、DroidVM 都用 `xnu-12377.121.6`，各自打补丁：
   - xnulinux 22 个，主补丁 1.24 万行；
   - UniXNU 74 个以上；
   - DroidVM 52 个。

   IPSW 里的内核缓存只取原版 kext 的二进制，原地重新链接到自编内核上。这些 kext 包括 AMFI、APFS、Sandbox、IOHID、IOSurface 等，没法自己编。WSM 是例外：它用 OpenCore 在 QEMU/KVM 里启动原版 x86 内核。
3. **真正的难点集中在四件事上：**
   - **页大小：** Apple 用户态按 16K 页设计，非 Apple 硬件用 4K。
   - **安全链：** AMFI、信任缓存、SIP、SSV、SEP、PAC，全靠补丁和启动参数逐个绕过。
   - **平台：** 设备树（ADT）、boot_args、中断控制器、定时器、时基 24 MHz，都要伪造或替换。
   - **GPU：** 没有 Metal 设备，WindowServer 就不能用加速合成，桌面卡得没法用。
4. **GPU 的答案已经收敛到同一个底座：metal2vulkan**（steelbrain 写的 Rust 库，把 Metal 的 AIR 着色器编成 SPIR-V，并在 Vulkan 上实现 Metal 运行时）。在它之上分出三种接法：
   - **reims-vgpu：** 自制半虚拟 PCI 显卡，在 Metal API 层切开，客户机只序列化，宿主做翻译。最完整，约 95 万行。
   - **xnulinux：** 在 macOS 进程内直接跑 metal2vulkan，底下接 lavapipe（CPU）或 Venus（经 host call 转到 Linux 的 DRM）。
   - **UniXNU / DroidVM：** 进程内 metal2vulkan，底下接 Turnip（Adreno），在真机或 virtio-gpu 上跑。
5. **"一个 Mac 应用一个宿主窗口"目前只有 WSM 做了，而且做得很朴素。** 它没有 guest 侧代理：靠 SSH 跑 JXA 脚本拿窗口列表，像素来自 QEMU 的 VNC 或截屏，宿主按窗口矩形裁剪，输入走虚拟 USB 键鼠。
6. **法律风险是实打实的。** 所有项目都要求用户自备 Apple 的二进制。Stela 火了一个多月就被作者下架。macOS 的许可协议限定在 Apple 品牌硬件上运行。
7. **对 vmia 最有价值的线索是 xnulinux 的"纯 EL0 宿主"接口。** 它的 FKI 接口里有一组 `FKI_CAP_EL0` 原语：
   - `fki_as_*`：宿主管理的用户地址空间；
   - `fki_utcb_*`：在指定地址空间里运行一个用户上下文，遇到异常停下；
   - `fki_kmem_*` / `fki_high_*`：内核高地址映射。

   XNU 一侧的补丁已经为这种模式做好：0001 里有 465 处 `linux64_el0_*`，另外 0011、0013、0014 三个专门补丁，从补丁说明看是在多 CPU 下真跑过的。但宿主一侧不在这个仓库里，原文是 "host-specific integration lives in that host's own project"。这组接口恰好对应 vmia 路线图 [22-single-process.md](../../runtime/refactor/22-single-process.md) 里的"地址空间提供者"和"执行上下文提供者"两条轴。也就是说，vmia 可以去做那个"宿主"：用 HVF 或 KVM 提供地址空间和执行上下文，让 XNU 在 vmia 控制下运行，而不必把 XNU 塞进宿主内核（xnulinux 的做法），也不必启动一整台虚拟机（WSM 的做法）。

---

## 1. 五种方案一览

| | xnulinux | UniXNU | macOS-DroidVM | WSM / WSML | Stela（已下架） |
| --- | --- | --- | --- | --- | --- |
| 一句话 | XNU 编成 Linux 内核模块，和 Linux 内核共处 EL1 | UEFI 引导打过补丁的 XNU，裸机运行 | 在安卓 Gunyah 虚拟机里跑 macOS | QEMU/KVM 虚拟机里跑原版 x86 macOS，按窗口投射 | UEFI 程序，把 arm64 macOS 整机翻译到 x86 |
| 宿主 | arm64 Linux（需要 PAC，Linux 运行在 EL1） | 非 Apple arm64 设备（小米 Pad 6S Pro / SM8550） | 骁龙安卓手机（Gunyah + crosvm） | x86 Windows（WHPX）或 Linux（KVM） | x86 PC 裸机 |
| XNU 来源 | 开源 xnu-12377 + 22 个补丁 | 开源 xnu-12377 / 10063 + 70 多个补丁 | 开源 xnu-12377 + 52 个补丁 | Apple 原版 x86 内核 | Apple 原版 arm64 内核 |
| XNU 运行级别 | EL1，与 Linux 共享 TTBR1 根表 | EL1，独占硬件 | EL1，虚拟机内 | 虚拟机内的 ring 0 | 被翻译执行 |
| 页大小 | 4K granule；XNU 的 VM 页默认 16K（vm16k） | 4K（重新加回 BCM2837 机器层） | 4K | 原生 | 未知 |
| 用户态 | 用户自己的 macOS 27 磁盘（tart 从 IPSW 装出），cryptex 合并进系统卷 | IPSW 中的 OS 卷和 cryptex，按 UUID 和 sha256 钉住 | 两个 IPSW 拼出来 | 从 Apple 下载安装器，在 Recovery 里装 | 用户提供安装器 |
| GPU | metal2vulkan + lavapipe / Venus（经 host call 到 Linux DRM） | metal2vulkan + Turnip（真 Adreno 740） | metal2vulkan + Turnip，经 virtio-gpu 到宿主 KGSL | reims-vgpu：半虚拟 PCI，宿主 metal2vulkan → Vulkan | 自写 Metal→NIR 的 NVIDIA 驱动 |
| 显示到用户 | 帧缓冲转储成文件，再经 WebRTC 推流；或 macOS 自带的屏幕共享 | 真机屏幕 | virtio-gpu 屏幕 | 每个 Mac 窗口一个宿主窗口 | 真机屏幕 |
| 状态 | 能到桌面，Safari、Chrome 能用；30 分钟压测无崩溃 | 能到桌面（无人值守测试）；多数子系统已实现 | 能登录、GPU 合成约 118 帧/s、有声音；Apple 账户登录失败 | 可用但不稳定；只支持 x86 Tahoe；常驻内存约 18 GB | 早期，慢，经常启动不了 |
| 新写代码量（约） | 7.1 万行（核心机制约 2 万） | 主仓库 52 万（文档占 41 万）+ 设备仓库 11 万 | 11 万（其中生成物 6 万） | 2.1 万 | 不可得 |

---

## 2. 按能力拆解：每件事各家怎么做

### 2.1 让 XNU 跑起来：机器层

XNU 的机器相关代码在 `osfmk/arm64`、`osfmk/arm`，默认面对 Apple 自家 SoC：AIC 中断控制器、iBoot、SPTM/TXM、KTRR。三个源码路线的做法分成两类。

**换平台（UniXNU、DroidVM）。** XNU 仍然独占 EL1，只把 Apple SoC 换成通用 ARM：

- **机器配置：** 重新加回 Apple 旧开源树里的树莓派 3 配置 BCM2837（`NO_MONITOR`，不用 PPL 和 SPTM；`ARM_ARCH_TIMER`；4K 页），见 `UniXNU/patches/xnu-12377/bcm2837-machine-config.patch`。
- **中断控制器：** AIC 换成 GICv3。`ArmCpu` 继承 `IOCPU`，自建 `IOCPUInterruptController`；IPI 用 SGI 0，时钟用虚拟定时器 PPI 27，副核用 PSCI 拉起（`UniXNU/ArmCpu/ArmCpu.cpp`）。这些驱动编成静态归档链进内核，在 `KernelConfigTables.cpp` 里注册 personality，不是独立 kext。
- **平台专家：** `ArmDTPlatform`，负责 NVRAM 代理和 RTC 后备。

**寄生宿主（xnulinux）。** XNU 和 Linux 内核同处 EL1，按"谁拥有什么"分账：

- **寄存器归属：** `TPIDR_EL1` 归 Linux，XNU 的当前线程指针改放 `TPIDR_EL0`；x18（Linux 的 shadow call stack）跟着 CPU 走。PAC 密钥、TTBR0、TCR 在每次世界切换时交换（`xnu-ko/world.S`）。
- **CPU：** 每个 XNU CPU 是一个绑定到某个 Linux CPU 的 kthread。XNU 的"中断开关"是虚拟的（`linux64_vint`），真实 DAIF 始终屏蔽。
- **空闲、IPI、定时器：** 不用硬件中断，全部是 host call 加轮询。idle 调 `fki_idle_until`，单次最多睡 20 ms；IPI 是置位加 `fki_kick_cpu`；到期的定时器在 idle 返回、重新开虚拟中断、用户态被打断这三处投递。
- **内核地址空间：** XNU 的内核页表项直接拷进 Linux 的 L1 表（`KERNEL_TABLES` host call），硬件遍历 XNU 自己的 L2/L3。
- **用户态：** 进入 EL0 前把 `VBAR_EL1` 切到 XNU 的向量，SVC、缺页走原生的 `sleh_synchronous`；内核态的缺页由 kprobe 从 Linux 的 `__do_kernel_fault` 截过来，延后交给 XNU 处理。

**纯 EL0 宿主（xnulinux 的 FKI 预留接口，XNU 一侧已实现）。** XNU 整个运行在 EL0：
- **宿主提供：** 内核高地址的映射（`fki_kmem_alloc`、`fki_high_map`）、每个 macOS 进程的地址空间（`fki_as_create`、`fki_as_map`），以及"在某个地址空间里运行一个用户上下文，直到它异常或被打断"（`fki_utcb_run`、`fki_utcb_resume`，寄存器结构是 `fki_utcb_regs` 和 `fki_utcb_stop`）。
- **XNU 一侧（补丁已做）：** 特权操作改成宿主调用，包括 FPU 状态（`linux64_el0_fpu_flush`/`invalidate`）、icache 维护、内核映射预取、用户 PTE 同步（`linux64_el0_sync_user_pte`）、UTCB 入口（`linux64_el0_utcb_entry`）；CPU 号改从 `TPIDRRO_EL0` 读。
- **xnulinux 自己的状态：** 原生 arm64 后端对这组原语全部返回 `-EOPNOTSUPP`，只在 `xnu-ko/xnu_main.c` 的 `run_m2b_el0` 里调用。

【推断】这种宿主的形状和 gVisor 的 KVM 平台、L4 的 UTCB 很像：一个能管多套页表、能"进入用户态直到陷入"的执行环境。在用户态程序里实现它，需要硬件虚拟化（HVF/KVM），因为 XNU 内核链接在 `0xfffffff0...` 的高地址，普通用户进程映射不了；而 macOS 进程要有独立的地址空间和 EL0 执行。

### 2.2 内核集合：自编内核如何用上 Apple 原版 kext

三个源码项目的做法一致：**丢掉 Apple 的内核本体，保留 kext 二进制和它们的地址，只改 kext 指向内核的分支和指针。**

- **xnulinux：** `scripts/kclink/kclink.py` 以 Apple 的 `kernelcache.release.vma2` 为布局模板，把自编内核放进它的段槽；`--keep` 保留 31 个 Apple kext（含依赖共 72 个）；自家 kext 以 arm64e 目标文件 `--native` 链入；threaded rebase 改写成 chained fixups。面向最终用户时，`scripts/apple-kc/link.sh` 用 HTTP range 只从 IPSW 下载约 81 MB 的内核缓存。
- **UniXNU：** `XnuPrelink/fileset_*.py` 做同样的事。iPadOS 27 的内核缓存没有符号，要靠代码比对把原版内核函数和自编内核配对；macOS 27.3 带符号，按名字配对。还要应用 split-seg v2、重算 corecrypto 的 FIPS HMAC。
- **DroidVM：** `scripts/kc-build.py`、`kc_reloc.py`、`kc_native.py`。
- **共同的限制：** 一个 macOS 版本对应一份段槽布局，系统盘必须关掉软件更新（xnulinux `production.md`）。Darwin 26 的 XNU 源码还没发布，所以 macOS 27 是"xnu-12377 加上补回的 Darwin 26 系统调用和 KPI"在跑。

### 2.3 页大小：4K 内核跑 16K 用户态

Apple 的代码签名页（CodeDirectory `pageSize=14`）、dyld 共享缓存的 slide info、nano malloc 都按 16K 设计。UniXNU 和 DroidVM 的内核按 4K 编译，于是要补这些地方：

- 签名哈希：先按 16K 块校验原签名，再派生每个 4K 页的哈希（`native-4k-signature-hash-cache`）。
- 共享缓存 slide 按整个 16K 窗口做（`native-4k-shared-region-slide`）。
- mmap 按 16K 对齐，因为 V8 和 PartitionAlloc 假设 16K 页（DroidVM 0044）。
- 4K 三级页表下用户 VA 只有 39 位，但 objc 按 47 位剥 PAC，所以把 T0SZ 改成 17（DroidVM 0010）。
- AMFI 在 4K 内核栈上的栈检查会误判，靠 GOT 改绑绕过（DroidVM 0035）。

xnulinux 用了更省事的办法：硬件 granule 仍是 4K，XNU 的 VM 页设成 16K（`linux64_vm16k=1`，PAGE_RATIO 4）。用户态看到的就是 16K 页。代价是 TLB 覆盖范围小，访存密集代码最多慢 1.6 倍。

### 2.4 伪造 iBoot：boot_args、设备树、时基

- **boot_args：** 按 `pexpert/arm64/boot.h` 的 v2 布局填写。XNU 只认一段连续 DRAM：DarwinBoot 分配一个连续窗口，可以跨过固件保留区（`darwinboot-memory-excluded`）；xnulinux 用 `mem=` 让 Linux 少管一段内存，再用 `memremap_pages` 拿过来。
- **ADT（Apple 设备树）：** UniXNU 在构建主机上把 FDT 转成 ADT，只导出带 `unixnu,adt-name` 的节点；xnulinux 在 `xnu.ko` 里现场手写。两者必需的节点和属性差不多：
  - `/chosen`：`random-seed` 要 256 字节，`boot-uuid`，`apfs-preboot-uuid`，`chip-id`（缺了 `gethostuuid()` 会一直卡住）；
  - `/chosen/asmb`：`lp-sip0`、`lp-sip1`，csr 从这里读 SIP；
  - `/product`：MobileGestalt 需要；
  - `/cpus`：故意不写 `device_type "cpu"`，免得 Apple 的 AppleARMCPU 匹配上去驱动 AIC；
  - `/arm-io/gpu`：`paravirtualizedgraphics,gpu`，让 IOMobileFramebuffer 去等自家显示驱动。
- **时基：** macOS 用户态假定计数器是 24 MHz，CoreAudio 写死了这个值。宿主频率不同时：
  - xnulinux 用 `droidvm-timebase-hz=24000000` 让内核缩放，并在异常向量里直接回答 `mach_absolute_time`（补丁 0020）；
  - DroidVM 在 libsystem_kernel 的计时例程里内存补丁 `x0 += x0>>2`（19.2 MHz 乘 5/4 得 24 MHz）。

### 2.5 安全链：逐个绕过

| 机制 | 做法 |
| --- | --- |
| SIP | ADT 的 `lp-sip0`：0x2 是 `CSR_ALLOW_UNRESTRICTED_FS`，`/Library/GPUBundles` 需要它；0x800 是 unauthenticated root |
| SSV（系统卷封印） | 补丁 0003 / `rootauth=0` 跳过封印检查；xnulinux 默认把 OS cryptex 合并进系统卷，因此破坏 seal |
| AMFI | 原版 AMFI 照常运行，但要提早注册（UniXNU `native-security-init`）；加启动参数 `amfi_get_out_of_my_way=1` 或 `mac-amfi-launch-permissive=1`；xnulinux 还直接改了 KC 里 AMFI 接受的最低平台版本 |
| 信任缓存 | 从 Preboot 或 IPSW 取出原版静态信任缓存，经 ADT 占位交给内核；自建二进制的 CDHash 另加一个 owner 模块 |
| SEP | 不存在。AppleKeyStore 用软件替身（xnulinux 伪造 `AKSKernelServices` 表；UniXNU 的 AppleKeyStoreState 明确说"不是硬件数据保护"）；mobileactivationd、cryptexd 被拒绝执行 |
| PAC | xnulinux：每次世界切换交换五组密钥。UniXNU：所有进程共用一套密钥，文档原话 "PAC does not isolate processes" |
| Apple 账户、iMessage | 都不能用（DroidVM 记录"未知错误"；WSM 遇到虚拟机检测） |

### 2.6 设备

| 设备 | xnulinux | UniXNU | DroidVM | WSM |
| --- | --- | --- | --- | --- |
| 磁盘 | XnuDisk（IOBlockStorageDevice），host call → `kernel_read/write` 读写镜像文件 | VirtioMmioBlock；RamBlock 加持久覆盖层 | virtio-blk、APFS 单容器 | QEMU virtio-blk 或 AHCI |
| 网络 | XnuEthernet → Linux 上的 netdev `xnu0`，再做 NAT 和 DHCP | Wi‑Fi 驱动（Ath12k） | virtio-net | virtio-net 用户态网络 |
| 输入 | XnuInput：每 4 ms 轮询一个 evdev 记录文件 | 触屏和 HID 驱动 | virtio 输入 | QMP 注入虚拟 USB 键鼠 |
| 显示 | XnuDisplay（IOMobileFramebufferLegacy），每 16 ms 拷到帧缓冲 | GopFramebuffer（UEFI GOP 交接） | DroidVMDisplay（virtio-gpu blob） | reims-graphics-pci 的 scanout |
| 密钥 | XnuEAN 伪造 AppleNVMeEAN，数据存到宿主文件 | SoftwareAES、AppleKeyStoreState | NativeAES | 原版 x86 macOS |

xnulinux 的设备**全部轮询**：网络 1 ms 或 10 ms，输入 4 ms，显示 16 ms，idle 单次最多 20 ms。这是它最朴素、也最容易改进的地方。

### 2.7 GPU：metal2vulkan 是共同底座

macOS 的 WindowServer、CoreAnimation 和应用都要一个 Metal 设备。Metal.framework 用 `IOServiceMatching("IOAccelerator")` 找到加速器服务，读它注册表上的 `MetalPluginName` 和 `MetalPluginClassName`，加载对应 bundle，实例化成 `MTLDevice`。三种接法都利用这个机制。

| | 切开的位置 | 翻译在哪做 | 状态 |
| --- | --- | --- | --- |
| reims-vgpu | Metal API 层：guest bundle 继承 Apple 私有的 `IOGPUMetalDevice`，把每个 Metal 调用序列化成命令流，经半虚拟 PCI 设备（1234:5247）的共享内存环交给宿主 | 宿主进程（QEMU 里静态链接的 Rust 库），metal2vulkan → 宿主 Vulkan | 最完整：Metal 3、OpenGL（经 Apple 自带的 GL-over-Metal）、VideoToolbox；GPU 受限负载接近原生；短板是每个 draw 约 2 µs 的宿主解码开销 |
| xnulinux | 应用进程内的 Metal 插件，metal2vulkan 直接在 macOS 进程里跑 | 应用进程内，底下接 lavapipe（CPU），或 Venus 经 XnuDrm 的 host call 转到 Linux 的 `/dev/dri` | 能用；Venus 下 IOSurface 每帧往返拷贝 |
| UniXNU / DroidVM | 同 xnulinux | 应用进程内，底下接 Turnip（Mesa 的 Adreno Vulkan 驱动） | 能用，DroidVM 约 118 帧/s |

reims-vgpu 设计文档（`docs/graphics-kext/design.md`，8865 行）给出了切在 API 层的理由：如果切在 Vulkan 层，每个 guest 进程都要带一份翻译器，而且翻译占用 guest 的 vCPU。还有几个值得借鉴的细节：
- GPU 地址和对象 id 由 guest 自选，宿主按 guest 给的值 pin 住，所以创建对象不需要往返，argument buffer 也不需要修补；
- doorbell 握手在繁忙时完全不产生 VM exit；
- 着色器库按内容哈希缓存，宿主有就不再传；
- 资源走 udmabuf 零拷贝（要求 Linux ≥ 7.2，因为更早的内核会把 AMD 显卡的页映射错）。

### 2.8 把 Mac 应用放到宿主桌面上

- **WSM：** 详见 0 节第 5 条。补充几个做法：
  - 遮挡区域用"堆叠稳定时留下的干净帧"回填；
  - 菜单栏按颜色检测后裁成一个单独的窗口；
  - 缩放是在 guest 里模拟拖动窗口边缘；
  - 红黄绿按钮靠找特定颜色的像素团定位。

  装机全程自动化：在 Recovery 里用虚拟键盘逐字敲命令，再把 Terminal 刷成红底或绿底，宿主截屏判断成败。整套做法的局限很明显：像素不是零拷贝，延迟 68–106 ms。
- **xnulinux：** 整屏推流。帧缓冲写到 `/dev/shm` 的文件里，GStreamer 编码后经 WebRTC 推到浏览器；输入经 data channel 回来，追加到 evdev 记录文件。
- **reims-vgpu：** WindowServer 加速合成后的 IOSurface 直接作为宿主窗口的纹理，零拷贝显示整屏。

【推断】如果要真正做到按窗口零拷贝，应该在 guest 里通过 WindowServer 的合成结果或 CGS/SkyLight 的私有接口拿到每个窗口的 IOSurface。这批项目都还没走到这一步。

---

## 3. 共同规律

1. **用户态全部用 Apple 原版，项目自己写的只是内核机器层、几个替身 kext 和 GPU 插件。** 这一部分的规模在 1 万到 5 万行之间，真正难的是知识：哪个属性缺了会卡住、哪个检查要绕过。这些知识大量记在各项目的文档和补丁说明里，可以直接复用。
2. **版本强绑定。** 内核集合按版本固定段槽布局，macOS 一升级，补丁和配对表都要重做，所以都关掉了软件更新。
3. **PAC 和 arm64e 是硬门槛。** 能跑的源码路线都在 arm64 宿主上，而且要求 FEAT_PAuth。x86 宿主只剩两条路：WSM（停在最后一个 x86 版本 macOS Tahoe 26），或者 Stela 式的整机翻译。
4. **GPU 是体验的分水岭。** 没有 Metal 就是 CPU 合成，WindowServer 的 CPU 占用能到 300%。metal2vulkan 已经成了事实上的公共底座，许可是 GPL-2.0-or-later 或 LGPL-3.0-or-later 二选一。

---

## 4. 对 vmia 的意义：可选路线

vmia 现有的相关能力：
- **执行：** 两个只翻译用户态的影子引擎（x86-64→x86-64、arm64→arm64）。
- **内核语义：** `core/` 实现的是 Linux 语义。
- **宿主层：** 有 darwin、linux、win32 三套。
- **显示：** Wayland 和 Cocoa 两条路径；旧版里有 virgl 的 GPU 路径。
- **快照与迁移、实例 broker 和共享内存。**
- **路线图：** 已经为 hypervisor 留了"地址空间提供者"和"执行上下文提供者"的位置（[22-single-process.md](../../runtime/refactor/22-single-process.md) 第 2 节）。

### 路线 A：vmia 做 XNU 的"纯 EL0 宿主"（推荐深入验证）

- **做法：** 在 arm64 宿主上（Apple Silicon 用 HVF，arm64 Linux 用 KVM），vmia 提供 xnulinux 定义的那组 EL0 原语：
  1. `fki_kmem_*` / `fki_high_*`：在一个只含 EL1 薄层（shim）的 VM 里映射 XNU 内核的高地址；
  2. `fki_as_*`：为每个 macOS 进程建一套 stage-1 页表；
  3. `fki_utcb_*`：在指定页表下进入 EL0 运行，遇到 SVC、缺页、中断就退回 vmia。

  XNU 本身用 xnulinux 已经做好的 EL0 补丁编译。磁盘、网络、输入、显示这些设备由 vmia 的 host 层提供，取代 xnulinux 那些靠轮询、读写文件的 kext 后端。
- **为什么适合 vmia：**
  - 正好落在 22 号文档规划的两条提供者轴上；vmia 的 host 层、快照、实例模型可以直接复用；
  - 不需要往宿主内核里塞模块（xnulinux 必须加载内核模块，带 Proprietary 标记）；
  - 不需要固件和整台虚拟机（WSM 要 QEMU、OpenCore，常驻 18 GB）。
- **前提和风险：**
  - 只能在 arm64 宿主上跑，而且要 PAC（Apple Silicon 满足）；
  - EL0 宿主的宿主一侧要从零写，xnulinux 没有公开参考实现；
  - XNU 一侧的 EL0 补丁属于 APSL-2.0，许可要隔离（vmia 只实现接口，XNU 补丁单独分发）；
  - Apple 原版 kext 和用户态必须由用户自备；
  - 在苹果硬件上做，这部分许可问题最小。
- **规模估计：** EL1 shim 加三组原语约 3,000–6,000 行；替换设备后端约 3,000 行；集成和启动约 2,000 行。按 xnulinux 的经验，"能启动到桌面"需要几个月，而且主要时间花在排查启动卡在哪里。

### 路线 B：vmia 驱动一台 EL1 虚拟机（DroidVM 和 WSM 的方向）

- **做法：** XNU 在 VM 里以 EL1 独占运行，设备是 virtio 或自研的半虚拟设备，可以复用 UniXNU 的 ArmCpu、DarwinBoot，或者 Apple 自带的 VMApple 平台驱动（DroidVM 用 vma2 内核缓存就是这个思路）。
- **评价：** 技术上最成熟，但这其实是在做一个专用虚拟机管理器，和 vmia "按进程运行、轻量、可快照"的定位离得最远。在 Apple Silicon 上，它还要和 Apple 自带的 Virtualization.framework 竞争，而后者本来就能合法运行 macOS 虚拟机。

### 路线 C：Mac 上的 Mac 应用容器（上一轮评估里的推荐）

- **做法：** 在 macOS 宿主上，用宿主自己的框架和内核，vmia 只负责隔离、快照、迁移。
- **评价：** 合法性最好；技术上是另一类问题，主要是 Mach IPC 和守护进程的隔离，和这批项目关系不大。

### 路线 D：只取组件

- **reims-vgpu 的 Metal API 层半虚拟化设计和 metal2vulkan：** 无论走 A 还是 B，GPU 都应该照搬这个架构：guest 侧插件序列化，宿主侧翻译，资源零拷贝，guest 自选地址。它们是 GPL 或 LGPL 二选一，按 LGPL 动态链接可以和 vmia 的许可兼容，需要具体核对。
- **WSM 的窗口投射技巧和装机自动化：** 可以借鉴，但精度和延迟都不够好。
- **xnulinux 的 FKI 接口、`linux64_abi.h`、kclink；UniXNU 的 ADT 规则、XnuPrelink、DarwinBoot：** 都是现成的知识库和工具，可以直接复用。

### 建议

1. **先做路线 A 的两周可行性验证**，目标只定在"XNU 在 vmia 的 EL0 宿主下跑到 `bsd_init`"：
   - 在 Apple Silicon 上（HVF，宿主有 PAC）照 xnulinux 的方式构建带 EL0 补丁的 XNU；
   - vmia 写一个最小 EL1 shim，加 `fki_kmem`/`fki_high`/`fki_as`/`fki_utcb` 四组原语；
   - 先用 xnulinux 的 `free-kc`（PureDarwin kext，不含 Apple 二进制）起内核，避开许可问题，验证机制本身。
2. **验证通过后**，再接 Apple 原版用户态，同时设计 vmia 的设备后端（磁盘、网络、输入、显示），以及 reims 式的 Metal 半虚拟化。
3. **不建议走路线 B。** 它是在重做一个虚拟机，vmia 没有优势。
4. **许可先行。** 动手前先确认三件事：
   - APSL 补丁与 vmia 许可的隔离方式；
   - metal2vulkan 按 LGPL 使用的条件；
   - 产品只面向 Apple 硬件（Apple Silicon 宿主）。

   Stela 的下架说明：在非 Apple 硬件上运行 macOS 这条路，风险不在技术。

---

## 附：各项目的关键文件

- **xnulinux：**
  - 接口和 ABI：`fki-ko/fki.h`（FKI v5，含 EL0 原语）、`xnu-patches/include/linux64_abi.h`（host call ABI v8）；
  - 加载器：`xnu-ko/xnu_main.c`（`run_m2b`、`run_m2b_el0`、`build_boot`、`xnu_hook_body`）、`xnu-ko/world.S`；
  - 补丁：`xnu-patches/0001`（机器层主体）、`0011`/`0013`/`0014`（EL0 宿主）、`0019`/`0020`（性能）；
  - 内核集合：`scripts/kclink/kclink.py`；
  - 文档：`docs/production.md`（限制与权宜之计）、`docs/smp.md`、`docs/hosted-service.md`。
- **UniXNU：**
  - 概念文档：`UniXNU/docs/concepts/boot-chain.md`、`docs/xnu/four-k-page-tables.md`、`docs/porting/arm64e.md`、`docs/porting/device-tree.md`；
  - 补丁和配置：`patches/xnu-12377/*`、`profiles/os/macos-27.3-26C5035r/profile.toml`；
  - 组件：`DarwinBoot/DarwinBootPkg/Driver/DarwinBoot.c`、`ArmCpu/ArmCpu.cpp`、`XnuPrelink/fileset_*.py`。
- **macOS-DroidVM：** `docs/xnu-12377-port.md`、`patches/xnu-12377/README.md`、`docs/k27-userspace-manifest.md`、`scripts/product.py`、`configs/product-k27.json`。
- **reims-vgpu：**
  - 设计和约定：`docs/graphics-kext/design.md`、`docs/architecture.md`；
  - 协议：`crates/reims-vgpu-graphics/src/wire.rs`（线协议）、`ops.rs`；
  - guest 侧：`guest/bundle/src/RgfxMetalPrivate.h`、`guest/kext/src/Info.plist`；
  - 测试与偏差：`docs/accuracy-ledger.md`、`docs/graphics-kext/benchmark.md`。
- **WSM：**
  - 窗口投射：`src/wsm-runtime/src/window_streamer.cpp`；
  - 装机自动化：`src/wsm-runtime/src/provisioner.cpp`；
  - 宿主合成：`src/wsm-compositor/src/compositor.cpp`；
  - guest 侧配置：`src/wsm-guest/provision/wsm-offline-setup.sh`。
