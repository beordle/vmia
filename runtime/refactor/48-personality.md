# 内核 personality：Darwin 作为可拆下的一层

状态：第 4 节的第 1 步做了一半（3.9 的检查 1），其余是设计，`KernelPersonality` 还不在代码里。所有数字和行号对应提交 `0482bc03`。尺寸是在 Linux x86-64 上用宿主 `cc`
编译 `core/task/task.h`、`core/instance/process_table.h`、`core/instance/instance.h` 后 `sizeof`
量出来的（`-Ihost/posix`，`KernelMutex` 是 `pthread_mutex_t`）；aarch64 和 macOS 上的尺寸没有量。
本文说的 "Darwin" 都指 **guest** 的 Darwin（Mach-O 程序、Mach、XNU 的 BSD 层）；宿主 macOS 写作
"macOS 宿主" 或 `host/darwin/`。`core/` 里有一些 "Darwin" 字样说的是宿主（例如
`core/net/host_net.h:100-110`、`core/net/socket.c:451,847,2683` 的注释），不属于本文要搬的东西。

## 0. 结论

- core 是 Linux 语义的内核，Linux 是 core 上的**主 personality**，不改写成中立内核。这与 FreeBSD
  的做法相同：`struct proc` 有 `p_sysent`（一张 `sysentvec`：系统调用表、信号帧 `sv_sendsig`、
  exec 后修正 `sv_fixup`、`sv_onexec`、`sv_onexit`）和 `p_emuldata`（模拟层自己的每进程数据）。
- 每个进程有一张 `KernelPersonality` 表和一个指向 personality 私有状态的指针。Darwin 是这样一张表
  加它的私有状态，链接与否由构建目标决定。
- 一个实例只有一种 personality；跨 personality 的 exec 拒绝，不做 Linux 与 Darwin 之间的互通。
- Darwin 的快照在第一次发布前不做，但现在就留好钩子、按 personality 分节、私有状态只存 core 对象的号。
- 有一个不链接 Darwin 的构建目标，Linux worker 在其中构建并运行。按 `sources.txt` 看，Linux
  worker **今天已经不链接** Darwin 的单元（第 2.9 节）；缺的是"core 编译时也不认识 Darwin"。

## 1. 已定的决定

仓库所有者已经决定下面各条，本文只写怎么做。

1. **共享 core 层**：任务和线程、内存、描述符和文件系统、等待和唤醒、调度、进程表骨架、快照框架。
2. **每进程一张 `KernelPersonality` 表**，管：系统调用入口和 errno 翻译；信号帧和投递；exec 映像识别
   和 personality 选择；fork、exec、exit 的钩子；它自己状态的快照保存和恢复；procfs 视图。
3. **Linux 留在今天的 core 上做主 personality**（FreeBSD `sysentvec` / `p_emuldata` 的路子），不重写。
4. **一个实例一种 personality**。没有 Linux↔Darwin 互通：不跨 personality 发信号，不做 pid 与
   task port 的桥。exec 另一种 personality 的映像被拒绝，错误清楚。
5. **Darwin 快照第一次发布前不做**，但架构要允许以后做：
   - personality 的快照钩子现在就留，Darwin 的钩子拒绝并给出原因；
   - 快照按 personality 分节，每节有名字和版本；
   - personality 私有状态不含宿主句柄、指针、线程，只含 core 对象的号（channel、描述符、内存区）；
   - Mach 端口建在 core 的 channel 上（`core/instance/channel.c`）；
   - `runtime/tools/check_layout.sh` 加一条规则：personality 状态里不许有宿主类型，core 不许包含
     Darwin 头文件；现有违例记数，只减不增。
6. **一个不链接 Darwin personality 的构建目标**，Linux worker 在其中构建并运行。

## 2. 现状：Darwin 怎样接在 core 上

### 2.1 规模

| 文件 | 行数 |
| --- | --- |
| `personality/darwin/syscall.c` | 15,408 |
| `personality/darwin/workqueue.c` | 1,577 |
| `personality/darwin/devices.c` | 1,325 |
| `personality/darwin/surface.c` | 524 |
| `personality/darwin/program.c` | 61 |
| `core/task/darwin_*.h`（5 个） | 734 |
| `abi/darwin/*`（14 个） | 4,611 |
| 合计 | 24,240 |

另有宿主一侧：`host/darwin/fixed_native.c` 4,007 行（Darwin 的系统调用入口在这里，见 2.3），
`host/darwin/darwin_guest.c` 2,802 行，`host/darwin/guest_primitives.c` 921 行（`DarwinHost` 表的实现）。

`kernel_darwin_syscall`（`darwin_syscall.c:13649`）一个函数 1,220 行；按 grep 数，它的 switch 里有约
331 个不同的 case 标号，其中 43 个是负号（Mach trap）。数法含内层 switch，只作量级参考。

按函数名粗分 `darwin_syscall.c` 的 343 个函数（14,116 行在函数体内；分类是按名字的正则，有误差）：

| 子系统（按名字） | 函数 | 行 |
| --- | --- | --- |
| Mach 端口、消息、channel、bootstrap、服务 | 107 | 4,485 |
| IOKit、IOSurface、GPU、HID、共享事件 | 41 | 1,838 |
| 文件、socket、sysctl 等 BSD 调用 | 39 | 1,731 |
| 进程、spawn、task、线程、凭据、audit | 30 | 1,067 |
| VM、共享缓存、映射 | 23 | 782 |
| kevent、kqueue、workloop | 9 | 466 |
| 沙箱、签名、容器 | 15 | 429 |
| 快照 | 3 | 385 |
| psynch、ulock | 13 | 371 |
| 未归类（含分派函数本身） | 63 | 2,562 |

### 2.2 进程和线程对象

- `core/task/task.h:15` 包含 `personality/darwin/syscall.h`，后者又包含 `abi/darwin/` 的 5 个头
  （`bootstrap.h`、`cache.h`、`iokit.h`、`wire.h`、`sandbox.h`）和 `core/gpu/gpu.h`。`task.h` 被
  102 个文件直接包含（其中 70 个在 `core/`），所以它们都编译进了 Darwin 的类型。
- `KernelProcess`（`task.h:52-59`）嵌着 `DarwinAbiState darwin`、`DarwinAuditInfo darwin_audit`、
  `uint32_t darwin_task_qos[2]`。`sizeof(KernelProcess)` = 1,619,952 字节，其中
  `DarwinAbiState` 1,603,440（99.0%），而 `DarwinWorkqueue` 一项就 1,356,000。`task.h:53-56` 的注释
  已经因此规定 `KernelProcess` 不能作为值构造（会压垮 1 MiB 的分派栈），22-single-process.md
  也提到这件事。Linux 进程从不初始化这部分。
- `KernelTask`（`task.h:220`）嵌着 `DarwinAbiThread darwin`：17,704 字节里占 2,176（含 32 项的
  系统调用记录环）。`task.h:240` 的 `suppress_sigpipe` 和 `core/fd/fd_table.c:26` 的 `nosigpipe` 是
  Darwin 的 `SO_NOSIGPIPE`/`F_SETNOSIGPIPE`，挂在 core 的打开文件描述上。
- `core/task/sys_cred.c:17` 在 core 的凭据读取里看 `task->darwin.has_thread_ids`
  （`pthread_setugid_np` 的线程级身份）。
- `KernelProgram`（`core/task/program.h:26-32`）有 7 个 Darwin 字段（`darwin_macho`、签名者、
  `DarwinExecutable` 等），`KernelExec`（`core/task/sys_exec.h:22`）有 `darwin_release_policy`。

`DarwinAbiState` 和它的成员类型里，按 `darwin_syscall.h` 的声明行数，有 18 行是指针、宿主地址或宿主
锁，违反决定 5 的"只存号"：

| 结构 | 成员 |
| --- | --- |
| `DarwinAbiState` | `channels`、`poll_mach_buf`、`kevent_waiters`、`active_channel_ports`、`memory_instance`、`surfaces`、`gpu`（`KernelGpuContext`：`backend`、`backend_ctx`、`objects`、`trace` 四个指针）、`sandbox_references`、`host_remaps[].host_base`（宿主地址）、`port_pages[256]`、`abi_lock`（`KernelMutex`，即 `pthread_mutex_t`） |
| `DarwinPort` | `members`、`receiver`（`uintptr_t`，宿主服务的接收端）、`waiters`、`messages`/`last_message`、`receivers`/`senders` |
| `DarwinWorkqueue` | `idle` |
| `DarwinWorkqueueEvent` | `sync_waiter` |

`DarwinSurface`（`darwin_surface.c:11-22`）另有 `host_ref` 和两个函数指针。

### 2.3 系统调用入口和 errno

- Darwin 的入口不在 core，在宿主文件里：`host/darwin/fixed_native.c:2295` 的 `darwin_syscall`，在 `:2385-2392` 判断 `sigreturn`（184）
  后调 `kernel_darwin_syscall`；返回值的编码（进位标志、`darwin_abi_errno`、Mach trap 的
  `KERN_NOT_SUPPORTED`、`ERESTARTNOINTR` 时把 PC 退回 `svc #0x80`）在 `fixed_native.c:2590-2615`。
- 选哪一种入口看 `engine.darwin_image`：`fixed_native.c:689` 在装入映像时按 `image->darwin_macho` 设它，
  引擎经 `AArch64ShadowHost.darwin_syscalls`（`fixed_native.c:3467`，`engine/shadow/aarch64.h:60`）
  决定 `svc #0x80` 和 TLS 寄存器的翻译。
- Darwin 的 BSD 调用大多落到 Linux 的处理函数上：`kernel_darwin_linux_syscall`
  （`darwin_syscall.c:13480`）放开 Darwin 的 ABI 锁后调 `linux_aarch64_syscall`。`darwin_syscall.c`
  里有 49 处这样的调用，`darwin_workqueue.c` 和 `darwin_surface.c` 另有 4 处。也就是说，**Darwin 的
  BSD 层就是 core 的 Linux 语义**，这正是决定 3 的前提：core 不必中立，Darwin 是它上面的一层。
- 信号帧：`fixed_native.c:661-669` 的 `select_signal_abi` 复制一份 `guest_abi_aarch64`，换上
  `darwin_signal_frame`（`fixed_native.c:589`），挂到 `process->abi`。信号掩码和 wait 状态的编码在
  core（`kernel_darwin_signal_mask`、`kernel_darwin_wait_status`，`darwin_syscall.c:11294-11300`）。
- `DarwinHost`（`darwin_syscall.h:192-267`）是 Darwin 向宿主要的原语表，57 个函数指针，只有
  `host/darwin/guest_primitives.c:862` 填一份，`worker/darwin_aarch64.c:156` 交给 worker。

### 2.4 exec 和映像识别

- `kernel_program_prepare_darwin`（`personality/darwin/program.c:7-21`）：不是 Mach-O 的映像退回
  `kernel_program_prepare(files, GUEST_AARCH64, …)`，按 Linux AArch64 ELF 准备。
- `host/darwin/darwin_guest.c:783-796` 的 `prepare_program`：只要有 `DarwinHost`（arm64 worker 总有），
  首个程序和每次 exec 都走上面这条，所以**同一个实例里 ELF 和 Mach-O 可以互相 exec**。
- 首个程序是 Mach-O、又不是 `boot-darwin` 时，进程表改用宿主 pid（`darwin_guest.c:922-937`，
  07-instance.md "macOS initially assigns PID 1"）。
- 安装映像时（`fixed_native.c:686-703`）对每个进程都调 `kernel_darwin_reset`、
  `kernel_darwin_kevent_proc_reset`、`kernel_darwin_workqueue_proc_reset`，ELF 也不例外；
  `darwin_guest.c:1020` 对每个 macOS 进程调 `kernel_darwin_abi_init`。
- Linux 宿主上的 worker 里，machine 是 AArch64 的进程（AArch64 宿主上的全部，x86-64 宿主上经 `linux_cross_engine` 的）
  也走 `kernel_program_prepare_darwin`；x86-64 进程的 Mach-O 交给 `kernel_program_prepare`，得到 `-LINUX_ENOEXEC`
  （`program.h` 的约定），没有说明是 Mach-O（[06-hosts.md](06-hosts.md) 6.3.1）。

### 2.5 进程表

`core/instance/process_table.c` 4,084 行，"darwin" 出现 357 次；名字含 darwin 或 sandbox 的函数 54 个，
约 900 行（按函数体数）。`process_table.h` 1,125 行，出现 153 次。

| 位置 | Darwin 部分 | 占比 |
| --- | --- | --- |
| `KernelPidRecord`（`process_table.h:208-228`） | 428 字节（`darwin_login` 到 `darwin_thread_disk_policy`） | 1,048 字节的 41%；×4,096 个槽 = 1,753,088 字节 |
| `KernelPidTable`（`process_table.h:426-442`）的表级字段 | 136,464,752 字节 | 145,487,064 字节的 93.8% |
| 其中 `darwin_entitlements[KERNEL_PID_SLOTS]` | 135,004,160 字节 | 一项占整表 92.8% |

这些都在实例共享内存里（`KernelInstanceShared.processes`），Linux 实例也有。没碰过的页不占物理内存；
Windows 在启动时提交 `payloads` 之前的全部区域（`instance.h:398`），所以这部分计入提交量——
这一点没有在 Windows 上量过。`KERNEL_PID_TABLE_DARWIN_BOOT`、`_EXTERNAL_ROOT`、`_UNSANDBOXED`
（`process_table.h:464-466`）是进程表头的标志。

### 2.6 沙箱检查散在 core 的调用路径里

Darwin 的 Seatbelt 检查由 core 的 Linux 处理函数直接调用（`kernel_ptable_darwin_*`、
`kernel_cred_darwin_system_info` 和各文件的本地包装）。按名字 grep，在 `process_table.c`、
`darwin_*`、`snapshot/` 之外有 96 处，分布在 13 个文件：

| 文件 | 处 | 文件 | 处 |
| --- | --- | --- | --- |
| `core/fd/sys_file.c` | 52 | `core/fs/sys_mount.c` | 5 |
| `core/net/socket.c` | 12 | `core/syscall.c`（fork `:367`、`:1317`） | 2 |
| `core/fs/tmpfs.c`（Darwin 的 POSIX shm） | 10 | `core/sys_misc.c` | 2 |
| `core/fs/procfs.c` | 6 | `core/task/sys_cred.c` | 2 |
| `core/fd/files.c`、`core/fs/camera.c`、`core/fs/sysfs.c`、`core/net/netlink.c`、`core/task/sys_process.c`（kill `:513`） | 各 1 | | |

Linux 实例里它们都因 `darwin_sandbox_schema == 0` 或进程没有策略而放行，但每次都要进一趟进程表。
策略的解释器 `abi/darwin/sandbox.c`（1,284 行）在 `[abi]` 节里，每个目标都链接（`sources.txt:226`）。

core 包含 Darwin 头的地方共 10 处，都是现行规则允许的（`tools/layout_rules.txt` 里 `from core`、
`from core/fd`、`from core/instance`、`from core/task` 四行列着 `abi/darwin/*`）：
`core/task/task.h:15`、`core/snapshot/snapshot.c:8`（`darwin_syscall.h`）；`core/task/program.h:16`
（`macho.h`）；`core/net/socket.c:3`、`core/snapshot/snapshot_process_table.c:4`、`core/fs/procfs.c:6`、
`core/instance/process_table.c:6`、`core/fd/sys_file.c:27`、`core/sys_misc.c:5`、`core/syscall.c:2`
（`sandbox.h`）。`tools/layout_known.txt` 里没有一行与 Darwin 有关。

另有一处默认挂载：`core/fs/mount_plan.c:71-72` 给每个挂载计划（Linux 实例也是）加
`KERNEL_BUILTIN_DARWIN_SHM`，即 Darwin `shm_open` 的名字空间（`core/fs/builtin.c:91`）。

### 2.7 快照

Darwin 的快照**已经写了一部分**：

- 节号 `SNAPSHOT_DARWIN_PROCESS = 29`、`SNAPSHOT_DARWIN_CHANNELS = 30`、`SNAPSHOT_DARWIN_BACKINGS = 31`
  （`core/snapshot/snapshot.h:91-96`），恢复表里分别是第 5、2、1 版（`snapshot.c:3659-3661`）；区间种类
  `REGION_DARWIN_BACKING = 7`（`core/snapshot/format.h:16`）。
- `DarwinSnapshotOps`（`darwin_syscall.h:538-545`）：保存、恢复、dyld 缓存页的重定位。只有
  `host/darwin/darwin_guest.c:1122` 填，`KernelSnapshotSave.darwin`、`KernelSnapshotRestore.darwin`
  （`snapshot.h:394,479`）引用它；没有这张表的 worker 遇到 Darwin 状态返回 ENOTSUP
  （`snapshot.c:1919-1920`、`:3614`，11-snapshot.md "Darwin 可选快照能力"）。
- `snapshot.c` 里 "darwin" 出现 98 次，直接读 `process->darwin.*` 20 处（例如 `:1199-1201`、`:1917-1919`
  判断"这是不是 Darwin 进程"）。`KernelSnapshotCoord` 有 `darwin_backings[2048]`
  （`core/snapshot/session_coord.h:17,88`）。
- channel 的快照由 core 自己写（`core/instance/channel.c:1315`），节名却叫 `SNAPSHOT_DARWIN_CHANNELS`。
- **进程表节的版本把 Linux 和 Darwin 字段交织在一起**（`core/snapshot/snapshot_process_table.c:57-84,
  133-149`）：第 7 版同时加了 Linux 的 pid 名字空间字段和 Darwin 的 coalition、沙箱槽、UUID；第 9 版
  的 `oom_score_adj` 与 `darwin_build_platform` 同行。一个只用了 PID 名字空间的 Linux 实例写出的
  第 7 版里有全零的 Darwin 字节。

没有找到在 Mac 上验证 Darwin 快照的记录（`tests/elf-runtime/darwin_*` 不含 snapshot）；是否有对外发布过的
Darwin 快照文件，本文没有查到。

### 2.8 实例共享区和对象表

- `KernelInstanceShared`（`core/instance/instance.h:383-389`）有 `darwin_scanout`、`darwin_pointer`、
  `darwin_keyboard`、`darwin_display_mode`、`darwin_clipboard`、`darwin_host_ports`、`darwin_devices`，
  共 17,900 字节；`Instance` 里有它们的指针（`instance.h:170-176`）。
- 对象种类 `KERNEL_OBJECT_DARWIN_SURFACE = 13`、`_MEMORY = 14`、`_FILEPORT = 15`
  （`core/instance/object.h:56-58`），对象表有 `retired_darwin_backings`（`object.h:118`）。
- channel（`core/instance/channel.c`，1,525 行）是 core 的对象，FUSE 也用（`core/fs/fuse/`）。它为 Mach
  加了 SEND_ONCE 的回复 channel（`channel.h:89,119,253-257`）和 `send_count`。Darwin 的端口跨进程时
  经 channel（`DarwinPort.channel`），进程内的消息队列仍是指针链表（`DarwinPort.messages`）。
- `REC_DARWIN`（`core/instance/record.h:42`）是录制格式里 ABI 的标签。

### 2.9 构建

- Darwin 的单元在 `sources.txt` 的 `[abi-darwin]` 节（`:426-436`：`abi/darwin/` 4 个、
  `core/gpu/gpu.c`、`core/task/darwin_*.c` 5 个）。链接它的目标：`darwin-vmia`、`darwin-x86_64-vmia`、
  `ios-aarch64-worker`（`sources.txt:17,18,22`）。`linux-x86_64-worker`、`linux-aarch64-worker`、两个
  Windows worker、wasm 和 esp32 的 worker 都不链接（`:10-13,45-47`）。
- `darwin-x86_64-vmia`（Rosetta 里的 x86-64 worker）链接 Darwin，却从不运行 Mach-O：
  `worker/darwin_x86_64.c` 不设 `DarwinGuestSettings.mach`，`darwin_guest_mach_host()` 是 NULL。它要链接，
  只因为共用的 `host/darwin/darwin_guest.c` 无条件调 `kernel_darwin_abi_init`（`:1020`）、
  `kernel_program_prepare_darwin` 和 `DarwinSnapshotOps` 的函数（该文件 14 处）。
- 检查 E（`tests/core/run.sh:55-58`）编译 `core/` 和 `abi/` 下的**每一个** `.c`，包括 Darwin 的，并在 Linux
  上跑 `tests/core/test_darwin_*.c` 11 个。

### 2.10 现存的混合路径

决定 4 不许的东西，写本文时存在的（第 5 步已去掉第 1–4 条）：

1. **macOS arm64 worker 里 ELF 与 Mach-O 互相 exec**（2.4）。同一实例、同一进程表，父子可以是两种
   personality；`kernel_darwin_wait_status` 让 Linux 父进程的 `wait` 看见 Mach-O 子进程的状态。
2. **`tests/elf-runtime/darwin_abi_smoke.sh` 除 `boot-darwin` 外的 18 种模式**（`static`、`libsystem`、
   `session`、`bootstrap`、`windowserver`、`notify`、`screens`、`appkit`、`appkit-auto`、`mach`、`iokit`、
   `overlay`、`file-flags`、`sandbox-files`、`sandbox-mmap`、`sandbox-sysctl`、`shm`、`launchd`，另有
   `launchd-external`）都用一个 Linux 父进程：`zig cc -target aarch64-linux-musl` 编译
   `fixtures/darwin_exec_parent.c`（fork、`execve` Mach-O、经管道读回、`waitpid`）或
   `fixtures/darwin_launchd_parent.c`（`clone3(CLONE_NEWPID)` 后 `execl("/sbin/launchd")`）
   （脚本 `:86-98`）。检查 I 跑其中的 `shm` 和 `notify`（`tools/check_build.sh:1153,1157`）。
3. **`runtime/DARWIN_HANDOFF.md:7` 把"Linux 父进程 `fork` 后 `exec` 原版 AppKit Mach-O"写成最终验收**。
4. **Linux 的系统调用经 Darwin 的策略**：`core/task/sys_process.c:513` 的 kill、`core/syscall.c:367` 的 fork
   等（2.6）对任何进程都问 Darwin 沙箱。在单一 personality 的实例里这只是代价，不是互通；但在
   第 1 条的混合实例里，它就是 Darwin 策略管 Linux 进程。
5. 不确定的一处：`host/darwin/boot_ios.c:555-562` 用根里的 `/bin/sh -c '… exec launchd_sim'` 启动 iOS
   模拟器。根是宿主的 `/` 时这个 `/bin/sh` 是 Mach-O，不算混合；没有在 Mac 上确认。

没有找到反方向的测试（Mach-O 父进程 exec Linux ELF），但代码允许（`darwin_program.c:9-10`）。
`tools/vtrace_darwin/` 是独立运行 Mach-O 的工具，不经实例，不算。

## 3. 设计

### 3.1 分层

```mermaid
flowchart TB
    W["worker：装配，按实例的 personality 选表"]
    PL["Linux personality<br/>core/personality/linux.c（表），处理函数就是今天的 core"]
    PD["Darwin personality<br/>personality/darwin/（可不链接）"]
    C["共享 core：任务和线程、内存、描述符和文件系统、等待和唤醒、调度、<br/>进程表骨架、快照框架、channel、对象表"]
    W --> PL
    W --> PD
    PL --> C
    PD --> C
    PD -->|"BSD 调用：kernel_core_call（今天的 linux_aarch64_syscall）"| PL
```

- core 不认识 Darwin：不包含它的头，不调它的函数，不在自己的结构里留它的字段。core 调 personality
  只经 `KernelPersonality` 表。
- Darwin 可以调 core 和 Linux 的处理函数（今天的 53 处 `kernel_darwin_linux_syscall`），反过来不行。
- Linux personality 的表很薄：大部分项为 NULL（"core 的默认就是 Linux"），这样 Linux 的系统调用路径不多
  一次间接调用（见 5. 风险）。

### 3.2 `KernelPersonality`

放在 `core/personality.h`。下面是形态，名字在第一次引入时定，之后只增不改（ARCHITECTURE.md "接口"）。

```c
typedef struct KernelPersonality {
    const char *name;          // "linux"、"darwin"：快照节名、诊断、错误消息
    uint32_t id;               // 进程表头记录的编号；0 = Linux
    // exec：映像是不是它的（只看字节，不改任何东西），以及准备它（今天的 kernel_program_prepare*）。
    int (*recognize)(const KernelFileBytes *bytes);
    int (*prepare)(KernelFiles *files, KernelProgram *program);
    // 系统调用：入口（取号、分派、写回，含 errno 翻译和 restart 的 PC 回退）。NULL：core 的 Linux 分派。
    void (*syscall)(KernelTask *task, GuestContext *regs);
    // 信号：帧（今天 GuestAbi.signal_frame_push 被 Darwin 替换的那一项）、sigreturn、掩码和 wait 状态的编码。
    int (*signal_frame_push)(const GuestMemory *, GuestContext *, const KernelSignalDelivery *);
    uint64_t (*signal_mask)(uint64_t value, int encode);
    int32_t (*wait_status)(int32_t status);
    // 生命周期：私有状态的建立和放下；fork 子进程里的修正；exec 换映像；线程和进程结束。
    int  (*process_init)(KernelProcess *process);
    void (*process_fork)(KernelProcess *child);
    int  (*exec_commit)(KernelProcess *process, const KernelProgram *program);
    void (*thread_exit)(KernelTask *task);
    void (*process_exit)(KernelProcess *process);
    // 策略检查（今天的 Darwin 沙箱）：NULL 一律放行，core 不进进程表。
    const struct KernelPolicyOps *policy;
    // 快照：0 或 -errno 加原因。Darwin 第一次发布时恒拒绝。
    int (*snapshot_save)(SnapshotWriter *out, const KernelProcess *process, const char **why);
    int (*snapshot_restore)(SnapshotReader *in, uint32_t version, KernelProcess *process,
                            KernelTask *const *tasks, size_t task_count, const char **why);
    uint32_t snapshot_version;
    // procfs：/proc 是否出现、它的 PID 条目里多出或不同的东西。NULL：Linux 的。
    const struct KernelProcView *proc;
    // 进程表扩展区的大小（3.5）：每个槽、整个实例各多少字节。
    uint32_t ptable_slot_bytes, ptable_instance_bytes;
} KernelPersonality;
```

对照 FreeBSD：`recognize`/`prepare` 是 image activator（`execsw`），`syscall` 和 `signal_frame_push`
是 `sysentvec` 的系统调用表和 `sv_sendsig`，`exec_commit` 是 `sv_onexec`/`sv_fixup`，`process_exit`
是 `sv_onexit`，私有状态是 `p_emuldata`。

`DarwinHost`（57 个宿主原语）不进这张表：它是 Darwin 向**宿主**要的东西，由 macOS 宿主填，经 worker
交给 Darwin personality（`process_init` 的参数或 personality 自己的设置函数），core 不经手。

### 3.3 每进程和每线程的状态

- `KernelProcess` 去掉 `darwin`、`darwin_audit`、`darwin_task_qos`，加
  `const KernelPersonality *personality` 和 `void *personality_state`（Linux 为 NULL）。按 2.2 的尺寸，
  `KernelProcess` 从 1,619,952 字节降到约 16.5 KB，可以重新作为值使用，`task.h:53-56` 的限制可以删。
- `KernelTask` 去掉 `DarwinAbiThread darwin`，加 `void *personality_thread`。`suppress_sigpipe` 和描述上的
  `nosigpipe` 留在 core：它们是"写到断开的管道时不发 SIGPIPE"这一 core 语义的开关（Linux 也有
  `MSG_NOSIGNAL`），不是 Darwin 的状态。
- `sys_cred.c:17` 的线程级身份改成 core 的概念：`KernelTask` 上一个可选的"覆盖凭据"，Darwin 的
  `pthread_setugid_np` 设它。core 不再看 Darwin 的结构。
- `KernelProgram` 的 Darwin 字段换成 personality 自己的一块（`KernelProgram.personality` 指表，
  `personality_image` 是 personality 的准备结果，定长字节区，core 不解释）。
- 指针本身（`personality_state`）由 core 持有，可以是指针；**状态里面**只能有号（3.9）。fork 时宿主复制
  整个内存，指针在子进程里仍有效；`process_fork` 做今天 `kernel_darwin_fork` 的事。

### 3.4 personality 的选择和 exec

- **实例在创建时定 personality**，记在进程表头（`KernelPidTable` 的新字段 `personality`，与 `flags` 同处）。
  定法：`boot-darwin` 定为 Darwin；`vmia run` 由首个程序的映像定（`recognize` 依次问链接进来的表，Linux
  的 ELF 识别排第一）；之后不变。`KERNEL_PID_TABLE_DARWIN_BOOT` 保留为 Darwin 内部的标志。
- **每次 exec 只问实例的那张表**。映像属于另一种 personality 时，guest 得到 `ENOEXEC`（Linux 对不认识的
  格式就是这个；XNU 对不认识的格式也是），trace 的 `proc` 类记一行
  `exec: PATH is a Darwin (Mach-O) program; this instance runs Linux programs`。
  首个程序被拒时 vmia 退出 125，消息同上。
- 链接里没有某种 personality（例如 Linux 宿主上的 Mach-O）时，消息说"this vmia has no Darwin
  personality"，与"实例不是这种 personality"分开说。
- `vmia exec NAME PROGRAM` 按 NAME 实例的 personality 判断。
- binfmt_misc 照旧：它注册的解释器是本实例 personality 的程序，不是互通。

### 3.5 进程表的扩展区

- core 的 `KernelPidRecord` 和 `KernelPidTable` 只留 Linux 和骨架的字段。2.5 的 428 字节每槽字段和
  136 MB 的表级字段移进 **personality 扩展区**：一块挂在实例共享内存上的区域，大小由实例的
  personality 声明（`ptable_slot_bytes`、`ptable_instance_bytes`），Linux 实例为 0。格局仿照 channel 的
  payload 区（`channel.h`："attached beside the records (kernel_channels_attach)"）：定长、无指针、按槽号找。
- 进程表的锁、生命周期（槽的分配、回收、僵尸、`exiting`）仍是 core 的；core 在分配和回收槽时清零扩展区
  的那一槽，personality 不另管生命周期。
- `kernel_ptable_darwin_*`（54 个函数，约 900 行）搬出 `process_table.c`，进 Darwin personality，经
  core 提供的"在进程表锁下访问某槽及其扩展区"的接口实现。
- `darwin_entitlements` 每槽 32 KiB 是否应该进扩展区、还是改成按需的对象（实例对象表里的记录），留待
  搬的时候量（6. 未决定）。

### 3.6 策略钩子

2.6 的 96 处调用改成 core 的策略检查：`kernel_policy_file(task, KERNEL_POLICY_READ_DATA, path…)` 一类，
由 `task->process->personality->policy` 实现；表为 NULL 时直接返回放行，不进进程表。这相当于 FreeBSD 的
MAC 框架或 Linux 的 LSM 钩子，但钩子点的集合由今天的调用点定，不预先铺满。

- `enum KernelDarwinSandboxPathOp` 等枚举变成 core 的中立枚举（读数据、写数据、改属主、映射可执行、
  mount……），Darwin 把它们映射到自己的操作。
- `abi/darwin/sandbox.c` 从 `[abi]` 移进 Darwin 的节。
- `core/fs/tmpfs.c` 里 Darwin POSIX shm 的 10 处：shm 名字空间本身（`KERNEL_BUILTIN_DARWIN_SHM`）是
  Darwin 的，改为由 Darwin personality 在实例建立时挂上，不再进每个挂载计划（`mount_plan.c:72`）；
  tmpfs 只提供"按名字、不在路径树里"的节点和策略钩子。

### 3.7 Mach 端口和 channel

- 端口名空间、权利计数仍是 Darwin 私有状态，但每个接收权都由一个 core channel 承载，`DarwinPort` 只存
  channel 号、对象号（`KernelObjectId`）、计数和标志。进程内的消息、等待者链表（`messages`、
  `receivers`、`senders`、`waiters`）改为 channel 的槽和 core 的等待点（`core/event/`），这样冻结时可以
  按 channel 排空或重排（12-fuse.md 第 10 节的规则）。
- `DarwinPort.receiver`（宿主服务的接收端，`uintptr_t`）是宿主句柄：换成实例里的服务端点号，句柄留在
  `host/darwin/` 的表里，按号查。
- `port_pages[256]` 的指针页换成按槽号索引的定长数组或实例对象。
- channel 的快照节改名为 core 的 `SNAPSHOT_CHANNELS`（新节号），它不是 Darwin 的东西；节号 30 保留不用
  （3.8）。

### 3.8 快照

- **每个 personality 一节**：新节类型 `SNAPSHOT_PERSONALITY`（下一个空号，今天是 33），内容以名字字符串和
  u32 版本开头，其后是这个 personality 自己的子节，core 不解释。恢复时按名字找表；没有这张表的 worker
  报 "this vmia has no NAME personality"；版本比表的新时拒绝。
- **Linux 写不写这一节**：Linux 今天没有私有状态，不写；以后有了再写，名字 "linux"。
- **Darwin 第一次发布前**：`snapshot_save` 恒返回 `-ENOTSUP`，原因
  "Darwin processes cannot be snapshotted yet"；`vmia snapshot` 照 AGENTS.md 的约定打印
  `no snapshot: …`、退出 1、进程继续。
- **今天的 29、30、31 号节和 `REGION_DARWIN_BACKING`**：编号不重用（`snapshot.h:51`
  "Recorded: never renumber them"）。读到它们时拒绝并说明"Darwin snapshot from an earlier vmia"。
  `kernel_darwin_snapshot_save`/`_restore` 的编解码（约 385 行）留在 Darwin personality 里，不接线，
  作为以后的起点；若留着不编译就会烂掉，所以要么由检查 E 的单元测试覆盖，要么删掉（6. 未决定）。
- **进程表节**：新版本 10 只写 core 字段；Darwin 的每槽和表级字段进 Darwin 的 personality 节。读第 4–9 版
  时，Linux 实例要求其中的 Darwin 字段全零（非零即拒绝，说"written by a Darwin instance"），因为它们
  今天会出现在纯 Linux 快照里（2.7）。仓库不收进程内存（`tests/snapshot-compat/run.sh:2`），所以对照样本由
  检查 E 的进程表单元测试（`tests/core/test_snapshot_process_table.c`）在内存里按第 7、9 版写出再读。
- `snapshot.c` 里判断"这是不是 Darwin 进程"的 20 处（读 `process->darwin.*`）改为问
  `process->personality`；dyld 缓存分段（`find_darwin_cache_piece`）、`REGION_DARWIN_BACKING` 的写出
  随 Darwin 快照一起关掉。

### 3.9 状态规则和布局检查

**规则**：personality 的私有状态（每进程、每线程、扩展区）只含定长的值和 core 对象的号：channel 号、描述符号、
`KernelObjectId`、内存区（guest 地址加长度，或对象号加偏移）、pid/tid。不含：指针（函数指针也不含）、
`uintptr_t`、宿主地址、`KernelMutex`/`KernelRwLock`/`KernelCond`、宿主线程、宿主描述符或句柄。
需要锁的用 core 的锁字（如 `kernel_ptable_lock_word`）；需要等的用 core 的等待点。

**检查**（`runtime/tools/check_layout.sh` 加两项，检查 A 跑）：

0. **已做：core 里提到 Darwin 的地方只减不增。** 检查 A 的 `check_layout.sh` 第 8 项数 `core/` 里除 `darwin_*`
   以外每个文件提到 Darwin 的标识符和头文件（`tools/darwin_in_core.py`；注释和字符串不算），与
   `tools/darwin_in_core.txt` 逐个文件比：多一处就失败，少了要把数字改小（`--write`）。建立时是 45 个文件
   1390 处。它比下面第 1 项宽：字段、函数和常量也算，不只是 `#include`；第 1 项仍要做，那是按目录禁止。
1. **core 不包含 Darwin 头。** `layout_rules.txt` 从 `from core`、`from core/fd`、`from core/instance`、
   `from core/task` 四行删掉 `abi/darwin/*`；2.6 列的 10 处写进 `layout_known.txt`。之后照现有机制：新增
   一处就失败，已修的那行不删也失败，清单只减不增。Darwin personality 的新目录
   （`personality/darwin/`，加入 `top`）得到 `from personality/darwin: personality/darwin core abi`。
2. **personality 状态里没有宿主类型。** 新指令 `plain-state FILE...` 列出声明 personality 状态的头文件；
   check_layout 在这些文件的 `struct` 成员声明里找 `*`、`uintptr_t`、`intptr_t`、`KernelMutex`、
   `KernelRwLock`、`KernelCond`、`pthread_`、`void *`、函数指针。违例写进新文件
   `tools/personality_state_known.txt`（`FILE STRUCT.MEMBER` 一行），起始是 2.2 表里的成员（按声明行 18 行，
   `DarwinSurface` 另计），同样只减不增。这是文本检查，不是类型检查：`typedef` 藏起来的指针它看不见，
   所以另加一条规则——状态头文件只许包含 `core/types.h`、`core/instance/object.h` 等列出的定长类型头
   （在 `layout_rules.txt` 里写成 `from` 行）。

### 3.10 不链接 Darwin 的构建

- Linux 的四个 worker 目标今天已不链接 `[abi-darwin]`。第 8 步要求的是更强的：core 编译时不见 Darwin
  （第 1–3 步做完后 `task.h` 不再带进 Darwin 类型），`[abi]` 不含 `sandbox.c`，Linux worker 的
  `KernelProcess` 不再有 1.6 MB 的 Darwin 部分，实例共享区不再有 136 MB 的 Darwin 表。
- 检查 E 分成两次编译：不含 Darwin 的 core 加全部非 Darwin 测试；Darwin 的节加 `test_darwin_*`。前者证明
  core 独立，后者保住今天在 Linux 上跑的 11 个 Darwin 单元测试。
- macOS 的 x86-64 worker（`darwin-x86_64-vmia`）是第二个不链接 Darwin 的目标：它本来就不运行 Mach-O
  （2.9），要做的是让 `host/darwin/darwin_guest.c` 经 personality 表而不是直接调用 `kernel_darwin_*`。
  只能在检查 G 里链接，不能在这里运行。

## 4. 迁移步骤

搬家之前先去掉写了两套的（已做）：

- **`ulock` 的等待只有一条路。** 每个 `ulock_wait` 都经 `HostTask.futex_wait_until` 睡在这个字的私有 futex 队列上
  （Linux 主机是宿主的 futex，Darwin 主机是进程自己的表），`ulock_wake` 只叫这一处。以前带超时的等待和
  `os_unfair_lock` 走 `DarwinHost.futex_wait_until`，睡在另一个键上，一次唤醒要叫两处，只该醒一个时会醒两个
  （`tests/linux/darwin_calls.c`）。
- **内核自己读 guest 的文件只有一个函数**，`kernel_files_read`（`core/fd/sys_file.h`）：跟随链接，只读普通文件，经挂载
  表和下层，有上限。libinfo、trustd、cfprefsd、mDNS 和 XPC 服务的查找都用它，各自的五份去掉了。cfprefsd 的写和
  共享缓存的模板文件不是"读完一个文件"，仍是自己的。
- 没有去掉的：psynch 的等待队列（语义与 futex 不同）；系统调用结果的写回在 `host/darwin/fixed_native.c` 里另有一份，
  没有用 `personality/darwin/syscall_end.c`。

第 2、3 步已做的部分（2026-12）：

- `core/personality.h` 的 `KernelPersonality` 目前只有 core 真正要问的几项：`name`、`signal_posting`（投递信号前，
  Darwin 的 workqueue 用）、`process_forked`（同一宿主进程内 fork 出的子进程）、`thread_exit`。其余各项（`recognize`、`syscall`、`policy`……）随用到它们的步骤加，
  不预先放空项。
- `KernelProcess` 只有 `personality` 和 `personality_state`，`KernelTask` 只有 `personality_thread` 和
  `cred_override`（线程级身份）。x86-64 Linux 上 `KernelProcess` 从约 1.6 MB 降到 16.5 KB；`task.h` 里的静态断言
  不许它到 64 KiB。`task.h` 不再包含 Darwin 的头。
- Darwin 的状态在 `personality/darwin/state.h`：`kernel_darwin_attach` 建立，`kernel_darwin_state(process)` 取，Linux
  进程取到 NULL。Linux worker 在第一次装入 Mach-O 时建立；macOS worker 启动时就建立，因为那里的装载、快照和
  诊断代码不分映像种类都用它。
- 线程状态由 `kernel_darwin_thread_attach` 建立，由 `kernel_task_release` 释放。macOS 上一个线程对象接替另一个时
  （`darwin_guest_thread_take_over`）它是移交，不是复制。
- **系统调用的返回**归 personality（`personality/darwin/syscall_end.c`），worker 不写寄存器。`kernel_darwin_call` 做调用，
  把返回值以外的东西（调用号、x1、workqueue 给线程的新起点）记在线程状态的 `call_end` 里；core 结束调用时
  （`kernel_syscall_return`）问 `KernelPersonality.syscall_return` 写寄存器，然后才投递信号，所以处理函数的帧里就是程序该看到的。
  Linux 程序没有这张表，只多一次指针判断。重新开始被打断的调用只需要寄存器和调用号，仍是 `GuestAbi` 的两项
  （`restart_kind`、`syscall_restart`），与信号帧一起由 `kernel_darwin_abi_from` 换成 Darwin 的；以前拿 Darwin 的调用号查
  Linux 的表。哪些调用随 `SA_RESTART` 重新开始是按对 XNU 的了解列的，只有 `connect`（不重新开始）对过源码，没有在 Mac 上对照。
- 没有做的：Darwin 的系统调用入口还在各 worker 里判断 `kernel_darwin_active`，没有进表；macOS worker 的信号帧仍用
  `host/darwin/fixed_native.c` 自己的 `GuestAbi`；状态里的指针和锁（3.9 第 2 项的检查）没有动。
- 没有在 Mac 上运行：macOS 的两个 worker 和 iOS 库只编译、链接过。

第 4 步已做的部分（2026-12）：

- `process_table.c` 和 `process_table.h` 的结构里不再有 Darwin 的字段和函数；72 个函数在 `personality/darwin/ptable.c`，
  两边共用的查找、锁和 pid 名字空间在 `core/instance/process_table_internal.h`。
- 扩展区是 `KernelDarwinProcessArea`，在 `KernelInstanceShared` 的末尾；表头的 `personality_area` 是它离表头的字节数
  （0 = 没有），所以共享内存里没有指针。跑 Darwin 程序的宿主（Linux、macOS）建实例时调 `kernel_ptable_darwin_add`；
  Windows、WebAssembly 不调，Windows 也不提交那段内存。
- 与 3.5 的设计不同的两处：扩展区的大小不由 personality 声明，而是固定的，Linux 实例保留地址但一个字节都不写
  （检查 E 的 `check_darwin_area`）；core 不在分配和回收槽时清零它，因为那样每个 Linux 进程都要写它一次。
  每槽的状态带着进程的 `identity`，与记录的不同就当作零，第一个要改它的调用才清零。
- core 只经 `KernelPtablePersonality` 的三个函数通知它：`created`、`released`、`program`。
- 授权仍是每槽定长；进程创建时只复制用到的字节，不再整个清零、复制约 64 KB。
- 标志 `KERNEL_PID_TABLE_DARWIN_*` 还在 core 的头文件里。
- 快照格式没有变；没有扩展区的宿主读到 Darwin 实例的表时拒绝。
- 没有在 Mac 上运行：只编译、链接过。

第 5 步已做的部分（2026-12）：

- 表头有了编号 `instance_personality`（0 = 还没定，1 = Linux，Darwin 的 2 由它自己的头定义）。`kernel_ptable_admit`
  原子地定它：第一个装好计划的程序决定，之后另一种得 `ENOEXEC`。`boot-darwin` 的实例建立时就定；恢复快照时由恢复出的
  进程定。两个会跑 Darwin 的 worker 的每条装入路径都经 `kernel_program_admit`；其余 worker 本来就不认 Mach-O。
- 与 3.4 不同：没有 `recognize`，因为只有 Mach-O 的识别要问，仍在 `kernel_program_prepare_darwin`；guest 的 exec
  被拒时 trace 里只有返回的 `ENOEXEC`，没有另记一行，`vmia exec` 则说明是哪一种程序。没有 Darwin 的 worker 对 Mach-O
  仍只说"Exec format error"。
- 去掉了随之成为死代码的一条：进程从 Darwin 程序换回 Linux 程序（`kernel_darwin_activate_process` 的 `is_macho`）。
- 不能保存 Darwin 状态的 worker 现在拒绝保存任何 Darwin 程序，不只是用了 Mach 端口的：恢复出来的会被当成 Linux 程序。
- 测试：`exec-foreign-*`（检查 L，原生 Linux 是对照），`check_admit`（检查 E）。`darwin_abi_smoke.sh` 的父进程改用
  Mach-O；`launchd`、`launchd-external` 两种模式去掉了，由 `boot-darwin` 代替。`darwin_sandbox_namespace_child.c` 里由
  Linux 程序在 Darwin 策略下跑的一半也去掉了；其中"策略装上之前就有的套接字按接收规则走"还没有 Darwin 版本的测试。
- 没有在 Mac 上运行：macOS 的 worker 只编译、链接过，改过的 smoke 脚本只查过语法。

第 6 步已做的部分（2026-12）：

- `core/policy.h`（问的函数在 `core/task/policy.h`）：core 用自己的说法问（文件、套接字、共享内存、进程、信号、exec、几项单独的操作），
  `KernelPersonality.policy` 答，答案是 0（放行）、正数（拒绝）或负的 errno（没能判断），由系统调用自己变成 errno。
  没有策略的进程只多一次指针判断，不进进程表。Darwin 的回答在 `personality/darwin/policy.c`，把每个问题换成 Sandbox
  自己的操作。`core/fd`、`core/net`、`core/fs`、`core/syscall.c`、`core/sys_misc.c`、`sys_cred.c`、`sys_process.c`
  不再提 Darwin，`darwin_in_core.txt` 因此少了 19 个文件；`sys_file.c` 剩的两处是一个扩展属性的名字。
- 会不会放行只看调用者自己的人格：Linux 的程序不再经 Darwin 的策略。这要靠第 5 步（一个实例只跑一种程序），否则换成
  另一种程序就离开了策略。
- `abi/darwin/sandbox.c` 移到了 `darwin_ptable.c` 所在的节。
- 与 3.6 不同：按名字的共享内存对象（`KERNEL_BUILTIN_SHM_OBJECTS`）还是每个挂载计划里的一个标志，因为它不挂在路径树上，
  也不占东西：第一个 `shm_open` 才由 Darwin 建它的表。改的只是名字，tmpfs 不知道谁在用它。
- 测试：`test_resolve` 的 `test_policy` 用一个假的人格查每类文件操作都问了、只有被拒的失败（检查 E）。套接字、共享内存、
  进程和信号的提问只经编译和原有的 `test_darwin_sandbox`，没有各自的假策略测试；真的 Seatbelt profile 要在 Mac 上跑。

### 第 7 步已做的部分

- `core/snapshot/personality.h` 的 `KernelSnapshotPersonality` 是一个 personality 在快照里自己的部分：进程表里
  它的字段、它的映射、实例的共享对象、进程状态，以及它的节和区域种类的恢复。worker 把表放进
  `KernelSnapshotSave.personality` 和 `KernelSnapshotRestore.personality`；没有表的 worker 拒绝保存非 Linux
  程序，也拒绝恢复 29、30、31 号节和 4–7 号区域。Darwin 的表是 `kernel_darwin_snapshot`
  （`personality/darwin/snapshot.c`）。`core/snapshot/` 不再出现 Darwin。
- **与 3.8 不同：文件格式没有变，Darwin 的快照也没有关掉。** 3.8 写于 Darwin 快照能用之前；macOS 上它今天能存能取，
  所以保留。节号、区域号和其中的字节与以前相同，只有名字改了：29 `SNAPSHOT_PERSONALITY_PROCESS`、
  30 `SNAPSHOT_CHANNELS`、31 `SNAPSHOT_PERSONALITY_OBJECTS`、区域 7 `REGION_PERSONALITY_OBJECT`。不另设 33 号节。
- 进程表节（第 4–13 版）里交织的 Darwin 字段成了 `KernelPtablePart` 的九处。core 只知道每处空着时是多少个零字节：
  没有 personality 的编解码时写零，读时要求是零，否则说"另一个系统的程序"。Darwin 的编解码是
  `personality/darwin/ptable_snapshot.c`。
- 共享缓存可写段的比较底页：读不到底页时，全零的页现在也写进快照。以前会略去，而恢复映射的是文件的页。
- 检查 E：`test_snapshot_process_table` 的 `check_without_codec`（两种写法字节相同；Darwin 的盐或登录名被拒），
  `test_snapshot` 的 `check_missing_personality`、`check_cache_pieces`。在 macOS 上存取一个 Darwin 程序没有跑，只编译。

### 第 8、9 步已做的部分

- 第 8 步：`core/task/darwin_*` 和 `core/instance/darwin_ptable.*` 搬到 `personality/darwin/`，去掉前缀，代码
  不变；搬家的提交记在 `.git-blame-ignore-revs`。
  - `mach.c`（拆前 6,388 行）按子系统拆成下表的文件，函数体不变，只有跨文件用到的去掉了 `static`。它们之间共用的
    声明在 `personality/darwin/mach.h`，personality 的其余部分调用的在 `internal.h` 的 Mach 一节，按文件排列。
    `ulock` 归 `psynch.c`，不属于 Mach 的 `identitysvc` 归它唯一的调用者 `syscall.c`。

    | 文件 | 职责 | 主要由它改的状态 |
    | --- | --- | --- |
    | `mach_port.c` | 端口名空间：查名、分配、按 channel 和对象找到或新建名字 | `DarwinAbiState` 的端口表和它的全部索引（名字、channel、种类、集合、空闲槽、就绪和定时器位图、活动 channel） |
    | `mach_right.c` | guest 对权利的操作：引用计数、端口集合、guard、属性、销毁 | 端口上的计数、选项和集合成员 |
    | `mach_message.c` | 进程内的消息：包、队列、收发的等待 | `DarwinPort` 的消息队列和等待者、包的缓存池 |
    | `mach_channel.c` | 跨进程的消息：权利和内存与 channel 的互译，轮询 | 轮询的进度（`last_mach_poll_seq` 等）和缓冲 |
    | `mach_notify.c` | no-senders、dead-name、send-possible 通知 | 端口上的通知登记、可写通知的登记 |
    | `mach_timer.c` | `mk_timer_*` | 端口上的定时器 |
    | `mach_semaphore.c` | 信号量，进程内的和共享的 | 端口上的计数和等待者、共享计数的映射 |
    | `mach_host.c` | host 端口的请求、日历通知、host 特殊端口 | 实例的 `KernelDarwinHostPorts` |
    | `mach_task.c` | task 和 thread 端口的请求：信息、策略、特殊端口、voucher | 进程的特殊端口、登记的端口、活动号 |
    | `mach_vm.c` | `mach_vm` 的请求和 trap | 无，经 core 的 mmap 一族 |
    | `mach.c` | `mach_msg` 的入口和分派 | bootstrap 查找失败的缓存、调用统计 |

    归属还不完整的地方（只搬不改，所以留着）：进程的 fork、exec、退出在 `syscall.c` 里直接清空端口表、索引和包的
    缓存池；`spawn.c` 直接设子进程的 bootstrap 和登记的端口；`snapshot.c` 恢复时直接写端口再重建索引；
    `notify_watch_count` 由 `mach_message.c`、`mach_channel.c`、`mach_notify.c` 三处改；`mach_msg` 的分派函数约 700 行。
  - 还没有拆：`iokit.c` 和 `bootstrap.c` 略超 3,000 行。
- 第 9 步：core 和 abi（除 `abi/darwin/`）不再包含、也不再需要任何 Darwin 的头文件和单元。
  - 实例共享内存里 Darwin 的部分是 `KernelDarwinShared`（`personality/darwin/shared.h`），接在
    `KernelInstanceShared` 之后：会跑 Darwin 程序的宿主（Linux、macOS、iOS）映射
    `KERNEL_DARWIN_INSTANCE_BYTES`，其他宿主没有这一段。`KernelInstanceShared` 从 1,503 MiB 减到
    1,239 MiB（64 位宿主，预留而非占用），WebAssembly 的从 62.4 MiB 减到 40.7 MiB。`Instance.personality` 指向它。
  - `KernelProgram` 里的 Mach-O 字段成了 `KernelDarwinProgram`（`personality/darwin/program.h`），由
    `KernelProgram.personality` 指着，随程序释放。
  - 共享对象里由 broker 持有后备内存的四种（13–16 号）改名为 `KERNEL_OBJECT_BACKED_*`，编号不变。
  - Windows、WebAssembly、ESP32 的目标不再链接 `ptable.c` 和 `sandbox.c`（`sources.txt` 的 `[darwin-instance]`，与 `[abi-darwin]` 分开，因为
    Linux 的 broker 只需要这一部分）。例外是 `virtual_fb.c`：它是各宿主
    显示层共用的帧缓冲出口，随 `[display-kernel]` 链接。
- 检查 E 编两个库：`libcore.a` 和 `libdarwin.a`。core 或 abi 的对象用到 Darwin 定义的符号就失败；只有包含
  Darwin 头文件的测试才链接后者。进程表的测试因此分成 `test_process_table`（没有 personality）和
  `test_darwin_ptable`。
- **没有做：`darwin-x86_64-vmia` 仍链接 `[abi-darwin]`。** 它与 arm64 的 worker 共用 `host/darwin/`，其中
  `darwin_guest.c`、`instance_jobs.c` 直接调用 Darwin 的函数约 50 处。拆开它们只让这一个目标变小，而
  结果只能在 Mac 上验证。
- core 里剩下的 Darwin 名字见 `tools/darwin_in_core.txt`：命令行的 `boot-darwin`、录制的 ABI 编号、进程表的
  三个标志等，都只是名字，不引入依赖。

每一步单独提交、单独可查；只搬不改的提交和改逻辑的分开（23-roadmap.md 第 3 节）。

| 步 | 内容 | 检查 | 依赖 |
| --- | --- | --- | --- |
| 0 | 本文 | 无代码；检查 A 照常 | — |
| 1 | 布局规则：3.9 的两项，起始清单是今天的违例（10 处包含、18 行状态成员） | 检查 A 通过；故意加一处 `#include "abi/darwin/macho.h"` 到 `core/fd/` 或在 `DarwinAbiState` 加一个指针，A 失败（在提交说明里记这两次试验） | 0 |
| 2 | 引入 `KernelPersonality`，Linux 表和 Darwin 表（Darwin 表包装现有函数，行为不变）；`KernelProcess.personality` 在装入映像时设上；Darwin 的系统调用入口和返回值编码（`fixed_native.c:2295` 起的 `darwin_syscall`）搬进 Darwin 表的 `syscall` | 检查 L、E、K（Linux 行为、泄漏不变）；B、G（macOS 编译和链接）；I 只能在 Mac 上跑 | 1 |
| 3 | 每进程、每线程状态移到 `personality_state`、`personality_thread` 后面；`task.h` 不再包含 `darwin_syscall.h`；`sys_cred.c:17` 改为覆盖凭据 | E 加一个断言：`sizeof(KernelProcess)` 小于 64 KiB，`sizeof(KernelTask)` 不含 Darwin；`layout_known.txt` 删去 `task.h:15` 那行；L、K、B、G | 2 |
| 4 | 进程表扩展区（3.5）和表头的 `personality` 字段；`kernel_ptable_darwin_*` 搬出 `process_table.c` | E 的进程表测试（`test_snapshot_process_table` 等）；E 加一个断言：Linux 实例的扩展区为 0 字节；L 的多进程用例；B、G | 3 |
| 5 | 拒绝跨 personality 的 exec（3.4）；`darwin_abi_smoke.sh` 的 18 种模式改用 Mach-O 父进程（或首个程序直接是 Mach-O）；改 `DARWIN_HANDOFF.md:7` 的验收说法 | E 加单元测试：Linux 实例里准备 Mach-O 得 ENOEXEC 和消息；L 加 guest 测试：`execve` 一个 Mach-O 头的文件，原生 Linux 也得 ENOEXEC（oracle）；I 在 Mac 上 | 4 |
| 6 | 策略钩子（3.6）：96 处调用改成 `kernel_policy_*`，`sandbox.c` 移出 `[abi]`，Darwin shm 名字空间改由 Darwin 挂 | E 的 `test_darwin_sandbox` 照旧通过；`layout_known.txt` 删去 8 行 `sandbox.h`；L | 4 |
| 7 | 按 personality 分快照节（3.8）：`SNAPSHOT_PERSONALITY`、`SNAPSHOT_CHANNELS`、进程表第 10 版；Darwin 恒拒绝；29–31 号节读到即拒绝 | 检查 R（旧格式被拒）；E 的进程表测试写出并读回第 7、9 版（Darwin 字段为零通过、非零被拒）；L 的快照用例；E 加：Darwin 进程保存得到 ENOTSUP 和原因 | 6 |
| 8 | 按子系统拆 `darwin_syscall.c` 进 `personality/darwin/`：Mach IPC、IOKit/Surface/GPU、BSD 调用、进程和 spawn、VM 和共享缓存、kevent/workloop（并入 `darwin_workqueue.c` 一侧）、psynch/ulock、沙箱和签名、分派表。只搬不改 | 每个文件不超过约 3,000 行；`.git-blame-ignore-revs` 记搬家提交；E 的 11 个 Darwin 测试；B、G | 3；可与 4–7 交错 |
| 9 | 不含 Darwin 的构建（3.10）：检查 E 分两次编译；`darwin-x86_64-vmia` 去掉 `abi-darwin` | E 的第一次编译不含任何 `personality/darwin/`、`abi/darwin/` 单元且通过；L、K 用同一份 core；G 链接 x86-64 worker 无未定义符号；`layout_known.txt` 中 core 对 Darwin 的包含为 0 行 | 3、6、7 |

第 3 步之后状态规则的清单（3.9 第 2 项）随第 5–8 步逐渐变短；本文不要求在第 9 步前清零，只要求它不增。

## 5. 风险

- **Linux 的热路径多一次间接调用。** 系统调用入口、信号投递若都经表，每次多一次取指针。办法：Linux 表的
  这些项为 NULL，core 走今天的直接调用；按 AGENTS.md，任何改到系统调用路径的步骤都附一次交替运行的
  原生比值（`tests/perf/`）。
- **快照兼容。** 进程表第 4–9 版里交织的 Darwin 字段一旦拆走，旧 Linux 快照的读取要靠第 7 步的"必须为零"
  规则；漏一个字段就是旧快照恢复失败。仓库不收快照文件，样本只能由单元测试在内存里按旧版本写出，
  它与真实旧 vmia 写出的字节是否一致，要靠一次用旧版本 vmia 拍、新版本恢复的手工对照。
- **Darwin 只能在 Mac 上验证。** 第 2–8 步改 Darwin 的每一步，这里只能做到编译（B、G）和 Linux 上的 11 个
  单元测试；`darwin_abi_smoke.sh`、桌面和登录界面的链路（`DARWIN_HANDOFF.md`）要在 Mac 上重跑。
  Darwin 的锁（`abi_lock` 与 `kernel_darwin_linux_syscall` 的放锁、重拿）在第 3 步搬状态时最容易出错。
- **第 5 步拿掉了现有的测试支架。** 18 种 smoke 模式都靠 Linux 父进程的 fork、管道和 `waitpid` 检查结果；
  换成 Mach-O 父进程要在 Mac 上用 `xcrun clang` 编译，检查 I 的 `shm`、`notify` 两项在这期间可能不能跑。
- **扩展区的大小。** 136 MB 的表级字段大部分是 `darwin_entitlements`；如果仍按每槽 32 KiB 放进扩展区，
  Darwin 实例的共享区大小不变，只是 Linux 实例变小。Darwin 实例要变小需要改授权的存法。
- **状态规则的文本检查会漏**（`typedef` 藏的指针），所以有第二条"只许包含定长类型头"的规则兜底；两条都
  是近似，不是证明。

## 6. 未决定

- Darwin personality 的目录：本文用 `personality/darwin/`（新的顶层，`abi/darwin/` 是否并入它也未定），
  也可以是 `core/personality/darwin/` 加一条"core 的其余部分不许包含它"的规则。
- 扩展区挂在实例共享内存的哪里（与 channel payload 一样附在旁边，还是在 `KernelInstanceShared` 末尾），
  以及 Windows 上是否提交它。
- `darwin_entitlements` 的存法（每槽定长、实例对象、或按需的 tmpfs 节点）。
- 今天的 Darwin 快照编解码（`darwin_syscall.c:15041-15408`）留着不接线并由单元测试覆盖，还是删掉、以后
  按 3.9 的规则重写。
- 被拒的 exec 是否在 stderr 也打一行（今天的约定是 guest 只得 errno，诊断走 `--trace`）。
- `REC_DARWIN` 和录制格式里的 ABI 标签是否改成 personality 名字。
- `KernelInstanceShared` 里 17,900 字节的 Darwin 显示和设备状态（2.8）进扩展区还是进 display 层。
- Darwin 的 procfs 视图：Darwin 程序不用 `/proc`（用 `proc_info`），Darwin 实例是否仍挂 `/proc`。

## 7. 没有验证的

- 本文只读代码、编译了三个量尺寸的小程序（Linux x86-64，宿主 `cc`）；没有构建或运行任何 worker，没有跑
  任何检查字母。
- aarch64 和 macOS 上的结构尺寸没有量（`KernelMutex` 在 macOS 上是另一个大小，`HOST_PID_SLOTS` 可能不同）。
- 2.1 的子系统划分是按函数名正则归类，2.6 的 96 处是按名字 grep，都有误差。
- "Linux 实例里沙箱检查都放行"是读代码得出的（`socket.c:265` 等的早退），没有在运行时确认每一处。
- Windows 上 Darwin 表级字段是否计入提交量，没有量。
- `boot_ios.c` 的 `/bin/sh` 是否是 Mach-O（2.10 第 5 条），没有在 Mac 上确认。
- 是否存在对外发布过的 Darwin 快照，没有查到记录。
- 对 FreeBSD `sysentvec` 的对照只用到它的公开结构名，没有对照具体版本的源码。

## 8. Linux 宿主上的 Darwin 程序

Linux worker 装 Mach-O 程序，AArch64 和 x86-64 宿主用同一份代码；x86-64 宿主只差执行它的引擎（[06-hosts.md](06-hosts.md) 6.3.1 节）。`DarwinHost` 只有一份：`personality/darwin/portable_host.c` 的缺省实现，加上 `worker/linux_x86_64.c` 填的几个（`linux_darwin_*`：线程、spawn、装共享缓存、换程序）。要点：

- **commpage**：`host/linux/program.c` 的 `install_darwin_commpage` 经 `mm_map` 放在客体的 `0xfffff4000`、`0xfffff8000`、`0xfffffc000`，在放程序和栈之前：64 GiB 的窗口里栈在最顶上，后放会盖掉它。
- **CPU 数和内存**用给 Linux 客体看的同一组（`kernel_online_cpus`、`KERNEL_RAM_KB`），`hw.pagesize` 是客体的页大小。
- **线程**（`linux_darwin_thread_start`）：bsdthread、workqueue 和 Mach 建的线程走同一条路；Mach 消息的中继自己没有客体线程，用 `kernel_darwin_relay_task` 代表进程。
- **Mach 中继**在等信号的宿主线程里：Darwin 进程每 1 ms 看一次，没有事时只读几个字（`kernel_darwin_needs_mach_poll`）；别的进程发来的消息没有门铃，刚看完时"没有事"不能说明下一刻也没有，按它放慢到 250 ms 会让每次跨进程的 Mach 调用多等这么久。发送方按门铃、不再轮询，还没有做；execve 和快照之前让它停下（`linux_darwin_quiesce`）。
- **指针认证**由软件做，不用宿主 CPU 的：共享缓存在这里重定位成不带签名的指针（`arch/aarch64/shadow_emit.c` 的 `hardware_pauth`）。
- **`fsgetpath`**：macOS 问内核，这里没有那个调用，进程通过自动扩容哈希表（`KernelInoPathTable`，`core/fs/ino_path_table.h`，初始 64 槽，按需倍增至 65536 槽，未命中时再回退扫描当前打开的 fd）记住打开过的文件号与绝对路径，不在其中的回答 `ENOENT`。
- **39 位地址空间的内核**上 arena 放不下，自动用客体窗口（`core/instance/window_setting.h`）。

**测试**：`tests/linux/darwin_calls.c`（检查 L：AArch64 宿主是 `tests/linux/aarch64.sh`，x86-64 宿主是 `run.sh` 的 `irjit-darwin-calls`，后者只跑直接的地址空间）：不带 libSystem 和 dyld 的 Mach-O 程序，由 `tests/linux/macho_static.py` 从 ELF 转成。它查 commpage、指针认证、出错的返回、`fsgetpath`、fork 加 execve、bsdthread，在直接的地址空间和 64 GiB 的窗口里各跑一次。

**没有验证的**：带 dyld 和共享缓存的程序（要一份 macOS 或 iOS 的系统，检查里没有）、posix_spawn、workqueue、Mach 消息的中继、39 位地址空间的内核。
