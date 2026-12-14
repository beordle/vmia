# 定时器：core 的进程定时器

目的：`setitimer`、`getitimer`、`alarm` 和 POSIX 定时器（`timer_create`、`timer_settime`、`timer_gettime`、`timer_getoverrun`、`timer_delete`）在 Linux、Windows、macOS 的 worker 上由 core 的同一份实现回答，语义按 Linux（`kernel/time/itimer.c`、`kernel/time/posix-timers.c`）。宿主只提供一个原语：在本进程里起一个不跑 guest 代码的线程。

## 1. 改之前

| 调用 | Linux worker | Windows x64 | macOS |
| --- | --- | --- | --- |
| `setitimer`、`getitimer`（`ITIMER_REAL`） | 宿主的 `setitimer`：宿主内核给 worker 发 `SIGALRM`，worker 再转给 guest（`host/posix/interval_timer.c`） | 宿主的 timer-queue 定时器（`host/win32/interval_timer.c`） | 宿主的 `setitimer` |
| `ITIMER_VIRTUAL`、`ITIMER_PROF` | `ENOSYS` | `ENOSYS` | 宿主的 `setitimer` |
| `alarm` | 宿主的 `setitimer` | 同上 | 同 Linux |
| `timer_create` 一族 | 没有（`ENOSYS`） | 没有 | 没有 |

这一步之后，上表前两行和最后一行都由 core 回答（第 2、3 节），三个 worker 相同；`ITIMER_VIRTUAL`、`ITIMER_PROF` 仍是 `ENOSYS`（2.5），macOS 原来借宿主 `setitimer` 的这两种也随之没有了，等第二步。

改之前的问题：

- 每个宿主各做一份（`KernelRealItimer` 回调），语义在 core、时钟在宿主内核；
- 借宿主内核的定时器，状态在宿主进程里，core 看不见：exec 换 worker 时（Windows 每次 exec、各宿主 vfork 之后的 exec，`core/task/exec_record.h`）丢失，而 Linux 的 `ITIMER_REAL` 跨 exec 保留；
- vfork 子进程和父进程共用一个宿主进程，宿主的定时器只能有一份（Linux worker 只好让子进程的 `setitimer` 答 `ENOSYS`）；
- POSIX 定时器一个都没有。LTP 的 `alarm*`、`getitimer*`、`setitimer*`、`timer_*` 记为预期失败；glibc 的 `timer_create(SIGEV_THREAD)`、Python 的 `signal.setitimer`、各种测试框架的超时都依赖它们。

## 2. 模型

### 2.1 归属

定时器是**进程**的（Linux 的 `signal_struct`）：

- `KernelProcess.timers`（`core/task/timer.h` 的 `KernelTimers`），第一次用到时分配；
- 一个进程最多 `KERNEL_TIMERS_MAX` 个 POSIX 定时器（编号 0 起，按 Linux 从小到大取空位），外加三个 itimer 的槽位（`ITIMER_REAL`、`ITIMER_VIRTUAL`、`ITIMER_PROF`）；
- 不放实例共享内存：别的进程看不到也改不了一个进程的定时器，Linux 也没有这种接口；
- 不放 broker：broker 不持有 guest 状态（13-broker.md），而且定时器到点要打断的是本进程的线程，本进程自己做最直接。

每个定时器：

| 字段 | 含义 |
| --- | --- |
| `clock` | `CLOCK_REALTIME`、`MONOTONIC`、`BOOTTIME`（`*_ALARM` 当作同名时钟）；itimer：`ITIMER_REAL` 是 `MONOTONIC` 上的相对时间 |
| `expires` | 下次到期，该时钟上的纳秒；0 为未启动 |
| `interval` | 周期，0 为一次性 |
| `notify` | `SIGEV_SIGNAL`、`SIGEV_NONE`、`SIGEV_THREAD_ID`（glibc 和 musl 的 `SIGEV_THREAD` 在用户态用它实现，内核看不到 `SIGEV_THREAD`） |
| `signo`、`value`、`tid` | 发什么信号，`si_value`，`SIGEV_THREAD_ID` 的线程 |
| `queued` | 它的信号已投递、还没被取走 |
| `overrun`、`last_overrun` | 信号未被取走期间又到期的次数；最近一次取走时的值（`timer_getoverrun`） |

### 2.2 定时器线程

每个有定时器启动着的进程，有一个 core 的定时器线程（`timer_main`），由宿主的新原语起：

```c
// HostThread.start: runs run(argument) on a new host thread of this process, which takes no guest
// signal and runs no guest code; it ends by returning. 0, or a negative Linux errno.
int (*start)(void (*run)(void *argument), void *argument);
```

线程在进程的定时器锁（`KernelTimers.lock`，一个 `KernelMutex`）下，用 `kernel_cond_wait_ns` 睡到最早的到期时间：

- `MONOTONIC`、`BOOTTIME`：直接按 `kernel_clock_monotonic_ns` 换算；
- `REALTIME` 的绝对时间：实时时钟会被调（宿主的 NTP），睡的时长最多 `kernel_clock_recheck_deadline_ns` 的上限（100 ms），醒来再看，和 `clock_nanosleep` 一样。

设置、删除定时器的系统调用改完表就 `kernel_cond_signal` 叫醒它重算。线程第一次有定时器启动时才起；进程结束（`kernel_timers_release`）时置停止标志、叫醒、等它退出。

**M:1 下没有线程。**进程由 M:1 调度器运行时（`KernelProcess.sched`，`36-scheduler.md`），驱动定时器的是调度器时间队列里的一个条目（`KernelTimers.due`）：设置定时器的系统调用把条目放在"现在"，条目在两个时间片之间触发，投递到期的信号，再按最早的到期时间把自己放回队列；没有在跑的定时器就不放回。到期计算和投递（`post_due_locked`：`expire_locked` 加 `post_all`）是两种模型共用的同一份，差别只在怎么等：线程用 `kernel_cond_wait_ns` 睡，条目由调度器在空闲时把最近的截止时间交给宿主的 `idle`。选哪种由进程有没有调度器决定，即由宿主的能力决定（`kernel_sched_model`），不是两份语义。一个进程里的 fork 子进程沿用父进程的调度器（`kernel_process_fork_state`）。进程内的子进程结束时（`kernel_inprocess_end`）`kernel_timers_end` 停下驱动并释放 `KernelTimers`，两种模型都一样。

到期：

1. 在锁内算出这次到期要发的信号（目标、siginfo），更新 `expires`（周期定时器跳过已错过的周期，把错过的次数加进 `overrun`，与 Linux 的 `hrtimer_forward` 相同）；
2. 放锁，取 `KSYS_LOCK_SIGNAL`（线程有一个只属于它的 `KernelTask`，`process` 指向本进程，与 Linux worker 的 SIGIO 监视线程一样），投递，放锁。

每个定时器有一个设置代数（`Timer.arming`）：`timer_create`、`timer_settime`、`setitimer`、`timer_delete`、exec 各加一。第 2 步在定时器锁下核对代数再投递，所以在第 1 步和第 2 步之间被停止、重设或删除的定时器不会再投递；Linux 在定时器自己的锁下投递，没有这个间隙。POSIX 定时器的信号带着代数（siginfo 的内部字段 `timer_arming`，对应 Linux 的 `si_sys_private`）。取信号时（`kernel_timer_taken`：信号递送、`sigtimedwait`、读 signalfd），代数不是定时器当前的就丢弃再取下一个。和 Linux 6.18 一样：重设或删除之后，旧信号仍出现在 `sigpending` 里，但没人取得到。

投递在 core 里完成（`kernel_signal_post`），不经宿主的 `send_signal`：信号是本进程内核产生的，和 `SIGCHLD`（`kernel_signal_post_child`）一样由 core 挑接收线程——进程级的给第一个不屏蔽它的线程，都屏蔽就给第一个；`SIGEV_THREAD_ID` 给那个线程，线程已不在则丢弃。打断线程用已有的 `HostThread.interrupt`。

### 2.3 信号和溢出

- `ITIMER_REAL`：`SIGALRM`，`si_code` 为 `SI_KERNEL`；标准信号，已挂起时再发会合并，不必另记。
- POSIX 定时器：`si_code` `SI_TIMER`，`si_timerid`、`si_overrun`、`si_value`。已投递未取走时再到期不再投递，只加 `overrun`（实时信号否则会排队多个，Linux 不这样）。
- 取走信号的两处（`sys_signal.c` 的出队，`signalfd.c` 的读取）对 `SI_TIMER` 的信号调用 `kernel_timer_taken`：按 `si_timerid` 找到定时器，先把定时器线程还没看到的到期按时钟补进 `overrun`（周期定时器前进到现在之后的第一次到期，和 Linux 取走信号时 `common_hrtimer_rearm` 的 `hrtimer_forward` 一样），再把 `overrun` 填进 `si_overrun` 和 `last_overrun`，清零 `overrun` 和 `queued`。所以 `si_overrun` 只看时钟，不看定时器线程什么时候被调度到：以前全靠定时器线程每个周期醒一次去数，负载高时它醒得晚，取走时数少了（`smoke.c` 的 `posix-timer-overrun`，1 ms 的定时器等 60 ms，要求多于 10 次，在 CI 的 K 里失败过）。定时器已删或已重设（`timer_settime` 会清 `queued`），按 Linux 照样交出信号。

### 2.4 进程的生命周期

| 事件 | Linux 的行为 | 做法 |
| --- | --- | --- |
| `fork` | 子进程没有定时器 | 宿主的 fork 复制了内存（Linux worker）：`kernel_timers_forked` 清空，线程不存在了；新开进程的宿主（Windows）本来就是空的 |
| vfork 子进程 | 独立的进程（`CLONE_VM` 而无 `CLONE_THREAD`），开始时没有定时器，可以自己设，`execve` 时 `ITIMER_REAL` 保留，退出时全部删除 | 子进程有自己的 `KernelProcess`，也就有自己的 `KernelTimers`，和父进程互不影响。它的定时器线程跑在借用的宿主进程（父进程的）里，信号经 `kernel_signal_post` 投给子进程、打断它借用的线程。父进程收回线程时（`kernel_vfork_join`）由 `kernel_timers_end` 停下定时器线程并等它结束、释放 `KernelTimers`：等待期间放开调用者的锁（`kernel_block_begin`），因为定时器线程可能正等这些锁来投递。子进程成为宿主进程时（`kernel_vfork_become`）`kernel_timers_move` 把它的定时器交给新宿主进程的 `KernelProcess`（宿主 fork 后没有线程，有在跑的就重新起一个），链上外层的和其他线程的 vfork 子进程的副本由 `kernel_timers_forget` 释放。`execve` 走交接记录时 `ITIMER_REAL` 随记录走；Linux worker 退回到宿主 fork 再原地 exec 时，宿主 fork 按 fork 语义清了定时器（`kernel_signal_on_fork`），所以 worker 在 fork 前导出、`become_child_process` 后导入（与交接记录同一对函数）。guest 测试 smoke.c `timers-vfork`、`timers-vfork-signal`、`timers-vfork-exit` |
| `execve` | `ITIMER_REAL` 保留（剩余时间和周期），POSIX 定时器删除，`ITIMER_VIRTUAL`、`ITIMER_PROF` 保留 | `kernel_timers_on_exec` 删 POSIX 定时器；换 worker 的 exec 把 itimer 的剩余时间和周期写进交接记录（`HANDOFF_PROCESS`），新 worker 重新启动它们 |
| 退出 | 全部删除 | `kernel_timers_release`；宿主进程还在的进程内子进程再 `kernel_timers_end` 释放（M:1 下从时间队列取下条目） |
| 快照 | — | 暂不记录（见第 4 节） |

### 2.5 CPU 时间定时器

`ITIMER_VIRTUAL`（用户态 CPU 时间）、`ITIMER_PROF`（用户态加内核态）、`CLOCK_PROCESS_CPUTIME_ID` 和 `CLOCK_THREAD_CPUTIME_ID` 的 POSIX 定时器，按进程或线程消耗的 CPU 时间到期。宿主内核不会在 CPU 时间到点时通知别的线程，所以靠采样：

- 宿主原语 `HostProc.cpu_time(process, tid, which, &ns)`：进程（`tid` 0）或线程的用户态、用户态加内核态 CPU 时间（Linux `clock_gettime` 的 CPU 时钟或 `/proc`，Windows `GetProcessTimes`/`GetThreadTimes`，macOS `proc_pid_rusage`/`thread_info`）；
- 定时器线程按"最早可能到期"的墙钟时间醒来：剩余 CPU 时间除以进程的线程数（CPU 时间最快以这个速度增长），醒来采样，没到就再算；下限 1 ms，避免空转；
- 精度是采样粒度（毫秒级），Linux 的是时钟节拍（4 ms 左右），程序能接受的误差相当。

这一部分是第二步：第一步先做墙钟时间的定时器，CPU 时钟的 `timer_create` 和 `ITIMER_VIRTUAL`、`ITIMER_PROF` 在第二步之前答 `EINVAL`（`timer_create`）和 `ENOSYS`（`setitimer`、`getitimer`）。`CLOCK_MONOTONIC_RAW`、`CLOCK_REALTIME_COARSE`、`CLOCK_MONOTONIC_COARSE` 在 Linux 上没有定时器，`timer_create` 答 `EOPNOTSUPP`，和原生相同。

## 3. 系统调用

| 调用 | 编号（x86-64 / aarch64） | 锁 | 说明 |
| --- | --- | --- | --- |
| `getitimer` | 36 / 102 | `MMR` | 剩余时间和周期，微秒向上取整（Linux 的 `ns_to_timeval` 对正的剩余时间至少给 1 微秒） |
| `setitimer` | 38 / 103 | `MMR` | 旧值同 `getitimer`；`it_value` 为 0 停止；`it_interval` 规整到微秒 |
| `alarm` | 37 / — | `MMR` | `setitimer(ITIMER_REAL)` 的秒数形式，返回值按 Linux `alarm_setitimer` 取整 |
| `timer_create` | 222 / 107 | `SIGNAL` | `sevp` 为空时 `SIGEV_SIGNAL`、`SIGALRM`、`si_value` 为编号；`SIGEV_THREAD_ID` 的线程须是本进程的，否则 `EINVAL` |
| `timer_settime` | 223 / 110 | `SIGNAL` | `TIMER_ABSTIME`；旧值；清 `queued` 和 `overrun`；旧设置投递的信号在取出时丢弃 |
| `timer_gettime` | 224 / 108 | `SIGNAL` | 剩余时间（已过期的一次性定时器为 0） |
| `timer_getoverrun` | 225 / 109 | `SIGNAL` | `last_overrun`，上限 `DELAYTIMER_MAX`（`INT_MAX`） |
| `timer_delete` | 226 / 111 | `SIGNAL` | 已投递的信号留在队列里（`sigpending` 看得到），取出时丢弃，按 Linux |

各宿主原来的 `GUEST_ITIMER` 操作、`KernelRealItimer` 和它的实现（`host/posix/interval_timer.c`、`host/win32/interval_timer.c`）删除：core 直接回答。`getrusage`、`times` 仍按宿主的用量（`GuestHost.usage`）在 core 回答，不变。

## 4. 不在这次的

- 快照里的定时器（`ITIMER_REAL` 的剩余时间、POSIX 定时器表）。现在的快照不记，恢复后没有定时器；要加一个快照段。
- `timerfd` 不动：它已经在 core（`core/event/epoll.c`），按读取和等待时取当前时间计算，不需要线程。
- `CLOCK_*_ALARM` 不唤醒挂起的机器（宿主不会为 guest 唤醒）。

## 5. 测试

- `tests/linux/smoke.c`：`ITIMER_REAL` 的周期和取整、`alarm`、POSIX 定时器的信号与 `si_*` 字段、`SIGEV_THREAD_ID`、`SIGEV_NONE`、绝对时间、溢出计数、`timer_delete` 后不再到期、fork 子进程没有定时器、exec 后 `ITIMER_REAL` 仍在（原生、Linux worker、wine 下的 Windows worker 都跑）。
- LTP 的 `alarm*`、`getitimer02`、`setitimer02`、`timer_*` 在 Linux worker 和 wine 下的 Windows worker 上都通过，已从预期失败里移出；`getitimer01`、`setitimer01` 只剩 `ITIMER_VIRTUAL`、`ITIMER_PROF` 的部分（2.5），`timer_create02` 要读内核 `.config`。
- macOS 只交叉编译（检查 B、G），没有运行。
