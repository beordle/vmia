# macOS-DroidVM：在骁龙手机的 Gunyah 虚拟机里跑 macOS

本地克隆：`/home/user/Droid-VM/macOS-DroidVM`，浅克隆，只有一个提交 524d27b（2026-11-16）。下文的路径都相对这个目录。内核补丁、4K 页和内核集合的构建见 [总览与 vmia 路线](总览与%20vmia%20路线.md)，本文只讲虚拟机一侧。标【推断】的是笔者的判断。

**仓库之外的部分：** crosvm 的分支（`wip/macos-virtio-gpu`）、virglrenderer 分支（`wingpu-droidvm-1102`，内含 drm2kgsl）、virtio-media 的改动，以及 DroidVM App 的 IPC 代码（私有的 `ios` 仓库）都不在本仓库，只能从文档里的提交号知道它们改了什么。

## 1. 宿主栈

- **层次：** Android → Qualcomm Gunyah（EL2 上的 Type-1 hypervisor）→ crosvm（`--hypervisor gunyah`）→ macOS。
- **两种启动方式：**
  - 产品路径：经 DroidVM App 的守护进程 droidvmd 写配置启动（`scripts/droidvm-app.py`）；
  - 调试路径：直接在手机上运行 crosvm（`scripts/run-macos-vm.py:77-86`），用 `--protected-vm-pseudo-unprotected --hugepages`。
- **内存：** 来自 Gunyah 的 2 MiB 大页池（`gh_hugepage_reserve`，`scripts/phone_pool.py`），默认 5 GiB，全部常驻。开机 70 s 内手机可用内存从 6.7 GB 降到 2.7 GB，后台 App 被杀 19 个。
- **vCPU：** 8 个，不绑核。绑核时，被宿主线程占住的核上的 vCPU 只能干等，拖窗口时 10 s 内会出现约 6 次 50–450 ms 的停顿。
- **ADT 要两次启动才能生成：** 先用占位盘启动一次，让 crosvm 导出这台 VM 的 FDT（`--dump-device-tree-blob`）；离线转成 ADT 打进启动盘，再正式启动。设备一变，MMIO 布局就变，必须重新导出。

**Gunyah 和 KVM 的差别给他们带来的问题：**

| 现象 | 处理 |
| --- | --- |
| 空闲 vCPU 的 WFI 留在 hypervisor 里，宿主看这些线程一直可运行，宿主侧的 halt-poll 不起作用 | 降低压力，改为浮动亲和 |
| XNU 只在收到第一个 IPI 后才进入 idle，板级驱动从不发 IPI，8 个 vCPU 全速空转（宿主显示 800%） | ArmCpu 给自己发一个 SGI，idle 一律走 WFI；到登录界面的时间 85 s → 73 s |
| 持锁的 vCPU 被宿主调走超过 0.25 s，guest 判为锁超时 panic | `ml-timeout-lock-scale=40`，放宽到 10 s |
| stackshot 的 IPI 应答预算只有 10 ms，宿主实测等待 13–36 ms | `ml-timeout-debug-ack-scale=100` |
| 处于 WFI 的 vCPU 会丢电平中断（INTx） | 能走 MSI 的设备都改走 MSI；磁盘保留自旋加轮询 |
| 计数器 19.2 MHz，而 macOS 用户态写死 24 MHz | 内核把读数乘 5/4，`mach_timebase_info` 报 125/3 |

## 2. 固件与启动

1. crosvm 加载 `edk2-macos.fd`：edk2-gunyah 编译时去掉了 virtio-gpu 驱动，引导阶段只保留 simplefb 的 GOP。
2. UEFI 从 384 MiB 的 FAT 启动盘加载 UniXNU.efi，再加载 DarwinBoot。这里的 DarwinBoot 打了两个补丁：内核窗口扩到 512 MB，并接受 arm64e 内核。
3. DarwinBoot 把内核集合、ADT、信任缓存和打包的 Data 种子交给 XNU。
4. XNU 按 `MACOS_ROOT_UUID` 从单一 APFS 容器的系统卷启动，`rootauth=0` 跳过封印检查。

ADT 在宿主上用 `make-droidvm-adt.py` 生成，本仓库在运行时对它做字符串替换注入：
- **机型身份：** VirtualMac2,1、APPLE7。根节点的 `compatible` 保持板子原值，免得 Apple 的 AppleVirtualPlatformARM 匹配上来。
- **设备节点：** `paravirtualizedgraphics,gpu`（显示）、`arm,pl030`（RTC）、`pcie,vmapple1`（PCIe）、GIC 的 MBI 帧。
- **安全与引导相关：** 256 字节随机种子，`lp-sip0=0x2`，48 字节全零的 `boot-manifest-hash`。

`overlay/edk2/GunyahBootPkg/XnuPlatform` 实现了"固件运行时核对 FDT 与预期一致，再发布 ADT"。【推断】当前的启动盘没有用它。

## 3. 呈现给 macOS 的虚拟硬件

**核心思路是尽量复用 Apple 自己给 Virtualization.framework 写的虚拟机驱动。** 这些驱动来自通用 Mac 的 IPSW 里的 `kernelcache.release.vma2`：

- **PCIe：** 只用 `AppleVirtualPlatformPCIE` 主桥和它的 MSI 控制器。为满足它的依赖，`ARMPlatformStandIn` 补上 51 个缺失符号。
- **virtio：** Apple 自带的 `AppleVirtIO` 全家可以直接驱动 crosvm 的 virtio-pci 设备，包括块设备、网卡、输入。
- **USB：** Apple 原版的 `AppleUSBXHCIPCI` 驱动 crosvm 的 xHCI。

**中断：** GICv3，由 ArmCpu 直接驱动。MSI 经 crosvm 的 MBI 帧（GICv2m 布局）进来，自写的 `DroidVMGicMsi`（219 行）充当 Apple PCIe 桥的中断父节点。virtio-mmio 设备用电平 SPI。

**自写或移植的 kext**（`overlay/kext/`）：
- 显示：DroidVMDisplay，1436 行；
- 输入：DroidVMInput，973 行；
- GPU：DroidVMGpu；
- 视频：DroidVMVideo；
- 音频：DroidVMAudio；
- 其他：NativeAES（软件 AES）、ARMPlatformStandIn、DroidVMAPFSVisibility。

## 4. 各设备的端到端链路

| 设备 | guest 侧 | 传输 | 宿主（crosvm / Android） | 结果 |
| --- | --- | --- | --- | --- |
| 磁盘 | Apple 的 AppleVirtIOBlockStorageDevice | virtio-pci + MSI | 一个镜像文件，GPT 里一个 APFS 容器，含 System、Data、Preboot、VM、Update、Hardware、xART | 顺序写/读 1024/1770 MiB/s，4K 随机约 9k IOPS |
| 网络 | Apple 的 AppleVirtIONetwork | virtio-pci | tap 桥接到手机 Wi‑Fi，由路由器 DHCP 分配地址 | 20–38 MiB/s |
| 显示 | DroidVMDisplay（照 AppleParavirtDisplay 逆向） | virtio-gpu MMIO | swap 的 IOSurface 页直接做成 guest blob（`SET_SCANOUT_BLOB`），宿主用 udmabuf 导入，再 Vulkan blit 到 Android 窗口 | 1920×1080@120，guest 侧零拷贝；独立的光标队列 |
| 输入 | DroidVMInput，用 Virtualization.framework 虚拟触屏的报告描述符加 Apple multitouch 协议 | 4 个 virtio-input PCI function | App 的触屏、鼠标、键盘 | 触摸已验收 |
| 音频 | DroidVMAudio（IOAudio2Device） | virtio-snd MMIO | Android AAudio | 宿主延迟 168 → 31 ms |
| 视频 | guest 用户态零改动：VideoToolbox 自带的半虚拟化解码器去找 `AppleVideoToolboxParavirtualizationDriver`；DroidVMVideo 在 guest 内核里扮演"宿主"一侧 | virtio-media（V4L2） | 解码直接交给高通的 msm_vidc 硬件，IOSurface 页经 udmabuf 让硬件直写；编码走 MediaCodec | 720p 解码 156–234 fps；4K HEVC 92–105 fps；零 CPU 拷贝 |
| USB | Apple 的 AppleUSBXHCIPCI | crosvm xHCI + MSI-X | `crosvm usb attach` 直通 | 鼠标、U 盘可用 |
| 剪贴板、文件共享 | 没有实现，靠 SSH | | | |

## 5. GPU：Metal 到手机 Adreno 的完整链路

1. Metal.framework 找到 IOAccelerator 服务，从 `/Library/GPUBundles/NativeAdrenoMetal.bundle` 加载插件。插件类必须继承 Apple 私有的 `IOGPUMetalDevice`，加载它要求 SIP 的 `lp-sip0=0x2`。
2. 插件前端把 Metal 调用交给 metal2vulkan（固定版本加 7 个补丁），翻成 Vulkan 调用。
3. Turnip（Mesa 的开源 Adreno Vulkan 驱动，加 35 个补丁）在 guest 里通过 `tu_knl_darwin_virtgpu.cc` 访问内核。
4. 内核侧的 user client 伪装成 AGXAccelerator，实现在 DroidVMGpu 里；底下是 virtio-gpu 的 **DRM native context**（capset 6），即 guest 直接构造 GPU 自己的命令流，宿主只负责转交，不做 API 翻译。
5. 宿主侧：crosvm → virglrenderer 的 drm2kgsl → 手机的 KGSL 驱动 → Adreno 830。

**内存与同步：**
- 缓冲对象就是调用进程自己的 guest 页，物理段列表交给宿主导入；IOSurface 也原地导入。没有独立显存。
- 带 fence 的提交由中断唤醒等待者，原来的 100 µs 轮询已经改掉。

**帧率演进：**
- 早期卡在 60 帧；
- 优化后约 112 帧；
- 加了三重缓冲和"把 SkyLight 的 1.25 帧唤醒规则改掉"之后，拖窗口显示端达到 118–121 帧/s；
- 换新版 Turnip 后掉到 69–72 帧/s，原因还没查清。

**已知问题：** wired 内存偏高；每次提交都整块刷新 surface 缓存；Weather 应用占 CPU 140–200%；需要预编系统的 Metal 库。

## 6. 现状

- **能用：** 桌面、自动登录、Safari、视频播放、Metal 加速、硬件编解码、声音、录音、网络与 SSH、USB。
- **不能用：**
  - Apple 账户登录：ADI 预配返回 -43004，根因未证实；
  - mobileactivationd、cryptexd、fairplayd 等被拒绝执行；
  - 系统更新；
  - NVRAM 不能持久保存。
- **启动时间：** 新种子首次启动到登录界面约 245 s（主要在生成 LaunchServices 和 dyld 缓存）；平时 loginwindow 约 73 s。
- **代码规模：** 约 11 万行，其中 6 万行是生成物，xnu 补丁 1.3 万行，自写 kext 4800 行。

## 7. 对 vmia 的启发

1. **最省事的设备策略是骗 Apple 自己的虚拟机驱动。** 只要提供 Apple 驱动认得的设备（`pcie,vmapple1` 的主桥、virtio-pci 设备），磁盘、网络、输入、USB 就都用 Apple 原版驱动，guest 里一行代码都不用写。即使 vmia 不模拟硬件，这也说明：给 XNU 提供"Apple 认识的设备形状"，比给每类设备写自家 kext 省事。
2. **VideoToolbox 的半虚拟化协议（'vtpv'）可以直接利用。** 只要在 guest 内核里扮演"宿主"一侧，用户态完全不改就能获得硬件编解码。reims-vgpu 的仓库里也有这份协议说明（`docs/reims-vgpu-vtpv-contract.md`）。
3. **两种 GPU 分法的取舍：**
   - DroidVM 用 DRM native context：guest 里跑完整的 Vulkan 驱动（Turnip），宿主只转交命令流。前提是宿主 GPU 和 guest 驱动配套（Adreno 对 Turnip）。
   - reims-vgpu 在 Metal API 层切开：guest 只序列化，宿主翻译。和宿主 GPU 型号无关。

   vmia 面对的宿主 GPU 五花八门，应该选 reims 的分法。
4. **vCPU 被宿主抢占会触发 XNU 的各种超时。** 只要 XNU 不独占物理 CPU（vmia 的两条路线都是这样），锁超时、IPI 应答超时、时基这几项就必须一开始就放宽或接管，DroidVM 和 xnulinux 都在这上面踩过坑。
