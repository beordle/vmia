# 核心数据结构的去向

[23-roadmap.md](23-roadmap.md) 各条线会改哪些结构、改成什么样。本文是结构层面的汇总，语义和理由在各篇设计里（主要是 [21-object-scope.md](21-object-scope.md) 和 [22-single-process.md](22-single-process.md)）。字段名是建议，做的时候可以改，但**作用域和归属**按这里。

状态对应提交 `ca20059`，第 1、3 节按 master 与 main 合并后的代码改过。

## 0. 原则

1. **结构按作用域放。** 线程的在 `KernelTask`，进程的在 `KernelProcess`，比进程宽的在 `KernelInstanceShared`。一个字段放错作用域，就是一个 G 类缺口。
2. **实例共享内存里的记录**：定长，不含指针，按下标或 `KernelObjectId` 引用；每条带代数，复用时代数加一，旧引用会失效而不是指向别人。这样所有进程都能直接映射，快照能逐条写出。
3. **进程内的对象可以有指针**，但如果它可能被第二个进程持有，就要能"提升"成实例记录（先在进程内，第一次共享时提升；单进程的程序不付代价）。
4. **宿主对象是加速器。** core 记下足够重建它的信息；快照存 core 的记录，不存宿主句柄。
5. **等待者是瞬态的**，不进快照，也不需要稳定身份。

## 1. 实例：`KernelInstanceShared`

今天（`core/instance/instance.h`）已有：进程表、loopback、dns、channels、mounts、fuse、wake 门铃、unix sockets、keepers、leases、tmpfs、dcache 日志、`host_cpu`、`objects`（`KernelObjectTable`）、`futexes`（`KernelSharedFutexTable`），以及按 1.1-2、1.1-4、1.1-5 建成的 `file_locks`（`KernelInstanceLocks`）、`events`（`KernelSharedEvents`：eventfd、timerfd、epoll 关注表）、`fifos`（`KernelSharedFifos`：管道和 tmpfs FIFO 的缓冲）、`inet_sockets`（`KernelSharedSockets`：TCP、UDP 描述的 guest 状态），最后是瞬态的 `payloads` 和 `pipe_payloads`。macOS x86-64 没有这块内存；macOS ARM64 只接了 `/dev/shm` 和 AF_UNIX socketpair（G11）。

建成的样子和下表的设计不同：**没有一张统一的 `descriptions` 表**。打开文件描述按种类各有对象号（`KERNEL_OBJECT_TMPFS_DESCRIPTION`、`KERNEL_OBJECT_HOST_DESCRIPTION`、`KERNEL_OBJECT_EVENT`、`KERNEL_OBJECT_FIFO_END`、`KERNEL_OBJECT_TMPFS_FIFO_END`），状态放在该种类自己的表里（tmpfs 描述在 `tmpfs`、宿主描述的标志在对象记录里、事件在 `events`、管道端在 `fifos`），第一次被第二个进程持有时才提升（`promote_file` 一类）；`SCM_RIGHTS` 在途的文件和收下的回执也按对象号记；锁表按 `lock_description` 取得的描述号记 OFD 和 flock 的属主，epoll 按 `poll_description` 找被关注的描述。下表留作设计的记录，"状态"一列说现在的样子。

设计时要加的表：

| 表 | 记录 | 身份 | 引用它的 | 线 |
| --- | --- | --- | --- | --- |
| `descriptions`（建成时按种类拆开，见上） | `KernelDescriptionRecord`：对象号、种类、偏移、状态标志、`F_SETOWN` 属主、按 pid 的引用、底层对象号 | `KernelObjectId` | fd 表的槽、`SCM_RIGHTS`、锁表（flock、OFD 锁的属主）、快照 DESCRIPTORS | 1.1-2 |
| `locks` | 每个 inode 一个锁集：`flock` 一份、记录锁一份；每条锁：范围、类型、属主（描述号或 pid） | 按 inode 的对象号找 | 快照 LOCKS | 1.1-5 |
| `events` | `KernelEventRecord`：eventfd 的计数；timerfd 的（时钟、下次到期、间隔、已读次数）；各带一个门铃点 | `KernelObjectId` | 描述记录的底层对象号 | 1.1-4 |
| `epoll` | 关注项：（被关注描述号、fd 号、事件、data）；宿主对象的就绪位 | epoll 实例的对象号 | epoll 的描述 | 1.1-4 |
| `fifos` | tmpfs FIFO 的环形缓冲：读写两端计数、门铃；缓冲本身是 broker 保管的内存对象 | 节点的对象号 | 描述记录 | 1.1-4 |
| `sysv` | 今天 `core/ipc/sysvipc.c` 的定长区搬进来；共享段的内存是 `KOBJ_ANON_SHARED` 对象 | SysV 的 id | — | 1.1-7 |

进程表记录要加的字段：rlimit（今天只有 `RLIMIT_CORE`）、`setpriority`、`SEM_UNDO` 记录（进程死时回放）、间隔定时器（1.1-7，G9）。

**摆放。** 为 1.6 的安全边界留余地：guest 进程只该读、不该写的（进程表的凭据部分、挂载表）以后可能放进只读映射，写经 broker。新加的表按"可写的放一起、凭据类的放一起"来排，不要穿插。瞬态的表（`futexes`、`payloads`、以后的等待者）放最后，快照跳过。

**容量。** 今天的上限是编译时常量（`core/instance_limits.h`；对象表 1024 个对象、8192 条持有记录，共享 futex 表 1024 条等待者）。新表照这个做法，耗尽时返回明确的错误（`ENFILE`、`ENOMEM`、`ENOSPC`），不悄悄退化。以后需要可增长时，按"表头加若干段"扩展，记录的下标不变。

## 2. 对象号：`KernelObjectId`

已建（`core/types.h`、`core/instance/object.h`）：`{index, generation}`；种类：共享匿名内存、tmpfs 文件、宿主文件（dev/ino）。持有记在地址空间主人名下，fork、execve、进程死亡时增减。

要加的种类，和上面的表一一对应：打开文件描述、事件对象（eventfd、timerfd）、epoll 实例、FIFO、memfd（无名 tmpfs 节点，`/memfd:NAME (deleted)`）、SysV 对象、pidfd（引用进程表记录：pid 加记录的代数）。

**规则**：一种对象的"它是谁"只问对象表。futex 键、锁属主、快照引用、`SCM_RIGHTS` 都用对象号，不用进程内的指针或宿主句柄。

## 3. 进程：`KernelProcess`

今天（`core/task/task.h`）：机器、pid、abi、`host`、`instance`、`memory`、`futex_words`、信号处置表和信号队列、signalfd、vfork、`tasks`、作业控制的原子字段、`locks`（`KernelLocks`）。进程的文件状态（fd 表、cwd、umask、挂载视图）在 `KernelFiles`（`core/fd/files.h`），由 worker 持有。

| 改动 | 结构 | 线 |
| --- | --- | --- |
| `KernelFiles` 挂到 `KernelProcess` 上，worker 不再单独持有 | `KernelProcess.files` | 1.3 |
| fd 表的槽：进程内的 `GuestFileDescription *` 或实例的描述号，二选一（带一个位区分）。**建成的样子不同**：槽仍是进程内的 `GuestFileDescription *`；被第二个进程持有的描述由它的文件对象记下自己种类的对象号（例如 `TmpFile.description`、socket 的 `description`），状态在该种类的实例表里（见第 1 节） | `core/fd/fd_table.h` | 1.1-2 |
| 锁按对象分：fd 表一把读写锁，信号处置一把锁，`mm` 保留；挂载视图和 cwd 改成发布新版本的不可变对象。**已做**：`COARSE` 和 `big` 删掉，只留 `FINE`（Linux x86-64、Windows x64、macOS x86-64；另有 worker 自己加锁的 `HOST`）；信号处置有 `KernelLocks.signals`；fd 表有自己的自旋锁；挂载视图和 cwd 是 `files` 读写锁的读侧（偏离，没有做成不可变版本） | `KernelLocks` 变小；`KernelLocksMode` 的 `COARSE`、`FINE` 两档只留一种 | 1.2 |
| 地址空间单独成对象：`KernelProcess.space` 指向它，`memory`、`MmSpace`、engine 的 `ShadowSpace` 都挂在上面 | 见第 5 节 | 1.4 |
| `host` 从"宿主进程的能力"改成"这个地址空间提供者的能力" | `HostProc` 的 `default_action`、`route_signal` 收地址空间参数 | 1.4 |
| `GuestHost`、`GuestOperation` 删除：worker 的 `operation` 里的 timerfd、时钟、socket、socketpair 由 core 回答，剩下的（内存、clone、fork、execve、`arch_prctl`、futex）进 `Host` 的子表（`HostMem`、`HostTask`，已完成） | `core/guest.h` | 1.3 |

## 4. 线程：`KernelTask`

结构基本不变。两处：

- `locks_held`、`locks_slept`、`block_depth` 随 1.2 的锁模型调整：持锁不再按 syscall 类别，而是按对象，`kernel_block_begin` 释放的是"当前持有的那些"。
- 线程属于哪个地址空间今天是隐含的（就是本宿主进程），1.4 之后经 `process->space` 显式取得。engine 的线程状态多一个 `ShadowSpace *`。

## 5. 地址空间（新）

```c
typedef struct KernelSpace {
    GuestMemory *memory;          // guest 地址到宿主地址；今天的 fixed_backing 推广为基址
    MmSpace *mm;                  // 区域表；带基址和上限
    struct ShadowSpace *engine;   // 翻译缓存、代码银行、写监视；同 ISA 的 hypervisor 提供者为 NULL
    const HostSpaceOps *ops;      // 提供者：每进程一个宿主进程（今天）、窗口、hypervisor
    uint32_t caps;                // cow_fork、copy_fork、spec_fork、in_process_exec、confined
    uint64_t max_window;
} KernelSpace;
```

今天这些都是"每个宿主进程一份"的全局状态：engine 是 `engine/shadow/x86_64.c` 的 `static struct {...} engine`，`MmSpace` 和 `GuestMemory` 是 worker 的全局变量。改成对象之后，(a) 每进程一个宿主进程时每个宿主进程恰好一个 `KernelSpace`，行为不变；(b) 窗口和 (c) hypervisor 时一个宿主进程里有多个。**`core/sys_*.c` 不改**，它们只经 `KernelProcess.host` 和 `GuestMemory` 碰宿主。

## 6. 快照记录

格式 1 的节（[11-snapshot.md](11-snapshot.md)"格式 1"）和上面结构的对应，加上 [21-object-scope.md](21-object-scope.md) 7.3 的增补：

| 节 | 来自 | 引用 |
| --- | --- | --- |
| OBJECTS（新） | 实例的对象表、描述、事件、epoll、FIFO、SysV | 快照内的对象号，恢复时重新分配并建映射 |
| PROCESS、THREADS、REGIONS、DESCRIPTORS | 每个进程一组，带 pid | REGIONS 按对象号加偏移；DESCRIPTORS 引用 OBJECTS |
| LOCKS（新） | 实例锁表 | 对象号（inode）、属主（描述号或 pid） |
| TMPFS、进程表 | 今天已有 | — |
| DATA | 按对象分空间：每个共享内存对象一个，每个进程的私有内存一个 | 块索引的"空间"字段 |

恢复顺序：TMPFS → OBJECTS → REGIONS → 描述 → 事件对象 → epoll 关注项。瞬态的表（共享 futex 的等待者、门铃）不存，恢复后系统调用重启、重新登记。

## 7. 不变的

- `GuestContext` 和信号帧（`abi/<isa>/`）。
- `KernelFsOps`、`KernelFileOps` 两张接口表。新的对象种类（eventfd、memfd 等）是它们的新实现，不是新接口。
- 进程表的记录格式：只在末尾加字段（"记录在末尾增长"的规则），旧快照仍可读。
