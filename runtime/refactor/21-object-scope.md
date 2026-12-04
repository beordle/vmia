# 内核对象的作用域：谁和谁共享什么

本文是调查和设计，不是执行记录：这里没有修任何东西。行号和函数名对应提交 `5cc73cc`（`layout` 合入 `integ` 之后）。"探针"指 `tests/linux/scope.c` 里的检查（第 6 节），在宿主内核上全部通过，在 Linux worker（`tests/linux/run.sh` 的 `shadow-scope`）和 wine 下的 Windows x64 worker（`runtime/tools/wine_smoke.sh`）上不通过的那些列在 `tests/linux/scope_expected_failures.txt` 和 `tests/windows/scope_expected_failures.txt` 里。macOS worker 在这台机器上跑不了，它的一列全部"读代码得出"。

参照物是 gVisor 的 Sentry（用户态的 Linux 内核，带检查点和恢复），引用的文件在 `github.com/google/gvisor` 的 `pkg/` 下。它和我们最大的差别是：Sentry 的所有 guest 进程在**同一个**宿主地址空间里，所以"共享"就是两个指针指向同一个 Go 对象；我们的每个 guest 进程是一个宿主进程，共享必须经实例的共享内存或者本身就跨进程共享的宿主对象。下面每一处"照 gVisor 做"都只取它的**模型**（谁拥有、按什么身份找到、快照里存几次），不取它的实现手段。

## 0. 结论

- **原则（第 1 节）。** 每个内核对象声明作用域（线程、进程、打开文件描述、inode、实例）。作用域比进程宽的对象，它的**规范状态在 core 手里**，放在实例共享内存里，或者放在本身就被这些进程共享的宿主对象里且 core 能把它重建出来；宿主对象只是加速器。每个共享对象有一个**跨宿主稳定的身份**（实例内的对象号），按身份找到、按身份存进快照、各进程只存引用。
- **最严重的缺口（第 3 节，按危害排序）。** G1：Windows 和 macOS 上进程共享的 futex 不跨进程唤醒（`PTHREAD_PROCESS_SHARED` 的互斥锁、条件变量、`sem_t`、robust 锁），探针确认（Windows）。G2：Windows 的 `fork` 子进程丢掉 internet socket、eventfd、timerfd、epoll、signalfd（预派生的服务器在 Windows 上不能工作），Linux worker 上 eventfd、timerfd、epoll 在 `fork` 后变成两份，探针确认。G3：tmpfs 文件的打开文件描述（偏移、状态标志）和 tmpfs 的 FIFO 是每个进程自己的，所有宿主都是；Windows 的根是 pack 时 `/tmp` 就是 tmpfs（`host/win32/mounts.c`），所以 shell 里 `{ a; b; } >/tmp/log` 这样父子共写一个描述的写法会互相覆盖，探针确认。G4：tmpfs 上的 `flock`、POSIX 锁、OFD 锁只在进程内有效，探针确认。
- **共同的抽象（第 4 节）。** 三类缺口（futex 键、文件锁、共享映射的一致性和双映射代码的失效）要的是同一个东西：**共享内存对象的身份**，`(对象号, 偏移)`。tmpfs 的节点号和 broker 保管的内存对象已经是它的雏形。提议 `KernelObjectId` 和实例共享内存里的对象表。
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

### 1.3 和 gVisor 的对应

| 我们 | gVisor | 差别 |
| --- | --- | --- |
| `KernelInstanceShared` | `Kernel` 对象及其子对象（`pkg/sentry/kernel/kernel.go`） | 他们的是一个 Go 堆；我们的是没有指针的定长记录，按下标引用 |
| `GuestFileDescription` | `vfs.FileDescription`（`pkg/sentry/vfs/file_description.go`），引用计数，fd 表持有引用（`pkg/sentry/kernel/fd_table.go`，`FDTable.Fork` 只是给每个描述加引用） | 我们的描述在每个进程的内存里，`fork` 后是两份；要共享就要一份放在实例里（第 5.2 节） |
| futex 键 | `futex.Key`：私有键是地址，共享键是 `memmap.Mappable` 加偏移（`pkg/sentry/kernel/futex/futex.go`，`pkg/sentry/mm/syscalls.go` 的 `GetSharedFutexKey`）；共享桶在所有 `Manager` 之间共用（`Manager.Fork`） | 我们没有 `Mappable` 指针，要一个实例内的对象号（第 4 节） |
| 锁 | `vfs.FileLocks`（`pkg/sentry/vfs/lock.go`）：每个 inode 一份，`bsd`（flock，属主是描述）和 `posix`（属主是线程组，OFD 锁的属主是描述），实现在 `pkg/sentry/fsimpl/lock/lock.go` | 同样的模型，锁表放实例共享内存，按对象号找 |
| 快照 | `pkg/state`：对象图按身份存一次，指针存成"第几个对象的第几字节"，读回时重新连上（`pkg/state/README.md`） | 他们的流只能由同一个二进制读回；我们要跨版本、跨宿主，所以是带版本的记录，引用是显式的对象号 |

## 2. 作用域表

每一行：Linux 的作用域；三个 worker 把状态放在哪里，以及 `fork`、`vfork`、`execve`、`SCM_RIGHTS` 和实例里无关进程之间的语义是否成立；快照是否保存、共享对象是否只存一次、能否在另一种宿主上恢复；gVisor 怎么做。"是/否/部分"；探针名用 `代码体`；"码"表示读代码得出。

几个共同事实，表里不再重复：

- Linux worker 和 macOS worker 的 `fork` 是宿主的 `fork`，进程内存（包括 core 的每个对象）被复制；Windows x64 worker 的 `fork` 是从快照重建一个新 worker（`worker/win32_x86_64.c` 的 `spawn_child`），只有被明确交接的东西（宿主句柄、tmpfs 文件、`AF_UNIX` 端点、共享映射的 section、挂载、进程表）到达子进程。
- `vfork` 在三个 worker 上都在父进程的线程上、父进程的内存里运行子进程（`core/vfork.c`），子进程有自己的 `KernelProcess` 和 fd 表副本，但描述对象就是父进程的那些，所以 `vfork` 的共享语义总是成立（探针 `ofd-offset-vfork-*` 都通过）。
- `execve` 换程序不换进程：Linux 和 macOS 在同一宿主进程里，Windows 起一个新 worker 并交接，和 `fork` 走同样的继承路径。
- Windows ARM64 worker 是实例里唯一的进程（没有进程表，没有 `fork`），不在表里。
- 快照今天只存一个进程（[11-snapshot.md](11-snapshot.md)"尚缺"：有子进程时拒绝），"只存一次"指同一进程里多个 fd 共享的描述；跨进程的共享对象今天根本不在快照的模型里，这一列说的是"多进程快照需要什么"。

### 2.1 futex 和同步

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 | gVisor |
| --- | --- | --- | --- | --- | --- | --- |
| 私有 futex（`FUTEX_PRIVATE_FLAG`） | 进程（地址空间加地址） | 宿主 futex，是 | 进程自己的表 `worker.futex`（`worker/win32_x86_64.c:99`），是 | 进程表 `darwin_futex_table`（`host/darwin/guest_futex.c:5`），是（码） | 等待者是瞬态的：冻结时线程停在安全点，恢复后重新发起等待（系统调用重启），不需要存 | `KindPrivate`，桶在 `Manager.privateBuckets`，`state:"zerovalue"`：等待者不存 |
| 共享 futex，`MAP_SHARED` 匿名内存 | inode（共享匿名映射背后的 shmem 对象）加偏移 | 宿主 futex：宿主按自己的 inode 和偏移配对，是（`futex-shared-anon-fork`） | 否：等待者在各自进程的表里，键是地址，`private_key = 0`（`core/futex.c:573`），唤醒到不了别的进程（`futex-shared-anon-fork` 失败） | 否（码，同 Windows） | 同上，瞬态；但字的内容在共享内存里，见 2.5 | `KindSharedMappable`，`Mappable` 加偏移，共享桶 |
| 共享 futex，tmpfs 文件或 `shm_open` 对象 | inode 加偏移 | 宿主 futex（tmpfs 的字节是 memfd），是（`futex-shared-tmpfs`、`futex-shared-exec`） | 否（`futex-shared-tmpfs`、`futex-shared-exec`） | 否（码；macOS 的 `/dev/shm` 本身也是进程自己的，见 2.6） | 同上 | 同上 |
| 共享 futex，宿主文件的共享映射 | inode 加偏移 | 宿主 futex，是（`futex-shared-host-file`） | 否（`futex-shared-host-file`） | 否（码） | 宿主文件的共享映射拍摄时拒绝 | 同上 |
| `PTHREAD_PROCESS_SHARED` 互斥锁、条件变量、`sem_t` | 同共享 futex | 是（`pthread-mutex-pshared`、`pthread-cond-pshared`、`sem-pshared`） | 否：等待者睡到超时（同上三个探针） | 否（码） | 锁字随内存保存；等待者瞬态 | — |
| PI futex（`FUTEX_LOCK_PI`） | 同共享 futex，属主是 tid | core 的 `kernel_futex_pi` 按 guest tid 找属主，等待经宿主 futex（`KernelFutexWords`，`worker/linux_x86_64.c:385`），是（`pthread-mutex-pi-pshared`） | 否：等待在进程自己的表上（`pthread-mutex-pi-pshared`） | 否（码） | 字随内存；属主 tid 随进程表 | `Manager.LockPI`，属主经任务表 |
| robust list | 线程（头）；死掉的属主的锁字 | 头在进程表里；被 `SIGKILL` 的进程由 keeper 走它的链（`core/instance.h` "Keepers"）；唤醒经宿主 futex，是 | 链有人走（`robust-mutex-process` 通过），但唤醒到不了别的进程的等待者（smoke 的 `robust-mutex-process-waiter`，已在 `smoke_expected_failures.txt`） | 码：没有进程表，keeper 不存在 | 头在进程表里，随表保存（PROCESS_TABLE） | `Task.robustList`；exit 时走 |

### 2.2 打开文件描述

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 | gVisor |
| --- | --- | --- | --- | --- | --- | --- |
| 宿主文件的偏移 | 描述 | 宿主 fd 的描述，`fork` 和 `SCM_RIGHTS`（经 broker）共享，是（`ofd-offset-fork-host`、`ofd-offset-scm-host`） | `DuplicateHandle` 的同一个文件对象，文件指针共享，是（同两个探针）；但 `pread`/`pwrite` 先移动共享的指针再放回（`host/win32/host_file.c:174-190`），另一个进程在这中间读写会用错偏移（码，未探） | 宿主 fd，是（码） | PATH 记录里有偏移（core 经 `lseek` 读出），按路径重新打开再 seek，跨宿主可以；但规范状态在宿主内核里，core 自己不知道它，只在拍摄时问 | `FileDescription` 自己的偏移 |
| 宿主文件、宿主管道的状态标志 | 描述 | 宿主 `fcntl(F_SETFL)`，是（`ofd-flags-fork-host`、`ofd-flags-fork-pipe`） | 否：`WindowsFile.flags` 是每个进程的一份（`host/win32/host_file.c:58`），`fork` 时复制（`ofd-flags-fork-host`、`ofd-flags-fork-pipe` 失败） | 宿主，是（码） | 打开标志存在每条 FILES 记录里 | `FileDescription.statusFlags` |
| `O_APPEND` 写 | 描述加 inode | 宿主，是 | `FILE_WRITE_TO_END_OF_FILE`，原子，是（码） | 宿主，是 | — | — |
| tmpfs 文件的偏移和状态标志 | 描述 | 否：`TmpFile` 在进程内存里（`core/fs/tmpfs.c`），`fork` 复制（`ofd-offset-fork-tmpfs`、`ofd-flags-fork-tmpfs`）；`SCM_RIGHTS` 拒绝（`EOPNOTSUPP`，`ofd-offset-scm-tmpfs`） | 否：子进程按 inode 重新打开（`PART_TMPFS_FILES`，`worker/win32_x86_64.c:760`），各有一个描述（同三个探针；90-known-defects.md 已列 Windows 的一条） | 码：macOS 的 tmpfs 是进程自己的整棵树，问题更大（2.6） | TMPFS 记录（挂载名、inode、偏移、打开标志），每个描述一次；跨宿主可以（`/dev/shm` 同名）。多进程时同一描述会在两个进程里各存一次，恢复成两个描述 | `tmpfs.regularFileFD` 是 `FileDescription` |
| `F_SETOWN`/`O_ASYNC` | 描述 | 描述对象里（`core/fasync.h`），宿主 fd 的描述共享，但 core 的 `GuestFileAsync` 在每个进程的内存里：`fork` 后父子各一份（码，未探） | 同左；Windows 还没有 `HostAsync`（smoke 的 `async-*` 已列） | 码 | 不存 | `FileDescription.asyncHandler` |
| `AF_UNIX` socket（含 `socketpair`） | 描述（端点） | 实例共享内存，是（`tests/linux/unix.c`） | 同左，是 | 宿主 socket，是（码） | 拍摄拒绝（"AF_UNIX sockets are not saved"） | `unix.EndpointFD` |
| 宿主 TCP/UDP socket | 描述 | 宿主 fd，`fork` 共享，是（`tcp-listener-fork`）；`SCM_RIGHTS` 拒绝（`tcp-listener-scm`） | 否：`fork` 子进程里这个 fd 不存在（`tcp-listener-fork`）；`SCM_RIGHTS` 拒绝 | 宿主 fd，是（码） | CLOSED：连接不跨恢复（设计如此） | netstack 端点，`state` 里存连接 |

### 2.3 管道和事件对象

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 | gVisor |
| --- | --- | --- | --- | --- | --- | --- |
| `pipe()` | 描述（缓冲在管道 inode） | 宿主管道，是 | 宿主命名管道（`host/win32/host_pipe.c`），继承，是；状态标志见 2.2 | 宿主管道，是 | HOST_PIPE：缓冲里的字节由 `tee`/`PeekNamedPipe` 读出存下，两端按管道键配对，跨宿主可以；多进程时同一管道的键要跨进程相同（Windows 的键是 worker pid 加序号，`fork` 后是否相同未查） | `pipe.Pipe`，缓冲存进快照 |
| 宿主目录里的 FIFO | inode | 宿主 FIFO，是（`fifo-fork-host`） | 否：宿主目录没有 `mknod`（`EPERM`，`fifo-fork-host`） | 宿主，是（码） | — | — |
| tmpfs 里的 FIFO | inode | 否：每个进程一个 `core/pipe.c` 管道（`core/fs/tmpfs.c:1057` `fifo_of`），`fork` 后子进程写进自己的副本（`fifo-fork-tmpfs`） | 否：子进程找不到读端（`ENXIO`，`fifo-fork-tmpfs`） | 码：同左 | 管道内容不存（11-snapshot.md"尚缺"） | 同普通管道 |
| eventfd | 描述 | 否：`core/epoll.c` 的进程内计数器（`KSCOPE_PROCESS`，`tests/core/test_scope.c` 的豁免），`fork` 复制（`eventfd-fork`）；`SCM_RIGHTS` 拒绝（`eventfd-scm`） | 否：子进程里不存在（`eventfd-fork`） | 码：`host/darwin/fd_events.c` 的计数器，进程内 | EVENTFD 记录，每个描述一次；跨宿主可以 | `eventfd.EventFileDescription` |
| timerfd | 描述 | 否（`timerfd-fork`） | 否，子进程里不存在 | 码：进程内 | TIMERFD 记录，到期时间在 guest 时钟上，跨宿主可以 | `timerfd.TimerFileDescription` |
| epoll | 描述（关注项挂在被关注的描述上） | 否：关注表在进程内，`fork` 后各改各的（`epoll-fork`） | 否，子进程里不存在 | 码：kqueue 在 `fork` 后重建（`darwin_fd_events_after_fork`），关注表复制 | EPOLL 记录，关注项按 FILES 序号在全部文件建好后关联 | `vfs.EpollInstance`，`epollInterest` 按 (文件, fd) |
| signalfd | 进程（读的是读者的信号）、描述（掩码） | 子进程的副本读子进程的信号，语义对（`signalfd-fork`） | 否：子进程里不存在（`signalfd-fork`） | 码：同 Linux worker | SIGNALFD 记录 | `signalfd.SignalFileDescription` |
| inotify | inode（监视）加描述（队列） | 否：一个永远不触发的 eventfd（`core/sys_misc.c:160`），同一进程里也不触发（`inotify-other-process`） | 同左 | 同左 | 当作 eventfd 存 | `vfs.Inotify`，监视挂在 inode 上 |

### 2.4 锁和租约

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 | gVisor |
| --- | --- | --- | --- | --- | --- | --- |
| `flock`，宿主文件 | inode 上，属主是描述 | 宿主 `flock`，是（`flock-fork-host`、`flock-inherited-host`） | 实例共享的锁表（`host/win32/file_locks.c`），描述号随 `fork` 交接，是（同两个探针） | 宿主，是（码） | 不存：锁只在宿主内核或 Windows 的锁表里，core 不知道有哪些锁（缺） | `FileLocks.bsd`，属主是描述 |
| POSIX 记录锁，宿主文件 | inode 上，属主是进程 | 宿主 `fcntl`，属主是宿主进程，是（`fcntl-lock-fork-host`、smoke 的 `fcntl-getlk`、`fcntl-setlkw`）。不确定（码）：`vfork` 子进程在父进程的宿主进程里运行，它的锁记在父进程名下；worker 自己打开再关闭同一文件会按 POSIX 规则放掉 guest 的锁 | 实例锁表，是（`fcntl-lock-fork-host`） | 宿主，是（码） | 不存（缺） | `FileLocks.posix`，属主是线程组 |
| OFD 锁，宿主文件 | inode 上，属主是描述 | 宿主，是（`ofd-lock-fork-host`） | 实例锁表，是 | 否（码）：Darwin 没有 `F_OFD_SETLK`，`host/posix/host_file.c` 交回 core，core 只在进程内记（`core/file_lock.h`） | 不存（缺） | 同 POSIX，属主是描述 |
| 三种锁，tmpfs 和其他 core 自己的文件 | 同上 | 否：`core/file_lock.c` 的表在进程内（`flock-fork-tmpfs`、`flock-inherited-tmpfs`、`fcntl-lock-fork-tmpfs`、`ofd-lock-fork-tmpfs`）。早先在 `fork` 之前加锁的写法会"通过"，只因子进程复制了父进程的锁表 | 否（同四个探针） | 否（码） | 不存（缺） | 同上，每个 inode 一份 |
| 租约（`F_SETLEASE`） | inode | 实例共享表（`KernelInstanceShared.leases`），是（smoke 的 `lease-*`） | 是 | 否（码）：没有实例共享内存时每个进程一份（`core/instance.h` 的 `leases` 注释） | 不存（快照只存进程表、fake-ip 表和 tmpfs） | `FileLocks` 旁 |

### 2.5 内存对象

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 | gVisor |
| --- | --- | --- | --- | --- | --- | --- |
| `MAP_SHARED` 匿名映射 | inode（shmem） | 宿主共享匿名内存，`fork` 共享，是（smoke 的 `mmap-shared-anonymous-fork`） | 页文件 section，句柄随 `fork` 交接（`spawn_child` 的 allocations），是 | 宿主，是（码） | 按**每个进程的内容**存（REGION 的种类 0），恢复成共享映射；多进程时父子各存一份、恢复成两个对象，共享就断了（缺） | `mm` 的 shmem `Mappable` |
| tmpfs 文件、`shm_open` 对象的映射 | inode | 节点在实例共享内存，字节在 broker 保管的 memfd，是（`mmap-coherent-tmpfs`、`tests/linux/shm.c`） | section，是 | 否（码，见 2.6） | REGION 种类 1（挂载名、inode、偏移），字节在 TMPFS 节，每个对象一次，跨宿主可以 | `tmpfs` 的 `Mappable` |
| 宿主文件的共享映射，和 `write()` 一致 | inode（页缓存） | 宿主，是 | section 视图和 `WriteFile` 走同一缓存，是（smoke 的 `mmap-shared-coherent`）；文件变长后旧映射看不到新部分（90-known-defects.md） | 宿主，是（码） | 拍摄拒绝 | `Mappable` 是文件的 |
| memfd | inode | 否：`memfd_create` 是 `ENOSYS`（`memfd-fork`、`memfd-scm`） | 否，`ENOSYS` | 宿主临时文件（`host/darwin/darwin_guest.c:485`），`fork` 共享（码） | — | `memfd` 是一个 tmpfs 文件 |
| SysV 共享内存、信号量、消息队列 | 实例（IPC 命名空间） | 否：`ENOSYS`（`sysv-shm-fork`、`sysv-sem-fork`、`sysv-msg-fork`） | 否：`ENOSYS`（`core/sysvipc.c` 只在 `[core-macos]`） | 部分（码）：一个实例共享的宿主文件 `/tmp/.vmia-sysvipc`（`host/darwin/darwin_guest.c:1131`）上的定长区，跨进程可见；阻塞的 `semop`/`msgrcv` 每毫秒轮询（`core/sysvipc.c:333`），`SEM_UNDO` 不做 | 不存 | `pkg/sentry/kernel/shm`、`semaphore`（`SEM_UNDO` 没做，`semaphore.go:686` 的 TODO） |
| `SEM_UNDO` | 进程（undo 记录），作用在实例对象上 | 否（`sysv-sem-undo`） | 否 | 否（码） | — | 没做 |
| POSIX 消息队列 | 实例 | 否：`ENOSYS`（`mqueue`） | 否 | 否（码） | — | `pkg/sentry/kernel/mq` |

### 2.6 进程和实例

| 对象 | Linux 作用域 | Linux worker | Windows x64 worker | macOS worker | 快照 | gVisor |
| --- | --- | --- | --- | --- | --- | --- |
| pid、tid 的分配 | 实例（pid 命名空间） | 进程表（`core/process_table.h`），实例共享内存，是 | 同左，是 | 宿主 pid 就是 guest pid（码） | PROCESS_TABLE，逐记录，跨宿主可以 | `PIDNamespace`（`threads.go`） |
| 父子、`getppid`、`wait`、僵尸、`SIGCHLD` | 实例 | 进程表，是（smoke 的 `proc-*`、`signal-sigchld`） | 是 | supervisor 的表（`host/darwin/instance_jobs.c`），孤儿的 `getppid` 读 0（90-known-defects.md） | 进程表；但只恢复一个进程 | `ThreadGroup` 的父子关系 |
| 孤儿收养、child subreaper | 实例 | 是（`subreaper-orphan`） | 是（`subreaper-orphan`） | 否（码，见上） | 表里的标志 | `Task.reparent` |
| 进程组、会话、控制终端、前台组 | 实例 | 进程表，是（`tests/linux/tty.c`） | 进程表，是；作业控制缺 `SIGSTOP`（smoke 的 `proc-child-stopped`） | supervisor（码） | 进程表里的终端记录 | `sessions.go` |
| `kill` 另一个进程、进程组 | 实例 | 表解析 guest id 到宿主身份，宿主信号，是 | 表加信号邮箱，是 | 宿主 `kill` 加 supervisor（码） | 待决信号逐个存（进程、线程） | `Task.sendSignalLocked` |
| 凭据 | 线程（实际按进程） | 进程表，是 | 进程表，是 | 在 task 里，对别的进程的权限检查用宿主 pid（90-known-defects.md） | 进程表里 | `auth.Credentials` |
| rlimit | 进程，`fork` 继承 | 否：`setrlimit` 只保留 `RLIMIT_CORE`（在进程表里），其余忽略（`rlimit-fork`）；`prlimit` 别的进程是 `EPERM`（`prlimit-other`，`core/syscall.c:381`） | 同左 | 码：同左 | fd 软上限存；其余取新 worker 的 | `ThreadGroup.limits` |
| 别的进程的属性（`setpriority`、`/proc/PID/fd`） | 实例 | 否：`setpriority` 是 `ENOSYS`（`priority-other`），`/proc/PID/fd` 是 `EACCES`（`proc-other-fd`） | 同左 | 码 | — | 有 |
| 间隔定时器（`setitimer`） | 进程，`fork` 不继承，`execve` 保留 | 否：x86-64 上 `ENOSYS`（`itimer-fork`） | 同左 | 码 | 不存 | `ThreadGroup.itimerRealTimer` |
| pidfd | 描述（指向进程） | 否：`ENOSYS`（`pidfd`） | 同左 | 码 | — | `pidfd.go` |
| cwd、root、umask | 进程（`CLONE_FS` 可共享） | `KernelFiles`，`fork` 复制，是 | `fork` 交接，是 | 是（码） | PROCESS 记录 | `FSContext` |
| 挂载命名空间 | 实例（一个命名空间） | `KernelMountSpace`，实例共享内存，是（`tests/linux/fuse.c`） | 是 | 否（码）：`mount(2)` 是 `EPERM` | 运行时挂载存在时拍摄拒绝 | `vfs.MountNamespace` |
| `/proc/<pid>` | 实例 | 进程表里的记录，是（smoke 的 `proc-child-*`） | 是 | 码 | 生成的文件存文本 | `proc` |
| 目录项缓存、属主缓存的一致性 | inode | dcache 日志（`KernelInstanceShared.dcache`），是（`dcache-rename-other-*`、`chmod-other-*`） | 是 | 码：没有日志，只信任不可变的文件系统 | 宿主状态，不存 | 无缓存问题（一个地址空间） |
| tmpfs（`/dev/shm`；Windows 的 `/tmp`） | 实例 | 实例共享内存，是 | 是 | 否（码）：没有实例共享内存时每个进程一棵树（`core/instance.h` 的 `tmpfs` 注释） | TMPFS 节，跨宿主可以（`/dev/shm` 同名） | `tmpfs.filesystem` |
| loopback、DNS fake-ip | 实例（网络命名空间） | 实例共享内存，是 | 是 | 宿主（码） | fake-ip 表存；loopback 不存（socket 本来就关闭） | netstack |
| ptrace | 实例 | 没有 | 没有 | 没有 | — | 有 |

## 3. 确认的缺口，按危害排序

"危害"按两件事排：多常见的程序会碰到，碰到时是不是悄悄出错（挂起、数据错乱）而不是明确失败。

| # | 缺口 | 宿主 | 后果 | 依据 |
| --- | --- | --- | --- | --- |
| G1 | 共享 futex 不跨进程唤醒 | Windows x64、macOS | 进程共享的互斥锁、条件变量、`sem_t`（Python `multiprocessing` 的锁和信号量、PostgreSQL、LMDB、Chromium 的共享内存同步）里的等待者睡到超时或者永远睡下去；只有自旋或者带超时的程序侥幸能用 | 探针（Windows 8 项）；macOS 码 |
| G2 | `fork` 后的进程级对象 | Windows x64：internet socket、eventfd、timerfd、epoll、signalfd 在子进程里不存在；Linux：eventfd、timerfd、epoll 变成两份 | Windows 上预派生的服务器（nginx、gunicorn、Apache prefork、PHP-FPM）不能 `accept`；Linux 和 Windows 上用 eventfd 在父子间通知、`fork` 后共用 epoll 的程序悄悄错 | 探针 |
| G3 | tmpfs 的打开文件描述和 FIFO 是每个进程的 | 全部（macOS 更甚，见 G11） | 父子共写同一个重定向文件时互相覆盖（根是 pack 的 Windows worker 上 `/tmp` 是 tmpfs：`{ a; b; } >/tmp/log`、`make` 的日志）；`mkfifo /tmp/x` 在 Windows、`/dev/shm` 里在 Linux 上不通 | 探针 |
| G4 | core 自己记的锁只在进程内 | 全部（tmpfs）；macOS 另有 OFD 锁 | `/tmp` 下的锁文件（`flock(1)`、SQLite 的 `-journal` 锁、包管理器的锁）在 Windows 上不互斥；数据损坏 | 探针；macOS 码 |
| G5 | 宿主描述的状态标志是每个进程的 | Windows x64 | 子进程对继承的管道或文件设 `O_NONBLOCK`/`O_APPEND`，父进程看不到（或者反过来）；少见但难查 | 探针 |
| G6 | `SCM_RIGHTS` 传不了进程级对象 | Linux、Windows | eventfd、internet socket、tmpfs 文件等整条 `sendmsg` 是 `EOPNOTSUPP`（systemd 风格的 socket 激活、把监听 socket 交给工作进程） | 探针；90-known-defects.md 已列 |
| G7 | 没有 SysV IPC 和 POSIX 消息队列 | Linux、Windows（macOS 有实例共享的一份，无 `SEM_UNDO`，轮询） | 明确失败（`ENOSYS`），多数程序有退路；macOS 上进程死后信号量不复原 | 探针；macOS 码 |
| G8 | 没有 memfd | Linux、Windows | 明确失败（`ENOSYS`）；Chromium、Wayland、systemd 有退路但走慢路径 | 探针 |
| G9 | 别的进程的属性、rlimit、间隔定时器、pidfd | 全部 | `setrlimit` 悄悄不生效（`ulimit -n` 无效）；`setitimer` `ENOSYS`；`prlimit -p` 失败 | 探针 |
| G10 | inotify 永不触发 | 全部 | 文件监视的程序（编辑器、构建监视）不刷新，悄悄 | 探针 |
| G11 | macOS 没有 `KernelInstanceShared` | macOS | 上面 G3、G4 之外：`/dev/shm` 是每个进程的整棵树、租约每个进程一份、`AF_UNIX` 和挂载另走一套、没有 keeper | 码；90-known-defects.md 已列多条 |
| R1 | Windows `pread`/`pwrite` 临时移动共享的文件指针 | Windows x64 | 另一个进程同时 `read` 用错偏移 | 码（注释自己说了） |
| R2 | Linux worker 上 POSIX 记录锁的属主是宿主进程 | Linux | `vfork` 子进程的锁记在父进程名下；worker 内部打开再关闭同一文件会放掉锁 | 码，待确认 |

和 [90-known-defects.md](90-known-defects.md) 的对照：已列的有 G1 的 Windows robust 等待者（`robust-mutex-process-waiter`，经 smoke 的已知失败）、G3 的 Windows tmpfs 偏移（"tmpfs：Windows `fork` 的描述符不共享偏移"）、G6（"Files that cannot travel"）、G11 的大部分（"macOS keeps host sockets"、FUSE 和挂载、`SO_PEERCRED`、孤儿的 `getppid`、Import on macOS）、`/proc/<pid>` 缺的字段，以及 [07-instance.md](07-instance.md) 7.3 里 eventfd、timerfd 的计划。**没有列的**：G1 本身（共享 futex 对所有共享内存都不跨进程，不只是 robust 锁）、G1 在 macOS、G2 的 Windows 部分（`fork` 丢掉 internet socket 等；只有很旧的一行说"子进程只继承管道、宿主文件和标准流"，已过时）和 Linux 部分（eventfd、epoll 变两份）、G3 在 Linux 上（`/dev/shm` 的描述）和 tmpfs FIFO、G4、G5、G7 和 G8 在 Linux 和 Windows 上（缺口表里 SysV 只当作"IPC"未实现）、G9、G10、R1、R2。

## 4. 共享内存对象的身份

### 4.1 为什么需要

三件事都要回答"这两个进程里的两个地址是不是同一块内存的同一个字节"：

1. **共享 futex 的键。** Linux 用 (inode, 页内偏移)；gVisor 用 (`Mappable`, 偏移)（`pkg/sentry/kernel/futex/futex.go` 的 `KindSharedMappable`，`pkg/sentry/mm/syscalls.go` 的 `GetSharedFutexKey`：私有映射退回地址，共享映射取 `vma.mappable` 和 `mappableOffsetAt`）。我们今天的键是地址加 `private_key = 0`，在一个进程里够用，跨进程没有意义。
2. **文件锁。** 今天按 `KernelFileId`（`stat` 的 dev 和 ino）找（`core/sys_file.c` 的 `lock_file_id`），对 tmpfs 是对的身份，只是锁表在进程内；对没有 inode 的对象退回进程内的地址，跨进程没有意义。
3. **共享映射的一致性和双映射代码的失效。** 90-known-defects.md 的"双映射代码的失效是全局的"和"另一个进程写同一对象不会使翻译失效"要按对象记录别名；[05-engine.md](05-engine.md) 已经提了"按对象（dev/ino、memfd）"。

再加上快照（第 7 节）：多进程快照里同一块共享内存只能存一次，各进程的映射引用它。

### 4.2 设计

```c
// core/object.h（新）
typedef struct { uint32_t index, generation; } KernelObjectId; // {0, 0}：没有

typedef enum {
    KOBJ_TMPFS_NODE = 1,   // tmpfs 节点（已有：KernelTmpStore 的节点号）
    KOBJ_ANON_SHARED,      // MAP_SHARED|MAP_ANONYMOUS、SysV 段、memfd：没有名字的内存对象
    KOBJ_HOST_FILE,        // 宿主文件：宿主报告的 (dev, ino)，或者 Windows 的卷序列号加文件 ID
    KOBJ_DESCRIPTION,      // 打开文件描述（第 5.2 节）
    KOBJ_EVENT,            // eventfd、timerfd、epoll（第 5.4 节）
} KernelObjectKind;

typedef struct {           // 实例共享内存里的一条，没有指针
    uint32_t kind, generation, refs;
    uint64_t host_key[2];  // KOBJ_HOST_FILE 的宿主身份；KOBJ_TMPFS_NODE 的挂载和节点；其余 0
    int64_t hold;          // broker 保管的宿主对象（Instance.hold_handle 的 id），没有为 0
} KernelObjectRecord;
```

- **表在 `KernelInstanceShared` 里**（`KernelObjectTable`，定长，锁字用 `kernel_ptable_lock_word`，与 tmpfs 的记录同样的做法）。`generation` 防止释放后重用的号被旧引用认错，和 tmpfs 节点的 `generation` 一样。
- **谁给号。** 建对象的那一方：tmpfs 建节点时（今天的节点号直接成为对象号的一种），`mmap(MAP_SHARED|MAP_ANONYMOUS)` 建内存对象时（今天 Linux 用宿主共享匿名内存，没有号；改为也经 `host_memory_create` 加 broker 保管，或者至少登记一条记录拿到号），`shmget`、`memfd_create`，以及第一次对宿主文件做需要身份的事（共享映射、锁、futex）时按宿主身份查找或登记。
- **映射记住号。** `GuestRegion` 已经有 `object`（tmpfs 的共享映射用它，`core/snapshot.c` 按它写 REGION 种类 1）；推广为 `KernelObjectId` 加区域起点在对象里的偏移。共享 futex 的键是 `(region.object, region.offset + (address - region.start))`，私有的是 `(pid, address)`。
- **与宿主无关。** core 只看号；宿主适配层做两件事：报告一个宿主文件的身份（Linux 和 macOS：`fstat` 的 dev 和 ino；Windows：`GetFileInformationByHandle` 的卷序列号和文件索引），以及建、保管、映射没有名字的内存对象（已有的 `core/host_memory.h`）。

### 4.3 共享 futex 表（修 G1）

- `KernelInstanceShared` 里一张 `KernelSharedFutexTable`：若干桶，每桶一个锁字和定长的等待者记录 `{KernelObjectId object; uint64_t offset; uint32_t bitset; int32_t tid; uint32_t woken; 门铃}`。`FUTEX_WAIT` 不带 `FUTEX_PRIVATE_FLAG` 且地址落在共享映射上：在桶里登记，检查字的值，睡在本线程的门铃上（`core/wake.h`，与 `AF_UNIX` 的等待同一套）；`FUTEX_WAKE` 在桶里找同键的记录，置 `woken`，按门铃叫醒目标进程。落在私有映射上的共享 futex（`KindSharedPrivate`）和私有 futex 照旧在进程自己的表里。
- `KernelFutexWords`（`core/futex.h`）已经把 PI 和 robust 的等待抽象成 wait/wake 两个函数，所以 PI 和 robust 只要换一个 `KernelFutexWords` 实现（"共享表"），`kernel_futex_pi` 不动。
- **Linux 的加速器。** 宿主 futex 已经按宿主的 inode 和偏移配对，所以 Linux worker 继续直接用宿主 futex，不走共享表；条件是同一个对象的所有等待者和唤醒者都在 Linux worker 上（实例只有一种宿主，今天总是如此）。
- **macOS 的加速器（可选）。** `os_sync_wait_on_address` 带 `OS_SYNC_WAIT_ON_ADDRESS_SHARED`（macOS 14.4 起）按物理页配对，可以像 Linux 那样直接用；更早的系统走共享表。前提都是 G11。
- **Windows** 没有跨进程的 `WaitOnAddress`，走共享表，门铃是每个线程的事件（今天 `core/wake.h` 的门铃是每个进程一个，加一层进程内分发即可）。
- 等待者记录是瞬态的：快照不存，恢复后线程重新发起系统调用时重新登记（gVisor 同样：`bucket.waiters` 是 `state:"zerovalue"`）。被杀死的进程留下的记录在 `kernel_instance_process_gone` 里清掉，和 `AF_UNIX` 端点一样。

## 5. 每个缺口的修法

每一条都是：core 里一份与宿主无关的实现，加上薄的宿主适配。不复制代码：同一个对象不在 Linux、Windows、macOS 各写一遍。

### 5.1 G1 共享 futex

见 4.3。宿主适配：Windows 的线程门铃（`host/win32/wake.c` 已有进程门铃）；Linux 无需（宿主 futex）；macOS 先要 G11。测试：`tests/core/test_futex.c` 加共享表的多进程用例（像 `test_process_table.c` 那样用真实进程和 `MAP_SHARED` 内存），探针 `futex-*`、`pthread-*-pshared`、`sem-pshared` 从 Windows 的清单上拿掉，smoke 的 `robust-mutex-process-waiter` 同时通过。

### 5.2 G3、G5 打开文件描述提成实例级记录

照 gVisor 的 `FileDescription`：描述是一个有引用计数的对象，fd 表只持有引用。差别是我们的描述必须在实例共享内存里才能被两个宿主进程看到。

- **记录。** `KernelDescriptionRecord`（实例共享内存）：对象号、种类、偏移、状态标志、`F_SETOWN` 的属主、进程引用计数（按 pid 记，进程死时由 `kernel_instance_process_gone` 放掉）、底层对象的号（tmpfs 节点、宿主文件、eventfd……）。
- **什么时候提升。** 只在描述第一次被第二个进程持有时（`fork`、`SCM_RIGHTS`；`vfork` 不需要），由 `kernel_files_fork_prepare` 一类的钩子提升，之前留在进程内，单进程的程序没有额外开销。这就是 `AF_UNIX` 端点今天的做法（`kernel_files_fork_prepare`、`kernel_unix_file_adopt`），推广到所有描述。
- **偏移归谁。** core 的文件（tmpfs、生成文件）：偏移就在记录里，读写在锁下更新。宿主文件：宿主共享的描述已经共享偏移（Linux、macOS 的宿主 `fork`，Windows 的 `DuplicateHandle`），宿主是加速器；记录只存身份，快照时仍问宿主。状态标志一律以记录为准（修 G5：Windows 的 `WindowsFile.flags` 改为读记录）。
- **Windows `fork`。** `PART_TMPFS_FILES` 不再按 inode 重开，而是带描述号，子进程按号接上同一条记录（`adopt_sockets` 的样子）。
- **tmpfs FIFO（G3 的另一半）。** FIFO 的管道放进实例共享内存：环形缓冲在 broker 保管的内存对象里，读写两端的计数和等待经门铃，就是 `AF_UNIX` 流 socket 已有的东西（`core/net/unix_socket.c`）；`core/pipe.c` 只留给不会 `fork` 的场合。宿主目录的 FIFO 在 Windows 上同样可以落到这个实现（宿主目录里放一个占位节点，或者在挂载上记 FIFO 节点）。

### 5.3 G2 Windows `fork` 的继承

- internet socket：父进程 `WSADuplicateSocketW` 给子进程（子进程的进程 id 在 `windows_snapshot_spawn` 之后才知道，所以要么先挂起创建再复制，要么经 broker 保管：`Instance.hold_handle` 已经有，加一种 socket 的保管）。宿主适配在 `host/win32/`，core 只多一种可交接的种类。Linux 和 macOS 不需要（宿主 fd 随 `fork`）。
- eventfd、timerfd、epoll、signalfd：随 5.4 搬进实例共享内存后，按描述号交接（同 5.2）。在那之前的过渡：按值复制进子进程（快照的 EVENTFD、TIMERFD、EPOLL、SIGNALFD 记录已经能做，`spawn_child` 可以用同一套记录），这至少让 fd 存在，语义和 Linux worker 今天一样（两份）。

### 5.4 G2 eventfd、timerfd、epoll 进实例

- **eventfd**：一个 64 位计数加一个门铃点，放在 `KernelEventRecord` 里；读写在锁下，等待和 poll 走门铃。这正是 [07-instance.md](07-instance.md) 7.3 原来的计划，只是把"宿主共享内存加宿主管道"换成实例共享内存加门铃（与 `AF_UNIX` 一致，三个宿主一份代码）。
- **timerfd**：状态是 (时钟, 下次到期, 间隔, 已读的到期次数)，到期次数是时间的函数，不需要有人"触发"：读的人现算；poll 的人睡到到期时间（或被 `settime` 的门铃叫醒）。所以它可以放进实例共享内存而不需要后台线程。
- **epoll**：实例共享内存里的关注表，每项是 (被关注描述的号, fd 号, 事件, data)。难点：等待的进程可能不持有某个被关注的描述（Linux 允许，关注项跟着描述走）。对实例级的描述（`AF_UNIX`、tmpfs、eventfd 等）可以直接在共享状态上判定就绪；对宿主对象（宿主 socket）只能由持有它的进程判定，所以宿主对象的就绪要由持有者在门铃上发布（就绪位加门铃），等待者只看位。先做前一类，后一类在 Linux worker 上可以退回"每个进程各自的宿主 epoll"。
- `signalfd` 不需要搬：它读的是读者自己的信号，Linux worker 的语义已经对；Windows 只需要随 `fork` 交接（5.3）。
- inotify（G10）不是作用域问题，但它的正确实现也要 inode 作用域的监视表（按对象号）和实例级的事件队列；放在 dcache 日志（`KernelDcacheJournal`）旁边，因为两者记的是同一批名字的变化。

### 5.5 G4 锁

照 gVisor 的 `vfs.FileLocks`：每个 inode 一份锁集（`flock` 一份、记录锁一份），`flock` 和 OFD 锁的属主是描述号（5.2 的号，不是进程内的指针），POSIX 锁的属主是 pid。`core/file_lock.h` 的锁集（`kernel_lock_set_try`）已经是"可以放进共享内存的锁集"，Windows 的 `host/win32/file_locks.c` 就是这样用的；把它变成 core 里按对象号找到的实例级锁表，Windows 的那份并进来（它不再是宿主层的东西），tmpfs 和 macOS 的 OFD 锁就有了跨进程的落点。宿主文件在 Linux 和 macOS 上仍用宿主锁（加速器），但要在锁表里记一笔（只是为了快照，见 7.2）。等待经门铃。

### 5.6 G6、G7、G8、G9

- **G6**：有了 5.2 的描述号，`SCM_RIGHTS` 传的就是号（加上宿主句柄经 broker 的那部分），任何描述都能传。
- **G8 memfd**：一个没有名字的 tmpfs 节点（`KOBJ_TMPFS_NODE`，不在任何目录里，`/memfd:NAME (deleted)`），和 gVisor 一样；封印（`F_ADD_SEALS`）是节点上的位。三个宿主一份代码，macOS 现有的临时文件实现退役。
- **G7 SysV**：把 `core/sysvipc.c` 的定长区搬进 `KernelInstanceShared`（它已经没有指针，只是今天放在 macOS 的宿主文件里），段的内存是 `KOBJ_ANON_SHARED` 对象；`semop`/`msgrcv` 的等待换成门铃（去掉 1 ms 轮询）；`SEM_UNDO` 记录是进程级的，存在进程表的记录旁（进程死时 `kernel_instance_process_gone` 回放），这一点 gVisor 也没做。POSIX 消息队列同理，作为 `mqueue` 文件系统的节点。
- **G9**：rlimit 放进进程表的记录（今天只有 `RLIMIT_CORE` 在那里，`kernel_ptable_core_limit`），`prlimit` 别的 pid 就是查表加权限检查；`setpriority` 同样；间隔定时器是进程级的，Windows 和 Linux 共用 core 的定时线程或者 timerfd 的同一套"到期是时间的函数"；pidfd 是一个引用进程表记录（pid 加记录的代数）的描述。

### 5.7 G11 macOS 的实例

所有修复的前提。macOS 已经有 supervisor 和 rootfs 代理，缺的是一块所有 worker 映射的内存。做法和 Linux 一样：第一个 worker 建一个共享的匿名内存对象（`host_memory_create`），`fork` 继承；`execve` 不换宿主进程所以不需要重新连接；supervisor 只管创建和回收，不再中转作业控制。之后 `core/instance_local.c` 在 macOS 上原样可用，进程表、`AF_UNIX`、tmpfs、租约、dcache 日志、共享 futex 表一次到位，`host/darwin/instance_jobs.c`、`local_namespace.c`、`unix_message.c` 退役。

## 6. 探针

`tests/linux/scope.c`，静态 musl 程序，每项检查打印 `ok NAME` 或 `FAIL NAME: DETAIL`，最后 `DONE`。每项检查从两个进程看同一个对象；等待一律有上限（子进程 10 秒不结束就杀掉并算失败；futex 等待 3 秒），所以失败的检查不会让套件挂起。文件放在两处：`/dev/shm`（每个 worker 上都是实例的 tmpfs）和 `SCOPE_HOST_DIR`（默认 `/tmp`；Linux worker 的 `/tmp` 是宿主的，wine 下挂一个宿主目录）。锁的检查让子进程**在加锁之前**就存在（`start_later`），否则 Linux worker 上子进程复制了父进程的锁表，会"假通过"。

- `tests/linux/run.sh`：`scope-host` 在宿主内核上跑，必须全部通过；`shadow-scope` 用 Linux worker 跑，失败的必须正好是 `tests/linux/scope_expected_failures.txt` 列的（`tests/linux/known_failures.sh`，和 wine smoke 的已知失败同样的规则：没列的失败算失败，列了却通过的提示删掉）。
- `runtime/tools/wine_smoke.sh`：同一个程序在 wine 下的 Windows x64 worker 里跑，对照 `tests/windows/scope_expected_failures.txt`。
- 清单里每一行注明它属于哪个 G。修一个缺口的提交同时从清单上删掉对应的行。

当前结果：宿主 54 项全过；Linux worker 27 项已知失败；Windows x64 worker 40 项已知失败。

## 7. 快照

### 7.1 原则

- **core 持有每个宽于线程的对象的规范状态。** 宿主对象是加速器，能从 core 的状态重建。这一条今天大体成立（tmpfs、进程表、eventfd、timerfd、epoll 的记录都是 core 的），不成立的地方就是快照的盲区（7.2）。
- **共享对象按身份存一次，各进程存引用。** 同一个打开文件描述被父子共享、同一个 `MAP_SHARED` 区域被两个进程映射、同一个共享 futex 字：存一次，引用它的进程存对象号。否则恢复后变成两个对象，共享就断了。这正是 gVisor `pkg/state` 的做法（对象图按身份编码，指针存成对象号加偏移）；我们不能照搬它的"同一个二进制才读得回"，所以是带版本的记录加显式的对象号。
- **瞬态的不存。** 等待者（futex、门铃、锁的等待者）不存：冻结时线程停在安全点，恢复后系统调用重启、重新登记（gVisor 的 futex 桶是 `state:"zerovalue"`）。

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
| Windows 共享 futex 的等待者 | 进程表 | 不需要 | 瞬态 |
| 共享匿名内存的身份 | Linux：宿主内核（谁和谁共享一块匿名内存，core 不知道）；Windows：section 句柄 | 按每个进程的内容存 | 单进程能；多进程不能，需要 4.2 的对象号 |
| `fork` 后共享的描述的身份 | Linux、macOS：宿主描述；core 里是两个各自的 `GuestFileDescription` | 只在一个进程里按指针去重 | 多进程不能，需要 5.2 的描述号 |
| `F_SETOWN`、`O_ASYNC` | core（描述里） | 不存 | 能，只是没写 |
| 间隔定时器、rlimit（除 fd 和 core） | 宿主或没有 | 不存 | G9 之后能 |

### 7.3 格式 1 需要的增补

[11-snapshot.md](11-snapshot.md)"格式 1"的节表是按一个进程设计的（PROCESS、THREADS、REGIONS、FILES、DESCRIPTORS 各一节）。不改写它，列出多进程和共享对象需要加的东西，和那一节的用词对齐：

1. **OBJECTS 节（新，必需）。** 实例级的对象表：每个共享对象一条，`u32 对象号`、种类、该种类的记录。种类至少有：共享内存对象（没有名字的，内容是 DATA 里的一个空间；tmpfs 节点继续由 TMPFS 节描述，这里只引用）、打开文件描述（把今天 FILES 节的记录搬到这里，每个描述一次，不论被几个进程持有）、事件对象（eventfd、timerfd、epoll，5.4 之后）、SysV 对象。对象号只在快照内有意义（恢复时重新分配并建映射表），所以不要求和运行时的号相同。
2. **每进程的节带 pid。** PROCESS、THREADS、REGIONS、DESCRIPTORS 改为"每个进程一组"：要么每条记录带 pid，要么节的负载是"u32 进程数，然后每个进程一条嵌套记录（pid，然后该节原来的内容）"。后者和"记录的写法"一致，推荐它。
3. **REGIONS 的种类。** 种类 1（tmpfs 的挂载名、inode、偏移）推广为"对象号加偏移"：种类 2 = OBJECTS 里的共享内存对象。共享匿名映射不再按进程的内容存（今天的种类 0 加 `MM_SHARED`），而是存一次对象，内容一个 DATA 空间。`shared_run_end` 的"看不出是不是同一个对象"由对象号回答。
4. **DESCRIPTORS 引用 OBJECTS。** "指向 FILES 的第几条"改为"OBJECTS 里的对象号"。
5. **LOCKS 节（新）。** 每个锁一条：对象号（inode）、种类（flock、POSIX、OFD）、范围、类型、属主（描述的对象号或 pid）。恢复时在 core 的锁表里重建，宿主文件再在宿主上重新加锁（加速器）。5.5 之前没有可写的东西，节先空着。
6. **LEASES、SEM_UNDO、间隔定时器。** 租约随 LOCKS 或单独一节；`SEM_UNDO` 记录和间隔定时器放进每进程的 PROCESS 记录末尾（"记录在末尾增长"的规则就够）。
7. **DATA 的空间。** 空间按对象分，不按进程：每个共享内存对象一个空间，每个进程的私有内存一个空间。块索引的"空间"字段已有，语义从"哪个映射"改为"哪个对象或哪个进程的私有内存"。
8. **恢复顺序。** OBJECTS 在 TMPFS 之后、REGIONS 之前（映射要先有对象），描述在事件对象之前，epoll 的关注项最后关联（今天的 `link` 步骤推广到实例级）。
9. **"尚缺"里"多进程：只保存一个进程；有子进程时拒绝"** 的解除条件就是 1–4：在此之前多进程快照不可能正确，因为 core 没有跨进程的对象身份。

## 8. 修复顺序

1. **对象身份和共享 futex 表**（4.2、4.3、5.1）。收益最大（G1，Windows），范围小（一张表、一种 `KernelFutexWords`、`GuestRegion.object` 推广），而且后面每一步都用对象号。
2. **实例级打开文件描述**（5.2）：修 G3 的偏移和标志、G5，给 7.3 的 OBJECTS 和 G6 提供身份。
3. **Windows `fork` 的继承**（5.3）：internet socket 经 broker，进程级对象先按值交接。
4. **eventfd、timerfd 进实例，tmpfs FIFO 进实例**（5.4、5.2 的 FIFO 部分），然后 epoll。
5. **锁表进实例**（5.5）：修 G4，并让 LOCKS 节有内容。
6. **`SCM_RIGHTS` 传任何描述**（G6）、**memfd**（G8）。
7. **SysV 和消息队列**（G7）、**rlimit、定时器、pidfd**（G9）、**inotify**（G10）。
8. **macOS 的实例**（5.7，G11）可以和 1–2 并行做，但 macOS 上的 G1–G4 要等它。
9. **格式 1 的多进程快照**（7.3）在 1、2、5 之后。
