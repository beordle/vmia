# 33. 任务观察层：系统调用要做的事，一个字说清

状态：进入字（seccomp、perf、`--trace`、ptrace）和返回字已做；生命周期事件、CPU 记账在后面。

## 1. 问题

core 里有好几样东西要"看着"一个线程的系统调用：seccomp 的过滤器、perf 的 tracepoint 和软件计数器、`--trace`，以后还有 ptrace（32-ptrace.md）。原来它们各管各的：

| | 每次系统调用的检查 |
| --- | --- |
| seccomp | 读 `task->seccomp` 指针（`run_checked`） |
| perf | 读全局 `kernel_perf_local.gate`，再读共享内存里的 `gate->tasks`，再读 `kernel_perf_local.views`；不为零时进冷路径，再按 `generation` 比对每任务列表 |
| `--trace` | 每次调用都经过 `linux_trace_syscall` 一层，读全局掩码 |

快路径（`core/syscall_fast.c`）的 `unwatched()` 要分别查这三样。perf 的开关是整个实例共用的：同一实例里**任何**任务被计数，所有进程的所有系统调用都要进冷路径再判断，getpid 从快路径的约 25 ns 变成约 139 ns（见第 4 节）。再加 ptrace 就是第四套。

Linux 早就把这件事统一了：5.11 起的 generic entry（`kernel/entry/common.c`）给每个任务一个 `syscall_work` 位字（`SYSCALL_WORK_SECCOMP`、`SYSCALL_WORK_SYSCALL_TRACEPOINT`、`SYSCALL_WORK_SYSCALL_TRACE`……），入口只读这一个字，非零才进慢路径，慢路径按固定顺序处理。这里照它做。

## 2. 结构

### 2.1 每线程一个工作字，放在进程表记录里

`KernelPidRecord.work`（`core/instance/process_table.h`）：线程的系统调用除了执行本身还要做什么，0 表示什么都不做。

- **为什么放在进程表里**：观察者常常在另一个宿主进程里（perf 计数另一个进程；以后 tracer 跟踪另一个进程）。进程表在实例的共享内存里，别的进程可以**同步**地改这个字：`perf_event_open` 返回之前目标线程就已经被标记，它的下一次系统调用一定会看到，和 Linux 的语义一样。如果字放在 `KernelTask` 里，跨进程只能按门铃异步通知，事件打开后的头几个系统调用可能漏掉。
- **线程怎么找到它**：`KernelTask.work` 指向自己记录里的字；没有进程表（单元测试）时指向自己的 `own_work`。线程加入进程（`kernel_task_link`、`kernel_task_alone`）或 tid 改变（`kernel_task_set_tid`：execve、fork、vfork 子进程进出、恢复快照）时重新绑定（`kernel_observe_bind`）。tid 的赋值因此都改走 `kernel_task_set_tid`。

### 2.2 谁可以写

| 位 | 含义 |
| --- | --- |
| `KERNEL_WORK_REFRESH` | 有东西变了，下一次系统调用重新算一遍 |
| `KERNEL_WORK_SECCOMP` | 有过滤器 |
| `KERNEL_WORK_PERF` | 有 perf 事件计数这个线程，或本进程映射着要回收的环 |
| `KERNEL_WORK_TRACE` | `--trace` 打开 |
| `KERNEL_WORK_PTRACE` | 有 tracer 跟踪这个线程（32-ptrace.md 第 5 节第 3 步） |
| `KERNEL_WORK_QUEUED` | 进程表里有发给本线程所在进程（或本线程）的信号等着取（`kernel_ptable_queue_signal`）；系统调用**返回**时取（见 2.4），进入时不用做什么 |

规则只有一条：**只有线程自己设、清 SECCOMP/PERF/TRACE/PTRACE；别人只能加 REFRESH**（`kernel_ptable_observe`、`kernel_observe_mark`）**和 QUEUED**（发信号的一方，在进程表的锁下；线程自己在返回时清）。线程在下一次系统调用时先清 REFRESH、再读各来源、再写回（`kernel_observe_refresh`）；期间别人加的 REFRESH 会保留，下次再算。这样没有丢更新的竞争，也不需要锁。新记录生来带 REFRESH（`KERNEL_PID_WORK_NEW`）。

谁加 REFRESH：

| 变化 | 标记谁 |
| --- | --- |
| perf 事件建立、释放（`publish`、`event_free`） | 实例里所有线程（`kernel_ptable_observe(table, 0)`）；事件的建立和释放很少，代价是每个线程多算一次 |
| 本进程开始或不再映射环（`views_changed`） | 本进程的线程 |
| seccomp 装过滤器（含 TSYNC 给兄弟线程） | 拿到过滤器的那个线程 |
| 线程加入进程、tid 改变 | 自己（`kernel_observe_bind`） |
| `prlimit` 改了别的进程的 `RLIMIT_NOFILE`（`prlimit_guest`） | 那个进程的线程（`kernel_ptable_observe(table, pid)`）。`prlimit` 还在目标的记录上做标记（`KERNEL_PID_NOFILE_CHANGED`），重算时第一个看到标记的线程取走它、按进程表的记录重设描述符表的软限制（`kernel_process_take_nofile`，`kernel_ptable_take_nofile_change`）；没有标记时重算不碰软限制，别的原因的重算（perf、新线程）因此不会改掉宿主自己定的（macOS 的 Darwin guest 的 4096 不在记录里）。那个进程在 `prlimit` 返回之后的下一次调用就用新限制分配描述符，和 Linux 下一次分配读 `rlimit()` 一样；还没取走标记时被拍摄的，写快照前自己取走（11-snapshot.md“进程表和身份”）；字在共享的进程表里，每个宿主都一样，WebAssembly 的 M:1 worker 也是（它没有中继请求要用的传输块）。已经在一次调用里等着的线程，这次调用仍用旧的软限制（Linux 的会用新的），见 03-files.md“描述符表有多大” |

### 2.3 入口和慢路径

```c
// core/syscall.c
if (__builtin_expect(kernel_observe_work(task) != 0, 0)) return run_observed(...);  // 冷路径
return run_syscall(...);  // 只执行调用本身
```

`run_observed` 按 Linux `syscall_trace_enter` / `syscall_exit_work` 的顺序：REFRESH 先重算；ptrace 的进入停止（`kernel_ptrace_syscall_enter`，tracer 改过的调用号要过过滤器）；seccomp 过滤（`SECCOMP_RET_TRACE` 的停止）；ptrace 的 `PTRACE_EVENT_EXIT`（`kernel_ptrace_syscall_run`，同 Linux 的 `do_exit` 在过滤器之后）；perf `sys_enter`；执行；perf `sys_exit`；`--trace` 打印。ptrace 的停止都不执行调用，返回路（返回字的 `KERNEL_EXIT_STATE`）停下后让 guest 重新执行这条 `syscall`；返回停止在返回路上，perf 之后。

`run_syscall` 不再含 seccomp 检查，也不再被 `linux_trace_syscall` 包一层；`syscall_fast.c` 的 `unwatched()` 变成读这一个字。`linux_trace_silent`、`kernel_perf_counted`、`run_gated` 删除。perf 的开关 `KernelPerfGate` 和每任务列表保留，只在慢路径里用（`kernel_perf_observes` 重建列表并回答"是否计数我"）。

### 2.4 返回字

返回路径原来每次都做全套：`kernel_syscall_exit` 计算可投递的信号、进 `deliver`、转发（`forward`）、检查 vfork 的父进程；worker 再调 `kernel_signal_park` 查冻结、job 停止和继续。快路径的 `quiet()` 也要查十来个字段。现在和 Linux 的 `TIF_SIGPENDING` 一样，用一个字说清（`KernelTask.exit_work`，`core/task/observe.h`）：

| 位 | 谁加 |
| --- | --- |
| `KERNEL_EXIT_SIGNAL` | 凡是为了信号去叫醒一个线程的地方（`sys_signal.c` 的 `interrupt`：投递、转发、job 停止、冻结、别的线程的 execve 结束它）；线程自己解除阻塞时（`kernel_signal_swap_mask`）；线程加入进程或 tid 改变时（`kernel_observe_bind`，比如恢复快照、execve 之后可能有挂起的信号） |
| `KERNEL_EXIT_STATE` | 线程自己的状态：要恢复的掩码（`sigsuspend`、`ppoll`），seccomp 陷阱，不能重启的调用（套接字超时），正在运行 vfork 子进程 |

还有一个进程级的字 `KernelProcess.exit_work`：信号发给进程、但没有选出接收线程时，由下一个返回的线程去看。

另一个进程发来的信号先排在进程表里（`kernel_ptable_queue_signal`），再按门铃让接收方宿主进程的 relay 线程取走、挂到线程上。relay 是异步的：发送方的 `kill`/`pidfd_send_signal` 返回后接着做的事（关掉管道、唤醒 futex）可能先到接收方，接收方的 `read` 读到 EOF 返回时信号还没挂上，处理函数就没在 `read` 返回之前运行。Linux 在 `kill` 返回前信号已经挂起，接收方从这次调用返回时一定先处理它。所以发送方在表锁下给可能接收它的线程记录的工作字加 `KERNEL_WORK_QUEUED`（发给线程的只加那个线程的，发给进程的加进程里每个线程的），接收线程返回时看到这一位（快路径多读一次自己的工作字），先清位，再拿 SIGNAL 锁按 relay 的做法取走本进程排着的信号（`kernel_signal_receive`），然后照常投递。relay 先取走了也没关系，取是在表锁下的。不论接收方和发送方是不是同一个宿主进程（窗口模式下 fork 出的子进程在同一个宿主进程里，管道是进程内的，唤醒更快），都走这一条。检查：`tests/linux/pidfd.c` 的 `send-before-eof`（200 轮，`kill` 和 `pidfd_send_signal` 交替），原生、普通模式、两种窗口都跑；改动前三种模式都稳定失败，原来的 `shadow-pidfd-window-chunked` 的 `send-received` 在负载下偶发失败（4 个 CPU 占满时约 1/50）也是它。没覆盖到的：vfork 子进程运行时，信号发给它的父进程，线程的工作字是子进程那条记录的，仍然等 relay。

- **规则**：这个字是线程自己的，所有写者都在它所在的宿主进程里（发信号的线程、信号处理函数、线程自己），所以不需要放进共享内存。写者只能加位。线程在慢路径一开始就用 `seq_cst` 的交换把字清零，然后再看这些位代表的状态。这样期间新加的位会留到下一次返回，不会丢。
- **快路径**：字为 0、调用不是被中断的（EINTR、ERESTARTNOINTR）时，`kernel_syscall_exit` 只写回返回值，然后返回 0，worker 就跳过 vfork 检查和 `kernel_signal_park`。字为 0 之后才到的信号，和以前一样靠 `HostThread.interrupt` 把线程踢到安全点；没有 interrupt 的宿主，在下一次系统调用返回时取走（那时字已经被加了位）。
- **原来全量路径掩盖的两处偏差，现在和 Linux 一致了**：
  - 线程离开进程时（`kernel_task_unlink`），原本可能选中它接收的进程级信号，交给能接收的其他线程（`kernel_signal_retarget`，即 Linux 的 `retarget_shared_pending`）；
  - 选接收线程（`kernel_signal_receiver`，定时器也用它）时，先选 pid 对应的那个线程，只要它不阻塞这个信号（Linux 的 `complete_signal`），而不是线程链表里最新的那个。

  以前每个线程的每次返回都去投递，选错了线程也有别的线程兜底；现在不再这样兜底。smoke.c 的 `thread-detached-exit` 暴露了这个问题：进程级的 SIGUSR1 选中了一个正在退出的分离线程，测试把处理函数改回默认之后信号才被投递，进程被杀。连跑 60 次 smoke 已不再出现。wine 下 smoke 的 `sigchld-once` 原来就偶发失败，改动前 2/2 失败，改动后 3/3 通过。
- `KernelTask.debug_stop_requested` 和 `HostThread.debug_stop` 是旧 ptrace 留下的，没有任何地方写或实现，已删除。

## 3. 后面的步骤

1. **ptrace**（已做，32-ptrace.md 第 5 节第 3 步）：跟踪状态和进入字在同一个进程表记录里，attach、`PTRACE_SYSCALL`、`INTERRUPT` 都是给 tracee 的字加位，tracee 在下一次系统调用或安全点停下。
2. **生命周期事件**：clone、exec、exit、信号投递、缺页、阻塞各一个入口，按固定顺序交给 perf、ptrace、CPU 记账。
3. **CPU 记账**：perf 的 task-clock、`ITIMER_VIRTUAL`/`ITIMER_PROF` 和 CPU 时钟定时器（31-timers.md 2.5）、`RLIMIT_CPU`、`getrusage`/`times` 共用一个采样器。

## 4. 测量

Linux x86-64 worker，同一台 4 核容器，三个版本交错运行：改动前（a58c3819）、进入字（b52149a7）、加上返回字。程序在 guest 里打开 `raw_syscalls:sys_enter` 和 `sys_exit`。getpid 取各轮最好的一次，pipe 往返取 3 轮的中位数。单位 ns/op：

| 场景 | getpid：改动前 / 进入字 / 返回字 | pipe 往返：改动前 / 进入字 / 返回字 |
| --- | ---: | ---: |
| 没有观察者 | 24.7 / 24.5 / 23.5 | 490 / 475 / **438** |
| 同实例另一个进程被计数 | 139.6 / **25.0** / 24.0 | 491 / 475 / **447** |
| 本进程被计数，不采样 | 152.6 / 150.4 / **139.3** | 525 / 524 / **484** |
| 本进程两个 tracepoint 都采样进环 | 342.3 / 342.3 / 331.1 | 875 / 884 / **838** |
| seccomp 过滤器放行一切 | 142.3 / 138.4 / **125.6** | 498 / 496 / **458** |

- 进入字让"另一个进程被计数"的线程重新走上快路径。没有观察者时，`run_syscall` 不再含 seccomp 检查，也不再经过 `linux_trace_syscall`；
- 返回字让每次系统调用的返回少做一整套信号检查，每次约省 16 ns，pipe 往返（两次系统调用）快 7–9%，每一档都比改动前快。

教训：`run_observed` 最初标了 `cold`。GCC 会把 cold 函数按体积优化，连同内联进去的 `run_call` 和分派一起，被观察的三档 pipe 因此慢了约 7 ns。被观察的线程每次调用都走这条路，对它来说并不"冷"。所以只标 `noinline`，不标 `cold`。

perf 的完整用例（`tests/elf-runtime/fixtures/perf_events.c`：计数器、tracepoint、过滤器、环、唤醒、继承、fork、另一个进程上的事件）在改动前后都通过。

## 5. 验收

每一步都在同一台机器上交错测量改动前后的第 4 节各档，每一档都不能变慢；perf、seccomp（smoke.c `seccomp-reach`：TSYNC 到正在做系统调用的兄弟线程、fork 继承、vfork 子进程的过滤器不影响父进程）、信号（smoke.c `signal-unblock-return`：没有线程能接收的信号，由解除阻塞的那个线程在这次调用返回时取走）、`--trace` 的行为不变。
