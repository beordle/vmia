# VMIA Darwin 实验交接与沉淀

实验分支是 `codex/darwin-abi-experiment`，当前基线已推进至 `fb2442d0`（已合入最新 `origin/main`）。验证环境是 Apple Silicon，使用 macOS 26.0.1（`25A362`）原版系统卷，以全新空 upper 目录冷启动原版 Apple 用户态。

目标是给 VMIA 一个 macOS rootfs 路径，由现有 ARM64 引擎和用户态内核启动原版 Apple 用户态。最终验收是在同一实例中由原版 WindowServer 驱动显示和输入，完整渲染登录界面 / 桌面，并支持 Linux 父进程 `fork` 后 `exec` 原版 AppKit Mach-O、真实鼠标键盘交互与 `wait` 退出状态回收。

## 内核与宿主边界

- VMIA core 管 Linux 和 Darwin ABI 共用的进程、线程、内存、VFS、FD 和跨进程对象。Mach 权利、消息通道、workqueue/workloop、事件投递和 guest 设备对象均在 `runtime/core/` 内实现，保持跨平台、不依赖宿主 POSIX 头文件。
- Darwin ABI 的布局转换放在 `runtime/abi/darwin` 和 `runtime/core/task/darwin_syscall.c` / `darwin_workqueue.c` / `darwin_surface.c`。
- rootfs 提供原版 dyld、libSystem、`launchd`、目录服务、`WindowServer`、`loginwindow`、`SecurityAgent` 和应用框架；启动器以系统卷为只读 lower，写入落在每次启动的临时 upper 目录。
- `boot-darwin` 创建的实例关闭宿主 WindowServer 桥，由 guest 内原版 `WindowServer` 经 `IOMobileFramebuffer` / `IOSurfaceRoot` 提交 scanout，宿主 `vmia display` 只负责呈现帧缓冲与回传键鼠事件。

## 已验证的端到端里程碑（`c1ca8823`）

在全新空 upper 目录冷启动原版 macOS 26（`25A362`）系统卷上，以下整条链路均已打通：

1. **引导与核心守护进程全量拉起（零崩溃）**：
   - `launchd` 作为 PID 1 完成 bootstrap（~11s），`Failed to create a job monitor` 报错彻底归零（`0` 次）。
   - `opendirectoryd` 在 6s 内可响应 `id -u _windowserver = 88`。
   - `runningboardd` 初始化从 180s+ 降至 **~15s（12× 提速）**。
   - `cfprefsd`、`configd`、`tccd`、`trustd`、`coreservicesd`、`lsd`、`appleeventsd`、`colorsyncd`、`hidd`、`authd`、`storagekitd` 全部零崩溃启动并正常服务 XPC/MIG 请求。
2. **完整 GUI 进程链全部到位**：
   - `WindowServer` 进入 60Hz 合成主循环，输出 `1280x720 stride=5120` 帧缓冲，首次启动已渲染光标（`nonblack=2/14400`）。
   - `loginwindow` 跑过 `configd`、`tccd`、`WindowServer`（`CA::Context`）、`OpenDirectory`、`appleeventsd`、`ViewBridgeAuxiliary`、`authd`，进入 `-[NSApplication run]` 主事件循环。
   - `SecurityAgent` 已由 `authd` 拉起，加载 `com.apple.LoginUIKit.LUI2PasswordViewController`、`AGXMetal` 与 `MTLCompilerService`，并进入 `-[NSApplication run]`。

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
| `2579c8f6` | Mach 无发送者通知 / Workqueue | 1) `channel.c` 维护 O(1) 无锁 `send_count`/`make_send_count`，在 `darwin_syscall.c` 实现 `MACH_NOTIFY_NO_SENDERS`（ID `70`）；2) `DarwinWorkqueue.events` 扩至 `8192`、`DARWIN_WORKQ_WORKLOOPS_MAX` 扩至 `1024`；3) 增加 `VMIA_DIAG_DIR` 门控的 `rpc-errors.log` 诊断日志 | 根治 `opendirectoryd` 在 `EV=2048` 撞 `BUG IN LIBDISPATCH: Unexpected error from kevent` 崩溃 |
| `d48a694f` | FD 表并发安全 | `files.c`（`descriptions_with` / `kernel_files_fork_prepare` / `kernel_files_after_fork`）与 `darwin_guest.c`（`prepare_fork_poll_descriptions`）改用 `guest_fd_acquire` + 可扩容数组 + `guest_file_release`，消除无锁遍历期间并发 `open`/`close` 导致的空指针解引用、越界写与 UAF | 根治多线程 `launchd` 在 `posix_spawn(244)` 期间触发 `kernel_files_fork_prepare + 100` 宿主 `SIGSEGV (fault_addr=0x18)` |

## 诊断与排查规范（沉淀工具链）

排查 Darwin 阻塞或崩溃时，禁止长时间盲等轮询，直接用以下标准工具在 10 秒内定位到具体 syscall / 指令：

1. **进程态与死锁快照**：
   ```sh
   VMIA_DIAG_DIR=/tmp/vmia-diag /tmp/vmia-darwin-build-fast/vmia inspect-darwin [COMM_OR_PID]
   /tmp/vmia-darwin-build-fast/vmia inspect-darwin --crashes
   ```
   每次报告包含全部线程阻塞时长、当前 syscall/Mach MSG ID、调用栈 `BT`、最近 32 条 syscall 飞行记录（`RING[-32..-1]`）、workloop `dq_state` 与队列标签。
2. **dyld 共享缓存符号化（1 秒定位 `pc_off`）**：
   宿主与 guest 共用同一份 `dyld_shared_cache_arm64e`（基址 `0x180000000`），直接 `lldb -b -o "target create /bin/ls" -o "image lookup -a $((0x180000000 + pc_off))"` 即可还原符号与反汇编。
3. **launchd 日志直读**：
   宿主直接查 `<upper>/private/var/log/com.apple.xpc.launchd/launchd.log`，无需进 guest。
4. **帧缓冲全像素验证**：
   用控制 socket 拉取 `darwin_instance_display_frame`，检查 `serial`、`width×height` 与全像素非黑计数，区分"未出帧 (`err=35`)"、"纯黑帧 (`alpha=255, RGB=0`)"与"已渲染 UI"。

## 当前剩余收尾项

核心守护进程（`launchd`、`configd`、`opendirectoryd`、`tccd`、`trustd`、`coreservicesd`、`lsd`、`loginwindow`、`ViewBridgeAuxiliary`、`authd`、`WindowServer`、`SecurityAgent`）均已实现零崩溃运行。当前收尾聚焦：

1. **登录界面像素呈现**：
   - 在合入最新 `origin/main` 与 `d48a694f`（`files.c` 并发修复）后，以全新空 upper 验证 `SecurityAgent`（`LUI2PasswordViewController` + `RenderBox` + `AGXMetal`）向原版零崩溃 `WindowServer` 提交的完整登录界面像素输出。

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
VMIA_DIAG_DIR=/tmp/vmia-diag /tmp/vmia-darwin-build-fast/vmia boot-darwin / \
  --upper /tmp/vmia-ui5-fresh --control /tmp/vmia-ui-live.sock --unsandboxed &
sleep 4 && /tmp/vmia-darwin-build-fast/vmia display /tmp/vmia-ui-live.sock
```
