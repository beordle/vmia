# VMIA Darwin 实验交接与沉淀

实验分支是 `codex/darwin-abi-experiment`，当前基线已推进至 `658fa75f`（已合入最新 `origin/main`）。验证环境是 Apple Silicon，使用 macOS 26.0.1（`25A362`）原版系统卷，默认**彻底隔离宿主原生 `IOAccelerator` / `IOSurfaceRoot` 直通**（杜绝宿主屏幕 GPU MMU fault 死机），改为自研 **100% 宿主安全、零拷贝的跨进程虚拟 Metal GPU 栈**（`VMIAMetal.bundle` → 跨平台 `runtime/core/gpu/` → 独立 supervisor `AF_UNIX` Metal 服务 → 宿主官方 `Metal.framework`）。

目标是给 VMIA 一个 macOS rootfs 路径，由现有 ARM64 引擎和用户态内核启动原版 Apple 用户态。最终验收是在同一实例中由原版 WindowServer 驱动显示和输入，完整渲染登录界面 / 桌面，并支持父进程 `fork` 后 `exec` 原版 AppKit Mach-O、真实鼠标键盘交互与 `wait` 退出状态回收。一个实例只跑一种系统的程序，父进程也是 Mach-O（`refactor/48-personality.md` 3.4）。

## 内核与宿主边界

- VMIA core 管 Linux 和 Darwin ABI 共用的进程、线程、内存、VFS、FD 和跨进程对象。Mach 权利、消息通道、workqueue/workloop、事件投递和 guest 设备对象均在 `runtime/core/` 内实现，保持跨平台、不依赖宿主 POSIX 头文件。
- Darwin ABI 的布局转换放在 `runtime/abi/darwin` 和 `runtime/personality/darwin/syscall.c` / `darwin_workqueue.c` / `darwin_surface.c`。
- rootfs 提供原版 dyld、libSystem、`launchd`、目录服务、`WindowServer`、`loginwindow`、`SecurityAgent` 和应用框架；启动器以系统卷为只读 lower，写入落在每次启动的临时 upper 目录。
- `boot-darwin` 创建的实例关闭宿主 WindowServer 桥，由 guest 内原版 `WindowServer` 经 `IOMobileFramebuffer` / `IOSurfaceRoot` 提交 scanout，宿主 `vmia display` 只负责呈现帧缓冲与回传键鼠事件。

## 已验证的端到端里程碑（`833599b8`）

在原版 macOS 26.0.1（`25A362`）系统卷上，整条桌面与登录界面链路已完整打通：

1. **引导与核心守护进程全量拉起（零崩溃、零 SIGBUS）**：
   - `launchd` 作为 PID 1 完成 bootstrap，`Failed to create a job monitor` 与 `Failed to mark/unmark endpoint as throttled` 报错均彻底归零（`0` 次）。
   - `--unsandboxed` 直挂 `DirFs` 后 VFS 延迟从 15–56ms 降至 **1–76µs（~700–10,000× 提速）**；暖盘启动 `opendirectoryd → runningboardd → loginwindow → coreservicesd → WindowServer → lsd → ViewBridgeAuxiliary → authd → SecurityAgent` 仅需 **1–2 分钟**。
   - `opendirectoryd`、`cfprefsd`、`configd`、`tccd`、`trustd`、`runningboardd`、`coreservicesd`、`lsd`、`notifyd`、`logd`、`WindowServer`、`loginwindow`、`ViewBridgeAuxiliary`、`authd`、`SecurityAgent` 全程**零崩溃、零 SIGBUS**。
2. **完整登录界面真像素点亮**：
   - 原版 `WindowServer` + `AGXMetal` + `SecurityAgent`（`LoginUIKit`）完成全屏合成，输出 `1280×720 stride=5120`，全像素扫描 **`nonblack=921600/921600`（100% 非黑）**，真实渲染出 macOS 26 锁屏 / 登录界面（渐变壁纸、顶部日期 `Thu Dec 10` 与大号时钟 `9:35`、右上角电源图标及实时光标）。

## 本轮沉淀的建模级修复清单

所有修复均遵循"操作系统正确建模、不写特判、不改 guest 目录权限"原则：

| 提交 | 子系统 | 根因与建模修复 | 解决的真实症状 |
|---|---|---|---|
| `28786d55` | 时间 / VFS | 修 `gettimeofday(116)` 与 `mach_absolute_time` 对齐；对齐 `overlayfs` `f_fsid`；只读 VFS 跳过无效 `umask`/`getxattr` | 系统时钟偏差、VFS 校验失败 |
| `96abd580` | MACF / Quarantine | 实现 `mac_syscall` Quarantine op 84 | `colorsyncd` / `WindowServer` 报错 |
| `bf7139ce` | OverlayFS upper | `prepare_darwin_upper` 继承 lower 目录 UID/GID 与精确 mode | 冷启动 `trustd` `EACCES` |
| `4d28de2d` | 线程生命周期 / Workqueue / 诊断 | 1) `fixed_native.c` 用 `_Atomic int started` acquire/release 屏障 + `_Atomic unsigned threads` 消除新线程 `tid=0` 启动竞态；2) `darwin_guest_on_exit` 在 `kernel_darwin_reset` 前标记同进程兄弟线程 `exiting = 1`，防止退出时被 `MACH_RCV_PORT_DIED` 唤醒撞 `BRK`；3) `DarwinWorkqueue.events` 扩至 `2048`；4) `fn_signal_handler` 在终止前落盘 `write_darwin_crash_report` | 新线程偶发宿主 `SIGSEGV`、`WindowServer` 退出撞 `BRK`、workqueue 槽耗尽、宿主段错误无现场 |
| `94b981f0` | Mach 端口通知 | `mach_port_request_notification` 允许 `MACH_NOTIFY_DEAD_NAME` 传非零 `sync`（对齐 XNU 语义） | `WindowServer` `CGXRegisterForPortNotification: invalid value` |
| `b1b22cb8` + `58f06c76` | 实例消息通道 / Mach IPC | `HOST_CHANNEL_SLOTS` 提至 `2048`，单通道上限 `128` 防少数高频通道饿死全局槽；`MACH_SEND_TIMEOUT(0)` 在通道满时最多退避 500ms | `runningboardd` / `WindowServer` 调 `cfprefsd` 撞 `MACH_SEND_TIMED_OUT` 永久挂死 |
| `26e27a31` | 实例通道性能 | `KernelChannel` 增加 `_Atomic uint32_t queued_count`、`KernelChannelArea` 增加 `_Atomic uint32_t used_slots`，统一经 `set_slot_state()` 维护；`kernel_channel_ready()` 与 `send_without_waiting()` 改为 O(1) 无锁 | 彻底消除 `logd` `kernel_darwin_poll_mach` 的 `1800 ports × 2048 slots` 全局锁扫描（`os_log` 从 5.3s 降至微秒级，`runningboardd` 180s→15s） |
| `f149f856` | Darwin Socket / Mach MIG / Kqueue | 1) `darwin_socket_call` 支持 `PF_SYSTEM`（`SYSPROTO_EVENT` → `NETLINK_KOBJECT_UEVENT`）与 `PF_ROUTE`（→ `NETLINK_ROUTE`），`darwin_ioctl` 支持 `SIOCSKEVFILT` / `SIOCGKEVID` / `SIOCGKEVFILT`；2) 实现 `mach_port_extract_right`（MIG `3215` → `3315`）；3) `DarwinAbiState.kevents` 扩至 `1024` | 根治 `configd` `KernelEventMonitor` `SIGSEGV (fault_addr=0x54)`；根治 `launchd` `Failed to create a job monitor (ENOMEM)` |
| `c1ca8823` | Open File Description / Signal | 在 `GuestFileDescription` 上建模原子 `nosigpipe` 标志（跨 `dup`/`dup2` 共享），打通 `SO_NOSIGPIPE`（`setsockopt`/`getsockopt`）、`F_SETNOSIGPIPE`/`F_GETNOSIGPIPE`（`fcntl`），并在 `write`/`writev`/`pwrite`/`sendto`/`sendmsg` 抑制 `kernel_signal_broken_pipe` | 根治 `WindowServer` 写已关闭连接被 `SIGPIPE` 误杀 |
| `9a8c9c63` | Mach 端口死亡通知 | 在 `KernelChannels` 增加 O(1) 无锁 `kernel_channel_is_dead()`，在 `DarwinPort` 记录 `dead_name_notify`，在注册、轮询及发送失败路径投递 `MACH_NOTIFY_DEAD_NAME`（ID `72`） | 对端服务死亡后客户端可即时感知并重连 |
| `93e0e2ea` | 致命信号进程清理 | `darwin_guest.c` 的 `default_action` 在 `raise(host)` 终止前执行 `darwin_guest_on_exit()` / `kernel_darwin_reset()` | 崩溃服务端在退场前发完 `MACH_NOTIFY_SEND_ONCE`（`71`）并排空在途 channel，根治客户端（`tccd` / `loginwindow`）同步 `mach_msg` 永久挂死 |
| `e347ec26` | Workloop / Syscall 530 | 在 `darwin_workqueue.c` / `darwin_syscall.c` 实现 `kqueue_workloop_ctl`（syscall `530`，`KQWL_CTL_ALLOC` / `KQWL_CTL_DESTROY`） | 根治 `WindowServer` 因 `-ENOSYS` 回退到 `_dispatch_workloop_activate_simulator_fallback` 而在第 5 分钟必现的 `_dispatch_source_invoke + 1980` `SIGSEGV (fault_addr=0x2c)`（已验证持续运行 10+ 分钟零崩溃） |
| `ac19eedd` | Workqueue 并发事件校验 | `darwin_workqueue.c` 的 `spawn_worker` 在 `mmap`/`mprotect` 释放 `abi_lock` 后重新校验 `event->dispatching`/`filter`/`ident`/`workloop`，若已被并发 `EV_DELETE` 清除则中止派生 | 根治 `opendirectoryd` 在 `_dispatch_kevent_merge + 32` 收到被清零 kevent 导致的 `SIGSEGV (fault_addr=0)` |
| `b345c2e6` | Darwin 进程级凭据模型 | 1) `fixed_native.c` 的合成 `KernelTask holder`（`fixed_native_poll_mach_locked` / `relay_memory_pressure` / `fixed_native_ingest_mach`）及 `darwin_workqueue.c` `spawn_worker` 继承进程真实 `cred`；2) `darwin_syscall.c` 在 Darwin `setuid`/`setgid`/`setreuid`/`setregid`/`setgroups`/`initgroups` 成功后全进程广播 `p_ucred` | 根治非 root 守护进程（如 UID 282 的 `trustd`）由 Mach 回调派生的 workqueue worker 以 UID 0（root）运行、创建 UID 0 `0700` 目录导致主线程 SQLite dotlock `mkdir` 永久 `-EACCES` 死循环阻塞 `MobileInstallationHelperService → appinstalld → lsd → loginwindow` 整条链 |
| `2579c8f6` | Mach 无发送者通知 / Workqueue | 1) `channel.c` 维护 O(1) 无锁 `send_count`/`make_send_count`，在 `darwin_syscall.c` 实现 `MACH_NOTIFY_NO_SENDERS`（ID `70`）；2) `DarwinWorkqueue.events` 扩至 `8192`、`DARWIN_WORKQ_WORKLOOPS_MAX` 扩至 `1024`；3) 增加 `VMIA_DIAG_DIR` 门控的 `rpc-errors.log` 诊断日志（今天是 `--debug darwin-diag-dir=DIR`） | 根治 `opendirectoryd` 在 `EV=2048` 撞 `BUG IN LIBDISPATCH: Unexpected error from kevent` 崩溃 |
| `d48a694f` | FD 表并发安全 | `files.c`（`descriptions_with` / `kernel_files_fork_prepare` / `kernel_files_after_fork`）与 `darwin_guest.c`（`prepare_fork_poll_descriptions`）改用 `guest_fd_acquire` + 可扩容数组 + `guest_file_release`，消除无锁遍历期间并发 `open`/`close` 导致的空指针解引用、越界写与 UAF | 根治多线程 `launchd` 在 `posix_spawn(244)` 期间触发 `kernel_files_fork_prepare + 100` 宿主 `SIGSEGV (fault_addr=0x18)` |
| `815e8f2b` | ARM64 影子翻译 | `shadow_emit.c` 在 `darwin_syscalls` 下放行 Apple Silicon EL0 常用系统寄存器（`S3_4_C15_C10_6` timebase、`S3_6_C15_C1_5` APRR/TPRO），不改 `decode.c`（保留 Linux CBMC 证明） | 解决合入 `origin/main` 后 `dyld` `mach_absolute_time` 触发 `SIGILL` |
| `9c8cdc2f` + `be86568a` | 致命信号锁秩序 | `darwin_guest.c` 中 `default_action()` 经 `darwin_guest_on_exit_locked(..., signal_lock_held=1)` 进入退出清理，避免宿主 `kernel_signal_relay`（`kernel_current == NULL` 但已持 `KSYS_LOCK_SIGNAL`）或 guest 线程在 `default_action` 路径重入 `KSYS_LOCK_SIGNAL` 自死锁 | 根治崩溃进程（如 `trustd`）卡死为不释放端口的活僵尸、拖死 `lsd → loginwindow` |
| `a8716be9` | VFS / DirFs 性能与扩展属性 | `--unsandboxed` 下 `proxy_fs_open()` 进程内直挂 `DirFs` 绕过 Unix-socket RPC；macOS `host_file.c`/`dir_fs.c` 补齐 `getxattr`（隐藏 `user.vmia.*`）与 `user.vmia.dirflags`（`UF_NOUNLINK`/`UF_DATAVAULT`）回读 | VFS 延迟从 15–56ms 降至 1–76µs（~700–10,000× 提速），同时保住 `tccd`/`runningboardd`/`WindowServer` 路径与目录属性语义 |
| `4ffad978` | Mach 通道与端口属性 | `HOST_CHANNEL_SLOTS` 扩至 `4096`、单通道上限扩至 `512`；实现 `MACH_NOTIFY_SEND_POSSIBLE`（ID `66`）并恢复 `MACH_SEND_TIMEOUT(0)` 原生非阻塞语义；`darwin_port_set_attributes` 支持 `MACH_PORT_SERVICE_THROTTLED`（flavor `9`） | 消除 `os_log` 通道拥塞队头阻塞与 `launchd` `Failed to mark/unmark endpoint as throttled` 告警风暴 |
| `ec5508ee` | 宿主第三方服务隔离 | `boot-darwin /` 复用宿主系统卷作 lower 时，在 upper 上为 `/Library/LaunchDaemons` 与 `/Library/LaunchAgents` 创建 `.wh..wh..opq` 不透明白名单屏蔽 | 彻底消除宿主商业第三方 daemon（如 `com.tencent.iOA*`）在 guest 内每秒空跑崩溃刷屏 |
| `1021f0dd` | Workqueue 扫描复杂度 | `DarwinWorkqueue` 维护 `event_high_water`，消除 11 处 `8192` 槽（~1MB）全表线性扫描 | 显著降低高频 IPC 守护进程（`diagnosticd`、`opendirectoryd`、`WindowServer`）CPU 占用 |
| `4c753663` + `0db9606a` | Workloop 事件消费模型 | 1) `consume_event()` 派发 `EVFILT_WORKLOOP`（`NOTE_WL_REQUEST`）后按 XNU 语义清零 `event->pending`，消除无 `EV_ONESHOT`/`EV_CLEAR` 时的无限重复派发；2) `pending_event()` 校验 `dq_state` 守卫位 `0x600000001`（`DISPATCH_QUEUE_ROLE_MASK \| DISPATCH_QUEUE_ENQUEUED`） | 根治 `opendirectoryd` 在高并发下触发 `libdispatch` `_dispatch_root_queue_drain_deferred_wlh.cold.4`（`Invalid wlh state`）BRK 崩溃 |
| `833599b8` | 翻译缓存 FD 接管边界 | `process.c` 仅在真正打开翻译缓存文件时传递 `ELFRUN_SHADOW_CACHE_READ=1`/`ELFRUN_SHADOW_CACHE_WRITE=1`，`fixed_native.c` 必须校验环境变量才接管 `WORKER_CACHE_READ_FD(10)`/`WORKER_CACHE_WRITE_FD(11)` | 根治未开 `--cache` 时 `darwin_shared_cache_load()` 误劫持分配到宿主 FD 11 的 `vmia-tmpfs` 共享内存（`/apple.shm.notification_center`），在进程退出时 `ftruncate(11, 0)` 引发全机 100+ 守护进程同时 `SIGBUS (notify_check)` 的致命事故 |
| `bf1826dc` | HID 握手与宿主 GPU 默认隔离 | 1) 补齐 `IOHIDEventService`、`IOCFPlugInTypes`、`'esuc'` 及 MIG `2882` 扁平属性匹配 + `instance_jobs_wake_host_requests`；2) 默认关闭宿主原始 `IOAccelerator` / `IOSurfaceRoot` 直通（仅 `VMIA_DARWIN_HOST_GPU=1` 显式开启；今天是 `--debug darwin-host-gpu`） | 打通 `WindowServer` HID 握手，彻底隔离宿主屏幕免受 guest 原始 AGX MMU fault 影响（宿主 `0` 条 `gpuEvent`） |
| `5fb0be8d` + `804fdc6d` | 跨平台虚拟 Metal GPU 栈 | 1) `runtime/core/gpu/gpu.{h,c}` 跨平台虚拟 GPU 协议与句柄管理（含 256 MB `.metallib`、`MTLFunctionConstantValues` 特化、`MTLVertexDescriptor`、零拷贝共享 `MTLBuffer` 与 `IOSurface` 纹理）；2) `gpu_server.c`/`gpu_proxy.c`/`gpu_metal.m` 将宿主官方 `Metal.framework` 隔离在干净非 `fork` 的 `boot-darwin` 进程中执行（规避 macOS `fork`-without-`exec` 的 `libdispatch` 崩溃），通过 `MAP_SHARED` FD + `newBufferWithBytesNoCopy:` + GPU 硬件 blit 实现真零拷贝；3) `VMIAMetal.bundle` 完整审计对齐 macOS 26 `Metal.framework` 643+ SPI 方法；4) 修 `darwin_guest.c` `map_guest_backing` 匿名共享映射 `-EINVAL` | `WindowServer` + `QuartzCore`（122 MB `default.metallib`）通过 `VMIAMetal.bundle` 完整加载 shader、编译管线并输出实时帧缓冲，全程 **0 宿主 `gpuEvent`** |
| `4d602edc` | GPU IPC 监听套接字 / Binary Archive | 1) `JOB_GPU_CONNECT` 从嵌套 `SCM_RIGHTS` `socketpair` 改为 supervisor `AF_UNIX` 监听套接字（`/tmp/vmia-gpu-<pid>.sock` + `accept()`），彻底规避高并发下 XNU `unp_gc` / `sorflush` 将在途 Unix socket 标为 `SS_CANTRCVMORE` 导致客户端 `EOF` + 服务端 `SCM_RIGHTS` `EINVAL(22)`；2) `VMIAMetalDevice` 覆写 `newBinaryArchiveWithDescriptor:error:` 与 `newPipelineLibraryWithFilePath:error:` 返回 `nil` | 根治多进程并发连接 GPU 的偶发断连、`RenderBox` `MTLLoader sliceIDForDevice:` `MTLReportFailure` 及 `unable to create index buffer` |
| `6ae86a27` + `658fa75f` | IOKit `IORegistryEntryID` 匹配与 `_deviceWrapper` | 1) `iokit.{h,c}` + `darwin_syscall.c` 支持 `IORegistryEntryIDMatching()`；2) `VMIAMetalDevice` 从 `IORegistryEntryGetRegistryEntryID` 读取真实 `registryID` 并实现 `-_deviceWrapper` 返回 `self` | 打通 `MTLCopyDeviceForRegistryID()`，根治 `SecurityAgent`（`LUI2UserView` → `AvatarKit` → `VFX`）空指针崩溃，实现 `WindowServer` + `loginwindow` + `SecurityAgent` 全程零崩溃共存 |

## 诊断与排查规范（沉淀工具链）

排查 Darwin 阻塞或崩溃时，禁止长时间盲等轮询，直接用以下标准工具在 10 秒内定位到具体 syscall / 指令：

1. **进程态与死锁快照**：
   ```sh
   /tmp/vmia-darwin-build-fast/vmia inspect-darwin [--dir /tmp/vmia-diag] [COMM_OR_PID]
   /tmp/vmia-darwin-build-fast/vmia inspect-darwin --crashes
   ```
   每次报告包含全部线程阻塞时长、当前 syscall/Mach MSG ID、调用栈 `BT`、最近 32 条 syscall 飞行记录（`RING[-32..-1]`）、workloop `dq_state` 与队列标签。
2. **dyld 共享缓存符号化（1 秒定位 `pc_off`）**：
   宿主与 guest 共用同一份 `dyld_shared_cache_arm64e`（基址 `0x180000000`），直接 `lldb -b -o "target create /bin/ls" -o "image lookup -a $((0x180000000 + pc_off))"` 即可还原符号与反汇编。
3. **launchd 日志直读**：
   宿主直接查 `<upper>/private/var/log/com.apple.xpc.launchd/launchd.log`，无需进 guest。
4. **帧缓冲全像素验证**：
   用控制 socket 拉取 `darwin_instance_display_frame`，检查 `serial`、`width×height` 与全像素非黑计数，区分"未出帧 (`err=35`)"、"纯黑帧 (`alpha=255, RGB=0`)"与"已渲染 UI"。

## Finder 启动回归（2026-12-12，macOS 26.0.1）

在 `2a4752f92` 上使用空白写入层，WindowServer 在 Metal 合成能力检查处反复收到
`SIGABRT`。将构建目录的签名 `VMIAMetal.bundle` 补入来宾后，下一次启动显示了登录界面。
新构建的设备检查见 [GPU 测试说明](refactor/41-gpu.md)。在本轮实例里创建测试用户时
`opendirectoryd` 两次在 `CFArrayGetCount` 崩溃，未建立图形会话。

以下对照只在一次性完整来宾内执行。先确认显示登录界面，在没有 `gui/501` 时通过
`exec-darwin` 直接启动 Finder。首次运行可能需要等待用户级 `lsd` 登记应用，保留启动日志和
本实例的崩溃报告。用同一写入层补齐用户目录后再运行一次。

```sh
finder=/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder
"$vmia" exec-darwin "$control" --user 501:20 "$finder"
"$vmia" exec-darwin "$control" --user 501:20 /bin/mkdir -p /Users/vmia/Desktop /Users/vmia/Documents /Users/vmia/Downloads
"$vmia" exec-darwin "$control" --user 501:20 "$finder"
```

两次均在 `NodeCopyPathName → TNode::GetPath → TNode::GetFullPOSIXPathDetails` 收到
`SIGSEGV`，访问地址 `0x40`，本机共享缓存偏移 `0x624a070`。两次的故障线程都刚完成
两次 `getfsstat`，各返回 3。尚未确认挂载表与故障之间的因果关系。旧的
`HomeNode` 访问 `0x10` 需要在登录后的会话中另行验证。

### 卷身份和桌面检查（2026-12-13）

检查 I 的 `darwin_volume_attrs.c --mount-ids` 用来宾 `getfsstat(MNT_NOWAIT)`
给出的挂载点逐项核对路径和描述符上的设备号、文件系统标识，要求设备号不重复、
且能枚举到 `/dev` 和 `/proc`。这个断言用于 VMIA 的挂载表。
宿主从 APFS 快照引导时，根目录与快照自身的设备号可能不同。
`darwin_iokit_child.c --storage` 要求 BSD 名称和 IOMedia 类匹配到同一设备，未知名称不能命中。
完整 IOKit 用例还会执行 Linux 父进程的 fork、exec、wait 和帧缓冲读写。

用空白写入层启动独立 macOS 来宾。分阶段检查时沿用这次启动的写入层和控制套接字。以下变量指向
`vmia` 可执行文件、该次启动的写入层、控制套接字和保存截图的已有目录。每个阶段在界面出现后执行。

```sh
sh tests/elf-runtime/darwin_boot_metal.sh "$vmia" "$upper" "$control"
sh tests/elf-runtime/darwin_boot_storage.sh "$vmia" "$upper" "$control" --disk-description
sh tests/elf-runtime/darwin_finder_paths.sh "$vmia" "$upper" "$control"
python3 tests/elf-runtime/darwin_desktop.py "$vmia" "$upper" "$control" login "$out/login.png"
# 在来宾正常登录后执行。其他测试用户请传 --uid、--gid 和 --folder。
python3 tests/elf-runtime/darwin_desktop.py "$vmia" "$upper" "$control" desktop "$out/desktop.png"
```

在来宾创建标准用户后，两个阶段均可加 `--account vmuitest --uid 502 --gid 20`。
桌面阶段还要把 `--folder` 指向该用户的目录。以本次创建得到的名字和编号为准。
脚本核对来宾的 `id`、`dscl` 记录，并以该用户身份检查声明的主目录是否存在、
属主是否相符、是否可写且可进入，以及模板中的 `Desktop` 和 `Library` 是否存在。
账户检查不创建用户或输入登录信息。

两个阶段都会查询 WindowServer、opendirectoryd 和 loginwindow 的运行状态。脚本从来宾
launchd 日志中获取 loginwindow 和登录阶段 SecurityAgent 的动态服务名。
桌面阶段要求同一用户的 GUI 域中有 Finder 和 Dock，调用来宾 `open` 打开目录，再次核对进程号。默认观察 30 秒。
检查前后读取本次启动的日志，优先报告关键服务的首次异常退出。服务重启、打开失败、
黑帧或仅光标会判为失败。最终应查看截图确认用户列表，或菜单栏、Dock 和 Finder 窗口。
单独的 Finder 进程、后台用户域和非黑像素计数均不能单独证明桌面可用。
`python3 -B tests/elf-runtime/test_darwin_desktop.py` 使用模拟输出测试判定逻辑。

#### 完整系统实测（macOS 26.0.1）

在 `a0a50db36` 上直接启动 Finder，两次均在 `0x624a070` 崩溃。第二次已在来宾
重建 `/Volumes/Macintosh HD` 根卷链接并确认可访问。带卷标识修复的版本使用全新写入层，
Metal 和存储检查通过，故障线程中 `getfsstat` 的返回值从 3 变成 7。首次以 501
直接启动 Finder 等待约 386 秒后退出 139。补齐 Desktop、Documents、Downloads 后
再次启动，仍在相同偏移访问 `0x40`。这两次都是登录前的独立进程，尚未验证登录后的 Finder。

在同一个一次性来宾内使用系统自带的 `sysadminctl` 创建本地标准测试用户。
出现 `Creating user record` 后，`opendirectoryd` 在
`CFArrayGetCount → CF_IS_OBJC` 访问空地址，缓存偏移 `0x629e54`。
随后 8 次重启均退出 133，首份重启报告为 guest BRK。测试用户未建成。
WindowServer 没有异常退出，SecurityAgent 没有启动，终帧为黑屏。
两阶段探针均先报告目录服务 SIGSEGV。后续应将不创建用户的冷启动与建用户场景分开，
并保留首次崩溃和重启的不同堆栈。共享缓存偏移只适用于该系统版本，测试不依赖具体地址。

#### 辅助卷回归（2026-12-13，macOS 26.0.1）

在 `c305f158f` 上，`statfs` 能识别 `/System/Volumes` 下 6 个独立的辅助卷，
`getfsstat` 却只列出了根卷和 6 个虚拟挂载。登录前以 501 运行
`darwin_finder_paths.sh`，它从目录枚举候选项，用系统的 `NodeCopyFromURL` 和
`NodeCopyPathName` 依次取路径。该检查依赖当前系统上的 DesktopServicesPriv 私有接口，
需要完整来宾和 LaunchServices，首次调用可能等待数分钟。检查 I 只编译检查该探针。

修复前根卷转换成功，Hardware、Preboot、Update、VM 各自可独立复现 Finder 的
`0x624a070` 故障。修复后挂载表返回 13 项，根卷和 Hardware、Preboot、Update、
VM、iSCPreboot、xarts 的路径转换连续两次通过。登录前以 501 启动独立 Finder，
观察 195 秒后主动发 SIGTERM 结束，退出 143。未复现此前的 SIGSEGV。
当时没有图形用户域，仍反复出现 `com.apple.FileProvider` 查找失败。

同一来宾启动约 10 分钟后才创建测试用户。此前 `id vmia` 和 `dscl` 读取用户均正常。
`sysadminctl` 显示 `Creating user record` 后约 1 秒，`opendirectoryd` 仍在
`0x629e54` 处崩溃。launchd 重启服务一次，之后约 6 分钟内没有再次异常退出。
登录界面能够选择测试用户并显示密码框，`id` 返回 UID 502，但主目录未生成，
`sysadminctl` 到停机时仍未成功返回。没有尝试输入密码。`gui/502` 未创建。
此时运行登录检查仍会报告目录服务首次 SIGSEGV。应使用全新的写入层分别验证
只读已有用户、创建标准用户和登录后的桌面，避免复用残留的用户记录。

加入 `MNT_NOWAIT` 缓存后另用全新写入层冷启动，仅查询已有用户。首次路径检查
耗时约 584 秒，重复检查约 3.9 秒，两次均通过。等待期间，路径检查和 loginwindow
的线程在等同步 XPC 回复。一次系统 lsd 主线程采样显示
`LSDatabaseBuilder createAndSeedLocalDatabase:` → `_LSRegisterPluginNode` →
`FileIDTree_FlushPendingEvents` → `FileIDTree_GetCurrentFModWatchEventID_rpc`。
该样本说明冷启动时在建立 LaunchServices 数据库，不能据此把整段延迟归给一次 RPC。
测试同时有编译和其他负载，不能用两轮冷启动耗时衡量挂载缓存的收益。
这次开机约 14 分钟后显示登录界面，登录阶段的 30 秒检查通过，目录服务没有重启。
未验证登录后桌面。以上完整系统实测在合入 `542cb22f4` 前完成，合入后重新构建并
复测卷、IOKit、Mach、mach-platform 和桌面判定用例，未重跑完整启动。

另有一个独立的磁盘描述检查，在有 Disk Arbitration 服务的完整来宾内执行。

```sh
sh tests/elf-runtime/darwin_boot_storage.sh "$vmia" "$upper" "$control" --disk-description
```

原生系统通过路径、BSD 名和 IOMedia 构造 DADisk，三种方式均获得非空磁盘描述。
补齐注册表遍历之前，来宾根卷 UUID 已与 IOMedia 一致，三种方式都能找到磁盘，描述仍为空，检查返回 1。
检查不要求特定的磁盘编号或字段数量。尚未证明该差异和目录服务崩溃之间存在因果关系。

#### Disk Arbitration 回归（2026-12-13，macOS 26.0.1）

原生系统能从根介质继承 `IOMediaIcon`，沿父级找到 `IOBlockStorageDevice`。
旧来宾前一项为空，后一项的 `IORegistryEntryCreateIterator` 返回 `0xe00002c2`。
在虚拟块设备上发布标准字典并补齐注册表遍历后，来宾三种方式都得到 26 个字段，
包括匹配的 `DAMediaBSDName` 和介质 UUID。原生对照为 35 个字段。
检查核对返回的 BSD 名称，避免只创建 DADisk 对象就判成功。来宾仍缺少
`DAVolumePath`、`DAVolumeKind` 和 `DAVolumeUUID`，介质可见不代表挂载卷信息完整。

一次带临时诊断的启动中，WindowServer、lsd、opendirectoryd 和 loginwindow
先后在 `libsystem_featureflags` 异常退出，共同地址为 `0x70102a1ba0`。
只读检查发现来宾功能标记共享表的文件头和长度均不合法。该次目录服务异常早于
创建用户记录，需与 `CFArrayGetCount` 的故障分开记录。未查明写入来源。
`sh tests/elf-runtime/darwin_abi_smoke.sh "$vmia" "$out/shm" shm` 可独立复测共享对象。

在合入 `3adeafe43` 后使用全新写入层和无诊断插桩的构建启动。Metal、磁盘描述和
Finder 路径检查通过，根卷及 6 个辅助卷首次约 499 秒，复测约 3.5 秒。
以 501 独立启动 Finder，运行 123 秒未复现崩溃，随后主动发 SIGTERM，退出 143。
登录前仍重复报告 FileProvider 连接错误。该进程不属于登录后的用户图形会话。

本次在开机约 8 分半后创建标准测试用户。约 9 秒后目录服务再次在
`0x629e54` 访问空地址，调用者为 PlistFile 的 `0x29d58`。该调用点将上一个
函数返回的空值传给 `CFArrayGetCount`。前后读取功能标记共享表，表头和计数均正常。
磁盘描述非空不足以消除该故障。launchd 重启目录服务后，`id` 和 `dscl` 可以查到
UID 502 及声明的主目录，来宾内的 `stat /Users/vmuitest` 仍返回 ENOENT。
`launchctl print gui/502/com.apple.Finder` 报告图形域不存在。
`darwin_desktop.py` 的登录检查按预期拒绝这次启动，报告目录服务首次 SIGSEGV。

本次登录前仅有光标。使用 `vmia trace-darwin waitgraph` 多次采样发现
SecurityAgent 主线程同步等待 storagekitd 回复超过 160 秒，storagekitd 的一个工作线程
同时在等信号量。另有 diskarbitrationd 线程在等同步 XPC 回复，接收者未知。
sysadminctl 主线程在 `CFOpenDirectory` 的 `transaction_simple` 等待信号量超过 6 分钟。
目前无法证明这些等待有同一原因。

只在这次临时来宾内尝试用 launchctl 重启 storagekitd，launchd 报终止操作未实现。
SIGTERM 后仍在等待，主动结束旧进程后由 launchd 重新拉起。约 17 秒后出现登录界面，
按 Esc 能看到测试用户。未输入密码，未进入桌面。不能将这次干预计作正常冷启动通过，
也不要把强制重启服务加入启动流程。完整启动之后另修正了迭代器复位的 MIG 回复，
用新版重跑了 IOKit 等定向检查，未用该版本再启动完整系统。

来宾内 `diskutil info /` 能返回设备编号，却报告没有文件系统。可单独要求验证挂载卷。

```sh
sh tests/elf-runtime/darwin_boot_storage.sh "$vmia" "$upper" "$control" --volume
```

该选项在介质检查之外要求卷路径为根目录，文件系统类型非空，并且卷 UUID 类型正确。
三种构造方式在原生对照均通过，来宾直接运行磁盘探针时三项均缺，返回 1。
下一步应在全新写入层上对照只读已有用户的启动，跟踪存储服务的同步请求与回复。

#### LiveFS 和登录等待（2026-12-13，macOS 26.0.1）

在 `180263576` 上另用全新写入层冷启动，不创建用户。启动约 7 分钟内
`com.apple.filesystems.fskitd` 以状态 1 退出 39 次，Disk Arbitration 的一个同步
请求已等待约 400 秒。用 `trace-darwin waitgraph --filter diskarbitrationd`
定位线程后，检查对应 inspect 文件里六帧之后的回溯。用 `trace-darwin sym` 解析
相对共享缓存基址的偏移，可见 `FSClient setupConnection` 和
`installedExtensionsForUser:replyHandler:`。原生 IOResources 下的 LiveFS 服务在
来宾注册表中缺失，单独运行 fskitd 也在初始化阶段退出。

加入 LiveFS 服务及默认域通知端口注册，再用全新写入层启动。仍只读已有用户。
此时 fskitd 能完成服务端口配置，后续与 loginwindow 一样等待 LaunchServices。
早期三种磁盘查询都只有 26 个字段。约 9 分钟后复测均为 28 个字段，卷路径是根目录，
`diskutil info /` 显示已挂载。仍未报告卷类型和卷 UUID，`--volume` 检查失败。
路径检查耗时约 476 秒，复测约 5.8 秒，根和 6 个辅助卷均通过。
以 501 单独运行 Finder 约 116 秒后主动发 SIGTERM，退出 143。
未复现崩溃，登录前仍有 FileProvider 连接错误。

登录和桌面检查现在也识别 diskarbitrationd、fskitd 和 storagekitd 的非零退出或
信号退出。按需服务正常空闲退出不算启动失败。请使用全新的写入层，避免旧日志干扰。
这次开机约 17 分钟后出现登录界面，Esc 可以显示用户列表。
未手动重启服务，登录检查的 30 秒观察通过。此时目录服务、fskitd 和 storagekitd
均只启动过一次。未输入密码，未启动登录后的 Finder 或 Dock。

在保留该检查的结果和日志后，才用来宾自带的 sysadminctl 创建标准测试用户。
约 9 秒后 opendirectoryd 在共享缓存偏移 `0x629e54` 访问空地址，launchd 随即
重启服务。此时 UID 502 可以查询，主目录和 `gui/502` 均不存在，建用户工具
主线程仍在 `CFOpenDirectory::transaction_simple` 等待信号量。再次检查登录阶段
按预期报告目录服务首次崩溃。不能用创建前的检查结果推断用户创建或登录成功。
其他服务中也观察到 apsd、coreaudiod 和 cloudd 异常退出，未验证与登录的关联。

这次完整启动使用 LiveFS 修复，早于其后的卷容量换算、书签属性修复和主线批量路径查询。
在等待 LaunchServices 时，对系统 lsd 主线程采样 45 次，24 次位于创建书签期间的
FileIDTree 路径查询。样本不代表整段启动的耗时比例。以 Finder 的 Info.plist 为对象，
原生和来宾执行同一探针，创建书签的 7 次中位数分别约 0.19 毫秒和 48 毫秒。
两者均能解析还原路径。来宾当时还有其他启动负载，不能与单进程测试直接比较。
一份仅供实验的构建声明额外的持久对象编号和反查能力，实测反而更慢，未保留该改动。
合入 `c328b34bd` 后重新构建，核对来宾 `statfs` 分配单元为 4096，建议读写大小为
1048576，与原生一致。卷、IOKit、Mach、mach-platform、POSIX 共享内存和 11 个
桌面判定用例通过。停机后用单进程 Shadow、独立写入层和同一探针，按旧、新、新、旧
顺序复测书签，四轮中位数约为 6.18、5.76、7.37、12.37 毫秒，原生约 0.29 毫秒。
两构建还包含主线差异，结果有波动，未证实稳定提速。后续可在同一启动阶段复测
`darwin_volume_attrs.c` 的 `--measure-bookmarks`。未跑所有平台检查。


#### APFS 容器与新用户主目录（2026-12-13，macOS 26.0.1）

跟进 `21c39a340`。原故障是 NULL 数组指针，长度为零的有效数组不会触发该访问。
PlistFile 在 `0x290b0` 调用 `APFSVolumeListUUIDsOfUnlockRecords`。虚拟卷原先直接
挂在块设备下，框架查询父级得到错误 79（EFTYPE）。辅助函数失败后返回 NULL，
调用者在 `0x29d54` 把 NULL 传给 `CFArrayGetCount`。原生只对照了数据卷的注册表层级。
虚拟设备补上独立的 APFS 容器及未加密卷的只读列表长度后，框架返回 0 和有效空数组。
旧构建失败、新构建通过的探针已经并入 IOKit 的 `--storage`，不读宿主的解锁记录。

第一次用新写入层冷启动（`76ea2669d`）。在等待 LaunchServices 建库的 36 次主线程
采样中，17 次在 FileIDTree，10 次在向 diagnosticd 发送日志。Finder 路径探针通过根卷
与 6 个辅助卷，耗时 378 秒，探针启动时间与之前不同。开机约 12 分钟出现登录界面。
两次创建标准账户后 opendirectoryd 保持 PID 75，runs=1，未再触发上述崩溃。
指定 `-home` 时建用户工具明确说明只登记路径。默认路径时，第二个用户的主目录创建请求
报告 XPC 错误 4097。来宾 `createhomedir` 返回 0，但 DirectoryTools 报
`Couldn't posix_spawn: error 45`，主目录为空。此时 UID、属主、可写检查仍会通过。
选择 UID 503 并正常提交登录输入，约 90 秒后仍无 gui/503。未确认输入是否完整。

第二次在同一台测试机上用上一轮的临时写入层副本启动，重新收集 launchd 日志。
复制时一个 ColorSync 缓存没有读权限，DumpPanic 下一个目录的扩展属性未复制。
加入 `chdir` 和 `fchdir` 文件操作后，未指定主目录的 UID 504 由系统自动建出
Desktop、Library、Documents、Downloads 等目录。来宾内检查账户、属主和模板目录均通过。
本轮完整启动早于调试构建的栈空间修正。最终构建另跑了原生与 Shadow 目录检查，
以及 Mach、mach-platform、共享内存和 IOKit。未跑所有平台或旧快照恢复。

用户创建的后续步骤仍受 Spotlight 影响。sysadminctl 在
`-[ADMUser createHomeDirectoryWithParameters:]` 等待 writeconfig。后者在
`_MDUserListChange → _MDAccessCopyClientPort` 同步等待，采样超过 160 秒。
`launchctl print system/com.apple.metadata.mds` 显示 runs=43、上次退出码 1。
仅在这台临时来宾内用 launchctl 暂时移出 mds，等待随即解除，sysadminctl 返回 0。
约 8 秒后重新加载原 plist，mds 再次以 1 退出。没有把该干预加入运行时或自动化检查。
后续要确认 mds 退出 1 的原因，并用全新写入层无干预复测。

第二轮约 12 分钟显示用户列表。UID 504 的登录界面及账户检查通过，观察 30 秒。
使用临时账户正常提交图形登录后，authorizationhost 启动。约 50 秒后桌面检查仍报告
`gui/504` 不存在。此时 loginwindow 的一个线程同步等待 authd，authd 内一个线程在等
信号量。两次截图和等待栈都不足以判定认证是否成功。未观察到目录服务、登录窗口或
WindowServer 崩溃。另用普通文本检查“其他”用户名字段，简体拼音下反复报告
`SCIM_Connection` 查找失败，切换到美式键盘后可输入。登录时密码框已经显示美式
键盘，没有证据说明输入法导致该次登录失败。

确认没有图形域后才以 504 单独启动 Finder。launchd 创建了 `user/504` 后台域，
仍无 `gui/504`。同一 Finder 的不同线程分别等在 `_MDAccessCopyClientPort` 和
`_LSCopyServerStore`。再次暂时移出 mds，前者消失而后者仍在，随后恢复 mds。
约 70 秒内未复现 Finder 崩溃，停机时返回 137。未验证登录后 Finder 或 Dock。
目前应先分别确认用户登录是否获准、用户图形域是否创建，然后再判定 Finder 启动。
`test_darwin_desktop.py` 的 14 个用例通过。主目录模板检查在同一来宾中拒绝了
上一轮留下的空目录，接受了完整的新主目录。

#### Spotlight 启动、用户请求与跨进程唤醒（2026-12-13，macOS 26.0.1）

本轮依次在三个完整系统里开启来宾 `/Support/mds` 的进程跟踪。

1. `ad3821022` 用空写入层启动，77 秒内 mds 以 1 退出 7 次。退出前的
   Mach 消息 200 返回 46。mds 请求的是容量 12 的 HOST_BASIC_INFO，
   随后读取 max_mem。原生探针成功，旧 Shadow 返回 46。
2. 补齐 host_info 后另用空写入层启动，mds 保持 PID 59。来宾 sysadminctl
   自行返回 0，UID 502 的目录记录、主目录和模板检查通过。没有移出或重启服务。
   lsd 主线程的 95 个样本中，63 个含 FileIDTree，8 个含日志流转发。
   来宾启动约 150 秒后发起的 Finder 路径检查耗时约 368 秒，根卷及 6 个辅助卷
   全部通过。约 12 分钟时显示登录界面。首次登录检查通过 30 秒观察。
   提交登录后 authorizationhost 启动，但没有 gui/502。随后第二个临时账户
   也正常建好，选择“其他”并切为美式键盘，界面上的用户名和输入长度都符合预期。
   提交后同样回到输入框，未出现 gui/503。opendirectoryd 保持 PID 74。
3. 第二次启动约 13 分钟时，mds 因 BRK 退出 133。来宾新用户重复执行下列只读查询，
   同一指令再次停止。mdfind 本身仍返回 0。两次停止前 `__settid` 都返回 -38。
   第三次启动使用第二次停机后的写入层副本，重新收集 launchd 日志。ColorSync
   的一个缓存文件无读权限，DumpPanic 的一个目录的扩展属性未复制。加入线程身份后，
   PID 113 的 mds 成功为 UID 503、502、503、501 依次切换并恢复身份。
   来宾新建的 UID 504 也通过目录、属主、可写、模板检查与同一查询。

```sh
"$vm" exec-darwin "$control" --user 503:20 /usr/bin/mdfind -onlyin /Users/vmwindow 'kMDItemFSName == "vmia-test-absent"'
"$vm" exec-darwin "$control" /bin/launchctl print system/com.apple.metadata.mds
```

`darwin_desktop.py --account` 已加上用户查询、mds 启动次数、PID 与历史异常退出检查。
原有的 Finder 与 Dock 检查仍要求 gui/UID。键盘报告发送失败现在会使 CLI 报错，
但队列接收的报告不保证窗口已处理。没有证据证明初次登录失败是丢键导致的。

独立 Shadow 跨进程测试还有一次 PID 不一致。临时计时构建里，父进程的进程号为
50735，唤醒槽仍属于 PID 1。该轮入队中位数约 0.12 微秒，重新获取 ABI 锁约
0.12 至 0.17 微秒。从发布消息到等待返回，中继路径约 17.54 微秒，直接等待约
4.17 微秒。计时包含调度和并发开销，各项不能直接相加。修复启动重绑定后，
无插桩的独立 Mach 跨进程往返从 47.35 降至 21.95 微秒。完整系统的首进程
不经历该 PID 变更。交替测试方法见 `refactor/06-hosts.md`。

第三次启动使用 `648c76f08` 的运行时代码。09:40:47 用户界面可用，
WindowServer 577、opendirectoryd 127、loginwindow 351、SecurityAgent 2794
和 mds 113 的 30 秒登录检查通过。选择 UID 504 的 Session Test，使用美式键盘，
确认密码框掩码数量与这次临时输入长度一致后，于 09:42:02 提交一次正常登录。
来宾 `log show` 无法打开本地日志库。另用来宾 `log stream` 做限时观察，只保留
诊断关键字和状态码。09:42:04 opendirectoryd 报告 Authentication failure，
09:42:06 authorizationhost 报告 PAM 错误 9（PAM_AUTH_ERR），SecurityAgent 报告
-14090（eDSAuthFailed）。这些状态不能进一步区分输入、建用户时的数据写入或
认证服务内部的错误。没有修改认证策略。登录之前后台的 user/504 已存在，
提交后仍不能查询 gui/504。桌面检查现会分别检查两个域，避免混淆 Finder 缺失
和未建立图形会话。此次没有观察到登录后的 Finder 或 Dock。

09:42:29 才以 UID 504 独立启动 Finder，约 09:43:47 走过
`_LSCopyServerStore` 的等待。在同一来宾、同一 UID 下另跑 DesktopServices
路径探针，根卷和 6 个辅助卷全部通过。FinderSync 反复报告 FileProvider 连接
错误 4099，停机前已超过 2900 条。约 130 秒内未复现 Finder 崩溃，
09:44:39 主动停机，Finder 返回 137，监督进程退出 0。停机前 mds、
opendirectoryd 和 WindowServer 仍各只启动过一次。其他进程有独立异常，
包括 universalaccessd 退出 133，尚未建立与登录失败的因果关系。

本轮通过 macOS 构建、host_info 和线程身份探针、Mach、mach-platform、
共享内存、IOKit、跨进程 IPC 与通道唤醒、键盘鼠标队列以及 17 项桌面判定测试。
未跑完整检查 I、Linux 全套、快照或其他平台。后续应在同一次临时用户创建
和登录期间，分别检查账户设置操作的返回状态和登录服务的失败阶段。
仍需成功建立 gui/UID，观察 Finder 与 Dock 的服务 PID，并通过 open 打开用户目录。

#### 账户创建阶段与批量目录属性（2026-12-13，macOS 26.0.1）

在上次停机写入层的不同副本上启动，分别隔离本地目录库并重新收集 launchd 日志。
复制时一个 ColorSync 缓存文件不可读，DumpPanic/Keys 的扩展属性未复制。
下面的创建操作只针对临时来宾中的新标准账户，未修改登录策略或宿主账户。

1. `43611a0ae` 上，sysadminctl 在 `_LSCopyServerStore` 等待后创建了 UID 505
   的目录记录和主目录，退出 0。但 10:19:34 和 10:19:36 两次出现
   `Failed creating new AKS verifier` 和 `Failed creating first unlock record`。
   随后 opendirectoryd 报告无法添加或更新 SEP 凭据，设置操作返回 5103。
   10:19:42 新账户通过本地 OpenDirectory 接口验证自己时得到 5100。
   此时尚未使用键盘或登录窗口，未再尝试图形登录。没有复现 NULL 数组崩溃。
2. 实验构建只改了 `kern.hv_vmm_present`，两种查询方式都从 0 变为 1。
   10:26:31 起仍出现 `aks connection failed`，创建 AKS 验证记录返回
   `0xe00002bc`（SDK 的通用 `kIOReturnError`）。来宾 IOKit 能匹配
   IOPlatformExpertDevice 和 IOMedia，未匹配到 AppleKeyStore 或 AppleSEPManager。
   opendirectoryd 仍为 PID 136，runs=1。DesktopServices 路径检查通过根卷
   与 6 个辅助卷，346 秒观察期间未取得帧。未保留虚拟机标志实验。
3. 在系统 lsd 的日志中曾观察到 `FileIDTreeGetVRefNumForDevice(0)` 返回 -36。
   对照原生确认批量枚举遗漏设备号和文件系统标识，返回掩码为 0x82000009，
   原生为 0x8200000f。ERANGE 后重试还会丢掉一批目录项。
   `cf5a250c4` 的 `--bulk-ids` 在原生、Shadow 只读根、合并根以及完整来宾的
   普通用户下均通过。启动 97 秒时已有黑帧。10:31:56 起一分钟内记录到 4203 条
   lsd 事件，无上述错误。FileIDTree 仍有跨进程等待，采样区间和系统负载有差异，
   不能据此推断整体启动提速。

在一次性来宾内仅创建一个用户时，先启动下面的观察器，在观察期内完成创建。
只消费来宾日志的进程名及静态格式，输出不含具体记录内容。若缺少创建或设置
请求，检查会明确报错。工具本身不会创建用户、读取凭据文件或执行登录。

```sh
python3 -B tests/elf-runtime/darwin_account_events.py "$vm" "$control" --seconds 600
```

最终构建在同一启动的另一个 60 秒窗口内记录了 3796 条 lsd 事件，同样未见上述卷号错误。
10:33:48 开始创建用户记录，10:33:59 sysadminctl 退出 0。UID 505、主目录属主、
模板和 Spotlight 查询均通过。新观察器在同一次创建期间明确报告
`opendirectoryd could not create the AKS verifier` 并返回 1。未在此账户提交图形登录。
UID 501 的 DesktopServices 路径检查耗时 258.47 秒，通过根卷和 6 个辅助卷。

10:34:52 另以临时 UID 505 直接运行 Finder 做进程回归。10:35:17 桌面检查只查到
`user/505`，查询 `gui/505/com.apple.Finder` 返回 125。
登录窗口等待 `_LSRegisterItemInfo` 期间，系统 lsd 同一工作线程的 14 个样本
中有 11 个涉及注册、4 个涉及 FileIDTree、7 个涉及日志。调用栈有重叠。
10:37:40 启动 SecurityAgent。10:38:28 的登录界面检查通过了 30 秒观察，
实际画面显示用户选择及密码框（1280×720）。WindowServer 718、opendirectoryd 137、
loginwindow 364、SecurityAgent 3741 和 mds 123 的 PID 保持稳定。
10:39:13 同 UID 的路径检查也通过根卷及全部 6 个辅助卷。独立 Finder 走过
`_LSCopyServerStore` 的等待，FinderSync 开始反复报告 FileProvider 连接错误
4099。10:39:25 查询图形域的 Finder 和 Dock 均返回 125。独立运行约 5 分钟，
未复现路径崩溃。10:39:55 主动停机，Finder 返回 137，监督进程退出 0。

后续需要核对来宾所需的 AppleKeyStore 服务及平台能力。现有观察只能确认连接
和验证记录创建失败，尚不能确认缺少哪项设备实现或服务依赖。未创建登录后的
图形会话，也未确认登录后 Finder 和 Dock 的行为。未改动认证结果或策略。

本轮运行 macOS 构建、卷属性和书签、IOKit 与存储、Mach、mach-platform、
共享内存、原生和 Shadow 的 IPC 一致性检查及 21 项桌面相关测试。
未跑完整检查 I、其他平台和快照测试。

## 2026-12-13 AppleKeyStore 与目录服务复测

在 macOS 26 上检查本机扩展的 Info.plist。AppleVPKeyStore 声明依赖
AppleVirtualPlatform 和 AppleVPCredentialManager，未直接依赖 AppleSEPManager。
物理和虚拟实现均以 AppleKeyStore 类挂在 IOResources 下，虚拟凭据管理器发布
AppleCredentialManager。因此单独缺少物理 SEP 不能判定虚拟来宾缺少哪些服务。

按检查 I 编译 `darwin_iokit_child.c`。先运行 `--registry` 核对基础属性匹配，
再运行 `--account-services` 检查服务和父节点。用 `exec-darwin` 在来宾内运行
同一二进制。本机两项通过。两轮来宾的基础匹配均通过，但两项账户服务都缺失，
第二项返回 1。当前 `boot-darwin /` 运行用户空间，虚拟 IOKit 服务表没有这些
提供者，也不加载上述内核扩展。后续需要能提供这些接口的虚拟平台和来宾独立的
密钥存储后端。只发布同名节点无法完成操作。

第一轮启动后，opendirectoryd 136 在 10:50:31 退出 133，重启为 616。
崩溃点在 `_dispatch_group_wake` 调用的 `_dispatch_event_loop_poke + 0x47c`。
最后的 `kevent_id` 返回 1，旧记录无法还原回执错误码。AppleCredentialManagerDaemon
与 keybagd 已运行。10:51:04 在来宾启动按需服务 applekeystored，仍报
`failed open connection` 和 `aks connection failed`。随后用 sysadminctl
创建一次性测试用户，UID 505 和主目录可见，但 10:54:45 起记录 AKS 验证数据
创建失败（0xe00002bc）和 SEP 凭据更新失败。创建进程随后等待 WriteConfigClient，
writeconfig 等待 `_MDUserListChange`，mds 在 `ODQueryCopyResults` 等待。
尝试在来宾重启 mds 超时。10:56:46 停机，创建进程此时才退出 137，未正常完成。

两轮使用同一已停机来宾的独立可写副本。复制时没有读权限访问一项 ColorSync 缓存，
DumpPanic/Keys 的扩展属性未复制。未使用宿主密钥服务，未改变认证策略。

第二轮加入工作队列错误回执诊断。检查 I 的分组执行与通知用例在本机和 Shadow
通过，Shadow 槽位复用和模拟失败回执测试通过。主动触发的测试陷阱记录到
`kevent_id(375) = 1` 对应 `EVFILT_USER` 删除错误 2，这不能推断第一轮崩溃的错误码。
11:01:34 查询确认 opendirectoryd、mds、WindowServer 仍是首次启动的进程。
macOS 构建、IOKit、存储、Mach、mach-platform、共享内存和 21 项桌面测试通过。
未跑完整检查 I、快照或其他平台。

第二轮完整启动使用 `2499df7f2` 加本轮 IOKit 和回执诊断。启动期间
loginwindow 的同步 XPC 请求等待系统 lsd。11:04:50 左右 lsd 主线程的
24 次采样中有 15 次涉及 FileIDTree。11:10:11 启动 SecurityAgent 4505。
11:14:15 登录界面通过 30 秒稳定性检查，实际画面为用户选择和密码框。
检查确认有 `user/504`，未找到 `gui/504`。单独查询 Finder 和 Dock 返回 125。

11:19:38 至 11:19:39 再创建一次临时来宾用户，两次记录到 AKS 验证数据
创建失败（0xe00002bc）及 SEP 凭据更新失败。11:19:44 sysadminctl 正常返回 0，
账户事件观察器返回 1。此时目录服务和 mds 均未重启。11:21:18 新用户的
目录记录、以 505:20 身份访问的主目录与模板、mdfind 及登录界面检查均通过。
来宾 stat 返回的所有者会随调用者变化，不能据此判断持久化的文件归属。
仍只有 `user/505`，没有确认图形会话。未提交登录，未验证登录后 Finder 启动。
11:22:14 主动停机，监督进程返回 0。

随后集成 main 至 `3c2bc8c5e` 的构建通过。运行了分组通知、槽位复用、回执诊断、
notify 跟踪、IOKit、注册表、存储、Mach、mach-platform、共享内存、
kevent64 与 getentropy 并发保护测试，以及 22 项桌面测试。没有在合并后的
二进制上重跑完整启动。只遇到 SEP 错误时的观察器行为用合成事件验证。

## 2026-12-13 AppleVPKeyStore 的提供者匹配

以 `65cbdf155` 重跑完整来宾。11:24:27 启动，11:32:35 启动 SecurityAgent，
11:33:39 通过 30 秒登录界面观察。画面显示用户选择与密码框。仅发现后台
`user/504`，未发现 `gui/504`，查询 Finder 返回 125。11:33:55 停机完成。

本机扩展的 IOKitPersonalities 与实际注册表说明了三层不同的条件。

1. AppleVirtualPlatform 的 AppleVirtualPlatformARMPE 要求 IOPlatformExpertDevice
   和名称 AppleVirtualPlatformARM。来宾 `ioreg -r -c IOPlatformExpertDevice -d 1 -l`
   返回 VMIA。以实际名称查询可命中，按上述虚拟平台名称查询未命中。
2. AppleVPKeyStore 需要 IOResources 的 IOKit 资源。AppleVPCredentialManager
   以 IOResources 为提供者。这两个提供者查询在来宾均可满足。提供者可见
   并不会让用户态运行时加载这些内核扩展。
3. 查看发布的服务及驱动标识。本机同名服务的实际驱动为 AppleSEPKeyStore 和
   AppleCredentialManager，本机不提供 AppleVPKeyStore 正例。来宾未发布
   AppleVirtualPlatformARMPE、AppleKeyStore 或 AppleCredentialManager。
   不应仅改设备名来宣告一个没有后端的能力。

按检查 I 编译 `darwin_iokit_child.c`。先跑 `--registry`，再用同一探针跑
`--account-services`。旧 Shadow 在三个正例上漏掉 IOParentMatch。修复后
额外发现 IOPropertyMatch 中的符号被 IOResourceMatch 引用时会漏匹配。
补齐引用解析后，原生、Shadow 及完整来宾均通过基础检查。完整来宾 11:34:52
确认凭据管理守护进程与 keybagd 均在运行，服务探针仍返回 1。11:38:27
磁盘可用空间降至约 13 GiB，监督进程主动结束该轮。账户创建返回 137，
未观察到完整设置请求，不能用于判定凭据是否已经建立。

在交叉编译结束后，11:39:53 用同一修复版二进制和基线停机后的独立副本重跑。
11:40:39 与 11:49:17 两次检查中基础注册表查询均通过，IOKit 资源存在，
平台名称不匹配，三个服务仍未发布。11:47:17 SecurityAgent 启动。
11:48:27 登录界面通过 30 秒观察，实测显示密码输入框。11:49:00 来宾
sysadminctl 创建临时用户并返回 0，505:20 身份的目录记录、主目录、模板、
mdfind 和第二轮登录界面检查通过。仅发现 `user/504` 和 `user/505`，
查询 `gui/505`、Finder 与 Dock 均返回 125。未提交登录，未验证登录后行为。

此轮账户事件观察不完整。来宾实时日志流退出 0，但没有捕获目录服务事件，
独立测试标记也没有收到。来宾 log show 无法打开本地日志库。不能据此判定
凭据设置成功，也不能把上次的 AKS 错误码归为本次结果。11:53:04 主动停机，
监督进程退出 0。副本复制时跳过不可读的 ColorSync 缓存，DumpPanic/Keys
未复制扩展属性。未改变平台身份、认证策略或宿主的密钥服务。

macOS 构建、原生及 Shadow 注册表、IOKit、存储、notify、Mach、mach-platform、
共享内存、工作队列及 22 项桌面测试通过。检查 A 使用 macOS 默认编译器时
找不到 Linux 头文件，改用 Zig 的 x86_64-linux-gnu 目标后通过。
未跑完整检查 I、快照、Windows 或发布上述 VP 驱动的 Apple 虚拟机。

## 2026-12-13 Linux 上运行 macOS 的项目对照

目标是找到 AppleVPKeyStore 在哪一层实现，以及怎样确认已经进入桌面。
本次只做源码、日志和探针对照，未重新启动来宾。详细来源和命令见
[凭据设计第 16 节](refactor/15-credentials.md#16-linux-macos-guests-as-a-reference-for-the-vp-services)。

| 参照项目 | 可借鉴的开发方式 | 对 VMIA 的意义 |
| --- | --- | --- |
| [OSX-KVM](https://github.com/kholia/OSX-KVM/blob/master/OpenCore-Boot.sh) | 在 x86-64 上拆分固件、引导盘和系统盘 | 可借鉴可复现的启动配置，不能据此推断 ARM64 的 VP 服务 |
| [Asahi Linux KVM 实验](https://github.com/steelbrain/experiment-macOS-arm64-on-asahi-linux-arm64) | 固定 QEMU、固件和 GPU 版本，使用已安装系统的磁盘副本 | 最接近 Apple Silicon 完整系统的参照。项目报告显示 Finder 和 Dock，未证明从空账户开始创建用户 |
| [aquarat 的 CI 来宾](https://github.com/aquarat/apple-macos-arm64-vm-guest) | 只读基线，每次任务使用独立副本，按启动、图形、应用分别验收 | 保留每次启动的服务 PID、画面和日志。其[性能记录](https://github.com/aquarat/apple-macos-arm64-vm-guest/blob/master/docs/PERFORMANCE.md)定位过 virtio 队列重叠，不能直接归因为本项目的 Mach 等待 |
| [Darling](https://github.com/darlinghq/darlingserver) | 用户态服务端复用部分 XNU，分开处理通知与事件读取 | 适合对照 Mach 唤醒和事件消费，未找到可直接接入的 VP 凭据实现 |

[独立的早期 QEMU 启动记录](https://gist.github.com/zhuowei/6cd8b5cab15b5274cfc02186ac615095)
中能看到 AppleVPCredentialManager 与 AppleVPKeyStore 分别注册 AppleCredentialManager
和 AppleKeyStore。对其中相关行运行 `darwin_vp_report.py boot` 返回 0，仅确认驱动与
类注册阶段。此次重新跑本机 `--account-services` 返回 0，VP 专项对照返回 1，
因为本机走物理驱动。重新跑 Shadow，并复核上轮完整系统的两次记录，VP 专项
均返回 1。IOResources 的 IOKit 匹配通过，平台及两个账户服务缺失。

下一次有完整 ARM64 参考来宾时，优先取得同版本、同一次启动的串口记录和
`--account-services` 输出，核实驱动名、父节点和属性。分别记录账户操作、GUI 域、
Finder 与 Dock 的 PID 和画面。VMIA 当前在 `darwin_io_registry` 这一层就缺少
相应实例，`darwin_iokit_open` 也没有对应的服务实现。更改平台名称无法补齐
服务行为。若保留用户态路线，应先定义独立于宿主、按实例隔离且可持久化的
后端边界，再发布相应能力。未修改任何凭据、登录策略和运行时设备。

## 2026-12-13 虚拟平台 UUID、硬件型号和 locationd 重启

`gethostuuid` 与 IOKit 原来使用不同常量。现在单项、整表、属性匹配和系统调用
共用实例 UUID。完整系统在可写层根目录的扩展属性保存随机平台 UUID。保留
扩展属性复制可写层会沿用身份。启动会话 UUID 每次冷启动更新。损坏的属性
不会被自动覆盖。不支持扩展属性的可写层会配置失败。详见
[凭据设计第 17 节](refactor/15-credentials.md#17-darwin-platform-identity-and-boot-sessions)。

另一处问题来自硬件型号查询。重启循环中反复出现同一组记录，最后一次
`sysctl` 返回 ENOENT，崩溃在 `CFRelease`。调用方对 `HWModelStr` 的回答执行
释放。最小探针确认原生 macOS 26 上该字符串等于 `hw.target`，Shadow 与完整
来宾得到空值。补上数值 MIB 和名字查询，共用 IOKit 的 VMIA 型号。

实测使用只读系统根目录和测试可写层，沿用 `--unsandboxed`。两次复制基线
都遇到 ColorSync 缓存权限和 DumpPanic/Keys 扩展属性的告警。计时从启动
supervisor 到 launchd 记录 SecurityAgent 启动。首张登录画面按周期截图人工
确认。宿主负载和缓存不同，时间仅为启动观察，不能推算整体加速比。

| 完整系统运行 | 头 120 秒 locationd 退出 133 | SecurityAgent | 登录界面 |
| --- | --- | --- | --- |
| 仅统一 UUID，重启同一来宾 | 30 | 约 402 秒 | 约 452 秒截图可见 |
| 增加 hw.target，沿用上轮可写层 | 0 | 约 45 秒 | 约 64 秒截图可见 |
| 增加 hw.target，从初始基线另复制 | 0 | 约 151 秒停止时未启动 | 第 129 秒仍是黑屏 |

最后一次测试中，loginwindow 主线程等文件缓存锁，另一线程在
`_LSCopyServerStore` 同步等 XPC。系统 lsd 主线程 12 次采样中 7 次含
FileIDTree，2 次没有可用回溯。不要把登录耗时波动都归因于 locationd。
约第 145 秒 locationd 在 `_xpc_connection_release_message.cold.4` 崩溃一次并重启。
此前的 `mach_msg2_trap` 返回 46，选项为 `0x500040011`。应单独定位哪条发送路径
返回 KERN_NOT_SUPPORTED。未复现先前的型号查询崩溃。

两轮显示登录界面的测试均通过 30 秒登录检查。vmtestui 的记录和主目录可用，
只有 user/504，没有 gui/504。未提交密码，未观察到 Finder 或 Dock 启动。
AppleCredentialManagerDaemon、keybagd 和 opendirectoryd 处于运行状态，
IOResources 匹配正常，但仍缺 AppleVirtualPlatformARMPE、AppleCredentialManager
和 AppleKeyStore 的服务实例。未验证登录后 Finder 的稳定性。

通过 macOS 构建、原生和 Shadow 探针、可写层生命周期、完整系统存储检查、
IOKit、Mach、mach-platform、notify、shm、27 个桌面诊断用例、布局检查和
检查 A 的 Linux 交叉编译。未跑完整检查 I、快照和 Linux 实机测试。

## 2026-12-13 Mach 消息目标失效与 VP 客户端采样

原生对照复现了上次 locationd 崩溃前的发送形状。对已释放的名字、
MACH_PORT_NULL 和 MACH_PORT_DEAD，普通发送与单向向量发送均应返回
`MACH_SEND_INVALID_DEST`。旧版在同步 RPC 参数检查处返回 46。修复后先查动态
端口和固定系统端口，活端口仍可收到两条消息。另补齐 host_info 的
HOST_SCHED_INFO、HOST_PREFERRED_USER_ARCH 和短缓冲区对照。

按[凭据设计第 18 节](refactor/15-credentials.md#18-mach-send-failures-and-vp-consumer-lookups)
区分检查报告中的缺失目标、未支持的单向发送、未支持的同步调用和 IOKit 类匹配。
`darwin_vp_report.py clients` 接受同一次采样的三份进程报告，检查真实消费者。
临时启动来宾的按需服务 applekeystored 后，它和 keybagd 都查询不到 AppleKeyStore。
AppleCredentialManagerDaemon 查不到 AppleCredentialManager。基础 IOResources
匹配通过，AppleVirtualPlatformARMPE 仍然缺失。服务进程在运行无法证明驱动已发布。
未接入宿主密钥服务，未修改认证策略，未提交密码。

两轮均使用原来的只读系统和隔离可写层，沿用 `--unsandboxed`。复制时 ColorSync
缓存与 DumpPanic/Keys 的扩展属性有权限告警。首轮含端口修复，约第 159 秒
locationd 已记录目标 0、消息 0x30000000、选项 0x500040011 的发送失败，返回路径
为目标无效。旧报告只保存前两个系统调用参数，无法追溯证明上次的目标名称。
观察 451 秒，locationd 与 opendirectoryd 都只启动一次。第 419 秒可见密码框，
登录检查通过，只有 user/504，未找到 gui/504。Finder 与 Dock 未启动。

加入 host_info 两个选择器后的最终构建通过完整来宾内的发送、host_info 和
注册表测试。第二轮第 38 秒的采样未见 `HOST_INFO_UNSUPPORTED`。仍有 102 份
报告记录到 TASK_DEBUG_CONTROL_PORT（which 10）未支持，另外可见
host_request_notification、host_statistics 和 host_statistics64 返回 46。
没有证据表明这些同步调用导致前述单向发送崩溃。第二轮已拉起 SecurityAgent，
但约第 96 秒磁盘剩余不足 10 GiB，监控器停机，未完成登录稳定性复测。

第三轮复用测试可写层，磁盘停机阈值设为 9 GiB。约第 53 秒启动 SecurityAgent，
第 96 秒截图可见 Desktop Test 密码框，30 秒登录检查通过。173 秒观察期间
locationd、opendirectoryd 均只启动一次，桌面检查仍只有 user/504。手动启动
applekeystored 后，三个进程的客户端检查和服务端检查都表明缺少上述服务。
约第 154 秒的检查未见单向发送返回 46，仍见同步调用 3410（任务端口 10）、
217（主机通知）、216 和 219（主机统计）。未验证登录后 Finder 的行为。

通过 macOS 构建、原生与 Shadow 发送和 host_info 对照、诊断报告、IOKit、
notify、Mach、mach-platform、共享内存、28 个桌面和 VP 诊断用例、布局检查、
检查 A 的 Linux 交叉编译。未运行完整检查 I、快照或 Linux 实机测试。

## 2026-12-13 VP 持久化、主机统计和日历通知

从 5a56c71bb 继续，测试期间 main 前进到 0827e1414，已快进同步。
三轮完整启动用 macOS arm64，系统根只读，沿用隔离的 vmtestui 可写层和
`--unsandboxed`。初次克隆有 ColorSync 缓存读取和 DumpPanic/Keys 扩展属性
权限告警。三轮均未输入密码。未为来宾安装宿主认证或内核扩展服务。

VP 存储在 supervisor 初始化，复用可写层的虚拟平台 UUID。两个独立属性分别供
KeyStore 和 CredentialManager 保存由服务封装的数据。版本号防止协作写入者
相互覆盖，不能防止复制、篡改和回滚。现有启动流程只校验格式和归属，
读写接口仅由合成数据测试调用。尚需实现 Apple 用户客户端协议与服务发布。
三轮服务发现都缺少 AppleVirtualPlatformARMPE、AppleKeyStore 和
AppleCredentialManager。第三轮核对本轮进程报告，applekeystored、keybagd
查找 AppleKeyStore 失败，AppleCredentialManagerDaemon 查找 AppleCredentialManager
失败。不能靠创建同名节点或返回成功来验证账户功能。

任务特殊端口 10 现在支持同一来宾内的读写、替换和清空。主机统计 216、219
按白名单读取聚合计数。217 订阅日历变化或设置，转发一次后由来宾重新注册。
拒绝重复订阅的返回码为 20，拒绝未知类型的返回码为 4，收到的 send-once
通知及其队列计数均以原生对照。测试未修改宿主时间。

第一轮加入端口和统计后，124 份检查报告中仍有 14 份报告 217 未支持。
约第 482 秒仍黑屏。第二轮加入 217 后，116 份报告未见上述四项未支持，
约第 225 秒仍黑屏。第三轮包含队列计数修正，来宾内 Mach 用例通过。
约第 66 秒取得 115 份报告，未见上述四项未支持。剩余的 425 是
`kext_request`，logd 和 UserEventAgent 各一份。三次取样时刻不同，
结果不能当作吞吐比较。约第 96 秒桌面检查仅有 user/504，没有 gui/504。

第三轮第 160 秒左右每隔约 1.2 秒采集 24 次线程栈。loginwindow 的等待线程
24 次都在 `_LSCopyServerStore`。系统 lsd 主线程 14 次位于
`FileIDTree_GetCurrentFModWatchEventID_rpc`，4 次在注册应用，1 次在 CFBundle，
5 次无有效回溯。消息 17020 的另一端为 coreservicesd（来宾 PID 299）。
第一、二轮也看到 loginwindow 同步等待系统 lsd。后续应针对该调用分别测量
入队到接收、接收后处理和回复唤醒的时间。不能由栈样本推断哪段耗时最长，
也没有证据表明凭据服务查找失败引起这段等待。

第 244 秒左右又生成 LaunchServices 的 SystemDataOnly 数据库。随后 loginwindow
转到 `_LSRegisterItemInfo`，对应的系统 lsd 线程 1515 在
`_LSDModifyClient registerItemInfo` 内同步等待 com.apple.lsd.registrationIO。
该队列的线程 1230 在另外 12 次采样中有 4 次进入同一 FileIDTree RPC，
4 次无有效回溯。同期 loginwindow 12 次均在等注册回复。第三轮第 322 秒
画面仍黑，第 334 秒因可用磁盘低于 9 GiB 自动停机，退出码 0。临近停机的
桌面复查与停机重叠，返回 125，不用它推断会话状态。三轮 launchd 日志的
locationd 和 opendirectoryd 各只有一次启动，均未见 SecurityAgent、Finder 或 Dock
启动。前一批曾显示登录界面，本批未复现，不能排除启动回归。

通过 macOS 构建、原生和 Shadow 的 Mach 对照、VP 记录和损坏启动用例、
模拟日历批次、IOKit、notify、Mach、mach-platform、shm、28 个桌面诊断用例和
布局检查。三轮 macOS 可执行文件基于 5a56c71bb。快进后重跑检查 A，
Linux 交叉编译通过。未跑完整检查 I、快照恢复、调整真实时钟或 Linux 实机。

停机后用 tests/perf/darwin_ipc.py 默认代理模式交错比较原生、旧构建和本轮
最终构建，单位为每次往返的中位微秒数。两组改善方向相反，不能据此声称提速。

| 场景 | 轮次 | 原生 | 旧构建 | 本轮 | 本轮更快 |
| --- | --- | --- | --- | --- | --- |
| Mach 跨进程 | 6 | 7.13 | 32.62 | 25.17 | 5/6 |
| Mach 跨进程 | 10 | 8.91 | 37.11 | 43.52 | 4/10 |
| Mach 跨线程 | 6 | 7.09 | 19.42 | 23.38 | 2/6 |
| Mach 跨线程 | 10 | 8.23 | 27.63 | 25.85 | 4/10 |

## 2026-12-13 FileIDTree 往返与工作队列内存访问

同步至 main 的 d49124117。2048 个端口下的跨进程 Mach 往返在 M1 Max、
macOS 26.0.1 的 12 轮交错测试中，旧版中位 31.45 微秒，新版 16.20 微秒，
11 轮新版更快。普通跨进程负载只赢 3/6 轮，不能推断全面改善。
FileIDTree 消息 17020 的 1876 个完整请求与回复匹配中，端到端中位
145.63 微秒，95 分位 8483.79 微秒。直接唤醒 1662 个样本的锁重入中位
0.292 微秒，95 分位 1.833 微秒。记录窗口丢失的样本不参与统计。

未加密的隔离测试层启动 540 秒后显示 Desktop Test 密码框，SecurityAgent
和 opendirectoryd 稳定。未输入密码，gui/504 尚未建立，Finder 与 Dock 未启动。
加密 VP 记录的独立测试层启动中，opendirectoryd 曾在 libdispatch 的
kevent 工作队列退出 133。两次抓到错误码 14 的工作队列回执。
修复为工作队列每次读写来宾地址时持有内存映射读锁，且在派发和等待前释放。
新增并发 mprotect 与工作队列用例，原生与 Shadow 均通过。同步至 d49124117 的修复版完整启动，前 96 秒 opendirectoryd 未退出。
loginwindow 在特性开关查询发生一次 SIGSEGV，重启后 SIGABRT，
当时没有图形帧。第三次 loginwindow 启动保持运行至第 752 秒，
opendirectoryd 始终 runs=1、PID 135，画面仍黑，未见 SecurityAgent、
Finder 或 Dock。等待图中 loginwindow 线程等系统 lsd，lsd 再等下游
Mach 回复，另两条 loginwindow 线程等 CoreServicesInternal 文件缓存锁。
登录前的 SIGSEGV 栈位于 libsystem_featureflags 的特性开关查询。
启动监控主动停机，退出码 0，未获得桌面。

VP 后端增加 VPS2 ChaCha20-Poly1305 加密记录，密钥从专用 FD 输入，
检查 I 覆盖错误密钥、篡改、槽位替换、版本拒绝和损坏启动。
这轮可写层复制有 ColorSync 缓存权限和 DumpPanic 扩展属性告警。
完整检查 I、快照恢复和登录后 Finder 仍需验证。

## 2026-12-13 固定映射与 VMA 索引对照

同一已知测试账户层的独立克隆上，cfe8138ad 的构建运行 213 秒，
lsd、loginwindow、opendirectoryd 均未退出。基于 d49124117 的实验版
关闭 VMA 二分索引后，同样运行 213 秒，无上述服务退出，第 193 秒已出现
少量非黑像素。原索引版此前运行至 752 秒，启动初期 lsd、
loginwindow 多次崩溃，之后仍黑屏。实验版保留了 VMA 线性查找，
说明索引路径与崩溃相关，尚未确定具体映射竞争。
仅按 fixed_backing 回退的实验仍在启动初期出现 lsd 和其他进程
SIGSEGV。DarwinGuestSpace 统一关闭索引后，第 643 秒显示 Desktop Test 密码框，
opendirectoryd 未退出，SecurityAgent 已启动。监控第 651 秒主动停机，
未输入密码，Finder 与 Dock 仍待验证。其他宿主保留索引。
这个对照确认关闭索引能恢复登录界面，具体映射竞争仍需定位。

## 2026-12-13 登录凭据复查

在 753d4161e 上复用隔离账户可写层，登录窗口约第 96 秒可见，
SecurityAgent、opendirectoryd 与 WindowServer 持续运行，
`darwin_desktop.py login` 的 30 秒稳定性检查通过。
截图保存在本机 `/Users/skipzhang/.codex/vmia-dec13-mds/fileid/nine/login.png`。
测试后主动停机。

为验证登录链路，在隔离层新建 UID 506 的一次性账户 vmiatmp，
`sysadminctl -addUser` 返回 0，目录记录和主目录可读，
AuthenticationAuthority 为 ShadowHash。使用创建时的正确密码和错误密码
分别执行 `dscl . -authonly vmiatmp`，两者均返回 11，
目录服务错误为 eDSAuthMethodNotSupported。对原有 vmtestui 的密码重设
返回“Operation is not permitted without secure token unlock”。
IORegistry 诊断显示 AppleKeyStore、AppleCredentialManager、
AppleVirtualPlatformARMPE、AppleSEPManager 均不存在。VPS2 目前只是
宿主加密记录存储，尚无 Apple 凭据客户端连接它。正常密码登录未通过，
因此未建立 gui/504，也未启动 Finder 与 Dock。后续对照中，宿主
`dscl . -authonly` 对不存在的测试用户名返回 eDSAuthFailed，来宾的
新账户对正确和错误密码都返回 eDSAuthMethodNotSupported。macOS 26
AppleVPKeyStore 的 Info.plist 声明 AppleKeyStore 服务位于 IOResources，
依赖 AppleVirtualPlatform 和 AppleVPCredentialManager，后者发布
AppleCredentialManager。当前 VPS2 存储和这两个 IOKit 客户端尚未连通，
尚不能从错误码单独确定哪一段导致 ShadowHash 认证失败。

## 2026-12-13 功能标记共享内存与认证复查

在 `1036600a1` 的隔离账户层副本上冷启动，`opendirectoryd` 首次进程在
`libsystem_featureflags` 访问 `0x70102a1ba0` 后 SIGSEGV。只读探针发现
`com.apple.featureflags.shm` 长度为 32768，但开头是 VMIA 的
`translated ARM64 stopped` 诊断文字；同机原生对象以 `FEATFLAG` 开头。
旧版 worker 若缺少宿主标准流，会留下 0–2 号描述符空位，随后创建的
tmpfs 后备文件可占据该编号。`worker_spawn` 现在把缺失的宿主标准流
接到 `/dev/null`。定向回归旧版返回 2，新版返回 0。

修复版在同一原始账户层的另一独立副本上冷启动。功能标记共享内存
在启动和三次认证探针后均为 `FEATFLAG`，`opendirectoryd` 保持
`runs=1`，没有对应崩溃报告。新账户 `vmiatmp` 的正确与错误密码均返回
`eDSAuthMethodNotSupported`，不存在的账户返回 `eDSAuthFailed`。
服务探针仍显示 AppleKeyStore、AppleCredentialManager、
AppleVirtualPlatformARMPE 未发布。此结果确认标准流修复消除了本轮
共享内存污染，尚未打通 VP 凭据后端或密码登录。
启动约 6 分钟后 SecurityAgent 出现，随后画面显示 Desktop Test 密码框。
`darwin_desktop.py login` 的 30 秒稳定性检查通过，窗口服务、目录服务、
loginwindow 与 SecurityAgent 未重启。停机前 `gui/504` 和 `gui/506`
均不存在，Finder 与 Dock 没有启动；监督进程由 `stop-darwin` 正常结束。

`tests/elf-runtime/fixtures/darwin_worker_stdio.c` 是检查 I 的定向回归；
`darwin_featureflags_shm.c` 可在原生和完整来宾内读取表头与标准错误流
的文件身份。后者只在 macOS 26.0.1 实测，检查 I 仅编译它。

把同一改动应用到 `6835edf85` 的 main（含新 VMA 索引）后，另用原始
账户层副本冷启动。来宾功能标记表持续以 `FEATFLAG` 开头，正确和错误
密码仍返回 `eDSAuthMethodNotSupported`；`opendirectoryd` 和
loginwindow 没有退出。约第 5 分钟出现 Desktop Test 密码框，登录界面
30 秒稳定性检查通过。`gui/504`、`gui/506`、Finder 与 Dock 均未出现。
这验证了标准流修复与新索引一起可达登录界面，仍未验证密码登录。

## 下一步可选优化

1. **键鼠登录与进入完整桌面**：验证在 `vmia display` 中输入密码完成认证、`loginwindow` 拉起 `Finder` / `Dock` / `SystemUIServer` 及用户会话桌面。
2. **`systemstats` 空转优化**：排查 `libsysmon` 周期性采集循环中的 Mach MIG 调用，进一步降低后台待机 CPU。

## 本机复现

```sh
# 1. 编译（-Wall -Wextra -Werror）
sh runtime/tools/build_macos.sh /tmp/vmia-darwin-build-fast

# 2. 运行核心单测（Linux 宿主全量覆盖 FD 表 nosigpipe、channel 等）
sh tests/core/run.sh

# 3. 全新空 upper 启动完整桌面与显示窗口
rm -rf /tmp/vmia-ui5-fresh /tmp/vmia-ui-live.sock
mkdir -p /tmp/vmia-ui5-fresh /tmp/vmia-diag
find /tmp/vmia-diag -name 'crash-*.txt' -delete 2>/dev/null || true
/tmp/vmia-darwin-build-fast/vmia boot-darwin / \
  --upper /tmp/vmia-ui5-fresh --control /tmp/vmia-ui-live.sock --unsandboxed &
sleep 4 && /tmp/vmia-darwin-build-fast/vmia display /tmp/vmia-ui-live.sock
```

## 2026-12-15 Electron / Codex Desktop 宿主兼容性沉淀

在 SIP 开启下直接通过 `vmia run --root /:ro --upper ... --gui=host` 运行 Apple 原生 Electron/Chromium 桌面应用（`ChatGPT.app` / Codex Desktop）时，在 `core/` 与 `abi/` 中补齐了以下可移植内核建模（不透传宿主服务）：

1. **内置 `com.apple.cfprefsd.{daemon,agent}`**（`personality/darwin/cfprefsd.{h,c}`、`personality/darwin/xpc.{h,c}`）：在 `core/` 内解析并序列化 `@XPC` v5 读写/批处理字典，按客体 VFS `plist` 持久化用户与系统域配置，不再依赖宿主 `cfprefsd`；由 `test_darwin_compat.c` 与 `darwin_compat.sh` 覆盖。
2. **Darwin 沙箱 `system-attribute` 与签名查询**（`abi/darwin/sandbox.c`、`core/instance/process_table.c`）：补齐 `internal-build=3`、`developer-mode=6`、`platform-binary=7` 谓词求值与非平台签名元数据查询；由 `test_darwin_sandbox.c` 覆盖。
3. **`fileport_makeport` / `fileport_makefd` 内核文件支持**（`core/instance/instance.{h,c}`、`personality/darwin/syscall.c`）：打通 `OverlayDir`（`/`)、`pipe`、`eventfd/timerfd`、`tmpfs` 与路径可描述虚拟描述符的 `fileport` 装箱与解箱（修复 Chromium helper 启动因 `OverlayDir` 返回 `ENOTSUP` 触发的 `SIGSEGV`）；由 `darwin_compat.sh` 覆盖。
4. **ARM64 BSD 系统调用 `x1 == 0` 返回约定**（`personality/darwin/syscall.c`）：`kernel_darwin_syscall` 在派发非负 BSD syscall 前按 XNU `uu_rval[1]` 语义将 `second_result`（`x1`）清零，Mach trap（负号）与 TSD 仍保留 `x1`；修复 macOS 15+ `sendto` wrapper 因误判非零 `x1` 导致 Chromium NetworkService 所有出站流量报 `ERR_NETWORK_CHANGED (-21)` 的问题；由 `darwin_compat.sh` 内联 `svc #0x80` 用例覆盖。
5. **代码页 `vm_remap` 别名与 Mach 通知/右值语义**（`personality/darwin/syscall.c`、`abi/darwin/wire.h`）：
   - `darwin_fixed_remap` 允许单段不可写 `GUEST_READ | GUEST_EXEC` `__TEXT` 页以 `copy=0` + `VM_INHERIT_SHARE` 映射到 `vm_allocate` 目标页并保持 `r-x / r-x`，解决 `objc-js`（`libffi`）`"Failed to allocate FFI closure for block"`；
   - `darwin_port_request_notification` 替换/取消已有通知时返回一个独立 send-once 端口名作为 `previous`（匹配 XNU `prev != notify` 与后续 `mach_port_deallocate` 返回 `0`）；
   - `mach_port_deallocate` / `mach_port_mod_refs`（含 MIG `3206` 与 `task_name` 端口返回 `KERN_INVALID_TASK`）区分 `DARWIN_PORT_SET`、`DARWIN_TASK_SELF` 与无对应权能时返回 `KERN_INVALID_RIGHT (17)` 而非 `KERN_NOT_SUPPORTED (46)`；由 `darwin_compat.sh` 覆盖。
6. **`*_extended` 文件系统调用族**（`personality/darwin/syscall.c`）：补齐 `open_extended`（277）、`umask_extended`（278）、`chmod_extended`（282）、`fchmod_extended`（283）、`mkfifo_extended`（291）、`mkdir_extended`（292）及 `stat64_extended` / `lstat64_extended` / `fstat64_extended`（341/342/343，按 XNU 44 字节空 `kauth_filesec` 布局填充 `KAUTH_FILESEC_NOACL`）；修复 `fcopyfile`/`copyfile`/`ditto --noqtn` 报 `ENOSYS(78)` 的问题，使 Codex Desktop 启动同步 `Codex Computer Use.app` 及 Chromium 扩展复制不再因 `ENOSYS` 失败；由 `darwin_compat.sh` 覆盖。
7. **`getattrlistbulk`（461）完整文件与时间戳属性打包**（`personality/darwin/syscall.c`）：抽取并复用 `darwin_pack_cmn_times_owners`、`darwin_pack_cmn_access_fileid` 与 `darwin_pack_file_fields`，补充 `ATTR_CMN_{CRTIME,MODTIME,CHGTIME,ACCTIME,OWNERID,GRPID,ACCESSMASK,FLAGS}` 与 `ATTR_FILE_{LINKCOUNT,TOTALSIZE,ALLOCSIZE,IOBLOCKSIZE,DEVTYPE,DATALENGTH}`；修复 `fts_read`（非 `FTS_NOSTAT` 模式）遍历 `--upper` 或宿主目录时名字段为空串导致 `ls -la` / `rm -rf` / `codesign --verify --deep --strict` 失败的问题，并使 `Codex Computer Use.app` 在 guest `trustd` 下 `codesign --verify --deep --strict` 通过；由 `darwin_compat.sh` 覆盖。
8. **非平台签名身份验证与 `csops` / Keychain `100022` 修复**（`abi/darwin/codesign.{h,c}`、`personality/darwin/program.c`、`host/darwin/darwin_guest.c`、`core/instance/process_table.c`、`personality/darwin/syscall.c`）：
   - 对内存已加载的 Mach-O（不限是否位于 `MNT_RDONLY` 挂载）校验其 CodeDirectory 页哈希与 CDHash 以授予 `darwin_identity_verified`（仍保留 `darwin_signer_verified` 与 `darwin_platform_binary` 的 Apple Root CA 与只读宿主文件限制，不放宽库校验或沙箱/entitlements 边界）；
   - `kernel_ptable_darwin_signature` 为已验明身份的非平台进程在 `CS_OPS_STATUS` 中设置 `CS_VALID | CS_SIGNED`（无 TeamID 时含 `CS_ADHOC`）；
   - `darwin_csops` 对非平台进程的 `CS_OPS_ENTITLEMENTS_BLOB`（7）与 `CS_OPS_DER_ENTITLEMENTS_BLOB`（16）按原生 XNU 约定返回 8 字节 `{0, 0}` 空头而非 `-EINVAL`；修复 Chromium OSCrypt / `SecKeychainAddGenericPassword` / `SecItemAdd` 返回 `100022 (UNIX[Invalid argument])` 的问题；由 `darwin_compat.sh` 覆盖。
9. **IPv6 接口标志 `SIOCGIFAFLAG_IN6`**（`personality/darwin/syscall.c`）：在 `darwin_ioctl` 为 socket 描述符实现 `0xc1206949`（`_IOWR('i', 73, struct in6_ifreq)`），映射 `lo0`/`en0` 并匹配接口 IPv6 地址后返回 `ifru_flags6 = 0`；由 `darwin_compat.sh` 覆盖。
10. **内置 `com.apple.system.opendirectoryd.libinfo` 与 `com.apple.dock` 默认域**（`personality/darwin/libinfo.{h,c}`、`personality/darwin/cfprefsd.c`、`personality/darwin/syscall.c`）：
   - 在 `core/` 抽取通用内置 XPC 分发器 `darwin_builtin_xpc_rpc` 并服务 `getpwuid`/`getpwnam`/`getpwuuid`/`getgrgid`/`getgrnam`/`getgruuid`/`getgrouplist`（读取客体 VFS `/etc/{passwd,group}` 并按当前 `cred` + `state->home` 合成非 root 活跃用户，为系统守护进程响应打上 `euid=0, pid=1` root audit token 以满足 `XPC_PIPE_PRIVILEGED` 校验）；
   - `darwin_cfprefsd.c` 为缺失的 `com.apple.dock` 用户域提供标准空 `persistent-apps` 列表，消除 `NSUserDefaults persistentDomainForName:@"com.apple.dock"` 返回 `nil` 导致的 `dock_plist is not an NSDictionary`；由 `test_darwin_compat.c` 与 `darwin_compat.sh` 覆盖。
11. **内置 LaunchServices XPC 与 `--gui=host` 外链 HAL**（`personality/darwin/lsd.{h,c}`、`core/instance/instance.h`、`display/display_{hal.h,cocoa.m}`、`host/darwin/instance*.{h,c}`、`host/darwin/darwin_display.c`）：
   - 内置 `com.apple.lsd.{modifydb,open,mapdb}` 与 `com.apple.coreservices.quarantine-resolver`（`bplist17` `NSXPC` 与 `NSKeyedArchiver` `bplist00` 编解码），支持 `LSSetDefaultHandlerForURLScheme`（如 `app.setAsDefaultProtocolClient('codex')`）与 `NSWorkspace.openURL:`（同步/异步均放行 `http(s)` 及已注册 scheme，未知 scheme 返回 `kLSApplicationNotFoundErr (-10814)`）；
   - 当 `--gui=host` 挂载显示端时，`HostDisplayHal.open_url` 经控制通道轮询并通过 `display_cocoa.m` 在宿主默认浏览器打开 `http://` / `https://` 登录链接；`LSCopyDefaultHandlerForURLScheme` / `URLForApplicationToOpenURL` 因尚未合成 `_CSStore` 数据库仍返回空；由 `test_darwin_compat.c` 与 `darwin_compat.sh` 覆盖。

**本轮验证与未覆盖项**：macOS Apple Silicon 本机在最终改动后通过 `sh runtime/tools/check_layout.sh`、`moon run vmia:unit-core` 及 `sh tests/matrix/darwin_compat.sh`（覆盖 `libinfo`、`LSSetDefaultHandlerForURLScheme`、`NSWorkspace.openURL:`、`com.apple.dock`、`*_extended`、`ditto --noqtn`、`fts_read`、`SIOCGIFAFLAG_IN6` 与独立 `login.keychain-db` 下 `SecKeychainAddGenericPassword`/`SecItemAdd`）；`ChatGPT.app` 在 `--gui=host` 实测启动中 `registered deep link protocol`、Chromium `dock.mm` 报错清零并渲染主登录界面（仍依赖 guest 内 `trustd`/`securityd -i` 与 `SHELL=/bin/zsh`，且冷启动下 `shell-env` 偶发超过 5s 超时、OAuth 点击浏览器回调及 Linux/Windows 宿主全套尚未在本轮全部回归）。
