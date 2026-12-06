# 多线程 JIT 负载里的进程锁和 futex（Linux worker）

目标：弄清多线程 JIT 程序（Java 线程池、node `worker_threads`，以后是 jsc 和 WebKit/Electron 类桌面程序）在 Linux x86-64 worker 上有多少时间花在 core 的锁、futex 唤醒和任务切换上，是哪些 guest 系统调用、哪把锁造成的，再按数据改 core。影子引擎（`engine/shadow/`）不在这一项里，它的锁只量不改。

## 现状

Linux worker 是 `KERNEL_LOCKS_FINE`（`core/event/kernel_lock.h`）：`mm`、`files` 两把读写锁（Linux 上是自己的 futex 读写锁，写者优先，放锁时唤醒所有睡着的人）加 `signals` 互斥锁。各类系统调用持的锁见 `core/syscall_table.c`：MMR 拿 `mm` 读侧；MMW（munmap、mprotect、madvise、brk）拿 `mm` 和 `files` 的写侧；mmap、clone、execve 是 ALL；PATH 拿 `files` 读侧；FD（read、write、epoll、socket）拿 `files` 写侧。会睡的调用在睡前放下全部锁，醒来再拿回（`kernel_block_begin`、`kernel_block_end`）。guest 的 futex 在 Linux worker 上直接是宿主的 futex（`worker/linux_x86_64.c` 的 `futex`），每次 guest futex 恰好一次宿主 futex，没有额外往返，也没有惊群。

引擎也用 `mm`：`x86_shadow_lock` 先拿 `mm` 读侧（宿主钩子 `lock_memory`），再拿引擎自己的互斥锁，每次查找落空进引擎都这样。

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
- **mmap 匿名映射是 ALL**（多拿一把 `signals`），madvise 是 MMW（Linux 的 MADV_DONTNEED 只拿读锁）：数据里都不显著，没有改。
- **FD 类拿 `files` 写侧**：read、write、epoll、socket 在同一进程里互相排队，睡后还要重拿。这两个负载里它们很少（node 不到 1% 的系统调用），但 Electron 类桌面程序的线程间 IPC 正是这些调用，加入那类样本（jsc_mt.js 或桌面程序）后应先量它。
- 测量时看到 main 上已有、与本项无关的失败：`tests/linux/run.sh` 的 shadow-escape（段错误）、shadow-proc-fdinfo（`lstat fdinfo`），基线 worker 一样失败；check A（布局）、B/G（macOS 头文件）、E 的 test_scope、test_snapshot 在基线上也失败。

## 测试

构建；core 单元测试（除上面基线就失败的两个）；`tests/linux/run.sh`（smoke 里的 pi-futex、robust-mutex 三项、kick、execve-threads、fork 相关都过，失败只有上面列的基线失败和已知时有时无的 signal-sigchld）；Go 的 app.go-preempt 3 次、app.go-stress（GOMAXPROCS 2 和 4）5 次直接在 worker 上跑都过；Windows x64、Windows ARM64 worker 能链接（check C、D）。
