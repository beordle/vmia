# M:1 与 M:N 调度器

目的：34-wasm.md 第 7.3 节的最后一件公共部分。宿主不能阻塞线程时（没有跨源隔离的浏览器，第 2 节），一个进程的全部 guest 线程跑在一个宿主线程上（M:1，第 6 节），由 core 的调度器轮流运行。停下的系统调用（`core/event/park.h`，第 7.3.1 节）和停在安全点的线程（`kernel_signal_hold`，35-exec-phases.md 第 4 节）已经不在 C 栈上等；这里补上"等的时候谁来跑、什么时候回来"。

分层（用户定的规则）：**Linux 的语义和调度策略都在 core**；宿主只给原语（"阻塞等宿主 I/O 或到时"）和能力（"能不能阻塞""有没有共享内存"）。core 按能力选模型，所以浏览器只有一个 worker，页面隔离不隔离只是能力不同。

调度实现在 `core/sched/sched.{h,c}`。单线程和多线程回归分别在 `tests/core/test_sched.c` 和 `tests/core/test_sched_mn.c`。

## 1. 按能力选模型

| 能力（`KernelSchedCaps`） | 模型（`kernel_sched_model`） | 谁 |
| --- | --- | --- |
| `can_block` | 1:1（`KERNEL_SCHED_IN_PLACE`）：每个 guest 线程一个宿主线程，停下就地等（`kernel_park_wait`） | 每线程独占宿主线程的原生引擎 |
| 不能阻塞 | M:1（`KERNEL_SCHED_M_TO_1`）：本调度器 | 普通网页、微信 iOS |

- 分叉只有一处：分发器（`core/syscall.c` 的 `run_call`）遇到 `KERNEL_PARK` 时看 `KernelTask.sched`。为 NULL 就照旧 `kernel_park_wait` 就地等；不为 NULL 就放掉锁、记下 `park.away`，把 `KERNEL_PARK` 原样返回给宿主。宿主结束这个线程的时间片；调度器之后再让它跑时，宿主把**同一个系统调用**再调一次，`run_call` 拿锁后由 `kernel_park_resume` 做 settle，然后整条重做。和 1:1 的"等完 settle 再重做"是同一个顺序，只是中间隔着别的线程的时间片。
- 1:1 引擎的 `KernelTask.sched` 为 NULL。
- Darwin HV 显式使用 M:N。多个 worker 共享一个调度器，通过同一把锁维护运行队列、等待索引和时间队列。执行 guest 时释放调度锁。主线程和克隆线程遵循同一套调度规则。

## 2. 线程的状态

| 状态 | 怎么进来 | 等的是什么（都在 task 里，不在 C 栈上） | 什么让它回到运行队列 |
| --- | --- | --- | --- |
| **可运行**（`RUNNABLE`） | 新加入；时间片用完（`KERNEL_SLICE_YIELD`）；被唤醒 | — | — |
| **停在调用上**（`PARKED`） | 系统调用返回 `KERNEL_PARK`（`KERNEL_SLICE_PARKED`） | `KernelPark`：`waits`（队列上的 waiter）、`natives`（宿主资源）、`word`/`word_seen`、`deadline_ns` | waiter 的 blocker 被 signal；字变了；到时；进程的 `signal_events` 变了；线程被标记 `exiting` |
| **停在安全点**（`HELD`） | `kernel_signal_hold` 返回 1（`KERNEL_SLICE_HELD`） | `KernelHoldWait`：`word`/`seen`、`deadline_ns` | 字变了（`signal_events`：解冻、SIGCONT、SIGKILL）；到时（再打断还没停下的线程） |
| **等启动**（execve） | 是"停在调用上"的特例，不另设状态 | execve 的 B 阶段：`signal_events`，10 ms 截止（`kernel_park_hold_word_killable`）；vfork 子进程等宿主起新进程：`signal_events`（`kernel_park_hold_word_uninterruptible`，宿主完成时 `kernel_exec_started` 让它变） | 同上 |

- **早醒无害，晚醒不行。**被唤醒的线程只是把调用或安全点的询问再做一次：条件不满足就再停下（第 7.3.1 节"无论被什么唤醒都整条重做"）。所以调度器的判定（`ready`）可以宽：任何可能相关的变化都算。宽的代价是一次重做，窄的代价是丢唤醒。
- **信号不靠宿主的 `interrupt`。**`kernel_signal_post` 每次挂上信号都让进程的 `signal_events` 变一次（`signals_changed`），冻结、`exiting` 也一样。线程停下时记下 `signal_events`（`signals_seen`），变了就醒。不可递送的信号（被阻塞的）也会叫醒它一次，重做时 `kernel_park_hold` 看不到可递送的信号，就再停下。
- **为什么不用回调把线程直接挂回运行队列**：`KernelThreadBlocker` 有 `wake_cb`，但字等待没有回调（字在实例的共享内存里，别的进程也会改），信号也只改字。调度器在每一步开头把等待的线程扫一遍（O(等待的线程数)，一个进程的线程数），比三种回调各接一遍简单，也不会漏。以后线程很多时再给 blocker 加回调、只扫字等待。
- **锁**：时间片只在 1:1 线程会放掉锁或带着空锁睡的地方结束。停在调用上时 `run_call` 已经放掉了锁；停在安全点时 `kernel_signal_hold` 拿了 SIGNAL 一类的锁，调度器用 `kernel_block_begin` 放掉、`kernel_block_end` 在再问之前拿回，和 1:1 的 `HostThread.wait_signal` 一样。所以调度器在两个时间片之间运行时，没有线程持有内核锁。`kernel_block_begin` 同时让 `/proc` 里显示 S，perf 记一次上下文切换，和 1:1 一样。

## 3. 运行队列和时间队列

- **运行队列**：用得最少的先跑，和 Linux 的公平调度一样。每一步取队首跑一个时间片（`KernelSchedRun`，worker 实现）；时间片结束时按结果放回队列、放进等待表，或者移除（`KERNEL_SLICE_GONE`：线程已经 `kernel_task_unlink`）。
  - **时间片和一轮是两回事。**时间片多长由 worker 定（翻译代码里的回边计数，34-wasm 第 6.2 节；wasm 上约 0.1 ms），它只是调度器看一眼的机会：定时器、信号、被唤醒的线程。一**轮**是 3 ms（`TURN_NS`，Linux 在几个 CPU 的机器上的 `base_slice`）：时间片用完而一轮没完的线程留在队首，接着跑。原来每个时间片都换线程，两个都有活干的线程每秒互相切换几千次，花在切换上的时间和干活差不多。
  - **排队的依据**是 `KernelSchedThread.virtual_ns`：线程用掉的 CPU 时间，一轮结束时记账（`turn_ns`）。借出 worker 的同步等待（`lent`）不算。
  - **被唤醒的线程**先于正在干活的：它睡着时没用 CPU，但至多落后一轮（`push_runnable_locked`），所以能打断别人的一轮，又不能一直霸占。声音、输入、一问一答的服务进程（wineserver）靠它在一个时间片内得到响应。
  - **没事可干的线程让出整轮**（`kernel_sched_give_up`）：`sched_yield`，以及带 `PAUSE`/`YIELD` 的或只读内存的自旋循环（编译出的代码烧掉燃料时在 `IrWasmContext.spun` 记一笔，worker 转告调度器）。一个宿主线程上，它等的那个线程只有在它让开之后才能动，所以它排到此刻所有可跑的线程之后。只看"时间片提前用完"不够：燃料在 `PAUSE` 那块烧掉，退出却在后面某个普通的块里，调度器会以为它在干活，让它转满一轮。
- **时间队列**（`KernelSchedTimer`，按截止时间排序的链表）：停下线程的 `deadline_ns`（调用自己的超时、`KICK_AGAIN_NS` 的再打断、`CLOCK_REALTIME` 睡眠的复查点），以及内核自己的定时器。到时的条目在两个时间片之间触发。进程的定时器（`core/task/timer.c`，31-timers 第 2.2 节）在 1:1 下是 `HostThread.start` 开的一个宿主线程，M:1 下（`KernelProcess.sched` 不为空）是时间队列的一个条目（`KernelTimers.due`）：设置定时器时放在"现在"，触发时投递到期的信号，再按最早的到期时间放回。到期和投递是两种模型共用的一份代码，只有"怎么等"不同。
- **字监视**（`KernelSchedWatch`）：内核自己的、在 1:1 下由一个宿主线程睡在某个字上的东西，M:1 下变成"字不再是 `seen` 时在两个时间片之间触发一次"。现在只有一个：实例的中继（`core/event/wake.c` 的 relay，等门铃的 `ring`；`kernel_wake_use_sched`）。别的进程排给这个宿主进程的信号（进程内 fork 出来的子进程退出时给父进程的 `SIGCHLD`、`kill`）就是经它交到各进程手里的（`kernel_process_set_relay`）。中继的 service 要求定时再跑时，另放一个时间队列条目。
- **一步**（`kernel_sched_step`）的顺序：触发到时的条目 → 触发字变了的监视 → 看冻结是否完成（完成回调可能解冻）→ 检查待处理的信号桶和被动等待项，就绪的放进运行队列 → 跑队首。顺序不能换：前三件事都会让线程就绪，放在扫描之后，这一步就会以为没有可跑的线程而去空闲，没有截止时间时永远等下去。没有可跑的线程、却有监视的字在这一步里又变了（一个回调改了另一个监视的字）时，交给宿主的截止时间是"只看一眼"。

## 4. 空闲：一个宿主原语

```c
// 等宿主：natives 里某个宿主资源就绪（宿主 signal 那一项的 blocker）、宿主完成了某件要告诉 core 的事
// （signal 一个 blocker，kernel_exec_started），或者到单调时钟 deadline_ns（< 0：没有；已过：只看一眼）。
void (*idle)(void *context, const KernelSchedNative *natives, size_t count, int64_t deadline_ns);
```

- 宿主原语只有这一个。`natives` 是所有停在调用上、带宿主资源的线程的 `KernelPark.natives`，每项带要 signal 的 blocker。宿主资源就绪的通知和其他唤醒走同一条路：signal blocker，下一步扫到。
- 1:1 宿主上这些资源由 `wait_native`（`KernelHostPollOps`）就地等；M:1 下从不调用它，资源交给 `idle`。
- 有线程可跑时也要看宿主：每 32 个时间片调一次 `idle(…, 现在)`（只看一眼），宿主借机送进完成的 I/O。
- 能阻塞的嵌入方（wasmtime、Node 的同步 I/O、测试）用 `kernel_sched_run`：没有可跑的就 `idle(最近的截止时间)`。浏览器的事件循环不能阻塞：嵌入方自己循环调 `kernel_sched_step`（经 worker 的 `instance_step`，`core/instance/launch.h`），返回 0 时带着截止时间和 `kernel_sched_natives` 回到 JS（`setTimeout`、I/O 完成的回调里再进来）。两种嵌入方跑的是同一个调度器。
- 所有线程都在等、既没有截止时间也没有宿主资源：guest 程序死锁了，和 Linux 上一样永远等。

## 5. 冻结由调度器发起（35-exec-phases.md 第 5 节）

```c
void kernel_sched_freeze(KernelSched *sched, KernelProcess *process,
                         void (*frozen)(void *context, KernelProcess *process), void *context);
```

- 嵌入方在两个时间片之间请求快照（比如一个时间队列条目，或 JS 的回调）。`kernel_sched_freeze` 调 `kernel_signal_freeze_begin`：设 `freezing`、打断各线程、让 `signal_events` 变一次，然后返回，不等。原生的 `kernel_signal_freeze` 是同一个 `stop_threads` 加等待，等待留给有控制线程的宿主。
- 之后调度器照常运行：停在调用上的线程被字的变化叫醒，重做时 `kernel_park_hold` 看到冻结（算作可递送的信号）返回 `EINTR`，系统调用像被没有处理函数的信号打断一样重启；在 guest 代码里的线程到下一个安全点。它们都停在 `kernel_signal_hold`。停住的线程不再被跑（它们等的字不变），所以"只跑还没停下的线程"是自然的结果，不需要单独的过滤。
- 每一步开头用 `kernel_signal_frozen`（和原生共用的 `others_stopped`）看是否全部停住；是就调 `frozen`。这时每个线程的寄存器在 `task->regs` 里，没有线程持有锁，快照里没有停在系统调用中间的线程，和原生一样不需要把 park 的状态写进快照。`frozen` 拍快照，然后 `kernel_signal_thaw`（或结束进程）。
- 拍快照本身（`kernel_snapshot_capture`）今天要一个控制线程的 task 来拿锁；M:1 下由谁充当，留给 M5。

## 6. worker 要做的

worker 实现 `KernelSchedRun`：把一个线程跑一个时间片，按 1:1 线程会做的顺序：

1. 线程停在调用上（上一个时间片返回了 `KERNEL_SLICE_PARKED`）：再调同一个系统调用。返回 `KERNEL_PARK` 就再返回 `PARKED`。
2. 否则这是一个安全点：`kernel_signal_hold(task, regs, &thread->hold)`，返回 1 就返回 `HELD`；`task->exiting` 就结束线程。然后接着跑 guest 代码，直到时间片用完（`YIELD`）或遇到系统调用。
3. 系统调用返回之后问一次 `kernel_task_take_yield`：guest 调了 `sched_yield`，就在返回处结束时间片（`YIELD`）。`sched_yield` 在有调度器的线程上（`KernelTask.sched` 不为空）不让出宿主线程（那样 M:1 下什么也没让出），只记下 `KernelTask.yield_slice`；worker 不问也不要紧，调度器在时间片结束时把它清掉。1:1 的线程照旧 `host_thread_yield`。wasm 的两个 worker、esp32 的 worker 和 Darwin 的 HV 引擎都问（HV 原先在 worker 里认调用号 124，现在不认号）。
3. 系统调用照常：`kernel_syscall_exit`、`kernel_lock_release`；结束线程时先 `kernel_task_unlink`（这会叫醒等它的 execve），返回 `GONE`。

线程的 guest 状态（寄存器、翻译引擎的线程状态）都在 worker 自己的线程记录里，`KernelSchedThread` 嵌在其中。clone 不再开宿主线程，而是 `kernel_sched_add`。

## 7. 现状和留下的

已做：
- `core/sched/sched.{h,c}`：能力、模型选择、运行队列、时间队列、字监视、等待表的判定、`idle`、冻结。
- 内核自己的线程在 M:1 下都是调度器的条目：进程的定时器（`core/task/timer.c`，时间队列），实例的中继（`core/event/wake.c`，字监视）。原生宿主（1:1）照旧各开一个宿主线程，共用同一份到期、投递和中继的代码。
- 分发器的分叉（`core/syscall.c`，`KernelTask.sched`、`KernelPark.away`、`kernel_park_resume`）；`kernel_signal_freeze_begin`、`kernel_signal_frozen`（`core/task/sys_signal.c`）。
- `tests/core/test_sched.c`：一个宿主线程上的多个模拟线程，系统调用经真的分发器（`linux_x86_64_syscall`）。宿主的就地等待（`HostThread.wait_signal`、`wait_native`）一被调用测试就失败。覆盖：管道式等待被写者唤醒；futex 等待被 `FUTEX_WAKE` 唤醒（字没变）；`nanosleep` 和 futex 超时由时间队列结束；宿主资源由 `idle` 完成；信号让停着的等待以 `EINTR` 结束；调度器发起冻结，停着的调用以 `EINTR` 结束后重做，三个线程都停在安全点，`frozen` 恰好一次，解冻后全部完成；execve 停下，等在 guest 代码里、futex 里、管道里的线程结束后完成，它们的 waiter 一个不剩。所有线程都在等的 30 ms 里只有 `idle` 睡，时间片数有上限（没有空转）。定时器：`setitimer` 的 `SIGALRM` 以 `EINTR` 结束 `pause`；周期 5 ms 的 POSIX 定时器的信号被 `sigtimedwait` 连取三次（`si_code` 为 `SI_TIMER`）；删掉之后不再来，条目触发一次后离开队列；进程结束后时间队列里没有它的条目；整个过程没有宿主线程（测试的宿主没有 `HostThread.start`）。字监视：字变了才触发，只触发一次。

留下的：
- 第一个用它的 worker：`worker/wasm_x86_64.c`（34-wasm 第 13.1 节）。时间片是解释器的块数（一片最多 4096 块），`KernelSchedCaps` 全为零，`idle` 为空：没有可跑的线程时 `kernel_sched_step` 返回，worker 的 `instance_step` 把截止时间交回嵌入方（`runtime/embed/js/vmia.mjs` 用 `setTimeout` 等，标准输入到了就再进来），不调 `kernel_sched_run`。一片的结果是 `GONE` 时，调度器在 `run` 返回之后还要读线程的记录，所以 worker 把线程记在一张表里，等这一步结束再释放。
- **M2 剩下的**：x87（34-wasm 第 13.1 节第 1 项）；`sendfile`、`splice` 写满了的管道还在窗口外就地等。
- **M4**：浏览器的 `idle` 是 JS 的事件循环，宿主资源是异步请求（`natives` 的含义从"可读可写"变成"请求已完成"）；宿主文件上的阻塞进入停下的窗口。宿主套接字已经拆开（06-hosts 6.1），主要的等待（`accept`、`connect`、`send`、还没收到字节的 `recv`）停在宿主 socket 的就绪上，交给调度器的 `natives`；浏览器里由中继的后端把它们变成请求。
- **窗口外的等待**在 M:1 下仍会就地等（34-wasm 第 7.2 节"现状"的清单：宿主 TCP/UDP 剩下的几处、宿主锁、经暂存缓冲读到一半的 `read`）。wasm 的 `host_sync` 在锁被争用、条件变量被等待时立即停下并说明原因，所以这些地方在 M:1 下是响亮的失败，不是死锁。
- **ptrace 停止**已拆成停前、停后两段（35 第 4 节）：停住的线程经 `kernel_signal_hold` 交回一个 `trace->wake` 上的字等待，调度器和别的停住的线程一样处理。
- **Linux worker 的 `--debug` M:1 模式没有做**：它的引擎每个 guest 线程占一个宿主线程，`LinuxEngine.resume` 不返回，抢占靠宿主信号，TLS（FS 基址）按宿主线程设。要做 M:1，引擎要能"跑一个时间片后返回"、在一个宿主线程上换 guest 线程的引擎状态，clone 不开宿主线程，再加上窗口外就地等的地方会让整个进程卡住。这些正是 M2 的 wasm worker 要做的事，先在 Linux 引擎上做一遍不划算。

### Linux 为什么仍是 1:1

场景是一台机器上几千个空闲的实例。用 Codex 0.180.0 的空会话在 Linux x86-64 上测（2026-12-31）：

- 每个实例约 37 个宿主线程，原生 Codex 是 25 个。一个睡着的线程占内核约 24 KB。换成 M:N，每个实例至多省约 2 MB，是它总内存（约 90 MB）的 2%。
- 机器上多两万个睡着的线程，不改变 futex 唤醒的延迟（582 到 591 ns，没有它们时 583 ns）。
- 先到的是宿主对线程数的限制，不是内存：`kernel.pid_max` 可能只有 32768，约 880 个实例。到了限制，guest 按 Linux 的语义得到 `EAGAIN`，vmia 在标准错误上说一次是哪些限制（`host/linux/spawn_limit.h`）。它不读这些限制的当前值：关进系统调用过滤器的 worker 不能打开文件，内核也不说是哪一个拒绝的，容器里还看不到上层 cgroup 的。它也不在启动时预估，因为限制由所有实例共用。

另一个办法也量过，没有采用：futex 等待满 1 秒后，把分发栈里栈指针以下的页还给宿主（`MADV_DONTNEED`）。每个 Codex 实例少约 1 MB 匿名内存（48.8、48.0 MB 变成 47.7、47.0 MB），闲置线程的唤醒中位数从约 36 us 变成约 45 us，每次长等待还多醒一次。收益和 M:N 一样小，不值得多一条等待路径。

什么时候重新考虑：一个实例有上千个线程，或者线程切换占了明显的 CPU。

### 同步等待与 HV 并发上限

普通可重入的阻塞调用继续使用 park。已经向 FUSE 守护进程发布请求的同步调用保留当前 C 栈，在释放系统调用锁后通过 `kernel_sched_lend_worker` 让出执行名额。线程仍在 running_list 上，可以被 kick，冻结和退出也必须等它离开本次调用。同一时间片无论重试几次只让出一次。

实现该接口的宿主将并行度限制为 `running - lent < parallelism`，按需补充宿主线程。同步调用结束时，HV 在下一条用户态指令之前交还时间片，调度器同时减去 running 和 lent。宿主栈池有上限，Darwin HV 最多保留 32 个 worker，最多 16 个并发执行 guest 指令。未设置并行度的后端沿用原来的调度规则。单 vCPU 的 FUSE bind 回归要求调用者和服务者能在同一池内完成请求。

### 等待通知和线程组退出

普通 park 的 blocker 直接指向拥有它的调度线程。生产者用 release 发布 signaled，离开 blocker 锁后回调。回调在调度锁下检查线程仍处于 PARKED，且本次等待已经就绪，才摘掉等待项和超时并加入运行队列。相同事件重复到达不会重复排队。若事件发生在登记期间，线程仍处于 RUNNING，停下时在同一把调度锁下复查已发布的状态。线程内嵌的超时也在锁内处理，防止旧的超时在下一次 park 中生效。独立的内核定时器仍在锁外调用。

信号路径不能拿调度锁。生产者递增 signal_events 后，用一个 64 位原子位图标明进程所在的桶。调度线程领取待处理的位，只检查这些桶内各自的信号代数和退出状态。哈希冲突只增加检查次数。字等待、HELD 和没有回调或信号通知的后端保留被动检查链表。原生 I/O 等待单独登记在 `native_waits`。具备直接唤醒能力的 I/O 等待不会在每次调度时被扫描。poller 在借用原生等待数组时标记持有者，归还时在调度锁下解除标记并复查已到的事件、信号和超时，避免其他 worker 在借用结束前重用数组。缺少回调的等待可同时登记在两条链表。借出或归还执行名额时仍要考虑有无可运行的任务。

共享管道在实例内按管道槽保存唤醒点。读写端、fork 和转交的描述符按同一槽订阅。槽复用时保留原子计数和订阅位，新 watch 从当前计数开始。数据到达、空间释放、调整容量和最后一端关闭都定向通知。共享 epoll 仍检查对象代数。事件唤醒只允许重新检查条件，返回值由再次执行的系统调用决定。

共享 futex 的记录跨多次 park 保留，本地等待项每次 settle 都会摘掉。中继可能在两次 park 之间清理空队列的订阅。每次 park 都先加入本地队列，再订阅通知，最后锁住记录当前所在的桶复查唤醒状态。早到的唤醒由记录保存，晚到的唤醒通过订阅送达。复查过程中若发生 requeue，按记录的新桶重试。

HV 的信号中继持有 `KSYS_LOCK_SIGNAL` 遍历线程组。另一个 vCPU 看到退出标记后，必须取得同一组锁才能摘链并递减存活线程数。否则摘链清空 `next_task` 会提前截断遍历，后面的线程可能一直停在 futex 上。最后一个线程在释放锁后执行进程清理。

### 宿主轮询和实例内连接

`poll`、`pselect6` 和 `epoll_wait` 建立原生等待时，从套接字当前的传输端取得句柄并保存到等待副本。仅使用实例内传输的 TCP 流没有宿主描述符，POSIX 的 `poll` 忽略其负数 FD。它仍在实例队列上订阅，读写、关闭和超时都能结束等待。原生 HV 的空闲循环和 POSIX 阻塞等待共用 `host_events_wait_entry`，按打开文件描述获取包装文件的 FD，并转换 PRI、RDNORM 和 WRNORM 等事件。

检查 I 的 `hv_sched_wake 32 64 native` 让休眠者同时监听门控管道和套接字，在执行 64 次独立管道往返后关闭写端。1 和 4 个 vCPU 下每个等待者都须收到管道的 HUP，套接字不能误报就绪。可分别用 `hv_sched_wake 0 64`、`hv_sched_wake 192 64` 和 `hv_sched_wake 192 64 native` 比较轻载、管道和原生描述符等待。计时只覆盖往返阶段。只记录调用线程时，`--record-tid 1` 缩小观测开销，无法同时还原另一端的生产者。

检查 I 的 `hv_poll_local` 在宿主标准输入为 EOF 时等待一个没有数据的本地 TCP 流，再验证数据可读。修复前一次 80 ms 的等待产生超过一万次重试，修复后统一跟踪只记录一次定时器唤醒。可以对照 `sched.ready` 的 `reason`、`wait` 和 `duration_ns` 检查重试来源。

### M:N 的 CPU 时间和执行预算

Darwin HV 为每次调度提供当前 pthread 的句柄。core 在进程 CPU 锁下保存当次的起始用户态和系统态计数，归还 worker 前将差值累加到客体线程，并撤销句柄。读取运行中的线程时加上未结算的差值，休眠中的线程只读累计值。退出时在摘链的同一临界区把用量并入进程的已结束线程总量。线程 CPU 时钟、进程 CPU 时钟、getrusage、times 和 perf task-clock 共享这份记账。用户态和系统态划分沿用宿主采样精度，不能据此计算客体 EL0 的指令执行时长。

HV 的 4 ms 虚拟定时器提供检查时机。若宿主抢占导致实际 CPU 用量仍有余量，core 在检查信号、冻结、借出的执行名额、字变化及最近期限后给出可继续运行的预算。到期事件先处理。未取得有效 CPU 增量时交还时间片，避免无法计时的后端无限续期。主动让出、阻塞和外部 kick 按原路径处理。睡眠超时仍使用客体单调时钟。

检查 I 的 hv_sched_clock 用单 vCPU 验证阻塞者没有收到另一个线程的 CPU 时间，并在该线程退出后复查进程总量。hv_sched_wake 用一对管道往返传输序号，同时保留一组无关读者，检查 I 的 test_recording.py 核对 1 和 4 个 vCPU 的定向通知。test_sched_mn 覆盖登记前通知、合并重复事件、信号、超时和剩余预算。此次回归在 Apple Silicon 原生 HV 上执行，未运行独立 Linux 宿主对照或 Windows 宿主测试。

### 限时钉住和 membarrier

`kernel_sched_pin_until` 把线程钉在一个 worker 上到某个时刻，之后任何 worker 都能跑它。给“这几次调用要用某个
worker 才有的东西”的宿主用（34-wasm 第 6.4 节）；没有期限的钉住不受影响。

`membarrier`（`core/task/membarrier.c`）要的是：调用返回时，别的线程都已经过了一次完整的屏障。命令、登记和错误码
在 core，屏障由宿主给（`HostThread.barriers` 说能给谁，`barrier` 去做）。有调度器的宿主用 `kernel_sched_barrier`：换
时间片时必经一把锁，也就必有一次完整的屏障，所以记下此刻正在跑的时间片，踢它们一脚，等它们都结束。等的时候
调用的线程停下（park），不占 worker。Linux 宿主用宿主自己的 `membarrier`。登记随快照保存，execve 时清掉。
`tests/linux/membarrier.c`：命令和错误码与原生比较，再用两个线程以 store buffering 检查屏障真的有效。
Windows 和 macOS 的实现写了，没有编译以外的验证。

### 让出了却没有人接手

`sched_yield` 和绕着 `PAUSE` 转的代码是在等别的线程。实例里有别的线程可跑时，让出就是换它来跑；一个也没有时，
调度器原来立刻又选中同一个线程，于是它一秒转上万圈，占满一个宿主 CPU，而它等的线程、画面的进程正缺 CPU。
真的机器上 `sched_yield` 会让给机器上别的程序，我们只在实例里让，等于没有让。

现在一个线程连续 4 次很短的时间片（不到 200 微秒）都这样让出、仍没有别人可跑时，它的 worker 在下一次之前先在
`sched->wakeup` 上睡 50 微秒，有可跑的线程就提前醒。只有别的线程正在跑时才睡：没有人在干活，就没有可等的。单 worker 的
宿主因此从不睡。`tests/core/test_sched_mn.c` 的 `check_rest`：旁边的线程干 100 毫秒的活时让出的次数有上限；没有人干活时
一万次让出不睡。代价：等的事情发生后最多晚 50 微秒加上宿主的定时器误差才看到。

## 一个线程、一个定时器何时可以释放（M:N，2026-12-31）

- `end_thread` 在离开 `live_threads` **之前**就把自己记进 `pending_gone`（两个 WASM worker 都是）。原来是放开内核锁之后、
  挂上 `worker.gone` 时才记：两步之间另一个 worker 上的最后一个线程结束，`let_go` 看见 `live_threads` 和 `pending_gone`
  都是零，就把进程释放了，这个线程随后写已经释放的 `WasmProcess`。只有多线程的进程会遇到。
- `fire_due_locked` 在锁外调用 `fire`，所以 `kernel_sched_timer_cancel` 返回时别的 worker 可能还在里面。要释放定时器的人用
  `kernel_sched_timer_end`：它等 `KernelSchedTimer.firing` 归零。到期的定时器一个一个取、一个一个调用，不再先串成一条
  链：出了队列的定时器随时可能被别的 worker 重新加入，链用的正是同一个 `next`。
- 测试：`tests/core/test_sched_mn.c`（`check_timer_end`，确定性的），`tests/wasm/killed_threads.c`（概率性的：四种结束的方式，
  带不带 `ITIMER_REAL`；修之前表现为挂住、trap 或「null function」），x86-64 和 AArch64 的多 worker 模块都跑。
- 没做的：`fire_moved_locked`（盯着一个字的 watch）还是先串成链再在锁外调用，`kernel_sched_watch_cancel` 也不等。现在只有
  整个实例共用的 relay 用它（`core/event/wake.c`），只有一个，随实例结束；每个进程各有一个时要照定时器的样子改。
- 宿主的内存（`vmia-mt.wasm`，V8）：一个线程让共享内存长大以后，别的线程要到下一次栈检查才知道。在那之前，`memory.fill`、
  `memory.copy`、`wait`、`notify` 和基线编译器的原子操作在新的那一段里 trap「memory access out of bounds」（在引擎外用 Node 22
  复现，100 次里 98 到 100 次；普通读写没有事）。别的线程给的地址总是经过一把锁拿到的，所以拿到锁的人先看内存长了没有
  （`host/nommu/host_sync_host.h`，`host_wasm_see_memory`）。在引擎里没有复现过：这是按 V8 的行为加的，不是某次崩溃查明的原因。
