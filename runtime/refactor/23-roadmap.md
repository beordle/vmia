# 建模路线图：影响目录和数据结构的那些改动

本文是总览，不是新设计。它把散在各篇里的、**会改变目录结构或核心数据结构**的建模改动收到一处，说明每一项落在哪个目录、改哪些结构、依赖什么、要不要真机。具体设计仍以各篇为准；目录的去向见 [24-core-layout.md](24-core-layout.md)，数据结构的去向见 [25-data-model.md](25-data-model.md)。只改行为、不动结构的修正（单个 syscall、单个缺陷）不在这里，它们在 [90-known-defects.md](90-known-defects.md)。要验证、要补、要查的后续事项在 [TODO.md](TODO.md)。

状态对应提交 `ca20059`（master）。

## 0. 结论

- **目录的大搬家已经结束。** `linux/`、`windows/`、`macos/` 已经搬进 `host/<os>/` 和 `worker/`，引擎在 `engine/shadow/`，翻译器在 `arch/<isa>/`（[19-layout.md](19-layout.md) 第 3 节的 1–11、13–16）。以后的改动是**目录内部的分组**和**少量新目录**，不再有整层移动。
- **剩下的建模改动可以归成五条线**，每条都改核心数据结构：
  1. **对象作用域**（[21-object-scope.md](21-object-scope.md)）：作用域比进程宽的对象，规范状态放进实例共享内存，按对象号找。已做第一步（对象表和共享 futex）。
  2. **并发**：每个 syscall 持有的进程级大锁拆开，按对象加锁。
  3. **worker 瘦身**（[19-layout.md](19-layout.md) 第 17–22 步，[ARCHITECTURE.md](ARCHITECTURE.md)）：宿主服务下沉到 `host/<os>/`，语义收进 `core/`，最终删掉 `GuestHost`、`GuestOperation`（已删）。
  4. **地址空间和执行上下文作为接口**（[22-single-process.md](22-single-process.md) 第 2 节）：engine 的状态从"每个宿主进程一份全局变量"改成"每个地址空间一个对象"，给 hypervisor 提供者留位置。
  5. **快照格式 1**（[11-snapshot.md](11-snapshot.md)，[21-object-scope.md](21-object-scope.md) 第 7.3 节）：多进程、共享对象存一次、按区间读。
- **顺序的约束只有两条**：快照格式 1 必须在对象作用域的描述和锁之后（否则共享对象存两份）；macOS 的修复都要先有实例共享内存（G11）。其余各线可以并行。

## 1. 五条线

### 1.1 对象作用域

规则：每个内核对象声明作用域（线程、进程、打开文件描述、inode、实例）。比进程宽的，状态在 core 手里、放在实例共享内存（`KernelInstanceShared`）里，宿主对象只是加速器。每个共享对象有实例内稳定的身份 `KernelObjectId`。

| 步骤 | 缺口 | 结构改动 | 目录 | 状态 |
| --- | --- | --- | --- | --- |
| 1 | G1 共享 futex | `KernelObjectTable`、`KernelSharedFutexTable` 进实例；`GuestRegion.object` 改成对象号加偏移 | `core/instance/object.*`、`core/event/futex.*` | **已做**（Windows x64；macOS 等 G11） |
| 2 | G3、G5 打开文件描述 | 实例对象号标识跨进程的打开文件描述，第二个进程取得引用前提升 | `core/fs/tmpfs.*`、`core/instance/object.*`、`core/fd/`（见 24） | Linux x86-64 和 Windows x64 的 tmpfs 普通文件已接入 fork、vfork + exec 和 SCM_RIGHTS。Windows x64 继承的宿主文件及管道已共享状态标志。tmpfs FIFO 已接入共享管道 |
| 3 | G2 Windows fork 继承 | core 以打开描述保存 TCP 和 UDP 的 guest 状态，Windows 在子进程启动前生成 Winsock 交接数据 | `core/net/socket_state.h`、`core/task/exec_record.c`、`host/win32/socket_handoff.c` | Windows x64 的 TCP listener、已连接 TCP 和 UDP 已接入 fork 和 vfork + exec。UDP 共享 SOCKS5 关联和 DNS 合成队列 |
| 4 | G2 事件对象 | `KernelEventRecord`（eventfd、timerfd）、实例级 epoll 关注表、tmpfs FIFO 的环形缓冲进实例 | `core/event/` | Linux x86-64 和 Windows x64 已接入。共享 epoll 支持 eventfd、timerfd、AF_UNIX、tmpfs FIFO、继承的宿主管道和已接入交接的 TCP/UDP，等待者可关闭目标 fd。Windows signalfd 可交接 |
| 5 | G4 锁 | 实例级锁表，按文件身份查找，按 guest pid 或描述号记属主 | `core/fd/file_lock.*` | Linux x86-64 的 tmpfs 和 Windows x64 的 tmpfs、宿主磁盘文件已接入。Linux 宿主文件走原生锁。无共享实例的 Windows worker 走宿主后备实现 |
| 6 | G6、G8 | `SCM_RIGHTS` 传描述号；memfd 是无名 tmpfs 节点 | `core/net/`、`core/instance/object.c`、`core/fs/tmpfs.c` | Linux x86-64 和 Windows x64 已通过 AF_UNIX 传递 tmpfs 普通文件、eventfd、tmpfs FIFO、timerfd、memfd 和实例级 epoll。Windows x64 还支持 TCP listener、已连接 TCP 和 UDP（含 SOCKS5 关联及 DNS 合成队列） |
| 7 | G7、G9、G10 | SysV 定长区进实例；rlimit 进进程表记录（itimer 已在 core，31-timers.md）；pidfd；inotify 监视表 | `core/ipc/`、`core/instance/`、`core/task/` | 未做 |
| 8 | G11 macOS 实例 | sandbox 内的 worker 映射同一个 `KernelInstanceShared`。supervisor 保管 backing FD 并保有可信的宿主进程表 | `host/darwin/`、`core/instance/` | ARM64 的 `/dev/shm` 普通文件和 AF_UNIX socketpair 已接入。具名套接字、实例级事件对象和进程控制的迁移待做 |

### 1.2 并发：拆进程大锁

**状态：已做（拆到路径调用并行为止，余下见下表和 90 的 "Process locks"）。** 拆之前 `KernelLocks`（`core/event/kernel_lock.h`）有三种模式：Linux worker 是 `COARSE`，每个 syscall 全程持有 `big`；Windows x64 是 `FINE`，但文件类调用全程持有 `files`；macOS 和 Windows ARM64 是 `HOST`，用宿主自己的锁。量出来的后果：4 个线程同时遍历目录，每项 7042 ns，单线程 1562 ns，原生 1034 ns（[18-path-resolution.md](18-path-resolution.md) 第 10 节）。

现在 `COARSE` 和 `big` 删了，Linux x86-64、Windows x64、macOS x86-64 和 macOS ARM64（及 iOS）是同一个 `FINE`（两个 macOS worker 都没有在真机上验证，只编译过；06-hosts.md "Darwin 的锁"）；Windows ARM64 也是（与 x64 同一个 Windows worker，06-hosts.md 6.5；只链接过）。没有 worker 再用 `HOST`，这个模式已从 core 删除，只剩一种锁模型；新的锁类别 `KSYS_LOCK_PATH`（路径调用、看打开文件的调用、close、fcntl 的描述符命令）只拿 `files` 的读侧，彼此并行；遇到不能并行的（不是 `concurrent` 的文件系统或打开文件、挂载命名空间变了）返回 `KERNEL_RESTART_EXCLUSIVE`，分发器放锁、按 FD 重跑。改地址空间的类别（MM_WRITE、ALL）同时拿 `files` 的写侧，所以持有 `files`（读或写）就等于持有 `mm` 的读侧（`KERNEL_HELD_MEMORY`）：PATH、FD 各只拿一把锁，单线程的系统调用和原来的一把大锁一样只做一对原子操作。Linux 上 `KernelRwLock` 是自己的 futex 读写锁（`host/posix/host_sync_host.h`，写者优先），读侧一次比较交换、一次减法，内联。数字见 18 第 10 节。

| 状态 | 拆之前的保护 | 目标 | 现在 |
| --- | --- | --- | --- |
| fd 表 | `files` 或 `big` | fd 表自己的读写锁；查找无锁（引用计数加代数） | 表自己的自旋锁（`GuestFdTable.lock`）管发布、关闭和标志；用打开文件的读者持引用（`guest_fd_acquire`）。替换描述符的调用（dup2、execve）仍拿 `files` 的写侧 |
| 挂载表 | `files` 或 `big` | 写少读多：发布新版本，读者不加锁 | **偏离**：`files` 的读写锁的读侧（写者优先），不是不可变版本 |
| cwd、umask、root | `files` 或 `big` | 原子读的小结构（cwd 是一个持有引用的路径对象） | 同上，读侧；cwd 和根的身份缓存用认领协议原子发布 |
| 信号处置 | `files` 或 `big` | `KernelProcess` 里一把信号锁 | 已做：`KernelLocks.signals`（`files` 之后） |
| 地址空间 | `mm` 读写锁 | 保留 | 保留 |
| 描述的偏移和标志 | 随 fd 表 | 描述自己的锁（和 1.1 步骤 2 的记录一起做） | 被第二个进程持有的描述按种类有实例记录（1.1 步骤 2、4），偏移和标志在记录所在表的锁下读写（tmpfs 的锁、对象记录的锁字）；目录位置另有一把锁（`guest_file_position_lock`，getdents）；read、write、lseek 仍是 FD 类 |
| dcache | 一把全局自旋锁 | — | 64 条带的桶锁，引用计数原子，`put`、`hold` 无锁 |

还没做的列在 [90-known-defects.md](90-known-defects.md) 的 "Process locks"。

### 1.3 worker 瘦身

| 步骤 | 内容 | 结构改动 | 状态 |
| --- | --- | --- | --- |
| 17–19 | 宿主服务从 worker 移进 `host/<os>/`：Linux 进程表的宿主部分；Windows x64 引擎胶水进 `host/win32/shadow_x86_64.c`；aarch64 引擎胶水进 `host/<os>/shadow_aarch64.c`；macOS 的信号和内存操作进 `host/darwin/signals.c`、`memory.c` | 每个宿主一个"worker 交给宿主服务的东西"的结构，样板是 `LinuxSignalsHost` | 已迁出 Linux 的信号和宿主进程表服务 |
| 20 | 快照恢复的线程循环收进 `worker/common.c` | — | 未做，**真机** |
| 21 | 实例接入和 egress | — | 推迟，见 19-layout 5.4 |
| 22 | core 直接回答 timerfd、时钟、socket 区间、内核 socketpair | `GuestOperation` 的成员变少 | 时钟、`time`、`gettimeofday`、`nanosleep`、`clock_nanosleep`、`getrandom`、`pipe`/`pipe2`、timerfd、`sched_yield` 已由 core 回答（04-kernel.md 4a），宿主只给 `core/host_sync.h` 的原语；socket 区间和 socketpair 未做。macOS、Windows ARM64 只编译过 |
| 23 | guest 线程在两次运行 guest 代码之间做的事收进 core | `core/task/guest_thread.h`：`KernelThreadHost`、`KernelGuestFault` | 已做：系统调用的收尾（vfork 子进程结束、信号投递、被信号杀死的 vfork 子进程、停驻、`exit_group`）、安全点、`kernel_thread_die` 由 core 决定，Linux、Windows（x64 和 ARM64）、macOS（AArch64 和 x86-64）的 worker 只给结束线程、进程、宿主进程和 vfork 子进程的原语；两个引擎都把安全点交给宿主（`X86ShadowHost.safe_point`、`AArch64ShadowHost.safe_point`），引擎里不再有信号。macOS、Windows ARM64 只编译过 |
| — | 删 `GuestHost`、`GuestOperation`，两个 `switch` 并进描述表 | `core/guest.h` 删掉这两个类型 | 完成：剩下的宿主动作是 `core/host.h` 的 `HostMem`、`HostTask` 两张表，Linux、Windows x64、Darwin 三处 worker 各填一份 |
| — | macOS 改用 core 的进程表 | 依赖 G11 | 未做，**真机** |
| — | 两个 Windows worker 合成一个，按 ELF 头选架构 | 引擎表 `engines[]`（`host/win32/guest.c`） | 已做：一份 worker 源码；构建按宿主处理器链接它能运行的引擎（x64：x86-64；ARM64：AArch64），worker 按 guest 的机器选：第一个程序的 ELF 头（`elf_machine`），快照的头（`kernel_snapshot_machine`），fork 记录里父进程的机器。进程的文件上下文和 /proc 的机器在选定时设上（`kernel_files_set_machine`，如 Linux 在 execve 时设 personality）。宿主处理器不能运行的程序是 125（"not a program the guest can run"）。Windows ARM64 只编译过 |

### 1.4 地址空间和执行上下文

[22-single-process.md](22-single-process.md) 的结论：保持一个 guest 进程一个宿主进程、宿主线程 1:1，但把两条轴做成接口，让 hypervisor 提供者以后能插进来。

| 改动 | 结构 | 目录 |
| --- | --- | --- |
| engine 状态每个地址空间一份 | `engine/shadow/x86_64.c` 的 `static struct {...} engine` 改成 `ShadowSpace`，线程状态持有指向它的指针 | `engine/shadow/` |
| `MmSpace` 带基址和上限 | `core/mm/mm.h` | `core/mm/`（见 24） |
| `HostProc` 的"结束进程"和信号路由按地址空间 | `core/host.h` | — |
| fork 能力挂在地址空间提供者上 | `cow_fork`、`copy_fork`、`spec_fork`、`in_process_exec`、`confined`、`max_window` | `core/host.h` |
| hypervisor 提供者原型（KVM，先测 VM exit） | 新的提供者实现 | `host/hv/`（见 24），**有 `/dev/kvm` 的机器** |

`core/sys_*.c` 不改：系统调用逻辑只看见 `KernelProcess.host` 和 `GuestMemory`。M:N 不做（22 第 11 节）。

[34-wasm.md](34-wasm.md) 在这两条轴上各加一个提供者：地址空间 (d) 每个进程一块 wasm 内存，执行上下文 M:1。它要求的结构改动是：`core/` 里会睡的系统调用改成"停下、之后重做"（等待记录从 C 栈进 task），`guest_memory_data()` 的直接指针访问收口到访问函数，窗口契约允许两级表，布局名进快照。

### 1.5 快照格式 1

格式设计在 [11-snapshot.md](11-snapshot.md)"格式 1"：128 字节前言，节目录，256 KiB 的块，可以按区间读（对象存储），惰性恢复。多进程需要的增补在 [21-object-scope.md](21-object-scope.md) 第 7.3 节：OBJECTS 节、每进程的节带 pid、REGIONS 按对象号、DESCRIPTORS 引用 OBJECTS、LOCKS 节、DATA 的空间按对象分。

结构改动：`core/snapshot/` 内拆出格式层和各对象的记录（见 24）；每种共享对象一个记录编码。依赖 1.1 的步骤 2 和 5。

### 1.6 安全边界（待定）

[16-isolation.md](16-isolation.md) 第 6 节：guest 的内存访问不受限制，能写 worker 的堆和实例共享内存。候选做法：保护键（只有 Linux）、`prefix32` 式的段前缀限制（只有 Linux x86-64）、软件限制（所有宿主，有代价）；另外，进程表和凭据改成只读映射，写经 broker。它会改实例共享内存的划分（只读段和可写段分开）。**优先级等仓库所有者决定**，在那之前，新的实例结构按"以后可能分成只读和可写两段"来摆放字段：guest 不该改的放一起。

## 2. 依赖和顺序

```mermaid
flowchart LR
    O1["1.1-1 对象号、共享 futex（已做）"] --> O2["1.1-2 打开文件描述进实例（部分完成）"]
    O2 --> L["1.2 拆进程大锁"]
    O2 --> O5["1.1-5 实例锁表（Linux x86-64、Windows x64）"]
    O2 --> O4["1.1-4 共享事件对象（Linux x86-64、Windows x64）"]
    O2 --> O6["1.1-6 SCM_RIGHTS、memfd"]
    O2 --> S["1.5 快照格式 1"]
    O5 --> S
    G11["1.1-8 macOS 实例（真机）"] --> MP["macOS 进程表"]
    W["1.3 worker 瘦身"] --> GH["删 GuestHost、GuestOperation"]
    A["1.4 地址空间接口"] --> HV["hypervisor 原型"]
```

建议的执行顺序：

1. ~~**打开文件描述进实例，同时拆进程大锁**~~（1.1-2、1.2）：已做。描述按种类进实例（tmpfs 描述、宿主描述、事件对象、FIFO 端，见 1.1）；大锁拆到路径调用并行为止，余下见 1.2。
2. **锁表和事件对象**（1.1-4、1.1-5），然后 Windows fork 继承（1.1-3）。
3. **快照格式 1**（1.5）。
4. **macOS 实例**（1.1-8），需要 Mac 上配合验证；可以和 1–3 并行。
5. **worker 瘦身**（1.3）和**地址空间接口**（1.4）：不阻塞别的线，可以穿插做。
6. SysV、memfd、rlimit、inotify 这类补全（1.1-6、1.1-7）。

## 3. 改结构时的规则

- **只搬不改的提交和改逻辑的提交分开**，搬家提交列进 `.git-blame-ignore-revs`（19-layout 第 3 节）。
- **目录方向由 `tools/check_layout.sh` 检查**，规则在 `tools/layout_rules.txt`，`tools/layout_known.txt` 只减不增。新目录在同一个提交里加规则。
- **实例共享内存里的记录不含指针**，定长，按下标或对象号引用，这样快照可以逐条写出、恢复时重新分配。
- **一个对象一份实现**：core 里与宿主无关，宿主只给原语。不在 Linux、Windows、macOS 各写一份。
- **每个缺口有探针**（`tests/linux/scope.c`），修好的同时从已知失败清单删掉对应行。
- **需要真机的步骤**（macOS、Windows ARM64、KVM）在这里只能编译，合并前要在对应机器上跑过回归。
