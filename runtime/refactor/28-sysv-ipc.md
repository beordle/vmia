# System V IPC：实例级对象

目的：消息队列、信号量、共享内存（`msg*`、`sem*`、`shm*`）在 Linux、Windows、macOS 三个 worker 上由 core 的同一份实现回答，语义按 Linux。这是 07-instance.md 7.3 表里 "SysV IPC：待确认 → `INSTANCE`" 那一行的落点。

## 1. 现状和问题

`core/ipc/sysvipc.c` 只在 macOS 上编译（`sources.txt` 的 `[core-macos]`），Linux 和 Windows 的 worker 答 `ENOSYS`，x86-64 的系统调用表里也没有这 12 个调用（只登记了 aarch64 的编号）。gVisor 的 `shm_test`、`semaphore_test`（53 例）、LTP 的 `shm*`、`sem*`、`msg*`（29 例）、`tests/linux/scope.c` 的 `sysv-*`（4 例）都记为预期失败。

macOS 用的那份是原型：

- 状态是进程内全局变量加一个宿主文件（`open_backing`），不在实例的共享内存里；
- 锁是自旋锁，持锁的进程死了整个实例卡住；
- 等待靠每毫秒轮询（`usleep(1000)`），没有信号中断以外的唤醒；
- 限额很小（16 个队列、每条消息 512 字节、每段 4 MiB、`shmat` 不能指定地址），没有 `SEM_UNDO`、`IPC_INFO`、`*_STAT_ANY`；
- 直接调 POSIX 的 `mmap`、`flock`、`pwrite`，Windows 无法构建。

## 2. 设计

### 2.1 登记：实例共享内存里的一段

`KernelInstanceShared.sysv`（`KernelSysvArea`，`core/ipc/sysvipc.h`），放在 `payloads` 之前（Windows 启动时提交到那里为止）。没有指针，零即空，格式化只写头；一个锁字（`kernel_ptable_lock_word`，持有者死了会被接管），从不在持锁时睡眠或调宿主。没有实例共享内存的进程（测试、单进程）用一份自己的。

三张表，按 Linux 默认限额（`ipc/util.h`、`include/uapi/linux/{msg,sem,shm}.h`）：

| 表 | 记录数 | 说明 |
| --- | --- | --- |
| 消息队列 | `MSGMNI` 32000 | `msqid_ds` 的内容、消息链表头尾 |
| 信号量集 | `SEMMNI` 32000 | `semid_ds` 的内容、在信号量池里的起点和个数 |
| 共享内存段 | `SHMMNI` 4096 | `shmid_ds` 的内容（`shm_nattch` 除外，见 2.4）、承载它的 tmpfs 节点 |

IPC id 与 Linux 相同：`序号 × 32768 + 下标`（`ipc_buildid`，`IPCMNI_SHIFT` 15），按 id 查找是 O(1)；记录每次重用序号加一，旧 id 查不到（`EINVAL`/`EIDRM`）。键到记录的查找按 Linux 线性扫描已用部分（`used` 之下）。

可变长度的部分放进三个池，用同一个伙伴分配器（按 2 的幂分块，O(log n)）：信号量值（每个信号量：值、最后操作者 pid、等待增和等待零的计数）、`SEM_UNDO` 的调整值、消息正文（64 字节为单位）。池的大小是实现的限额，比 Linux 的 `SEMMNS`、`MSGPOOL` 小：超出时 `semget` 得 `ENOSPC`，`msgsnd` 像队列满一样等待（`IPC_NOWAIT` 时 `EAGAIN`）。`IPC_INFO` 报告的是 Linux 的默认值（程序据此判断的是"有没有"，gVisor 的测试也按这些值比较）。

### 2.2 等待和唤醒：唤醒点

`msgsnd`、`msgrcv`、`semop`、`semtimedop` 的睡眠用实例的唤醒点（`core/event/wake.h`），与 AF_UNIX、共享 futex 相同：订阅、`kernel_wake_arm`、再看条件、不满足才睡；改动方先改再 `kernel_wake_notify`。睡眠在本进程的 `KernelThreadBlocker` 上，所以信号中断（`EINTR`，这四个调用按 signal(7) 从不重启）和截止时间（`semtimedop`）都是现成的，系统调用的锁在睡眠前放开（`BLOCK` 类）。

唤醒点不是每个对象一个（每个 136 字节，64000 个对象就是 8.7 MB），而是一组 256 个，对象按下标散列共用；醒来的一方本来就要重新检查条件，多醒一次无害。对象被删除（`IPC_RMID`）时通知它的点，等待者发现序号变了，返回 `EIDRM`。

等待中的进程登记在一张小表里（集、信号量号、等增还是等零、pid），供 `GETNCNT`、`GETZCNT` 计数，进程死亡时由 2.5 清掉。

### 2.3 共享内存段：tmpfs 的匿名节点

Linux 的 SysV 共享内存就是 shmem（`shmem_kernel_file_setup`）。这里同样：段是实例 tmpfs 里一个没有名字的普通文件节点（`/dev/shm` 那个 store 里，像 memfd 的分离标签，`/proc/<pid>/maps` 里名为 `/SYSV%08x (deleted)`），登记记下节点号，并持有节点的一个引用（`kernel_tmpfs_segment_*`）。于是字节已经是 broker 保管的宿主内存对象，各进程 `MAP_SHARED` 映射同一个对象，Windows 和 fork、exec 出来的进程都一样；快照随 tmpfs 保存（2.6）。

`shmat` 打开这个节点（不进 fd 表），经宿主的 `HostMem.map_file`（"把一个打开的文件映射进来"，三个 worker 把各自 `mmap(fd)` 的实现拆出这一段）映射到 guest：地址 0 由内核选，非 0 时按 `SHM_RND` 对齐到 `SHMLBA`（x86-64 和 aarch64 都是页大小），`SHM_REMAP` 即 `MAP_FIXED`，否则 `MAP_FIXED_NOREPLACE`；`SHM_RDONLY` 只读，`SHM_EXEC` 可执行。之后文件关闭，映射持有对象，与 Linux 的 shm vma 持有 `shm_file` 相同。

`shmdt(addr)` 找起点正是 `addr`、偏移为 0、对象是某个段的区域，解除从 `addr` 起、段长度之内、同一对象同一起点的所有区域（Linux 的 `do_shmdt`）；找不到时 `EINVAL`。

`IPC_RMID`：键变成 `IPC_PRIVATE`，模式加 `SHM_DEST`；登记放开节点引用。附着计数为 0 时记录立即释放；否则记录留到最后一个附着消失（之后任何 SysV 调用先回收这样的记录），节点由映射持有到最后（tmpfs 的 `mapped_only`）。

### 2.4 附着计数：对象表的持有记录

Linux 的 `shm_nattch` 由 shm vma 的 open/close 维护：fork 复制、munmap、exit、exec 都自动正确。实例对象表（`core/instance/object.h`）已经按（对象，进程）记录映射的持有，并处理了同样这些情况（fork 时 `kernel_objects_fork`，最后一处映射消失时 `kernel_objects_unlisted`，进程死亡时 `kernel_objects_process_gone`）。持有记录加一个字段 `attaches`：`shmat` 加一，`shmdt` 减一，fork 时子进程的持有照抄父进程的值，持有消失则它的附着随之消失。`shm_nattch` 是该对象所有持有的 `attaches` 之和。

与 Linux 的差别：`munmap` 掉一次附着的一部分而同一对象还有别的映射时，Linux 的计数随 vma 拆分变化，这里不变；`shmdt` 仍按上面的规则找。

### 2.5 进程退出：`SEM_UNDO` 和等待登记

`SEM_UNDO` 的调整按（集，pid）记在池里；`clone(CLONE_SYSVSEM)` 的线程与进程共用（本实现的线程本来就同一进程，`sys_task.c` 已经接受这个标志）。退出时按 Linux 的 `exit_sem` 应用：与文件锁同一时机，在父进程能等到它之前——宿主进程消失时 `kernel_ptable_host_exited` 的回调（`instance_local.c` 的 `release_process_locks`），vfork 子进程在 `kernel_process_exit`。同时清掉它的等待登记。`execve` 不动 undo（Linux 也不）。

### 2.6 快照

`SNAPSHOT_SYSV_IPC` 段改为保存登记（三张表的已用记录、信号量值、消息、undo）；段的字节是 tmpfs 节点，随 tmpfs 段保存（tmpfs 的保存把"被 SysV 登记持有"的无名节点也算作要保存的节点）。附着就是普通的 tmpfs 共享映射，按现有路径记录和恢复，所以宿主的 `save_sysv`、`restore_sysv`、`sysv_source` 删除，新快照不再写 `REGION_SYSV_SHM` 区域；读它（和 `GUEST_SYSV_SHARED`）只为版本 0 的快照（2.9）。恢复顺序：tmpfs 段 → SysV 段（重新取得节点引用）→ 内存区域 → `kernel_tmpfs_snapshot_finish`。

### 2.7 宿主

core 不再调用任何宿主的 POSIX 接口；`KernelSysvIpcHost` 删除。各 worker 需要的只有：

- `HostMem.map_file`（2.3，原为 `GuestHost.map_file`）；
- 实例共享内存里多了一段（三处格式化、三处挂载不变，`kernel_local_instance_init` 里多一个格式化和一个视图）；
- 退出钩子（2.5）已在 core。

`GUEST_SYSV_IPC` 操作删除；macOS 的 `sysv_host`、`map_sysv_checkpoint` 等随之删除。

### 2.8 没有实例共享内存的进程

消息队列和信号量用一份本进程的记录（`calloc` 的 `KernelSysvArea`，唤醒只在本进程内）。共享内存段要实例的 tmpfs 和对象表，没有时 `shmget` 答 `ENOSYS`：直接用 `elfrun` 运行、不在实例里的 macOS aarch64 worker，以及 macOS x86-64 worker 和 Windows ARM64 worker（它们还没有实例）。`vmia run` 和 macOS 的桌面检查点都在实例里（`elfrun instance`），旧原型在 Linux、Windows 上本来就没有，所以没有回退。

### 2.9 实现中定下的细节

- **ABI**：`ipc64_perm`、`msqid64_ds`、`shmid64_ds` 在 x86-64 和 aarch64 上相同；`semid64_ds` 不同：x86-64 在两个时间之后各有一个保留字（`arch/x86/include/uapi/asm/sembuf.h`，104 字节），aarch64 是通用布局（88 字节）。`IPC_STAT`、`SEM_STAT`、`IPC_SET` 按 guest 的架构转换。
- **系统调用表**：原来只登记了 aarch64 的编号，x86-64 的 12 个（`shmget` 29、`shmat` 30、`shmctl` 31、`semget` 64、`semop` 65、`semctl` 66、`shmdt` 67、`msgget` 68、`msgsnd` 69、`msgrcv` 70、`msgctl` 71、`semtimedop` 220）补上；锁类别不变（`shmat`、`shmdt` 是 MMW，其余 MMR，会睡的四个带 BLOCK）。
- **空闲下标**：每类一个位图，取最低的空闲下标（Linux 的 `idr_alloc`）；序号每类一个全局计数。
- **信号量池**：2^19 个信号量（LTP 的 `semget05` 建满 `SEMMNI` 个各 10 个信号量的集合）。整个 `KernelSysvArea` 约 24 MB，在稀疏的实例共享内存里（整个实例约 234 MB），用到才占物理内存；Windows 启动时提交到 `payloads` 为止，只占提交额度。
- **`/proc`**：`/proc/sys/kernel/{shmmax,shmall,shmmni,shm_rmid_forced,msgmax,msgmnb,msgmni,sem}`（只读，Linux 的默认值）和 `/proc/sysvipc/{msg,sem,shm}`（Linux 的列格式，LTP 靠它数已有的对象）。
- **恢复时的持有者**：快照恢复内存区域时进程表还没恢复，重建的映射持有记在 worker 当时的 pid（0）名下，之后进程表给进程快照里的 pid，这些持有就成了别人的：之后的 `munmap` 找不到自己的持有，附着数也无处可记。`restore_process_table` 现在把它们改到快照的 pid 名下（`kernel_objects_rename_holder`），这对所有共享映射都对，不只是 SysV。恢复完内存后，每个从偏移 0 映射某个段的区域重新算一次附着（`kernel_sysv_snapshot_attached`）。
- **快照版本**：`SNAPSHOT_SYSV_IPC` 升到 1。0 是 macOS 原型的格式，仍然可读：集合和段按原 id 放回（下标和序号由 id 算出，原型的 id 从 100 起，都小于 32768），段的字节写进新的 tmpfs 节点，原型的附着表供它的 `REGION_SYSV_SHM` 区域找回自己的段。

## 3. 测试

- `tests/linux/scope.c` 的 `sysv-shm-fork`、`sysv-sem-fork`、`sysv-sem-undo`、`sysv-msg-fork`：Linux 和 Windows 从预期失败名单里移除。
- gVisor `shm_test`、`semaphore_test`，LTP `shm*`、`sem*`、`msg*`：`linux-worker` 和 `windows-wine` 两个格子的预期失败按结果改写。
- `tests/core/test_sysvipc.c`：伙伴分配器、id 编码，以及没有实例时的消息队列和信号量。
- `tests/linux/snapshot.c` 的 `sysv` 模式（`shadow-snapshot-sysv`）：一个按 key 的段、一个已 `IPC_RMID` 仍附着的段、带 `SEM_UNDO` 的信号量集、两条消息，快照、恢复后逐项核对。

结果（2026-12-06）：

| 套件 | Linux worker | Windows worker（wine） |
| --- | --- | --- |
| gVisor `shm_test`、`semaphore_test` | 53/53 | 53/53 |
| LTP `shm*`、`sem*`、`msg*` | 28/29 | 28/29 |
| `scope.c` 的 `sysv-*` | 4/4 | 4/4 |

LTP 余下的 `shmctl05` 要 `remap_file_pages`，不是 SysV。`shmctl01` 时过时不过：它在子进程于 `/proc/PID/stat` 里显示 `S` 之后读 `shm_nattch`，而这里一个信号要等目标线程自己跑起来才清掉它的睡眠状态（Linux 由发信号的一方在唤醒时清），所以可能数到还没 `shmdt` 的子进程；与 `futex_wait07`、`pause01` 同一个原因（90-known-defects.md）。gVisor 的 `msgqueue_test` 在原生 Linux 上就构建失败（桥接的问题），没有跑。macOS 只做了编译检查（check B）。

## 4. 与 Linux 的差别

- 池的大小（2.1）：超出时 `semget` 得 `ENOSPC`、带 `SEM_UNDO` 的 `semop` 得 `ENOMEM`，`msgsnd` 像队列满一样等。
- `munmap` 掉一次附着的一部分而同一对象还有别的映射时，附着数不变（2.4）。
- 唤醒是广播：等待者醒来重新看条件，没有 Linux 那样按到达顺序逐个尝试挂起的操作，所以多个等待者谁先拿到不保证是先来的那个。
- `GETNCNT`、`GETZCNT` 的等待登记最多 1024 个，超出的不计数。
- 恢复一个 `IPC_RMID` 之后仍被附着的段：附着的字节都在，但它的节点在恢复结束时随 tmpfs 的收尾释放，之后再按 id `shmat` 它得 `EIDRM`（Linux 允许）。

## 5. POSIX 消息队列

`mq_open`、`mq_unlink`、`mq_timedsend`、`mq_timedreceive`、`mq_notify`、`mq_getsetattr`，以及 `mqueue` 文件系统，由 `core/ipc/mqueue.c` 在 Linux、Windows、macOS 上同一份实现，语义按 Linux 的 `ipc/mqueue.c`。

### 5.1 记录放在 System V 的那段共享内存里

队列不另起一块实例内存，而是 `KernelSysvArea` 尾部的两张表（`core/ipc/sysvipc.h`，格式版本 2）：

| 表 | 记录数 | 说明 |
| --- | --- | --- |
| 队列 `KernelMqQueue` | 256（`fs.mqueue.queues_max` 的默认值） | 名字、属主和权限、`mq_attr`、消息链表头、通知登记、已删除标记、打开计数 |
| 打开 `KernelMqOpen` | 1024 | 一个打开描述：哪个队列（序号防重用）、`O_NONBLOCK`、读位置 |

两张表都用 `core/instance/slot_pool.h` 的空闲位图。消息本身复用 System V 的消息池（`kernel_ipc_message_new` 等），所以 System V 和 POSIX 共用一个锁、一个池、一组唤醒点。为此把两者共有的部分从 `sysvipc.c` 搬到 `core/ipc/ipc_area.{h,c}`：取得这段内存和它的锁（`kernel_ipc_space`、`kernel_ipc_lock`）、按对象种类和下标算唤醒点（`kernel_ipc_point`，种类多了一个 `KERNEL_IPC_MQUEUE`）、消息池。

锁只有一个：这段内存的锁字（持有者死了会被接管），只护记录本身；持锁时不睡、不发信号、不碰 netlink。发信号和投递 netlink 的 cookie 都是先在锁内把要做的事抄下（`Notice`），放锁后再做。

### 5.2 打开描述是实例对象

一个 `mq_open` 得到的描述和 netlink、伪终端的一样是实例级的打开文件（`KSCOPE_INSTANCE`）：`kernel_object_get` 一个 `KERNEL_OBJECT_MQUEUE`，槽位指向 `KernelMqOpen`；fork 时 `kernel_object_hold`，跨进程传递时由 `core/task/shared_file.c` 按 `KERNEL_REMADE_BY_MQUEUE` 在接收方重建（`kernel_mqueue_adopt`）。所以 fork 出的子进程改 `O_NONBLOCK`，父进程看得到，和 Linux 一样。

队列的寿命：`mq_unlink` 只标记已删除并让出名字；最后一个打开描述关掉之后（打开计数为零）队列和它的消息才收走（`reap`）。死掉的进程留下的打开记录由对象表的引用计数判定，下一次任何调用时收走。

### 5.3 通知和 `flush`

- `SIGEV_SIGNAL`：在空队列收到第一条消息且没有接收者在等时，给登记的进程排一个 `si_code = SI_MESGQ` 的信号（发送者的 pid 和 uid、登记时的值），然后撤销登记，与 Linux 的 `__do_notify` 相同。登记的进程已死的，按没有登记处理。
- `SIGEV_THREAD`：musl 和 glibc 的做法是开一个 netlink 套接字，把 32 字节 cookie 交给内核。这里 `mq_notify` 认出那个描述是 netlink 套接字（`kernel_netlink_description`），拿一个不属于任何进程的引用（`kernel_object_inflight_take`），通知时把 cookie 投进它的接收队列（`kernel_netlink_post`），最后一字节是 `NOTIFY_WOKENUP`；登记被撤销时投 `NOTIFY_REMOVED`。
- 登记随登记者的任何一次 `close` 撤销（Linux 的 `mqueue_flush_file`）。为此 `KernelFileOps` 加了一个 `flush`：描述符被关掉时调用，不管描述是否还有别的引用（`core/fd/fd_table.c` 的 `descriptor_closed`，记录锁的释放也搬到这里，03-files.md）。

### 5.4 等待

阻塞的发送和接收睡在队列的唤醒点上。睡眠本身原先是 System V 专用的 `kernel_ipc_sleep_*`，它其实只依赖"一个 wake 加一个唤醒点"，所以提成通用的 `core/event/point_sleep.{h,c}`（`KernelPointSleep`）：能 park 的调用 park，否则就地睡；System V 在它上面只多保存 semop 的等待登记（`release` 钩子）。netlink 套接字的阻塞接收也用它（见 5.6）。

超时是 `CLOCK_REALTIME` 的绝对时间：每次睡之前换算成单调时钟的截止时间，醒来后按实时时钟重新判断，所以 park 后重跑看到的是同一个截止时间。`mq_timedsend`、`mq_timedreceive` 按 `SA_RESTART` 重启（`abi/*/signal_frame.c` 的 `restart_kind`）。

### 5.5 `mqueue` 文件系统

`mount -t mqueue none DIR` 得到的目录列出全部队列（`DT_REG`），根目录 `041777`。在里面 `open(O_CREAT)` 用默认属性建队列，`unlink` 等于 `mq_unlink`（但别人的队列是 `EPERM`，因为根目录有粘滞位），`chmod` 改权限，`mkdir`、`symlink`、`rename`、`link`、`mknod` 都是 `EPERM`。打开一个队列文件得到的就是同一种描述：`read` 给出 `QSIZE:… NOTIFY:… SIGNO:… NOTIFY_PID:…` 一行，`write` 是 `EINVAL`，`mq_send`、`mq_getattr` 照样能用。

`/proc/sys/fs/mqueue/` 下五项是只读的 Linux 默认值（`KERNEL_MQ_*`），`RLIMIT_MSGQUEUE` 默认 819200 字节，按 Linux 的公式记账（消息字节数加每条消息和每个优先级的开销），超出得 `EMFILE`。

### 5.6 netlink 的阻塞接收

之前 netlink 套接字的 `recv`、`read` 在没有消息时总是返回 `EAGAIN`，因为原有的使用者（路由查询、udev 监听）都是先 `poll` 或者请求后立刻有回答。musl 的 `SIGEV_THREAD` 线程直接阻塞在 `recv` 上，于是补上 Linux 的语义：阻塞的套接字在空队列上睡到有消息（`MSG_DONTWAIT` 和 `O_NONBLOCK` 除外），睡在套接字自己的唤醒点上，每次投递放锁后都会通知它。`SO_RCVTIMEO` 还不生效。

### 5.7 测试

- `tests/linux/mqueue.c`（`mqueue-host`、`shadow-mqueue`，check L）：名字规则、按优先级取消息、非阻塞和超时、另一个进程唤醒阻塞的收和发、fork 共享描述的 `O_NONBLOCK`、`SIGEV_SIGNAL` 的 `si_code`/值/发送者、`SIGEV_THREAD`、删除后仍可用、`/proc/sys/fs/mqueue`、`RLIMIT_MSGQUEUE`。先在宿主内核上跑。
- gVisor `mq_test`：普通身份 10 例，Linux worker 和 wine 下的 Windows worker 都通过；root 身份 17/18（多了挂载、`OpenAsFile`、`UnlinkAsFile`、DAC 豁免几例）。都加进了 guard 和 root guard。
- LTP `mq_notify01`、`mq_notify02`、`mq_timedreceive01`、`mq_timedsend01`：Linux worker 和 wine 下都通过，预期失败已删除。

结果（2026-12-19，本机 Linux x86-64；wine 在本机跑）。macOS 只编译过。

### 5.8 没做的、与 Linux 的差别

- IPC 命名空间：`unshare(CLONE_NEWIPC)` 仍是 `EINVAL`，所以 gVisor 的 `ChangeIpcNamespace` 记为预期失败；所有进程看到同一组队列。
- 快照：实例里只要还有队列，`vmia snapshot` 就拒绝（"POSIX message queues are not saved"）。保存需要一节自己的格式：队列、消息、通知登记、打开描述。
- `fs.mqueue` 的五个值只读，不能改。
- 停在 park 里的接收者不算进"有接收者在等"，所以在这种时刻发来的第一条消息可能仍触发通知（Linux 不会）。
- 唤醒是广播，等待者醒来重新看条件，不保证先来先得（与 System V 相同）。
- 队列不能改属主（`chown`）；`/proc/PID/fd` 里的路径是 `/名字`，不带挂载点。
