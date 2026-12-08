# guest 的 perf 事件（perf_event_open）

目标：让 guest 里原装的 `perf trace`、`perf stat` 和直接调用 `perf_event_open` 的程序能在每个宿主上工作。实现只写一份，放在 core；宿主只提供几个原语。关闭时启动零成本、零失败风险，热路径上只多读一个字；开启时只影响被计数的进程和线程。

## 以前的问题

macOS x86-64 worker 原来的实现（`host/darwin/perf.c`、`worker/darwin_x86_64.c` 里的钩子）有九个问题：

1. 整套实现都在 Darwin 宿主里，Linux worker、Windows 和 macOS aarch64 都没有。
2. 系统调用钩子在 worker 里而不在 core，采样直接读 x86 的 `rip`。
3. 每次系统调用都要拿一把全局锁，再做一次 `fcntl`。
4. 启动时无条件建一个 256 MB 的文件，建不成 worker 就退出。
5. 环的空间从不回收：事件关掉以后空间也不还，用满了就是 `ENOSPC`。
6. `poll` 每 5 ms 重扫一遍；`wakeup_events` 和 watermark 都不支持。
7. 事件的状态放在宿主进程的内存里，快照时它的去向没有定义。
8. fork 出来的子进程读继承来的描述符，得到 `EOPNOTSUPP`。
9. 没有软件计数器，最普通的 `perf stat` 也会失败。

## 结构

| 位置 | 内容 |
| --- | --- |
| `core/perf/perf_abi.h` | Linux 的 UAPI：`perf_event_attr`（136 字节，兼容从 VER0 64 字节起的旧版本）、`ioctl` 号、`sample_type`、`read_format`、元数据页的偏移 |
| `core/perf/perf.h`、`perf.c` | 全部语义：属性检查、权限、事件表、继承、`enable_on_exec`、过滤器、`ioctl`、`read`、`poll`、`mmap` 环、采样、软件计数器、系统调用钩子 |
| `core/syscall.c` | 两个架构的 `perf_event_open` 都进 `kernel_perf_open`；系统调用入口读闸门字（见"代价"） |
| `core/event/kernel_lock.c`、`core/task/sys_process.c`、`core/task/sys_signal.c` | 阻塞（上下文切换）、`execve`（`enable_on_exec`）、线程结束、guest 自己的 `SIGSEGV`/`SIGBUS`（缺页）的钩子 |
| `core/fs/sysfs.c` | tracefs（`/sys/kernel/tracing`）的 `raw_syscalls` 和 `syscalls:sys_enter_NAME` 格式；`/sys/bus/event_source/devices/{software,tracepoint}/type`，perf 靠它们找事件源 |
| `core/instance/instance_local.c` | 有实例的宿主（Linux worker、Windows、macOS aarch64）在这里接上 perf，宿主一行代码都不用写 |
| `host/darwin/perf.c`、`host_wake.c` | macOS x86-64 worker 的进程没有实例，这里是它的适配层：锁、guest pid、目标线程的身份、具名共享内存做环、`__ulock` 做唤醒 |

宿主原语（`KernelPerfHost`）：记录的锁（默认用进程表的锁字，持锁者被杀后可以接管）、自己的 guest pid、目标线程的身份（pid、ptrace 凭据、dumpable）、环的创建/按名打开/释放名字。有实例的宿主用 `kernel_perf_instance_host`：环是 `host_memory_create` 建的宿主内存对象，由 broker 持有（`Instance.hold_handle`），别的进程按名字取（`fetch_handle`）。

## 数据放在哪里

- **闸门** `KernelPerfGate`：`tasks`（计数或采样任务的事件数）、`software`（任务软件计数器数）、`live`（全部事件数）、`generation`（事件每增减一次就加一）。它是 `KernelInstanceShared` 的第一个成员，与进程表头同页，因此读它不会多碰一页；它独占一条缓存行，只有事件的增减会写。macOS x86-64 上，闸门放在信号邮箱的第一页。
- **事件表** `KernelPerfShared`：256 条 `KernelPerfEvent`，放在实例的共享内存里（`KernelInstanceShared.perf`，macOS x86-64 上放在邮箱末尾）。全零即为空，没有指针，用到之前不会被碰到。每条记录有一个不重复的 `id`，读者先读 `id`，再读字段，最后再读一次 `id`，免锁地确认读到的是同一个事件。分配采用 next-fit，刚释放的槽位不会马上被重用，缩小了这个读法的窗口。
- **环**：第一次 `mmap` 时才建立的宿主内存对象（一页元数据加 2^n 页数据，最大 64 MiB）。guest 映射它；被计数的进程第一次写样本时，也在宿主侧映射一份（"视图"，`KernelPerf.views`）。
- **每任务缓存** `KernelPerfTask`：放在 `KernelTask` 里，只有任务自己读写。它记录计数这个任务的事件（最多 16 个），以及建立这份列表时的 `generation` 和 tid。`clone` 会复制创建者的列表，tid 不同就说明是新任务，新任务只保留创建者列表里会继承的那些（相当于 Linux 的 `perf_event_init_task`）。
- **进程的视图** `KernelPerf`（`Instance.perf`）的第一条缓存行：指向本实例闸门的指针，以及"本进程还持有要释放的视图"这个标志（`mapped`）。钩子经任务的进程找到它（`kernel_process_perf`），不经全局变量。

## 代价

**关闭时。** 启动时不建文件，不调用宿主，也不碰新的页。实例共享内存的虚拟大小增加 152 KB，但这些页没有被碰过。每次系统调用多读一次进程视图的闸门指针和闸门的 `tasks`：

```c
if (__builtin_expect(kernel_perf_tasks(kernel_process_perf(task->process)) != 0, 0))
    return run_gated(...);  // 冷路径，不内联
return run_syscall(...);                                                    // 与以前一样
```

判断放在 `linux_*_syscall` 这层很薄的包装里，`run_syscall` 的代码与原来完全相同。最初的写法是把判断放在 `run_syscall` 里面，结果改变了它的寄存器分配：锁类别要在 `kernel_lock_acquire` 前后存栈再读回来，getpid 因此慢了 2.6 ns。把判断移出去之后，这个差别就没有了。

**现在（33-task-observe.md）：** 入口不再读闸门，改读线程自己的工作字（进程表记录里的 `work`）。事件建立或释放时，所有线程被标记 REFRESH，各自在下一次系统调用时用 `kernel_perf_observes` 重建列表；只有被计数的线程（或映射着环的进程的线程）保留 `KERNEL_WORK_PERF`。所以下面"同实例另一进程被计数，本进程不被计数"那一档，现在和没有事件时一样走快路径。

**开启后，不被计数的任务。** 进 `run_gated`，比较闸门的 `generation` 和自己列表的 `generation`。如果相同而且列表为空，就直接走 `run_syscall`：不拿锁，也不调用钩子。如果不同，就扫一遍事件表，重建自己的列表，之后的调用又回到前一种情况。

**被计数的任务。** 进入和退出钩子从自己的列表里找事件，按过滤器（系统调用号位图、pid 包含或排除表）决定是否采样。写环不拿锁：

1. 对 `head` 做 CAS，预留空间，同时检查 `data_tail` 留下的空位；放不下就把 `lost` 加一。
2. 复制记录。如果此前丢过样本，并且现在放得下，就先写一条 `PERF_RECORD_LOST`。
3. `nest` 计数记录有多少个写者正处在预留和复制之间。最后一个离开的写者把 `published` 推进到所有已完成的预留之后（取最大值），再发布 `data_head`。
4. 样本数达到 `wakeup_events`，或者字节数越过水位（`wakeup_watermark`，默认是数据区的一半），就置 `pending`。发布者看到 `pending` 时更新 `announced`，然后敲事件的唤醒点（`core/event/wake.h`）。

`poll` 的规则：`announced > data_tail` 时报告 `POLLIN`；目标结束或者事件没有环时报告 `POLLHUP`。没有轮询；只有在没有唤醒机制的宿主上，`next_deadline` 才会每 5 ms 再看一次。

**软件计数器。** `task-clock` 取宿主线程的 CPU 时间（`host_thread_cpu_ns`：Linux 用 `CLOCK_THREAD_CPUTIME_ID`，macOS 用 `clock_gettime_nsec_np`，Windows 用 `GetThreadTimes`）。`page-faults` 和 `minor-faults`/`major-faults` 取宿主线程的缺页数（Linux 用 `getrusage(RUSAGE_THREAD)`），guest 自己收到的 `SIGSEGV`/`SIGBUS` 也计入。这些读数在阻塞前、线程结束、`execve`、自己读计数器时折算，系统调用入口也会每 4 ms 折算一次。`context-switches` 在任务阻塞（`kernel_block_begin` 从 0 到 1）时加一。`cpu-clock`/`task-clock` 用于 CPU（pid -1）时，值是启用的时长。`cpu-migrations`、`alignment-faults`、`emulation-faults` 和 `dummy` 恒为 0，但启用时间照常计算，所以 perf 显示 0 而不是 `<not counted>`。硬件、`HW_CACHE`、`RAW` 和 `BREAKPOINT` 一律返回 `ENOENT`，因为 guest 的 CPU 是引擎模拟的，没有宿主的 PMU，这和没有 PMU 的虚拟机里 Linux 的回答一样。软件计数器不能采样，请求采样返回 `EOPNOTSUPP`。

## 生命周期

- **持有者**：一个事件记着哪些进程的描述符表持有它（最多 16 个）。fork 时，`fork_prepare` 把子进程加进去；子进程的 `after_fork` 确认后保留描述符，持有者满了就返回 `EBADF`，描述符关掉。`close` 和进程结束（`kernel_perf_process_gone`，由回收者调用）把持有者去掉。持有者为零时释放事件。
- **环的空间**：事件释放时，环的名字还给宿主（`ring_release`）。guest 的映射照常保留到它自己 `munmap`。被计数进程的视图会在 `generation` 变化后的下一次系统调用时被发现过时，先移进 `retired`，等到 `writers == 0`（本进程没有线程正在写样本）再解除映射。所有引用都消失后，宿主回收内存对象。连续 400 次打开、映射 1 MiB、关闭，总量远超旧实现的 256 MB 池，不会出现 `ENOSPC`。
- **目标结束**：线程或进程结束时，只计它的事件被标为结束，已写的数据会被宣告（`POLLIN|POLLHUP`）。
- **快照**：实例里只要还有活的事件，`snapshot` 就返回 `EBUSY`，并提示先关掉事件。事件表在共享内存里，没有宿主指针，快照里只会出现全零的事件表。

## 权限

在 core 的 `check_target` 里判断，与 Linux 的 `ptrace_may_access`（`PTRACE_MODE_READ_REALCREDS`）一致：自己的进程直接允许，别的线程交给 core 的 `kernel_ptrace_may_attach`（与 `ptrace` 共用同一条规则）：同一个用户命名空间里有 `CAP_SYS_PTRACE` 即可；否则目标的 uid/euid/suid 都等于调用者的 uid，gid 同理，目标的能力集是调用者的子集，目标是 dumpable。不允许时 `perf_event_open` 返回 `EACCES`。

目标的身份由宿主给：有实例的宿主取自进程表（凭据和 dumpable），macOS x86-64 的 worker 取自信箱成员（`DarwinMailboxMember` 的 `credentials` 和 `dumpable`，`prctl(PR_SET_DUMPABLE)` 和凭据变化都会更新）。规则本身只在 core。

pid -1（计整个 CPU）需要 `CAP_PERFMON` 或 `CAP_SYS_ADMIN`，只计时间或恒为 0 的计数器除外。

## 支持的 ABI

| 项 | 支持 |
| --- | --- |
| 类型 | `SOFTWARE`、`TRACEPOINT`（`raw_syscalls:sys_enter`、`sys_exit`，`syscalls:sys_enter_NAME`） |
| `sample_type` | `IDENTIFIER`、`IP`、`TID`、`TIME`、`ADDR`、`ID`、`STREAM_ID`、`CPU`、`PERIOD`、`RAW` |
| `read_format` | `TOTAL_TIME_ENABLED`、`TOTAL_TIME_RUNNING`、`ID`、`GROUP`（只有自己一个成员的组）、`LOST` |
| 标志 | `disabled`、`inherit`、`enable_on_exec`、`watermark`、`wakeup_events`、`wakeup_watermark`、`PERF_FLAG_FD_CLOEXEC`；`exclude_*` 接受（任务只在 guest 用户态运行） |
| `ioctl` | `ENABLE`、`DISABLE`、`RESET`、`PERIOD`、`SET_OUTPUT`（规则同 Linux）、`SET_FILTER`、`ID`、`PAUSE_OUTPUT`；`REFRESH` 返回 `EINVAL` |
| 过滤器 | 字段 `id`、`__syscall_nr`、`common_pid`；运算符 `== != < <= > >=`、`&& || !` 和括号。顶层的合取项要么编译成系统调用号位图，要么编译成 pid 包含或排除表；无法化成这两种形式的返回 `EINVAL` |
| `mmap` | 长度必须是一页加 2^n 页；继承且 `cpu == -1` 的事件不能映射（`EINVAL`，与 Linux 相同） |
| 错误 | `group_fd != -1` 返回 `EOPNOTSUPP`；pid 和 cpu 都是 -1 返回 `EINVAL`；cpu 超出在线数返回 `ENODEV`；进程不存在返回 `ESRCH`；事件表满返回 `ENFILE`；`size` 大于 136 且多出的部分不全为零返回 `E2BIG`，并把 136 写回 |

记录的格式与 Linux 逐字节相同：样本的 RAW 部分按 `((4 + len + 7) & ~7) - 4` 补齐；`common_type` 是 tracepoint 的 id（`syscalls:sys_enter_NAME` 的 id 是 400 加上系统调用号）。`perf_events.c` 在真实内核上也以同样的字节数通过。

## 测试

| 用例 | 内容 |
| --- | --- |
| `tests/elf-runtime/fixtures/perf_events.c`（`process.perf-events`） | 软件计数器及其读格式、启用/停用/重置、组读、短读 `ENOSPC`；tracefs 与 event_source；环的记录、顺序、字节数精确的过滤；一页的环里的 `LOST` 与读后恢复；400 次环的建立和释放；`wakeup_events` 的唤醒点；目标进程退出后的 `POLLHUP`；线程和 fork 子进程的继承计数；子进程读继承的描述符；CPU 0 上四个线程共写一个环（加 `PERF_FORMAT_LOST`）。原生 Linux 上（root）也能通过 |
| `tests/elf-runtime/fixtures/perf_syscalls.c`（`process.perf-trace`） | 原装 `perf trace` 跨线程和 exec 后的子进程，核对 TID、结果和阻塞时间。Linux worker 用 `--perf` 指定 perf 可执行文件，作为 guest 程序运行 |

`perf stat -e task-clock,page-faults,context-switches,cpu-migrations,minor-faults,major-faults,cpu-clock` 和不带参数的 `perf stat` 在 Linux worker 上都能给出全部软件计数（硬件事件显示 `<not supported>`）。

## 测量（Linux x86-64 worker，4 核共享容器）

| 场景 | getpid ns/op |
| --- | --- |
| 改动前（`bench.py`，绑核） | 120.3 |
| 改动后，没有事件 | 120.8（噪声以内） |
| 改动后，同实例另一进程被 `raw_syscalls` 计数，本进程不被计数 | 约 123.5 |
| 本进程被 `sys_enter` 和 `sys_exit` 计数（不采样） | 约 139 |
| 本进程两个 tracepoint 都采样进一个环 | 约 334 |

作为对照，原生 Linux 内核上同样的四个场景分别是 58、68、103、293 ns。sys.pipe-rw 与改动前持平（461 对 469 ns），启动时宿主系统调用的种类和次数不变，最大 RSS 也相同。

## 已知限制

- `group_fd` 不支持（`EOPNOTSUPP`），perf 会退回到逐个打开事件。
- `mmap` 不检查偏移，`MAP_PRIVATE` 和只读映射（overwrite 模式）不拒绝。
- 一个任务最多被 16 个事件计数，一个事件最多被 16 个进程持有，一个实例最多 256 个事件。
- Windows 上 fork 出的子进程，以及经新 worker `execve` 的进程，拿不到 perf 描述符：Windows 的 fork 和 `execve` 把描述符表序列化后交给新的宿主进程，而 perf 描述符不能序列化。同样的原因，新进程也拿不到任务的事件列表，`inherit` 只在同一进程新建的线程上生效。在原来的进程里计数和读取不受影响。没有在 Windows 上运行验证。
- macOS x86-64：环的具名共享内存在 worker 崩溃时会留下名字；回收者自己死掉时持有者会过时。macOS 和 Windows 没有逐线程的缺页数，`page-faults` 只含 guest 自己的 `SIGSEGV`/`SIGBUS`。
- `context-switches` 计的是阻塞次数，不含被抢占。
- `host/darwin/instance_shared.c` 里另有一份 `__ulock` 唤醒实现，与 `host/darwin/host_wake.c` 重复。那个文件属于另一项工作，这里没有动。
- macOS 的代码只用 zig 对 x86_64-macos 编译过（配合 SDK 桩），没有在 Mac 上链接或运行。
