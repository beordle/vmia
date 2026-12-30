# 多线程 JIT 负载里的进程锁和 futex（Linux worker）

目标：弄清多线程 JIT 程序（Java 线程池、node `worker_threads`，以后是 jsc 和 WebKit/Electron 类桌面程序）在 Linux x86-64 worker 上有多少时间花在 core 的锁、futex 唤醒和任务切换上，是哪些 guest 系统调用、哪把锁造成的，再按数据改 core。影子引擎（`engine/shadow/`）不在这一项里，它的锁只量不改。

## 现状

Linux worker 是 `KERNEL_LOCKS_FINE`（`core/event/kernel_lock.h`）：`mm`、`files` 两把读写锁（Linux 上是自己的 futex 读写锁，写者优先，放锁时唤醒所有睡着的人）加 `signals` 互斥锁。各类系统调用持的锁见 `core/syscall_table.c`：MMR 拿 `mm` 读侧；MMW（munmap、mprotect、madvise、brk）拿 `mm` 和 `files` 的写侧；mmap、clone、execve 是 ALL；PATH 拿 `files` 读侧；FD（read、write、epoll、socket）拿 `files` 写侧。会睡的调用在睡前放下全部锁，醒来再拿回（`kernel_block_begin`、`kernel_block_end`）。guest 的 futex 在 Linux worker 上直接是宿主的 futex（`worker/linux_x86_64.c` 的 `futex`），每次 guest futex 恰好一次宿主 futex，没有额外往返，也没有惊群。

引擎也用 `mm`：`x86_shadow_lock` 先拿 `mm` 读侧（宿主钩子 `lock_memory`），再拿引擎自己的互斥锁，每次查找落空进引擎都这样。

**写故障与内存映射。** 写监视页的故障（`x86_shadow_write_fault`）在宿主信号处理函数里作废代码，作废时 `forget_block` 要读 guest 的内存映射（`exec_region`）留下块的原字节。它原先只拿引擎锁、不拿 `mm`。映射是数组时，与同时改映射的线程赛跑多半无害；映射改成节点会被释放的 AVL 树之后（`core/mm/gap_tree.c`，34a41102），这次读取会走进正被改写的树，宿主进程死于 `SIGSEGV`（`node.npm`：V8 一边写代码页一边有线程 `mmap`/`mprotect`；`tests/linux/jit.c` 的 `remap`，修前每次运行都死）。故障里不能等 `mm`：退出共享的线程持写锁等"在跑"的线程（`wait_for_threads_locked`），而故障的线程正算在跑（`27-shared-translations.md`，转向的约定）。现在写故障先用 `X86ShadowHost.try_lock_memory` 试取读侧（Linux：`linux_memory_try_read_lock`；线程已持有地址空间时不取），再拿引擎锁；取不到时置 `X86ShadowSpace.map_unlocked`，`forget_block` 就不读映射、不留原字节。代价只在那一刻有线程改映射时才有：之后在该块里出故障的线程按 guest 当时的字节重新翻译定位指令（`block_holding_locked`），与没有原字节的忘掉的块一样。没有 `try_lock_memory` 的宿主（只有 `lock_memory`）同样不读。AArch64 引擎的写故障本来就在宿主锁（`mm` 读侧加引擎锁）下，不变。

`remap` 的两个改保护的线程原先不停地 `mprotect`，直到主线程做完。机器忙时这让一次运行的工作量随主线程变慢而变多：主线程每次重新翻译都要 `mm` 读侧，排在一串写者后面。599c3c15 改成每个改保护的线程比调用多走两次改动就在 futex 上等下一次调用，又带进两个问题。一是丢失的唤醒：主线程最后一次 `remap_called` 之后，还在改动中途的线程读到最终的调用数，走到限额就以它为值睡下，之后不再有人改这个字，主线程在 `pthread_join` 里永远等它（挂住的进程里 `remap_calls` 为 100001、`remap_sleepers` 为 1、`stop` 为 1，那个线程在 `FUTEX_WAIT` 里，值 100001）。CPU 越空闲、改保护的线程越常在中途，越容易挂：CI 的 AMD（32 个 CPU）上检查 L 和 K 的 `shadow-jit-remap` 次次以 124 结束（120 秒的限时，输出为空），本机空闲时 `--debug shadow-stats` 的一次挂了 600 秒还没退出。worker 没有错，挂的是测试自己。二是每次调用两到三次交接（guest 的 futex 唤醒、`mm` 读写锁的等待），10 万次调用约 20 万次自愿切换，每次交接都要等宿主调度：负载越重越慢。现在主线程按批（`REMAP_BATCH` 个函数）先调用、再写，写之前让两个改保护的线程开始各做 `REMAP_CHANGES_PER_BATCH` 次改动、等它们都开始了再写，一批交接一次（`tests/linux/jit.c` 的 `await_turn`、`await_at_least`）；停的时候改的正是它们等的那个字，不会丢唤醒。一次运行的自愿切换从约 20 万次降到约 1 万次，本机 8 个并行时每个 5 到 7 秒（改前 30 秒）。修前的 worker（c92b26dc^）照样死于 `SIGSEGV`：空闲时默认 6 次、`--debug no-seccomp` 3 次全死，多在 0.5 秒内；有并行构建加压时默认 6 次全死、`--debug no-seccomp` 6 次 5 次。`smc`、`neighbour`、`forms`、`dual` 原先让调用者空转、主线程 `sched_yield` 等它们追上，同样随负载变慢（本机 8 个 `forms 5000` 并行，每个 190 秒；原生也慢），现在用同一套：跟随的线程对每个版本做有限的事，然后在 futex 上等下一个。这些用例在检查 L 里不再有自己的限时，只剩测试框架的看门狗（`EXPECT_HUNG`）。也试过让 `KernelRwLock` 在一个写者放锁时先放等过它的读者进去（Linux rwsem 的交接）：同样负载下 32 个并行的运行平均 213 秒对 216 秒，没有差别，没有保留。

## 怎么量的

只在本容器（4 核、共享、负载 3 到 4，没有硬件计数器）上量。工具：`perf stat`（上下文切换、`syscalls:sys_enter_futex`）；`perf record -e syscalls:sys_enter_futex --call-graph dwarf` 把每次宿主 futex 归到调用者；`perf probe` 在 `linux_x86_64_syscall` 上数 guest 系统调用；`sched:sched_switch` 加调用栈算各处的离开 CPU 时间；`cpu-clock` 采样。另做了一个只用于测量、不提交的插桩构建：`kernel_lock_acquire`、`kernel_block_end` 和引擎的 `linux_memory_read_lock` 记录每次拿锁的等待时间（超过 2 µs 算一次等待），MM_WRITE 记录持有时间，按 guest 系统调用号汇总。墙钟时间在这台机器上单次波动 ±15% 到 ±40%，所以结论以计数为准。

## 结论：占比和热点

**Mt.java：core 的锁几乎为零。** 整次运行只有约 4500 个 guest 系统调用（futex 2737、mprotect 615、mmap 216）。宿主却有约 15.8 万次 futex、4.9 万次上下文切换（原生 2961 次、1452 次）。按调用者分：约 92% 是引擎互斥锁（`continue_learning` 里的 `x86_shadow_lock`/`unlock`），约 1.4% 是引擎等 `mm` 读侧，guest 自己的 futex 约 3%，core 的 `kernel_lock` 不到 1%。`cpu-clock` 里宿主 futex 合计约 5% 的样本，几乎全是引擎锁。

**node_mt.js：`mm` 是最大的争用点之一，但主要是经由引擎。** guest 系统调用约 9.5 万次：futex 74k（78%）、munmap 8k、mmap 6.4k、mprotect 1.8k、madvise 1.6k（与原生 strace 的次数相同，是程序自己的）。宿主 futex 按调用者：guest futex 约 37%，引擎互斥锁约 42%，引擎等 `mm` 约 8%，core 的 `kernel_lock` 约 12%。`cpu-clock` 里读写锁的睡眠和唤醒（`kernel_rwlock_sleep`、`kernel_rwlock_wake_all`）合计约 10% 的样本，引擎互斥锁约 11%。

插桩构建一次运行（约 3.5 s 墙钟）的 `mm` 账：

| 谁 | 拿锁次数 | 等待合计 | 超过 2 µs 的等待 |
| --- | --- | --- | --- |
| 引擎（`x86_shadow_lock` 里的 `mm` 读侧） | 41.6 万 | 3.0 s | 7600 |
| guest futex（MMR） | 8.6 万 | 1.07 s | 2600 |
| 睡后拿回（`kernel_block_end`，几乎全是 futex） | 8.7 万 | 0.48 s | 1550 |
| mmap（ALL） | 6300 | 0.47 s | 1600 |
| munmap（MMW） | 7300 | 0.24 s | 1100 |

写者持 `mm` 写侧合计约 0.45 到 0.55 s（mmap 每次约 30 µs、munmap 约 30 µs、mprotect 约 50 到 90 µs，主要是宿主的 mmap/munmap 和 TLB 击落，core 自己的区间记账不到 1% 的样本）。等待远长于持有（引擎每次等待平均约 400 µs），原因是护航：引擎拿着 `mm` 读侧去排引擎互斥锁，写者一来就要等这一串翻译一个个做完，写者优先的锁又同时挡住所有新的读者（别的引擎查找和 MMR 系统调用）。

io.walk-mt、proc.thread、sys.futex 上 core 的锁等待都在几毫秒量级；mt.cold、mt.poly、mt.recycle 几乎不进 core。

## 改了什么

### 1. futex 不再拿进程锁（`5ed9641`）

futex 的类别从 MMR 改成 NONE。读 futex 字的地方自己拿需要的锁：core 自己的 futex 表（`kernel_futex_op_tid`，Windows x64 和 macOS x86-64 用）和 core 管的 PI 命令（`kernel_futex_pi_call`）进入时拿 `mm` 读侧；Linux worker 的 futex 由宿主内核读字、安全地报 EFAULT，整个调用不持进程的锁，和 Linux 的 futex 不拿 `mmap_lock` 一样；恢复快照后带时钟偏移的绝对超时要从 guest 内存读时间，那时再拿 `mm` 读侧。

插桩构建，node_mt.js，交替各 2 次：

| | 基线 第 1 次 | 新 第 1 次 | 基线 第 2 次 | 新 第 2 次 |
| --- | --- | --- | --- | --- |
| futex 等 `mm`（等待合计 / 次数） | 1067 ms / 2612 | 0 | 967 ms / 2231 | 0 |
| 睡后拿回（次数 / 等待合计） | 87179 / 477 ms | 785 / 79 ms | 80091 / 445 ms | 860 / 42 ms |
| 引擎等 `mm` | 2956 ms | 2946 ms | 2709 ms | 3315 ms |

每次运行少约 1.4 线程·秒的锁等待、约 3800 次在锁上的睡眠；引擎那一项不变（不在这一项里）。

墙钟（`bench.py run --repeat 5 --lock`，基线、新版交错，ms，中位数）：

| 用例 | 基线 | 新 | 备注 |
| --- | --- | --- | --- |
| mt.node（真实负载，稳态） | 605.5 | 581.9（−4%） | CV 2% 到 4%，新版 5 次都不高于基线中位数 |
| mt.node-warmup | 734 | 734.6 | CV 13% |
| mt.java | 35.3 | 38.3 | CV 30% 到 40%，噪声；这个负载整次只有约 2700 次 guest futex，`perf stat` 交替 3 次上下文切换和宿主 futex 在两边都在 2 万到 5 万、5 万到 15 万之间跳 |
| io.walk-mt（微基准） | 2474 | 2257 | 噪声 |
| proc.thread、sys.futex（微基准） | | | CV 25% 到 60%，读不出差别 |

采纳：确定性的计数明显变好，真实负载 mt.node 小幅变快，没有真实负载变慢。

## 没做的，和建议

- **引擎的锁顺序是 node 里最大的锁问题（不在这一项里，交给引擎）。** `x86_shadow_lock` 每次进引擎都先拿 `mm` 读侧再排引擎互斥锁，拿着读锁等互斥锁造成上面的护航：引擎等 `mm` 约 3 线程·秒每次运行，引擎互斥锁本身又占 Mt.java 宿主 futex 的约 92%。建议：命中已有块的查找只拿引擎锁（或无锁），只有真要读 guest 代码翻译时才拿 `mm` 读侧（先放引擎锁、按 `mm` → 引擎的顺序重拿，或在引擎锁下 trylock）。做完后应重新量 `mm` 的写者持有时间，那时它才是主要的等待来源。
- **读写锁的策略**（写者优先、放锁唤醒全部）在护航下放大了等待；自旋对 30 µs 以上的写者持有帮助不大。护航消除之前改它没有依据，没有做。
- **交接（handoff，2026-12）。** 写者优先之外原来没有任何公平性：放锁的线程正在运行，立刻再拿就总能抢在它唤醒、还没被调度的等待者前面。check L 的 `shadow-mount-race` 在项目自己的 32 核 runner 上因此超时（main 上也间歇出现）：一个 guest 线程循环 mount/umount（我们的 umount 不等 RCU 宽限期，比 Linux 快两个数量级：本机 5000 轮里 worker 做了约 27 万次，原生 299 次），每次都改了挂载表，另一个线程的每次 open 都要拿 `files` 写侧，在繁忙的机器上一次也拿不到。在本机用 32 个忙循环压 4 个 CPU 能复现：main 的 worker 150 s 内一轮也没走完。现在锁字里有 `HANDOFF` 位（`host/posix/host_sync_host.h`）：等待者醒来发现锁又被拿走（读者：被写者拿走；被排在前面等的写者挡住不算），就设这一位，之后除它以外谁也拿不到（写者和新读者都不行），它拿到时清掉。这和 Linux mutex 第一次白醒就设 `MUTEX_FLAG_HANDOFF` 一样。持有者不会反过来等它（锁按一个顺序拿，读者不重入），所以不会死锁。同样压力下现在 300 s 走完 4500 轮，余下的慢是 broker 往返在争 CPU，不是锁。代价：mt.io、mt.io-file、mt.io-pingpong、mt.io-blocked 4 线程，main 与交接交替各 4 次的中位数，对原生的比值分别为 21.1×→21.9×、10.5×→10.2×、1.26×→1.18×、13.4×→13.4×，都在噪声内（本机 4 CPU 的容器，Linux 6.18 x86-64）。第一版有一个丢失唤醒：抢占声明的比较交换失败后，等待者拿着刷新过的锁字直接去睡，而那时锁可能已经空了；`tests/core/test_rwlock.c` 的混合读写循环当场挂住，修正后声明失败一律重新判断。该测试现在还逐步构造交接（`handoff`）：对旧锁它永远等不到声明。Darwin 用同一份代码，只编译过。
- **被声明挡住的读者（2026-12）。** 等锁的读者拿到它声明的锁时清掉 `HANDOFF`，但被这个声明挡住、已经睡下的其他读者没有人叫：它们只在读者数归零时才被唤醒，而几个线程交错地反复读（每个文件系统调用都拿一次读侧）可以一直不归零。现在声明的读者进来时，若没有写者在等，就把它们叫醒，一起进。`test_rwlock` 的 `readers_behind_a_claim` 要三个读者同时在里面才放：旧锁上每次都永远卡住，新锁上通过。Darwin 用同一份代码，只编译过。
- **mmap 匿名映射是 ALL**（多拿一把 `signals`），madvise 是 MMW（Linux 的 MADV_DONTNEED 只拿读锁）：数据里都不显著，没有改。
- **FD 类拿 `files` 写侧**：read、write、epoll、socket 在同一进程里互相排队，睡后还要重拿。这两个负载里它们很少（node 不到 1% 的系统调用），但 Electron 类桌面程序的线程间 IPC 正是这些调用，加入那类样本（jsc_mt.js 或桌面程序）后应先量它。已做了读写和 socket 收发这一部分，见下一节"FD 类调用"。
- 测量时看到 main 上已有、与本项无关的失败：`tests/linux/run.sh` 的 shadow-escape（段错误）、shadow-proc-fdinfo（`lstat fdinfo`），基线 worker 一样失败；check A（布局）、B/G（macOS 头文件）、E 的 test_scope、test_snapshot 在基线上也失败。

## FD 类调用：同一进程的描述符 I/O 不再互相排队

### 事实

**拿哪把锁、拿多久。** read、write、readv、writev、pread、pwrite、lseek、send*、recv*、epoll、poll、select、socket 等都是 FD 类：`run_syscall`（`core/syscall.c`）在派发前拿 `files` 的写侧，worker 在 `kernel_syscall_exit` 之后放，整个调用都持有。

**阻塞期间不持锁。** 会睡的地方都经 `kernel_block_begin` 放下这个调用拿的全部锁，醒来经 `kernel_block_end` 重拿：宿主文件的阻塞读写（`host/posix/host_file.c` 的 block 钩子）、AF_UNIX 的 `wait_for`（`kernel_block_hooks`）、管道和 FIFO、eventfd、epoll_wait、poll。证据是新用例 mt.io-blocked：一个线程整段睡在空管道的 read 上，另一个线程在自己的 socketpair 上做 write 加 read，基线上每次 917 ns，与单线程 mt.io 的 1056 ns 相同（同一时段量），睡着的读者挡不住别人。睡着的调用只持有对它那个打开文件的引用。

**代价在不睡的调用上。** 每个 FD 类调用都要独占 `files`，持有时间只有微秒级，但几个线程同时做 I/O 时，写者优先、放锁唤醒全部的读写锁（futex）变成护航：每次调用都可能在锁上睡一次再被唤醒。基线上 mt.io（每个线程一对自己的 socketpair，不睡）2 个线程时每线程每次 10.5 µs，是单线程的 11 倍，两个线程合计的吞吐只有单线程的 18%；4 个线程每次 10.4 µs；每次 0.37 到 0.41 次自愿上下文切换、6 µs CPU（旋转和唤醒）。mt.io-file（每个线程在自己的普通文件上 pwrite 加 pread，宿主内核做事，runtime 里本该什么都不共享）4 个线程每次 9.4 µs，宿主 futex 每次 8.1 次（strace 计数）。两对线程在 socketpair 上来回传一个字节（mt.io-pingpong）每个往返 71 µs，原生 23 µs。也就是说，多线程 IPC 的吞吐上限被这把锁定死在比单线程还低的水平。

### 改了什么

1. **`63b9906` mt.io 用例**（`tests/perf/mtio.c`，`bench.py` 的 mt.io、mt.io-1t、mt.io-file、mt.io-file-1t、mt.io-blocked、mt.io-pingpong，README 已登记）。
2. **`cb0f5d1` 读写类拿 `files` 读侧。** 新的锁类别 `KSYS_LOCK_FILE`：读侧，和 PATH 类、FILE 类并行。它不解析路径，所以挂着不 concurrent 的文件系统（overlay 等）时不会像 PATH 类那样整体降级为 FD。调用开头经 `guest_fd_use`（Linux 的 fdget）取一次文件引用，之后不再按 fd 号查找，所以另一个线程的 close、dup2 不会把文件换掉，被关闭的文件在进行中的调用结束前不会释放（最后一个引用可能在这次调用里放）；文件不是 `KernelFileOps.concurrent` 时返回 `KERNEL_RESTART_EXCLUSIVE`，在做任何事之前改按 FD 重跑。位置语义按 Linux 的 f_pos_lock：新的 `KernelFileOps.atomic_position`（每个描述只问一次）让 runtime 自己分几步移动位置的文件在 read、write、lseek 上持描述的位置锁：宿主普通文件和目录、tmpfs 文件、kernfs 生成的文件；Windows 磁盘文件的 pread、pwrite 会挪动句柄指针再放回，也要持锁。管道、socket、终端不持，两个读可以同时睡。顺带删掉了各宿主早已不用的 `rw`、`readv`、`writev` 入口和只传 fd 号的 pread 路径（90-known-defects 的旧缺陷），`note_drained` 也改为持引用。
3. **`7a24d4e` socket 收发加入 FILE 类；AF_UNIX、FIFO、管道、eventfd、timerfd 设为 concurrent。** 这些对象本来就跨进程并发，状态都在各自的锁下。进程锁实际还替它们保护着的东西改为有主：`Instance.description_files`（进程对每个共享描述的包装）变成 `GuestDescriptionFiles`，条目在自旋锁下，查找只对引用计数还没归零的包装加引用（`guest_file_try_retain`），收到 SCM_RIGHTS 时"找到或新建包装"在 adopt 锁下一步完成，避免两个包装共用进程唯一的 hold；收 SCM_RIGHTS 先检查写 fd 号的地方再安装（与 Linux 的 scm_detach_fds 相同），不再装了再关；`epoll_new` 往注册表链表里加时拿遍历者的锁。互联网 socket 仍按 FD 重跑（见"剩下的"）。
4. **`8aa2e3d` AF_UNIX 内部的两处排队。** 去掉进程锁之后，排队落到 socket 内部（gdb 抽样）：每次收发结束都调 `kernel_wake_notify`，其 fan-out 在进程唯一的互斥锁下遍历所有 watch。watch 链表改为读写锁，fan-out 读、watch/unwatch/中继写，每个 watch 的已见计数用原子交换。`end()` 每次操作为了看一个几乎总是空的待释放链表而第二次拿实例级的 unix 区域锁，改为放锁前先看。

### 数字

本容器 4 核、共享，`mtio -b 300`，每格一次（与交替重复的波动相比差别很大，方向确定），strace 的宿主 futex 次数来自另一次同参数的运行。基线是 origin/main（`11e54d3`），新版是 `8aa2e3d`。

| 用例 | 原生 ns/op | 基线 ns/op | 新版 ns/op | 自愿切换/op 基线 → 新版 | 宿主 futex/op 基线 → 新版 |
| --- | --- | --- | --- | --- | --- |
| mt.io 1 线程 | 544 | 947 | 886 | 0 → 0 | 0 → 0 |
| mt.io 2 线程 | 484 | 10465 | 3616 | 0.41 → 0 | 0.51 → 0 |
| mt.io 4 线程 | 524 | 10350 | 6568 | 0.37 → 0.001 | 0.14 → 0.001 |
| mt.io-file 1 线程 | 351 | 999 | 1001 | 0 → 0 | 0.02 → 0.01 |
| mt.io-file 4 线程 | 383 | 9364 | 1941 | 0.35 → 0 | 8.1 → 0.04 |
| mt.io-blocked（3 个工作线程加 1 个睡着的） | 504 | 6104 | 4255 | 0.21 → 0 | 0.04 → 0 |
| mt.io-pingpong（2 对，ns/往返） | 23179 | 71353 | 26262 | 4.15 → 2.10 | 19.0 → 15.5 |

300 ms 内的总操作数：mt.io 4 线程 11.6 万 → 18.3 万（单线程 33.9 万），mt.io-file 4 线程 12.8 万 → 61.9 万（单线程 30.0 万，4.8 倍），pingpong 8400 → 22900 个往返（原生 25900）。分步看：只做第 2 步时 mt.io-file 4 线程已到 1753 ns，但 socket 的读写要重跑反而更慢（mt.io 4 线程 18 µs）；第 3 步之后是 10.2 µs（排队转到 unix 内部）；第 4 步之后 6.6 µs。mt.io 4 线程仍是单线程的 7 倍：剩下的是 AF_UNIX 的实例级区域锁（gdb 抽样里多数线程在 `kernel_ptable_lock_word`），见下。

真实负载：node_mt.js（宿主 node 22，直接在 worker 上跑）基线和新版交替各 5 次，稳态 155 到 185 ms 对 164 到 189 ms，在噪声之内；它每次运行只有约 1000 次 read、450 次 write，这一项对它没有影响。jsc 不在这个容器里，没有跑。

### 验证

构建 Linux worker；core 单元测试（失败的只有基线上就失败的 test_scope、test_snapshot）；`tests/linux/run.sh` 全部（失败的只有基线上就失败的 shadow-escape 四项和 shadow-proc-fdinfo，其余 shared 45 项、shadow 92 项通过，含 smoke 的 epoll、eventfd、poll、select、unix、tty、fork、spawn、net）；Go 的 app.go-preempt 3 次、app.go-stress（GOMAXPROCS 2 和 4）各 1 次直接在 worker 上跑都过；node_mt.js 冒烟过；Windows x64 和 Windows ARM64 worker 能编译（`build_windows.sh`；Windows x64 也是 `KERNEL_LOCKS_FINE`，`windows_file_ops` 的位置规则已一并给出）。

### 剩下的

- **互联网 socket 仍按 FD 重跑。** 未发布（没有 fork、epoll、SCM_RIGHTS 过）的 socket 的 `local_state`、SOCKS5 握手和 DNS 中继状态只靠进程锁；发布发生在调用中途时，另一个线程会放掉一把自己没拿到的锁；accept 安装新 fd 后又按 fd 号查回去填字段。要做的是每个包装一把锁（并进 `socket_state_lock`，发布与否都拿）、accept 先填好包装再 `guest_fd_add`、close 保留显式的最终关闭（SO_LINGER），再设 concurrent。约 200 行，集中在 `core/net/socket.c`。
- **epoll、poll、select 仍是 FD。** 事件循环的等待在睡前、醒后都要独占 `files`。本地 epoll 的 watch 链表、watch 字段、按 `watch_count` 分配的数组、不持引用的 `EpollWatch.file`、registry 的 `sleeping` 链表 都只靠进程锁；`kernel_poll_fds` 用文件不取引用。要做的是每个 `KernelEpoll` 一把互斥锁（在锁下复制 watch 并用 `guest_file_try_retain` 取引用，放锁后再 poll）。这是 Electron 类负载的下一项。
- **FIFO、eventfd 各自是实例级的一把锁。** AF_UNIX 已按端点分锁（下一节）；FIFO、eventfd 还是每次操作拿实例的一把锁，要做的同样是按队列、按事件分锁，区域锁只管表。
- **共享缓存行。** 每次调用的 `guest_fd_use` 拿描述符表的自旋锁，`files` 读侧也是一个共享计数：mt.io-file 4 线程每次 1.9 µs，单线程 1.0 µs（原生都是 0.38）。可以做无锁查找（条目已是原子发布，描述的释放要推迟到静止点）和按 CPU 的读者计数。
- ioctl、ftruncate、fsync、fallocate、flock、connect、accept、bind、listen 仍是 FD；ioctl 可以先把 FIONREAD、TCGETS、TIOCGWINSZ、FIONBIO 放进 FILE 类（FIOASYNC 改 `GuestFileAsync`，要留在 FD）。

## AF_UNIX 按端点加锁

### 事实

上一节之后，mt.io 4 线程（4 对互不相干的 socketpair）仍是原生的 16 倍，单线程只有 2 倍。gdb 抽样（抓 worker 进程所有线程的栈，8 次）里多数线程停在三处：每次收发都拿的实例级 `KernelUnixArea.lock`；每次收发结束的 `kernel_wake_notify` 在唯一一把 watch 读写锁上的共享读计数；以及进程表里"有多少线程在锁内"那一个计数（`local_locks_held`），每次进出系统调用都改它。三处都是 4 个 CPU 争同一条缓存行，和谁拿锁、拿多久无关。mt.io-file（4 线程 pread/pwrite 同一个文件）另有两项每次调用的开销：检查读写权限时向宿主 `fcntl(F_GETFL)`，以及每次 `malloc`/`free` 一块中转缓冲（musl 的分配器是一把全局锁）。

### 改了什么

1. **三级锁。** 区域锁只管结构（端点表、名字、连接与断开、监听队列、SCM_RIGHTS 与 GC、释放）；每个端点一把锁（`KernelTransportEndpoint.lock`，端点的第一个字段）管它的接收队列、错误和收发要查的字段；消息和块的空闲池一把锁（`pool_lock`），在最里层。慢路径（带权限、带地址、非流式、连接中）照旧在区域锁下，进来的端点用 `kernel_transport_grab` 按需拿锁，任意顺序也不会死锁：区域锁是独占的，数据路径除了池锁不等别的。
2. **数据路径。** 已连接的 AF_UNIX 流 socket、不带 SCM_RIGHTS 的 send 和 recv 不拿区域锁，一次只拿一个端点的锁：发送先在自己的端点下查状态和对端，`kernel_transport_switch` 换到对端的锁，再核对对端仍连着自己（槽位的类型和代、`peer`、`SHUT_RD`），才入队；接收在自己的端点下读。遇到带权限的消息、要释放的发送者等需要结构的情况，返回 `UNIX_SLOW`，按原路在区域锁下重来，已读的字节保留。`sent`、`charged` 是原子量；对端关闭后的最后一次退款与释放之间用 seq_cst 配对，数据路径不释放，推迟给下一个持区域锁的操作（`op->reap`）。名字在 `kind` 上以 release 发布，读发送者地址时 acquire。
3. **池前的备用。** 只拆了区域锁之后池锁成了新热点，所以每个端点留最多 4 个消息和块（`spare_messages`、`spare_chunks`），取和还都在端点锁下；池空时 `reclaim_spares` 对每个端点 try-lock 收回。
4. **等待的超时和低水位按需取。** `SO_RCVTIMEO`/`SO_SNDTIMEO` 原来每次收发前先在区域锁下读一次，`SO_RCVLOWAT` 每次接收前用 getsockopt 读一次；现在超时在第一次 `EAGAIN` 之后才读（`kernel_transport_wait` 的 timeout 为 NULL），低水位随每次读的结果带回（`KernelUnixReceived.low_water`）。
5. **wake 的 watch 链表分 16 条。** `KernelWake` 按点的地址分到 16 把缓存行对齐的读写锁（`KERNEL_WAKE_STRIPES`），watch、unwatch 和本地通知只拿自己那条；fan-out 按序拿齐所有条带。
6. **锁内线程计数分 32 格。** `local_locks_held` 改为 32 个缓存行对齐的计数，线程第一次用时轮到一格（`own_stripe`），只有最外层的锁才计数；退出时数所有格。
7. **pread/pwrite。** 打开文件描述的读写模式和 O_PATH 一旦打开就不变（Linux 的 `f_mode`），第一次需要时向资源要一次，缓存在描述上（`guest_file_access`），`kernel_file_positioned_error` 不再每次问宿主；O_APPEND、O_NONBLOCK 会变，仍每次取。中转缓冲用任务自带的传输缓冲（`kernel_transfer_take`）。

### 数字

本容器 4 核 Intel Xeon 2.30GHz（共享），Linux 6.18。`mtio -b 1000`，原生与各 worker 交替 5 轮，取中位数，列为原生的倍数。基线是 origin/main（`b90edb9`）。

| 用例 | 原生 ns/op | 基线 | 1+4 | +2+3 | +5 | +6 | +7（全部） |
| --- | --- | --- | --- | --- | --- | --- | --- |
| mt.io 4 线程 | 565–609 | 16.4–17.0× | 9.7× | 5.1× | 5.1× | 4.0–4.9× | 5.8× |
| mt.io-blocked（3 工作 + 1 睡着） | 559–669 | 7.7–8.1× | 6.1× | 4.8× | 4.7× | 4.1–4.8× | 5.3× |
| mt.io-file 4 线程 | 421–439 | 8.0–8.8× | 8.7× | 10.1× | 8.1× | 8.2–9.1× | 5.7× |
| mt.io-pingpong（ns/往返） | 25503–29405 | 1.1–1.3× | 1.1× | 1.2× | 1.2× | 1.2–1.3× | 1.4× |
| mt.io 1 线程 | 572–586 | 2.1× | 1.6× | 2.2× | 1.7× | 1.7–2.2× | 1.7× |
| mt.io-file 1 线程 | 426–432 | 3.1× | 3.9× | 5.3× | 3.2× | 2.9–3.8× | 2.2× |

区间是两次各 5 轮的交替运行（第 1 次：基线到 +6；第 2 次：基线、+6、全部）。同一个 worker 两次之间差到 20%（mt.io 4 线程 +6 是 4.0× 和 4.9×），所以 +6 与 +7 之间 mt.io 的差别在噪声里，+7 不碰 socket。单线程的格子噪声更大。方向确定的是：mt.io 4 线程从 16 倍到 4 到 6 倍，mt.io-blocked 从 8 倍到 4 到 5 倍，mt.io-file 4 线程从 8 倍到 5.7 倍，单线程 1.7 倍、2.2 倍。

### 验证

`test_unix` 加了 `check_data_path`：两条流各一个写线程、一个读线程，各 20 万个编号字节，另一个线程同时 poll、查 OUTQ、改 SNDBUF、新建 socketpair、发 700 字节、关掉发送者再收，结束时核对顺序、退款为 0、每个消息和块都回到空闲池。它在 ASan+UBSan 和 gcc 的 TSan 下通过（TSan 0 条）。检查 A、E、J、L、U（guard 1177、root guard 390）、B、C、D、G 通过；macOS、Windows 只编译、链接，没有运行。

### 剩下的

- 抽样里剩下的是宿主自己的 pread/pwrite、翻译代码进出系统调用（`x86_shadow_host_syscall`、`linux_host_call_done`）和每次收发结束的 `kernel_wake_notify`，没有再看到一把锁上的排队。
- 带 SCM_RIGHTS、SOCK_DGRAM/SEQPACKET、带地址的 sendto 仍走区域锁。数据报可以同样走端点锁，前提是名字查找改成无锁读（名字已是 release 发布）。
- 保存快照时每个 socket 在区域锁下经 `kernel_transport_open` 打开自己的端点，也就拿了它的端点锁，读队列时不会与对端的数据路径交错；fork 不复制区域（它是实例的共享内存）。

## Electron：事件等待的惊群

### 怎么量的

真实桌面负载：Electron 33（npm 的 `electron` 包）的一个小应用（窗口、DOM、canvas 动画、JS 计算、渲染进程到主进程的 `ipcRenderer.invoke` 往返，各段自己计时），`--no-sandbox --disable-gpu`，X 用 Xvfb 的 TCP 端口（guest 经网关 `10.0.2.2` 连宿主环回；AF_UNIX 是实例自己的，连不到宿主的 `/tmp/.X11-unix`）。整次的 CPU 和自愿切换从 `getrusage(RUSAGE_CHILDREN)` 取；按线程的 CPU 和切换从 `/proc/PID/task/TID/stat`、`status` 在退出前取。guest 的线程名透传到宿主线程之后（`bce14bf`，`HostThread.named`），这些数字直接按 `Chrome_IOThread`、`ThreadPoolServiceThread` 这类名字分开。

### 发现

整次运行原生墙钟 1.9 s、CPU 0.45 s、自愿切换 7 千次；vmia 墙钟 6.0 s、CPU 10.4 s（sys 4.6 s）、自愿切换 41 万次。按线程看，本该睡着的线程（`Bluez D-Bus thread`、`CacheThread_BlockFile`、`ThreadPoolServiceThread`、几十个事件循环线程）5 秒里各醒 1.5 万到 3 万次，每次只是读空自己的唤醒管道、重拿进程锁、重扫 watch，然后再睡。

原因：实例里所有共享 epoll 的等待者都订阅同一个"有变化"点 `KernelSharedEvents.changed`，而任何一个 AF_UNIX 收发（`unix.c` 的 `end()`）、FIFO 读写、eventfd 变化、宿主文件就绪变化都通知它。只有 `EPOLLEXCLUSIVE` 的 watch 有按源的精确唤醒。于是每条 IPC 消息都叫醒实例里每一个事件循环线程，代价是消息数乘以等待线程数；Electron 几个进程、几十个事件循环线程，正好放大成上面的数。它和翻译无关，也不是低频的。

### 改了什么

把 `EPOLLEXCLUSIVE` 的"源 → 订阅它的 epoll"链表推广到所有共享 watch（`core/event/shared_events.h` 的 `KernelEpollSourceList`）：

- 每个共享 watch 加入它的源的链表：eventfd、timerfd 是事件记录的 `watchers`，FIFO 是队列的 `fifo_sources`，AF_UNIX 是端点的 `unix_sources`（按端点下标和代，`kernel_unix_ref_endpoint`），宿主文件是 `host_sources`（按 `host_ready` 的下标和代）。删 watch、MOD、源的槽位被重用时都摘下或作废。
- 源的就绪上升时（`source_notify`），只唤醒 watch 它、关心这个方向的那些 epoll 自己的唤醒点：eventfd 和 timerfd 在 `event_notify`，FIFO 在 `kernel_shared_epoll_fifo_changed`，AF_UNIX 在 `end()` 按端点回调（`KernelUnix.epoll_changed`），宿主文件在 `host_ready.c` 的采样、`input`、管道容量变化处。`EPOLLEXCLUSIVE` 的"只交给一个"语义保留在同一条链表上（`selective`）。
- 嵌套的 epoll 也是源：一个 epoll 被唤醒时（`wake_epoll`，含它自己的 `epoll_ctl`），沿它的链表再唤醒外层，最多 4 层（Linux 的 EP_MAX_NESTS）。内层进程内 watch 的变化外层看不到，仍由外层每 5 ms 的重查兜底（`shared_epoll_readable`），和以前一样。Electron 里这很常见：Node 集成把 libuv 的 epoll fd 挂进 Chromium 消息循环的 epoll。
- `epoll_wait` 的 watch 全在链表上时，只等自己 epoll 的唤醒点，不再订阅 `changed`；有不在链表上的 watch 时照旧订阅。全局通知仍然发，给 poll 等还在广播模式的等待者。

改动都在 core，Linux、Windows、macOS worker 共用，没有宿主代码。

### 数字

同一台机器，改动前后交替（`rus.py`，Electron 整次运行）：

| | 原生 | 改前 | 源链表（`3277558`） | 加上嵌套 epoll |
| --- | --- | --- | --- | --- |
| 自愿切换 | 0.7 万 | 41.3 万 | 8.1–8.3 万 | 4.4–4.7 万（−89%） |
| sys CPU | 0.15 s | 4.6 s | 1.65–1.75 s | 1.25 s |
| CPU 合计 | 0.45 s | 10.4 s | 6.3–6.6 s | 5.45 s |
| 墙钟 | 1.9 s | 6.0 s | 4.6–4.8 s | 4.25 s |
| IPC 2000 次往返 | 263 ms | 2592 ms | 1322–1468 ms | 926–1017 ms |
| 页面加载完 | 155 ms | 974 ms | 895 ms | 867–904 ms |

第一步之后还剩每个进程一个事件循环线程每秒被叫醒约 1600 次：调试打印显示它的 epoll 只 watch 了另一个 epoll，也就是上面的嵌套，于是接上嵌套。之后按线程看，排在前面的都是真正在干活的线程（浏览器主线程、`Chrome_IOThread`、渲染进程的 IO 线程、合成器），唤醒次数和收发的消息量相称。剩下的差距在每条消息本身的代价上：一次 IPC 往返要经过 AF_UNIX 的实例锁、几次跨进程唤醒（门铃加中继线程）和重拿进程锁。

## 测试

构建；core 单元测试（除上面基线就失败的两个）；`tests/linux/run.sh`（smoke 里的 pi-futex、robust-mutex 三项、kick、execve-threads、fork 相关都过，失败只有上面列的基线失败和已知时有时无的 signal-sigchld）；Go 的 app.go-preempt 3 次、app.go-stress（GOMAXPROCS 2 和 4）5 次直接在 worker 上跑都过；Windows x64、Windows ARM64 worker 能链接（check C、D）。
