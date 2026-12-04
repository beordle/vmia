# 快照和恢复

目的：把一个运行中的 guest 进程写成一个与宿主无关的文件，之后在同一台或另一台机器上的新 worker 里从停下的地方继续运行。guest 看不出自己被停过：寄存器、内存、打开的文件、信号状态、pid 和 tid、单调时钟都接得上。

代码：`core/snapshot.{h,c}`（流格式、保存和恢复的全部逻辑）、`core/clock.{h,c}`（guest 时钟）、`core/sys_signal.c` 的 `kernel_signal_stop_others`（与 `execve` 共用的停线程原语）和它之上的 `kernel_signal_freeze`、`kernel_signal_park`、`kernel_signal_thaw`（冻结）、`abi/*/signal_frame.c` 的 `context_encode`/`context_decode`（寄存器记录）、各文件对象的 `KernelFileOps.snapshot` 和各文件系统的 `KernelFsOps.snapshot`，`core/snapshot.c` 的 `kernel_snapshot_take`/`kernel_snapshot_resume`（冻结、按顺序列出线程、写快照，两个 worker 共用），以及各 worker 里只管宿主原语的接线：Linux worker（`linux/worker.c` 的"Snapshots"一节）、Windows x64 影子 worker（`windows/worker.c` 的"Snapshots"一节、`windows/control.{h,c}` 的控制管道、`windows/host_file.c` 和 `windows/host_pipe.c` 的宿主文件种类）。线程寄存器在两个 worker 上都由 `x86_shadow_thread_restore`（`engine/shadow/x86_64.h`）装回，CPU 模型和指令集由 core 按 `KernelSnapshotRestore.translator`（`x86_isa_translator`）检查，再由 `x86_insn_policy_set_cpu` 装上。测试：`tests/core/test_snapshot.c`（流、节的版本、嵌套记录）、`tests/core/test_snapshot_process_table.c`（进程表一节：第 1 版往返，第 0 版的两种布局升级）、`tests/core/test_process_table.c`（进程表）、`tests/snapshot-compat`（黄金快照，check_build 的 R）、`tests/linux/run.sh` 的快照部分（端到端，`tests/linux/snapshot.c`）、`tests/migrate/run.sh`（Linux 和 Wine 下的 Windows 之间双向迁移，check_build 的 M）、`tests/windows/test_thread_stop.c`（Windows 线程的冻结和放行）。

## 用法

```sh
ELFRUN_CPU=x86-64-v3 ELFRUN_CONTROL=/run/app.ctl elfrun-linux ./app &
echo "snapshot /var/app.snap" > /run/app.ctl        # 进程继续运行
echo "snapshot-exit /var/app.snap" > /run/app.ctl   # 写完后进程以状态 0 结束
elfrun-linux --restore /var/app.snap                  # 在新的 worker 里继续
```

- `ELFRUN_CONTROL` 指定一个 FIFO（不存在时 worker 创建），worker 的控制线程按行读取命令。快照先写到 `FILE.partial`，`fsync` 后改名为 `FILE`，所以看到 `FILE` 就说明快照已经完整。
- 拍不了快照时（见"拒绝"），stderr 给出 `elfrun-linux: no snapshot: 原因`，进程照常运行。
- 恢复时，标准流、根目录（`ELFRUN_ROOT`）和宿主 CPU 用新 worker 自己的；其余全部来自快照。恢复后的进程同样接受 `ELFRUN_CONTROL`，可以再拍。`ELFRUN_SNAPSHOT_REMAP=/,/data` 列出的挂载点不检查种类和身份，直接用新 worker 在那里挂的文件系统（见"跨主机迁移"）。

Windows x64 worker（`elfrun.exe`）：

```bat
elfrun run --cpu=x86-64-v2 --control app --mount /=C:\vm\root C:\vm\root\app
elfrun control app snapshot C:\vm\app.snap         & rem 进程继续运行
elfrun control app snapshot-exit C:\vm\app.snap    & rem 写完后进程以状态 0 结束
elfrun run --mount /=C:\vm\root --restore C:\vm\app.snap
```

- `--control NAME` 让启动器建命名管道 `\\.\pipe\NAME`（只接受本机本用户的客户端）并把服务端交给 worker；worker 的控制线程一次服务一个客户端。`elfrun control NAME COMMAND FILE` 是客户端。沙箱里的 worker 不能打开宿主路径，所以快照经管道送回客户端，由客户端写 `FILE.partial`、完整后改名为 `FILE`，和 Linux 一样。拍不了时客户端在 stderr 给出 `elfrun: no snapshot: 原因` 并以 1 退出。
- `--restore FILE` 代替 ELF 程序；参数、环境变量和程序都在快照里。`--remap /GUEST`（可重复）同 `ELFRUN_SNAPSHOT_REMAP`。

## 流格式

流里没有宿主指针、句柄或宿主路径，所有数字都是小端序。

```
"VMIASNAP"  u32 format(=1)  u32 0
{ u32 type, u32 flags, u64 length, payload[length] } ...
{ type = END }
```

- **向前兼容。** 读者跳过不认识的节；如果节带 `SNAPSHOT_REQUIRED` 标志，读者就拒绝整个快照。记录可以在末尾增长，读者只读自己认识的字段，忽略后面的字节。所以新版本的写者可以加节、加字段而不改格式号；格式号只在旧读者会读错时才改。节类型和文件种类的编号都写进了快照，永不重排。
- **节的版本。** 每一节在 flags 的高 16 位带自己的版本（`SNAPSHOT_VERSION(v)`，读回用 `snapshot_version_of`）。第 0 版是各节在有版本之前的形式，所以没有改过的节写出的字节和以前一样。一节的字段除了在末尾增长之外有任何改变，就升它的版本；读者继续读每一个旧版本，把它变成本构建持有的东西。各节当前的版本只写在一处：`core/snapshot.c` 的 `sections[]` 表，写者经 `begin_section` 用它，读者按它分派；比它新的版本被拒绝："the snapshot's NAME section is of version V, newer than this worker reads (W)"。
- **嵌套记录。** 一节里会各自增长的记录（如进程表的每个进程）写成嵌套记录：u32 大小，然后字段（`snapshot_open_record`/`snapshot_close_record`，读用 `snapshot_get_record`，`snapshot_more` 判断末尾是否有后来加的字段）。
- **文件种类的版本。** FILE 节里的种类字是 `id | version << 16`（`KERNEL_SNAPSHOT_KIND`）。`KernelSnapshotFileKind.version` 是该种类读得懂的最新版本，`restore` 和 `link` 收到记录的版本；所有种类今天都是第 0 版。
- **写者**（`SnapshotWriter`）先把一节的负载放进缓冲，节结束时一次送给 `emit`；`snapshot_cancel` 丢弃正在写的节。**读者**（`SnapshotReader`）读过负载末尾时返回零并置 `error`，所以截断的快照不会被当作完整的。

| 节 | 编号 | 版本 | 内容 |
| --- | --- | --- | --- |
| HEADER | 1 | 1 | guest 架构、guest 页大小、CPU 模型（`GuestCpuModel`：格式、架构、基线、u32 特性字个数和特性字）、指令集是否强制执行（`X86IsaPolicy.enforced`）。第 0 版的特性字固定 6 个，不带个数；读者遇到本构建没有的非零特性字时拒绝 |
| CLOCK | 2 | 0 | 拍摄时 guest 的单调时间和实时时间 |
| REGION | 3 | 0 | 一个映射：起点、大小、权限（`GUEST_*` 位，记录在快照里，永不重编号）、是否栈；然后（在末尾增长的字段，旧构建的记录没有，读作 0）u8 映射的是什么：0 是内存，页在其后的 PAGES 里；1 是 tmpfs 文件的共享映射（`REGION_TMPFS_FILE`）：tmpfs 的挂载名、inode 号、区域起点在文件里的偏移，不写页 |
| PAGES | 4 | 0 | 一段页的内容（最多 64 页一节）；不在任何一段里的页为零 |
| PROCESS | 5 | 0 | pid、vDSO 的 sigreturn 地址、信号处置表、进程级待决信号（siginfo 逐字段写）、umask、cwd、brk、comm、exe、cmdline、fd 软上限；末尾增长：worker 维护的 vDSO 页的基址（u64）和版本（u32），没有则为 0（旧快照没有这两项，恢复时不维护页，guest 的时钟走系统调用） |
| PROCESS_TABLE | 6 | 1 | 实例的进程表，逐记录写（见"进程表和身份"，格式在 `core/snapshot_process_table.h`）；第 0 版是表的内存 |
| MOUNT | 7 | 0 | 一个挂载点：前缀、文件系统种类、身份 |
| FILE | 8 | 0 | 一个打开文件描述：种类字（种类和记录的版本）和该种类的记录 |
| DESCRIPTOR | 9 | 0 | 一个 fd：编号、指向哪个 FILE、`FD_CLOEXEC` |
| THREAD | 10 | 0 | 一个线程：tid、TLS、`clear_child_tid`、寄存器记录（自带格式号，见"线程"）、信号掩码、备用栈、线程级待决信号 |
| DNS_MAP | 11 | 0 | 实例的 fake-ip 名字表（`core/net/dns_map.h`）：两个地址池，然后每个名字的编号和名字，以编号 0 结尾；只在表有地址池时写 |
| TMPFS | 12 | 0 | 一个 tmpfs 的文件（`core/fs/tmpfs.h`，`kernel_tmpfs_snapshot_save`）：挂载名，然后每个节点（根在前，再按各目录的顺序深度优先，一个节点只写一次，最后是没有名字但还有进程打开着的普通文件）：u64 inode 号、u32 模式、u32 uid、u32 gid、atime/mtime/ctime（各 i64 秒和 i64 纳秒）、u64 大小；符号链接接目标的字节，普通文件接若干段不全为零的页（u64 偏移、u64 长度、字节），以长度 0 结束；以 inode 号 0 结束。然后每个名字：u64 目录的 inode 号、u64 节点的 inode 号、名字，以目录 inode 号 0 结束。每个挂载的 tmpfs 一节（自己挂的，或 overlay 的上层），必需节 |

本构建写的每一节都是必需节。

保存顺序：HEADER、CLOCK、TMPFS、REGION/PAGES、PROCESS、PROCESS_TABLE、DNS_MAP、MOUNT、FILE、DESCRIPTOR、THREAD、END（TMPFS 在前：共享映射和打开的文件按 inode 指向它的文件）。恢复时按依赖顺序处理：内存先以可写方式映射并填入内容，最后才设成记录的权限；文件全部建好后再处理 epoll 之类引用其他文件的对象（`link`）。

## 保存什么

**内存。** 每个映射写一个 REGION。内容只写碰过且不全为零的页：Linux worker 用 `/proc/self/pagemap` 判断哪些页从未碰过（`linux_memory_untouched`，第 62、63 位），这些页和全零页都不写。保存时暂时给不可读的页加上读权限。私有文件映射按内容保存，恢复成匿名内存。tmpfs 文件的共享映射（`GuestRegion.object` 不为零）不写页：REGION 在每个映射都有的字段后面多写映射的是什么（种类 1，tmpfs 的挂载名、inode 号、区域起点在文件里的偏移），字节在那个 tmpfs 的 TMPFS 节里，恢复时把恢复出的文件的内存对象重新共享映射到原地址（`restore_object_region`），所以恢复后映射仍是文件的视图，写入到达文件，跨宿主也一样。其他共享文件映射（宿主文件的）**拍摄时拒绝**（"a shared file mapping at 0x...: only shared mappings of tmpfs files are saved"：文件的内容不在快照里，而恢复的映射必须仍是那个文件的视图，写入要到达文件）。共享匿名映射（`MAP_SHARED|MAP_ANONYMOUS`、SysV 共享内存）按内容保存，恢复成共享映射（`MM_SHARED`）：Linux 上是共享的匿名内存，Windows 上是页文件 section 的视图（`windows/memory.c`）。Windows 的视图以 64 KiB 粒度为单位、占满它碰到的粒度，所以一个被 guest 切开的共享映射（`mprotect` 一部分、`munmap` 中间一页）的几段 REGION 若落在同样的粒度里，恢复时合成一次映射（`core/snapshot.c` 的 `shared_run_end`：后面的 REGION 只要是共享的、起点在已映射的粒度里，就并入），段之间的空隙在所有页写入后再 `unmap`；快照里只有一个进程，这几段原来是不是同一个对象看不出来。Linux worker 上 `MAP_FIXED` 放进共享映射粒度里的私有映射，Windows 放不下（`windows/memory.h`），恢复报 "cannot map guest memory at 0x...: its address is taken, or this host cannot place it there"。

**线程。** 寄存器按 guest 架构自己的布局编码（`GuestAbi.context_encode`）。x86-64 记录（格式 1）包含通用寄存器、一个特性字、512 字节的传统 FXSAVE 区，以及 XSAVE 的 2、5、6、7 号分量（AVX、AVX-512），分量位置按 CPUID 0xd 决定。aarch64 有自己的记录格式。guest 栈上未返回的信号帧随内存保存；帧的布局由记录的 CPU 模型决定（`kernel_signal_set_cpu`，恢复时按记录重设），具名基线的帧用标准格式的分量位置，所以在另一台宿主上 `rt_sigreturn` 读得回来。另外保存信号掩码、线程级待决信号（含 `siginfo`，按原顺序重新排队）、备用栈、TLS（`fs` 基址）和 `clear_child_tid`。引擎的翻译不保存：新宿主会重新翻译（AOT 缓存里已有的直接加载）。

**进程。** 信号处置、进程级待决信号、cwd、umask、brk、comm、exe、cmdline、fd 软上限。

**进程表和身份。** guest 的 pid 和 tid 是进程表的编号（07-instance.md 7.5），从 1 开始。PROCESS_TABLE 一节逐字段写表里的内容（`core/snapshot_process_table.{h,c}`），不写表的内存：表的内存布局（`KernelPidTable`）只属于一个构建，恢复时把节读成本构建的表（`kernel_ptable_insert` 逐条放回），进程保留原来的 pid，每个线程保留原来的 tid。worker 启动每个线程时用 `kernel_ptable_set_host` 告诉表新的宿主身份。

第 1 版（当前）：

```
u32 标准 uid, u32 标准 gid, u32 flags（KERNEL_PID_TABLE_*）, i32 最后分出的编号
u32 个数, 然后每个终端一条嵌套记录：u32 id, i32 sid, i32 前台进程组
u32 个数, 然后每个进程和线程一条嵌套记录：
  i32 id, tgid, parent, pgid, sid; u32 terminal; u8 state, kind, exit_signal, flags（KERNEL_PID_*）;
  i32 status; u64 user_ns, system_ns, start_ns, robust list 头; string comm;
  凭据：u32 uid, euid, suid, fsuid, gid, egid, sgid, fsgid; u64 五个能力集; u32 securebits;
        u8 no_new_privs; u32 ngroups, 然后各组;
  别的进程看到的程序（KernelPidProgram）：string exe, u32 长度, 然后 cmdline 的字节
```

只写非空的记录和有 id 的终端，所以一节只有几百字节，而表的内存有几百 KB。宿主身份（`host`、`host_thread`）、等待用的 `events` 计数和 `KERNEL_PID_HOST_GONE` 属于原来的宿主，不写，读时也丢掉（第 0 版里有）。状态、种类和标志的数值写进了快照，永不重编号。

第 0 版是表的内存原样（魔数 "EKTP"、表版本、大小，然后终端、1024 条记录、1024 个程序），在两种构建里布局不同，`core/snapshot_process_table.c` 把两种都按当时的样子写了下来：

| 表版本 | 构建 | 记录 | 头部 |
| --- | --- | --- | --- |
| 2 | c5f142a 到 0289191 之前 | 104 字节，没有凭据 | reserved、锁、last、reserved |
| 3 | 0289191 起，到第 1 版之前 | 320 字节，带凭据 | flags、锁、last、标准 uid、标准 gid |

更早的（记录 96 字节、c5f142a 之前的）读不了，拒绝："the snapshot's process table (version 0) is damaged: it is not a process table of version 2 or 3"。

**升级规则。** 旧形式缺的东西，取一个新进程在恢复它的 worker 上会得到的值：

- 表版本 2 的记录没有凭据：每个进程和线程得到这个 worker 的 `--user`（Linux 的 `ELFRUN_USER`）给第一个进程的身份，没有 `--user` 时是 root（`kernel_cred_initial`）。
- 表版本 2 的头没有标准用户和 set-ID 设置：取这个 worker 的（`kernel_identity`：`--user` 和 `--allow-setuid`）。
- 有凭据的形式（表版本 3、第 1 版）保留快照里的凭据，worker 的 `--user` 不改变它们。

恢复的线程结束时照样走它的 robust list（`kernel_task_exit`），`get_robust_list` 读得到原来的头；`/proc/PID` 照样显示 exe 和 cmdline。

**实例的共享状态。** 实例的进程都映射同一个 `KernelInstanceShared`（`core/instance.h`）：进程表，loopback 网络的表和它的锁字，以及 DNS 的 fake-ip 表和它的锁字（10-network.md）。快照保存其中的进程表和 fake-ip 表。loopback 表不保存：恢复后的 worker 照常格式化一张新表，只含它自己的 `ELFRUN_PUBLISH` 端口。这是正确的，因为 socket 本来就不跨恢复存在（见下面的 CLOSED），表里原先的每一项都属于已经关闭的 socket；guest 关闭的端口在恢复后可以重新绑定（`tests/linux/snapshot.c` 检查这一点）。

**fake-ip 名字表。** 共享状态里还有 DNS 的 fake-ip 表（10-network.md 的"DNS 策略"）。它和 loopback 表不同，必须保存：guest 的内存里可能留着解析得到的假地址（例如 glibc 或程序自己的缓存），恢复后连接这些地址时，出口处理要能把地址映射回同一个名字。所以表有地址池时写 DNS_MAP 一节：地址池，加上每个名字和它的编号（编号决定 IPv4 和 IPv6 地址）。恢复时要求这个 worker 的 DNS 设置给实例配置了相同的地址池（`KERNEL_DNS_MAP_POOLS` 取得，`KERNEL_DNS_MAP_CONFIGURE` 比较），再用 `KERNEL_DNS_MAP_INSERT` 把每个名字放回原编号；否则拒绝："the guest holds fake-ip addresses: restore it with the DNS setting it ran with (the same fake-ip pools)"。没有 fake-ip 的实例不写这一节。

**挂载。** 每个挂载点按种类和身份记录，恢复时要求新 worker 在同一前缀有同种、同身份的文件系统：

| 文件系统 | 种类 | 身份 | 恢复时 |
| --- | --- | --- | --- |
| `dir_fs` | `dir` | 宿主路径（Windows：`GetFinalPathNameByHandle` 的 UTF-8） | 可重新绑定：`ELFRUN_ROOT`、Windows 的 `--mount /GUEST=DIR` 可以指向别处，包括另一种宿主上的目录 |
| procfs、sysfs、devfs | 各自的名字 | 无 | 总是相同 |
| `/etc/hosts`、`/etc/hostname`、`/etc/resolv.conf`（网络身份的文件挂载，`core/fs/filemount.h`） | `etc-identity` | 文件名 | 内容由 `core/net/identity.h` 生成，各处相同，只需同名 |
| imagefs | `imagefs` | 镜像的 sha256 | 必须是同一个镜像 |
| tmpfs | `tmpfs` | 挂载名（`kernel_tmpfs_attach` 的名字：`/dev/shm`、`/tmp`、`/`） | 内容在 TMPFS 节里，恢复进恢复方同名的 tmpfs（必须是空的），inode 号不变；Linux 和 Windows 的 `/dev/shm` 同名，可以互相迁移 |
| overlayfs（`core/fs/overlayfs.h`） | `overlay` | 各层的种类和身份，上层在前，逗号分隔（如 `dir:/up,dir:/rootfs`） | 每层都可重新绑定时整个 overlay 可重新绑定：Linux worker 的 `ELFRUN_ROOT_UPPER` 覆盖层恢复时照样给 `ELFRUN_ROOT` 和 `ELFRUN_ROOT_UPPER`（可以是别的目录，但内容应当是拍摄时的上层，打开的文件按路径重新打开）；否则身份要相同。有一层不能保存时拍摄被拒绝并说明是哪一层：Windows `--rootfs-writable` 的 tmpfs 上层是 "the overlay's upper layer is a tmpfs, ..."；Windows 的 `--rootfs-upper DIR` 以宿主目录为上层，可以拍，也可以接 Linux 的 overlay |

**打开的文件。** 每个打开文件描述只写一次（多个 fd 共享同一描述时，恢复后仍共享），按种类恢复：

| 种类 | 编号 | 保存 | 恢复 |
| --- | --- | --- | --- |
| PATH | 1 | 挂载表里的路径（`describe_file`）、偏移、打开标志 | 经挂载表重新打开（去掉 `O_CREAT`、`O_EXCL`、`O_TRUNC`），再 seek 回去；已删除的文件（` (deleted)`）拒绝 |
| CLOSED | 2 | 没有快照钩子的 socket，包括 loopback 映射的 socket | 一个读、写、收发、`connect`、`bind`、`getsockname` 都返回 `ECONNRESET`、poll 报告出错的描述：连接不跨恢复存在（10-network.md）。`listen` 和 `accept` 得到 `EOPNOTSUPP`，因为 `core/socket.c` 不把它们转给内核 socket |
| EVENTFD | 3 | 计数值、semaphore 标志、打开标志 | 同值重建 |
| TIMERFD | 4 | 时钟、是否启动、到期时间（guest 时钟上的）、间隔 | 同值重建；因为 guest 单调时钟接得上，到期时间不需要换算 |
| EPOLL | 5 | 每个关注项：目标 FILE 的序号、fd、事件、data | 所有文件建好后再关联 |
| SIGNALFD | 6 | 掩码、打开标志 | 同值重建 |
| PIPE | 7 | 预留给 `core/pipe.c` | 尚未实现 |
| TMPFS | 9 | tmpfs 的文件（有名字或已删除）：挂载名、inode 号、偏移、打开标志 | 按 inode 在恢复出的同名 tmpfs 里打开（`kernel_tmpfs_open_node`）；已删除的文件恢复后仍没有名字，`nlink` 为 0 |
| GENERATED | 8 | 生成的文件（`core/fs/kernfs.c` 的 blob：procfs、sysfs、`/etc` 的身份文件）：打开时生成的文本、偏移、inode、打开标志 | 原样重建，从原来的偏移继续读；和 Linux 不同，打开之后内容不再变化本来就是 blob 的语义 |
| HOST_STREAM | 64 | worker 的哪个标准流（Linux 按 dev/ino 认出 fd 0–2；Windows 按 `GetStdHandle` 打开时的标记）、打开标志 | 绑定到新 worker 自己的标准流 |
| HOST_PIPE | 65 | 管道的键、哪一端、打开标志，以及**管道里尚未读走的字节** | 一对新管道，两端按键配对，字节写回 |

`AF_UNIX` socket 不按 CLOSED 处理：它的队列、对端和传递中的文件在实例的共享内存里（14-unix-sockets.md），恢复成重置的 socket 会悄悄丢掉排队的数据。所以进程持有 `AF_UNIX` socket（包括 `socketpair`）时快照拒绝，消息指明描述符（"descriptor N (socket:[…]) is an AF_UNIX socket: AF_UNIX sockets are not saved"；`tests/linux/run.sh` 的 `snapshot-unix`）。保存它们的计划见 14-unix-sockets.md 第 10 节。

两种宿主种类的记录（`KernelSnapshotHostStream`、`KernelSnapshotHostPipe`）由 core 的 `kernel_snapshot_put/get_host_stream`、`kernel_snapshot_put/get_host_pipe` 读写，所以 Linux 写的能在 Windows 读，反之亦然；宿主只决定怎么认出标准流、怎么读管道里的字节、怎么建新管道。管道的键在 Linux 上是 inode，在 Windows 上是 worker 的 pid 和管道序号（`windows/host_pipe.c`）。Linux 用 `tee()` 把管道内容复制到临时管道再读出，Windows 用 `PeekNamedPipe`，都不动 guest 的管道。其他文件（没有钩子的设备、procfs 的目录等）使快照失败，错误信息给出 fd 号和名字。

core 恢复自己的种类，宿主种类由 worker 交给恢复的 `host_kinds` 表恢复（`host/posix/host_file.c` 的 `host_file_snapshot_kinds`，`windows/host_file.c` 的 `windows_file_snapshot_kinds`）。

## 时钟

guest 的 `CLOCK_MONOTONIC`、`_RAW`、`_COARSE` 和 `CLOCK_BOOTTIME` 等于宿主单调时钟加一个实例级偏移（`core/clock.h`）；`CLOCK_REALTIME` 用宿主的，因为墙上时间各处都一样。偏移平时为零，恢复时设为"快照里的 guest 单调时间 − 新宿主的单调时间"，所以恢复后的单调时钟从拍摄时的值继续走，不会倒退，也不会把停机的时间算进去。

偏移只存在于 guest 时钟这一层，与宿主无关：快照里是 guest 时间，不是哪个宿主的时间，所以从 Linux 到 Windows（`QueryPerformanceCounter`）照样接得上。宿主的取样函数（Linux worker 的 `sample_clock`、`windows/win_hal.c` 的 `windows_sample_clock`）只给宿主时间，由 `linux_clock_operation` 加上偏移。

凡是 guest 能看到的时间都走 `kernel_clock_monotonic_ns`：`clock_gettime`、vDSO 的数据页（`core/vdso.c` 把偏移计入 vvar 的单调时间基准；x86-64 的页由时钟维护者按 guest 时钟刷新，见下）、模拟的 RDTSC（`linux/shadow.c` 的 `read_tsc`）、`/proc/uptime`、timerfd、futex 和带 `TIMER_ABSTIME` 的 `clock_nanosleep`。只有在调用以宿主时钟为准的宿主接口时才用 `kernel_clock_to_host` 换算（Linux worker 的 futex 和绝对睡眠）。

## 冻结：所有线程停在安全点

控制线程（`linux/worker.c` 的 `take_snapshot`）：

1. 取 `KSYS_LOCK_SIGNAL`，调用 `kernel_signal_freeze(&control_task)`，即 `kernel_signal_stop_others(task, KERNEL_STOP_PARK)`。它设 `process->freezing`，此后 `kernel_signal_deliverable` 对每个线程都报告一个 SIGSTOP 位，所以正在睡眠的等待以 `EINTR` 结束，之后经 `GuestAbi.syscall_restart` 重做；正在运行 guest 代码的线程经 `HostThread.interrupt` 被打断，停到安全点。
2. 同一个调用放下锁（`kernel_block_begin`）等所有线程都停下或正在结束：线程停下（`kernel_signal_park`）或离开线程表（`kernel_task_unlink`）时经 `kernel_signal_stop_woken` 叫醒它，每 10 ms 再打断一次还在跑的线程（打断可能早于宿主调用开始睡眠），返回前重新持锁。
3. 线程在两个地方停下（`kernel_signal_park`）：`handle_syscall` 在系统调用退出之后，以及 `safe_point` 在投递信号之后。停下时 guest 寄存器完整地在 `task->regs` 里，线程不持有任何内核锁。
4. 写快照，然后 `kernel_signal_thaw(process)` 放行（`snapshot-exit` 则直接退出）。

**与 `execve` 共用一个原语。** "让本进程的其他线程都离开 guest 代码并等它们做到"只有一份实现，`kernel_signal_stop_others(task, how)`（core/sys_signal.h）：标记线程、经 `HostThread.interrupt` 打断、等待时放锁和重新持锁、10 ms 的再打断、线程停下或离开时的唤醒都在这里。两个调用者只差处置：`execve` 的 `kernel_exec_end_threads` 用 `KERNEL_STOP_END`（标为 `exiting` 并挂 SIGKILL，线程到达内核时结束，等它们离开线程表），快照用 `KERNEL_STOP_PARK`（设 `freezing`，线程停在 `kernel_signal_park` 直到 `kernel_signal_thaw`）。宿主只需提供 `HostThread.interrupt`、在系统调用退出和安全点调用 `kernel_signal_park`、在线程结束时 `kernel_task_unlink`。Windows x64 worker 三者都有：`HostThread.interrupt` 是 `windows_thread_interrupt`（引擎的 kick、线程的中断事件、内核等待），`handle_syscall` 在 `kernel_syscall_exit` 之后、`shadow_safe_point` 在投递信号之后调用 `kernel_signal_park`，所以它的线程可以冻结和放行；`tests/windows/test_thread_stop.c`（Wine 下由 `tests/windows/run.sh` 运行）用真实的 Windows 线程验证：在 guest 代码里计算（经 kick 到安全点）、睡在 `windows_wait_interruptible`、睡在内核等待的线程都停下、冻结期间不动、放行后继续，第二次冻结照样停下，最后 `kernel_exec_end_threads` 用同一原语结束它们。

**拍摄本身也只有一份。** `kernel_snapshot_take(control, save, out)` 取锁、冻结、列出停下的线程（主线程在前）、经 `KernelSnapshotSave.thread_state` 向宿主要每个线程的 TLS 和 `clear_child_tid`，然后写快照，返回时线程仍停着；`kernel_snapshot_resume` 放行。Linux 的 `take_snapshot` 写文件、`fsync`、改名，Windows 的 `take_snapshot` 把字节交给控制管道；`snapshot-exit` 在快照完整之后结束进程。

控制线程有自己的 `KernelTask`（不链入进程），它屏蔽全部信号，用 `read()` 读 FIFO 而不用 stdio：`fork` 前的 `fflush(NULL)` 会等待它正在读的 stdio 流。

没有引入新的系统调用，`core/syscall_table.c` 不需要改。

## 恢复的前提和拒绝

拍摄时拒绝：

- **其他进程。** 进程表里有本进程以外的进程（例如 shell 的后台子进程）时拒绝："the instance has another process (pid N): a snapshot holds one process, alone"。快照只含一个进程。
- **`vfork` 子进程正在运行。**
- **宿主自己的 CPU。** guest 以 `host` 基线运行时拒绝，除非设置 `ELFRUN_SNAPSHOT_SAME_CPU=1`：此时快照只能在 CPU 特性不少于记录的机器上恢复。跨机器请用具名基线（`ELFRUN_CPU=x86-64-v2` 等）。
- 共享文件映射、tmpfs、不能保存的文件（见上）。

恢复时检查：

- guest 架构和页大小相同。
- 记录的 CPU 模型能在这台机器上运行（`guest_cpu_model_check`，引擎能模拟的特性算作有）；指令集强制与否与记录相同。新 worker 照记录的 CPU 模型向 guest 展示 CPUID、auxv 和 `/proc/cpuinfo`。
- 挂载点种类和身份相同（`dir` 和只由 `dir` 组成的 `overlay` 可以换到别的宿主路径），cwd 存在，路径文件能重新打开。恢复的 worker 在 `/` 上没有 overlay 时报 "/ is not a file system of kind overlay here"。
- 快照有 DNS_MAP 一节时，这个 worker 的 fake-ip 地址池与记录的相同（同一个 DNS 设置：Linux worker 的 `ELFRUN_DNS`，Windows worker 的 `--dns`）。
- 每个映射都能回到原地址：`core/mm.h` 的布局规则在所有宿主上相同，所以这一点在 Linux worker 上总是成立。Windows worker 的 guest 地址都在 arena（`MM_ARENA` 起）里，所以位置无关的程序（PIE、动态链接的程序和它的库）都能回到原地址，**固定地址的程序（`ET_EXEC`）不能**：Linux worker 把它放在低地址，Windows worker 把它放在别处再映射（`WindowsLoader.place_fixed`），恢复时报 "a mapping of the snapshot lies outside the guest's window"。

## 跨主机迁移

Linux x86-64 worker 和 Windows x64 worker 写同一种快照，互相恢复。恢复的逻辑只有 core 的一份（`kernel_snapshot_restore`）；每个 worker 只提供宿主原语：在同一地址映射内存（`MmSpace`/`MmHost`，Windows 是 arena 里的 `windows/memory.c`）、用记录的寄存器建线程（`KernelSnapshotRestore.thread` 回调，然后 `x86_shadow_thread_restore`）、重新打开宿主文件（挂载表）、绑定标准流和建管道（宿主文件种类）。

**映射规则**（都在 core：`restore_mount` 和 `KernelSnapshotRestore.remap`）：

| 拍摄时 | 恢复时 | 怎样对上 |
| --- | --- | --- |
| 宿主目录挂载（`dir`，Linux 的 `ELFRUN_ROOT`，Windows 的 `--mount /GUEST=DIR`） | 新 worker 在同一 guest 路径挂的宿主目录 | 按 guest 路径对上，宿主路径来自命令行：`dir` 可重新绑定，记录的宿主路径只出现在错误信息里 |
| 根是 Linux 目录 | Windows 的 pack（`--rootfs`，imagefs） | 种类不同，要显式 `--remap /`（Linux 反过来用 `ELFRUN_SNAPSHOT_REMAP=/`）：此时只要那里有挂载，不比较种类和身份 |
| 根是 Windows pack | Windows 的 pack | 按镜像的 sha256 对上，不需要 remap |
| overlay，上层是宿主目录（Linux 的 `ELFRUN_ROOT_UPPER`） | Windows 的 `--rootfs PACK --rootfs-upper DIR` | overlay 可重新绑定（各层都是 `dir`），任何能保存的 overlay 都接受；上层目录要是拍摄时的那个（或副本） |
| overlay，Windows 上层是目录、下层是 pack | Windows 同样的 overlay | 身份含 pack 的 sha256，要求相同；到 Linux 要 `ELFRUN_SNAPSHOT_REMAP=/` |
| procfs、sysfs、devfs、`/etc` 身份文件 | 新 worker 自己的 | 总是相同 |

Windows worker 的根是宿主目录（`--mount /=DIR`）时没有 `/tmp` 的 tmpfs，和 Linux worker 一样由那个目录提供，路径和 Linux 上一致。两边都有 `/dev/shm` 的 tmpfs，名字相同，所以它的文件跟着快照过去（TMPFS 节）；Windows 的 `/tmp` 和根的 tmpfs（名字 `/tmp`、`/`）在 Linux worker 上没有同名的 tmpfs，恢复时拒绝。

**CPU。** 两个 worker 给恢复同样的宿主 CPU（`guest_cpu_host`）和同一个翻译器描述（`x86_isa_translator`）；core 检查记录的模型能否在这里运行（翻译器能模拟的特性算作有），并给出照记录持有的指令集（`KernelSnapshotRestore.isa`），worker 用 `x86_insn_policy_set_cpu` 装上，guest 看到的仍是记录的模型。跨主机请用具名基线（`--cpu=x86-64-v2`、`ELFRUN_CPU=x86-64-v2`）。信号帧也跟随记录的模型：core 的 `restore_header` 对恢复的进程调用 `kernel_signal_set_cpu`，两个 worker 都不再按自己的 `--cpu`/`ELFRUN_CPU` 或宿主重设，所以拍摄时 guest 正在处理函数里（帧在栈上）也能在另一个宿主上经 `rt_sigreturn` 返回，之后新的信号帧也是同一布局（`tests/migrate/run.sh` 的 `*-signal`，x86-64-v3）。

**fake-ip 名字。** DNS_MAP 一节两边相同：恢复的 worker 要有同样的 DNS 设置（Linux 的 `ELFRUN_EGRESS`/`ELFRUN_DNS`，Windows 的 `--egress`/`--dns`），否则拒绝（`*-names`）。

**共享文件映射。** tmpfs 文件的共享映射（`/dev/shm` 的 `shm_open` 对象）跨宿主恢复成恢复出的文件的视图：Linux 上是 memfd 的映射，Windows 上是 section 的视图（`linux-to-windows-shm`、`windows-to-linux-shm`，同一个 guest 程序 `tests/linux/snapshot.c shm` 在 Linux 上是 `tests/linux/run.sh` 的 `*-snapshot-shm`）。宿主文件的共享映射两个 worker 都在拍摄时拒绝（core 的 `put_memory`："only shared mappings of tmpfs files are saved"），Windows 上这样的映射是文件 section 的视图，同样拒绝，guest 照常运行（`windows-shared-file`，Linux 上是 `tests/linux/run.sh` 的 `snapshot-shared-file`）。

**翻译。** 引擎的翻译不在快照里，也从来不在（快照的节里没有引擎或镜像的数据）。恢复的线程从记录的 RIP 起按需翻译，与新启动的进程相同（两个 worker 都是）。AOT 退役（05-engine.md"AOT 退役"）没有改动快照格式，旧快照照样恢复。

**时钟。** 见"时钟"一节：偏移按新宿主的单调时钟重算，跨宿主照样单调。

**pid 和 tid。** 进程表的每条记录照原编号放回；Windows worker 的线程以 guest tid 为宿主身份（`kernel_ptable_set_host`），主线程即使不是 tid 等于 pid 的那个也保留它的 tid。

**内存。** Windows 以 64 KiB 为分配粒度，恢复时一个映射可能从一个空闲粒度的中间开始（`windows/memory.c` 的 `reserve` 按粒度起点检查是否空闲）。恢复的栈不属于 `windows_mmap` 的保留列表（`windows_allocations_keep`），所以 `execve` 换程序时栈留下，新程序接着用，和正常启动的进程一样。

**演示**（`tests/migrate/run.sh` 自动做这些；`$S` 是一个工作目录，Wine 把 Linux 的 `/` 看成 `Z:\`）：

```sh
# Linux 上拍，Wine 下的 Windows worker 里继续：计数接着数，单调时钟不倒退，pid 和 tid 不变
zig cc -target x86_64-linux-musl -O1 -static -fPIE -pie tests/linux/snapshot.c -o $S/snapshot
ELFRUN_ENGINE=shadow ELFRUN_CPU=x86-64-v2 ELFRUN_CONTROL=$S/ctl elfrun-linux $S/snapshot counter 60 &
echo "snapshot-exit $S/c.snap" > $S/ctl
wine elfrun-engine-test.exe run --mount '/=Z:\' --restore "Z:$(echo $S/c.snap | tr / '\\')"

# 反过来：Windows worker 上拍，Linux worker 里继续
wine elfrun-engine-test.exe run --cpu=x86-64-v2 --control demo --mount '/=Z:\' 'Z:\...\snapshot' counter 60 &
wine elfrun-engine-test.exe control demo snapshot-exit 'Z:\...\w.snap'
elfrun-linux --restore $S/w.snap

# Alpine 的 busybox sh：Linux 上 overlay 根（目录上层），Windows 上同一个根的 pack 加同一个上层目录
ELFRUN_ENGINE=shadow ELFRUN_CPU=x86-64-v2 ELFRUN_CONTROL=$S/ctl ELFRUN_ROOT=$ALPINE ELFRUN_ROOT_UPPER=$S/upper \
    elfrun-linux /bin/busybox sh -c '...' &
echo "snapshot-exit $S/a.snap" > $S/ctl
python3 -c '...pack_rootfs...' $ALPINE $S/alpine.bin        # windows/build.py 的 pack_rootfs
wine elfrun-engine-test.exe run --rootfs 'Z:\...\alpine.bin' --rootfs-upper 'Z:\...\upper' --restore 'Z:\...\a.snap'
# 根是 Linux 目录、恢复到 pack 而不要上层：--rootfs 'Z:\...\alpine.bin' --remap /
```

`elfrun-engine-test.exe` 是不进 AppContainer 的构建（`windows/build_x86_64.sh --engine-test`），因为 Wine 没有 AppContainer；真实 Windows 上用 `elfrun.exe`，同样的参数。

**fork。** `windows/fork.c` 的 fork 本质上也是快照（父进程写匿名 section，子进程在同样的地址上重建），以后可以改用这里的流：写者和读者、寄存器编码、core 的文件种类（eventfd、timerfd、epoll、signalfd 今天在 fork 子进程里是关闭的，见 90-known-defects.md）、进程表一节。内存部分不能直接复用：fork 要共享或复制页，而不是写出内容。今天恢复的进程能 fork：子进程收到时钟偏移和 brk 起点（`ForkProcess`）。

**vDSO 的时钟页。** x86-64 的 vDSO（第 1 版起）的 `clock_gettime`、`gettimeofday`、`time`、`clock_getres` 读数据页，不进内核：页上是 guest 的 RDTSC 在翻译代码里读到的计数器（策略 run 且宿主 TSC 可信时是宿主 TSC，emulate 时是模拟的计数器，forbid 时页不开）和把它换成 guest 单调时间、实时时间的参数。worker 在 guest 的系统调用入口刷新它（`guest_vdso_clock_tick`，`core/vdso.h`），参数里含实例的时钟偏移。拍摄时 `kernel_snapshot_take` 先把页关掉（`enabled` 为 0，`guest_vdso_clock_suspend`）再写快照，所以快照里的页是关着的：不管哪个构建、哪个宿主恢复，guest 的时钟先走系统调用，得到按新宿主重算偏移的 guest 时间；本构建恢复时按 PROCESS 记下的基址和版本重新维护这一页（`guest_vdso_clock_attach`），在新宿主上测出计数器的速率后再打开。不认识的版本不维护，页一直关着。

## 兼容

快照要在 vmia 的版本之间保持可用。规则：

1. **新读旧。** 较新的 vmia 恢复较旧的 vmia 写的快照。反过来不承诺：旧构建遇到它不认识的必需节、比它新的节版本或文件记录版本时拒绝，并说明是哪一节。
2. **不存与构建相关的内存映像。** 每一节逐字段写，带版本（见"流格式"）。版本变化时，读者把旧形式升级成当前的，缺的东西取新进程在恢复它的 worker 上会得到的值（如进程表的升级规则）。不许把结构体的内存直接写进快照，也不许写依赖宿主的值（宿主指针、句柄、宿主 pid、宿主字节序）。
3. **guest 看得到的接口冻结并带版本。** 快照把 guest 的内存原样带走，所以 guest 已经读到、存进自己内存的东西，恢复它的构建必须照样提供：
   - vDSO：页里的代码和符号（存根的位置、导出的函数）、数据页（`VdsoClockData`）的布局。快照保存的是写它的构建建的那一页，恢复的构建在同样的偏移找存根（`guest_vdso_trap`、`guest_vdso_arm64_sigreturn`）并写数据页（`guest_vdso_set_clock`、x86-64 的时钟维护者）。`core/vdso.c` 用静态断言钉住这些偏移。页带版本（`VDSO_VERSION`，`core/vdso.h` 列出各版本的含义）：数据页的 `version` 字（第 0 版是保留字，为 0），PROCESS 末尾记下 worker 维护的页的基址和版本；恢复的构建只维护它认识的版本的页。第 1 版加了 x86-64 读数据页的快速时钟，代码放在存根之后（`X86_CLOCK_BYTES`），存根的位置不变；页在快照里是关着的（见"时钟"），所以旧构建恢复新快照时 guest 的时钟照样走存根。
   - auxv 的值：由记录的 CPU 模型和凭据决定（HEADER、进程表），恢复的构建照记录展示。
   - `/proc` 的格式：guest 可能已经解析过并缓存。
   - 信号帧：布局由记录的 CPU 模型决定（见"线程"）；寄存器记录自带格式号（x86-64 和 aarch64 都是格式 1）。
   改变这些接口中的任何一个，都要带版本，并让恢复的构建按快照记录的版本提供旧的。尚未冻结的部分列在 90-known-defects.md 的"快照：guest 看得到的接口"。
4. **记录只在末尾增长。** 节和嵌套记录加字段时只能加在末尾（见"流格式"），这种增长不升版本：旧读者读完自己认识的字段就停，新读者用 `snapshot_more` 判断后面的字段在不在，不在时取恢复它的 worker 上新进程会得到的值。字段的含义、单位或顺序变了，或者中间插了字段，都不是增长，要升该节（或该文件种类）的版本。
5. **页大小是 guest ABI 的常量，随 guest 的指令集，不随宿主。** x86-64 guest 是 4 KiB（Linux x86-64 只有这一种，程序普遍写死 4096），aarch64 guest 是 16 KiB（Linux arm64 允许 4K、16K、64K；选 16K 是因为每个宿主都给得出）。值在 `GuestAbi.page_size`（`abi/*/signal_frame.c`），每个 worker 照抄给 `GuestMemory.page_size`，HEADER 记下它，恢复时不同就拒绝。
   - 宿主能不能运行某种 guest，只看它的页能否拼成 guest 的页（`guest_abi_check_host_page`：宿主页整除 guest 页，每个 guest 页由整数个宿主页组成，一起映射、取消和改权限）。所以快照能去的地方由 guest 决定：aarch64 guest（16K）在 4K 和 16K 的宿主上都能恢复；x86-64 guest（4K）在 16K 宿主（Apple Silicon）上不行。
   - 将来跨指令集翻译要在 16K 宿主上运行 x86-64 guest，必须在软件里给出 4 KiB 的语义（一个宿主页里权限不同的几个 guest 页由翻译器处理），而不是改 guest 的页大小。
   - 将来某个后端（例如虚拟化后端）能给同一指令集另一种页大小时，那是另一种 guest ABI：页大小照样写进 HEADER，恢复它的宿主给不出就拒绝。任何构建都不许在恢复时悄悄换页大小。
6. **测试。** 黄金快照（下一节）由 check_build 的 R 检查。

改一节的格式时：在 `core/snapshot.c` 的 `sections[]` 里升它的版本，读者保留旧版本的分支，`tests/core` 里加旧形式的读取测试，并用 `tests/snapshot-compat/add.sh` 加一个新构建写的黄金快照。改一种文件记录时同样升 `KernelSnapshotFileKind.version`。

## 黄金快照

`tests/snapshot-compat/` 里每个目录是一个条目，由某个构建的某个 worker 拍下的 `tests/linux/snapshot.c` guest：

- `manifest`：哪个提交（`commit`）、哪个 worker 写的（`writer`）、CPU 基线（`cpu`，总是 `x86-64-v2`）、guest 的模式和参数（`guest`），恢复要给的设置（`go`、`egress`、`dns`），以及由哪些 worker 恢复（`restore`）。
- `snapshot.gz`：快照，gzip 压缩后约 45 KB。
- `expected.out`：恢复后 guest 的标准输出，逐行。

`tests/snapshot-compat/run.sh --linux W [--windows W] OUT` 用当前构建恢复每个条目（Linux worker，以及条目允许时 Wine 下的 Windows x64 影子 worker），要求输出与 `expected.out` 完全相同。每次恢复都给 `--user 4242:4242`：带凭据的快照显示它自己的身份（`user 0 0`），凭据之前的构建（表版本 2）写的显示 worker 的（`user 4242 4242`），这就检查了升级规则。check_build 的 R 在 M 之后运行，用 M 建好的两个 worker，几秒内完成。

条目：

| 条目 | 写它的构建 | 写它的 worker | 进程表 |
| --- | --- | --- | --- |
| `27c2880-linux-counter`、`27c2880-linux-state` | 27c2880（0289191 之前） | Linux | 第 0 版，表版本 2 |
| `27c2880-windows-counter` | 27c2880 | Wine 下的 Windows | 第 0 版，表版本 2 |
| `f480f35-linux-counter` | f480f35 | Linux | 第 0 版，表版本 3 |
| `f480f35-windows-state` | f480f35 | Wine 下的 Windows | 第 0 版，表版本 3 |
| `0969e86-linux-counter`、`-linux-state`、`-linux-names` | 0969e86（第一个带版本的构建） | Linux | 第 1 版 |
| `0969e86-windows-counter`、`-windows-state` | 0969e86 | Wine 下的 Windows | 第 1 版 |
| `7198e11-linux-shm` | 7198e11（第一个带 TMPFS 节的构建） | Linux | 第 1 版；`/dev/shm` 的文件（TMPFS 节）、打开的 tmpfs 文件（文件种类 TMPFS）和 tmpfs 文件的共享映射（REGION 的 `REGION_TMPFS_FILE`） |

所有条目都由 Linux worker 和 Wine 下的 Windows worker 恢复，共 22 次。

**加一个条目**（发布时，以及改了某节或某种文件记录格式的提交里）：

```sh
# 当前树（runtime/ 要先提交）：建两个 worker，Linux 上拍
ZIG=... WINEPREFIX=... sh tests/snapshot-compat/add.sh "$(git rev-parse --short HEAD)-linux-counter" counter 30
# Windows worker 上拍
sh tests/snapshot-compat/add.sh --writer windows "$(git rev-parse --short HEAD)-windows-state" state
# 旧构建：在临时 worktree 里建好它的 worker 再交给 add.sh
git worktree add --detach /tmp/old 27c2880
sh /tmp/old/runtime/linux/build.sh /tmp/old-linux
sh tests/snapshot-compat/add.sh --linux /tmp/old-linux/elfrun-linux --commit 27c2880 \
    --expect-user "4242 4242" 27c2880-linux-counter counter 30
```

`add.sh` 用 `x86-64-v2` 跑 guest，等到 `count 10`（counter、names）或 `ready`（state、shm）时 `snapshot-exit`，再用同一构建的 worker 恢复一次得到 `expected.out`。选项：`--expect-user "UID GID"` 改写 `user` 一行（凭据之前的构建要给 `"4242 4242"`）；`--guest SOURCE` 用旧提交自己的 `tests/linux/snapshot.c`（旧构建做不到的模式，如 signalfd）；`--restore` 只让某些 worker 恢复；`--expected-by linux` 用同一构建的 Linux worker 得到 `expected.out`（修复 `windows/dir_fs.c` 的卷根问题之前的 Windows worker 恢复不了 cwd 为 `/` 的快照）。guest 按路径找的文件放在 `/tmp/vmia-snapshot-compat`，两边的 guest 路径相同（只用小写名字，见"Windows：宿主目录里的名字"）。条目只加不改：一个条目失败说明当前构建破坏了兼容，要修读者，不能重写条目。

## aarch64

aarch64 guest 用同一种流（`GuestAbi.context_encode` 的 aarch64 记录：x0..x30、sp、pc、NZCV、FPCR、FPSR、v0..v31），拍摄、恢复和冻结走与 x86-64 相同的 core 路径。各层：

**引擎。** guest pc 不在线程状态里，只有一个主人：跳板把它作为参数交给 C（异步信号、系统调用、陷入），C 返回要继续的 pc。`engine/shadow/aarch64.h` 提供：

- `aarch64_shadow_thread_restore`：把一个线程记录解码进 `AArch64ThreadState`（虚拟化的 x18、x26..x28 在 `virt_x`，其余在 `saved_*`），给出继续的 pc，设 TLS。对应 x86 的 `x86_shadow_thread_restore`。
- `aarch64_shadow_safe_point`：安全点。在 `KSYS_LOCK_SIGNAL` 下投递信号（`kernel_signal_deliver`），再 `kernel_signal_park`，寄存器在 `task->regs` 里；两个 aarch64 worker 的 `aarch64_shadow_handle_async_signal` 都调用它，所以冻结时线程停在这里。

**安全点和 kick。** 复用异步信号的机制：把线程的宿主 pc 改到 `aarch64_shadow_async_signal_trampoline`，`FN_TRAP_ARG` 设为 guest pc。只在宿主 pc 恰好是某条 guest 指令翻译的起点时改道（`arch/aarch64/shadow_emit.c` 的 `aarch64_shadow_guest_pc_exact`，在页的 `offset_map` 上二分），否则让线程再跑一会儿再试，所以 guest 状态总是完整的。macOS 在信号处理函数里改道（`interrupt_guest`）；Windows ARM64 的 `kick_thread` 用 `SuspendThread`、`GetThreadContext`、`SetThreadContext`、`ResumeThread`，与 x64 的 `kick_thread` 相同的骨架，pc 不在翻译中时最多重试 200 次，不在代码区里则不改道（线程在宿主调用里，会在系统调用退出处停下）。

**锁。** 两个 aarch64 worker 自己加锁（`KERNEL_LOCKS_HOST`），core 的锁类是空的。冻结者必须持有 worker 的锁，并在等待线程停下时放开它，否则停在系统调用退出处的线程永远拿不到锁。为此 `KernelLocks.host` 是 worker 的锁（`KernelBlockHooks`），`kernel_lock_host(task)` 取它并记为 `KERNEL_HELD_HOST`（与 `big` 同一级），`kernel_block_begin` 照常放开、等完重新取得。`kernel_snapshot_take` 在取 `KSYS_LOCK_SIGNAL` 之后调用它；其他锁模式下它什么也不做。

**Windows ARM64 worker。** 现在有线程表（`KernelProcess.tasks`，clone 时 `kernel_task_link`，线程结束时 `kernel_task_unlink`）、`HostThread.interrupt`（`windows_threads_set_kick(kick_thread)`）、系统调用退出处的停驻、控制通道（`--control`）和 `--restore`。进程级的拍摄和恢复与 x64 worker 共用 `windows/snapshot.c`：`windows_snapshot_control`（控制线程、`take_snapshot`、`snapshot-exit`）和 `windows_snapshot_restore`（映射文件、宿主 CPU、`kernel_snapshot_restore`、brk、栈、程序路径）。两个 worker 只各自提供线程的建立（`restore_thread` 调用各自引擎的 `*_thread_restore`）和翻译器描述（`x86_isa_translator`、`aarch64_isa_translator`）。这个 worker 没有实例和进程表，pid、tid 照快照保留。从低地址窗口运行的固定地址程序（`fixed_bias`）不能恢复，拒绝。

**macOS worker。** 安全点和系统调用退出处的停驻已经接上（同一个 `aarch64_shadow_safe_point`），但还没有控制通道和 `--restore`：guest 内存不在 `core/mm.h` 的 `MmSpace` 上（由宿主选地址），跨宿主恢复回不到原地址；入口要改 `macos/worker.c`。见“尚缺”。

**测试。**

| 测试 | 内容 |
| --- | --- |
| `tests/core/snapshot_freeze.h`，`test_snapshot_freeze_x86_64.c`、`test_snapshot_freeze_aarch64.c` | 同一个场景，按架构编译两次：HOST 锁模式（worker 锁作 `KernelLocks.host`），三个线程在“guest 代码”里跑，控制线程经 `kernel_lock_host`、`kernel_signal_freeze` 冻结，检查每个线程停住、寄存器经线程记录往返不变、冻结期间不动、放行后继续，再冻结一次。aarch64 版本让线程停在 `aarch64_shadow_safe_point`，并让记录经 `aarch64_shadow_thread_restore` 进出引擎状态，逐字节相同；还检查损坏的记录被拒绝 |
| `tests/arch/aarch64/guest_safe_point.c`（qemu） | 真正翻译的 guest 循环被 `SIGALRM` 打断，经 `aarch64_shadow_guest_pc_exact` 改道到异步信号跳板；检查安全点处寄存器完整、在那里改的寄存器生效、循环之后照常走到 `svc` |
| `tests/arch/aarch64/test_insn_isa.c` | CPU 模型和翻译器检查（已有） |

**未在真机上验证。** Windows ARM64 和 macOS 上的运行时行为都只经过编译（check_build 的 B、D、G、H）：ARM64 上的 `SuspendThread`/`SetThreadContext` 改道、控制通道和 `--restore`、macOS 的信号改道和停驻、aarch64 guest 在 Windows ARM64 和 macOS 之间的迁移（macOS 一侧尚未接入）。x86-64 一侧（`tests/linux` 的 snapshot、`tests/migrate`）照旧通过。

## 尚缺

| 缺口 | 现状 |
| --- | --- |
| 多进程 | 只保存一个进程；有子进程时拒绝 |
| 相对睡眠和超时 | `nanosleep`、`poll`/`epoll_wait` 的超时被冻结打断后按原时长重新开始 |
| CPU 时间时钟 | `CLOCK_PROCESS_CPUTIME_ID`、`CLOCK_THREAD_CPUTIME_ID` 恢复后从零开始 |
| 原生 RDTSC | 只有模拟的 RDTSC 跟随 guest 时钟；在宿主上原生执行的 RDTSC 不受偏移影响 |
| tmpfs | 整棵树和内容都进快照（TMPFS 节），只能恢复进空的同名 tmpfs；只映射着、已关闭并删除的文件找不到，拍摄失败；FIFO 的管道内容、socket 节点上的连接不保存（见 90-known-defects.md 的 tmpfs 各行） |
| overlay 的上层 | 不随快照保存，恢复的 worker 要拿到同一个上层目录（或它的副本）；拍摄后上层再被改动，恢复的进程看到的是改动后的内容 |
| 宿主管道的内容 | Linux 用 `tee()`，Windows 用 `PeekNamedPipe`；macOS 没有 |
| 文件映射 | 宿主文件的共享映射拒绝（tmpfs 文件的共享映射保存）；私有文件映射恢复成匿名内存（之后 `/proc/self/maps` 不再显示文件名） |
| 没有钩子的文件 | procfs 的目录列表、没有钩子的设备：拍摄失败，错误信息给出 fd 号和名字 |
| loopback 上的连接和监听 | 都变成 CLOSED；监听的端口要 guest 自己重新绑定 |
| `core/pipe.c` 的管道 | 种类已预留，尚未实现 |
| 其他线程状态 | 间隔定时器（`setitimer`、POSIX 定时器）不保存（robust list 的头在进程表里，随表保存和恢复）；rlimit（fd 上限除外）取新 worker 的；凭据在进程表里，随表恢复 |
| aarch64 的共享翻译层 | 两个 aarch64 worker 的引擎核心各有一份，与 x86 的对照和共享计划见 16-shared-translation-layer.md |
| 其他 worker | Linux x86-64 和 Windows x64 影子 worker 互相迁移；Windows ARM64 worker 能拍和恢复（见“aarch64”，未在真机验证），固定地址程序除外；macOS worker 只有安全点和停驻，没有控制通道和 `--restore`，guest 内存要先改到 `core/mm.h` 的 `MmSpace` 上（`macos/fixed_native.c`、`macos/worker.c`）才能与 Windows ARM64 互相迁移；静态配置的 x64 worker（非影子引擎）不能拍也不能恢复：它的线程在 guest 代码里时停不下来，也不能从任意指令开始 |
| Windows：固定地址程序 | `ET_EXEC` 的映射在 arena 之外，恢复被拒绝；用 PIE |
| Windows：共享映射 | 共享匿名映射恢复成页文件 section 的视图；Linux 上 `MAP_FIXED` 放进共享映射粒度里的私有映射在 Windows 上放不下，恢复失败（见"内存"） |
| Windows：恢复后的库列表 | 恢复的镜像没有"整体映射的库"列表（`WindowsImage.mapped`）：库的页都是匿名内存。拍摄时正在 `dlopen` 中途（已整体映射、还没逐段 `MAP_FIXED`）的库，恢复后的逐段映射找不到它，`dlopen` 失败 |
| Windows：宿主目录里的名字 | Windows 的 `dir_fs` 把 Windows 文件系统不能原样存放的 guest 名字编码后再用（`core/namecodec.h`：大写字母、保留字符、设备名等），而 Linux 的目录照原样存放。所以 Linux 上以宿主目录为根时用大写名字建的文件、目录（如 check_build 的输出目录 `OUT/M`），迁到 Windows worker 后在同一 guest 路径上找不到（`ENOENT`），反之亦然；恢复时 cwd 或打开的路径文件在这样的路径下则恢复失败。只用小写 ASCII 名字的路径两边相同（`tests/migrate/run.sh` 把 guest 按路径找的文件放在 `/tmp/vmia-migrate-PID`）；pack（imagefs）里的文件两边相同 |
| Windows：符号链接 | Windows 的 `dir_fs` 没有符号链接：以宿主目录为根时，经符号链接的路径（如 Alpine 的 `/bin/sh`）打不开，用 pack 或 `/bin/busybox` |
