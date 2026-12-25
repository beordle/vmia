# 内核对象的作用域：谁和谁共享什么

本文是调查和设计。行号和函数名对应提交 `5cc73cc`（`layout` 合入 `integ` 之后）；之后修好的缺口在原处标明"已修"并改写成建成的样子（G1 见第 4.2、4.3、5.1 节，G3 的普通文件见第 5.2 节）。"探针"指 `tests/linux/scope.c` 里的检查（第 6 节），在宿主内核上全部通过，在 Linux worker（`tests/linux/run.sh` 的 `shadow-scope`）和 wine 下的 Windows x64 worker（`runtime/tools/wine_smoke.sh`）上不通过的那些列在 `tests/linux/scope_expected_failures.txt` 和 `tests/windows/scope_expected_failures.txt` 里。macOS worker 在这台机器上跑不了，它的一列全部"读代码得出"。


## 0. 结论

- **原则（第 1 节）。** 每个内核对象声明作用域（线程、进程、打开文件描述、inode、实例）。作用域比进程宽的对象，它的**规范状态在 core 手里**，放在实例共享内存里，或者放在本身就被这些进程共享的宿主对象里且 core 能把它重建出来；宿主对象只是加速器。每个共享对象有一个**跨宿主稳定的身份**（实例内的对象号），按身份找到、按身份存进快照、各进程只存引用。
- **已接入共享实例的对象。** Linux x86-64 和 Windows x64 共享 eventfd、timerfd、epoll 关注项、tmpfs 普通文件描述和 FIFO。实例锁表支持 POSIX、OFD 和 flock。Windows x64 已继承 TCP listener、已连接的 TCP 和 UDP socket，包括 SOCKS5 关联和 DNS 合成应答。macOS ARM64 的 G11 已接入 tmpfs 普通文件和 AF_UNIX socketpair。
- **共同的抽象（第 4 节）。** 三类缺口（futex 键、文件锁、共享映射的一致性和双映射代码的失效）要的是同一个东西：**共享内存对象的身份**，`(对象号, 偏移)`。已建：`KernelObjectId` 和实例共享内存里的对象表（`core/object.h`），共享 futex 按它配对；文件锁、打开文件描述和快照的 OBJECTS 接着用它。
- **修复的顺序（第 5 节）。** 先建对象身份和共享的 futex 表（修 G1，Windows 收益最大），再把打开文件描述提成实例级记录（修 G3、G5，并给快照提供"每个描述只存一次"的跨进程身份），再修 Windows `fork` 的继承（G2 的 Windows 部分），再把 eventfd、timerfd、epoll 搬进实例共享内存（G2 的其余部分），然后是锁（G4）、`SCM_RIGHTS`（G6）、memfd（G8）、SysV（G7）。macOS 先要有 `KernelInstanceShared`（G11），否则这些修复在 macOS 上都没有落点。
- **快照（第 7 节）。** 今天的快照只存一个进程，有子进程就拒绝。多进程快照需要的正是第 4 节的对象身份：格式 1 要加一个实例级的对象表（OBJECTS），每个共享对象（打开文件描述、共享内存对象、eventfd 之类）存一次，各进程的节按对象号引用。第 7.3 节列出对 [11-snapshot.md](11-snapshot.md)"格式 1"需要的增补，不改写那一节。

## 1. 原则

### 1.1 作用域

| 作用域 | Linux 里的例子 | 生命周期 | `fork` | `execve` | `SCM_RIGHTS` |
| --- | --- | --- | --- | --- | --- |
| 线程 | 信号掩码、备用栈、robust list 头、`clear_child_tid` | 线程 | 只复制调用线程的 | 保留（掩码）或清掉 | — |
| 进程 | 地址空间、fd 表、信号处置、cwd、umask、rlimit、POSIX 记录锁的属主、间隔定时器、SEM_UNDO 记录 | 进程 | 复制（间隔定时器、记录锁、SEM_UNDO 例外：不继承） | 大多保留 | — |
| 打开文件描述 | 偏移、状态标志（`O_APPEND`、`O_NONBLOCK`）、`F_SETOWN`、`flock` 锁和 OFD 锁的属主、epoll 的关注项所在、eventfd 的计数、timerfd 的定时器、管道或 socket 的端点 | 最后一个引用关闭为止 | 共享 | 共享（除非 `O_CLOEXEC`） | 共享 |
| inode（文件） | 文件内容、页缓存、锁表、租约、inotify 监视 | 最后一个名字和引用 | 共享 | 共享 | 共享 |
| 实例（命名空间） | pid 和进程组、会话、终端、挂载、SysV IPC、抽象 socket 名、网络、`/dev/shm` | 实例 | 共享 | 共享 | — |

`core/scope.h` 已经有前四种中的线程、进程、描述、实例（`KSCOPE_*`），但只给 `KernelFileOps` 用，而且"描述"的定义是"宿主的 `fork` 或句柄继承替我们共享"（`KSCOPE_DESCRIPTION`）。本文的扩展是两条：

1. **inode 作用域单独列出**（锁、租约、页缓存、futex 键都按文件而不是按描述），它的身份就是第 4 节的对象号。
2. **作用域比进程宽的东西，规范状态归 core。** 宿主对象（Linux 的宿主 fd、Windows 的句柄、宿主 futex、宿主管道缓冲）可以承载它、加速它，但 core 必须能说出"这是哪一个对象"并且能从自己手里的东西把它重建。这是快照（第 7 节）和跨宿主迁移的前提，也是"同一份代码在三个宿主上语义相同"的前提。

### 1.2 两条承载方式

[ARCHITECTURE.md](ARCHITECTURE.md)"实例级作用域的规则"已经说了两条：宿主可跨进程共享的资源，或者实例服务。今天实际的第二条是**实例共享内存**（`KernelInstanceShared`，`core/instance.h`）：每个 worker 映射它，像一台机器的多个 CPU 那样直接加锁操作，跨进程的唤醒走门铃（`core/wake.h`），broker 只管创建和回收。本文所有的修复都走这一条，理由：

- 它与宿主无关：Linux、Windows 已经有，macOS 缺（G11）。
- 它的内容没有指针，快照可以逐记录写出（进程表、tmpfs、fake-ip 表已经这样做）。
- 宿主对象只在它确实更快或者是唯一途径时用（Linux 的宿主 futex、宿主管道、宿主 socket），并且 core 记下足够重建它的信息。

## 2. 作用域表

每一行：Linux 的作用域；三个 worker 把状态放在哪里，以及 `fork`、`vfork`、`execve`、`SCM_RIGHTS` 和实例里无关进程之间的语义是否成立；快照是否保存、共享对象是否只存一次、能否在另一种宿主上恢复。"是/否/部分"；探针名用 `代码体`；"码"表示读代码得出。

几个共同事实，表里不再重复：

- Linux worker 和 macOS worker 的 `fork` 是宿主的 `fork`，进程内存（包括 core 的每个对象）被复制；Windows x64 worker 的 `fork` 是从快照重建一个新 worker（`host/win32/shadow_x86_64.c` 的 `spawn_child`），只有被明确交接的东西（宿主句柄、tmpfs 文件、`AF_UNIX` 端点、共享映射的 section、挂载、进程表）到达子进程。
- `vfork` 在三个 worker 上都在父进程的线程上、父进程的内存里运行子进程（`core/task/vfork.c`），子进程有自己的 `KernelProcess` 和 fd 表副本，但描述对象就是父进程的那些，所以 `vfork` 的共享语义总是成立（探针 `ofd-offset-vfork-*` 都通过）。
- `execve` 换程序不换进程：Linux 和 macOS 在同一宿主进程里，Windows 起一个新 worker 并交接，和 `fork` 走同样的继承路径。
- Windows ARM64 worker 是实例里唯一的进程（没有进程表，没有 `fork`），不在表里。
- 快照今天只存一个进程（[11-snapshot.md](11-snapshot.md)"尚缺"：有子进程时拒绝），"只存一次"指同一进程里多个 fd 共享的描述；跨进程的共享对象今天根本不在快照的模型里，这一列说的是"多进程快照需要什么"。

### 2.1 futex 和同步

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 |
| --- | --- | --- | --- | --- | --- |
| 私有 futex（`FUTEX_PRIVATE_FLAG`） | 进程（地址空间加地址） | 宿主 futex，是 | 进程自己的表 `worker.futex`（`host/win32/shadow_x86_64.c:99`），是 | 进程表 `darwin_futex_table`（`host/darwin/guest_futex.c:5`），是（码） | 等待者是瞬态的：冻结时线程停在安全点，恢复后重新发起等待（系统调用重启），不需要存 |
| 共享 futex，`MAP_SHARED` 匿名内存 | inode（共享匿名映射背后的 shmem 对象）加偏移 | 宿主 futex：宿主按自己的 inode 和偏移配对，是（`futex-shared-anon-fork`） | 已修：键是（对象号，偏移），等待者在实例的共享表里（4.3），是（`futex-shared-anon-fork`） | 否（码：没有实例共享内存，G11；键退回地址，等待者在进程自己的表里） | 同上，瞬态；但字的内容在共享内存里，见 2.5 |
| 共享 futex，tmpfs 文件或 `shm_open` 对象 | inode 加偏移 | 宿主 futex（tmpfs 的字节是 memfd），是（`futex-shared-tmpfs`、`futex-shared-exec`） | 已修，是（`futex-shared-tmpfs`、`futex-shared-exec`、`sem-pshared-exec`） | 否（码；macOS 的 `/dev/shm` 本身也是进程自己的，见 2.6） | 同上 |
| 共享 futex，宿主文件的共享映射 | inode 加偏移 | 宿主 futex，是（`futex-shared-host-file`） | 已修：对象的键是卷序列号加文件索引，是（`futex-shared-host-file`） | 否（码） | 宿主文件的共享映射拍摄时拒绝 |
| `PTHREAD_PROCESS_SHARED` 互斥锁、条件变量、`sem_t` | 同共享 futex | 是（`pthread-mutex-pshared`、`pthread-cond-pshared`、`sem-pshared`、`futex-requeue-pshared`） | 已修，是（同上四个探针） | 否（码） | 锁字随内存保存；等待者瞬态 |
| PI futex（`FUTEX_LOCK_PI`） | 同共享 futex，属主是 tid | core 的 `kernel_futex_pi` 按 guest tid 找属主，等待经宿主 futex（`KernelFutexWords`，`worker/linux_x86_64.c:385`），是（`pthread-mutex-pi-pshared`） | 已修：等待在共享表上（`pthread-mutex-pi-pshared`） | 否（码） | 字随内存；属主 tid 随进程表 |
| robust list | 线程（头）；死掉的属主的锁字 | 头在进程表里；被 `SIGKILL` 的进程由 keeper 走它的链（`core/instance.h` "Keepers"）；唤醒经宿主 futex，是 | 链有人走（`robust-mutex-process`），唤醒按不带 `FUTEX_PRIVATE_FLAG` 的键，到得了别的进程的等待者（smoke 的 `robust-mutex-process-waiter`、探针 `robust-mutex-pshared-exit`） | 码：没有进程表，keeper 不存在 | 头在进程表里，随表保存（PROCESS_TABLE） |

### 2.2 打开文件描述

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 |
| --- | --- | --- | --- | --- | --- |
| 宿主文件的偏移 | 描述 | 宿主 fd 的描述，`fork` 和 `SCM_RIGHTS`（经 broker）共享，是（`ofd-offset-fork-host`、`ofd-offset-scm-host`） | `DuplicateHandle` 的同一个文件对象，文件指针共享，是（同两个探针）；但 `pread`/`pwrite` 先移动共享的指针再放回（`host/win32/host_file.c:174-190`），另一个进程在这中间读写会用错偏移（码，未探） | 宿主 fd，是（码） | PATH 记录里有偏移（core 经 `lseek` 读出），按路径重新打开再 seek，跨宿主可以；但规范状态在宿主内核里，core 自己不知道它，只在拍摄时问 |
| 宿主文件、宿主管道的状态标志 | 描述 | 宿主 `fcntl(F_SETFL)`，是（`ofd-flags-fork-host`、`ofd-flags-fork-pipe`） | 否：`WindowsFile.flags` 是每个进程的一份（`host/win32/host_file.c:58`），`fork` 时复制（`ofd-flags-fork-host`、`ofd-flags-fork-pipe` 失败） | 宿主，是（码） | 打开标志存在每条 FILES 记录里 |
| `O_APPEND` 写 | 描述加 inode | 宿主，是 | `FILE_WRITE_TO_END_OF_FILE`，原子，是（码） | 宿主，是 | — |
| tmpfs 普通文件的偏移和状态标志 | 描述 | fork、vfork + exec 和 SCM_RIGHTS 均共享实例描述的偏移及状态标志 | 同左，接收进程按描述号接入 | macOS 的 tmpfs 是进程自己的整棵树（2.6） | TMPFS 记录含挂载名、inode、偏移、打开标志；快照仍按单进程格式保存 |
| `F_SETOWN`/`O_ASYNC` | 描述 | core 管道把订阅、接收者及注册凭据存进实例共享打开描述。实例进程表按编号和生命周期身份匹配接收者。宿主文件由 `HostAsync` 观察 | core 管道同左，宿主文件没有 `HostAsync` | 进程内描述 | 实例共享匿名管道使用 PIPE 第 4 版 |
| `AF_UNIX` socket（含 `socketpair`） | 描述（端点） | 实例共享内存，是（`tests/linux/unix.c`） | 同左，是 | 宿主 socket，是（码） | 连同排队的消息保存（`unix_snapshot`）；带着传递中的描述符或有未 accept 的连接时拒绝 |
| 宿主 TCP/UDP socket | 描述 | 宿主 fd，`fork` 共享，是（`tcp-listener-fork`）；`SCM_RIGHTS` 拒绝（`tcp-listener-scm`） | TCP listener、已连接的 TCP 和 UDP 随 fork 和 vfork + exec 继承，含 UDP 代理关联和 DNS 合成应答；这些 socket 也可经 `AF_UNIX SCM_RIGHTS` 按实例描述号传递 | 宿主 fd，是（码） | CLOSED：连接不跨恢复（设计如此） |

### 2.3 管道和事件对象

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 |
| --- | --- | --- | --- | --- | --- |
| `pipe()` | 队列和创建者归属在管道 inode，状态标志在打开描述 | core 实例共享管道 | 同 Linux worker | 宿主管道 | PIPE 按队列键恢复创建者 `fsuid/fsgid`、权限和缓冲。每次重开的状态标志单独恢复。旧的 HOST_PIPE 记录仍可读取 |
| 宿主目录里的 FIFO | inode | 宿主 FIFO，是（`fifo-fork-host`） | 否：宿主目录没有 `mknod`（`EPERM`，`fifo-fork-host`） | 宿主，是（码） | — |
| tmpfs 里的 FIFO | inode | 否：每个进程一个 `core/pipe.c` 管道（`core/fs/tmpfs.c:1057` `fifo_of`），`fork` 后子进程写进自己的副本（`fifo-fork-tmpfs`） | 否：子进程找不到读端（`ENXIO`，`fifo-fork-tmpfs`） | 码：同左 | 管道内容不存（11-snapshot.md"尚缺"） |
| eventfd | 描述 | 否：`core/epoll.c` 的进程内计数器（`KSCOPE_PROCESS`，`tests/core/test_scope.c` 的豁免），`fork` 复制（`eventfd-fork`）；`SCM_RIGHTS` 拒绝（`eventfd-scm`） | 否：子进程里不存在（`eventfd-fork`） | 码：`host/darwin/fd_events.c` 的计数器，进程内 | EVENTFD 记录，每个描述一次；跨宿主可以 |
| timerfd | 描述 | 否（`timerfd-fork`） | 否，子进程里不存在 | 码：进程内 | TIMERFD 记录，到期时间在 guest 时钟上，跨宿主可以 |
| epoll | 描述（关注项按被关注的描述和 FD 标识） | 实例关注表随 fork、exec 和 SCM_RIGHTS 共享。接收方可在只持有 epoll FD 时等待远端目标 | 同左，由持有宿主目标句柄的进程发布就绪 | 码：kqueue 在 `fork` 后重建（`darwin_fd_events_after_fork`），关注表复制 | EPOLL 记录，关注项按 FILES 序号在全部文件建好后关联 |
| signalfd | 进程（读的是读者的信号）、描述（掩码） | 子进程的副本读子进程的信号，语义对（`signalfd-fork`）；`SCM_RIGHTS` 和 vfork + exec 共享掩码和状态标志，接收方读自己的信号（`signalfd-scm`，见 5.6"只有身份和状态标志的文件"） | 否：子进程里不存在（`signalfd-fork`） | 码：同 Linux worker | SIGNALFD 记录 |
| inotify | inode（监视）加描述（队列） | 否：一个永远不触发的 eventfd（`core/sys_misc.c:160`），同一进程里也不触发（`inotify-other-process`） | 同左 | 同左 | 当作 eventfd 存 |

### 2.4 锁和租约

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 |
| --- | --- | --- | --- | --- | --- |
| `flock`，宿主文件 | inode 上，属主是描述 | 宿主 `flock`，是（`flock-fork-host`、`flock-inherited-host`） | 实例共享的锁表（`host/win32/file_locks.c`），描述号随 `fork` 交接，是（同两个探针） | 宿主，是（码） | 不存：锁只在宿主内核或 Windows 的锁表里，core 不知道有哪些锁（缺） |
| POSIX 记录锁，宿主文件 | inode 上，属主是进程 | 宿主 `fcntl`，普通 fork 有独立属主。实测 `vfork` 子进程重新打开并关闭文件会释放父锁，加锁会记到父 PID 并在子进程退出后残留（`fd.posix-lock-vfork-*`） | 实例锁表按 guest PID 记账 | 宿主，是（码） | 不存（缺） |
| OFD 锁，宿主文件 | inode 上，属主是描述 | 宿主，是（`ofd-lock-fork-host`） | 实例锁表，是 | 否（码）：Darwin 没有 `F_OFD_SETLK`，`host/posix/host_file.c` 交回 core，core 只在进程内记（`core/file_lock.h`） | 不存（缺） |
| 三种锁，tmpfs 和其他 core 自己的文件 | 同上 | 否：`core/file_lock.c` 的表在进程内（`flock-fork-tmpfs`、`flock-inherited-tmpfs`、`fcntl-lock-fork-tmpfs`、`ofd-lock-fork-tmpfs`）。早先在 `fork` 之前加锁的写法会"通过"，只因子进程复制了父进程的锁表 | 否（同四个探针） | 否（码） | 不存（缺） |
| 租约（`F_SETLEASE`） | inode | 实例共享表（`KernelInstanceShared.leases`），是（smoke 的 `lease-*`） | 是 | 否（码）：没有实例共享内存时每个进程一份（`core/instance.h` 的 `leases` 注释） | 不存（快照只存进程表、fake-ip 表和 tmpfs） |

### 2.5 内存对象

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 |
| --- | --- | --- | --- | --- | --- |
| `MAP_SHARED` 匿名映射 | inode（shmem） | 宿主共享匿名内存，`fork` 共享，是（smoke 的 `mmap-shared-anonymous-fork`） | 页文件 section，句柄随 `fork` 交接（`spawn_child` 的 allocations），是；每个这样的映射是实例对象表里的一个对象（4.2） | 宿主，是（码） | 按**每个进程的内容**存（REGION 的种类 0），恢复成共享映射，每段连续的共享映射一个新对象；多进程时父子各存一份、恢复成两个对象，共享就断了（缺） |
| tmpfs 文件、`shm_open` 对象的映射 | inode | 节点在实例共享内存，字节在 broker 保管的 memfd，是（`mmap-coherent-tmpfs`、`tests/linux/shm.c`） | section，是 | 否（码，见 2.6） | REGION 种类 1（挂载名、inode、偏移），字节在 TMPFS 节，每个对象一次，跨宿主可以 |
| 宿主文件的共享映射，和 `write()` 一致 | inode（页缓存） | 宿主，是 | section 视图和 `WriteFile` 走同一缓存，是（smoke 的 `mmap-shared-coherent`）；文件变长后旧映射看不到新部分（90-known-defects.md） | 宿主，是（码） | 拍摄拒绝 |
| memfd | inode | 否：`memfd_create` 是 `ENOSYS`（`memfd-fork`、`memfd-scm`） | 否，`ENOSYS` | 宿主临时文件（`host/darwin/darwin_guest.c:485`），`fork` 共享（码） | — |
| SysV 共享内存、信号量、消息队列 | 实例（IPC 命名空间） | 是（G7 已修，28-sysv-ipc.md：`sysv-*` 通过） | 是（同左） | 是，同一份 core 实现（码；在实例里时有共享内存） | 存（`SNAPSHOT_SYSV_IPC` 版本 1，段随 tmpfs） |
| `SEM_UNDO` | 进程（undo 记录），作用在实例对象上 | 否（`sysv-sem-undo`） | 否 | 否（码） | — |
| POSIX 消息队列 | 实例 | 否：`ENOSYS`（`mqueue`） | 否 | 否（码） | — |

### 2.6 进程和实例

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 |
| --- | --- | --- | --- | --- | --- |
| pid、tid 的分配 | 实例（pid 命名空间） | 进程表（`core/process_table.h`），实例共享内存，是 | 同左，是 | 宿主 pid 就是 guest pid（码） | PROCESS_TABLE，逐记录，跨宿主可以 |
| 父子、`getppid`、`wait`、僵尸、`SIGCHLD` | 实例 | 进程表，是（smoke 的 `proc-*`、`signal-sigchld`） | 是 | supervisor 的表（`host/darwin/instance_jobs.c`），孤儿的 `getppid` 读 0（90-known-defects.md） | 进程表；但只恢复一个进程 |
| 孤儿收养、child subreaper | 实例 | 是（`subreaper-orphan`） | 是（`subreaper-orphan`） | 否（码，见上） | 表里的标志 |
| 进程组、会话、控制终端、前台组 | 实例 | 进程表，是（`tests/linux/tty.c`） | 进程表，是；作业控制缺 `SIGSTOP`（smoke 的 `proc-child-stopped`） | supervisor（码） | 进程表里的终端记录 |
| `kill` 另一个进程、进程组 | 实例 | 表解析 guest id 到宿主身份，宿主信号，是 | 表加信号邮箱，是 | 宿主 `kill` 加 supervisor（码） | 待决信号逐个存（进程、线程） |
| 凭据 | 线程（实际按进程） | 进程表，是 | 进程表，是 | 在 task 里，对别的进程的权限检查用宿主 pid（90-known-defects.md） | 进程表里 |
| rlimit | 进程，`fork` 继承 | 否：`setrlimit` 只保留 `RLIMIT_CORE`（在进程表里），其余忽略（`rlimit-fork`）；`prlimit` 别的进程是 `EPERM`（`prlimit-other`，`core/syscall.c:381`） | 同左 | 码：同左 | fd 软上限存；其余取新 worker 的 |
| 别的进程的属性（`setpriority`、`/proc/PID/fd`） | 实例 | 否：`setpriority` 是 `ENOSYS`（`priority-other`），`/proc/PID/fd` 是 `EACCES`（`proc-other-fd`） | 同左 | 码 | — |
| 间隔定时器（`setitimer`、`alarm`、POSIX 定时器） | 进程，`fork` 不继承，`execve` 保留 `ITIMER_REAL`、删 POSIX 定时器 | `KernelProcess.timers`，core 的定时器线程（31-timers.md），是（`timers-fork`、`timers-exec`）；`ITIMER_VIRTUAL`、`ITIMER_PROF` 未做 | 同左 | 同左（core，未运行） | 不存 |
| pidfd | 描述（指向进程） | 是：core 的描述，引用进程表记录（d0b69b32） | 同左 | 码 | — |
| cwd、root、umask | 进程（`CLONE_FS` 可共享） | `KernelFiles`，`fork` 复制，是 | `fork` 交接，是 | 是（码） | PROCESS 记录 |
| 挂载命名空间 | 实例（一个命名空间） | `KernelMountSpace`，实例共享内存，是（`tests/linux/fuse.c`） | 是 | 否（码）：`mount(2)` 是 `EPERM` | 运行时挂载存在时拍摄拒绝 |
| `/proc/<pid>` | 实例 | 进程表里的记录，是（smoke 的 `proc-child-*`） | 是 | 码 | 生成的文件存文本 |
| 目录项缓存、属主缓存的一致性 | inode | dcache 日志（`KernelInstanceShared.dcache`），是（`dcache-rename-other-*`、`chmod-other-*`） | 是 | 码：没有日志，只信任不可变的文件系统 | 宿主状态，不存 |
| tmpfs（`/dev/shm`；Windows 的 `/tmp`） | 实例 | 实例共享内存，是 | 是 | 否（码）：没有实例共享内存时每个进程一棵树（`core/instance.h` 的 `tmpfs` 注释） | TMPFS 节，跨宿主可以（`/dev/shm` 同名） |
| loopback、DNS fake-ip | 实例（网络命名空间） | 实例共享内存，是 | 是 | 宿主（码） | fake-ip 表存；loopback 不存（socket 本来就关闭） |
| ptrace | 实例 | 没有 | 没有 | 没有 | — |

## 3. 确认的缺口，按危害排序

"危害"按两件事排：多常见的程序会碰到，碰到时是不是悄悄出错（挂起、数据错乱）而不是明确失败。

| # | 缺口 | 宿主 | 后果 | 依据 |
| --- | --- | --- | --- | --- |
| G1 | ~~共享 futex 不跨进程唤醒~~ Windows x64 已修（4.3）；macOS 等 G11 | Windows x64、macOS | 进程共享的互斥锁、条件变量、`sem_t`（Python `multiprocessing` 的锁和信号量、PostgreSQL、LMDB、Chromium 的共享内存同步）里的等待者睡到超时或者永远睡下去；只有自旋或者带超时的程序侥幸能用 | 探针（Windows 8 项）；macOS 码 |
| G2 | fork 后的事件对象 | Linux x86-64 和 Windows x64 的共享事件对象、宿主管道和已接入的 TCP/UDP 可向无目标 fd 的 epoll 等待者报告就绪。Windows x64 已交接 signalfd、TCP listener、已连接的 TCP 和 UDP 描述（含代理关联和 DNS 合成队列） | 共享描述生命周期与并发收发 | 探针 |
| G3 | tmpfs 打开文件描述和 FIFO | Linux x86-64 和 Windows x64 已共享普通文件的偏移、标志和 FIFO 的缓冲。macOS 等 G11 | 跨进程 I/O | 探针 |
| G4 | core 自己记的锁 | Linux x86-64 的 tmpfs 和 Windows x64 的 tmpfs、宿主磁盘文件接入实例表。macOS OFD 锁等 G11 | 跨进程互斥 | 探针 |
| G5 | 宿主描述的状态标志是每个进程的 | Windows x64 | 子进程对继承的管道或文件设 `O_NONBLOCK`/`O_APPEND`，父进程看不到（或者反过来）；少见但难查 | 探针 |
| G6 | `SCM_RIGHTS` 传不了进程级对象 | Linux、Windows | Linux x86-64 和 Windows x64 已支持 tmpfs 普通文件、eventfd、tmpfs FIFO、timerfd、memfd 和使用实例关注表的 epoll。Linux x86-64 和 Windows x64 已能传递 TCP listener、已连接 TCP 和 UDP。`/dev` 的设备和 signalfd 按 5.6 的"只有身份和状态标志的文件"传递。含进程内关注项的 epoll 返回 `EOPNOTSUPP` | 探针；90-known-defects.md 已列 |
| ~~G7~~ | 已修：POSIX 消息队列是实例的（`core/ipc/mqueue.c`，`mqueue` 文件系统；`shadow-scope` 的 `mqueue` 通过），SysV IPC 见 28-sysv-ipc.md | Linux、Windows、macOS | 明确失败（`ENOSYS`），多数程序有退路 | 探针 |
| G8 | 没有 memfd | Linux、Windows | 明确失败（`ENOSYS`）；Chromium、Wayland、systemd 有退路但走慢路径 | 探针 |
| G9 | 别的进程的属性、rlimit、间隔定时器、pidfd | 全部 | `setrlimit` 悄悄不生效（`ulimit -n` 无效）；`prlimit -p` 失败 | 探针 |
| G10 | inotify 永不触发 | 全部 | 文件监视的程序（编辑器、构建监视）不刷新，悄悄 | 探针 |
| G11 | macOS 接入 `KernelInstanceShared` | macOS ARM64 | 已共享 `/dev/shm` 和 socketpair 队列，普通文件可通过 SCM_RIGHTS 跨进程传递。具名 AF_UNIX、事件对象、共享 futex 和进程控制仍分阶段接入 | 探针 |
| R1 | Windows `pread`/`pwrite` 临时移动共享的文件指针 | Windows x64 | 另一个进程同时 `read` 用错偏移 | 码（注释自己说了） |
| R2 | Linux worker 上宿主文件 POSIX 锁的属主是宿主进程 | Linux | `vfork` 父子共用宿主进程，子进程重复打开再关闭同一文件会释放父锁，子进程加锁以父 PID 持有，退出后仍在 | 同一 ELF 的两个探针已确认，Linux worker 的实例 tmpfs 两项通过 |

当前实现状态见 [23-roadmap.md](23-roadmap.md) 和 [90-known-defects.md](90-known-defects.md)。

## 4. 共享内存对象的身份

### 4.1 为什么需要

三件事都要回答"这两个进程里的两个地址是不是同一块内存的同一个字节"：

1. **共享 futex 的键。** Linux 用 (inode, 页内偏移)：私有映射退回地址。我们今天的键是地址加 `private_key = 0`，在一个进程里够用，跨进程没有意义。
2. **文件锁。** 今天按 `KernelFileId`（`stat` 的 dev 和 ino）找（`core/sys_file.c` 的 `lock_file_id`），对 tmpfs 是对的身份，只是锁表在进程内；对没有 inode 的对象退回进程内的地址，跨进程没有意义。
3. **共享映射的一致性和双映射代码的失效。** 90-known-defects.md 的"双映射代码的失效是全局的"和"另一个进程写同一对象不会使翻译失效"要按对象记录别名；[05-engine.md](05-engine.md) 已经提了"按对象（dev/ino、memfd）"。

再加上快照（第 7 节）：多进程快照里同一块共享内存只能存一次，各进程的映射引用它。

### 4.2 设计（已建，`core/object.h`）

```c
// core/types.h
typedef struct { uint32_t index, generation; } KernelObjectId; // {0, 0}：没有

// core/object.h
enum {
    KERNEL_OBJECT_TMPFS_NODE = 1, // tmpfs 文件：key[0] 是它的身份（KernelFileOps.memory_object）
    KERNEL_OBJECT_ANONYMOUS = 2,  // MAP_SHARED|MAP_ANONYMOUS：没有键，记录本身就是对象
    KERNEL_OBJECT_HOST_FILE = 3,  // 宿主文件：key 是 KernelStat 的 dev 和 ino
};
typedef struct { uint32_t kind, generation, holds, next_free; uint64_t key[2]; } KernelObjectRecord;
typedef struct { uint32_t object; int32_t pid; uint32_t next, reserved; } KernelObjectHold;
typedef struct {                  // KernelInstanceShared.objects，没有指针
    _Atomic uint32_t lock;        // kernel_ptable_lock_word
    uint32_t records_used, holds_used, free_record, free_hold;
    KernelObjectRecord records[KERNEL_OBJECTS];  // 1024；记录 0 不用
    KernelObjectHold holds[KERNEL_OBJECT_HOLDS]; // 8192 个（对象，进程）对
} KernelObjectTable;
```

- **表在 `KernelInstanceShared` 里**，一个锁字（`kernel_ptable_lock_word`，持有者死了可以接管），和 tmpfs 的记录同样的做法。记录重用时 `generation` 加一（永远不是 0），旧号认不出新对象（`kernel_object_key` 回 `ESTALE`）。种类和号都只在这一次运行里有意义：快照存的是键（REGION 种类 1 的挂载名和 inode），不存号。
- **谁给号。** `mm_map`（`core/mm/mm.c`）在建共享映射时：匿名的每次一个新对象；文件的按 `MmSource.object` 这个键查找或登记（tmpfs 文件的身份，宿主文件 `stat` 的 dev 和 ino）。宿主只报告它有的：Linux 和 macOS 是 `st_dev`、`st_ino`，Windows 是卷序列号和文件索引（`host/win32/nt.c` 的 `nt_stat`），由 worker 填进 `MmSource`（`worker/linux_x86_64.c` 的 `map_file`、`host/win32/image.c` 的 `map_shared_file`）。快照恢复的共享映射同样登记（`core/snapshot/snapshot.c`：tmpfs 文件按键，共享匿名内存每段一个新对象）。
- **映射记住号。** `GuestRegion.object` 是 `KernelObjectId`，`offset` 是区域起点在对象里的偏移；`mremap`、拆分和合并都带着它们（`piece`、`coalesce`）。共享 futex 的键是 `(region.object, region.offset + (address - region.start))`。
- **持有。** 一个进程的内存映射着一个对象时持有它，每个（对象，进程）一条，记在**地址空间的主人**（`KernelProcessTable.self`）名下，所以 vfork 子进程的映射算父进程的。`mm.c` 的 `record` 每改一次区域表就放掉没有区域再提到的对象（`kernel_objects_unlisted`）；`fork` 的父进程在子进程存在之前替它持有（`kernel_objects_fork`，跳过 `MADV_DONTFORK` 的区域；失败时撤销），放在 `kernel_files_fork_prepare` 旁边（两个 worker 的 `fork` 路径）；整张区域表被换掉时（Windows 进程内的 `execve`，`windows_image_release`）用 `kernel_objects_forget`；进程死了由 `kernel_instance_process_gone` 一起放掉（`kernel_objects_process_gone`）。没人持有的对象就没了。
- **`GuestMemory.objects`** 指向本进程的视图；为 NULL（macOS、Windows ARM64：没有实例共享内存）时映射不登记，所有 futex 都是私有键。
- **以后用它的。** 打开文件描述（5.2）、锁（5.5）按对象号找；快照 OBJECTS 节（7.3）存对象一次、各进程引用。今天都还没用。

### 4.3 共享 futex 表（修 G1，已建，`core/futex.h`）

- **键。** `kernel_futex_key(memory, address, private_op)`：带 `FUTEX_PRIVATE_FLAG`、字在私有映射上（Linux 的 `KindSharedPrivate`，对应 `(mm, address)`）、或者内存没有对象表时，键是地址，`object` 为空；否则按区域表二分查找，键是 `(对象号, 偏移)`。私有操作不查区域表，快路径不变。
- **两张表。** 私有键照旧在进程自己的 `KernelFutexTable` 里（桶是进程内的互斥锁，等待者在栈上，没有宿主调用）。共享键在 `KernelInstanceShared.futexes`（`KernelSharedFutexTable`）里：64 个桶，每桶一个锁字和一条队列；1024 条等待者记录 `{pid, tid, key, mask, next, prev, state, bucket, KernelWakePoint}`，进程用 CAS 认领空记录（`pid` 为 0）。`KernelFutexTable.shared` 指向本进程的视图（`kernel_futex_share`，Windows x64 worker 在 `open_instance` 里设；`kernel_futex_reset_after_fork` 保留它）。
- **等待。** 认领一条记录，关注它的唤醒点并 arm（`core/wake.h`，与 `AF_UNIX` 同一套门铃和中继），然后在桶锁下检查字的值、入队；放开桶锁和系统调用的外层锁，在本线程的 blocker 上可中断地睡；醒来在桶锁下看 `state`（被 requeue 移到别的桶时跟着 `bucket` 走）。超时按原来的时钟换算；信号经 `kernel_blocker_wait_interruptible` 结束等待（`EINTR`，和私有表一样由系统调用重启规则处理）。没被唤醒的自己出队，最后释放记录。
- **唤醒。** 在桶锁下找同键、`mask` 相交的记录，标 `WOKEN`、出队，记下它们的下标；放开桶锁之后（锁字不跨宿主调用）逐个 `kernel_wake_notify`。等待者要么在桶锁下看见标记，要么通知到达它事先 arm 过的门铃，不会丢。通知到一条已经被别人重新认领的记录，只是让新等待者多醒一次、再看一眼。
- **requeue 和 wake_op。** 同一张表里 requeue 在两个桶锁下把记录移过去（改键、改 `bucket`）；从私有键到共享键或反过来不能移（等待者睡在哪张表上不能变），改为唤醒本该移动的那些（`wake + move` 个，`CMP_REQUEUE` 的值在源桶锁下检查）：调用 `FUTEX_WAIT` 的代码本来就要处理假唤醒。`FUTEX_WAKE_OP` 先做原子操作，再在各自的表里唤醒两个键（第二个键的等待者在桶锁下读字，所以不需要同时持两把锁）。
- **PI 和 robust。** `kernel_futex_table_words` 的 wait/wake 按不带 `FUTEX_PRIVATE_FLAG` 的键走（`KernelFutexWords.wake` 多了 `memory` 参数），所以 `kernel_futex_pi` 和 robust 链的唤醒在共享内存上跨进程；`CLONE_CHILD_CLEARTID` 的唤醒同样（`kernel_futex_wake_word`）。
- **满了。** 1024 条记录都被占用时，等待者检查字之后最多睡 1 毫秒并返回 0（假唤醒），调用者重新检查、重新等待：变慢，不出错。
- **进程死亡。** `kernel_instance_process_gone` 调 `kernel_futex_shared_process_gone`：把这个进程的记录出队并释放。在那之前，一次唤醒可能落到一个正在死去的进程的等待者上；Linux 上被杀的线程离开等待之前也会这样。
- **fork、vfork、execve。** fork 子进程从空的私有表开始，共享表里没有它的记录；vfork 子进程在父进程的宿主进程里等待，记录记在父进程名下；Windows 的 `execve` 在同一个宿主进程里换程序，等待者已经都不在了。
- **快照。** 两张表都不存：冻结让每个等待结束，恢复后系统调用重启、重新登记，所以恢复出来的实例从空表开始。
- **Linux 的加速器。** Linux worker 继续直接用宿主 futex，不走共享表（宿主按自己的 inode 和偏移配对，和我们的键一致）；对象表照样登记，快照按它找 tmpfs 文件。条件是同一个对象的所有等待者和唤醒者都在 Linux worker 上（实例只有一种宿主，今天总是如此）。
- **macOS。** 没有实例共享内存（G11），`shared` 为 NULL，行为不变：编译过（检查 G、B），没有在 macOS 上运行过。有了 `KernelInstanceShared` 之后同一份代码直接可用，只要像 Windows 那样设 `memory.objects` 和 `kernel_futex_share`；`os_sync_wait_on_address` 带 `OS_SYNC_WAIT_ON_ADDRESS_SHARED`（macOS 14.4 起）可以做加速器。
- **Windows** 用的是进程门铃加中继线程（`host/win32/wake.c`），中继按唤醒点分发到线程的 blocker，不需要每线程的事件。

## 5. 每个缺口的修法

每一条都是：core 里一份与宿主无关的实现，加上薄的宿主适配。不复制代码：同一个对象不在 Linux、Windows、macOS 各写一遍。

### 5.1 G1 共享 futex

已修（Windows x64），见 4.2、4.3。宿主适配：Windows 用已有的进程门铃；Linux 无需（宿主 futex）；macOS 先要 G11（未测）。测试：`tests/core/test_shared_futex.c`（对象表的身份、持有、上限和代数；futex 键；真实的两个进程经 `MAP_SHARED` 内存和同一个 memfd 的两个不同地址的视图：跨进程唤醒、requeue、wake_op、私有到共享的 requeue 退化成唤醒、超时、等待中被杀的进程的记录被清掉、记录用尽时的假唤醒）；探针 `futex-shared-*`、`pthread-*-pshared`、`sem-pshared` 从 Windows 的清单上拿掉，新增 `futex-requeue-pshared`（跨进程 `FUTEX_CMP_REQUEUE`）、`robust-mutex-pshared-exit`（属主退出时等待者在另一个进程里拿到 `EOWNERDEAD`）、`sem-pshared-exec`（两个无亲缘关系的进程经 `/dev/shm` 的 tmpfs 文件共用 `sem_t`），三个宿主上都通过；smoke 的 `robust-mutex-process-waiter` 同时通过，从清单上拿掉。

### 5.2 G3、G5 打开文件描述提成实例级记录

Windows x64 继承的宿主文件及管道在首次跨进程交接时取得实例对象号。父子进程通过同一条记录读写状态标志，`F_SETFL` 在描述自己的锁下更新。宿主偏移仍由 Windows 句柄共享。fork 和 vfork + exec 的交接复用同一条记录。

```mermaid
flowchart LR
    Parent["父进程的 fd"] --> ParentFile["父进程的文件包装"]
    Child["子进程继承的 fd"] --> ChildFile["子进程的文件包装"]
    ParentFile --> Shared["实例记录：对象号、状态标志、锁"]
    ChildFile --> Shared
    ParentFile --> Host["Windows 打开对象：共享偏移"]
    ChildFile --> Host
    Separate["同一路径独立 open 的 fd"] --> Local["独立的打开描述及标志"]
```

第一步已接到 Linux x86-64 和 Windows x64 的 tmpfs 普通文件。实例对象表为描述分配带代数的对象号并按 pid 记引用，偏移、状态标志、inode 和原打开名称放在 tmpfs 共享记录里。Windows 的 fork 和新 worker 的 exec 交接通过对象号接入同一描述。最后一个持有者被回收后，由下一次 tmpfs 操作释放 inode 和名称，broker 可以继续处理宿主句柄请求。

描述是一个有引用计数的对象，fd 表只持有引用。描述必须在实例共享内存里才能被两个宿主进程看到。

- **记录。** `KernelDescriptionRecord`（实例共享内存）：对象号、种类、偏移、状态标志、`F_SETOWN` 的属主、进程引用计数（按 pid 记，进程死时由 `kernel_instance_process_gone` 放掉）、底层对象的号（tmpfs 节点、宿主文件、eventfd……）。
- **什么时候提升。** 只在描述第一次被第二个进程持有时（`fork`、`SCM_RIGHTS`；`vfork` 不需要），由 `kernel_files_fork_prepare` 一类的钩子提升，之前留在进程内，单进程的程序没有额外开销。这就是 `AF_UNIX` 端点今天的做法（`kernel_files_fork_prepare`、`kernel_unix_file_adopt`），推广到所有描述。
- **偏移归谁。** core 的文件（tmpfs、生成文件）：偏移就在记录里，读写在锁下更新。宿主文件：宿主共享的描述已经共享偏移（Linux、macOS 的宿主 `fork`，Windows 的 `DuplicateHandle`），宿主是加速器；记录只存身份，快照时仍问宿主。共享描述的状态标志以记录为准。
- **Windows `fork`。** 普通文件在 `PART_HANDOFF` 中携带描述号，子进程按号接到同一条记录（`core/task/exec_record.c`）。
- **tmpfs FIFO（G3 的另一半）。** Linux x86-64 和 Windows x64 按设备号和 inode 在实例共享区找到同一个环形缓冲。读写端分别持有带代数的描述号，最后一个描述关闭后释放缓冲。阻塞打开和 I/O 经门铃等待。Windows 的宿主目录还缺 FIFO 节点。

### 5.3 G2 Windows `fork` 的继承

- TCP listener、已连接的 TCP 和 UDP：`core/net/socket_state.h` 保管实例级打开描述的 guest 地址、UDP 对端和选项。通用描述记录持有身份、状态标志和锁，`core/task/exec_record.c` 按描述号交接，dup 出来的 FD 共用同一个描述。Windows 在子进程挂起时由 `host/win32/socket_handoff.c` 用 `WSADuplicateSocketW` 生成针对目标 PID 的数据。子进程接入同一个宿主 socket，承接既有收发队列。各进程独立关闭自己的句柄。Linux 原生 fork 复用同一个状态记录。已完成 SOCKS CONNECT 的 TCP 连接也保留 guest 对端。
- UDP egress：relay 地址、DNS 应答 FIFO 和转发地址映射归 `core/net/socket_state.*`，按打开描述编号和代次共享。首次使用代理的持有者协商关联，broker 保管它的宿主 TCP 控制连接，最后一个持有者关闭或退出后回收。Windows 用 Winsock 将控制连接交给 broker，fork 和 vfork + exec 沿原有路径交接 UDP 数据 socket。DNS 合成队列和原生 UDP 的可读性一起送进共享 epoll。
- eventfd、timerfd 和 epoll 随 fork 和 vfork + exec 按描述号交接。signalfd 交接掩码和非阻塞标志，新 worker 用自己的信号队列重建监听。交接流由同一个 build 读写，历史快照仍使用各自已有的段。

### 5.4 G2 eventfd、timerfd、epoll 进实例

Linux x86-64 和 Windows x64 在共享实例中使用 `core/event/shared_events.h` 和 `core/event/shared_pipe.*`。进程内的描述包装持有对象号和本地等待队列。后台门铃把共享状态变更送到订阅的进程，timerfd 的到期时间仍由等待者按时钟计算。

共享 epoll 可以查看 eventfd、timerfd、AF_UNIX、tmpfs FIFO、继承的宿主管道和已接入交接的 TCP/UDP 的就绪状态，即使等待者已经关闭目标 fd。关注项用描述身份和注册时的 fd 号匹配，跨进程共用 edge-triggered 和 one-shot 状态。TCP 进入监听或已连接状态后可以注册共享关注项，先前注册的本地关注项继续由注册进程维护。

嵌套 epoll 的上层边沿由下层关注项的就绪变化驱动。core 在采样时记录下层各来源的就绪位和代数，并为有新就绪的 epoll 推进可读代数。上层关注项各自记录已交付的代数。这样即使两次等待之间没观察到下层变空，也能报告读空再写入产生的新边沿。

**每个管道一把锁。** 实例的管道（`core/event/shared_pipe.c`）原来共用一把锁字（`KernelSharedFifos.lock`）：任何进程读写任何管道都要拿它，所以几个进程同时读写各自的管道时是一个接一个地做。现在每个管道有自己的锁字（`KernelSharedFifo.lock`），读写、poll、状态标志、`O_ASYNC` 只拿它；存储的锁只管槽位（哪些管道和端在用：槽池、`find_pipe`、`lookup_end_slot`）和预留的页数。决定管道和端是谁的字段（inode、设备号、槽的代数、读者写者和打开的计数、端所属的管道和对象号）在两把锁下改，所以拿任一把都能读；队列、读写代数、权限位、`O_ASYNC` 链和端的标志只在管道的锁下改。两把都要时先拿存储的。页池的占用位图改成原子操作（`core/event/pipe.c` 的 `claim_pipe_page`：原子 OR 要看到该位原来是 0；释放用原子 AND），提交的高水位用 CAS 只增不减，重复提交同一段内存无害。`tests/linux/pipe_parallel.c`：四个进程同时各自写读一个也被别的进程持有的管道（非阻塞，每次 64 字节），与一个进程单独做比；本容器（Intel Xeon 2.30GHz，4 个 vCPU）上交替各跑两次：原生 345 对 349、339 对 340 ns（1.0 倍），改前 773 对 3757、784 对 4076 ns（4.9、5.2 倍），改后 834 对 1061、824 对 1123 ns（1.27、1.36 倍）；AMD EPYC 9754 上原生 914 对 911 ns（1.0 倍），改前 888 对 2475、889 对 2206 ns（2.8、2.5 倍），改后 934 对 1286 ns（1.38 倍）。超过 2.5 倍算失败（check L）：改前的 worker 在 4 个 vCPU 的容器上每次都失败，在 EPYC 上时过时不过。剩下的 1.3 倍还没分开看：每次写都通知实例级的 `events->changed` 唤醒点（一条所有进程都写的缓存行），页池位图的同一个字也在几个进程之间来回。管道有 epoll 关注时，读写还要拿实例的事件锁（`kernel_shared_epoll_fifo_changed`），那把锁仍是全实例一把。

共享管道的独占订阅按队列及其生命周期组织。通过不同打开描述关注同一个 FIFO 的等待者共用一张订阅表，各关注项仍通过原描述匹配和回收。数据就绪按队列通知普通等待者和一个匹配的独占睡眠者，对端关闭时通知所有已就绪的等待者。

宿主对象的就绪状态归 `core/event/host_ready.*`，以实例内打开描述的编号和代次为键。持有者通过本地门铃转发线程探测有关注项的原生管道和 socket，再将观测结果写入实例并唤醒等待者。`host/posix/host_events.c` 和 `host/win32/fd_events.c` 提供原始就绪查询。关注项不保留宿主句柄，最后一个持有者关闭或退出后清理。转发线程以 5 ms 为间隔重查宿主状态。一个 socket 操作（收发数据、接受连接）只重查它自己的源（`kernel_host_ready_refresh`），不经 `host_requests`；`host_requests` 只在 `epoll_ctl` 加入宿主描述、进程退出和 Darwin 的信箱、生命周期与作业通知时移动，转发线程见它移动就把本进程登记的源全部重查一遍；登记、恢复和 fork 后的子进程也要求立即重查（`KernelHostReadyLocal.kick`）。所以别的进程持有的宿主描述，状态在持有者不读不写时变了（对端发来数据、关闭），最迟在持有者下一次 5 ms 重查时被看见。`kernel_host_ready_sample` 的门槛（`requests_seen`、`next_ns`、`kick`）只归转发线程；guest 线程要即时的观测（poll、select 或外层 epoll 看一个 epoll 描述时）用不设门槛的 `kernel_host_ready_sample_selected`。别的门铃（一个管道的读写、一个 futex）不再引起重查：以前每次门铃都对每个登记的宿主描述各做一次 `poll`，一个持有几百个宿主描述的进程每收一条消息就做几百次系统调用。重查把至多 64 个描述放进一次 `poll`（`KernelHostReadyPollMany`，POSIX 的 `host_events_poll_ready_many`；没有它的宿主逐个查）。仅发生于两次观测之间的宿主状态变化可能被合并。

- **eventfd**：一个 64 位计数加一个门铃点，放在 `KernelEventRecord` 里；读写在锁下，等待和 poll 走门铃。这正是 [07-instance.md](07-instance.md) 7.3 原来的计划，只是把"宿主共享内存加宿主管道"换成实例共享内存加门铃（与 `AF_UNIX` 一致，三个宿主一份代码）。
- **timerfd**：状态是 (时钟, 下次到期, 间隔, 已读的到期次数)，到期次数是时间的函数，不需要有人"触发"：读的人现算；poll 的人睡到到期时间（或被 `settime` 的门铃叫醒）。所以它可以放进实例共享内存而不需要后台线程。
- **epoll**：实例共享内存里的关注表，每项是 (被关注描述的号, fd 号, 事件, data)。难点：等待的进程可能不持有某个被关注的描述（Linux 允许，关注项跟着描述走）。对实例级的描述（`AF_UNIX`、tmpfs、eventfd 等）可以直接在共享状态上判定就绪；对宿主对象（宿主 socket）只能由持有它的进程判定，所以宿主对象的就绪要由持有者在门铃上发布（就绪位加门铃），等待者只看位。先做前一类，后一类在 Linux worker 上可以退回"每个进程各自的宿主 epoll"。

  **空闲的关注项不看。** Linux 的 `epoll_wait` 只看就绪链表，代价与就绪的项数成正比，不与关注的项数成正比。这里的收集（`shared_epoll_collect`）原来每次等待都逐项判定就绪，每项拿一次对象表的锁和实例级的 FIFO 锁：wineserver 的 epoll 关注几百个管道和 socket，每个请求都要走一遍。现在一项判定为未就绪，且它的源会把每一个可能使它就绪的变化告诉关注它的 epoll（`source_notify`），这一项就从 epoll 的关注链（`KernelEventRecord.watch_head`）移到空闲链（`idle_head`；两条链都是双向的，`next` 和 `prev`，`KernelSharedEpollWatch.idle` 标明在哪条上），收集只走关注链；源在实例的事件锁下通知它时，它回到关注链的头上。这样的源有管道、eventfd，以及 socket 的可读、错误和挂断。socket 的可写不一定有通知（共享缓冲池释放时不通知），定时器和宿主描述的就绪也不由通知驱动，嵌套的 epoll 和 EPOLLEXCLUSIVE 的项另有规则，这些留在关注链上每次判定，所以只走关注链的另几处（宿主就绪的刷新、嵌套深度、嵌套 epoll 的可读）不受影响：空闲项都未就绪。要看全部关注项的地方先把空闲链并回关注链：快照、回收。每秒一次收集把空闲项全部并回、重新判定（`EPOLL_IDLE_SWEEP_NS`），关闭后无人通知的目标在那时释放；按次数（每 64 次）并回，会让每次等待都摊上一份全部关注项的代价。最初没有分链，只用源的唤醒点序号判断“没动过”并跳过，有两个问题：管道先通知 epoll、后移动唤醒点，等待者在两者之间醒来，看见序号没变就跳过，然后睡下再也没人叫醒（`epoll_many` 在那个实现上约三成次数卡住）；跳过也还是要走一遍每一项的结构，本容器上每个空闲项仍要约 10 ns。`tests/linux/epoll_many.c`：一个服务进程关注 12 个或 1050 个空闲描述（TCP 回环连接、socketpair、管道，按 `RLIMIT_NOFILE` 缩小）加一个请求管道，另一个进程经它往返，量服务进程每次往返的 CPU 时间，多的比少的超过 2.5 倍就失败。机器忙时 worker 下的一次往返时而约 3 µs、时而 15 到 35 µs，少的和多的都会这样：这个慢的模式不随空闲描述的多少变（300 个和 1050 个一样），原因还没查清（拆开看过：`epoll_pwait` 里的刷新、收集和订阅合计每次 1 到 3 µs，两边一样；进程间的锁没有争用；多出来的在管道的读写里，大半是系统时间，像是跨进程唤醒要经对方的转发线程、多一次宿主线程切换，机器忙时切换更贵）。所以测试至少做 5 轮、至多 20 轮，多的最好成绩进了少的最好成绩的 2.5 倍就停；失败时打印每一轮。本容器负载 6 到 8 时 6 次都过（5 到 17 轮）；只做 5 轮时同样的负载下约一半失败。本容器（4 个 vCPU，负载 4 到 9）：原生约 1.0 µs 对 0.9 µs；修复前的 worker 2.9 µs 对 81.5 µs（28 倍）；只跳过不分链时 2.5 到 3.4 µs 对 9 到 17 µs（3.8 到 6.2 倍，检查 L 失败）；分链后 2.5 到 2.8 µs 对 2.5 到 3.4 µs（1.0 到 1.3 倍）。AMD 构建机（三轮交替，机器上另有 CI 作业）：原生 3.0 对 3.1 µs；修复前 8.5 到 8.7 µs 对 48 到 64 µs（5.5 到 7.4 倍）；只跳过不分链时 7.7 对 9.5 µs（1.2 倍）；分链后 7.9 到 8.9 µs 对 8.0 到 8.5 µs（1.0 倍）。**`epoll_ctl` 不走 epoll 的关注项。** 它按目标找：目标的源本来就有一条关注它的项的链（`KernelEpollSourceList`），一个描述通常只有几个 epoll 关注，`find_shared_watch` 在这条链上找属于这个 epoll、这个描述符号的那一项，在关注链还是空闲链上都直接摘下（`take_watch`）。原来每次都逐项走关注链并判定目标是否还在。目标已经没了的项由收集、回收和快照释放，`epoll_ctl` 只在关注项用尽时才逐项清一遍（`drop_gone_watches`）。`tests/core/test_epoll.c` 的 `check_many_watches`（检查 E）验证增删改和短等待的轮转。本容器（4 个 vCPU，交替 4 轮的中位数，5 万次）：关注 400 个 eventfd 的 epoll 上 `EPOLL_CTL_MOD`，原生 9.2 ms，之前 153 ms，现在 19 ms；只关注一个管道时一增一删从 37.8 ms 到 39.1 ms。
- `signalfd` 不需要搬：它读的是读者自己的信号，Linux worker 的语义已经对；Windows 只需要随 `fork` 交接（5.3）。
- inotify（G10）不是作用域问题，但它的正确实现也要 inode 作用域的监视表（按对象号）和实例级的事件队列；放在 dcache 日志（`KernelDcacheJournal`）旁边，因为两者记的是同一批名字的变化。

### 5.5 G4 锁

Linux x86-64 的 tmpfs 和 Windows x64 的 tmpfs、宿主磁盘文件用实例锁表。核心锁集按设备号和 inode 匹配。POSIX 锁按 guest pid 记账，core 在关闭该 inode 的任一描述符时释放进程的锁。对于使用宿主记录锁的文件，core 在同一个关闭路径请求宿主解锁，即使其他 guest FD 仍引用源打开描述。OFD 和 flock 按带代数的对象号记账，fork 后继承的描述可以解除同一把锁。最后一个跨进程引用消失或属主退出时，回收记录并响门铃。

匿名管道和 tmpfs FIFO 由 core 的实例锁表协调。读、写两端按 inode 冲突，各自的 OFD 锁跟随打开描述。端点只剩 `SCM_RIGHTS` 队列中的引用时继续保留 OFD 锁，丢弃队列里的最后一个引用时回收（`fd.pipe-record-locks`、`fd.fifo-record-locks`）。

tmpfs 目录复用实例打开描述。目录位置和 OFD 锁随同一个描述经过 fork、exec 和 `SCM_RIGHTS`，POSIX 锁仍按 inode 和进程归属（`fd.tmpfs-dir-record-locks`）。

AF_UNIX socket 使用同一实例锁表。其锁身份由独立的 socket 命名空间和带代次的端点引用确定。POSIX 锁仍归 guest PID，OFD 锁随端点经过 fork 和 `SCM_RIGHTS`，在端点失去最后一个引用时释放（`fd.unix-record-locks`）。

Linux 的宿主文件锁也和实例外进程互斥。`fd.posix-lock-host-peer` 把一个原生进程和 guest 放在同一 inode 上，验证原生进程的 POSIX 锁会阻挡 guest 的 POSIX 和 OFD 请求，guest 持有的两种锁也会阻挡原生进程。关闭 guest 的重复 FD 会释放 guest 的 POSIX 锁，保留仍有引用的 OFD 锁。调整 Linux 的 `vfork` 锁属主时，这些冲突和释放行为都要保留。

实例锁表在发布进程的退出状态前回收它的 POSIX 锁。broker 回收进程时，进程表先认领退出，锁表清理完成后再让父进程收到退出通知并从 `waitpid` 返回。tmpfs 上的子进程跨 `vfork` 和 `execve` 保持同一锁属主，退出后父进程可立即取锁（`fd.posix-lock-vfork-exec-tmpfs`）。Linux worker 的宿主文件路径里，子进程在 `execve` 前拿到的 POSIX 锁实测仍挂在父宿主进程（`fd.posix-lock-vfork-exec`）。

Linux 的原生 POSIX 记录锁按宿主 `files_struct` 区分属主，对外报告加锁方的宿主进程号。当前 `vfork` 父子共用同一宿主 FD 表。子进程关闭继承的 guest FD 时，父进程的引用仍保留宿主 FD。子进程重新打开同一 inode 再关闭时，宿主会释放父进程的锁。子进程在 `execve` 时因 `FD_CLOEXEC` 关闭别名，实测也会把父子两段锁一起释放（`fd.posix-lock-vfork-exec-cloexec`）。原生 Linux 和 CrossOver 只释放子进程的锁。

在隔离 Linux VM 的最小实验中，为每个逻辑属主设置独立的宿主进程执行原生 `fcntl`。原生观察者能看到两个独立属主，数据 FD 的打开和关闭不改变锁，执行 `execve` 的调用方也能继续使用原来的锁属主。若采用这一方案，core 按 guest PID 决定关闭、`FD_CLOEXEC` 和退出触发的清理。Linux host 负责 IPC、实际加解锁和宿主属主号映射，OFD 锁继续由原打开描述处理。接入时还需验证普通 fork、阻塞请求取消和实例外进程互斥。

实例锁表在同一把锁下检查冲突和登记阻塞的 POSIX 请求。沿当前的冲突锁检查属主的等待链，发现循环时返回 `EDEADLK`。锁范围变化后，检查按当前记录重新查找阻塞者。请求结束或进程退出时清除等待记录。OFD 和 flock 使用打开描述作为属主，沿用原有等待路径。

Linux 宿主文件继续通过宿主内核加锁。Windows x64 的磁盘锁在本实例内协调。缺少实例的 Windows worker 保留原有宿主锁实现。持久化锁记录归入快照格式 1。

每个 inode 一份锁集（`flock` 一份、记录锁一份），`flock` 和 OFD 锁的属主是描述号（5.2 的号，不是进程内的指针），POSIX 锁的属主是 pid。`core/file_lock.h` 的锁集（`kernel_lock_set_try`）已经是"可以放进共享内存的锁集"，Windows 的 `host/win32/file_locks.c` 就是这样用的；把它变成 core 里按对象号找到的实例级锁表，Windows 的那份并进来（它不再是宿主层的东西），tmpfs 和 macOS 的 OFD 锁就有了跨进程的落点。宿主文件在 Linux 和 macOS 上仍用宿主锁（加速器），但要在锁表里记一笔（只是为了快照，见 7.2）。等待经门铃。

### 5.6 G6、G7、G8、G9

- **G6**：Linux x86-64 和 Windows x64 的 tmpfs 普通文件、eventfd、tmpfs FIFO、timerfd、memfd 和实例级 epoll，以及 TCP listener、已连接 TCP 和 UDP，已按 5.2 的描述号传递。AF_UNIX 队列持有在途引用，取出时先为接收 PID 建立临时引用。FD 表复用本进程已有的描述。epoll 的关注项和边沿、单次通知状态保存在共享表中，接收进程可单独持有 epoll FD。tmpfs 描述持有 inode 和原目录项，broker 保管 internet socket 的宿主副本（Windows 是 Winsock 副本，Linux 是发送方 FD 的 dup，接收方取出时再 dup 一份）。其他对象逐类接入。
- **只有身份和状态标志的文件**（`core/fd/shared_status.h`）：`/dev` 的设备（null、zero、full、random、urandom）和 signalfd 除了"是什么"和打开描述的状态标志外没有别的状态。描述第一次被第二个进程持有（`fork`、`SCM_RIGHTS`、vfork 子进程的 `execve` 交接）时才提升成实例的 `KernelDescriptionStatus`：标志加 64 位身份（设备是设备序号，signalfd 是掩码，`signalfd4` 改它）。接收方按 `KernelFileOps.remade_by` 重建文件：设备由打开它的文件系统按挂载键重建（`KernelFsOps.adopt_description`；启动挂载的键是它的 mountinfo 号，运行时挂载的是记录号，交接先让新 worker 加入进程的挂载命名空间并接入运行时挂载，见 43-android-devices.md "init 使用的文件系统"），signalfd 绑定到接收进程（读接收者的信号，和 Linux 一样）。在途引用是 `KERNEL_FILE_RIGHT_STATUS`，exec 交接是 `FILE_STATUS`，两者走同一条路由（`core/task/shared_file.h`）。`fork` 同样提升（5.2 的原则：描述第一次被第二个进程持有时），父子的 `F_SETFL` 共享；只在一个进程里用的描述不提升，没有额外开销。探针：`device-scm-exit`、`device-scm-flags`、`device-vfork-exec-flags`、`device-fork-flags`、`signalfd-scm`（`scope --status-rights`）。
- **宿主文件的实例描述随 SCM_RIGHTS 传递**：宿主文件经 broker 传的是句柄；描述是实例级的宿主文件（宿主 FIFO 的就绪、Windows 上共享的状态标志和锁、无名文件的最后引用）同时带上它的描述号（`KernelFileRight.description` 不再和 broker 持有号共用一个 union，任何种类的在途引用都可以带描述，在途和收据的记账统一）。接收方在包装表里找到已有的包装就复用它，否则用句柄造出文件后接入描述（`KernelFileOps.description`、`join_description`）。
- **宿主目录里的无名文件（`open(O_TMPFILE)`）**：一个原语 `core/host_unnamed.h`，三种宿主各自实现，对 guest 的行为一致：目录里列不出、链接数 0、`/proc/self/fd` 显示 `目录/#INO (deleted)`、能经 fork/exec/SCM_RIGHTS 共享、`linkat` 跟随 `/proc/self/fd/N`（或 `AT_EMPTY_PATH`）给它起名且仍是同一个文件、带 `O_EXCL` 的永远不能起名、最后一个引用关闭时消失。只有 Linux 能给没有名字的文件再起名，所以别的宿主让它在同一卷上留一个暂存名，起名时撤掉：Linux 用宿主的 `O_TMPFILE`；Windows 在目录里建隐藏、临时、关闭即删的文件，宿主名在 namecodec 保留的 `.vu~` 名字空间里（没有 guest 名编码成它，它也解码不成 guest 名，所以列目录和查找天然看不到），崩溃后由宿主删除；macOS 放在目录所在卷的临时项目里（用户临时目录或该卷的 `.TemporaryItems`），最后引用由实例描述的持有者判断。核心的 `linkat` 跟随魔术链接时链接打开的文件本身（`KernelFsOps.link_file`），tmpfs 和 overlayfs 也实现了它。已知偏差：Windows 不保存新文件的权限位（与普通新建文件相同）；macOS 上从别的进程收到的无名文件，`/proc/self/fd` 只显示 `/#INO (deleted)`（不知道原目录）。探针：`tests/linux/tmpfile.c`（Linux worker 对比宿主内核；Windows worker 在 Wine 下手工对比过）。
- **G8 memfd**：Linux x86-64 和 Windows x64 从实例 tmpfs 创建无名节点，描述关联的标签显示为 `/memfd:NAME (deleted)`。封印位属于 inode，fork 和 SCM_RIGHTS 持有同一描述，最后一个 FD 关闭后共享映射保留节点。macOS 的实例接入见 G11。
- **G7 SysV**（已完成，做法见 28-sysv-ipc.md：段不是 `KOBJ_ANON_SHARED` 对象而是实例 tmpfs 的无名文件，`SEM_UNDO` 记在 SysV 区里、在进程退出时应用；原计划如下）：把 `core/ipc/sysvipc.c` 的定长区搬进 `KernelInstanceShared`（它已经没有指针，只是今天放在 macOS 的宿主文件里），段的内存是 `KOBJ_ANON_SHARED` 对象；`semop`/`msgrcv` 的等待换成门铃（去掉 1 ms 轮询）；`SEM_UNDO` 记录是进程级的，存在进程表的记录旁（进程死时 `kernel_instance_process_gone` 回放）。POSIX 消息队列同理，作为 `mqueue` 文件系统的节点。
- **G9**：rlimit 放进进程表的记录（今天只有 `RLIMIT_CORE` 在那里，`kernel_ptable_core_limit`），`prlimit` 别的 pid 就是查表加权限检查；`setpriority` 同样；间隔定时器是进程级的，Windows 和 Linux 共用 core 的定时线程或者 timerfd 的同一套"到期是时间的函数"；pidfd 是一个引用进程表记录（pid 加记录的代数）的描述。

### 5.7 G11 macOS 的实例

ARM64 的第一段闭环复用 `KernelInstanceShared`、实例对象号和 core 的 AF_UNIX 队列。supervisor 创建并保管 backing FD，格式化完成后撤掉自己的映射。sandbox 内的 worker 映射同一份状态，`fork` 继承，`execve` 继续使用本进程的视图。Darwin 的 `/dev/shm` 普通文件从打开起就拥有实例描述，父进程在释放 fork 子进程的启动屏障前为它登记持有关系。supervisor 用自己的进程表和 kqueue 确认宿主退出，sandbox 内的 worker 回收共享对象。具名 AF_UNIX 仍由现有宿主 namespace 处理，实例级事件对象、共享 futex 和进程控制迁移是后续步骤。

## 6. 探针

`tests/linux/scope.c`，静态 musl 程序，每项检查打印 `ok NAME` 或 `FAIL NAME: DETAIL`，最后 `DONE`。每项检查从两个进程看同一个对象；等待一律有上限（子进程 10 秒不结束就杀掉并算失败；futex 等待 3 秒），所以失败的检查不会让套件挂起。文件放在两处：`/dev/shm`（每个 worker 上都是实例的 tmpfs）和 `SCOPE_HOST_DIR`（默认 `/tmp`；Linux worker 的 `/tmp` 是宿主的，wine 下挂一个宿主目录）。锁的检查让子进程**在加锁之前**就存在（`start_later`），否则 Linux worker 上子进程复制了父进程的锁表，会"假通过"。

- `tests/linux/run.sh`：`scope-host` 在宿主内核上跑，必须全部通过；`shadow-scope` 用 Linux worker 跑，失败的必须正好是 `tests/linux/scope_expected_failures.txt` 列的（`tests/linux/known_failures.sh`，和 wine smoke 的已知失败同样的规则：没列的失败算失败，列了却通过的提示删掉）。
- `runtime/tools/wine_smoke.sh`：同一个程序在 wine 下的 Windows x64 worker 里跑，对照 `tests/windows/scope_expected_failures.txt`。
- 清单里每一行注明它属于哪个 G。修一个缺口的提交同时从清单上删掉对应的行。

当前结果：宿主 57 项全过；Linux worker 27 项已知失败；Windows x64 worker 32 项已知失败（G1 的 8 项已修）。

## 7. 快照

### 7.1 原则

- **core 持有每个宽于线程的对象的规范状态。** 宿主对象是加速器，能从 core 的状态重建。这一条今天大体成立（tmpfs、进程表、eventfd、timerfd、epoll 的记录都是 core 的），不成立的地方就是快照的盲区（7.2）。
- **共享对象按身份存一次，各进程存引用。** 同一个打开文件描述被父子共享、同一个 `MAP_SHARED` 区域被两个进程映射、同一个共享 futex 字：存一次，引用它的进程存对象号。否则恢复后变成两个对象，共享就断了。快照要跨版本、跨宿主读回，所以是带版本的记录加显式的对象号，不存指针。
- **瞬态的不存。** 等待者（futex、门铃、锁的等待者）不存：冻结时线程停在安全点，恢复后系统调用重启、重新登记。

### 7.2 只在宿主对象里、core 重建不了的状态

| 状态 | 在哪里 | 今天快照怎么办 | 能否重建 |
| --- | --- | --- | --- |
| 宿主文件的偏移 | Linux、macOS 的宿主描述；Windows 的文件对象 | 拍摄时 `lseek` 问出来存进 PATH 记录 | 能（每个描述一次） |
| 宿主文件的状态标志 | 宿主（Linux、macOS） | 存打开标志 | 能 |
| 宿主管道的缓冲 | 宿主内核 | `tee`/`PeekNamedPipe` 读出存下 | 能；macOS 没有 |
| 宿主 socket 的连接 | 宿主内核 | CLOSED | 不能（设计如此：连接不跨恢复） |
| 宿主文件上的 `flock`、POSIX、OFD 锁 | 宿主内核；Windows 是实例锁表 | **不存** | 不能：core 不知道有哪些锁。5.5 之后锁表在 core，能存 |
| core 的锁（tmpfs） | 进程内 | **不存** | 5.5 之后能 |
| 租约 | 实例共享表 | **不存** | 能（表在 core），只是没写 |
| 宿主 futex 的等待者（Linux） | 宿主内核 | 不需要 | 瞬态：恢复后重新等待 |
| 共享 futex 的等待者（Windows） | 实例的共享 futex 表 | 不存：恢复的实例从空表开始 | 瞬态：恢复后重新等待 |
| 共享匿名内存的身份 | 实例的对象表（4.2）给每个共享匿名映射一个号，宿主的内存（Linux 的共享匿名内存，Windows 的 section）是加速器 | 按每个进程的内容存；恢复时每段连续的共享映射一个新对象 | 单进程能；多进程要 7.3 的 OBJECTS 节把号存下来 |
| `fork` 后共享的描述的身份 | Linux、macOS：宿主描述；core 里是两个各自的 `GuestFileDescription` | 只在一个进程里按指针去重 | 多进程不能，需要 5.2 的描述号 |
| `F_SETOWN`、`O_ASYNC` | core（描述里） | 实例共享匿名管道记录在 PIPE 第 4 版 | 用恢复后的 guest 进程表核对接收者身份 |
| 间隔定时器、rlimit（除 fd 和 core） | 宿主或没有 | 不存 | G9 之后能 |

### 7.3 格式 1 需要的增补

[11-snapshot.md](11-snapshot.md)"格式 1"的节表是按一个进程设计的（PROCESS、THREADS、REGIONS、FILES、DESCRIPTORS 各一节）。不改写它，列出多进程和共享对象需要加的东西，和那一节的用词对齐：

1. **OBJECTS 节（新，必需）。** 实例级的对象表：每个共享对象一条，`u32 对象号`、种类、该种类的记录。种类至少有：共享内存对象（没有名字的，内容是 DATA 里的一个空间；tmpfs 节点继续由 TMPFS 节描述，这里只引用）、打开文件描述（把今天 FILES 节的记录搬到这里，每个描述一次，不论被几个进程持有）、事件对象（eventfd、timerfd、epoll，5.4 之后）、SysV 对象。对象号只在快照内有意义（恢复时重新分配并建映射表），所以不要求和运行时的号相同。
2. **每进程的节带 pid。** PROCESS、THREADS、REGIONS、DESCRIPTORS 改为"每个进程一组"：要么每条记录带 pid，要么节的负载是"u32 进程数，然后每个进程一条嵌套记录（pid，然后该节原来的内容）"。后者和"记录的写法"一致，推荐它。
3. **REGIONS 的种类。** 运行时的区域已经带对象号和偏移（`GuestRegion.object`、`offset`，4.2）。种类 1（tmpfs 的挂载名、inode、偏移）推广为"对象号加偏移"：种类 2 = OBJECTS 里的共享内存对象。共享匿名映射不再按进程的内容存（今天的种类 0 加 `MM_SHARED`），而是存一次对象，内容一个 DATA 空间。`shared_run_end` 的"看不出是不是同一个对象"由对象号回答。
4. **DESCRIPTORS 引用 OBJECTS。** "指向 FILES 的第几条"改为"OBJECTS 里的对象号"。
5. **LOCKS 节（新）。** 每个锁一条：对象号（inode）、种类（flock、POSIX、OFD）、范围、类型、属主（描述的对象号或 pid）。恢复时在 core 的锁表里重建，宿主文件再在宿主上重新加锁（加速器）。5.5 之前没有可写的东西，节先空着。
6. **LEASES、SEM_UNDO、间隔定时器。** 租约随 LOCKS 或单独一节；`SEM_UNDO` 记录和间隔定时器放进每进程的 PROCESS 记录末尾（"记录在末尾增长"的规则就够）。
7. **DATA 的空间。** 空间按对象分，不按进程：每个共享内存对象一个空间，每个进程的私有内存一个空间。块索引的"空间"字段已有，语义从"哪个映射"改为"哪个对象或哪个进程的私有内存"。
8. **恢复顺序。** OBJECTS 在 TMPFS 之后、REGIONS 之前（映射要先有对象），描述在事件对象之前，epoll 的关注项最后关联（今天的 `link` 步骤推广到实例级）。
9. **"尚缺"里"多进程：只保存一个进程；有子进程时拒绝"** 的解除条件就是 1–4：在此之前多进程快照不可能正确，因为 core 没有跨进程的对象身份。

## 8. 修复顺序

1. ~~**对象身份和共享 futex 表**~~（4.2、4.3、5.1）：已建（Windows x64；macOS 等 G11）。收益最大（G1，Windows），范围小（一张表、一种 `KernelFutexWords`、`GuestRegion.object` 推广），而且后面每一步都用对象号。
2. **实例级打开文件描述**（5.2）：修 G3 的偏移和标志、G5，给 7.3 的 OBJECTS 和 G6 提供身份。
3. **Windows `fork` 的继承**（5.3）：internet socket 经 broker，进程级对象先按值交接。
4. **eventfd、timerfd 进实例，tmpfs FIFO 进实例**（5.4、5.2 的 FIFO 部分），然后 epoll。
5. **锁表进实例**（5.5）：修 G4，并让 LOCKS 节有内容。
6. **`SCM_RIGHTS` 传任何描述**（G6）、**memfd**（G8）。
7. **SysV 和消息队列**（G7）、**rlimit、定时器、pidfd**（G9）、**inotify**（G10）。
8. **macOS 的实例**（5.7，G11）可以和 1–2 并行做，但 macOS 上的 G1–G4 要等它。
9. **格式 1 的多进程快照**（7.3）在 1、2、5 之后。
