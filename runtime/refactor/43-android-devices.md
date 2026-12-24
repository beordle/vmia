# Android 设备与用户态验证

devfs 提供 `/dev/ashmem`、`/dev/binder`、`/dev/hwbinder` 和 `/dev/vndbinder`。设备由 VMIA 的 guest 内核实现，宿主无需安装 Android 设备驱动。

ashmem 在 tmpfs 的匿名 inode 上保存区域大小、名称和保护掩码。每次打开新区域，复制描述符或传递 FD 时共享原有的区域。映射保留第一次创建时允许的访问权限，已有的可写映射可以继续写。支持 pin、unpin 和管理员显式清除未 pin 的页。尚未接宿主内存压力回收。

Binder 的三个 context 分开注册 context manager。每个打开文件对应一份事务缓冲区和实例内的 endpoint。工作进程通过实例共享表投递事务和通知，接收方把数据写入自己的缓冲区，guest 以只读映射访问。实现覆盖 64 位协议、同步调用及回复、单向调用、标准 Binder 对象和句柄转换、FD 传递、节点强弱引用、死亡通知及 looper 线程池扩展。FD 与 `SCM_RIGHTS` 共用同一个"在途文件"模块（`core/net/file_right.{h,c}`，`KernelFileRight`；14-unix-sockets.md 第 6 节）：凡是 AF_UNIX 能传的文件 Binder 都能传，包括实例造的设备（`/dev/null`、`/dev/zero`、`/dev/urandom` 等，`STATUS`）、eventfd/epoll/timerfd/signalfd（`EVENT`）、实例内 pipe 与 FIFO、tmpfs 文件与 memfd、宿主文件（broker 句柄保留）、TCP/UDP socket、dma-buf 和实例内的 Unix socket 端点。以前 Binder 有一份只认 tmpfs、FIFO、Unix 端点和宿主句柄的副本，`/dev/null` 之类得到 `EOPNOTSUPP`，整笔事务失败（Android 的 `cmd package list packages </dev/null` 报 "Failed transaction"）。发送时从发送方取下文件并由事务自己持有（端点记在 `KERNEL_TRANSPORT_OWNER_PID` 名下，描述记为在途），投递 `BR_TRANSACTION`/`BR_REPLY` 时装入接收方（FDA 原地改写），装入后或事务失败、线程退出时释放；描述在途时结束的，按 AF_UNIX 丢弃队列的方式回收。Binder 的共享状态不进快照（打开 Binder 的实例不能快照），因此 `KernelBinderFd` 变大（每项 48 字节）不涉及快照格式。事务描述符池有 4096 个槽，Parcel 数据使用独立的 64 MiB 共享区，单笔最多 256 KiB。投递时即在目标进程的映射中预留缓冲区；单向事务占用目标映射的一半作为配额，含缓冲区元数据，直至接收方发送 `BC_FREE_BUFFER` 才释放。scatter-gather 支持间接缓冲区、父缓冲区指针修正及 FD 数组。SELinux transaction context、binderfs 和活动设备的快照恢复尚未支持。

节点的强弱引用分别计数。导出 Binder 对象时，节点通知固定投递到导出线程的待办队列；读取先清该线程队列，再读进程队列。仍被持有的强弱引用对应的 `BR_INCREFS`、`BR_ACQUIRE` 会先于同一导出线程的事务完成通知交给用户态；若最后一个强引用在通知送达前释放，Linux 会合并这次尚未送达的获取与释放。`BC_INCREFS_DONE` 和 `BC_ACQUIRE_DONE` 才撤销已送达通知阶段的引用保护。事务缓冲区持有翻译后的对象和目标节点引用，`BC_FREE_BUFFER` 或失败回滚时才释放。进程死亡按目标句柄投递 `BR_DEAD_BINDER`；清除通知若与死亡通知交错，则等 `BC_DEAD_BINDER_DONE` 后投递 `BR_CLEAR_DEATH_NOTIFICATION_DONE`。`tests/android/devices.c` 检查多对象顺序、完成通知、引用释放、失败回滚、死亡通知及线程池扩展。引用生命周期和通知队列对照 [Linux Binder 驱动](https://android.googlesource.com/kernel/common/+/refs/heads/android-mainline/drivers/android/binder.c)。

## Binder 跟踪

`/proc/binder/stats` 的 `total_*` 计数不会随环形记录覆写而清零。`tx_states` 显示排队、已投递、已回复及仍被接收方持有缓冲区的事务数；`allocator` 显示目标映射预留、单向配额及共享 Parcel 页的占用。
`active_tx` 行保留实例事务槽中的来源、目标、状态、目标线程和回复关联，可用于在事件停止后查等待链。

在 Apple Silicon 上运行 `VMIA_ANDROID_RECORD=waits VMIA_ANDROID_STABLE_SECONDS=70 sh tests/android/run_redroid_hv.sh BUILD_DIR/vmia REDROID_ROOTFS 4`，脚本打印的状态目录里会生成 `boot.vmtrace`。使用 `vmia trace waits FILE --comm system_server` 查主线程，使用 `vmia trace timeline FILE --pid PID --kind binder.` 查看整个进程的 Binder 事件。将 waits 改为 full 可增加每次系统调用和 HV 进出记录，默认 off。详见[统一跟踪](tracing.md)。

运行时加 `--trace=binder`，可在 guest 中读取 `/proc/binder/trace` 和 `/proc/binder/stats`。前者是实例共享的 8192 条环形记录，按 `seq` 排序，跨 worker 记录 open、close、事务排队和投递、回复、缓冲区释放、引用和死亡通知、等待及失败路径；覆写条数见 `overwritten`。等待事件每轮实际工作只记录一次，避免无工作唤醒覆盖有用的事务事件。后者显示实例池用量、各 context manager 的等待线程和排队事务，以及跨进程唤醒门铃计数。跟踪默认关闭，不保存 Parcel 内容。`tx` 是事务序号，`wire` 是已识别的 `BC_*` 或 `BR_*` 命令。通知事件中的 `ptr`、`cookie` 是 guest Binder 对象身份值；事务排队显示数据及偏移表字节数，引用事件显示强弱引用计数；写入命令失败时它们分别显示命令游标和写缓冲区大小；`result` 在失败事件中是负 errno，在事务投递事件中是 `BR_*` 命令的整数值。读取的是打开文件时的快照，因此应在故障发生后重新打开。`VMIA_ANDROID_TRACE=1 sh tests/android/run_redroid_hv.sh BUILD_DIR/vmia REDROID_ROOTFS` 会启用跟踪，并在脚本状态目录中保存 `binder-trace.log` 与 `binder-stats.log`。

Linux ARM64 用 `--debug aarch64-4k` 运行需要 4 KiB 页的 guest。Apple Silicon macOS 用 `--engine hv --debug aarch64-4k`。guest 的 Stage 1 采用 4 KiB 页，Hypervisor.framework 的 Stage 2 映射仍采用 16 KiB 宿主页。同一个按 16 KiB 对齐的客体地址块内，只有位于同一 guest 区域、指向同一宿主页的页表项才能复用一次 Stage 2 映射。单独撤销页表项后，最后一个使用该 IPA 的项消失时才解除宿主映射。Stage 1 页表分别控制每个 4 KiB 页的读写与执行权限，文件共享映射保留同一个后备对象。进程可以在 64 KiB 到 4 GiB 之间显式映射，普通分配用 8 GiB 高地址窗口。exec 时高地址窗口按实例的 `vm.mmap_rnd_bits` 设置重新选址，fork 保留父进程地址。目前 macOS 的 4 KiB HV 模式没有快照支持。ELF 装载接受只执行的 PT_LOAD。

Hypervisor.framework 固定宿主文件页时要求宿主映射可写。immutable 文件的内容在实例的生命周期内固定，因此只读共享映射可以在宿主用私有视图，guest 仍保留它的共享映射标志及文件身份。可写共享映射继续直接使用后备文件。

`tests/android/devices.c` 由 Linux guest 测试编译运行，检查 ashmem 跨映射读写、pin/purge 和 Binder 跨进程往返、单个 FD 与 FD 数组传递，以及一笔事务里传 `/dev/null`、eventfd 和 UDP socket（`binder_file_kinds`：接收方写 `/dev/null`，读写同一个 eventfd 计数，用收到的 socket 发给它自己，发送方从自己的描述符读到）。`tests/android/servicemanager.sh` 另外使用 rootfs 中的 Android `servicemanager` 和 `service list` 检查实际 Bionic 客户端与服务端。ReDroid 10 ARM64 的 `system/apex` 已展开，运行前在 `/apex` 下按模块名链接；`com.android.runtime.debug` 应对应 `/apex/com.android.runtime`。

## Binder 的待办队列

Linux 的 binder 把待办工作（`binder_work`：事务、`BR_TRANSACTION_COMPLETE` 之类的回执、节点引用通知、
死亡通知）挂在 FIFO 链表上：每个进程一条 `proc->todo`，每个线程一条 `thread->todo`，每个节点一条
`async_todo`。`binder_thread_read` 先取本线程队列的队首；线程队列空、且线程可以取进程工作时
（`binder_available_for_proc_work_ilocked`：是 looper，没有事务栈 `transaction_stack`，没有线程工作）
才取进程队列的队首。单向事务在 `binder_proc_transaction` 里看目标节点的 `has_async_transaction`：
未置位就置位并照常入队，已置位就进节点的 `async_todo`；`binder_free_buf` 释放单向事务的缓冲区时，
把 `async_todo` 的队首移到进程队列的**末尾**，队列空了才清掉标志。

以前 `core/fs/binder.c` 没有队列：每次 `BINDER_WRITE_READ` 的读和每次 `poll` 都调用 `ready_work`，
两遍扫完实例全部 2048 个事件槽、通知位图和所有存活事务，按序号取最小的一项；判断单向事务是否被挡
（`pending_oneway`）、线程是否在等回复（`pending_reply`、`awaiting_reply`）又各扫一遍存活事务；
`thread_of` 最多扫 1024 个线程槽，读到工作后判断是否另有线程在等又扫一遍。ReDroid 启动的
`perf record -g` 里 `binder_ioctl` 占实例 CPU 的 9.4%，其中 `ready_work` 自身约 6%。

现在的结构照 Linux（`binder_state.h`）。实例共享表跨宿主进程，所以链表用下标不用指针：工作项是
一个 32 位引用，高 8 位是种类（事件、事务、节点通知），低位是表下标；链表的名字同样是种类（进程
todo、context manager 句柄的单向队列、线程 todo、线程已投递的同步请求、节点的单向队列）加属主下标。
每项至多在一条链表里，`KernelBinderLink` 记着是哪条，摘除和插入都是 O(1)：

- 事件（`post`）按 `tid` 进线程或进程队列；节点通知进导出线程或属主进程的队列（`notice_queue`），
  条件和以前的 `update_node` 一样；事务排队（`transaction_state` 进 `TX_QUEUED`）时，`to_tid` 有值
  （同步回调回到祖先线程、回复）进那个线程的队列，否则进进程队列，单向事务先过节点的单向队列。
  以 context manager 句柄（0 号）为目标的事务没有节点，进程自己带一份单向队列（`KernelBinderProc.async`）。
- 序号照旧从 `binder->sequence` 取，入队时已是最新，所以追加即有序。线程退出时它队列里剩下的节点
  通知和 `BR_CLEAR_DEATH_NOTIFICATION_DONE` 交给进程队列，按原序号插回原位（`work_insert` 从队尾往前找），
  这和以前一致；Linux 在线程退出时丢弃这些工作，这里保留以前的做法。
- 线程的已投递同步请求按序号挂在 `incoming` 上，队尾就是 `pending_reply`（Linux 的事务栈顶）；
  线程自己在途的同步请求计数 `outgoing`（以前的 `awaiting_reply`），事务记着计到哪个线程槽
  （`from_thread`），线程槽释放时清掉。`ready_work` 因此是常数时间：线程队列非空取队首并禁止这次
  读取再取进程工作；否则是 looper、`incoming` 空、`outgoing` 为 0 时取进程队列队首。
- 线程用 `(proc, tid)` 的散列查找，空槽串成空闲链；事件槽同样有高水位和空闲链；进程记着等待中的
  线程数（`waiting_threads`），`BR_SPAWN_LOOPER` 的判断不再扫线程表。

与以前可观察到的不同只有一处：同一节点的单向事务被前一笔挡住、前一笔的缓冲区释放后，下一笔以前按
原序号排在进程队列里，现在照 Linux 追加到队尾，因此几个节点各有积压时，交付顺序是缓冲区的释放顺序。
`devices.c` 的 `binder_async_order` 检查这一点（两个节点各两笔，先放第二个节点的缓冲区，第二个节点的
下一笔先到），旧实现在这里失败；`binder_nested_order` 检查回调回到等待中的调用线程、先于更早的进程
工作，等待回复的 looper 不取进程工作，以及两边事务栈按从新到旧回复。`binder_thread_order`、
`binder_isolation.c`、`binder_interrupt.c` 新旧实现都通过。

测量（4 核共享的 x86-64 Linux 容器，负载不稳，交错各跑 5 次取中位数）：`tests/android/binder_bench.c`
两进程同步往返，每次往返的 CPU 时间（vmia 全部进程的 user+sys）旧 80.3 µs、新 29.1 µs（0.36 倍）；
另一进程积压 500 笔未读单向事务时旧 195.3 µs、新 81.2 µs（0.42 倍）。墙钟时间受唤醒延迟和机器负载
左右，噪声大（中位数 0.38 倍和 0.65 倍）。ReDroid 10 x86-64 启动到 `sys.boot_completed`（帧指针构建，
`perf record -g -F 299` 跟随启动脚本的进程树，新旧各一次）：`binder_ioctl` 含子调用从 4.80% 降到 2.29%，
`ready_work` 的 1.74% 自身时间消失，剩下的主要是解锁后唤醒和锁本身。

没有做的：事务缓冲区的查找（`buffer_offset` 为新缓冲区找位置、`BC_FREE_BUFFER` 找事务）仍扫存活事务，
`find_ref` 仍扫引用表，Linux 用每个进程的红黑树；这次的测量里它们不显著。Linux 把同步事务直接派给
一个空闲线程（`binder_select_thread_ilocked`）而不是留在进程队列，这里仍由任一 looper 取进程队列。
线程槽或事件槽用尽时，`post` 和排队返回 `ENOSPC`（以前只在事件槽用尽时），节点通知退回进程队列。
Binder 状态不进快照（`binder_snapshot` 返回 `ENOTSUP`），布局变化不涉及快照格式；实例共享表的
`KernelBinder` 增加约 226 KiB（x86-64 默认上限，约 78 MiB 中），Windows 预先提交的大小随之增加。
macOS、Windows、WebAssembly 上只编译过。

## 在途文件与 broker

事务携带的描述符（`BINDER_TYPE_FD`、`BINDER_TYPE_FDA`）是在途文件（`core/net/file_right.h`，与 AF_UNIX 的
SCM_RIGHTS 同一套）：发送时从发送方的描述符取出文件，由事务持有，投递时装成接收方的描述符，事务失败时放掉。
这三步对宿主文件都要问 broker（宿主文件的在途形式是 broker 对它句柄的 hold：`hold_handle`、`fetch_handle`、
`release_handle`），对实例里的描述还要拿对象表、AF_UNIX 的锁。

**缺陷。** 以前这三步都在 Binder 锁里做（`hold_fd`、`receive_fd`、`release_rights`）。Linux 的 broker 是单线程：
两次请求之间收尸（`reap_children`），收尸时 `kernel_binder_process_gone` 要拿 Binder 锁。于是一个进程结束的那一刻，
若另一个进程正拿着 Binder 锁等 broker 回它的 fetch，broker 等锁，持锁者等 broker，两边都不动，随后实例里每个
进程都卡在各自的下一次 broker 请求上。`vmia stop` 杀掉 pid 1 时最容易撞上（ReDroid 第二次启动后的 stop 挂住，
broker 在 `kernel_ptable_lock_word` 里空转），平时任何进程结束都可能触发。持锁者活着，所以锁字的“持有者已死”
接管不会、也不该生效。

**规则。** 拿着 broker 进程可能要等的锁字时不向 broker 发请求（13-broker.md 第 3.1 节，那里说明为什么规则定在
成员一侧、锁字分哪两类、哪些地方有断言）。Binder 锁是普通锁字，所以在途文件只在锁内换手、在锁外处理，
和 Linux 的做法一致（发送时把 fd 记成 `binder_txn_fd_fixup`，在接收方任务里 `binder_apply_fd_fixups` 安装，
都不在发送路径的锁里）：

- **发送。** `queue_transaction` 在锁内解析并翻译整个事务，遇到描述符只记下编号和它在缓冲区里的位置
  （`BinderSend`，在发送线程的栈上）。没有描述符的事务照旧在这一次持锁内入队。带描述符的事务先占住槽位、
  状态为 `TX_TAKING`（不在任何队列里，别人不会投递它），放锁；`take_files` 在锁外逐个取文件
  （`kernel_file_right_take` 加 `kernel_file_right_hold`）；再拿锁，`commit_transaction` 核对槽位还是它的
  （`TX_TAKING` 期间槽位带一个只属于它的序号），把文件交给事务后入队。取文件失败、线程槽用尽时照旧回
  `BR_FAILED_REPLY`。期间目标端点或目标线程结束：`orphan_taking` 只清掉事务占的缓冲区和引用、把目标清零，
  槽位留给发送方自己收尾，回 `BR_DEAD_REPLY`。发送方自己的端点结束则整个放掉。
- **接收。** `read_one` 取到带文件的事务时先让它离开队列、状态为 `TX_INSTALLING`（文件仍归事务，接收线程只拿
  一份副本，`BinderInstall`），`read_available` 放锁，`install_files` 在锁外装描述符，再拿锁，确认事务还是那一个
  后由 `deliver` 写缓冲区和描述符号、完成投递。投递成功，事务对文件的持有在锁内从共享记录里取走，放锁后由
  接收线程放掉。读者的地址写不进去（`EFAULT`）：关掉已装的描述符，事务回到原来的队列（`requeue`，按序号回到
  原位；占着单向队列的那一笔直接回进程队列），下次再读。装不上（例如描述符表满）：照旧失败，同步请求的发送方
  得到 `BR_FAILED_REPLY`。期间接收端点结束：事务随端点结束，接收线程回来发现事务不在了，关掉已装的描述符。
- **放掉。** 事务带着文件结束（目标端点或目标线程结束、投递失败）时不在锁内放文件：`transaction_state` 把这样的
  槽位变成 `TX_RETIRED`，只留下文件，挂到 `KernelBinder.retired`；`unlock` 在放锁后 `drain_retired`，
  每次持锁取下一个槽位的文件、释放槽位，放锁后再 `kernel_file_right_release`。挂链发生在共享内存里，
  所以挂上之后进程被杀也不丢：下一个放 Binder 锁的进程（包括收尸的 broker）接着清。

一个文件至多被放一次：它先在锁内离开共享记录，取走它的线程再在锁外放。因此进程恰好在两者之间被杀时，
那个文件（broker 的 hold，或描述的在途计数）留到实例结束；发送方在取了文件、还没交给事务时被杀也一样。
没有做成恰好一次：那需要让 broker 记下每个成员手里的在途文件（90-known-defects.md）。

`in_flight` 把 `TX_INSTALLING` 算作在途（发送线程的 `outgoing` 不变）。`/proc/binder/stats` 的 `tx_states`
不统计这三个新状态。`KernelBinder` 增加一个 `retired` 字（4 字节）。

**验证。** `tests/android/binder_fd_reap.c`（check L 的 `shadow-android-binder-fd-reap`）：一个进程连续 2000 次把
宿主文件的描述符经事务发给 context manager 并等回复，另一个进程不停制造孤儿（孤儿的宿主进程由 broker 收尸）。
修改前的 worker 上 5 次运行 5 次挂住（10 秒超时），修改后 25 次都通过，每次约 1.5 秒。`devices.c` 原有的单个 FD、
FD 数组、管道端往返照旧通过。`tests/core/test_process_table.c` 的 `check_broker_words` 检查两类锁字的判定和
broker 进程等成员锁字时的断言。ReDroid（arm64 镜像，Linux x86-64 shadow，`tests/android/run_redroid_shadow.sh`）在同一状态目录反复启动、
每次以 `vmia stop` 结束：只改 Binder 时 4 次（`sys.boot_completed` 在 43、62、72、66 秒），加上 tmpfs 的修改后
6 次（82 到 134 秒，机器同时在跑别的检查和别的启动，负载 10 到 30），`vmia stop` 都在几秒内返回。另有 2 次
实例启动完了而脚本一直等在它的第一个 `vmia exec` 上：那是 exec 的流描述符被 fork 出的 worker 继承
（90-known-defects.md，与本节无关），手工 `vmia exec` 和 `vmia stop` 当时都正常。宿主内核没有 binder，这个测试没有原生对照（`devices.c` 同此）。macOS、Windows、WebAssembly 上
只编译过。

## init 使用的文件系统

`/dev` 的新目录、文件、链接和 socket 由实例共享的 tmpfs 保存，预置设备和 PTY 仍经各自的设备接口打开。`security.selinux` 随 tmpfs inode 保存，由具备 `CAP_SYS_ADMIN` 的 guest 进程写入。FD 上的扩展属性操作直接访问该 inode，硬链接、改名、解除链接和跨进程传递 FD 都不会换掉它。也支持 tmpfs 上的 `user.*` 和 `trusted.*`。标签可随 tmpfs 快照保存。VMIA 目前没有 SELinux 策略引擎。

`mount("tmpfs")` 创建独立的 tmpfs，支持通过符号链接定位目标，以及 `mode`、`uid`、`gid`、`size`、`nr_blocks` 和 `nr_inodes` 选项。惰性卸载会从路径查找中摘除挂载树。已打开的 FD 和工作目录继续持有原挂载的 inode。

`unshare(CLONE_NEWNS)` 为调用线程复制文件系统上下文和挂载表。fork 继承调用线程的挂载视图，线程的 cwd、umask 和根目录遵循 CLONE_FS 的共享关系。shared peer group 在实例范围内发布 mount 和 umount，slave 接收上游事件。实例最多同时容纳 128 个挂载命名空间（`KERNEL_MOUNT_NAMESPACES`）。命名空间随进程结束而释放（Linux 的 `exit_task_namespaces`）：宿主进程退出或被杀时不运行任何客体代码，进程自己的文件系统上下文没法归还引用，所以 `KernelMountSpace.refs` 只算活进程之间的引用，释放由进程表决定：进程结束时（`release_process` → `kernel_mount_space_process_gone`），除初始命名空间外，凡是没有别的活任务在其中（`KernelPidRecord.mount_ns_inode`，fork 和新线程从创建者继承，`unshare` 后发布），也不是某个活进程刚创建、尚未发布的（`creator`），一律释放。以前这些命名空间从不释放：Zygote 每启动一个应用就 unshare 一次，约 120 个应用进程之后 `Failed to mount /mnt/runtime/default to /storage: No space left on device`，再也启动不了应用（`tests/linux/mount_namespace_exit.c`，L：300 个依次结束的命名空间，同时一个父进程已退出、只剩子进程的命名空间保住它的挂载）。每个命名空间最多 64 个运行时挂载（`KERNEL_RUNTIME_MOUNTS`，原来 32），每个进程的挂载表最多 96 项（`KERNEL_MOUNT_MAX`，启动挂载加运行时挂载，原来 48）：init、vold 和 Zygote 在应用的命名空间里留下约 31 个运行时挂载，Zygote 再把 `/mnt/runtime/default` 递归绑定到 `/storage`，32 的上限让它时有时无地 ENOSPC（取决于 vold 的 FUSE 挂载在命名空间复制之前还是之后到达）；同一个测试里 24 个 tmpfs 加它们目录的递归绑定，共 49 个，原生通过、旧 vmia ENOSPC。快照预检（`core/snapshot/preflight.c`）原来用 32 位掩码记成员列过的挂载，超过 32 项是未定义行为，改为按项记。仍不对的：打开的 `/proc/PID/ns/mnt` 不保住命名空间（Linux 会），进程里不同线程分属不同命名空间时只按各自的任务记录算。命名空间 inode 可通过 `/proc/PID/ns/mnt` 查看，尚不支持 `setns` 或 `clone(CLONE_NEWNS)`。

fork 出的子进程里，它的文件系统上下文（进程的，和 fork 的线程自己的）是父进程内存的副本，副本对实例共享状态的引用（挂载命名空间的 `refs`，它挂上的 tmpfs 绑定的根节点，`kernel_tmpfs_bind_reference`）是父进程持有的。子进程在 `kernel_files_after_fork_with` 里为这些上下文各取一份自己的引用（`hold_inherited`），之后它放掉的（`kernel_task_files_become_process` 放掉进程原来的上下文，umount，上下文结束）才是自己的。原先子进程放掉的是父进程的引用：Zygote 的子进程 unshare 后绑定 `/mnt/user/0` 到 `/storage/self`，再 fork 的孙进程一结束，`/mnt/user/0` 的目录节点就多减一次，最终被释放而目录项还在，槽位被下一个新文件（system_server 的 `recoverablekeystore.db`）占去，Zygote 再给 system_server 准备目录时 `fs_prepare_dir failed on /mnt/user/0`（Not a directory），system_server 起不来（`tests/linux/mount_namespace_exit.c` 第三段，L：原生通过，旧 vmia 目录变成文件，新 vmia 通过）。仍不对的：宿主进程退出或被杀时不归还它对 tmpfs 绑定根节点的引用（attach 时取的本来就是这样），这些节点不会被提前释放，只会多留到实例结束。

进程结束时它的挂载命名空间在 broker 里释放（`kernel_mount_space_process_gone`），tmpfs 绑定放开对根节点的引用（`kernel_tmpfs_release_bind`）。broker 单线程地同时为各进程服务，而 worker 会拿着 tmpfs 存储的锁同步调用 broker（对象的 hold、fetch、release，`tmpfs.c` 的 `drop_object`、`handle_of`、`new_object`）：broker 这时若等那把锁，两边都不再往下走。ARM64 ReDroid 里 system_server 被杀时就这样卡住，此后所有碰 tmpfs 的进程（init、surfaceflinger、storaged……）都在锁上自旋。现在放开引用时只试一次锁（`kernel_ptable_try_lock_word`）；锁被占就把节点号放进存储里的 `deferred` 槽（64 个，`KERNEL_TMPFS_DEFERRED`），由下一个拿到锁的进程在 `locked()` 里放开（`drain_deferred`，和 `reap_mapped_nodes` 同一种"下一个拿锁的人顺手做"）。被放开的引用在那之前一直让节点保持原样，所以槽里只存节点号。64 个槽都占着时才退回等锁（没有改；同时有 64 个以上的绑定在锁被占时放开才会遇到）。存储格式因此到第 8 版。tmpfs 拿着锁调 broker 本身没有改（锁字的约定是不跨宿主调用，`process_table.h`）：要改就得在 `handle_of` 等处放锁再取，牵涉 tmpfs 的大部分路径。单元测试：`tests/core/test_tmpfs_memory.c` 的 `test_bind_release_while_locked`。

后来补上的两处（13-broker.md 第 3.1 节把这条规则写成了两类锁字，并加了断言；这两处是断言在 clang 构建的 worker 上跑 check L 时找到的，都没有见过真的卡住）：

- 命名空间里的 tmpfs 挂载本身（不是绑定）随命名空间释放时，broker 在 `tmp_type_unmount` 里仍然等 tmpfs 存储的锁（`shadow-mount-namespace-exit`）。
- 挂载都是在挂载命名空间的锁（`instance->mounts->lock`）里摘掉的，而 broker 收尸时要等这把锁。worker 自己 `umount` 一个 tmpfs、或离开命名空间时，在这把锁里拿 tmpfs 的锁、放文件的对象，也就是拿着 broker 要等的锁去问 broker（`shadow-cred-filecaps` 的 umount）。

现在两条路径共用 `lock_to_release`（`core/fs/tmpfs.c`）：worker 拿着 broker 会等的锁时根本不拿 tmpfs 的锁（拿到锁的人要先替别人做欠下的清理，那也会问 broker），broker 只试一次锁；做不了的留在存储里，绑定的引用进 `deferred`，挂载进 `unmounts`（16 个，`KERNEL_TMPFS_UNMOUNTS`，记挂载槽号和挂载名：到清理时槽可能已经是别的挂载的，名字对不上就什么也不做），都由下一个拿到 tmpfs 锁的进程在 `drain_deferred` 里做完，在它看任何状态之前。不拿挂载锁的路径（进程丢掉自己对已消失挂载的视图、`mount` 失败后的回退）照旧直接拿锁。槽满时仍退回原来的做法（90-known-defects.md）。存储格式到第 9 版。单元测试：`test_release_under_a_broker_word`（worker 拿着别的锁字时卸载和放绑定都留在存储里，下一次 tmpfs 操作做完；过期的记录不会退掉占了同一槽的新挂载；broker 在锁空闲时当场做，锁被占时留下）。

新 worker（Windows 的 fork 子进程、任何宿主上 vfork 的 exec 记录起的 worker）收进程的描述符时，挂载的文件按挂载键找到自己的那份挂载（`kernel_files_mount_key`）：运行时挂载的键是记录号，启动挂载的是它的 mountinfo 号（每个 worker 以同样顺序建同一张启动表，号相同；以前用它在表里的下标，而运行时挂载插在较短的前缀之前，下标随进程挂过什么而变）。交接流的第一节是进程所在的挂载命名空间（`HANDOFF_MOUNTS`）：新 worker 先加入它（`kernel_mount_space_join`），接入它的运行时挂载，再收描述符和工作目录；接入时的文件系统类型拿到的是要接入的那个 `KernelFiles`，不是 `kernel_current` 的（新 worker 那时还没有当前任务）。`smoke mount-fork` 检查 fork 子进程和 exec 的新程序收到 `/dev/null` 和运行时挂载的 proc 里的文件。命名空间不由父进程替子进程预先持有：父进程在子进程加入前离开它且它再无别的进程时，子进程收不下交接（`ESTALE`）。

bind 支持 immutable 启动挂载、实例共享 tmpfs 里的目录，以及启动时的 overlay 根（rootfs 包上叠 tmpfs 或 `--upper`）里下层也有的目录。别的 worker 按路径重新接入 bind（`mount_space.c` 的 `attach_bind`），所以只收路径不会变的目录：overlay 里下层有的目录改名是 `EXDEV`（`kernel_overlayfs_directory_fixed`），只在上层的目录可以改名，对它 bind 仍是 `EOPNOTSUPP`（Linux 允许）；bind 之后源目录被删除时，新的 worker 找不到它，这个 bind 在它的视图里缺席（Linux 仍显示已删除的目录）。apexd 把 `/system/apex/NAME` bind 到 `/apex/NAME@VERSION`，再把后者 bind 到 `/apex/NAME`：bind 的 bind 也按同一个 overlay 的路径记录（`smoke overlay` 的 `overlay-bind*`）。tmpfs bind 持有原 inode，允许两个挂载点访问同一份数据。`MS_BIND | MS_REC` 会按父子顺序复制目录下的子挂载；FUSE 根目录的 bind 共用原连接和设备号，最后一个挂载卸载时才结束连接。`tests/linux/fuse.c` 的 `bind` 模式检查源挂载卸载后目标仍可访问。文件 bind、FUSE 子目录 bind、两个运行时挂载在同一路径上的堆叠和挂载命名空间快照尚未实现。

`tests/android/init_fs.c` 检查 `/dev` 的标签、目录挂载、跨进程访问 inode、卸载后的 FD 和工作目录，以及反复挂载卸载。也检查以 `/proc/self/fd/N` 修改 socket inode 的权限，并通过 `mountinfo` 读取传播组。`tests/android/hv_pages.c` 同时核对 `/proc/self/stat` 发布的初始栈地址在 `/proc/self/maps` 的栈区间内。Bionic 用这两个文件确定主线程的栈边界。

## 进程与 futex

`CLONE_THREAD` 只要求 `CLONE_VM | CLONE_SIGHAND`，文件表与文件系统上下文分别由 `CLONE_FILES`、`CLONE_FS` 决定是否共享。非线程的 `CLONE_FILES` 进程共用带引用计数的文件表；`execve` 先解除共享，再关闭 `CLOEXEC` 描述符。vfork 子进程从共享文件表复制私有表后，转为正式进程时会放弃原共享表的引用。macOS 原生 HV 在单个宿主进程内运行多个 guest 进程，每个 guest 进程各有私有 futex 表；共享映射的 futex 仍使用实例共享表。这避免不同 guest 进程在相同虚拟地址上使用 `FUTEX_PRIVATE_FLAG` 时错误唤醒彼此。Linux worker 的普通宿主 fork 模式无法在两个宿主进程间共享用户态文件表，因此对这类进程 clone 返回 `EOPNOTSUPP`；其 window 模式运行同一套实例内语义。`tests/android/clone_thread_files.c`、`clone_process_shared.c`、`vfork_shared_files_exec.c`、`futex_private_process.c` 和 `child_signal.c` 检查这些语义。

## 实测进度

阻塞的 `BINDER_WRITE_READ` 被信号打断时，`BR_NOOP` 虽已写入读取缓冲区，但 Linux 不推进
`read_consumed`。VMIA 在错误返回及内部停放时恢复读取前的计数；ARM64 HV 和 shadow
的中断回归验证了 `EINTR` 与零计数。此前跟踪显示 SurfaceFlinger 的单向事务积压占满
全局事务槽，令 servicemanager 的无关回复失败。独立的 Parcel 区和目标进程单向配额
让忙碌的 hwbinder 接收方不能耗尽 `/dev/binder` 的事务描述符；`binder_isolation.c`
以 700 笔未读取的单向事务和另一 context 的同步往返验证了这一点；还检查无效回复
会通知原调用者并结束等待。旧实现会在后一场景中一直等待。

Binder 的一次读取在选择第一项工作时就确定能否取进程队列。已有线程工作或同步事务栈时，这次读取只处理线程工作。即使读完所有 `BR_TRANSACTION_COMPLETE` 后缓冲区还有空间，也要等下一次读取重新判断资格。这样持锁发送单向事务的线程等待完成通知时，不会把无关的进程事务带回调用栈。指向祖先线程的同步回调仍属线程工作。`devices.c` 的 `binder_thread_order` 检查同批的两个完成通知、下一次读取前的可读性和按节点串行的单向事务。

macOS 原生 HV 的阻塞 FUSE 读现在停放 guest 线程，不会长期占住有限的宿主 vCPU worker。跨进程 channel 事件会通知目标 worker 的调度器重新检查被停放的字等待。ReDroid 启动时曾观测到 64 个 Binder 事务槽全部占用，其中多数是接收方尚未释放的回复缓冲区，因此扩大了实例事务池；这不改变回复缓冲区的释放时机。

ARM64 Linux 和 Apple Silicon macOS 的设备测试已通过。ARM64 Linux 使用 ReDroid 10 的原装 Bionic、`servicemanager` 和 `service list` 成功完成一次跨进程查询。验证镜像的 OCI manifest 是 `sha256:f41e76f39b5e6343a1608a1c76b117e2f3469f60db068bf8db9b5b6c808724cc`。

原始镜像在 ARM64 Linux 的 VMIA 中已完成属性区初始化并创建 `/dev/socket/property_service`。macOS 原生 HV 用 4 KiB guest 页，通过了单页权限、固定地址替换、共享映射、多个并行子进程及 exec 地址随机化测试。Apple Silicon 上的 ReDroid 10 ARM64 使用 `zygote64`、软件图形栈及兼容的初始 API 级别配置，在原生 HV 中启动到客体 `getprop sys.boot_completed` 返回 `1`；脚本复读第二次仍为 `1`。可用 `sh tests/android/run_redroid_hv.sh BUILD_DIR/vmia REDROID_ROOTFS` 重现，脚本在 APFS 克隆副本中调整启动属性，并把每次客体 `getprop` 结果写到输出的临时目录。原镜像的 32 位 `app_process32` 在 AArch64 worker 上报 `ENOEXEC`，因此这次验证只启用了 64 位 zygote。当前验证不覆盖 32 位 Android 应用。

较早版本的图形检查中，实际 `screencap` 得到 720×1280 纯黑图像，用户 0 为 `RUNNING_LOCKED`。ReDroid 10 的 OMX HAL 和 `mediaserver` 都是 32 位 ARM 可执行文件，当前 Apple Silicon HV 的 64 位 guest 路径无法执行。SystemUI 等待 `media.player` 并触发 ANR。启动脚本仅在克隆的 `/system/lib64/android.hardware.media.omx@1.0.so` 中把 `IOmxStore::getService` 的重试参数改为 false，令已有的缺失服务处理返回，避免该等待永久阻塞；这不提供 OMX 或 `media.player`。脚本也在克隆的 vold 中恢复 SIGCHLD 的正常处理，以便 FUSE helper 可以被回收。两处补丁都检查原始指令字节，不能匹配时立即失败；原镜像保持不变。

## x86-64 ReDroid 在 Linux shadow 上

ReDroid 10 的 amd64 镜像层（`sha256:e58234ab5af56e8e8e67cb69874b3fde74facaf307993e30adbb1a318900ca06`）由
`tests/android/unpack_layer.py` 解包，保留符号链接，属主写在 `user.vmia.owner`。在 Linux x86-64 宿主的 shadow 引擎上，
init 起完属性服务、servicemanager、surfaceflinger 和 zygote64；zygote 预加载完类、资源和共享库后 fork 出
system_server。一路修的都是 Linux 人格本身，每项先有原生通过、旧 vmia 失败的客体测试：

- `mmap` 的地址提示只要在窗口内且空闲就照用，arena 以下也一样（ART 的 boot.art 固定地址；`smoke.c` 的 `mmap-low-hint`）。
- `vm.mmap_rnd_bits`、`vm.mmap_rnd_compat_bits`、`kernel.randomize_va_space` 在每个宿主都有，范围按客体架构（init 设熵）。
- 不带 `CLONE_FILES` 的线程用自己的描述符表做 mmap、fork 和 exec（crash_dump；`clone_thread_files.c`）。
- 带 `67` 前缀的 FS/GS 操作数先把偏移截成 32 位，再加完整的段基址（ART 的 `Thread::InitCpu`，`mov r14, gs:[eax]`；`escape.c` 的 `arch_gs`）。
- 线程解除自己栈的映射后再 `exit`（bionic 的 `__exit_with_stack_teardown`）：引擎回到客体时在红区以下暂存跳转目标，
  缺页时由 `finish_restore` 用状态里的寄存器替它完成返回，不再依赖识别某个 libc 的指令（`stack_teardown.c`）。
- nice 值属于线程：`setpriority(PRIO_PROCESS, tid)` 只改那个线程，新线程继承创建者的值，PRIO_PGRP 和 PRIO_USER
  覆盖所有匹配的线程（system_server 的 `HandlerThread` 设自己线程的优先级失败即退出；`thread_priority.c`）。
- 没有 `CAP_SYS_NICE` 的线程可在 `RLIMIT_NICE` 之内调低 nice（`20 - nice` 不超过软限制；init 给所有进程设 40）：
  应用的 `QueuedWork` 线程取 `THREAD_PRIORITY_FOREGROUND`（-2），失败即抛 SecurityException 退出（`thread_priority.c`，以客体 root 运行）。
- 自有描述符表的线程 fork 时（debuggerd 的伪线程先关闭自己表里的全部描述符，再 fork 出 crash_dump），子进程的
  `after_fork` 覆盖父进程 `fork_prepare` 过的全部描述，即线程表的和进程表的；在子进程有了自己的 pid 之后、
  线程表成为进程表之前进行。此前只有线程表的描述收到通知，进程表里的 Binder 描述在子进程里被当作父进程的关闭，
  结束了 audioserver 的 Binder 端点，servicemanager 随即报告 `media.audio_policy` 死亡，system_server 的
  Watchdog 等它不到而杀死自己（`devices.c` 的 `binder_death_order` 第二遍）。
- `/dev/kmsg`（下节）：init 和 logd 的内核日志。

`sh tests/android/run_redroid_shadow.sh BUILD_DIR/vmia REDROID_ROOTFS` 重现：它复制解包的根，把 init 的 ramdisk
打成 pack（`/system`、`/vendor` 仍是 immutable 的宿主目录），只启用 64 位 zygote，不改任何二进制，然后等
`getprop sys.boot_completed`。在本机（x86-64 Linux 容器）上它于启动后约 107 秒返回 `1`，20 秒后复读仍为 `1`；
另一次手动运行时 `dumpsys activity processes` 有 34 个进程记录，`service list` 有 149 个服务，当前用户为 0。
脚本要下载的镜像不在 CI 里，它和 `run_redroid_hv.sh` 一样手动运行。32 位 x86 的 zygote 与应用没有运行过。

macOS x86_64 和 WebAssembly 上这些修复只编译过，未运行 ReDroid。Windows 见下节。

## x86-64 ReDroid 在 Windows worker 上（wine）

`sh tests/android/run_redroid_windows.sh BUILD_DIR/vmia-engine-test.exe REDROID_ROOTFS` 在 Linux 宿主上用 wine
运行 Windows x64 worker（`build_windows.sh --engine-test`：wine 没有 AppContainer）。wine 没有 NTFS 扩展属性，
Windows 宿主目录记不下客体文件的属主（`VMIA.OWNER`），所以整个根打成一个 rootfs 包（`pack_rootfs.py`，属主、
模式和链接在记录里），以 `--root PACK:rw` 运行，改动在内存的 tmpfs 上层。`/system` 因此不再是单独的
immutable 挂载，而是 overlay 根的一部分；脚本对 vendor 属性的改动与 Linux 的相同。
`launch_tmpfs_init.c --kmsg FILE` 从第一条记录起把 `/dev/kmsg` 抄到 `/boot-probe`，实例因 init 请求重启而
提前结束时 init 的日志也还在。Linux worker 以同一个包启动（同样的命令行）在本机约 20 秒到
`sys.boot_completed=1`，所以下面各项是 Windows worker 自己的问题，修在它们该在的层：

- **fork 子进程收不下描述符**（每个 `fork` 的子进程报 "cannot adopt the file descriptors"）：挂载键与交接里的挂载命名空间，
  见"init 使用的文件系统"。
- **apexd 不能 bind `/system/apex/NAME`**（`EOPNOTSUPP`，于是没有 `/apex/com.android.runtime`，`linker64` 找不到，
  几乎所有服务 exec 失败）：上一节的 overlay bind。Linux worker 用同一个包时也失败，是包根的问题而非 Windows 的。
- **Binder 的 mmap 是 `EBADF`**（`ProcessState` 打不开驱动，init 在 `InitBinder` 中 abort，重启到 bootloader）：
  Binder 的缓冲区是 `host_memory_create` 的内存对象，在 Windows 上是 section，而 `MmSource` 没有说它是内存对象，
  Windows 的映射把它当宿主文件的句柄（`GetFileSizeEx` 失败）。`MmSource.memory_object` 说明这一点，Windows
  像映射 tmpfs 文件的 section 那样映射它；POSIX 宿主上那是 memfd，本来就能当文件映射。`devices.c --binder`
  在 wine 下全部通过（检查 S）；`devices.c` 的 ashmem 部分在 wine 下 purge 检查失败，见 90-known-defects.md。
- **zygote64 映射 boot.art 是 `EACCES`**（`mmap(0x70dfa000, 2650112, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_FIXED, fd, 0)`，
  ART 退回无镜像运行）：Windows 对宿主文件和内存对象（tmpfs 文件）的私有映射是 section 的写时复制视图，视图只能
  从 64 KiB 粒度开始，且它占的粒度里不能有别的客体内存；ART 先保留一段地址，再在不对齐的地址上 `MAP_FIXED`。
  放不下视图时，私有映射现在是文件当时内容的拷贝（`map_private_copy`），与没有宿主句柄的文件（包里的文件）
  一样：之后对文件的写不改变它（Linux 下尚未写过的页会看到）。`smoke` 的 `mmap-private-fixed-file`、
  `mmap-private-fixed-tmp`：原生、Linux worker 通过，旧 Windows worker `EACCES`，现在通过（检查 S）。

- **实例一两分钟后卡死**（`vmia exec` 不再返回，许多线程在 `kernel_ptable_lock_word` 上空转）：Windows 的
  worker 从不设 `KernelProcessTable.lock_host`，共享锁的持有者记成客体 pid，加入实例时（还没有 pid）记成
  裸的 `HOST_LOCK_BIT`；init 以 SIGKILL 杀掉的进程若正持有 tmpfs 的锁，`holder_gone` 认不出它已死，锁就
  永远不放。现在每个 worker（和 broker）在打开进程表后、取第一把共享锁之前把 `lock_host` 设成自己的
  Windows 进程 id（`host/win32/children.c`），同 Linux 与 macOS；核心的接管逻辑与它的单元测试
  （`tests/core/test_process_table.c`）不变。
- **logd 不再应答**（`logcat -d`、`logcat -g` 挂住）：logd.writer 读客户端的 `/proc/PID/cmdline`，是对另一个
  进程的远程调用；答复已写入表（`KERNEL_REMOTE_ANSWERED`），等待的线程却没有醒。两个原因，都修了：
  (1) Windows 的等待（`wait_children`）每个进程一个手动复位事件，每个等待的线程先 `ResetEvent` 再看计数，
  同一进程的第二个等待者的复位会吞掉给第一个的唤醒。现在进程的命名事件是自动复位的，只有一个观察线程
  等它，再把这个进程里每个正在等的线程自己的事件置位（`children.c`，`children.h`）。(2) 表的改动在释放锁
  之后才发通知（`deliver`），worker 若在两者之间结束（答复后进程正好退出），通知就丢了。现在释放锁与发通知
  是本宿主进程的同一个临界区（`unlock_and_deliver`），`kernel_ptable_exit_begin` 会等它；Windows 的
  `exit_process` 和信号的默认动作（`signals.c`）结束 worker 前都调用它，同 Linux worker。从外面结束的进程
  （`TerminateProcess`：`vmia stop`、崩溃）仍可能在改了计数后、通知前死去：计数是真相，事件只是提示，等待
  每秒再看一次（`RELOOK_MS`），这样的丢失只是延迟。测试 `smoke remote-waiters`（L 原生与 Linux worker，
  S 在 wine 下）：四个线程同时读来来去去的进程的 `/proc/PID/cmdline` 并等自己的子进程；这个竞争窗口很窄，
  旧 worker 上它通常也通过，ReDroid 的 logd 是可靠的复现。
- **surfaceflinger 以状态 0 退出**（它的 `onrestart` 再杀 zygote，于是 zygote 一直重启）：bionic 的分离线程
  结束时 `__exit_with_stack_teardown` 先 `munmap` 自己的栈，再只用寄存器 `exit(0)`。Windows 上线程的下一个
  系统调用是一个异常，Windows 把它交付在线程的栈上；栈没了，整个进程以 0 结束，不经过 worker 的任何退出
  路径。原先只认 musl `__unmapself` 的那几个字节（`call_exits_thread`）。现在不认指令：`munmap` 的范围含调用
  线程的栈（栈指针以下）时推迟到线程结束（`guest.c`，`mem_unmap`，`exit_guest_thread`），对客体报告成功；
  在那之前这些页仍映射着，Linux 在那里会出错。测试 `smoke stack-teardown`（L 原生与 Linux worker，S）：
  原生和 Linux worker 通过，旧 Windows worker 整个进程以 0 结束、没有输出，现在通过。
- **system_server 绑 `/storage` 是 `EBUSY`**（`MountEmulatedStorage` 的 `mount(/mnt/runtime/default, /storage,
  MS_BIND|MS_REC|MS_SLAVE)`，JNI FatalError，zygote 随之退出）：zygote 在 fork 前 `unshare(CLONE_NEWNS)`，
  这使线程有了自己的文件上下文（`KernelTask.private_files`）；Windows 的 fork 从进程的文件（`task->process->files`）
  写交接，子进程于是回到 init 的命名空间，system_server 的 bind 进了 init 的命名空间，下一个就 `EBUSY`。
  Linux 给子进程的是 fork 线程的文件：现在从 `kernel_task_files(task)` 写（`host/win32/guest.c` 的
  `spawn_child`），和 Linux worker 的 fork 一样。同时，交接后加入命名空间的新 worker 在进程表的记录里重新发布
  它的命名空间（`exec_record.c` 的 `get_mounts`）：它取 pid 时发布的是加入前的那个，`/proc/PID/ns/mnt` 和
  `kernel_mount_space_process_gone` 读的是记录；这一点在 Linux worker 上也错（vfork+exec 的子进程的
  `ns/mnt` 不是父进程的）。测试 `smoke mount-fork` 加了三项：fork 子进程按名字打开父进程挂的文件、
  `ns/mnt` 与父进程相同、它挂的 tmpfs 父进程看得见（`ok mount-fork-shared`），exec 后的子进程 `ns/mnt` 与父进程
  相同。原生通过；旧 Windows worker fork 子进程状态 0x600、`mount-fork-shared` 失败；旧 Linux worker exec 子进程
  状态 0x400；现在都通过（L、S）。
- **system_server 在第一个闹钟处以 NullPointerException 结束**（`AlarmManagerService$AlarmHandler`）：
  `AlarmManagerService` 的 native 初始化用 `TFD_TIMER_CANCEL_ON_SET` 的 timerfd 监视墙上时钟的改动，得到
  `EOPNOTSUPP` 后退回到"没有闹钟驱动"的处理器路径，那条路径对监听者闹钟调用 `operation.send()`。Windows 上
  `CANCEL_ON_SET` 靠 broker 的隐藏窗口收 `WM_TIMECHANGE`（`host/win32/broker.c`）；wine 没有 X 显示（脚本以
  `env -i` 启动它）时没有显示驱动，建不了窗口（`nodrv_CreateWindow`），broker 就不声称监视实时钟。这是 wine 的
  运行环境，不是 Windows 的：脚本把它的 wine 前缀的图形驱动设为 wine 的 null 驱动
  （`HKCU\Software\Wine\Drivers`，`Graphics=null`），窗口就建得出来。产品代码不变。
- **zygote 的子进程各占它的整个堆**（system_server 常驻 3.7 GiB，被宿主内存上限的 OOM killer 以 `SIGKILL` 杀掉，
  zygote 重启）：Windows 的 fork 逐字节拷贝可读的私有区域，见 04-kernel.md"`fork` 的私有内存只拷贝不全为零的页"。

现在的进度（wine 9.0，本机 4 个 vCPU）：init 两个阶段、ueventd、apexd、logd、servicemanager、hwservicemanager、
vndservicemanager、keystore、vold、netd 等起来，`vmia exec` 能运行 `getprop` 和 toybox；`zygote_secondary`
（`app_process32`）以 127 退出：Windows worker 不运行 IA-32 程序（57-ia32.md 第 7 节），而它的 `onrestart`
重启 64 位 zygote，于是 zygote、surfaceflinger、audioserver 等一直重启，没有 system_server，没有
`sys.boot_completed`。其余 32 位服务（OMX、cas、drm、mediadrm、cameraserver、mediaserver）同样以 127 退出。
以上修过之后，logd 应答，`logcat -d` 可用，surfaceflinger 一直运行。脚本因此像 `run_redroid_hv.sh` 一样只给
64 位 zygote（`ro.zygote=zygote64`，去掉 32 位 ABI，`init.zygote64.rc` 是 `init.zygote64_32.rc` 去掉
`zygote_secondary`）。zygote64 预加载完成，fork 出 system_server，system_server 启动各服务和 SystemUI、
Settings、Phone 等应用，init 开机约 130 秒后 `sys.boot_completed=1`（wine 9.0，本机 4 个 vCPU，与另一个
ReDroid 共用）；`vmia exec redroid /system/bin/sh` 可用（`id`、`getprop`、`service list` 155 个服务、
`dumpsys window displays` 720x1280）。dex2oat 是 32 位程序（`Exec format error`），所以应用不做提前编译，
用解释器和 JIT 运行；其余 32 位服务仍以 127 退出。rootfs 包没有文件 capabilities（`security.capability` 只在宿主目录的
属主记录 `user.vmia.owner` 和 tmpfs 里，15-credentials.md 第 28 节），所以 surfaceflinger 在包根上没有 `CAP_SYS_NICE`。只在 wine 下运行过，
真正的 Windows 没有运行过。

## 屏幕与触摸屏

目标：ReDroid 的画面显示在 VMIA 的显示层上，用宿主的指针当触屏操作，不经 adb。Android 怎么拿到画面和输入，
按镜像里已有的东西和 Linux 的接口决定，不写 Android 专用的代码。

**选哪个 Linux 接口。** ReDroid 的镜像里，`hwcomposer.redroid.so` 只在 `use_redroid_stream` 时把帧推到
`/ipc/hwcomposer.sock`，不是显示；`gralloc.redroid.so` 是 AOSP 的 gralloc，带 fbdev 支持（依次试 `/dev/graphics/fb%u`、
`/dev/fb%u`）；composer@2.1 的 passthrough 实现找不到 hwcomposer 模块时退回 gralloc 的 framebuffer
（`HWC2OnFbAdapter`，日志 `ComposerHal: falling back to gralloc module`）。镜像里没有任何 DRM/KMS 的 hwcomposer
或 drm_hwcomposer，`/dev/dri/card0` 没有用户。所以给实例一个 Linux framebuffer：`/dev/fb0`，像 efifb、simplefb
那样的固件帧缓冲——一个模式、32 位、不能翻页。输入是 Linux evdev 的多点触屏：`/dev/input/event0`，
多点协议 B（`ABS_MT_SLOT`、`ABS_MT_TRACKING_ID`、`ABS_MT_POSITION_X/Y`），`INPUT_PROP_DIRECT`，再加
单点模拟（`BTN_TOUCH`、`ABS_X/Y`）。Android 的 EventHub 只凭内核答的位图和属性把它归为触屏
（`classes=0x14`，`sources=0x1002`），不需要 idc 文件。

**语义在 core（`core/instance/screen.h`）。** 屏幕属于实例（`KernelInstanceShared.screen`，所有进程共享）：
宽高、行长、像素所在的匿名 tmpfs 节点（`kernel_tmpfs_segment_create`，跨进程映射同一份内存）、事件环
（1024 个 `input_event`，每个打开的描述各有读游标）和一个唤醒点。

- fbdev（`core/fs/fbdev.c`，29:0）：`FBIOGET_VSCREENINFO`、`FBIOPUT_VSCREENINFO`（同 efifb：不改，答当前值，所以
  gralloc 看到 `yres_virtual == yres`，不翻页，`fb_post` 拷贝）、`FBIOGET_FSCREENINFO`（ia32 调用者拿 32 位布局）、
  `FBIOPAN_DISPLAY` 返回 EINVAL，其余 ENOTTY；`read`、`write`、`pread`、`pwrite`、`lseek`、`mmap`（超出
  `smem_len` 是 EINVAL）。像素是 R,G,B,X（`red.offset` 0、`blue.offset` 16）：SurfaceFlinger 往 gralloc 的
  framebuffer 里按 RGBA_8888 合成，不看 fb 的偏移；Linux 的 fbdev 答的就是驱动的格式，这里的"驱动"选了这个格式。
- evdev（`core/fs/evdev.c`，13:64）：`EVIOCGVERSION`、`EVIOCGID`、`EVIOCGNAME`（"VMIA touchscreen"）、`EVIOCGPHYS`/
  `EVIOCGUNIQ`（ENOENT，同没有的驱动）、`EVIOCGPROP`、`EVIOCGBIT`、`EVIOCGKEY`、`EVIOCGABS`、`EVIOCGMTSLOTS`、
  `EVIOCGRAB`（独占：别的读者收不到）、`EVIOCREVOKE`、`EVIOCSCLOCKID`（每个描述自己的时钟）、`EVIOCGREP` ENOSYS；
  读少于一个事件 EINVAL，空时 EAGAIN 或阻塞，读者落后整个环时先给 `SYN_DROPPED`；写入的事件和宿主的一样
  进事件环（同 Linux 的 `evdev_write`）。事件先过输入核心的过滤（`input_handle_event`：值没变的 ABS/KEY 不发，
  `SYN_REPORT` 只在这一帧有变化时发）。
- 宿主只交原语：`kernel_touch_report(instance, points, count)`，一帧里每个槽的点（`points[i]` 是槽 i，`down` 说有没有
  手指；跟踪号递增）。手指从按下到抬起留在它按下时的槽里，别的手指来去不动它（同触屏驱动的 `input_mt_assign_slots`），
  所以第一根抬起、第二根还按着时，第二根的槽和跟踪号不变。单点模拟（`BTN_TOUCH`、`ABS_X/Y`）跟最早按下的手指
  （跟踪号最小，按其范围取模），同 `input_mt_report_pointer_emulation`。

**设备节点。** devfs 生成 `fb0`、`input/`、`input/event0`（0666，同 `dri/renderD128`），在第一个进程之前就有：VMIA
的 inotify 还是桩，`ueventd`/EventHub 靠启动时扫描找到它。init 的 `rm -rf /dev/input` 失败无害，随后 `mkdir`
得 EEXIST。

**ReDroid 怎么用。** `tests/android/run_redroid_shadow.sh` 在 `VMIA_ANDROID_SCREEN=WxH` 时加
`--gui=[headless,]screen=WxH,wayland=off`，以 `androidboot.hardware=vmia` 启动（没有 `hwcomposer.vmia`，composer 退回
fb；`ro.hardware.gatekeeper=redroid` 保住 gatekeeper），不改任何二进制。

**检查。** `tests/android/screen.c`（L）：原生没有 `/dev/fb0` 时跳过（77；有 fb 的机器不跑，免得画到真屏幕上）；
vmia 下检查 ioctl、mmap 边界、画左红右蓝、`pread` 读回，evdev 的 ioctl、点击的两帧（位置、结束时跟踪号 -1、
`CLOCK_MONOTONIC` 时间戳）、多个读者、独占、写入注入和过滤。`fingers` 模式（检查 H，浏览器页面的两个触点）：两根手指
各占一个槽、跟踪号不同，第一根抬起时第二根留在原槽、原跟踪号，单点模拟跟着最早的手指。无头显示把帧写成 PNG（`--debug gui-dump-png`），
`tests/android/screen_png.py` 读回颜色；`--debug gui-tap=X,Y` 在第一帧出来后点一下，走的是宿主指针的同一条路。

**实测（x86-64 Linux 容器，手动）。** 无头显示和 Xvfb 上的 X11 窗口各启动一次 ReDroid：launcher 和 systemui 画对；
在 X11 窗口上用 XTest 点 Gallery 图标打开 Gallery（`Displayed com.android.gallery3d/.app.GalleryActivity`），点导航栏
Home 回桌面，上滑打开应用抽屉，再点 Settings 打开设置。

**尚未做的。** 快照：屏幕的文件打开时快照拒绝（像素和事件环不保存）。fork 后子进程与父进程共享描述的读游标
（Linux 的游标属于 `evdev_client`，即打开的文件描述，这一点相同），但游标存在打开描述的进程本地对象里，跨进程
的共享描述各读各的。没有 sysfs（`/sys/class/input`、`/sys/class/graphics`）和 uevent；没有按键（返回、音量），
没有鼠标滚轮；只有一块屏幕，大小在启动时定，不能旋转。屏幕在每个宿主的显示上都有（`40-display.md` 第 8 节）：
Linux 的 X11 和无头显示、浏览器页面（检查 H 跑过）、Windows（wine 下的情况见那一节）、macOS（只编译过）。

## I/O 优先级

libcutils 的 `set_sched_policy` 和 ActivityManager 用 `ioprio_set`、`ioprio_get`（原来是 ENOSYS）。语义照
Linux 的 `block/ioprio.c`，放在进程表里（`kernel_ptable_ioprio_get/set`，`KernelPidRecord.ioprio`）：优先级属于
线程（Linux 的 io_context），新线程和 fork 的子进程取创建它的线程的值（`copy_io`）；`IOPRIO_WHO_PROCESS`
按 tid 读写一个线程，读出的是设的原值（从未设过为 0，即 NONE 类），`IOPRIO_WHO_PGRP`、`IOPRIO_WHO_USER`
读各线程生效的值（NONE 生效为 best-effort、级别 `(nice + 20) / 5`；实例没有实时调度策略）中最好的一个；
值的检查同 `ioprio_check_cap`（RT 类要 `CAP_SYS_NICE` 或 `CAP_SYS_ADMIN`，NONE 类带级别、类 4–7 是
EINVAL），改别人的线程要求它的实际 uid 等于调用者的实际或有效 uid，或有 `CAP_SYS_NICE`。I/O 本身不按它
调度（宿主的 I/O 不分优先级），快照不保存它（nice 也不保存）。测试：`tests/android/ioprio.c`（L：原生一遍，
vmia 下 root 和普通用户各一遍）。

## reboot(2)

Android 的 init 关机、重启用 `reboot(2)`（x86-64 169、AArch64 142，原来是 ENOSYS；`RESTART2` 带
"bootloader"、"recovery" 之类的原因）。语义照 Linux 的 `sys_reboot` 与 `reboot_pid_ns`（`core/task/sys_process.c` 的
`kernel_reboot`），实例自己的 PID 命名空间当作机器：

- 先查 `CAP_SYS_BOOT`（EPERM），再查两个 magic（`0xfee1dead`，四个日期之一，否则 EINVAL）。
- `RESTART`、`RESTART2`、`HALT`、`POWER_OFF` 结束调用者所在的 PID 命名空间：记下它的 init 将以哪个信号结束
  （重启为 SIGHUP，停机与关机为 SIGINT；`KernelPidNamespace.reboot`，实例自己的命名空间在
  `KernelPidTable.reboot`），以 SIGKILL 杀掉 init（不受 init 的信号保护，同 `send_sig(SIGKILL, child_reaper, 1)`），
  调用的线程随即结束（`do_exit(0)`）。init 结束时，不管实际是被什么杀的，它的等待状态都是那个信号
  （`end_process`，同 `zap_pid_ns_processes`），所以嵌套命名空间的父进程看到 init "被 SIGHUP/SIGINT 杀死"。
- 实例自己的命名空间：pid 1 被杀即实例结束，和 `vmia stop` 走同一条路（broker 收到 pid 1 的结束，结束其余成员，
  再以 pid 1 的状态结束自己）；`kernel_broker_gone` 把这个状态换成重启或关机的信号，所以 `vmia run` 关机时以
  130（SIGINT）、重启时以 129（SIGHUP）返回，与 Docker 等容器对容器内 `reboot` 的报告一致。实例不会自己重新
  启动：重启只是以 129 结束，由调用者决定是否再起。结束前在实例的内核日志里写一行 Linux 的
  "reboot: Restarting system with command '…'" / "reboot: System halted" / "reboot: Power down"；`RESTART2` 的
  原因字符串读不到时 EFAULT（读出 255 字节为止）。
- `CAD_ON`、`CAD_OFF` 在实例的命名空间里返回 0（没有 Ctrl-Alt-Del 能到达实例，所以不起作用），嵌套命名空间里
  EINVAL；`KEXEC`（从不加载内核镜像）和未知命令 EINVAL；`SW_SUSPEND` 在实例的命名空间里 ENOSYS（没有休眠），
  嵌套命名空间里 EINVAL。
- 没有进程表的实例（单个进程）没有命名空间可结束，返回 ENOSYS。

实例结束时的状态替换只在 Linux 的 broker（`host/linux/broker.c`）接上了；Windows 的启动器和 macOS 的 supervisor
不经 `kernel_broker_gone`，那里实例仍以 pid 1 被 SIGKILL 的状态（137）结束，只编译过。检查在
`tests/android/reboot.c`（L）：原生和 vmia 下各在自己的 PID 命名空间（`clone(CLONE_NEWPID)`）里试错误、关机、
停机、重启、`RESTART2`、非 init 进程的重启；参数 `instance-poweroff`、`instance-restart` 只在测试是 pid 1 时
运行，结束整个实例，期望 130 和 129（只在 vmia 下跑）。`unshare(CLONE_NEWPID)` 在 vmia 里还不支持（只有 clone
的），与 reboot 无关，未改。会话前面记下的"guest 递归 abort 时 worker 崩溃"这次没有复现，也没有调查。

## RTC 与系统时钟

AlarmManagerService 启动时为四种闹钟各建一个闹钟时钟的 timerfd，再在 `/sys/class/rtc` 找 `hctosys` 为 1 的
RTC；设时间时（`SystemClock.setCurrentTimeMillis`）先 `settimeofday` 再写 RTC，启动时还用
`settimeofday(NULL, tz)` 设内核时区。原来实例没有 RTC、没有 `settimeofday`（日志里的 "failed to open
/sys/class/rtc" 与 "Unable to set kernel timezone"）。现在它们按 Linux 的语义在 core 里：实例的墙上时钟、
时区和 RTC 见 [11-snapshot.md](11-snapshot.md) 的"实例的墙上时钟"，RTC 设备是 `core/fs/rtc.c`（`/dev/rtc0`
是 254:0，权限 0644；`RTC_RD_TIME`、`RTC_SET_TIME`，后者无 `CAP_SYS_TIME` 时 `EACCES`，日期按
`rtc_valid_tm` 检查），sysfs 里是 `devices/platform/vmia_rtc/rtc/rtc0`，由 `class/rtc/rtc0` 和
`dev/char/254:0` 链到。POSIX 定时器的 id 是 `timer_t`（int），寄存器的高 32 位不算（原来 vmia 按 64 位
查找，`timer_delete` 等对高位不为零的参数返回 `EINVAL`）。

## 进程名：/proc/PID/cmdline 与 environ

zygote 给每个应用改名的办法是把自己的 argv 区清零，再把包名写在 argv[0] 处；ps、pidof、`am` 和
ActivityManager 都靠 `/proc/PID/cmdline` 认进程。以前别的进程看到的是 exec 时发布的副本
（`KernelPidProgram`），每个应用都叫 `app_process64`。

现在按 Linux 的 `get_mm_cmdline` 从进程的内存现读：exec 把参数和环境字符串的位置记在地址空间里
（`GuestMemory.arg_start/arg_end/env_start/env_end`，fork 复制，exec 重设），别的进程通过 relay 问到这四个
地址（`KERNEL_REMOTE_MM_AREAS`），再用 `kernel_remote_read` 读字节。参数区最后一个字节不再是 NUL 时
（setproctitle），读到的是写进去的内容，可以延伸进环境区，到一页之内的第一个 NUL 为止。`environ` 读
`[env_start, env_end)`，别的进程要有 ptrace 的 READ_FSCREDS 权限（以前一律 EACCES）。`/proc/PID/stat`
的第 48–51 项是自己地址空间的这四个地址（别的进程的仍为 0）。问不到地址时（快照恢复的内存没有它们，
对方答不了）退回发布的副本。

`tests/linux/cmdline.c`（L 的 `cmdline`，与原生逐行比对）：自己的、改名后的子进程的、setproctitle 式
覆盖的 cmdline，子进程改过的 environ，stat 的三个地址。ReDroid 上 ps 列出的是包名，`pidof
com.android.settings` 找得到。

## /proc/PID/status 与别的进程的 maps

ActivityManager、`ps`、`dumpsys` 和 libprocessgroup 读 `/proc/PID/status`（信号行、`Umask`、`TracerPid`、
`VmSize`）和别的进程的 `/proc/PID/maps`。以前 status 没有信号行，字段顺序也不对；别的进程的 maps、statm
一律 EACCES，root 也一样。

- **status** 照 Linux 的 `proc_pid_status`，字段和顺序同原生：`Name`、`Umask`、`State` … `Groups`、`NStgid` …
  `NSsid`、`Kthread`、`VmSize`、`VmLck`、`VmRSS`、`Threads`、`SigQ`、`SigPnd`、`ShdPnd`、`SigBlk`、`SigIgn`、
  `SigCgt`、`Cap*`、`NoNewPrivs`、`Seccomp`、`Seccomp_filters`、`Cpus_allowed(_list)`、`Mems_allowed(_list)`。
  进程表里有的（身份、状态、凭据、线程数）照旧从表里取；只有进程自己知道的（线程的挂起信号与屏蔽字、
  进程的共享挂起信号、忽略与捕获的处置、umask、地址空间大小与 mlock 的部分、seccomp 模式与过滤器数）
  由 `kernel_remote_task_status`（`core/task/remote.h`）取：自己进程的就地读（别的线程要先拿 SIGNAL 类锁，
  它排在打开文件的调用所持的锁之后），别的进程的由它的 relay 答（`KERNEL_REMOTE_STATUS`）。
  `SigPnd` 是 `/proc/ID` 所指线程自己的，`ShdPnd` 是进程的；忽略与捕获照 `collect_sigign_sigcatch`。
  `SigQ` 的第二个数是目标进程的 `RLIMIT_SIGPENDING` 软限制（vmia 默认无限，与它的 `getrlimit` 一致）；
  第一个数 Linux 按用户计（该用户所有进程排队的信号），这里只计目标进程（线程与进程两个队列，每个排队的
  实时信号各算一个）。`TracerPid` 是进程表的 ptrace 记录（`kernel_ptable_tracer`）。`Cpus_allowed` 是
  `sched_getaffinity` 给的在线 CPU，内存节点只有一个。
- **stat** 的第 31–34 项（`signal`、`blocked`、`sigignore`、`sigcatch`，前 31 个信号）和 `vsize`：只填自己进程的。
  别的进程的仍为 0：relay 往返一次约 70 µs（4 核机器上测：别的进程的 stat 由 6 µs 变成 71 µs），而 stat 是
  CPU 统计每隔几秒逐个进程读的文件。
- **maps**（以及 `task/TID/maps`）：别的进程的照 `proc_maps_open` 在打开时检查 ptrace 的 READ_FSCREDS
  （`kernel_ptrace_may_access`，与 environ 相同），不允许是 EACCES；允许时由 relay 按地址顺序把映射编成记录
  （`KernelMapRecord`，`KERNEL_REMOTE_MAPS`），每次一个传输块，从上次最后一条的起始地址之后接着要，最后一块
  带 `KERNEL_MAP_END`。文件名照它的描述符的名字（`kernel_files_describe_file`），和进程自己读到的逐字相同。
  僵尸进程的 maps 为空。`stat` 一个别的进程的 maps 不生成内容（大小 0，模式 0444，同 Linux）。
- **statm**：别的进程的第一项（大小）同 status 的 `VmSize`。
- 修了一个相连的错：实例的第一个进程（以及 `vmia exec` 起的进程）以前不可 dump——它的凭据从记录里的空凭据
  "变成"起始凭据，被 `kernel_ptable_set_cred` 当作身份改变清了 dumpable；fork 出的子进程继承了它，于是
  `--user 1000` 下同一用户的进程互相读不了 environ、maps。现在起始凭据由 `kernel_cred_establish`（`kernel_ptable_establish_cred`）
  原样放进记录，不算身份改变，dumpable 照 exec 的规则（与 main 的同一修复合并时采用了它的实现）。

尚未做：`VmPeak`、`VmHWM`、`RssAnon`、`VmData`、`VmStk`、`VmExe`、`VmLib`、`VmPTE` 等内存细分，
`voluntary_ctxt_switches`、`Speculation_*` 行（宿主没有交给 core 的数据，就不写）；`smaps`、`smaps_rollup`、
`pagemap`、`numa_maps` 不存在（每个区间的驻留页要宿主给）；别的进程的 `limits`、`auxv`、`cwd`、`fdinfo` 仍是
EACCES；僵尸进程的信号行为 0（它的处置随宿主进程没了，Linux 的僵尸还留着）。pid 都按根命名空间显示，
与 `PPid` 一致。

检查在 `tests/linux/proc_status.c`（L 的 `proc-status`：原生一遍，vmia 下以 root 和 `--user 1000` 各一遍）：
自己、另一个线程（`task/TID/status`、`/proc/TID/status`）、子进程的信号行和 umask，子进程的 maps 与它自己读到
的逐字相同（1000 个映射，超过一个传输块），statm 与 `VmSize`，被跟踪进程的 `TracerPid`，换了用户的进程读
maps 得 EACCES，stat 的四个信号项，以及第一个进程可 dump。原生通过；旧 vmia 失败 30 项（以 root）。

## /dev/kmsg

实例有一个内核日志环（`core/fs/kmsg.c`，放在实例共享内存里，`HOST_KMSG_BYTES`，默认 128 KiB），所有宿主共用。
语义对照 Linux 的 `printk/printk.c` 与 `devkmsg_*`：

- 一次 write 是一条记录，最多 1024 字节；`<N>` 前缀给出级别（`N & 7`）和设施（`N >> 3`，0 时为 `LOG_USER`），
  无前缀时级别 4；去掉一个结尾换行。没有换行的记录尚未结束，读者等到下一条记录到来才看到它。
- 读出格式 `pri,seq,usec,-;text\n`，小于 0x20、大于等于 127 的字节与 `\\` 写成 `\xNN`。缓冲区不够时 `EINVAL`，
  读位置仍越过这条记录。读者落后到记录被覆盖时返回一次 `EPIPE` 并跳到最旧的记录；此时 `poll` 报 `POLLERR`，
  以及调用方请求了的 `POLLPRI`。
- 读位置是打开文件的（fork 共享），`lseek` 只接受偏移 0 的 `SEEK_SET`、`SEEK_DATA`、`SEEK_END`，其余 `ESPIPE`。
  阻塞读在实例的唤醒点上等新记录，可由其他宿主进程的写入唤醒。

尚未做：每个打开文件的限速（原生 `printk.devkmsg=ratelimit`）、控制台输出。检查在 `tests/linux/kmsg.c`
（L：原生一遍、`--user 0` 的 vmia 一遍；覆盖部分只在参数 `overtake` 下跑，以免刷满宿主日志）。

## syslog(2) 与 /proc/kmsg

logd 读 `/proc/kmsg`（原来不存在，日志里的 "Failed to open /proc/kmsg"），dmesg、klogd 用 `syslog(2)`
（x86-64 103、AArch64 116，原来是 ENOSYS）。两者读同一个日志环，语义照 Linux 的 `do_syslog`
（`core/fs/kmsg.c` 的 `kernel_kmsg_syslog`）：

- 整个实例只有一个 syslog 读者：下一条记录的序号和这条记录已读的字节数在 `KernelKmsg` 里（`syslog_seq`、
  `syslog_partial`），`/proc/kmsg` 的每次打开和 `syslog(READ)` 共用它，读走的就没了。写者追上读者时，读者从
  最旧的记录接着读。
- 记录的格式是 `<PRI>[%5lu.%06lu] text\n`，文本中的每一行都带这个前缀，文本原样输出不转义；时间是记录的
  单调时钟时间，和 `/dev/kmsg` 的 usec 一致。没有换行的记录（尚未结束）读者看不到。
- `READ` 读尽量多的未读内容：第一条放不下时读它的一部分，其余记录只整条读；没有未读内容时阻塞，直到有记录
  写入（`core/event/wake_wait.h` 的 `kernel_wake_wait`：在日志的唤醒点上等，能 park 的调用 park）。
  `READ_ALL` 读上次清除之后、能整条放下的最新记录；`READ_CLEAR` 读完再清除，`CLEAR` 只清除（`/dev/kmsg` 的
  `SEEK_DATA` 也用这个位置）。`SIZE_UNREAD` 是未读的字节数（`/proc/kmsg` 内部按记录条数），`SIZE_BUFFER` 是环
  的大小。`CONSOLE_OFF`、`CONSOLE_ON`、`CONSOLE_LEVEL`（级别 1–8，否则 EINVAL）只记下控制台级别：实例没有
  控制台，它不起作用。其他动作 EINVAL。长度为负或缓冲区为 NULL 时 EINVAL，长度 0 返回 0；读出的内容在写回
  用户内存失败时返回 EFAULT（已读走的内容不再回来，与 Linux 相同）。
- 权限照 `check_syslog_permissions`：`kernel.dmesg_restrict` 为 0（默认）时 `READ_ALL`、`SIZE_BUFFER` 谁都能做，
  其余动作要 `CAP_SYSLOG` 或 `CAP_SYS_ADMIN`，否则 EPERM（未知动作也先报 EPERM）；`dmesg_restrict` 为 1 时
  全部需要。`/proc/sys/kernel/dmesg_restrict` 是实例的设置，`CAP_SYS_ADMIN` 才能写，只接受 0 和 1。
- `/proc/kmsg` 属 root，模式 0400；打开时检查 `CAP_SYSLOG`（Linux 的 `kmsg_open`），读不再检查。读同 `READ`，
  `O_NONBLOCK` 时没有未读内容返回 EAGAIN；`poll` 在有未读内容时报 `POLLIN | POLLRDNORM`。写返回 EINVAL。
  打开它的文件描述的状态属于进程（KSCOPE_PROCESS），不像 `/dev/kmsg` 那样随 SCM_RIGHTS 共享。

检查在 `tests/android/syslog.c`（L）。原生一遍只读宿主的日志：权限、错误、格式、READ_ALL；参数 `own` 下
（`--user 0` 的 vmia 一遍）还读走、清除日志，改 `dmesg_restrict`，检查阻塞的 READ、部分读、多行记录和
`/proc/kmsg`。快照不保存日志，也就不保存读者的位置。

## /proc/PID/root

Linux 的 `/proc/PID/root` 是指向进程根目录的魔法链接，原先 procfs 里根本没有它（`ls /proc/self/root` 报 ENOENT），经 `/proc/self/root/...` 访问文件的程序都失败。现在它是 procfs 进程目录里的一项（`LINK_ROOT`），规则同 `cwd`：只有进程自己可见（Linux 要求 ptrace 读权限，vmia 的 `cwd` 一向如此）。readlink 给出读者眼中的路径，读者就是进程自己，所以总是 `/`，chroot 之后也是；lstat 是符号链接，stat 是根目录；沿它走的路径作为绝对路径解析，经过挂载表（`/proc/self/root/proc` 是挂在 `/proc` 的 procfs，不是根文件系统里那个目录）。测试：`tests/linux/proc_root.c`（L 的 `proc-root-native` 和 `shadow-proc-root`），原生通过；修改之前 vmia 下十项全失败，之后通过。没有做的：别的进程的 `/proc/PID/root`（Linux 在有 ptrace 读权限时给出它根目录在读者眼中的路径），chroot 之后根在读者之外时的 `(unreachable)`。

## cgroup

init 的 `SetupCgroups`（libprocessgroup 按 `cgroups.json`）挂 `/acct`（cpuacct）、`/dev/cpuctl`（cpu）、
`/dev/cpuset`（cpuset）、`/dev/memcg`（memory）、`/dev/blkio`、`/dev/cg2_bpf`（cgroup2）；每个服务启动后进
`/acct/uid_U/pid_P`，退出后 init 的 `killProcessGroup` 读 `cgroup.procs`、逐个 kill，直到读空。原来这些挂载都是
ENODEV，`/acct` 下的目录是 tmpfs 里的普通目录，`cgroup.procs` 是普通文件，里面的 pid 永远不消失，每个服务退出
时 init 空等约 200 ms（"Failed to kill process cgroup ... 1 processes remain"）。

现在是 `core/fs/cgroup.c` 里的三种文件系统，语义照 Linux 的 kernel/cgroup：

- `cgroup`（v1）、`cgroup2`、`cpuset`（v1，只带 cpuset 控制器，文件名不带 `cpuset.` 前缀，release_agent 为
  `/sbin/cpuset_release_agent`，即 Linux 的 `cpuset_init_fs_context`）。层级属于整个实例（`KernelCgroups`，在
  实例共享内存里），最多 8 个层级、512 个 cgroup。v1 挂载选项照 `cgroup1_parse_param`：控制器名、`none`、`all`、
  `noprefix`（只能配 cpuset）、`clone_children`、`name=`、`release_agent=`、`xattr`、`cpuset_v2_mode` 和通用的
  `ro`/`rw` 等，其他 EINVAL；照 `cgroup1_root_to_use`，同一组控制器（或同名）再挂就是同一个层级，同名不同
  控制器、控制器已在别的层级 EBUSY。已有层级再挂时新的 `noprefix` 等选项不起作用，和 Linux 一样（宿主已挂
  带前缀的 cpuset 时，原生 `mount -t cpuset` 看到的也是 `cpuset.cpus`）。cgroup2 只有一个层级，
  `cgroup.controllers` 是没被 v1 占用的 cpu、io、memory、cpuset。
- 每个线程在每个层级里属于一个 cgroup（`KernelPidRecord.cgroup[]`），新线程和 fork 的子进程继承创建者的，
  起初都在根。`cgroup.procs` 列活着的进程（每个一次，升序），`tasks`/`cgroup.threads` 列活着的线程，都按
  读者的 PID 命名空间显示；退出的进程不论是否已被回收都不在任何 cgroup 里（Linux 的 `cgroup_exit`），所以
  init 的 kill 循环在进程死掉后立刻读空。照 Linux 在 `do_exit` 里调用 `cgroup_exit`，一个进程从开始退出
  （`exiting`）、收到致命信号（`fatal_signal`）或宿主进程已不在起就不再列出、也不算在 `cgroup.events` 的
  populated 里（`process_table.c` 的 `cgroup_member`）。写 pid 到 `cgroup.procs` 移动整个进程，写到 `tasks` 移动一个线程，
  0 表示写者自己；没有这个线程 ESRCH；v1 要求写者 euid 为 0 或等于目标的 uid/suid（EACCES）。写长度为 0
  什么也不做。
- mkdir 建 cgroup（父 cgroup 打开 `clone_children` 时继承 cpus/mems），名字 ≥ 64 字节 ENAMETOOLONG；rmdir
  在有活线程或子 cgroup 时 EBUSY；文件不能删（EPERM），也不能新建（EACCES）。v2 的
  `cgroup.max.descendants`/`max.depth` 超限 EAGAIN，`cgroup.subtree_control` 的 `+name`/`-name` 照
  Linux 的规则（不可用 ENOENT，有成员的非根 cgroup 不能下放控制器 EBUSY），`cgroup.events` 的 populated 看
  子树里有没有活线程，`cgroup.type` 总是 domain（写 EOPNOTSUPP）。
- cpuset 的 cpus、mems 照 `update_cpumask`/`update_nodemask`/`validate_change`：顶层只读（EACCES），超出可能的
  CPU（这里即在线 CPU）ERANGE，超出顶层 EINVAL，子 cgroup 不在新值内 EBUSY，超出父 cgroup EACCES，有成员时
  清空 ENOSPC；cpus 或 mems 为空的 cpuset 不能移入（ENOSPC）。节点只有 0。
- cpuset 约束线程的亲和性，照 Linux 6.2 起的 `user_cpus_ptr`：`sched_setaffinity` 保存线程要的掩码
  （`KernelPidRecord.affinity`，新线程、fork 继承），与所在 cpuset 的 cpus 没有交集时 EINVAL；
  `sched_getaffinity` 给"要的 ∩ cpuset"，为空时给 cpuset 的 cpus（`kernel_cgroup_cpus_allowed`）。cpuset 改了
  cpus 之后，读到的立即按新值算，要的掩码保留，cpuset 放宽后又回来（原生 6.18 上对照过）。对别的线程要
  同一 euid 或 `CAP_SYS_NICE`（EPERM），没有这个线程 ESRCH；长度小于 8 或不是 8 的倍数 EINVAL。没做：
  宿主线程并不真的被绑在这些 CPU 上（放置是宿主的）；`/proc/PID/status` 的 `Cpus_allowed`（procfs，另行处理）
  仍是全部在线 CPU；只有 v1 cpuset 层级约束，cgroup2 的 cpuset 控制器不约束。
- 其他控制器文件（cpu.shares、cfs_quota_us、rt_runtime_us，memory.limit_in_bytes、swappiness，blkio.weight
  等）按 Linux 的范围检查和格式保存、显示，但不生效：线程的调度、放置和计量是宿主的。用量类文件恒为 0。
- 目录和文件可以 chmod、chown（init.rc 的 `chown system system /dev/cpuset/foreground/tasks`），包括 bionic
  `fchmodat(AT_SYMLINK_NOFOLLOW)` 经 `O_PATH` 描述符和 `/proc/self/fd/N` 的做法。新建 cgroup 的目录和文件属
  创建者。statfs 的类型是 `CGROUP_SUPER_MAGIC`/`CGROUP2_SUPER_MAGIC`。
- 层级在实例存续期间一直存在，卸载不销毁（Linux 在最后一个挂载消失且没有子 cgroup 时才销毁）。

在 ReDroid 10 上（`/tmp` 下手工运行一次）：cpuacct、cpu、cpuset、memory、blkio、cgroup2 都挂上了（schedtune
仍 EINVAL），日志里的 kill 都是 "Successfully killed process cgroup ... in 0ms"，SurfaceFlinger 报
"Boot is finished (91111 ms)"。`/acct` 原来还卡在 overlay 根上 `O_PATH` 目录的 chmod（EBADF），那是
`core/fs/overlayfs.c` 的单独修复。

检查在 `tests/android/cgroup.c`（L）：原生以 root 挂一个具名 v1 层级、cgroup2 和 cpuset（宿主拒绝的挂载
跳过并说明），vmia 一遍带参数 `strict`，三部分都必须挂上。它覆盖移动、继承、`tasks` 移动单个线程、
killProcessGroup 式的 kill 循环、rmdir、cpuset 的各个错误码、cpuset 下的 `sched_getaffinity` 和 `O_PATH` chmod。

kill 仍要等约 200 ms 的另一个原因：init 一次杀掉服务和它的子进程，在 Linux worker 上一个负责回收的宿主进程
可能在 `wait4` 回收了子进程之后、报告之前被 SIGKILL，子进程的记录便永远活着，留在 `cgroup.procs` 里，之后的
kill 什么也不做（调试构建里看到过）。现在回收者在 `wait4` 之前在自己的记录上标出它正在回收谁，它自己的结束被
报告时把这个子进程的结束一并完成（07-instance.md，"A reaper that ends while reaping"）。`cgroup.c` 的
`kill_group` 照 libprocessgroup 来 50 轮：服务进 `uid_0/pid_N`，带两个线程和两个各带线程的子进程，
`kill(-pgid)`、`kill(pid)`，每 5 ms 读一次 `cgroup.procs`，最多 40 次，读空后 rmdir。原生 5/5 通过；旧的
vmia（9480b1e9）7 次里 6 次在"读空"一项失败，修好后 9/9 通过；单独的计时实验里旧的约 1/20 轮留下一个幽灵，
修好后 60 轮 0 个，平均每轮 1 次读取（原生也是 1 次）。

`/proc/PID/cgroup`（也有 `/proc/PID/task/TID/cgroup`、`/proc/TID/cgroup`）按 Linux 的 `proc_cgroup_show`：
每个 v1 层级一行 `ID:控制器,name=名字:路径`，新建的在前，ID 是层级的槽位 + 1；挂过 cgroup2 之后最后一行
`0::路径`。`/proc/cgroups` 列出每个控制器、它的 v1 层级 ID（没有为 0）、那个层级的 cgroup 数和 1。
libprocessgroup 的 `getCGroupSubsys` 从 `/proc/TID/cgroup` 找线程的 cpuset，以前每次都失败
（"SchedPolicy: Failed to find cgroup for tid"，一次开机 246 条），现在 0 条。`cgroup.c` 检查子进程、线程、
`task/TID` 三种路径和 v2 那一行。原生的那一半在这个开发容器里不稳定：宿主的 cgroup 状态（以前的运行留下
的具名层级）让测试原有的“进程起初在根上”一项也失败，与这次的改动无关；在干净的宿主上原生通过过一次。

尚未做：v2 控制器自己的文件、threaded cgroup、v2 移动时的祖先权限检查、release agent、cgroup 命名空间
（路径总是从层级的根算起）、重命名、Android 内核自有的 schedtune 控制器（Linux 主线也没有，挂载 EINVAL）。
层级 ID 是槽位，不是 Linux 按创建顺序分的 ID。挂着 cgroup 的实例不能快照。

## tracefs：trace_marker

Android 的 atrace（libcutils `trace-dev.cpp`）在每个进程里打开 `/sys/kernel/tracing/trace_marker`，不行再试
`/sys/kernel/debug/tracing/trace_marker`；原来两个都没有，每个进程一条 "cutils-trace: Error opening trace
file: No such file or directory (2)"。`atrace.rc` 还要 chmod 0222 这两个文件。

现在 tracefs 有一个属于实例的跟踪环（`core/fs/trace.c`，`KernelTrace` 在实例共享内存里，64 KiB），
`/sys/kernel/tracing` 和 `mount -t tracefs` 都是它（`core/fs/sysfs.c` 的 `kernel_tracefs_type`）：

- `trace_marker`（0220）：一次 write 是一条 `tracing_mark_write` 记录，最多 4054 字节（Linux 默认 4 KiB 页的
  一条），更长的只取前 4054 字节并返回这个数；末尾没有换行时补一个；长度 0 也记一条；读 EINVAL；
  `tracing_on` 为 0 时 EBADF。环满时丢最老的。
- `trace`（0640）：Linux `nop` 跟踪器的头（`entries-in-buffer/entries-written`、`#P:`）和每条
  `<...>-TID [CPU] ..... 秒.微秒: tracing_mark_write: 文本`；以写方式带 `O_TRUNC` 打开清空环，write 返回长度。
- `tracing_on`（0640）：读 `1\n` 或 `0\n`，写十进制数（非 0 即开），别的 EINVAL。
- 这三个文件可以 chmod、chown（属于实例），statfs 的类型是 `TRACEFS_MAGIC`。

没做：事件（`events/` 下只有原来系统调用的 format）、跟踪器（`current_tracer`、ftrace）、`trace_pipe`、
`per_cpu/`、`options/`、`buffer_size_kb`、`trace_marker_raw`、`snapshot`、实例（`instances/`）；记录里的
命令名总是 `<...>`，CPU 总是 0，标志列总是 `.....`。

debugfs 的 `tracing` 目录就是 tracefs（`core/fs/power.c`），照 Linux 的 `tracing_init_dentry`
（`debugfs_create_automount("tracing", ...)`）：debugfs 顶层列出它，它下面的打开、stat、statfs
（`TRACEFS_MAGIC`）、chmod、chown 和作为 dirfd 的 openat 都交给 tracefs，环是同一个。ReDroid 10 的
libcutils 只开 `/sys/kernel/debug/tracing/trace_marker`（`libcutils.so` 里只有这一个路径），原来每个用到
atrace 的进程一条 "cutils-trace: Error opening trace file: No such file or directory (2)"，一次开机
35 条（`--trace=fs` 里每个进程恰好一个 `openat(..., O_WRONLY|O_CLOEXEC) = -2`，并不是只有开机早期）；
现在 0 条。环的三个文件在 `/proc/PID/fd` 里按打开它的路径显示（`kernel_trace_describe`，原来不论从哪里
打开都是 `anon_inode:[fd-N]`）：zygote fork 前检查打开的描述符，`/sys/kernel/debug/tracing/trace_marker`
在它的白名单里，anon_inode 不在，会 "Not whitelisted" 中止。和 Linux 不同的是：Linux 第一次查找时真的挂上 tracefs，mountinfo 里多一行
`tracefs .../tracing`，这里没有这个挂载，st_dev 也是 debugfs 的。

环在实例共享内存里，是 transient 的：快照不保存其中的记录（恢复后为空，`tracing_on` 回到 1）。

检查在 `tests/android/tracefs.c`（L，`tracefs-host`、`shadow-android-tracefs`）：原生以 root 挂一个 tracefs
（写进宿主机器自己的环，开头保存、结尾恢复 `tracing_on`），vmia 一遍带 `strict`，并且还写 `/sys/kernel/tracing`。
原生通过；旧的 vmia "mount tracefs: No such device"；现在通过。`tests/android/debugfs_tracing.c`（L，
`debugfs-tracing-host`、`shadow-android-debugfs-tracing`）挂一个自己的 debugfs，查 `tracing` 在顶层列出、
是 tracefs、按路径和按 dirfd 都能写 trace_marker、记录在 trace 里（strict 时也在 `/sys/kernel/tracing/trace`
里）。原生通过；旧的 vmia 在“顶层列出 tracing”一项失败；现在通过。

### memcg 的事件接口（lmkd）

ReDroid 10 的 lmkd 在没有 PSI 时用 memcg v1 的事件接口监控内存压力：打开
`/dev/memcg/memory.pressure_level` 和一个 eventfd，向 `/dev/memcg/cgroup.event_control` 写
`"<efd> <mpfd> low"`（medium、critical 各一次），两者都缺时打印 "No kernel memory.pressure_level support" 后
退出，init 反复重启它，ActivityManager 每次连 `/dev/socket/lmkd` 失败都要等（"lowmemorykiller daemon
socket open failed"）。

memory 控制器现在有这三个文件，语义照 Linux 的 memcontrol.c：

- `memory.pressure_level`：模式 0444，读 EINVAL（没有 show），写 EINVAL，只作控制文件。
- `memory.oom_control`：读 `oom_kill_disable N\nunder_oom 0\noom_kill 0\n`，写 0 或 1 设
  `oom_kill_disable`，根 cgroup 或其他值 EINVAL。
- `cgroup.event_control`：模式 0200，不带 `memory.` 前缀，读 EINVAL。写 `"<event_fd> <control_fd> <args>"`
  照 `memcg_write_event_control` 检查：格式不对 EINVAL，描述符不存在 EBADF，事件描述符不是 eventfd EINVAL，
  控制文件不是本 cgroup 的 `memory.usage_in_bytes`、`memory.memsw.usage_in_bytes`、`memory.oom_control`、
  `memory.pressure_level` EINVAL，参数照各自的注册函数（阈值是 memparse 的大小，压力是
  `low|medium|critical[,default|hierarchy|local]`）。

实例没有内存回收、没有 OOM 状态、用量恒为 0，这些事件都不会发生，所以注册通过检查后不保存任何东西，eventfd
永远不会被通知。Linux 在删除带注册的 cgroup 时会通知一次 eventfd，这里没有做。lmkd 收到的是"从来没有内存压力"，
不会杀进程；PSI 见下一小节。

检查在 `tests/android/memcg_events.c`（L）：原生以 root 挂宿主的 memory 层级（宿主拒绝时跳过），vmia 一遍带
`strict`。在 ReDroid 10 上（手工运行一次）lmkd 打印 "Using vmpressure for memory pressure detection" 后一直在，
ActivityManager 连上了它（"lmkd data connection established"，不再有 "socket open failed"），这次
SurfaceFlinger 报 "Boot is finished (13159 ms)"（上一次没有 lmkd 时为 91111 ms，都只跑了一次）。

### lmkd 的内存视图：meminfo、zoneinfo、vmstat 与 PSI

Android 10 的 lmkd（`system/core/lmkd/lmkd.c`）先试 PSI（`ro.lmk.use_psi` 默认真）：libpsi 打开
`/proc/pressure/memory`，写 `"some 70000 1000000"`、`"some 100000 1000000"`、`"full 70000 1000000"`
（带结尾的 NUL），每个文件用 epoll 等 `EPOLLPRI`；打不开（"No kernel psi monitor support"）才退回上节的
vmpressure。收到压力事件后 `mp_event_common` 读 `/proc/meminfo` 和 `/proc/zoneinfo`，任何一个读不了或解析
失败就 "Failed to get free memory!" 并放弃这次事件；`use_minfree_levels` 时用
`MemFree − Σ(区的 high + 最大 protection)` 和 `Cached − Shmem − Unevictable − SwapCached` 比
`sys.lmk.minfree_levels`，决定杀哪个 oom_score_adj 以上的进程（`/proc/PID/statm` 选最大的，
`kill_heaviest_task`）。原来 shadow 上没有 `/proc/zoneinfo`、`/proc/vmstat`，`/proc/pressure` 只在 4 KiB HV
上有，meminfo 只有 7 行：lmkd 起得来、注册得上，但任何一次事件都会在读 zoneinfo 时失败。

实例的内存模型（`core/fs/procfs.c` 的 `memory_model`，`sysinfo(2)` 共用 `KERNEL_RAM_KB`）：

- 内存是 8 GiB，一个区（node 0 的 Normal），4 KiB 页；用掉的是各进程发布的驻留量之和
  （`kernel_ptable_usage`，现在只有 Darwin HV 发布），全算匿名、活跃页；其余是空闲。实例没有自己的页缓存、
  slab、交换、内核栈（宿主的是宿主的），这些都是 0；事件计数（缺页、回收扫描、oom_kill）也是 0，因为实例里
  没有东西回收。
- 区的水位照 Linux 的 `__setup_per_zone_wmarks`：`min_free_kbytes = int_sqrt(16 × lowmem kB)`（限在 128 kB 到
  256 MiB），low、high 各再加 `max(min/4, managed × 10/10000)`；8 GiB 时 min 2896、low 4993、high 7090 页，
  protection 全 0。lmkd 的保留量因此和一台 8 GiB 的机器一样。
- `/proc/meminfo` 是 x86-64 Linux 的全部行（同序），`/proc/zoneinfo` 是 `zoneinfo_show_print` 的格式（per-node
  stats、水位、`protection:`、区计数、每个 CPU 的 pagesets），`/proc/vmstat` 是 `vmstat_text` 的区、节点和事件
  计数（`nr_dirty_threshold` 照 `vm_dirty_thresholds` 的 20%/10%）。

PSI：`/proc/pressure/memory` 现在在所有没有实例自己的换页器（`GuestMemory.swap`，只有 ESP32 有）的引擎上都有，
包括 shadow；模型和 HV 一样：实例里没有回收和交换等待，累计值恒为 0，已注册的触发器永远不会 POLLPRI。宿主对
worker 内存的换页、宿主内存的压力不算（和宿主 CPU 排队不算进 CPU 压力一样）。写触发器的规则照 Linux 6.6
（`--debug psi-5.10` 只在 HV worker 上有）：没有 `CAP_SYS_RESOURCE` 的窗口必须是 2 秒的倍数。所以 ReDroid 的
lmkd（lmkd.rc 给了 SYS_RESOURCE）注册成功，打印 "Using psi monitors for memory pressure detection"；
system_server 的 LowMemDetector 用 1 秒窗口，"Failed to register psi trigger"，和在 6.5 以后的 Linux 上原生
运行一样。

这不是一个会产生压力的模型：在 shadow 上，进程不发布驻留量，`MemFree` 恒等于 `MemTotal`，lmkd 永远收不到
事件，也就永远不杀进程；在 HV 上用量来自页表估算，但也没有压力事件。诚实的压力来源只能是宿主：例如 Linux 宿主
的 `/proc/pressure/memory`（实例的进程就是宿主的进程，它们真的会因宿主回收而停顿）和每个 worker 的 PSS
（`/proc/PID/smaps_rollup`）。没做：被关在 seccomp 里的 Linux worker 不能自己打开 `/proc`（要经 broker，
`host/linux/broker.c`），而且读驻留量的时机（系统调用的快路径上不宜加时钟检查）还没有设计；`/proc/PID/fd`
里 `/proc` 下的文件（包括 `/proc/pressure/memory`）仍显示为 `anon_inode:[fd-N]`，procfs 没有 `describe_file`。

检查（L）：`tests/android/memory_report.c`（`memory-report-host`、`shadow-android-memory-report`）照 lmkd 的
解析器读 zoneinfo（每行能解析、每区水位 min ≤ low ≤ high、managed ≤ present ≤ spanned、`nr_free_pages` 等于
`pages free`、各区 managed 之和是 MemTotal），meminfo 有 lmkd 读的每个字段，vmstat 有 Linux 的计数，
zoneinfo、vmstat、sysinfo 和 MemFree 的空闲量相差不到内存的 5%（原生是分几次读的）。原生通过；旧的 vmia
在 meminfo 缺 `SwapCached:` 失败（zoneinfo、vmstat 也没有）；现在通过。`tests/android/psi_memory.c`
（`psi-memory-host`、`shadow-android-psi-memory`，以 root）读两行格式，没有触发器时 poll 是 POLLERR|POLLPRI，
注册 lmkd 的三个触发器并加进 epoll，同一文件再写 EBUSY，阈值为 0、大于窗口、窗口超过 10 秒、格式不对都
EINVAL，放弃 root 的子进程 1 秒窗口 EINVAL、2 秒窗口成功。这个容器里的原生 root 没有 `CAP_SYS_RESOURCE`，
测试按它的能力位走无特权的分支；vmia 里的 root 有，走有特权的分支。原生通过；旧的 vmia（shadow）打不开
`/proc/pressure/memory`；现在通过。

在 ReDroid 10（shadow，手工运行一次）：lmkd 打印 "Using psi monitors for memory pressure detection"，
"lmkd data connection established"，启动后 90 秒仍在（`init.svc.lmkd` running），`sys.boot_completed` 为 1。

## Watchdog 与启动复查

Binder 的等待点属于打开的设备端点。事务、回复、对象通知、线程退出后的工作转交、释放单向事务缓冲区都在锁内标记目的端点，解锁后逐一通知。同一轮可以唤醒多个端点。槽位被复用时保留等待点的序号和监听位，读者被唤醒后仍要检查本线程是否可以取得工作。

ReDroid 的 lmkd 缺少压力监控接口时会退出。ActivityManager 每次更新 OOM 优先级都可能在持锁期间重试连接约 3 秒，权限控制器启动时会累积多次等待。没有实例换页器的引擎（4 KiB HV、shadow 等，见“lmkd 的内存视图”）都提供 `/proc/pressure/memory`，每个打开文件描述独立注册 some 或 full 阈值，dup 共享注册，重复写入返回 EBUSY。该模型没有 guest 页面回收和交换等待，累计值为零，已注册的监控不会产生压力事件。宿主 CPU 排队不计入内存压力。这里没有建模宿主内存压力、低内存杀进程或带交换的 guest。

使用展开的 ReDroid 10 目录，保留 OCI 层中的空目录、符号链接和权限。非 root 属主通过 VMIA 的 `user.vmia.owner` 记录，见 15-credentials.md。例如 `/system/bin/logd` 需要保留 1036:1036。避免直接把丢失所有属主的目录用于日志诊断。

```sh
VMIA_ANDROID_STABLE_SECONDS=150 VMIA_ANDROID_CHECK_USER=1 VMIA_ANDROID_RECORD=waits \
  sh tests/android/run_redroid_hv.sh "$vmia" "$rootfs" 4
python3 -B tests/android/cold_boot.py "$vmia" "$rootfs" "$new_report_dir" --runs 10
```

每轮只将初始根目录打包为 ELFROOT3，挂上独立的 tmpfs 写层和空的 /data。/system 和 /vendor 由只读目录副本提供，保留文件映射，避免访问其余根目录时反复向宿主代理查询路径。指定复查间隔后，脚本在两次客体 getprop 之间按 /proc/PID/comm 辨认 system_server，比对其 PID 和父 PID，检查本轮 DropBox 中是否有 system_server_watchdog 或 system_server_crash。boot-completed.log 记录每次查询的宿主时间、退出状态和属性值。这项检查不验证图形界面或应用可用性。

### 从等待链定位系统服务重启

在一次失败的启动中，`android.fg` 等待事务 26000，调用码 52。服务端 `vold` 的 21 号线程停在 futex 上。ANR 中的 `IVold.prepareUserStorage` 和 init 已经处理的 `selinux.restorecon_recursive` 指向同一次属性更新。Darwin 映射普通 tmpfs 文件时丢失了后端对象身份，两个进程看到同一份字节，却没有等在同一把共享 futex 上。现在两个映射路径都保留对象键和偏移。回归让子进程以只读方式在另一地址映射第二页，关闭描述符后验证第一页不能唤醒它，第二页可以。

另一条路径发生在接收文件描述符与最后一次关闭交错时。映射操作持有打开文件的引用直到回调返回。tmpfs 通过进程的描述表按包装对象身份释放持有权，避免旧包装对象撤销刚刚接收的新引用。测试覆盖描述符被替换、映射关闭以及最后一次释放。

实例内仍有固定资源上限。实际加压中同一次 ioctl 先记录 `resource.limit`，随即记录 `binder.fail`。当时 1024 个节点槽位全部占用，申请量为 1。现在默认节点上限为 4096，持有死节点的引用仍占槽。工作选择取线程或进程待办队列的队首（上文“Binder 的待办队列”）。独立测试验证映射和单向配额失败后预算可继续使用。

### 启动时钟、内存和电源

- ReDroid 脚本明确选择 `--debug boot-clock`。各 worker 使用同一实例的单调时钟与包含休眠时间的启动时钟原点，实时日历保持宿主时间。macOS 使用 Mach 的日历设置通知支持绝对实时 timerfd 的 CANCEL_ON_SET。测试覆盖正常到期和模拟跳变，没有手动更改宿主系统时间。
- `sysinfo` 与 `/proc/meminfo` 共用 8 GiB 的客体预算。Darwin HV 以有效 EL0 页表项估算 RSS，跨进程发布到进程表，进程退出后不再累计。共享别名可能重复计入，未跟踪的引擎没有该驻留数据。预算减去驻留量是估算值，不能替代 PSS、宿主可回收量或真实的内存压力。
- `oom_score_adj` 由线程组共享，fork 时继承，打开文件绑定任务身份。进程表快照版本 9 保存分数和普通用户的调整下限。注册 PSI 的默认规则参考 [Linux 6.6](https://raw.githubusercontent.com/torvalds/linux/v6.6/kernel/sched/psi.c)。ReDroid 的 [LowMemDetector](https://raw.githubusercontent.com/aosp-mirror/platform_frameworks_base/android-10.0.0_r1/services/core/jni/com_android_server_am_LowMemDetector.cpp) 使用 1 秒窗口，脚本通过 `--debug psi-5.10` 选择 [Linux 5.10](https://raw.githubusercontent.com/torvalds/linux/v5.10/kernel/sched/psi.c) 的 500 毫秒到 10 秒规则。init 可以设置该文件的属主和权限。
- `/sys/power/wake_lock`、`wake_unlock` 和调试文件系统的 `wakeup_sources` 共用实例状态。遵循 [Linux wake lock](https://raw.githubusercontent.com/torvalds/linux/v5.10/kernel/power/wakelock.c) 的权限和超时接口。重复获取、解锁、超时次数与活动时间在读写时结算。当前只提供用户唤醒源，最多 128 个名称，不驱动宿主休眠。debugfs 仅支持这里需要的文件，根目录使用 0755，尚未完整实现挂载选项。挂载命名空间的实例上限为 128，回归同时保持 20 个子命名空间存活。

### 连续冷启动的判据

`cold_boot.py` 只在 Apple Silicon macOS 运行。每轮使用新目录和同一份二进制，保存 SHA-256、两次成功读取的时间、system_server 和父进程身份、用户 0 的凭据存储状态、DropBox 标签、客体日志和内核跟踪。遇到失败立即退出，不跳过失败轮次。默认观察时间 150 秒。记录结果在新目录的 `results.json` 和各轮子目录中，运行期间每隔约 10 秒保留等待快照和容量事件。历史是有限环，采样可能遗漏已覆盖的短事件。

启动验收要求两次 `getprop sys.boot_completed` 均返回 `1`、`sys.user.0.ce_available=true`、system_server 与父进程 PID 一致，且未发现系统服务或应用崩溃、进程启动超时、Watchdog、容量事件、DeadSystemException 或 ANR。即使两次属性读取成功，`am_process_start_timeout` 或因 `start timeout` 被杀的进程也会使这轮失败。StrictMode 和其他 DropBox 标签单列。

### 开机广播与应用 ANR

`sys.boot_completed=1` 时，应用仍可能在处理开机广播。原配置下 Camera2 和 Gallery3D 先后启动 `DisableCameraReceiver`，各自约 60 秒后超时。按 `am_proc_start` 的 PID 核对同一轮 `waits-*.json`，两个主线程反复停在 `nanosleep`。ANR 栈中的 `Camera.getNumberOfCameras()` 和服务管理器日志把等待目标指向 `media.camera`。该镜像声明有相机，却没有相机 HAL，ARM32 的 `cameraserver` 也无法在此 AArch64 路径执行。

启动脚本检测到 32 位 `cameraserver` 时，只在临时副本中把它设为不随服务类自动启动，撤销 `android.hardware.camera` 特性声明，并设置 `config.disable_cameraservice=true`。Android 10 的 [CameraBase](https://android.googlesource.com/platform/frameworks/av/+/android-10.0.0_r1/camera/CameraBase.cpp#113) 和 [CameraManager](https://android.googlesource.com/platform/frameworks/base/+/android-10.0.0_r1/core/java/android/hardware/camera2/CameraManager.java#924) 都读取该属性。两个应用照常接收广播，查询得到零台相机后自行关闭相机入口。这个配置没有实现相机、ARM32 执行或完整媒体栈。

`results.json` 的 `process_start_timeouts` 单列未在期限内向 ActivityManager 报到的进程。
脚本合并 `am_process_start_timeout` 和 `am_kill` 的 `start timeout` 记录，保留 PID 和进程名。
可用 `vmia trace timeline boot.vmtrace --pid PID --json` 对照调度和阻塞事件。
进程启动超时和 ANR 分开统计。即使进程被重新拉起，本轮仍判为失败。检查应用启动质量时还需核对后续的 `am_proc_bound`。

`cold_boot.py` 对每轮检查 DropBox 的 `*_anr`、事件日志的 `am_anr` 和 `am_kill` 的 `bg anr` 原因，任一命中即失败。`results.json` 的 `anr` 分开报告 DropBox 计数和日志中去重的进程名。同一事件可同时出现于多个来源。复查时会尝试将客体 `/data/anr/anr_*` 保存到本轮的 `anr.txt`，可配合 [统一跟踪](tracing.md) 的 `--anr` 分析。核对 `guest.log` 中两个接收器的进程启动记录以及 `Finished processing BOOT_COMPLETED for u0`，可以区分广播已处理和观察窗口过短。日志和等待快照都可能被覆盖，空记录本身不能证明广播已完成。

### 从进程启动超时定位低地址映射重试

按超时 PID 查看主线程 `sched.slice` 的 `pc` 和 `syscalls`。若大量时间片在同一条系统调用指令后结束，用本轮 libc 的加载偏移和镜像里的 ELF 核对符号。不同冷启动有地址随机化，不能直接比较绝对 PC。环形缓冲区会覆盖旧事件，排查时应在应用启动期间采样。

ReDroid 10 上曾看到主线程反复从 `msync` 返回。ART 的 `MemMap::MapInternalArtLow4GBAllocator` 要求映射落在低 4 GiB，收到高地址会撤销映射，再探测空闲页。一次 64 MiB 分配在 4 KiB 客体上每轮可触发 16,384 次探测。复现时先占住一个 64 KiB 粒度的前几页，再把下一页作为非固定共享映射的提示地址。检查返回地址是否落在相邻的空闲粒度，并验证前面的数据完好。对应回归在 `tests/elf-runtime/fixtures/hv_fault_range.c`，文件偏移和相邻粒度放不下的情况在 `tests/core/test_mm.c`。

### 分析冷启动耗时

在已有报告目录上执行以下命令，运行中的批次也能查看已结束的轮次。

```sh
python3 -B tests/android/boot_perf.py "$new_report_dir"
```

`first_seen_s` 是首次读到启动属性的时间，受查询间隔影响。`milestones_ms` 保留客体从开机起记录的里程碑，单位为毫秒。用相邻里程碑相减定位阶段。应用绑定耗时采用同一用户、PID 和进程名的 `am_proc_start` 与 `am_proc_bound` 日志时间之差。中位数和最近秩 P95 只计入完整样本，`slowest` 给出最慢样本的 PID。另查 `timeouts` 和 `unmatched_starts`，避免把重启成功或日志覆盖误读为无超时。缺少客体日志时 `timing` 为 null。

排查排队时长要在应用启动期间保留 `boot.vmtrace`，用 `vmia trace timeline ... --tid PID --json` 对照主线程。只累计成对的 `sched.ready` 或 `sched.yield` 到下一次 `sched.run`，并裁剪到目标时间段。线程被派发后，宿主仍可能将其换出。执行线程上的墙钟时间不能直接当成 CPU 时间。记录覆盖时，缺失的区间不能推断为空闲。

### 验证 Android 应用联网

在 Apple Silicon 上给冷启动测试设置 `VMIA_ANDROID_CHECK_NETWORK=1`。脚本读到
`sys.boot_completed=1` 后，通过客体自带的 `nc` 向 `10.0.2.2` 发送 10 字节，宿主回环上
的临时 TCP 服务回复 8 字节，结果保存在每次运行的 `network.log`。也可以在实例运行时
设置对应的 `VMIA_HOME`，执行 `python3 -B tests/android/check_network.py /path/to/vmia`。
这个检查覆盖 Bionic 的连接路径。静态 musl 客体可以直接调用内核，单独运行它无法发现
Bionic 和 `netd` 之间的 `SO_MARK` 故障。该测试不需要外网，也不证明 DNS 或互联网可用。

另用 `dumpsys ethernet` 的 `Tracking interfaces` 查看网卡是否被框架接管，用
`dumpsys connectivity` 检查默认网络。仅查看静态的 IP Configurations 无法确认接管成功。
Android 10 的 [InterfaceController.setCfg](https://android.googlesource.com/platform/system/netd/+/refs/tags/android-10.0.0_r1/server/InterfaceController.cpp#479)
先用 `SIOCSIFADDR` 清空 IPv4 地址，再由
[ifc_add_address](https://android.googlesource.com/platform/system/core/+/refs/tags/android-10.0.0_r1/libnetutils/ifc_utils.c#256)
发送 `RTM_NEWADDR` 并等待内核确认。可对照 `interfaceSetCfg` 日志和 `ip addr show eth0` 排查。

[IpClient](https://android.googlesource.com/platform/packages/modules/NetworkStack/+/refs/tags/android-10.0.0_r1/src/android/net/ip/IpClient.java#1470)
启动时还会清理旧地址，并在静态 IPv4 配置前设置 IPv6 隐私选项。若出现
`onProvisioningFailure(): 5`，应同时检查 `interfaceSetIPv6PrivacyExtensions`、
`interfaceSetEnableIPv6` 和 `/proc/sys/net/ipv6/conf/eth0/`，确认地址恢复后没有重复清理。

### 策略路由与外网验证

[RouteController](https://android.googlesource.com/platform/system/netd/+/refs/tags/android-10.0.0_r1/server/RouteController.cpp)
通过 [NetlinkCommands](https://android.googlesource.com/platform/system/netd/+/refs/tags/android-10.0.0_r1/server/NetlinkCommands.cpp)
连接内核端口，先枚举并删除非零优先级规则，再安装物理网络规则和接口路由。
在客体执行 `ip rule`、`ip -6 rule` 和 `ip route show table eth0`。
`ip route get 8.8.8.8` 应命中接口表，经 `10.0.2.2` 出口，源地址为 `10.0.2.15`。
`iptables -t mangle -nvx -L routectrl_mangle_INPUT` 可检查入站 MARK 和计数。
用 `iptables -t raw -nvx -L bw_raw_PREROUTING` 和
`iptables -t mangle -nvx -L bw_mangle_POSTROUTING` 对比外网请求前后的计数。
计数单位是成功的套接字传输和有效载荷字节。防火墙的 DROP、连接跟踪和 NAT 仍会明确报错。

`netd` 成功调用 `setTcpRWmemorySize` 后，可在客体读取
`/proc/sys/net/ipv4/tcp_rmem` 和 `/proc/sys/net/ipv4/tcp_wmem`。
本镜像以太网配置分别为 `524288 1048576 3145728` 和 `524288 1048576 2097152`。
IpClient 还会通过 `setProcSysNet` 将 IPv4 和 IPv6 的
`neigh/eth0/retrans_time_ms` 和 `ucast_solicit` 设为 750 和 5。
这两个参数只保存在实例中，宿主负责物理链路上的邻居发现。

实现范围见[内核策略路由](10-network.md#policy-routing)。

[DnsUtils](https://android.googlesource.com/platform/frameworks/base/+/refs/tags/android-10.0.0_r1/core/java/android/net/util/DnsUtils.java#342)
先用指定网络的 UDP Socket 连接目的端口 0。若两个地址族均失败，
[DnsResolver](https://android.googlesource.com/platform/frameworks/base/+/refs/tags/android-10.0.0_r1/core/java/android/net/DnsResolver.java#345)
可在发起查询前返回 ENONET。若异步查询成功，应用仍报 UnknownHostException，
要检查 [AI_ADDRCONFIG 的源地址探测](https://android.googlesource.com/platform/bionic/+/refs/tags/android-10.0.0_r1/libc/dns/net/getaddrinfo.c#1813)
能否设置 SO_MARK、将 Socket 所有者改为调用 UID、连接端口 0。只测 root 会漏掉后两者组合引发的问题。

需要外网时设置 `ANDROID_NDK_HOME` 指向装有 arm64 原生 clang 的 Android NDK
（本次使用 r27），在 Apple Silicon 上运行以下命令。默认回归不访问公共测试站点。

```sh
VMIA_ANDROID_CHECK_NETWORK=1 VMIA_ANDROID_CHECK_INTERNET=1 \
  python3 -B tests/android/cold_boot.py "$vmia" "$rootfs" "$new_report_dir" --runs 1 --stable-seconds 150
```

`internet.log` 来自客体的 `/boot-probe/internet`。它切换到 UID 1073 和 inet 组，
用 Bionic 的 AI_ADDRCONFIG 查询 example.com，使用镜像内的 BoringSSL 和系统 CA
校验证书链与主机名，检查 HTTPS 200 和页面标题。测试只覆盖 IPv4，受外网和证书有效期影响。
另用 `logcat -b all -d` 核对 NetworkMonitor 的 PROBE_DNS、PROBE_HTTP、PROBE_HTTPS
和 ConnectivityService 的 validation passed，再查 `dumpsys connectivity` 的
`lastValidated`。系统探测站点与外网测试站点彼此独立。普通 DNS 成功也不代表 DNS over TLS 可用。

### 网络计费与 NetworkStats

[内核 Socket 计费](10-network.md#socket-accounting) 为接口汇总和 UID 明细提供同源计数。复查时让客体通过 10.0.2.2 与宿主回环上的 TCP 服务收发已知长度的数据，同时检查 `/proc/net/dev` 和 `/proc/net/xt_qtaguid/{iface_stat_all,iface_stat_fmt,stats}`。本版 ReDroid 10 的 `INetworkManagementService` 入口 34、35、36 分别是设备汇总、xt 汇总和 UID 明细。其他镜像需要先核对其 AIDL 顺序。

`dumpsys netstats --poll` 打印 `Forced poll` 只说明轮询已经触发。还要检查 `logcat` 和 `dumpsys dropbox --print system_server_wtf`。该镜像的 `service call network_management 38 i32 0` 查询共享网络统计。检查返回的 Parcel 无异常，且 `netd` 的 `tetherGetStats()` 调用成功。用 `iptables -nvx -L tetherctrl_counters` 和 `ip6tables -nvx -L tetherctrl_counters` 查看客体自己安装的链。VMIA 目前没有路由转发流量，空链对应空统计。

用 `iptables -S bw_global_alert` 和 `ip6tables -S bw_global_alert` 核对规则。两者共享 `/proc/net/xt_quota/globalAlert` 的实时余额。客体发出 10 字节、收到 8 字节且没有其他流量时，余额应减少 18。这里的口径是套接字有效载荷。可在临时实例把余额设为 10 再发送 10 字节，检查归零通知、后续轮询和 `bandwidthSetGlobalAlert`。

### 首次启动的 SystemUI 广播

该镜像的 `TunerServiceImpl.upgradeTuner` 在设置版本低于 4 时，延迟五秒执行 `clearAllFromUser`，发出 `com.android.systemui.demo` 的 `exit` 命令。`ActivityManagerService.broadcastIntentLocked` 在两处调用 `checkBroadcastFromSystem`，同一次广播可能留下两条 `system_server_wtf`，栈中行号分别是 15338、15432。用 `dumpsys activity broadcasts` 对照发送者、投递次数和耗时。判断 ANR 还要看 `am_anr`、后台 ANR 杀进程记录和 DropBox 的 ANR 标签。

## arm64 ReDroid 在 x86-64 Linux 上（AArch64 客体走 IR JIT）

`tests/android/run_redroid_shadow.sh` 也跑 arm64 镜像（ReDroid 10 的 `10.0.0-latest` arm64 层）：镜像里的程序都是 AArch64 客体，由 x86-64 worker 的 IR JIT 执行（`worker/linux_x86_64.c` 的 `linux_cross_engine_*`，`worker/cross_aarch64_elf.c`）。脚本按 `/init` 的 `e_machine` 选启动程序的目标架构。

- **32 位 zygote**：镜像是 `zygote64_32`，第二个 zygote 是 AArch32 的 `app_process32`。vmia 跑 AArch32 客体之前（58-aarch32.md），脚本把镜像配成 AOSP 的 64 位专用设备（`ro.zygote=zygote64`、`abilist32` 为空）；现在照镜像开机，32 位 zygote、mediaserver 等 32 位服务都在（58-aarch32.md 第 5.4 节）。`VMIA_ANDROID_64ONLY=1` 仍配成 64 位专用。
- **翻译**：整个系统的翻译放在实例共享的池里（`ir_jit_share`），各进程互相用上，实例结束时存下给下一次（30-persistent-translations.md 第 4.4 节）。池原来是 32 MiB、65,536 项，开机早期就满，之后每个进程用 2 MiB 的私有缓存反复翻译，`StartPackageManagerService` 要 142–165 秒，system_server 被 Watchdog 杀；池放大到各 3 GiB 地址（不占内存，用多少占多少）、目录随大小定以后是 7.6–8.5 秒，`sys.boot_completed` 在 267 秒。zygote 重启一次（ART 把 boot image 放到新的随机地址）就再多约 550 MB 代码，原来 1 GiB 的池在第二次启动时满了。
- **代码核对**：IR JIT 每次派发一个块都先确认它的客体代码没变（`arch/ir/ir_jit.c` 的 `slot_code_matches`）：块所在的内存不可写、不共享，且地址空间的代次（`map_gen`）没变，就直接用；否则把客体的字节读出来比较。原来 core/mm 的每次 munmap、mprotect、丢弃页的 madvise 都让代次加一，Java 堆一直在做这些，于是几乎每个块每次都要重读代码；读代码又要问映射的文件到哪里结束（`guest_file_end`），这原来是一次完整的 `stat`，tmpfs 为了 `st_blocks` 在存储锁里逐段 `lseek(SEEK_DATA/SEEK_HOLE)` 数页数，开机时 system_server 的 Binder 线程约 8.6% 的时间耗在这把锁上。现在：引擎的 `invalidate` 只在变动范围里有可执行内存时加代次（翻译只来自可执行内存，`guest_read_code` 要 `GUEST_EXEC`；变成可执行的内存按那时的内容翻译，它原来的翻译在它不再可执行时已经作废）；新建共享视图另由 `ExecHooks.shared_view` 告知（core/task/exec_hooks.h），因为从它写的代码会改另一个视图里的代码，这时照旧加代次。wasm 的代次还管栈、TLS 的页缓存，所以过滤不放在 core，由引擎决定。文件操作表多了可选的 `size`（core/fd/fd_table.h），tmpfs 直接给大小，而且不拿存储锁（Linux 的 `i_size_read` 也不拿锁）：节点在存储自己的数组里，打开着的文件的节点不会走，大小在每处改动都整个写（`__atomic_store_n`）。ART 的代码缓存是 memfd 的共享映射，里面的块每次跑都要核对，拿锁时这把锁占开机全机采样约 5%，实例的各进程互相等。测试：`tests/linux/cross_aarch64.c` 的 `code_views`（两个共享视图、私有可执行视图被共享视图改写、自己的页改写后再变可执行，中间夹着堆的 munmap、madvise、mprotect），qemu-aarch64 和 vmia 下都过。冷启动（4 核 x86-64 虚拟机、16 GB，新旧交替各跑，翻译缓存清空）：改前 69、94 秒（此前单跑 83–295 秒，一次卡死），改后 58、58、57 秒。
- **按范围失效**：代次后来改成带范围的日志（`IrJitSpace`，56-host-emit.md 第 7 节「地址空间的内核知识」）：一次变动只让范围内的块重读，TLB 只丢范围内的项，新建共享视图只影响映射同一文件的私有可执行映射；同一地址空间的线程共用一张「已核对的池块」表，fork 的子进程继承它。开机时间和各项计数见那一节。
- **还慢的地方**：渲染用 SwiftShader（`ro.hardware.egl=swiftshader`），它在运行时生成 AArch64 代码，这些代码在匿名内存里，只能每个进程私有翻译；开机后 system_server 的 `android.ui` 等 RenderThread（`HardwareRenderer.nSetStopped`）超过 60 秒，被 Watchdog 杀过一次。翻译出的代码平均每块约 1.9 KB。没有做：跨地址复用翻译（键里有客体地址，库换了地址就重新翻译）。
