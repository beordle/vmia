# 快照和恢复

目的：把一个运行中的 guest 进程写成一个与宿主无关的文件，之后在同一台或另一台机器上的新 worker 里从停下的地方继续运行。guest 看不出自己被停过：寄存器、内存、打开的文件、信号状态、pid 和 tid、单调时钟都接得上。

代码：`core/snapshot.{h,c}`（流格式、保存和恢复的全部逻辑）、`core/clock.{h,c}`（guest 时钟）、`core/sys_signal.c` 的 `kernel_signal_stop_others`（与 `execve` 共用的停线程原语）和它之上的 `kernel_signal_freeze`、`kernel_signal_park`、`kernel_signal_thaw`（冻结）、`abi/*/signal_frame.c` 的 `context_encode`/`context_decode`（寄存器记录）、各文件对象的 `KernelFileOps.snapshot` 和各文件系统的 `KernelFsOps.snapshot`，以及 Linux worker 里的接线（`linux/worker.c` 的"Snapshots"一节）。测试：`tests/core/test_snapshot.c`（流）、`tests/core/test_process_table.c`（进程表的字节往返）、`tests/linux/run.sh` 的快照部分（端到端，`tests/linux/snapshot.c`）、`tests/windows/test_thread_stop.c`（Windows 线程的冻结和放行）。

## 用法

```sh
ELFRUN_CPU=x86-64-v3 ELFRUN_CONTROL=/run/app.ctl elfrun-linux ./app &
echo "snapshot /var/app.snap" > /run/app.ctl        # 进程继续运行
echo "snapshot-exit /var/app.snap" > /run/app.ctl   # 写完后进程以状态 0 结束
elfrun-linux --restore /var/app.snap                  # 在新的 worker 里继续
```

- `ELFRUN_CONTROL` 指定一个 FIFO（不存在时 worker 创建），worker 的控制线程按行读取命令。快照先写到 `FILE.partial`，`fsync` 后改名为 `FILE`，所以看到 `FILE` 就说明快照已经完整。
- 拍不了快照时（见"拒绝"），stderr 给出 `elfrun-linux: no snapshot: 原因`，进程照常运行。
- 恢复时，标准流、根目录（`ELFRUN_ROOT`）和宿主 CPU 用新 worker 自己的；其余全部来自快照。恢复后的进程同样接受 `ELFRUN_CONTROL`，可以再拍。

## 流格式

流里没有宿主指针、句柄或宿主路径，所有数字都是小端序。

```
"VMIASNAP"  u32 format(=1)  u32 0
{ u32 type, u32 flags, u64 length, payload[length] } ...
{ type = END }
```

- **向前兼容。** 读者跳过不认识的节；如果节带 `SNAPSHOT_REQUIRED` 标志，读者就拒绝整个快照。记录可以在末尾增长，读者只读自己认识的字段，忽略后面的字节。所以新版本的写者可以加节、加字段而不改格式号；格式号只在旧读者会读错时才改。节类型和文件种类的编号都写进了快照，永不重排。
- **写者**（`SnapshotWriter`）先把一节的负载放进缓冲，节结束时一次送给 `emit`；`snapshot_cancel` 丢弃正在写的节。**读者**（`SnapshotReader`）读过负载末尾时返回零并置 `error`，所以截断的快照不会被当作完整的。

| 节 | 编号 | 内容 |
| --- | --- | --- |
| HEADER | 1 | guest 架构、guest 页大小、CPU 模型（`GuestCpuModel`：格式、架构、基线、特性字）、指令集是否强制执行（`X86IsaPolicy.enforced`） |
| CLOCK | 2 | 拍摄时 guest 的单调时间和实时时间 |
| REGION | 3 | 一个映射：起点、大小、权限 |
| PAGES | 4 | 一段页的内容（最多 64 页一节）；不在任何一段里的页为零 |
| PROCESS | 5 | pid、vDSO 的 sigreturn 地址、信号处置表、进程级待决信号、umask、cwd、brk、comm、exe、cmdline、fd 软上限 |
| PROCESS_TABLE | 6 | 实例的进程表（`core/process_table.h`）原样的字节，锁字清零；必需节 |
| MOUNT | 7 | 一个挂载点：前缀、文件系统种类、身份 |
| FILE | 8 | 一个打开文件描述：种类和该种类的记录 |
| DESCRIPTOR | 9 | 一个 fd：编号、指向哪个 FILE、`FD_CLOEXEC` |
| THREAD | 10 | 一个线程：tid、TLS、`clear_child_tid`、寄存器记录、信号掩码、备用栈、线程级待决信号 |
| DNS_MAP | 11 | 实例的 fake-ip 名字表（`core/net/dns_map.h`）：两个地址池，然后每个名字的编号和名字，以编号 0 结尾；只在表有地址池时写；必需节 |

保存顺序：HEADER、CLOCK、REGION/PAGES、PROCESS、PROCESS_TABLE、DNS_MAP、MOUNT、FILE、DESCRIPTOR、THREAD、END。恢复时按依赖顺序处理：内存先以可写方式映射并填入内容，最后才设成记录的权限；文件全部建好后再处理 epoll 之类引用其他文件的对象（`link`）。

## 保存什么

**内存。** 每个映射写一个 REGION。内容只写碰过且不全为零的页：Linux worker 用 `/proc/self/pagemap` 判断哪些页从未碰过（`linux_memory_untouched`，第 62、63 位），这些页和全零页都不写。保存时暂时给不可读的页加上读权限。私有文件映射按内容保存，恢复成匿名内存；**共享文件映射会被拒绝**。

**线程。** 寄存器按 guest 架构自己的布局编码（`GuestAbi.context_encode`）。x86-64 记录（格式 1）包含通用寄存器、一个特性字、512 字节的传统 FXSAVE 区，以及 XSAVE 的 2、5、6、7 号分量（AVX、AVX-512），分量位置按 CPUID 0xd 决定。aarch64 有自己的记录格式。guest 栈上未返回的信号帧随内存保存；帧的布局由记录的 CPU 模型决定（`kernel_signal_set_cpu`，恢复时按记录重设），具名基线的帧用标准格式的分量位置，所以在另一台宿主上 `rt_sigreturn` 读得回来。另外保存信号掩码、线程级待决信号（含 `siginfo`，按原顺序重新排队）、备用栈、TLS（`fs` 基址）和 `clear_child_tid`。引擎的翻译不保存：新宿主会重新翻译（AOT 缓存里已有的直接加载）。

**进程。** 信号处置、进程级待决信号、cwd、umask、brk、comm、exe、cmdline、fd 软上限。

**进程表和身份。** guest 的 pid 和 tid 是进程表的编号（07-instance.md 7.5），从 1 开始。表本身是一块无指针、固定大小的内存，它的字节就是快照：恢复时 `kernel_ptable_check` 检查版本，然后原样拷回，进程保留原来的 pid，每个线程保留原来的 tid。worker 启动每个线程时用 `kernel_ptable_set_host` 告诉表新的宿主身份。

**实例的共享状态。** 实例的进程都映射同一个 `KernelInstanceShared`（`core/instance.h`）：进程表，loopback 网络的表和它的锁字，以及 DNS 的 fake-ip 表和它的锁字（10-network.md）。快照保存其中的进程表和 fake-ip 表。loopback 表不保存：恢复后的 worker 照常格式化一张新表，只含它自己的 `ELFRUN_PUBLISH` 端口。这是正确的，因为 socket 本来就不跨恢复存在（见下面的 CLOSED），表里原先的每一项都属于已经关闭的 socket；guest 关闭的端口在恢复后可以重新绑定（`tests/linux/snapshot.c` 检查这一点）。

**fake-ip 名字表。** 共享状态里还有 DNS 的 fake-ip 表（10-network.md 的"DNS 策略"）。它和 loopback 表不同，必须保存：guest 的内存里可能留着解析得到的假地址（例如 glibc 或程序自己的缓存），恢复后连接这些地址时，出口处理要能把地址映射回同一个名字。所以表有地址池时写 DNS_MAP 一节：地址池，加上每个名字和它的编号（编号决定 IPv4 和 IPv6 地址）。恢复时要求这个 worker 的 DNS 设置给实例配置了相同的地址池（`KERNEL_DNS_MAP_POOLS` 取得，`KERNEL_DNS_MAP_CONFIGURE` 比较），再用 `KERNEL_DNS_MAP_INSERT` 把每个名字放回原编号；否则拒绝："the guest holds fake-ip addresses: restore it with the DNS setting it ran with (the same fake-ip pools)"。没有 fake-ip 的实例不写这一节。

**挂载。** 每个挂载点按种类和身份记录，恢复时要求新 worker 在同一前缀有同种、同身份的文件系统：

| 文件系统 | 种类 | 身份 | 恢复时 |
| --- | --- | --- | --- |
| `dir_fs` | `dir` | 宿主路径 | 可重新绑定：`ELFRUN_ROOT` 可以指向别处 |
| procfs、sysfs、devfs | 各自的名字 | 无 | 总是相同 |
| `/etc/hosts`、`/etc/hostname`、`/etc/resolv.conf`（网络身份的文件挂载，`core/fs/filemount.h`） | `etc-identity` | 文件名 | 内容由 `core/net/identity.h` 生成，各处相同，只需同名 |
| imagefs | `imagefs` | 镜像的 sha256 | 必须是同一个镜像 |
| tmpfs | `tmpfs` | — | 内容只在进程内存里，**拍摄被拒绝**："a tmpfs, whose files only this process's memory holds" |
| overlayfs（`core/fs/overlayfs.h`） | `overlay` | 各层的种类和身份，上层在前，逗号分隔（如 `dir:/up,dir:/rootfs`） | 每层都可重新绑定时整个 overlay 可重新绑定：Linux worker 的 `ELFRUN_ROOT_UPPER` 覆盖层恢复时照样给 `ELFRUN_ROOT` 和 `ELFRUN_ROOT_UPPER`（可以是别的目录，但内容应当是拍摄时的上层，打开的文件按路径重新打开）；否则身份要相同。有一层不能保存时拍摄被拒绝并说明是哪一层：Windows `--rootfs-writable` 的 tmpfs 上层是 "the overlay's upper layer is a tmpfs, ..." |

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
| GENERATED | 8 | 生成的文件（`core/fs/kernfs.c` 的 blob：procfs、sysfs、`/etc` 的身份文件）：打开时生成的文本、偏移、inode、打开标志 | 原样重建，从原来的偏移继续读；和 Linux 不同，打开之后内容不再变化本来就是 blob 的语义 |
| HOST_STREAM | 64 | worker 的哪个标准流（按 dev/ino 认出 fd 0–2）、打开标志 | 绑定到新 worker 自己的标准流 |
| HOST_PIPE | 65 | 宿主管道的 inode、哪一端、打开标志，以及**管道里尚未读走的字节** | 一对新管道，两端按 inode 配对，字节写回 |

`AF_UNIX` socket 不按 CLOSED 处理：它的队列、对端和传递中的文件在实例的共享内存里（14-unix-sockets.md），恢复成重置的 socket 会悄悄丢掉排队的数据。所以进程持有 `AF_UNIX` socket（包括 `socketpair`）时快照拒绝，消息指明描述符（"descriptor N (socket:[…]) is an AF_UNIX socket: AF_UNIX sockets are not saved"；`tests/linux/run.sh` 的 `snapshot-unix`）。保存它们的计划见 14-unix-sockets.md 第 10 节。

宿主管道的内容用 `tee()` 复制到一个临时管道再读出，不会动 guest 的管道。其他文件（没有钩子的设备、procfs 的目录等）使快照失败，错误信息给出 fd 号和名字。

core 恢复自己的种类，宿主种类由 worker 交给恢复的 `host_kinds` 表（`host/posix/host_file.c` 的 `host_file_snapshot_kinds`）恢复。

## 时钟

guest 的 `CLOCK_MONOTONIC`、`_RAW`、`_COARSE` 和 `CLOCK_BOOTTIME` 等于宿主单调时钟加一个实例级偏移（`core/clock.h`）；`CLOCK_REALTIME` 用宿主的，因为墙上时间各处都一样。偏移平时为零，恢复时设为"快照里的 guest 单调时间 − 新宿主的单调时间"，所以恢复后的单调时钟从拍摄时的值继续走，不会倒退，也不会把停机的时间算进去。

凡是 guest 能看到的时间都走 `kernel_clock_monotonic_ns`：`clock_gettime`、vDSO 的数据页（`core/vdso.c` 把偏移计入 vvar 的单调时间基准）、模拟的 RDTSC（`linux/shadow.c` 的 `read_tsc`）、`/proc/uptime`、timerfd、futex 和带 `TIMER_ABSTIME` 的 `clock_nanosleep`。只有在调用以宿主时钟为准的宿主接口时才用 `kernel_clock_to_host` 换算（Linux worker 的 futex 和绝对睡眠）。

## 冻结：所有线程停在安全点

控制线程（`linux/worker.c` 的 `take_snapshot`）：

1. 取 `KSYS_LOCK_SIGNAL`，调用 `kernel_signal_freeze(&control_task)`，即 `kernel_signal_stop_others(task, KERNEL_STOP_PARK)`。它设 `process->freezing`，此后 `kernel_signal_deliverable` 对每个线程都报告一个 SIGSTOP 位，所以正在睡眠的等待以 `EINTR` 结束，之后经 `GuestAbi.syscall_restart` 重做；正在运行 guest 代码的线程经 `HostThread.interrupt` 被打断，停到安全点。
2. 同一个调用放下锁（`kernel_block_begin`）等所有线程都停下或正在结束：线程停下（`kernel_signal_park`）或离开线程表（`kernel_task_unlink`）时经 `kernel_signal_stop_woken` 叫醒它，每 10 ms 再打断一次还在跑的线程（打断可能早于宿主调用开始睡眠），返回前重新持锁。
3. 线程在两个地方停下（`kernel_signal_park`）：`handle_syscall` 在系统调用退出之后，以及 `safe_point` 在投递信号之后。停下时 guest 寄存器完整地在 `task->regs` 里，线程不持有任何内核锁。
4. 写快照，然后 `kernel_signal_thaw(process)` 放行（`snapshot-exit` 则直接退出）。

**与 `execve` 共用一个原语。** "让本进程的其他线程都离开 guest 代码并等它们做到"只有一份实现，`kernel_signal_stop_others(task, how)`（core/sys_signal.h）：标记线程、经 `HostThread.interrupt` 打断、等待时放锁和重新持锁、10 ms 的再打断、线程停下或离开时的唤醒都在这里。两个调用者只差处置：`execve` 的 `kernel_exec_end_threads` 用 `KERNEL_STOP_END`（标为 `exiting` 并挂 SIGKILL，线程到达内核时结束，等它们离开线程表），快照用 `KERNEL_STOP_PARK`（设 `freezing`，线程停在 `kernel_signal_park` 直到 `kernel_signal_thaw`）。宿主只需提供 `HostThread.interrupt`、在系统调用退出和安全点调用 `kernel_signal_park`、在线程结束时 `kernel_task_unlink`。Windows x64 worker 三者都有：`HostThread.interrupt` 是 `windows_thread_interrupt`（引擎的 kick、线程的中断事件、内核等待），`handle_syscall` 在 `kernel_syscall_exit` 之后、`shadow_safe_point` 在投递信号之后调用 `kernel_signal_park`，所以它的线程可以冻结和放行；`tests/windows/test_thread_stop.c`（Wine 下由 `tests/windows/run.sh` 运行）用真实的 Windows 线程验证：在 guest 代码里计算（经 kick 到安全点）、睡在 `windows_wait_interruptible`、睡在内核等待的线程都停下、冻结期间不动、放行后继续，第二次冻结照样停下，最后 `kernel_exec_end_threads` 用同一原语结束它们。Windows 上还没有触发冻结的控制通道，也没有保存和恢复（见下面的 Windows 一节）。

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
- 快照有 DNS_MAP 一节时，这个 worker 的 fake-ip 地址池与记录的相同（同一个 `ELFRUN_DNS` 设置）。
- 每个映射都能回到原地址：`core/mm.h` 的布局规则在所有宿主上相同，所以这一点在 Linux worker 上总是成立。

## Windows

Windows 不需要恢复。`windows/fork.c` 的 fork 本质上也是快照（父进程写匿名 section，子进程在同样的地址上重建），可以复用这里的：

- 流的写者和读者（替换 `fork.c` 自己的格式），以及按节组织的向前兼容；
- 寄存器的编码（`GuestAbi.context_encode`/`context_decode`），它与宿主的上下文结构无关；
- 文件种类：eventfd、timerfd、epoll、signalfd 的快照钩子是 core 的，fork 的子进程因此可以继承它们（今天这些在子进程里是关闭的，见 90-known-defects.md）；
- 进程表一节和信号状态的记录。

内存部分不能直接复用：fork 要共享或复制页，而不是写出内容。

## 尚缺

| 缺口 | 现状 |
| --- | --- |
| 多进程 | 只保存一个进程；有子进程时拒绝 |
| 相对睡眠和超时 | `nanosleep`、`poll`/`epoll_wait` 的超时被冻结打断后按原时长重新开始 |
| CPU 时间时钟 | `CLOCK_PROCESS_CPUTIME_ID`、`CLOCK_THREAD_CPUTIME_ID` 恢复后从零开始 |
| 原生 RDTSC | 只有模拟的 RDTSC 跟随 guest 时钟；在宿主上原生执行的 RDTSC 不受偏移影响 |
| tmpfs | 内容不保存，挂载 tmpfs 的实例不能拍；以 tmpfs 为上层的 overlay（Windows `--rootfs-writable`）也不能拍 |
| overlay 的上层 | 不随快照保存，恢复的 worker 要拿到同一个上层目录（或它的副本）；拍摄后上层再被改动，恢复的进程看到的是改动后的内容 |
| 宿主管道的内容 | 用 Linux 的 `tee()` 读取，其他宿主上没有 |
| 文件映射 | 共享文件映射拒绝；私有文件映射恢复成匿名内存（之后 `/proc/self/maps` 不再显示文件名） |
| 没有钩子的文件 | procfs 的目录列表、没有钩子的设备：拍摄失败，错误信息给出 fd 号和名字 |
| loopback 上的连接和监听 | 都变成 CLOSED；监听的端口要 guest 自己重新绑定 |
| `core/pipe.c` 的管道 | 种类已预留，尚未实现 |
| 其他线程状态 | 间隔定时器（`setitimer`、POSIX 定时器）不保存（robust list 的头在进程表里，随表保存和恢复）；rlimit（fd 上限除外）和凭据取新 worker 的 |
| AOT | 恢复后镜像按影子方式在首次跳入时翻译，不重新做 AOT |
| 进程表的字节 | 按宿主字节序写入（所有支持的宿主都是小端序） |
| macOS 和 Windows worker | 尚未接入保存和恢复；Windows x64 worker 的线程已能冻结和放行（`kernel_signal_park`），但没有触发拍摄的控制通道；Windows ARM64 worker 没有线程表，不能冻结；静态配置的 x64 worker 没有 kick，在 guest 代码里计算的线程要等它进入内核才停下 |
