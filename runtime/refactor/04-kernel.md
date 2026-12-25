# 阶段 4：时间、信号、线程、内存、进程

目的：把这几类操作的 Linux 语义从平台的 `operation()` 和执行后端里收回 `core/`，平台只实现宿主原语。本阶段结束时 `core/linux.c` 的两个 `switch` 清空并删除，`GuestOperation` 删除。

前置：阶段 3 完成。`mmap` 映射文件要用文件对象的 `host_mapping`，`execve` 要用挂载表打开可执行文件。行号是阶段 1 之前的，按函数名定位。`darwin_guest.c` 的 `operation()` 在 2477 行，`windows/worker.c` 的在 1103 行，`windows/aarch64_worker.c` 的 `win_operation()` 在 376 行。

## 每个子步骤的固定流程

1. 在 `core/` 新文件里实现语义，函数签名为 `int64_t sys_xxx(KernelTask *task, const uint64_t args[6])`。
2. 需要宿主配合时，给 `Host` 接口族里对应的那张表增加原语，三个平台各实现一份。
3. 把 `sys_xxx` 登记到阶段 2.9 的描述表里，填好锁类别和标志；两个架构的号表各加一行；从 `core/linux.c` 的 `switch` 里删掉对应的 `case`。
3a. 同一次提交里在 `tests/core/` 补单元测试，宿主原语用假实现。
4. 删除三个 worker 里对应的 `case` 和处理函数。
5. 从 `GuestOperation` 枚举（`core/guest.h:71-95`）删掉对应的项。
6. 跑交叉编译检查和下文列出的用例。

**一个子步骤必须同时改完三个 worker 才能删枚举项。** Windows ARM64 的 worker 缺很多功能，对它来说，收回之后原来返回 `ENOSYS` 的调用会开始工作，这是预期的改进，在提交说明里列出。

## 宿主原语

`Host` 接口族的结构见 [ARCHITECTURE.md](ARCHITECTURE.md)。原来的 `core/host_hal.h`（5 个函数，只有 `windows/win_hal.c` 实现，没有调用方）已删除。本阶段每个子步骤给其中一张表加自己需要的成员：

```c
typedef struct HostClock {                                    // 4a
    int (*sample)(uint32_t clock_id, int resolution, int64_t out_ts[2]);
    int (*sleep_ns)(int64_t duration_ns, KernelTask *task);    // 可被 kick 打断，返回 -EINTR
    int (*random)(void *buf, size_t len);
    void (*yield)(void);
} HostClock;

typedef struct HostThread {                                   // 4b、4d
    int (*spawn)(KernelTask *child, const GuestContext *initial);   // 创建宿主线程，在其上调用 engine->run
    _Noreturn void (*exit)(KernelTask *task);
    void (*interrupt)(KernelTask *task);                       // 让目标线程尽快回到引擎的安全点
    int (*cpu_time)(KernelTask *task, int64_t out_ts[2]);
} HostThread;

typedef struct HostMem {                                      // 4e
    int64_t (*reserve)(uint64_t hint, uint64_t size, int exact, uint64_t *out);
    int64_t (*commit)(uint64_t addr, uint64_t size, unsigned perms);
    int64_t (*map_file)(uint64_t addr, uint64_t size, unsigned perms,
                        const HostMapSource *source, uint64_t offset, int shared);   // 可返回 -ENOTSUP
    int64_t (*protect)(uint64_t addr, uint64_t size, unsigned perms);
    int64_t (*discard)(uint64_t addr, uint64_t size);          // 内容归零
    int64_t (*release)(uint64_t addr, uint64_t size);
    uint64_t granularity;                                      // 宿主分配粒度
} HostMem;

typedef struct HostProc {                                     // 4f
    int can_fork;
    int64_t (*self_pid)(void);
    int64_t (*parent_pid)(void);
    int64_t (*fork)(KernelTask *task);                         // can_fork 为假时不会被调用
    int64_t (*wait)(int64_t pid, int options, int *status, KernelRusage *usage);
    _Noreturn void (*exit)(int status);
    _Noreturn void (*terminate_by_signal)(int signo);          // 按信号的默认动作终止
} HostProc;
```

下文各子步骤里写的 `host->sample_clock`、`host->kick_task`、`host->spawn_task`、`host->mem_*`、`host->fork_process` 等，分别指上面各表里的对应成员（`host->clock->sample`、`host->thread->interrupt`、`host->thread->spawn`、`host->mem->*`、`host->proc->fork`）。

三个边界：

- **引擎相关的事情不在 `Host` 里。** 失效通知、寄存器上下文、安全点走 `process->engine`。
- **跨进程的事情不在 `Host` 里。** 给别的进程发信号、进程组和会话走 `process->instance`（阶段 7 之前，`Instance` 的远程实现暂时由 `darwin_guest.c` 里现有的代码充当）。
- **装入新镜像不是宿主原语。** `execve` 的流程在 `core/`，卸载旧映射用 `HostMem`，安装新镜像和初始寄存器用 `engine->reset` 和 `engine->load`。

## 4a 时间、随机数、身份

**涉及的操作。** `CLOCK_GETTIME`、`CLOCK_GETRES`、`GETTIMEOFDAY`、`TIME`、`NANOSLEEP`、`CLOCK_NANOSLEEP`、`GETRANDOM`、`GETPID`、`GETPPID`、`GETTID`、`YIELD`、`POLL_NOW`。

**现状。**

| 操作 | macOS | Windows x64 | Windows ARM64 | 重复和差异 |
| --- | --- | --- | --- | --- |
| 时钟类 | `darwin_guest.c:2489` → `linux_clock_operation`（`linux.c:453`）加 `sample_clock`（2174） | `worker.c:1382` 加 `windows_sample_clock`（`win_hal.c:13`） | 383 | 语义已在 `core/`，但三个平台各自绕一圈调用 `linux_clock_operation` |
| `NANOSLEEP` | 2491 → 2194 | 1384 → 1094 → `win_hal.c:82` | 385 | macOS 有 `EINTR` 和"是否有会被投递的信号"的判断，同样的代码出现三次（1534-1556、2200-2222、2370-2392）；Windows 没有 `EINTR`，不回写剩余时间 |
| `CLOCK_NANOSLEEP` | 2492 → 2354 | 1385，`clock > 1` 或带标志时返回 `ENOSYS` | 387 | ~~Windows 不支持 `TIMER_ABSTIME`~~ 已支持（`windows/win_hal.c` 的 `windows_clock_nanosleep_guest`，按 guest 时钟） |
| `GETRANDOM` | 2488 → 2163 | 1376 → 1002 | 431 | 三份实现，长度上限不同 |
| `GETPPID` | 2651，问 supervisor | 1351，固定返回 1 | 379，固定返回 1 | |
| `GETTID` | 后端在进入 `linux_*_syscall` 之前拦截（`fixed_native.c:1366`） | 1353 | 拦截，520 | |
| `POLL_NOW` | 无 | 1342 → 1051 | 无 | **死代码**：`linux.c:835-836` 只在 `events->poll` 为空时才用它，而每个平台都设置了 `.poll` |

**做什么。**

1. 新增 `core/sys_time.c`：`sys_clock_gettime`、`sys_clock_getres`、`sys_gettimeofday`、`sys_time`、`sys_nanosleep`、`sys_clock_nanosleep`、`sys_getrandom`。直接调用 `task->process->host->sample_clock` 等。
2. `sys_nanosleep` 和 `sys_clock_nanosleep` 统一实现：参数校验、`TIMER_ABSTIME`、被信号打断时返回 `EINTR` 并回写剩余时间。"是否有会被投递的信号"的判断用 4b 提供的函数；4b 完成前先用现有的 `kernel_signal_pending_hint`。
3. `sys_getrandom`：标志校验（`& ~7` 返回 `EINVAL`）、单次上限统一为 256 KiB（Windows 现在的值）、按可写的前缀长度截断。
4. `GETPID`、`GETPPID`、`GETTID` 在 `core/` 里直接返回：`host->host_pid()`、`host->host_ppid()`、`task->tid`。后端里对 `gettid` 的拦截删除。
5. 删除 `GUEST_POLL_NOW` 及 `windows/worker.c:1051-1092` 的 `poll_now`。
6. `linux_clock_operation` 改为 `core/` 内部函数，从 `guest.h` 移除声明。

**完成标准。** 上述 12 个枚举项删除；`darwin_guest.c` 里三段重复的 `EINTR` 判断只剩 `core/` 里的一份。

**状态（2026-12）。** 时钟、睡眠和随机数已经在 core，和上面的计划有两处不同：宿主给的不是 `Host` 表里的 `sample_clock`，而是 `core/host_sync.h` 的链接期函数（`host_clock_sample`、`host_random_bytes`、`host_thread_yield`），因为它们没有状态，每个宿主只有一种；`getrandom` 没有 256 KiB 的上限，照 Linux 6.x 只截到 `MAX_RW_COUNT`（`INT32_MAX` 按页向下取整），分 16 KiB 一块写，块之间有会投递的信号且已写过字节就提前返回。

- `core/task/clock.c`：`kernel_clock_call` 回答 `clock_gettime`、`clock_getres`、`gettimeofday`、`time`（先问 `kernel_cpu_clock`，其余取样后给单调时钟加实例的偏移）；`kernel_nanosleep_guest`、`kernel_clock_nanosleep_guest` 校验参数、处理 `TIMER_ABSTIME`，被会投递的信号打断时返回 `EINTR` 并回写剩余时间，没有处理函数打断的由 core 的系统调用重启接上。睡眠在 core 的 blocker 上等（Linux 的 futex、Darwin 的 `pthread_cond_timedwait_relative_np` 都精确且可打断）；宿主的条件变量精度不够时给可选的 `HostThread.sleep_until`（只有 Windows：高精度 waitable timer，`windows_wait_interruptible` 可打断）。
- `core/sys_misc.c`：`getrandom_guest`；`/dev/urandom`（`core/fs/devfs.c`）、x86-64 引擎的 `RDRAND`/`RDSEED` 和 `vmia run -d` 的实例名也用 `host_random_bytes`，`kernel_builtin_init` 不再收随机数回调。
- `core/syscall.c`：`pipe`/`pipe2` 是实例的管道（`kernel_files_pipe`），timerfd 是 core 的；macOS 的管道因此也从宿主管道换成了实例管道（只编译过）。
- `GuestOperation` 删掉了 `GETRANDOM`、`CLOCK_GETTIME`、`CLOCK_GETRES`、`GETTIMEOFDAY`、`TIME`、`NANOSLEEP`、`CLOCK_NANOSLEEP`、`PIPE`、`YIELD`、`TIMERFD_CREATE/SET/GET`；`linux_clock_operation`、`windows_sample_clock`、`windows_*nanosleep_guest`、`darwin_sample_clock`、`darwin_guest_random`、`instance_random` 和两个影子引擎各自的 `random_bytes` 都删了。
- 行为由 `tests/linux/clocks.c` 对照宿主内核（check L 的 `shadow-clocks`，wine 下 check S 的 clocks）。此前 Windows worker 有 7 行不同（`clock_nanosleep` 的标志和时钟、`getrandom` 的标志和 256 KiB 上限），macOS x86-64 的 `time` 是 `ENOSYS`。

**验证用例。** gVisor 的 `clock_gettime`、`clock_nanosleep`、`getrandom`；`loader.vdso`。

## 4b 信号状态

**涉及的操作。** `SIGACTION`、`SIGMASK`、`SIGPENDING`、`SIGALTSTACK`、`SIGSUSPEND`、`SIGTIMEDWAIT`、`RT_SIGQUEUEINFO`、`KILL`、`SIGNALFD`，以及 `GuestHost.exchange_signal_mask`。定时器（`setitimer`、`alarm`、`timer_create` 一族）也在 core（31-timers.md），平台只提供起线程的原语 `HostThread.start`。

**现状。**

| 项目 | macOS（影子引擎） | Windows x64 | Windows ARM64 |
| --- | --- | --- | --- |
| 处置表 | `guest_sigaction`（`darwin_guest.c:1708`） | `guest_sigaction`（`worker.c:984`），**只存不用** | 无 |
| 掩码 | `guest_sigmask`（1718），`fixed_native.c:1387` 同步 | `signal_mask`（593-610），只存不用 | 无 |
| 备用栈 | `fixed_native.c:1381` → 1038 | 无 | 无 |
| `sigsuspend` | `fixed_native.c:1384` → 1247，每 5 毫秒轮询一次 | 无 | 无 |
| `sigtimedwait` | `fixed_native.c:1403` → 1174，同样轮询 | 无 | 无 |
| `rt_sigqueueinfo` | `fixed_native.c:1406/1410` → 1122 | 无 | 无 |
| `kill`、`tkill`、`tgkill` | `darwin_guest.c:2730` 和 1758、`fixed_native.c:1064`，共三处 | 1391，只能发给自己 | 461，只能发给自己 |
| 选出下一个要投递的信号 | `fixed_native.c:903`：先线程级，再实时队列，再进程级 | **无投递** | **无投递** |
| 默认动作 | `fixed_native.c:889` | 无 | 无 |
| `SA_RESTART` | `fixed_native.c:1013-1016`，可重启的 syscall 列表在 1526-1533 | 无 | 无 |
| 构造信号帧 | `signal_frame.c:60`、`129`，经 `darwin_signal_enter_ex` | 无 | 无 |
| `rt_sigreturn` | `fixed_native.c:1414` → `signal_frame.c:135` | 未实现 | 无 |
| 宿主信号转换 | `darwin_guest.c:87-126` 的映射表；宿主处理函数写入收件箱（128），再排入进程级队列（135） | 无 | 无 |
| `exchange_signal_mask` | `darwin_guest.c:2763` | **未设置**：带掩码的 `ppoll` 和 `epoll_pwait` 返回 `ENOSYS`（`linux.c:770`、`817`），`pselect` 静默忽略掩码 | 480，空实现 |

**范围划分。** 信号投递的整个流程收进 `core/`，引擎和宿主各只留一件事：

| 层 | 负责 |
| --- | --- |
| `core/task/signal.c` | 处置表、掩码、备用栈的读写和校验；线程级和进程级待决队列、实时信号队列；选出下一个要投递的信号，应用 `SA_RESETHAND`、`SA_NODEFER`，算出处理函数运行期间的掩码；默认动作的分类；`SA_RESTART` 的判定；是否切换到备用栈；`execve` 时重置处置表；`sigsuspend`、`sigtimedwait`、`rt_sigqueueinfo`、`kill` 的参数处理和路由；`ppoll` 等调用期间的临时掩码；**投递的编排**（`kernel_signal_deliver`） |
| `abi/<arch>/signal_frame.c` | Linux 信号帧在 guest 栈上的布局：写入、读回 |
| 引擎 | 在安全点调用 `kernel_signal_deliver`；提供 `context_get`、`context_set`；实现 `kick` |
| 宿主 | 宿主信号的接收和号码映射（只有 Darwin 需要）；`HostThread.interrupt`；`HostProc.terminate_by_signal` |

现在 `macos/signal_frame.c`（169 行）已经在构造 Linux aarch64 的信号帧，但它以 Darwin 的 `_STRUCT_MCONTEXT64` 作为寄存器的容器，所以只能用在 macOS 上。把容器换成 `GuestContext`，它就是一个与宿主无关的 `abi/aarch64/signal_frame.c`，Windows ARM64 直接可用。x86-64 的信号帧编码在阶段 5.4 加入。

**做什么。**

1. 在 `core/task/signal.h` 增加以 `KernelTask *` 为参数的接口：

```c
int64_t sys_rt_sigaction(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigprocmask(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigpending(KernelTask *task, const uint64_t args[6]);
int64_t sys_sigaltstack(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigsuspend(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigtimedwait(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigqueueinfo(KernelTask *task, const uint64_t args[6]);
int64_t sys_kill(KernelTask *task, const uint64_t args[6]);      // linux.c 已把 kill/tkill/tgkill 归一成 {target, sig, kind, tid}

// 引擎在安全点调用。有可投递的信号时：选出信号，按处置决定忽略、终止或调用处理函数；
// 调用处理函数时经 abi->signal_frame_push 在 guest 栈（或备用栈）上写信号帧并改写 regs。
// 返回是否改写了 regs。interrupted_syscall 非零时按 SA_RESTART 决定是否经 abi->syscall_restart 回退 PC。
int kernel_signal_deliver(KernelTask *task, GuestContext *regs, int interrupted_syscall);
// rt_sigreturn 的实现：经 abi->signal_frame_pop 恢复 task->regs 和掩码。
int64_t sys_rt_sigreturn(KernelTask *task, const uint64_t args[6]);
// kernel_signal_deliver 的内部步骤，单独导出是为了单元测试。返回信号号，0 表示没有；
// *action 是应用 SA_RESETHAND 之前的处置，*previous_mask 是进入处理函数之前的掩码。
int kernel_signal_take(KernelTask *task, LinuxSigAction *action, uint64_t *previous_mask,
                       LinuxSignalfdSiginfo *info);
// 是否有未被屏蔽、且处置不是"忽略"的待决信号。阻塞类 syscall 用它决定是否返回 EINTR。
int kernel_signal_deliverable(const KernelTask *task);
// 给定被打断的 syscall 和处置，是否应当重启。可重启与否来自描述表的 KSYS_RESTARTABLE。
int kernel_signal_should_restart(KernelSyscallId id, const LinuxSigAction *action);
typedef enum { KSIG_DFL_IGNORE, KSIG_DFL_TERMINATE, KSIG_DFL_CORE, KSIG_DFL_STOP, KSIG_DFL_CONTINUE } KernelSignalDefault;
KernelSignalDefault kernel_signal_default(int signo);
void kernel_signal_on_exec(KernelProcess *process);
void kernel_signal_swap_mask(KernelTask *task, uint64_t new_mask, uint64_t *old_mask);
```

2. 实现来源：`kernel_signal_take` 取自 `fixed_native.c:903` 和 `darwin_guest_next_signal`（`darwin_guest.c:1767-1788`）的合并；默认动作表取自 `fixed_native.c:889`；重启列表已在阶段 2.9 并入描述表；`kernel_signal_deliver` 的编排取自 `fn_deliver_signal` 和 `aarch64_shadow_handle_async_signal`（`fixed_native.c:1028`）里与寄存器无关的部分；`kernel_signal_on_exec` 取自 `darwin_guest_on_exec`（272-281）里处理信号的部分。
3. `sys_rt_sigsuspend` 和 `sys_rt_sigtimedwait` 用 `KernelThreadBlocker`（`core/waiter.h`）等待，替换现在的 5 毫秒轮询。有信号排入时由 `kernel_signal_queue` 唤醒。
4. `sys_kill`：目标是当前进程或当前线程时排入对应队列并调用 `host->kick_task`；目标是别的进程或进程组时调用 `process->instance->signal_send`。macOS 的实现取自 `darwin_guest.c:2730-2745` 里调用宿主 `kill` 和 supervisor 的部分；阶段 7 之前它还留在 `darwin_guest.c` 里，只是经 `Instance` 的函数指针调用。
5. `linux.c` 里 `epoll_pwait`、`ppoll`、`pselect` 的临时掩码（770/784/787、817/853/855、904/934/936）改为调用 `kernel_signal_swap_mask`，删除 `GuestHost.exchange_signal_mask` 字段和三个平台的实现。
6. `macos/signal_frame.c` 移到 `abi/aarch64/signal_frame.c`，寄存器的来源和去向从 Darwin 的 `mcontext` 改为 `GuestContext`，实现 `GuestAbi.signal_frame_push`、`signal_frame_pop`、`syscall_restart`。`fn_arch_to_mcontext`、`fn_mcontext_to_arch` 改为引擎的 `context_get`、`context_set`（`AArch64ThreadState` 与 `GuestContext` 之间的转换），放在 `arch/aarch64/`。
6a. `fixed_native.c` 删除自己的队列操作、选择逻辑、默认动作表、`fn_deliver_signal`、`fn_sigaltstack_locked`、`fn_kill_locked`、`fn_rt_sigqueueinfo_locked`、`fn_sigtimedwait_locked`、`fn_sigsuspend_locked`。它保留三件事：`fn_host_signal_handler`（1582，宿主信号到达时排队并请求安全点）、异步投递的 PC 重定向（1557，这就是 `kick` 的实现）、故障信号的分类（1606-1650，改为调用 `kernel_fault`）。安全点处的代码变成一行 `kernel_signal_deliver(task, regs, ...)`。
7. `darwin_guest.h` 里下列函数删除，调用方改用 `core/` 接口：`darwin_guest_signal_mask`、`darwin_guest_inherit_signal_mask`、`darwin_guest_pending_signals`、`darwin_guest_get_sigaction`、`darwin_guest_reset_sigaction`、`darwin_guest_signal_state`、`darwin_guest_queue_self_signal`、`darwin_guest_next_signal`、`darwin_guest_next_signal_info`。保留宿主相关的：`darwin_linux_to_darwin_sig`、`darwin_darwin_to_linux_sig`、`darwin_guest_record_host_signal`、`darwin_guest_drain_host_signals`。
8. Windows 两个 worker：删除 `guest_sigaction`、`signal_mask` 及对应的 `case`。`HostThread.interrupt` 先实现为空操作，`terminate_by_signal` 实现为 `ExitProcess(128 + signo)`。

**对 Windows 的影响。** 完成后 Windows 上 `sigaction`、`sigprocmask`、`sigaltstack`、`sigpending`、`rt_sigqueueinfo`、带掩码的 `ppoll` 都能正确读写状态，`signalfd` 照常工作。信号还不会被投递到 guest 的处理函数，因为 Windows 的引擎适配还没有安全点，`interrupt` 还是空操作。这两样在阶段 5.4 补上。到那时需要写的只有宿主原语，投递流程和 aarch64 的信号帧已经在这里完成了。

**完成标准。**

- 上述 9 个枚举项和 `exchange_signal_mask` 删除。
- `fixed_native.c` 里没有直接读写处置表、掩码、待决队列的代码，只通过 `core/task/signal.h` 的接口。
- `grep -n 'rt_queue\|thread_pending' macos/` 无结果。
- `abi/aarch64/signal_frame.c` 不包含任何宿主头文件，在 Linux 上有单元测试：写入一个帧再读回，寄存器一致；帧内各字段的偏移与 Linux 的 `struct rt_sigframe` 一致。
- `tests/core/test_signal.c`：`kernel_signal_take` 的选择顺序（线程级先于进程级，标准信号先于实时信号，实时信号按号码从小到大）、`SA_RESETHAND`、`SA_NODEFER`、`SIGKILL` 和 `SIGSTOP` 不可屏蔽、`SA_RESTART` 对可重启和不可重启 syscall 的区别。

**验证用例。** `signal.*`、`thread.*`；gVisor 的 `sigaction`、`sigprocmask`、`sigaltstack`、`sigtimedwait`、`kill`、`signalfd`、`ppoll`、`pselect`、`epoll`。按 `tests/perf/README.md` 复测，确认异步投递路径没有变慢。

**进展。** 第一次提交（处置表、掩码）已完成：`core/task/sys_signal.c` 实现 `rt_sigaction`、`rt_sigprocmask`、`kernel_signal_swap_mask`（`ppoll`、`pselect6`、`epoll_pwait` 的临时掩码）和 `kernel_signal_on_exec`；处置表是 `KernelProcess.actions`，掩码是 `KernelTask.signal_mask`，新线程经 `kernel_task_clone` 继承。`GUEST_SIGACTION`、`GUEST_SIGMASK` 和 `GuestHost.exchange_signal_mask` 已删除，四个 worker 的副本随之删除；macOS 只剩一份掩码（2.3 的修正一并完成：`darwin_guest.c` 的线程局部掩码和 `DarwinThread.signal_mask` 都换成当前线程的 `KernelTask`，经 `darwin_guest_attach_task` 指定）。单元测试是 `tests/core/test_signal.c`。备用栈随第三次提交（信号帧）一起进 core，因为 `SS_ONSTACK` 要看 guest 的栈指针。

第二、三次提交（队列、选择、投递编排、x86-64 信号帧）已在 Linux x86-64 上完成，macOS 和 Windows 的迁移还没做。落地后的接口与上面的草案有几处不同，以代码为准：

- **待决队列。** `KernelSignalQueue`（`core/task/signal.h`）是无锁的"每个号码一个槽位"队列，宿主信号处理函数可以直接排队：`claimed` 位先占槽、写 info、再置 `set` 位，取的一方用 `fetch_and` 抢位。线程级队列是 `KernelTask.pending`，进程级是 `KernelProcess.shared_pending`。原来带锁的 `KernelSignalState`（signalfd 和 macOS、Windows 用）改为建在它之上，不再有第二份位图和 info 数组。实时信号另有先进先出的链表，同号多次排队都保留。取的一方找同号里序号最小的待决项时，发送方还在继续发：一次扫描可能错过一个发在已扫过位置上的项、却找到同一发送方之后发在前面位置上的项。所以找到的项的序号不早于扫描开始时的计数就再扫一遍（`signal.c` 的 `oldest`）；扫描开始前编号的项，在同一发送方的下一项编号之前已经待决，一定被看到。`tests/core/test_signal.c` 的并发用例原来约每七十次失败一次。
- **排队与唤醒。** `kernel_signal_post(process, task, info)` 可在信号处理函数里调用；`task` 为 NULL 表示发给进程。每次排队把 `KernelProcess.signal_events` 加一并调 `HostThread.signal_posted`；等信号的线程（`sigsuspend`、`pause`）在 `HostThread.wait_signal(process, seen, timeout)` 上睡，Linux 上是这个计数器上的 futex。Linux 宿主上，阻塞中的宿主调用被宿主信号本身打断（`EINTR`），运行中的线程到下一个 syscall 才投递（见 90）。core 自己的睡眠（管道、`poll`、`epoll_wait`、`FUTEX_WAIT`、文件锁的等待）经 `kernel_blocker_wait_interruptible` 可被打断（`FUTEX_LOCK_PI` 除外，见 90）：`KernelTask.sleeping` 记着线程睡在哪个 `KernelThreadBlocker` 上，`kernel_task_interrupt(task)` 把它叫醒；没有宿主信号可用的 Windows 在排队时对收件线程调 `windows_thread_interrupt`，它另外置位线程的中断事件，打断宿主等待（`windows_wait_interruptible`）。
- **宿主路由。** `HostProc.route_signal(signal, DEFAULT/IGNORE/CATCH)` 在处置变化时由 core 调用（`sigaction`、`SA_RESETHAND`、`execve`、`kernel_signal_route_all`）：默认动作和忽略由宿主自己执行，guest 捕获的信号由宿主处理函数排进队列。`HostProc.default_action(signal)` 代替 `terminate_by_signal`：停止类信号的默认动作会返回。默认什么都不做的信号（`SIGCHLD`、`SIGCONT`、`SIGURG`、`SIGWINCH`）core 自己丢弃。被忽略的信号只在没有线程阻塞它时由宿主丢弃：阻塞了的，Linux 留着它（`sigtimedwait`、signalfd 能取），所以线程的掩码一加上被忽略的信号，core 就让宿主改为捕获（`KernelProcess.ignored_caught`，core/task/sys_signal.c"What the host catches"），处置再变时按所有线程的掩码重算。
- **投递点。** 引擎在 syscall 处把寄存器交给 core（`GuestSyscall.regs`，调用期间也在 `KernelTask.regs`），宿主做完自己的部分后调 `kernel_syscall_exit(task, number, result)`：写返回值；被打断的调用按 `GuestAbi.restart_kind`（`NEVER`、`NO_HANDLER`、`SA_RESTART`，对应 Linux 的 `-EINTR`、`-ERESTARTNOHAND`、`-ERESTARTSYS`）重启或返回 `EINTR`；然后逐个取出可投递的信号（线程级先于进程级，号码小的先），忽略、交给宿主的默认动作、或压一个处理函数帧。多个处理函数的帧叠在一起，最后压的先运行，与 Linux 相同。帧写不下时按 `force_sigsegv` 处理。草案里的 `kernel_signal_deliver` 和 `kernel_signal_take` 是它的内部步骤，没有单独导出。
- **`GuestAbi`（`abi/guest_abi.h`）。** 目前的成员：`min_signal_stack`、`stack_pointer`、`set_stack_pointer`、`syscall_value`、`syscall_return`、`syscall_restart`、`restart_kind`、`signal_frame_push`、`signal_frame_pop`、`context_save`、`context_load`（深拷贝，含向量状态，`vfork` 和 Windows `fork` 用）。`GuestContext` 由 `abi/x86_64/context.h`、`abi/aarch64/context.h` 定义，core 只看到不透明类型；XSAVE 区指向引擎自己的线程状态，不复制。x86-64 的帧（`abi/x86_64/signal_frame.c`）与 Linux 的 `struct rt_sigframe` 逐字节一致（静态断言），浮点状态按 guest 的 CPU 模型（`abi/signal_layout.h`，`KernelProcess.signal_layout`，见 05-engine.md"信号帧随 CPU 模型"）：没有 XSAVE 时是 FXSAVE 映像，有时是带 `FP_XSTATE_MAGIC` 的 XSAVE 映像，只含模型的分量；处理函数以初始浮点状态开始；`rt_sigreturn` 像 Linux 一样检查帧，XSAVE 头或 MXCSR 不合法时得到 SIGSEGV。
- **备用栈和临时掩码。** `KernelTask.altstack`（`ss_size` 为 0 即没有备用栈，支持 `SS_AUTODISARM`）；`sigsuspend` 把原掩码放在 `KernelTask.saved_mask`，处理函数的帧保存它，没有处理函数运行时在出口恢复。`ppoll`、`pselect6`、`epoll_pwait` 的临时掩码也这样（`kernel_signal_wait_mask_begin`/`_end`，即 Linux 的 `set_user_sigmask` 和 `restore_saved_sigmask_unless`）：调用以 `EINTR` 结束时临时掩码保留到出口投递之后，否则立即恢复。以前一律立即恢复，于是临时掩码放进来的信号在出口又被挡住，一直待决，下一次等待一开始就又 `EINTR`：GNU make 的 jobserver（`pselect6` 只在等待期间放开 `SIGCHLD`）因此空转，`make -j4` 不结束（`tests/linux/jobserver.c`）。
- **信号驱动 I/O。** core/fasync.h：`F_SETOWN`、`F_GETOWN`、`F_SETOWN_EX`、`F_GETOWN_EX`、`F_SETSIG`、`F_GETSIG` 和 `O_ASYNC` 的状态（属主、信号、设置 `O_ASYNC` 时的描述符）跟着打开的文件描述（`GuestFileAsync`）。宿主监视文件（`HostAsync.watch`），文件就绪时由宿主线程调用 `kernel_fasync_ready`（`kernel_fasync_urgent`、`kernel_fasync_overflow`），core 按属主经进程表发 `SIGIO`（`SI_KERNEL`）或 `F_SETSIG` 的信号（`POLL_*`、`si_band`、`si_fd`），与 kill 同路。Linux worker 让宿主内核监视（属主是 worker 的监视线程，`F_SETSIG` 63），见 90-known-defects.md。
- **Linux worker。** 实现 `Host` 的两张表；宿主处理函数按 `si_code` 区分线程级（`SI_TKILL`）和进程级，宿主的 siginfo 原样转成 guest 的。安装处置用 `rt_sigaction` 原始调用，绕过 glibc 对 32、33 号信号的拒绝（guest 的 `pthread_cancel` 用它们）。启动时继承宿主已忽略的信号，与 `execve` 后的程序一致。`vfork` 的父进程状态改存 `GuestContext`，`LinuxEngine` 的 `restore`、`set_stack` 随之删除。
- **退出中的进程不再收信号。** `exit_group` 一经决定（`core/syscall.c` 的 `run_call` 返回 `GUEST_EXIT_PROCESS`），core 先调 `kernel_process_group_exit` 给进程记上 `KernelProcess.group_exit`（Linux 的 `SIGNAL_GROUP_EXIT`），再释放 robust futex。此后到达的信号一律丢弃，既不投递也不挂起（`arrives`、`default_action`），和 Linux 的 `prepare_signal` 一样。退出状态就是 `exit_group` 给的那个，宿主在关闭描述符、释放线程的窗口里收到的信号改不了它。此前缺这一条：`vmia shell` 的 pty 主端在 pid 1 关闭描述符时被回收，`kernel_ptable_hangup_session` 给仍在退出中的会话首进程发 SIGHUP，宿主按默认动作把它杀掉，`exit 3` 偶尔报成 129（`tests/linux/run.sh` 的 `shell-login`，机器忙时才出现）。单元测试：`test_signal.c`。
- **顺带修正。** `GUEST_KILL` 的参数约定写进 `core/guest.h`（`GuestSignalKind`）：`args[0]` 总是接收者，`tgkill` 的线程组在 `args[3]`。此前 core 给 `tgkill` 传的顺序与 Linux worker 的理解相反。

测试：`tests/core/test_signal.c` 用真实的 x86-64 ABI 走完"排队 → 出口投递 → 处理函数返回 → `rt_sigreturn`"，覆盖重启与 `EINTR`、`SA_RESETHAND`、`SA_NODEFER`、叠帧顺序、`sigsuspend` 的掩码、备用栈、帧写不下；`tests/linux/smoke.c` 的 `signal-*` 在 musl 和 glibc 两种 guest、影子和 AOT 两种引擎上验证 `raise`、`kill`、阻塞与解除、`sigsuspend`、`SA_RESTART`、备用栈、`siglongjmp`、`SIGCHLD`、默认动作和忽略、`pthread_cancel`（glibc 的取消要经 DWARF 回溯穿过信号帧）；rootfs 测试里有 busybox `sh` 的 `trap`。

之后完成的：macOS 的 `fixed_native.c`、Windows x64 和 ARM64 的 worker 都改用 `kernel_syscall_exit` 和 `KernelSignalQueue`（6、6a、7、8），`macos/signal_frame.c` 删除，由与宿主无关的 `abi/aarch64/signal_frame.c` 取代（AArch64 影子引擎的状态与 `GuestContext` 之间的转换在 `engine/shadow/aarch64.h`）；`sigtimedwait`、`rt_sigqueueinfo`、`kill` 的路由进 core（3、4）。Windows 的信号测试在 wine 上通过。

**风险。** 信号投递的时序对影子引擎的正确性很敏感。分两次提交：分三次提交：第一次只搬处置表、掩码、备用栈的读写（1、5、7、8 中对应的部分）；第二次搬队列和选择逻辑（2、3、4）；第三次搬信号帧和投递编排（6、6a）。

## 4c 纯内核对象和杂项

**涉及的操作。** `RLIMIT`、`CAPGET`、`CAPSET`、`GETRUSAGE`、`TIMERFD_CREATE`、`TIMERFD_SET`、`TIMERFD_GET`、`SYSV_IPC`。

| 操作 | 现状 | 做什么 |
| --- | --- | --- |
| `RLIMIT` | aarch64 先调平台，返回 `ENOSYS` 时退回 `linux.c:627` 的 `get_limit` 和 649 的 `prlimit_guest`；x86-64 完全在 `linux.c` 里（1346、1434），没有 `setrlimit`。macOS 用 `task.rlimits`（2705） | 表已在 `KernelProcess.rlimits`。`core/` 统一实现 `getrlimit`、`setrlimit`、`prlimit64`，两个架构共用。`RLIMIT_NOFILE` 的变化同步到 `guest_fd_set_limit`（别的进程的：给它的线程加 `KERNEL_WORK_REFRESH`，下一次调用时按记录重设，33-task-observe.md 第 2.2 节；execve 之后按进程表的记录重设）；它的初值和描述符表的大小见 03-files.md“描述符表有多大” |
| `CAPGET`、`CAPSET` | 只有 macOS（2495、2496） | 移到 `core/`，状态在 `KernelProcess.cap_*` |
| `GETRUSAGE` | 只有 macOS（2494 → 2396） | 结构体编码移到 `core/`，新增宿主原语取 CPU 时间和最大驻留集；Windows 实现可以只填时间 |
| `TIMERFD_*` | macOS 用 kqueue（`macos/fd_events.c:580`、`647`、`637`）；Windows 用 `core/epoll.c` 的 `kernel_timerfd_*`，另有 `windows_timerfd_settime_guest` 等做 guest 内存拷贝（`win_hal.c:93`、`108`） | guest 内存拷贝和参数校验移到 `core/`。两种后端按决策 D2 保留：`core/` 通过 `GuestFdEventOps` 之类的接口调用 |
| `SYSV_IPC` | 只有 macOS（2748），`core/ipc/sysvipc.c` 直接调用 POSIX `mmap`（158、642、649、675） | 登记到描述表，实现不动。宿主依赖在阶段 6.2 处理，跨进程的作用域在阶段 7.3 处理 |

**完成标准。** `RLIMIT`、`CAPGET`、`CAPSET`、`GETRUSAGE`、`TIMERFD_*` 的枚举项删除；x86-64 的 `setrlimit` 可用。

## 4d 线程的创建和退出

**涉及的操作。** `CLONE_THREAD`、`SET_TID_ADDRESS`、`SET_ROBUST_LIST`、`GET_ROBUST_LIST`、`FUTEX`、`ARCH_PRCTL`，以及线程退出。

**现状。**

- **两个架构的路由不一致。** aarch64 上 `clone`（220）在 `linux.c:1223` 一律转成 `GUEST_FORK`，各后端必须在进入 `linux_aarch64_syscall` 之前自己拦截带线程标志的 `clone`（`fixed_native.c:1428` → 804；`aarch64_worker.c:521`）。x86-64 上 `clone`（56）在 `linux.c:1312` 转成 `GUEST_CLONE_THREAD`，`fork`、`vfork`（57、58）没有路由。
- **`exit` 和 `exit_group` 没有区分。** aarch64 上两者都返回 `.exited = 1`（`linux.c:1118`），后端自己看 syscall 号。
- 四份线程创建实现：`macos/worker.c` 的 `clone_thread`（native）、`fixed_native.c:804`、`windows/worker.c:678`（要求标志等于 `0x50f00`）、`aarch64_worker.c:521`（要求 `0x10f00`，不保存 `CHILD_CLEARTID`，忽略 `PARENT_SETTID` 和 `CHILD_SETTID`）。
- 线程退出时写 `clear_child_tid` 并唤醒 futex：`fixed_native.c:1503-1522`（处理 robust list）、`windows/worker.c:1433`（不处理）、`aarch64_worker.c:545-557`。
- `set_tid_address`、`set_robust_list`、`get_robust_list` 在后端里拦截（`fixed_native.c:1333`、`1347`、`1351`）。

**做什么。**

1. 新增 `core/task/sys_task.c`。`sys_clone` 经 `abi->clone_args` 取得参数（两个架构的顺序不同：aarch64 是 `flags, stack, ptid, tls, ctid`；x86-64 是 `flags, stack, ptid, ctid, tls`），得到：

```c
typedef struct KernelCloneArgs {
    uint64_t flags, stack, tls;
    uint64_t parent_tid, child_tid;   // guest 地址
} KernelCloneArgs;
```

2. `sys_clone` 在 core 校验标志组合，线程和进程分别走现有宿主创建路径。`clone3` 也在 core 解码，接收按长度版本化的参数，把栈基址和长度转换为栈顶，并把退出信号和 TID 指针转换为同一份 clone 请求。`CLONE_CLEAR_SIGHAND` 由 core 重置子进程的私有信号处置和进程表里的 `SIGCHLD` 策略，保留显式的 `SIG_IGN`。宿主在子进程开始运行前完成复制和信号路由。core 在分配子进程之前检查其他命名空间所需的 `CAP_SYS_ADMIN`。同时请求新 user 和 PID 命名空间时，进程表先建立子进程的新 user 命名空间，再按新凭据检查 PID 命名空间权限。`CLONE_PIDFD` 见 4f 的“pidfd”；指定 TID 和 cgroup 放置等扩展仍返回 `EINVAL`。
3. `core/` 负责：分配 tid；初始化子线程的 `KernelTask`（复制掩码和 `comm`，清空待决信号和备用栈）；`CLONE_PARENT_SETTID`、`CLONE_CHILD_SETTID`、`CLONE_CHILD_CLEARTID` 的写入和保存。宿主的 `spawn_task` 只负责创建宿主线程、设置 TLS 寄存器和栈指针、从 `clone` 返回 0 处开始执行。
4. `sys_exit`：处理 robust list（取自 `fixed_native.c:1503-1522`）、写 `clear_child_tid` 并唤醒 futex，然后调用 `host->exit_task`。`sys_exit_group` 调用进程退出。`GuestSyscallResult.exited` 和 `GUEST_EXIT_PROCESS`、`GUEST_EXIT_THREAD` 随之删除。
5. `sys_set_tid_address`、`sys_set_robust_list`、`sys_get_robust_list` 直接读写 `KernelTask`。
6. `FUTEX`：`core/futex.c` 已有实现。把平台的包装（`guest_futex.c:62`、`windows/worker.c:622`、`aarch64_worker.c:381`）改为 `core/` 直接调用，平台只提供锁的释放和重取（已有 `KernelBlockHooks`）。
   **键和两张表（已建，[21-object-scope.md](21-object-scope.md) 4.3）。** futex 按键配对，照 Linux 的 `get_futex_key`：带 `FUTEX_PRIVATE_FLAG`、或字在私有映射上，键是进程内的地址，等待者在进程自己的 `KernelFutexTable` 里（快路径，不查区域表）；不带这个标志且字在共享映射上，键是映射的对象号加偏移（`kernel_futex_key`，对象见 `core/object.h`），等待者在实例共享内存的 `KernelSharedFutexTable` 里，经进程门铃（`core/wake.h`）跨进程唤醒。`KernelFutexTable.shared` 为 NULL 的进程（macOS、Windows ARM64：没有实例共享内存）所有键都是私有的。内核自己的唤醒（`CLONE_CHILD_CLEARTID`、robust 链、PI 的 `KernelFutexWords`）按不带标志的键（`kernel_futex_wake_word`）。Linux worker 的 futex 仍是宿主的。
7. `ARCH_PRCTL`（x86-64，`windows/worker.c:575`）：`ARCH_SET_FS`、`ARCH_GET_FS` 的参数处理移到 `core/`，新增宿主原语设置和读取线程的 FS 基址。
8. 删除后端里对 `clone`、`exit`、`set_tid_address`、`gettid`、robust list 的拦截。

**完成标准。** 所有 syscall 都经过 `kernel_syscall`，引擎在调用它之前不再检查 syscall 号（4b 之后 `rt_sigreturn` 也不例外，它经 `GuestContext` 恢复寄存器）；线程创建的标志校验只有一份；`tests/core/test_clone.c` 覆盖标志校验和三个 `*_SETTID`、`CLEARTID` 标志。

**验证用例。** `thread.*`、`fixtures/clone_tid.c`、`fixtures/pthread_tls.c`、`fixtures/futex_private.c`；gVisor 的 `clone`、`futex`、`exit`。

**进展。** `core/task/sys_task.c` 已有：`kernel_clone_decode` 统一两个架构的参数顺序和标志校验（Linux 拒绝的组合报 `EINVAL`，本内核不支持的报 `ENOSYS`），`kernel_clone_fork` 把 `fork`、`vfork` 表示成同样的请求；x86-64 的 56、57、58 和 aarch64 的 220 都经它路由，`*_SETTID` 在 `core/linux.c` 写入。Linux 和 Windows worker 用它，单元测试是 `tests/core/test_task.c`。tid 分配、robust list 和 `exit` 的收口还在后端。

## 4e 内存映射

**涉及的操作。** `MMAP`、`MPROTECT`、`MUNMAP`、`MREMAP`、`BRK`、`MADVISE`、`MINCORE`、`MSYNC`。

**现状。**

- 区域表 `GuestMemory.regions` 由平台维护，没有合并相邻区域：macOS 在 `darwin_guest.c:1882-1890`、`1920-1972`、`2006-2087`、`2312`、`2321` 和 `fixed_native.c:206`、`287`、`309`、`375`；Windows 在 `memory.c:32`、`97-116`、`120-199`、`253-296`、`351-364` 和 `worker.c:188`、`809`；ARM64 在 `aarch64_worker.c:639-708`。Windows 另有一张 `WindowsAllocation` 表（`memory.c:10`）记录保留的地址范围。
- 策略和校验重复：`darwin_guest.c` 的 `map_guest`（1822）、`change_guest_memory`（1894）、`mremap_guest`（1976）、`guest_madvise`（2092）对应 `windows/memory.c` 的 `windows_mmap`（76）、`windows_mprotect`、`windows_munmap`、`windows_mremap`（299）、`windows_madvise`（206）。支持的标志和 advice 不同。
- `core/mm/mm.c` 已有：`mm_find_region`、`mm_range_free`、`mm_linux_prot_from_perms`、`mm_validate_mremap`、`mm_copy_readable`。
- 差异：

| 项目 | macOS | Windows x64 | Windows ARM64 |
| --- | --- | --- | --- |
| 页大小 | 16K（`fixed_native.c:203` 要求） | 4K（`worker.c:1792` 要求） | guest 16K，宿主 4K |
| 地址选择 | 宿主 `mmap` 决定，匿名映射给提示（1886） | `VirtualAlloc`，提示向上取整到 64K（`memory.c:102-111`） | |
| 文件映射 | 真正的宿主 `mmap`，支持 `MAP_SHARED` | 把文件内容拷进私有内存（`worker.c:804-813`），其他文件映射和共享映射返回 `ENOSYS`（`memory.c:79`） | 只支持匿名映射 |
| `MAP_FIXED` | 支持，带策略检查（1903-1938） | 只允许落在已有分配内（`memory.c:83-92`） | |
| `MAP_FIXED_NOREPLACE` | 支持 | `ENOSYS` | |
| `BRK` | 返回保存的值，**不增长**（2660） | 同（1375） | 同（380） |
| `MINCORE` | 2571 → 2142 | `ENOSYS` | 无 |
| 写权限隐含读权限 | 否 | 是（`memory.c:17`） | |
| 有 futex 等待者时 `munmap`、`mremap` | 正常 | 返回 `EBUSY`（`worker.c:638`、`1368`） | |

- 失效通知：macOS 在 `darwin_guest.c:1954-1955`、`2053-2054`、`2133-2134`、`2322-2323`；Windows x64 在 `worker.c:641`、`744`、`846`、`1361`、`1371`、`1379`；ARM64 在 `aarch64_worker.c:439-455`。阶段 1.2 之后都走 `ExecHooks.invalidate`。

**做什么。**

1. `core/mm/mm.c` 接管区域表：`mm_insert`、`mm_remove`、`mm_split`、`mm_set_perms`、相邻同权限区域的合并。所有修改在 Level 2 的内存锁下进行。
2. `core/sys_mm.c` 实现 8 个 syscall：
   - 参数校验（对齐、长度溢出、标志组合），errno 按 Linux。
   - 地址选择：`MAP_FIXED`、`MAP_FIXED_NOREPLACE`、提示地址的处理写在 `core/`；没有提示时由 `host->mem_reserve` 返回地址。不实现 Linux 的自顶向下布局。
   - 按 `host->mem_granularity()` 处理宿主粒度大于 guest 页的情况（Windows 的 64K 保留粒度）。
   - 文件映射调用 `host->mem_map_file`；宿主返回 `-ENOTSUP` 且是私有映射时，`core/` 退回"匿名映射加读文件内容"（Windows 现在的做法，取自 `worker.c:804-813`），通过文件的 `KernelFileOps.pread` 读取。
   - 权限或内容变化后调用 `process->engine->invalidate`。调用点统一在 `core/`，平台里的失效调用全部删除。
   - `brk`：实现增长和收缩，堆区作为一个普通区域登记。
3. 平台实现 7 个 `mem_*` 原语。macOS 的实现取自 `darwin_guest.c` 里实际调用 `mmap`、`mprotect`、`munmap`、`madvise` 的部分；Windows 取自 `memory.c` 里调用 `VirtualAlloc`、`VirtualProtect`、`VirtualFree` 的部分，`WindowsAllocation` 表留在 Windows 的实现内部。
4. `fixed_native.c` 里固定地址镜像的 4 GiB 低地址窗口（229-264）是加载器行为，保留在后端，但区域登记改用 `mm_insert`。
5. memfd 封印对 `mmap` 的限制：阶段 3d 已经把封印做成文件对象的属性，`sys_mmap` 在建立可写的共享映射之前调用对象的 `host_mapping`，由它拒绝。

**行为变化（都是向 Linux 靠拢，逐条写进提交说明）。**

- `brk` 能增长。
- Windows 上 `MAP_FIXED_NOREPLACE`、`mincore` 可用。
- Windows 上 `munmap`、`mremap` 不再因 futex 等待者返回 `EBUSY`。
- Windows 上"写隐含读"的行为在 `mem_protect` 的实现里保留（宿主限制），但区域表里记录的是 guest 请求的权限。

**进展。** `core/mm/mm.c` 已有 `MmSpace` 和七个系统调用（`mm_map`、`mm_unmap`、`mm_protect`、`mm_remap`、`mm_advise`、`mm_mincore`、`mm_brk`），加上给加载器的 `mm_place`：参数校验、地址选择（提示地址、`MAP_FIXED`、`MAP_FIXED_NOREPLACE`、`MAP_32BIT`、自顶向下）、区域表（合并相邻同权限区域）、失效通知都在 core；宿主只实现 `MmHost` 的 `map`、`unmap`、`protect`、`advise`，可选的 `move`（Linux 用 `mremap`，没有时 core 映射新区、拷贝、解除旧区）。`mremap` 按 Linux：原地缩小只解除尾部，其余要求旧范围在一个映射内（否则 `EFAULT`），支持 `MREMAP_DONTUNMAP`。Linux worker（`linux/memory.c`）和 Windows 两个 worker（`windows/memory.c`）用它；Windows 的保留粒度（64K）在 `windows/memory.c` 内处理：一个区域可以跨多个保留，`windows/fork.c` 的快照按区域覆盖的每个保留记录。guest 放在哪里由 core 的布局规则决定（见下一段），Windows 和 Linux worker 共用。macOS 和 Windows ARM64 的 `brk` 还没接入。`msync` 是 core 的 `mm_sync`：校验参数（未知标志、未对齐、`MS_ASYNC|MS_SYNC` 为 `EINVAL`，范围里有未映射的页为 `ENOMEM`），再对每个共享文件映射的区域调用可选的 `MmHost.sync`。共享文件映射见下面的“Windows 的共享文件映射”。单元测试在 `tests/core/test_mm.c`。

**`mremap` 增长私有文件映射（`core/mm/mm.c` 的 `fill_grown`）。** Linux 上增长的部分接着映射文件（从旧部分结束处的文件偏移起），不是零。哪些宿主的增长本来就是文件，由宿主说：`MmHost.move_grows_files` 表示它的 `move` 增长一个按 `MmSource.host_file` 映射（没有 `contents` 拷贝）的私有映射时，新部分就是文件（Linux 的两个宿主：`mremap` 接着映射同一个描述符的文件）。core 在登记这样的映射时给区域打上 `GUEST_FILE_PAGES`（`mm_record_map_file`、`record_source`；跨地址空间 fork 按子进程自己的映射重新判断；不写进快照，恢复出来的区域是恢复自己的），增长时对它一个字节都不读、不写：写了这些页就成了进程自己的，`mprotect` 再把那一段 VMA 切开，之后对整个映射的 `mremap` 会 `EFAULT`。其他情况新部分是零：增长的是字节的拷贝（WebAssembly 和 ESP32 的私有文件映射全是拷贝，Linux 上镜像（pack）里的文件也是），或者宿主没有 `move`（core 映射新区拷贝）。这时 core 经客户文件的 `pread` 按 `GuestMapping` 读出新部分对应的文件字节（每次 64 KiB），把不全是零的页写进去，要写时先把新部分临时改成可读写，完了恢复原来的权限（`PROT_NONE` 的映射在 WebAssembly 上因此进表，字节留着）。原地增长和搬移都是在登记之前填：填失败（缓冲区或拷贝没有内存、宿主拒绝改权限）时映射保持原样，像 Linux 的 `mremap` 失败那样——原地增长的新部分拆掉、不再改为搬移；拷贝的目标拆掉、旧区没动；宿主搬走的映射搬回原处（`MREMAP_FIXED` 的目标留空，与 Linux 相同）；只有搬回也失败时映射留在新地址、新部分是零、`mremap` 成功。`tests/core/test_mm.c` 的 `grown_files` 用一个拒绝加写权限的宿主检查这几种失败，并检查 `move_grows_files` 的宿主不读文件。

代价：`--root /` 下 Linux worker 增长按句柄映射的宿主文件，什么也不做（x86-64 容器，4 核 Intel Xeon 2.30GHz，交替 3 次，每次 3 轮取最好：4 KiB 增长到 512 MiB，原生 2 µs，`fill_grown` 不分宿主时 0.21 s，现在 3–4 µs；到 4096 MiB，原生 2–3 µs，之前 1.70 s，现在 4 µs）。pack 里的镜像文件仍要读：64 MiB 的增长 25 ms（之前逐字节比较 33 ms），与文件大小成正比，原生是按需缺页的 0。

不处理：共享映射和匿名映射；设备之类非普通文件（`GuestMapping.file` 为空，快照恢复出来的映射也是）；`pread` 会挪文件位置的宿主（Windows，`KERNEL_POSITION_PREAD`，和 `is_elf_et_dyn` 一样不读，仍是零，见 90-known-defects.md）；文件结尾之后（Linux 访问那里是 `SIGBUS`，这里是零）；读不出来的文件也留零。读文件的时刻是 `mremap` 那一刻，之后文件再变，拷贝看不到（与 WebAssembly 上 `mmap` 私有映射时拷贝的语义相同，Linux 上没写过的页会看到）。测试：`tests/linux/remap_file.c`（原地增长、`MREMAP_MAYMOVE` 被迫搬走且旧部分写过、`MREMAP_FIXED`、`PROT_NONE` 增长再搬再改成可读，各对给定文件和自己写的文件），检查 L 在 `--root /` 和 pack 根上与原生输出比较（`shadow-remap-file`、`shadow-remap-file-pack`），检查 V 在 vmia.wasm 上（解释器、profile、AOT）比较。修之前 vmia.wasm 上八种情况全错（新部分第一个字节是 0），Linux worker 的 pack 根上给定文件的四种错；`--root /` 本来就对。

**Darwin 工作队列。** `personality/darwin/workqueue.c` 在挑选有状态字的工作循环请求时，按请求掩码复查入队标记（位 0）和队列角色（位 37、38）。同步执行队列的线程可能没有绑定工作循环。状态字的位 2 至 31 仍记录所有者时，保留已入队的请求，先处理其他工作。所有者释放后，单独的 QoS 变化不影响投递。检查 E 的 `test_darwin_workqueue` 覆盖占用、释放和角色变化。

**Darwin `mincore`。** 系统调用 78 在 `personality/darwin/syscall.c` 中按 Darwin 语义处理非对齐起点、跨页范围和空洞。空范围不写结果。非空范围每个覆盖页返回一个字节，映射中的页按 VMIA 的常驻模型设置 `MINCORE_INCORE`，空洞清除此位。匿名映射、栈和空洞设置 `MINCORE_ANONYMOUS`。结果只使用客体映射表，不读取被查询页，不跟踪引用、修改或换出历史。检查 I 的 `darwin_mincore.c` 在 macOS 和 Shadow 上验证页边界、空洞、保护属性和错误返回。

**客体地址布局（`core/mm/mm.h`）。** 快照恢复需要重建原来的客体虚拟地址。直接映射的 worker 还要在宿主保留对应地址，窗口和分页后端可以把客体地址翻译到别处。布局由 core 统一决定，宿主提供可用窗口和映射原语。

- 区间（arena）`[MM_ARENA, MM_ARENA_END)` = `[0x100000000000, 0x500000000000)`，16 TiB 到 80 TiB，在每个 worker 里只放 guest 内存。Windows 把这段留给主动要它的程序；Linux worker 是 PIE，Linux 把它装在 47 位空间的三分之二处（`0x555555554000` 起，ASLR 再加至多 1 TiB），`brk` 堆紧跟其后，库、线程栈和其他映射更高，所以区间止于 80 TiB；macOS 自己的内存在低处，nano malloc 区在 96 TiB。Linux worker 的窗口是 `[0x10000, GuestAbi.task_size)`，即 Linux 的整个用户地址空间（x86-64 到 `0x7ffffffff000`）：`MM_ARENA_END` 以下只属于 guest，启动时检查 worker 自己的映射都在其上（Linux 的 legacy 布局，即栈 rlimit 无限时，库从三分之一处向上排，会被拒绝）；`MM_ARENA_END` 以上与 worker 共用（`MmSpace.shared_low`）：guest 显式给出的地址（arena 以上的提示地址、`MAP_FIXED`、`MREMAP_FIXED`）只在 worker 没有内存的地方生效，`MAP_FIXED` 落在 worker 内存上返回 `ENOMEM`（先以不覆盖方式占位，见 `core/mm/mm.c` 的 `claim_unowned`），`munmap` 和 `execve` 只拆 guest 自己的映射。内核自选的位置仍只在 arena 里，布局在各宿主上相同。64 位 Wine 把内置 DLL 放在 `0x700000000000` 以下、并预留地址空间顶部，各进程须在同一地址映射同一 DLL（KnownDlls），所以需要这一段。Windows worker 的窗口是 Windows 进程能分配的整个地址空间 `[0x10000, 0x7fffffff0000)`，与 worker 共用的有两段：arena 以下（`MmSpace.shared_high`：worker 的可执行文件、堆、栈）和 arena 以上（`shared_low`：系统 DLL；wine 把 `VirtualAlloc` 的内存也放在这里），规则与 Linux 的上段相同，core 只有一份（`each_shared_piece` 依次走两段）。arena 以下的提示地址仍不采用，布局在各宿主上相同。宿主只判断归属：`host/win32/memory.c` 的 `reserve` 在共用段里只把 guest 自己的保留（列在 `WindowsAllocation` 里，或装有 guest 映射的装载器保留）当作 guest 的，worker 的私有内存是别人的；保留失败时只释放本次新建的保留。`munmap` 在共用段里逐段拆、逐段记账，宿主看到的区域表与已拆的一致，空出的保留随之释放。`tests/core/test_mm.c` 的 `shared_window` 和 `tests/windows/test_memory.c`（wine 下）核对 worker 的内存不被覆盖、不被拆。
- 自动选址通常从区间顶部向下，包括栈（`MM_STACK_BYTES`，8 MiB）、解释器、vDSO、非固定 `mmap` 和异址 `mremap`。使用独立窗口的后端可指定自己的自动分配区间。有 `MAP_32BIT` 限制时还要与低 2 GiB 取交集，无可用空间则返回 `ENOMEM`。
- `highest_base` 从高地址向低地址扫描。候选范围遇到占用区间时，直接将候选末端移到该区间的保留范围之前，并重新对齐。只要本轮发生过移动，就再检查独立的栈和可能乱序的加载器映射。共享文件视图仍按整个分配粒度保留。拆分保持地址顺序，末尾新增的单个乱序区间用插入归位，其他乱序输入先排序再合并。
- 位置无关的程序放在 `MM_ARENA_PROGRAMS`（`0x400000000000`），被占时同上；`brk` 从它的末尾向上长。
- 自带地址的保持原地址：固定地址程序（`ET_EXEC`，例如 `0x400000`）和 `MAP_FIXED`，只要在 worker 的窗口内（可以在区间以下）。这些地址在每个宿主上本来就相同。
- 加载器的映射从粒度（`MM_GRANULE`，64 KiB，Windows 的分配粒度）边界开始，Windows 才能在那里保留。共享映射（区域带 `GUEST_SHARED`）占用它碰到的每个整粒度，起点和末尾都是（`taken_start`，查找空闲时按整粒度算）：Windows 的共享内存是 section 视图，从粒度开始、偏移是 64K 的倍数、独占它的粒度。core 放置的共享文件映射从粒度里的 `offset % 64K` 处开始（`lead_of`），这样视图从粒度边界、64K 对齐的文件偏移开始，任何页对齐的偏移都能映射；`mremap` 搬移共享映射时保持这个位置。`MAP_FIXED` 的共享映射保持 Linux 语义，Windows 映射不了的组合返回 `EINVAL`（见下）。

**区域查询索引（[`region_index.h`](../core/mm/region_index.h)）。** 合并时校验区域有序、不重叠、长度非零且末端不回绕。验证通过的区域按末端严格递增。`region_bound` 一次查找首个末端大于目标地址的区域及其序号，调用方再核对起点和权限。独立栈先单独检查。重叠的加载器条目仍逐项检查，前一项权限不足时后面可能有可用映射。

小表使用数组。已验证的表达到 16 项时转为 AVL 树，直到清空或显式交还批量加载器。首次建树分配失败时保留数组，对已验证的大数组仍可二分。用 `guest_region_at` 按序号查找，用 `guest_region_next` 顺序遍历。按地址找区域用 `guest_region_find`，找与一段范围相交的区域用 `guest_region_overlapping`（`core/mm/region_read.c`）：表有序时先经 `region_bound` 下降一次，之后沿后继逐项，到范围末端为止，代价是 O(log n + 命中数)；无序表（部分 Darwin 与 wasm32 空间）逐项检查，结果相同。core 之外（影子引擎的写监视、失效、故障报告）不再自己按序号扫描整个表：以前 `for (i < region_count) guest_region_at(i)` 在树上每取一项就是一次 O(log n) 下降，ReDroid 开机时（ART 进程有两千多个映射）这一项占实例 CPU 的 13.6%，主要来自每次学习共享代码块时的 `shadow_watch_arm_shared` 和每次 `mprotect`/`munmap`/`mmap` 的失效；换成上面两个查询后降到 1.2%（`perf record -a` 全系统采样，4 核共用机器）。共享代码页找对象的可写视图前，先看 core 的对象引用计数（`guest_object_refs`，哈希表）：没有可能可写的视图就不遍历。指针仅在持锁且未发生编辑时有效。需要连续存储的加载器通过 `guest_regions_reserve` 取得未验证的数组，快照和跨进程传输只复制映射内容，不传树链接。 每次 mprotect、munmap、madvise、msync 都要问"范围内有没有带某标志的区域"（`core/mm/mm.c` 的 `touches`，以及 msync 找共享文件映射），原先遍历全部区域；ART 进程有几千个映射，这一问就是每次调用约 60 µs。现在只走范围内的区域：一个有 6000 个区域的进程里 mprotect/madvise 从每次约 67 µs 降到约 2 µs（原生约 0.7 µs，本容器，x86-64 Linux 宿主）。

**通用虚拟地址分配器（[`placement.h`](../core/mm/placement.h)、[`placement.c`](../core/mm/placement.c)）。** `mm_allocate` 在调用方持有的地址空间锁下读取区域表和独立栈。它只分配虚拟地址范围，物理页、页表和批量映射由后端管理。

1. `MmPlacement` 指定自动分配区间、可选的提示窗口、可见长度、对齐以及首部偏移。所有区间左闭右开。对齐为 A、首部偏移为 L、长度为 N 时，从 A 的整数倍 B 开始保留 `align_up(L + N, A)` 字节，实际映射 `[B + L, B + L + N)`。先检查加法和向上对齐是否溢出。移动共享映射时 L 来自旧地址的粒度内偏移。
2. 按 [Linux 的提示与回退次序](https://github.com/torvalds/linux/blob/v5.10/mm/mmap.c#L2068-L2109)，先看提示页所在的空洞。VMIA 额外考虑跨宿主布局的保留边界。用相邻占用区间收紧空洞上下界，先试提示页所在的对齐单元。若前一映射挡住单元开头，取空洞下界向上对齐后的起点。只有完整保留范围能放进同一空洞才接受。提示页与实际映射重叠时回退，不能越过另一段映射挪动提示，也不推断应用的地址上限。
3. 提示不适用时，在自动分配区间内选最高的合法起点。普通提示可使用上方窗口，`MAP_32BIT` 和固定地址不允许借用该窗口。只有普通自动分配可以请求扩大已用尽的可增长窗口。
4. 调用方可只查询地址，或传 `MmTake` 提交可见区间。宿主返回 `-EEXIST` 时放弃该候选，提示失败后仍然搜索它上方的空间，拒绝过的地址不会在同一次分配里重试。其他错误立即返回调用方。区域登记、回滚和对象引用由 `mm.c` 管理。`MAP_FIXED`、`MAP_FIXED_NOREPLACE` 和 `MREMAP_FIXED` 保持独立的替换及冲突检查。

**区域与空洞共用的 AVL 树（[`gap_tree.c`](../core/mm/gap_tree.c)）。** 每个节点拥有一个区域、前驱和后继链接、子树项数和高度，以及紧挨区域之前的可用空洞。最高区域之后的尾部空间单独记录。每个子树缓存按客体页、共享粒度对齐后能容纳的最大长度。先扣除对齐前缀，避免向上取整回绕。每个子树还缓存其区域的总字节数和其中 `GUEST_LOCKED` 的字节数，即 Linux 的 `total_vm` 和 `locked_vm` 在区域表上的部分；它们与项数一样由每次链接重算，所以 `guest_total_vm`、`guest_locked_vm` 不遍历（再加主线程栈；平坦表短，直接求和）。唯一原地改权限的是 `mlockall` 的批量标记，标完调用 `mm_refresh_sums` 自底向上重算。`RLIMIT_MEMLOCK` 的检查（`mm_lock_future_ok`）因此是常数时间，mlock 范围内已锁定部分只从范围的第一个区域走起。

- 共享映射的粒度填充可能遮住多个相邻空洞。沿链表核对边界粒度中的共享视图，对空洞两端裁剪。空洞被完全遮住时按可见起点保留零长度边界，保持搜索次序。
- 每个子树维护一个 `holes` 指针，指向查询空洞时第一个需要检查的节点。若本节点空洞为空，且只有一侧有空洞，直接使用该侧的指针。两侧都有空洞时保留分隔节点。旋转、拆分和修复边界时一并更新，无需维护第二棵树。普通页对齐提示按空洞末端定位。更强的对齐仍先定位可见区域，以区分可跳过的共享填充和不可跨过的实际映射。自动选址从高到低，跳过容量不足的子树。常用两种对齐可精确剪枝。更强的自定义对齐只用安全上界，最坏可能逐个试探。独立栈可单独变化，若最高候选撞栈，用栈底收紧上界再查。
- 在地址空间写锁下，按序号切出相交区域及可能合并的相邻项。先准备新节点，再执行宿主替换回调。失败时旧树和引用保持不变。成功后沿两侧树脊连接，单旋或双旋恢复平衡。更新变更区、后继和受影响的共享粒度，发布新布局后释放旧节点持有的引用。未受影响的区域保留原节点。
- 局部编辑的树操作只涉及对数长度的路径和改动区间。复制量取决于改动的区域数。全表改锁标志后的重新合并、首次建树、未验证的加载器输入和快照等批量操作仍可能处理全表。
- `indexed_placement` 在随机编辑后将增量树与完整重建对照，检查邻接、秩、高度、平衡和两种最大值。统一跟踪的 [`gap_update` 和 `region_edit`](tracing.md) 分别统计维护量和复制量。

**映射的引用索引（[`region_refs.c`](../core/mm/region_refs.c)、[`object.c`](../core/instance/object.c)）。** 每个已建树的地址空间按需维护开放寻址表。装载率上限为一半，删除时沿探测路径回填空位。局部提交只扣除拆下的区域、加入新区域。表中不另持文件或对象引用，更新完再释放旧区域的持有。索引分配失败时整表丢弃，直到清空或交还批量加载器前按区域查询。首次建表、扩容、散列冲突和回退路径仍可能遍历多项。

- 私有文件用宿主提供的两段身份和关闭操作判断是否可复用。零身份不复用。区域用实际 `MmFile` 指针计数，跨地址空间的文件持有仍由原来的原子计数控制。
- 对象使用槽号和代数，分别累计区域数、可能写入数、可继承数、继承后可能写入数。最后一项逐区域检查两个条件，避免把带 `MADV_DONTFORK` 的可写映射权限带给只继承了只读映射的子进程。fork 和整表释放逐对象处理。小表和未验证的加载器保留原先的遍历语义。
- 一个宿主进程内的多个地址空间共用对象持有。按对象分桶查各地址空间的写权限，最后一个地址空间解除映射后才释放持有。核心修改在调用宿主替换前预留登记槽位，不跨回调持锁，失败时取消预留。实例共享表另用槽号链按对象种类和完整键查询。无键对象仍逐次创建，最后的持有和在途引用都消失才摘链。实例共享内存布局发生变化，启动程序与 worker 应来自同一构建。快照不序列化索引。
- `test_mm` 校验密集查询的访问节点数、文件复用及删除。 `test_shared_futex` 校验跨地址空间持有、替换失败、代数和继承权限。原生运行验证使用 Apple Silicon HV 上的 AArch64 Linux 客体。Linux 和 Windows 宿主以及 WASI 本轮只交叉编译相关核心文件。

`tests/core/test_mm.c` 的 `placement_bitmap` 用逐页位图枚举合法位置，核对 4、16、64 KiB 页下的偏移、窗口边界和碎片。另有宿主拒绝顺序、整数溢出和低地址限制测试。

**Windows 的共享文件映射（`windows/memory.c`、`windows/memory.h`）。** 区域表和语义在 core（`MmSpace`、`mm_sync`），`windows/memory.c` 只提供宿主原语：每个 `MAP_SHARED` 映射是一个 section 视图，记录在 `WindowsAllocation`（`section`、`file`、`offset`、`mapped`）。

- 宿主文件：`CreateFileMapping` 打开文件的 section，视图从 64K 对齐的偏移开始，前面多出的页（lead）是 `PAGE_NOACCESS`。有占位 API（`VirtualAlloc2` 的 `MEM_RESERVE_PLACEHOLDER`、`MapViewOfFile3` 的 `MEM_REPLACE_PLACEHOLDER`、`UnmapViewOfFile2` 的 `MEM_PRESERVE_PLACEHOLDER`，从 kernelbase 取）时，视图换掉区间里切出的占位，解除时占位留下，没有空档；没有时（或 `ELFRUN_WINDOWS_PLACEHOLDERS=0`）用 `MapViewOfFileEx` 映射到空闲地址。读写与 `read()`/`write()` 一致，跨进程也一致，因为都是同一个文件的 section。
- 匿名共享内存和 rootfs 镜像（imagefs）里的文件映射为页文件的 section；后者是内容的拷贝（镜像里的文件不会变，拷贝与文件一致），只能只读，`PROT_WRITE` 是 `EACCES`，同 Linux 上只读打开的文件。tmpfs、overlay 上层和其他不在宿主上的文件：`ENODEV`。`O_WRONLY` 的文件 `EACCES`；`O_RDONLY` 的文件可以只读共享映射，`PROT_WRITE` 是 `EACCES`（`mprotect` 加写同样）。
- `msync`：`MS_SYNC` 是 `FlushViewOfFile` 加 `FlushFileBuffers`；`MS_ASYNC`、`MS_INVALIDATE` 不用做事（视图和文件缓存是同一份页）。
- 部分 `munmap`：剩下的页仍在某个视图里时，解除的页设成 `PAGE_NOACCESS`；整个粒度都不再用时，解除视图，按剩下的连续粒度各映射一个新视图（复制 section 句柄），保护恢复原样。
- `mremap`：缩小原地进行；共享映射的增长和搬移要 `MmHost.move`，Windows 没有，返回 `ENOMEM`（Linux 也可能这样回答，调用者会退回 `munmap` 加 `mmap`）。私有映射的增长和搬移由 core 映射新区、拷贝、解除旧区（`core/mm/mm.c` 的 `relocate`），能成功；增长宿主文件（`KERNEL_POSITION_PREAD`）的私有映射时新部分仍是零，见上面的“`mremap` 增长私有文件映射”和 90-known-defects.md。
- `fork`：子进程继承 section 和文件句柄（`windows_snapshot_inherit`），在同一地址映射同一 section（`windows_allocations_adopt`），所以父子看到同一份内存；快照不再拷贝共享区域的内容（`windows/fork.c` 的 `copied`）。
- `fork` 的私有内存只拷贝不全为零的页：可读的私有区域在映射时整片提交（`host/win32/memory.c`），原先快照逐字节拷贝整片，子进程再整片写回，于是 ART 的堆（数百 MiB 的预留，几乎没写过）在 zygote 的每个子进程里都占满工作集，ReDroid 在 wine 下 system_server 常驻 3.7 GiB，被宿主的内存上限杀掉。现在 `CONTENTS` 和 `HIDDEN` 一样是 `{offset, size}` 加字节的一串（`host/win32/fork.c` 的 `each_written`、`prepare_contents`），子进程提交整片（读为零）后只写这些。测试 `smoke fork-sparse`（L 原生与 Linux worker 检查内容；S 在 wine 下看子进程的常驻大小：旧 worker 约 565 MiB，现在约 32 MiB，界限 256 MiB）。父进程仍要读一遍整片（原先的拷贝也读）：在真正的 Windows 上读一个从未写过的已提交页会给它分配一个零页（Linux 映射共享零页，wine 因此不显示这一点），所以那里父进程自己的工作集仍会长到它的提交量，只有一次；要免掉它，得知道哪些页写过（`MEM_WRITE_WATCH`），未做。没有在真正的 Windows 上运行。
- 文件比映射短：Windows 的视图不能越过 section，越过文件末尾的整页不映射，访问是 `SIGSEGV` 而不是 Linux 的 `SIGBUS`。文件的 section 按字节结束，视图请求的大小不能超过它（否则 `STATUS_INVALID_VIEW_SIZE`，Win32 报为 `ERROR_ACCESS_DENIED`），所以 `view_map` 只请求 section 剩下的字节（`WindowsAllocation.section_size`），Windows 把视图补满最后一页，文件末尾之后是零，同 Linux。映射之后文件变长，新的部分不会出现在已有的映射里。
- `ftruncate`：变长可以；有 section 打开时（映射着，或 fork 出的子进程还持有句柄）缩短文件，Windows 拒绝（`ERROR_USER_MAPPED_FILE`），guest 得到 `EBUSY`。
- 与粒度不兼容的组合是 `EINVAL`：`MAP_FIXED` 的共享映射与已有视图共用一个粒度但不在同一个视图里的位置；地址与偏移对 64K 不同余；私有映射放进有共享视图的粒度。

验证：`tests/linux/smoke.c` 的 `check_shared_mappings`（两个进程经映射和 `read()` 共享文件、`msync` 后的持久化、`fork` 继承、非对齐偏移、部分 `munmap`、只读映射、文件末尾、映射时 `ftruncate`、在一页中间结束的文件），在 Linux 和 wine 上运行（wine 上有占位和 `ELFRUN_WINDOWS_PLACEHOLDERS=0` 两种）；Alpine rootfs 里的 python3 用 sqlite 的 WAL 模式（`-shm` 是共享映射）在两个进程间读写，wine 上结果正确。

加载顺序因此固定为：栈、程序、解释器、vDSO。Linux worker 用 `mm_place`（`linux/program.c`），Windows 加载器通过 `mm_place_in` 使用同一分配器（`windows_guest_alloc`），宿主占用的地址跳过、往下找。同一个程序在两个 worker 上全新启动后布局相同，`tests/core/test_mm.c` 的 `layout` 用两种窗口逐项比对。尚不相同的部分见 90-known-defects.md 的“快照”一行。

**Apple HV 缺页。** 先检查 EL0 上界。受管理的地址空间还要检查窗口边界。固定地址 ELF 也可以使用没有窗口的 `DARWIN_SPACE_HOST`，这时程序段有独立的后备内存。两种模式都在 mm 读锁下检查区域和权限，通过 `guest_memory_data` 翻译地址。撤销映射时采用相同的边界，保留 EL1 向量页。无窗口的固定地址模式仍不能通过 `darwin_space_init_like` 建立子进程（`fork` 返回 `ENOTSUP`）。在 16 KiB 客体中测试需要 fork 的固定地址 ELF 时，可用 `--debug window=linear:8` 显式选择独立的线性窗口。

4 KiB 客体可以共用一次 16 KiB 的 Stage 2 映射。`guest_memory_piece` 确认整块连续时，按缺页地址推算相邻页的宿主地址。跨后备区间时逐页翻译。每个页表项仍须属于同一个区域和同一个宿主页，已生效的项保持原样。`tests/elf-runtime/hv_fixed_elf.sh` 覆盖固定入口、文件偏移、局部替换、保护和访存异常。

Apple HV 对顺序访问的私有匿名区域尝试合并 2 到 4 个完整宿主页。缺页地址对应的宿主地址须按 16 KiB 对齐，前一项已存在，整段位于同一权限区域、连续后备和同一末级页表，且不覆盖已有翻译。跳过文件、共享映射、延迟恢复和分页写时复制后备。IPA 空闲栈尾部连续时复用这段空间。碎片化时回到单页路径。只有宿主映射成功才提交 IPA 分配和页表项。失败后仅重试实际缺页的宿主页。

客体地址和宿主地址在 16 KiB 内的偏移可能不同。删除单个叶项时，前后各检查至多三个相邻的 4 KiB 项，最后一个引用消失才释放对应的 16 KiB 映射。一次范围撤销仍只发布一次翻译代数。批次大小不会改变客体页大小。`tests/elf-runtime/fixtures/hv_map_range.c` 检查批次内的写保护异常、局部重映射、零填充和邻页内容，`tests/android/test_recording.py` 在两种客体页大小下核对记录。

**guest 页大小。** 页大小属于 guest 架构的 ABI，不随宿主变化：`GuestAbi.page_size`（`abi/<arch>/signal_frame.c`）是唯一出处，x86-64 是 4K，aarch64 是 16K。每个 worker 把 `GuestMemory.page_size` 设成它（Windows 的两个 worker 经 `windows_image_set_page_size`），并在 guest 启动前用 `guest_abi_check_host_page` 检查宿主页能整除它（宿主页不大于 guest 页），否则拒绝运行。此后 `mmap`、`munmap`、`mprotect`、`mremap`、`madvise`、`mincore`、`brk` 的对齐检查和长度取整（`core/mm/mm.c`）、ELF 段的布局（`linux/program.c` 的 `load_elf`，Windows 共用的 `windows/image.c`，macOS 的加载器）、vDSO 和栈保护页、`AT_PAGESZ`（`guest_initial_stack`，`/proc/self/auxv`）都按 guest 页：宿主只会收到整 guest 页的范围，例如 aarch64 guest 在 4K 页的 Windows 上，只按 4K 对齐的地址是 `EINVAL`，长度取整到 16K。aarch64 取 16K 是因为 macOS 宿主只能是 16K，这样 macOS、Linux、Windows 上同一个 aarch64 进程的内存布局相同，跨系统的快照和恢复才可能；x86-64 在所有宿主上都是 4K。

兼容性：在 aarch64 上写死 4K 页的软件可能出错，例如按 `max-page-size=4096` 链接、两个 `PT_LOAD` 段落在同一个 16K 页里的 ELF（各 worker 的加载器都以 `ENOEXEC` 或错误拒绝装入），或者自己假设 4K 对齐的 `mmap` 调用方和分配器。这与 Linux 自己的情况一致：RHEL 的 aarch64 内核用 64K 页，Asahi Linux 用 16K 页，主流发行版的 aarch64 软件已为此调整。引擎的翻译和代码页监视单位（`FN_PAGE_SIZE`，Windows ARM64 上 4K）是引擎内部的事，只要整除 guest 页，与这里无关。

**完成标准。** 8 个枚举项删除；`grep -n 'regions\[' macos/darwin_guest.c windows/memory.c windows/worker.c` 无结果（区域表只由 `core/mm/mm.c` 修改）；平台代码里没有 `process->engine->invalidate` 以外的失效调用，且这些调用也都在 `core/`。

**验证用例。** `fixtures/memory_permissions.c`、`fixtures/mmap_alias.c`；`rewrite.elf-jit-*` 中保留下来的用例；`node.*`（V8 大量使用 `mprotect`）；gVisor 的 `mmap`、`mprotect`、`mremap`、`munmap`、`brk`、`madvise`、`mincore`、`msync`。**必须**按 `tests/perf/README.md` 复测 Bun 和 Claude Code 的启动指标。

**风险。** 这是本阶段风险最高的一步。JIT 引擎依赖 `mprotect` 之后旧翻译被及时丢弃，漏掉一处失效会表现为偶发的错误执行。单独合并，不与其他子步骤混在一起。

### 文件映射与 /proc/self/maps

客体看到的文件、宿主用于重建私有页的文件和共享 futex 所在的内核对象可以各不相同。
例如，镜像包里文件的第 2 页可以由宿主从包内某个位置截出，再以偏移 0 映射。
`GuestRegion.mapping` 保存客体打开文件、客体 `fstat` 的设备号和 inode，以及区间起点在该文件中的字节偏移。
`MmFile` 和 `KernelObjectId` 仍各自负责私有页重建和对象身份。匿名私有页的文件字段为零。

`MmFileMap` 在后端调整参数前取得文件身份，普通文件映射成功后，每个存活区间持有一份打开文件引用。
关闭或复用 fd 不会改变映射。拆分时偏移随起点推进，合并还要求打开文件相同且偏移连续。
更新先提交宿主操作，再持有新引用，最后释放旧引用。宿主拒绝替换时原引用不变。
`mm_regions_release` 在地址空间销毁时释放引用。仅转移区域存储时保留原有引用。
ELF 装载器按 PT_LOAD 文件部分的页范围记录身份，最后一个文件页内的补零保留文件身份，后续整页 BSS 留作匿名页。

读取 `maps` 时按地址顺序遍历，按客体挂载表解析现有路径，与 `/proc/self/fd` 共用描述逻辑。
tmpfs 可以反映改名和删除，memfd 沿用自身名称。路径中的换行显示为 `\012`。
缺少路径仍输出文件身份。Windows 跨进程 fork 只传递数字字段，不传递父进程指针。
这里没有扩展快照格式，恢复旧快照无法从宿主句柄反推客体文件身份。

`tests/core/test_mm.c` 覆盖相同 inode 的独立打开、失败回滚和最终释放。
`tests/elf-runtime/fixtures/hv_maps.c` 在客体中以 `fstat` 校验映射，由 `tests/android/test_recording.py` 在原生 HV 上运行。

## 4f 进程

**涉及的操作。** `FORK`、`EXECVE`、`WAIT`、`SETPGID`、`GETPGID`、`GETSID`、`SETSID`。

**现状。**

| 操作 | macOS | Windows |
| --- | --- | --- |
| `EXECVE` | `exec_guest`（`darwin_guest.c:1421`）：拷贝参数和环境、解析 shebang（`parse_shebang`）、处理 `/proc/self/exe`、检查可执行位，然后调用 `replace_program`（`worker.c:1416`）。成功后 `darwin_guest_on_exec`（272-281）：通知 supervisor、关闭 close-on-exec 的 fd、分离 SysV 共享内存、清空待决信号和 SROP cookie、重置处置表 | `exec_guest`（`worker.c:498-565`）：只接受启动器通过 `--exec` 预先传入的那一个目标（505），要求只有一个线程（499），拒绝需要解释器的目标（525） |
| `FORK` | `fork_guest`（2231）：实例外直接 `fork()`，实例内通过 socketpair 与 supervisor 握手（`instance_jobs.c:72`、`140-150`）。子进程里重置信号状态、futex、fd 事件、SysV 附着 | 未实现 |
| `WAIT` | `wait_guest`（1517），直接调用宿主 `wait4`，把状态编码成 Linux 格式 | 未实现 |
| 进程组和会话 | 2654，经 `job_call`（263）→ `instance_jobs.c:24` → `core/job_control.c:168`；实例外返回 `ENOSYS` | 未实现 |

**做什么。**

1. `core/task/sys_exec.c` 的 `sys_execve`：
   - 拷贝路径、`argv`、`envp`（用现有的 `guest_copy_string_vector`）。
   - 经 `kernel_path_resolve` 和挂载表打开目标，与 `sys_openat` 走同一条路径。
   - 检查可执行位，解析 shebang（取自 `parse_shebang`），最多递归一层。
   - 读 ELF 头并规划（`elf_plan_executable`），需要解释器时打开解释器。
   - 组装下面的结构，然后依次调用 `engine->reset`（丢弃翻译结果和其他线程）、`mm_reset`（经 `HostMem` 释放旧映射）、`engine->load`（装入新镜像，返回初始寄存器）：

```c
typedef struct KernelExecImage {
    GuestFdResource program, interpreter;   // 已打开的文件
    const char *path;                        // 给 AT_EXECFN 和 /proc/self/exe
    size_t argc; char **argv;
    size_t envc; char **envp;
} KernelExecImage;
```

   - 成功后在 `core/` 里做：`guest_fd_close_on_exec`、`kernel_signal_on_exec`、SysV 分离、更新 `KernelVfs` 的进程信息（`kernel_vfs_set_process_info`）、重置 `KernelTask` 的备用栈和 robust list。
2. `engine->load` 只做：按规划映射各段、构造初始栈（`guest_initial_stack` 已在 `core/`）、填好初始 `GuestContext`。macOS 的实现是精简后的 `replace_program`；Windows 的实现保留"只接受预先传入的目标"和"拒绝解释器"这两个限制，以 errno 返回。
3. `sys_fork`（由 4d 的 `sys_clone` 在没有线程标志时调用，以及 x86-64 的 `fork`、`vfork`）：`host->proc->can_fork` 为假时返回 `-ENOSYS`；否则调用 `host->proc->fork`，在子进程里由 `core/` 重置信号状态、futex 表、SysV 附着，并调用 `engine->reset`；fd 事件的重建暂时留在平台（`darwin_fd_events_after_fork`），阶段 7.1 改为对象的 `after_fork`。
4. `sys_wait4`、`sys_waitid`：选项校验和状态编码在 `core/`，调用 `host->wait_child`。
5. 进程组和会话：参数处理在 `core/`，调用 `process->instance->job_control`。
6. `core/linux.c` 的两个 `switch`（阶段 2.10 之后它们是 `kernel_syscall` 内部的回退路径）此时已空，删除。然后做阶段 3 细则末尾的"收尾：删除 `GuestOperation`"。

**完成标准。** 7 个枚举项删除；`darwin_guest.c` 里没有 `parse_shebang`。至此 `GuestOperation` 里只剩 socket 类，按阶段 3 细则末尾的收尾步骤删除。

**验证用例。** `fixtures/fixed_exec_aarch64.S`、`exec_target_x86_64.S`、`fork_x86_64.S`；`instance.*`；`cli.*`（shell 管道大量使用 `fork` 加 `execve`）；gVisor 的 `exec`、`fork`、`wait`、`setpgid`、`setsid`。

**进展。** `core/task/sys_exec.c` 已有第 1 条的前半：`kernel_exec_copy` 拷贝路径、`argv`、`envp`，经挂载表打开（`kernel_files_load` 检查执行权限并交回打开描述，给 `/proc/self/exe`），按 Linux 规则解析 `#!`（最多 4 层，与 Linux 的 `BINPRM_MAX_RECURSION` 相同），结果是 `KernelExec`。macOS 的 `parse_shebang` 已改用 `kernel_exec_shebang`。装入镜像目前是 Linux worker 自己的 `linux/program.c`（准备、安装两步），`engine->reset`/`load` 的统一接口待 macOS、Windows 跟进。

### pidfd

`core/task/pidfd.c`。pidfd 是一个进程作用域（`KSCOPE_PROCESS`）的内核文件，按规范 id 和这个 id 本次分配的 `identity`（`KernelPidRecord.identity`）指名一个进程，带 `PIDFD_THREAD` 时指名一个线程：id 被回收再分配之后，旧 pidfd 不会指到新进程上，而是读作“已回收”。没有实例进程表的宿主（macOS worker）不提供 pidfd：`pidfd_open`、`pidfd_send_signal` 返回 `ENOSYS`，`CLONE_PIDFD` 返回 `EINVAL`。

- **创建。** `pidfd_open(pid, flags)` 接受 `PIDFD_NONBLOCK` 和 `PIDFD_THREAD`（即 `O_EXCL`）。不带 `PIDFD_THREAD` 时 pid 必须是线程组首线程，否则按 Linux 6.9 起的行为返回 `ENOENT`；带上时任何线程都可以。僵尸进程也可以打开；描述符总是 close-on-exec，`F_GETFL` 里能看到 `PIDFD_THREAD`。`clone` 和 `clone3` 的 `CLONE_PIDFD` 在 `kernel_clone_task` 里、宿主创建子进程之前装入调用者的描述符表，这样装不下（`EMFILE`）时 clone 整体失败；地址在 `kernel_clone_guest` 里预先检查可写（`EFAULT`）。进程的描述符号在子进程有了自己的内存之后才写回父进程，与 Linux 相同：fork 子进程看到的还是原值。`CLONE_THREAD` 时得到的是这个线程的 pidfd（Linux 6.9 起），新线程与父进程共享内存，所以在它开始运行之前就写好，与 Linux 的 `copy_process` 一致。旧式 `clone` 把描述符号写在 `parent_tid`，所以与 `CLONE_PARENT_SETTID` 同用是 `EINVAL`；与 `CLONE_DETACHED` 同用也是 `EINVAL`。
- **子进程不继承。** Linux 在复制子进程的描述符表之后才装入 pidfd。这里先装入，再用 `KERNEL_PIDFD_CLONING` 标记：fork 复制出的带标记副本在子进程的 `after_fork` 里返回错误，由 core 关掉。宿主 fork 复制内存（Linux）和经交接重建描述符（Windows，`exec_record.c` 的 `FILE_PIDFD` 带着标记）两条路径因此一致。vfork 子进程不共享描述符表（没有 `CLONE_FILES`）时，`kernel_clone_task` 直接关掉它那份副本。父进程在 clone 返回前清掉标记（`kernel_pidfd_cloned`）。用标记而不是“指向自己的 pidfd 就关掉”，是因为进程可以合法地持有指向自己的 pidfd。
- **就绪。** 实例共享内存里有一个唤醒点 `KernelInstanceShared.task_exits`。`kernel_task_exit`（一个线程结束）、`kernel_process_exit`（进程自己结束）和 `kernel_instance_process_gone`（宿主进程被杀或已回收）都会通知它。poll 先 arm，再读进程表（`state_of`，即 Linux 的 `pidfd_poll`）：进程 pidfd 在运行中为 0，僵尸为 `POLLIN`，已回收或 identity 不符为 `POLLIN | POLLHUP`。线程 pidfd 在线程自己结束时就绪：首线程先于其他线程结束（`leader_exited`）或成为僵尸时为 `POLLIN`；其他线程结束即释放记录，读作 `POLLIN | POLLHUP`。Linux 的非首线程在 `exit_notify` 之后、`release_task` 之前有一段短暂的窗口读作 `POLLIN`（已有 `exit_state`，还没从 pid 上摘下），而 `pthread_join` 在更早的 `CLONE_CHILD_CLEARTID`（`mm_release`）就返回了，所以原生运行时 join 之后的第一次 poll 可能只看到 `POLLIN`（本机 x86-64 Linux 6.18 约 1% 的运行，ubuntu-24.04-arm 上更常见）。这里 `kernel_task_exit` 先释放记录、再清 `clear_child_tid`，没有这个窗口，这是 Linux 允许的一种时序。Linux 在释放时摘下 `PIDTYPE_PID` 并唤醒 `pid->wait_pidfd`（6.9 到 6.15 在 `kernel/pid.c` 的 `__change_pid`，6.16 起在 `kernel/exit.c` 的 `__unhash_process`），有 `PIDFD_THREAD` 的内核都有这次唤醒。`tests/linux/pidfd.c` 的 `thread-poll-ended` 和 `clone-thread-ended` 因此先用不要任何事件的 poll（`events = 0`，无超时；`POLLHUP` 总会报告）等这次唤醒（`revents_thread_gone`），再用零超时的 poll 断言 `POLLIN | POLLHUP`，不把第一次的 `POLLIN` 当作答案，也不靠定时重试。epoll 也走同一个等待队列（`KernelWakeWatch`）。
- **`waitid(P_PIDFD)`。** 把 pidfd 换成调用者看到的 pid，然后按 `P_PID` 等待。非阻塞 pidfd 相当于 `WNOHANG`；调用者自己没有给 `WNOHANG` 时，没有就绪的子进程返回 `EAGAIN`。pidfd 指向已回收的进程时返回 `ECHILD`；线程 pidfd 指向的不是谁的子进程，同样是 `ECHILD`。`waitid` 因此要读描述符表，锁类从 MMR 改为 PATH。
- **`pidfd_send_signal`。** 参数既可以是 pidfd，也可以是打开的 `/proc/ID` 目录。目录按打开时那次分配的 identity 指名：procfs 打开 `/proc/ID` 时把 identity 记在目录列表上（`kernel_listing_subject`，随共享的打开描述一起走，不进入路径查找），`kernel_procfs_process_directory` 取回 id 和 identity，`named_task` 核对进程表，不符就是 `ESRCH`。`/proc/PID/task/TID` 不算（`EBADF`），与 Linux 一致；`/proc/TID` 算，指名那个线程。支持 `PIDFD_SIGNAL_THREAD`、`_THREAD_GROUP`、`_PROCESS_GROUP`，一次最多一个；都不给时，线程 pidfd 发给那个线程，进程 pidfd 和目录发给整个进程。发给进程或进程组时，线程的 id 换成它的进程（`kernel_signal_pid`）。带 siginfo 时用 `rt_sigqueueinfo` 的规则，另外要求 `si_signo` 与信号相同。目标不在调用者的 pid 命名空间里时返回 `EINVAL`。
- **`PIDFD_GET_INFO`。** `ioctl` 的 `_IOWR(0xFF, 11, struct pidfd_info)` 是可扩展请求：大小写在请求号里，不小于第一版的 64 字节（`LinuxPidfdInfo`）就都按这一条处理，小于时 `ENOTTY`。`core/fd/sys_file.c` 先读调用者给的 `mask`，文件填好第一版，调用者拿到它的大小能装下的部分，多出的部分清零（Linux 的 `copy_struct_to_user`）；参数为 NULL 时文件收到 NULL，回 `EINVAL`。进程或线程还在（含僵尸）时，总是给出 `PIDFD_INFO_PID` 和 `_CREDS`：调用者看到的 pid、tgid、ppid，以及映射到调用者用户命名空间的八个 id；与 Linux 相同，pid 或 tgid 看不到，或 ppid 为 0 而 pid 不是 1 时为 `ESRCH`。已回收时只有调用者要了 `PIDFD_INFO_EXIT` 才成功：进程表为有 pidfd 指名的进程（`KernelPidRecord.pidfd`，`kernel_ptable_pidfd_made`）在回收时留下等待状态（`KernelPidExit`，按 identity，环形保留最近 `KERNEL_PID_EXITS` 个），查到就给出 `exit_code`。没有 cgroup，所以从不给 `PIDFD_INFO_CGROUPID`。
- **快照和 exec 交接。** 记录 pid、identity 和标志（含 `PIDFD_THREAD`；`KERNEL_SNAPSHOT_FILE_PIDFD`、`FILE_PIDFD`）。恢复后的进程表沿用快照里的 identity，所以快照里没有的进程读作已回收。重建 pidfd 时会再次标记它指名的进程，但已回收进程留下的等待状态不进快照。
- **fdinfo。** `/proc/self/fdinfo/N` 在通用行之后给出 `Pid:` 和 `NSpid:`（`KernelFileOps.fdinfo`，任何文件都可以用这个钩子追加自己的行）。值是读者看到的 pid（线程 pidfd 是线程的 id）：不在读者的命名空间里为 0，已回收为 -1，僵尸仍然是它的 pid。glibc 的 `pidfd_getpid` 读的就是这一行。`NSpid:` 只给出读者这一层。

还没有做：`pidfd_getfd`；`NSpid:` 中更深层命名空间的 pid；线程结束后的 `PIDFD_INFO_EXIT`（Linux 也给线程留退出码，这里不留）；超过 `KERNEL_PID_EXITS` 个、或快照之前回收的进程的退出状态。

### 调度属性

`core/task/sys_sched.c`。guest 能看到的线程调度属性：策略和实时优先级（`sched_setscheduler`、`sched_setparam`、`sched_setattr` 及其读取）、nice（`setpriority`，按线程）、CPU 亲和性（`sched_setaffinity`、`getcpu`）和 I/O 优先级（`ioprio_set`）。它们都不到达宿主：worker 的线程由宿主调度，guest 分辨不出差别，所以这里只是 Linux 的记账，按规则检查、按值保存、读回来一致。

- **在哪里。** 每个线程一份 `KernelPidSched`（`core/instance/process_table.h`）：亲和性掩码（0 表示全部 CPU）、策略、实时优先级、`SCHED_RESET_ON_FORK`、nice、ioprio，放在它的进程表记录里（实例共享内存）。实例里任何进程都按 tid 在进程表的锁下读写它，所以 `sched_setaffinity(其他进程的 tid)` 和 `/proc` 看到的是同一份；不需要别的锁，也不进进程自己的锁（这些调用的锁类是 MMR：只读写调用者的内存）。原来进程级的 `nice` 字段并入其中，`getpriority`/`setpriority` 的 `PRIO_PROCESS` 和 Linux 一样按线程。
- **继承。** 新进程（`add_process`）和新线程（`kernel_ptable_add_thread`，`kernel_clone_task` 里 `kernel_ptable_inherit_sched` 取创建它的那个线程）都拷贝创建者的，经 `sched_forked`：带 `SCHED_RESET_ON_FORK` 时实时策略和 `SCHED_IDLE` 回到 `SCHED_OTHER`、优先级 0，负的 nice 回到 0，标志清掉，与 Linux 的 `sched_fork` 一致。
- **权限**（`sched_permitted`，Linux 的 `__sched_setscheduler` 和 `set_one_prio`）。有 `CAP_SYS_NICE` 都可以。没有时：目标的 uid 或 euid 必须等于调用者的 euid；不能设实时策略，不能离开 `SCHED_IDLE`，不能清 `RESET_ON_FORK`，不能降低 nice。ioprio 的规则另算（`ioprio_check_cap`）：`IOPRIO_CLASS_RT` 要 `CAP_SYS_NICE` 或 `CAP_SYS_ADMIN`，BE 的级别小于 8，`NONE` 的级别必须为 0；目标要和调用者同一个 uid。
- **sched_setattr/getattr。** 结构体按 `copy_struct_from_user` 读（`guest_copy_struct_in`；size 0 即第一版 48 字节，不认识的部分非零时写回自己的大小并 `E2BIG`），未知标志 `EINVAL`，`UTIL_CLAMP` 是 `EOPNOTSUPP`，`SCHED_DEADLINE` 参数不合法 `EINVAL`、合法时有权限 `EBUSY`（没有可接纳的带宽）无权限 `EPERM`。`getattr` 按调用者给的大小截断并写回。
- **亲和性。** 可见的 CPU 是 `kernel_online_cpus()`（最多 64 个）；设成全集就存 0，读回全集。设的掩码与在线 CPU 无交集是 `EINVAL`；`getcpu` 报掩码里最低的那个 CPU。
- **快照。** 进程表快照第 10 版在每条记录后追加这些字段（`core/snapshot/snapshot_process_table.c`）；全部是默认值时仍写第 9 版，旧的 worker 可以读。

没有做的：真的按亲和性或优先级调度（M:N 调度器 `core/sched/` 也不看它们）；`SCHED_DEADLINE` 的带宽接纳；超过 64 个 CPU 的掩码；cgroup 的 cpuset 限制。musl 的 `sched_getparam`/`sched_getscheduler` 在库里直接返回 `ENOSYS`，gVisor 的这几个用例在原生上就失败，不算。

### 别的进程的 /proc 私有文件

`/proc/PID/maps`、`environ`、`auxv` 和 `cwd`、`root` 两个链接说的是目标进程自己的内存和文件表，它们在目标的 worker 里，不在实例共享的进程表里。原先只有进程读自己的才有内容。现在一处渲染（`core/fs/procfs.c` 的 `private_file`，导出为 `kernel_procfs_private`，`core/fs/kernfs.h`），两条路到它：

- **自己的**：直接用本进程的 `GuestMemory` 和 `KernelFiles`。
- **别的进程的**：先按 Linux 的 `PTRACE_MODE_READ_FSCREDS` 检查（与 `fd` 目录同一个 `may_see_descriptors`），僵尸是 `ENOENT`；然后经远程请求 `KERNEL_REMOTE_PROC_FILE`（`core/task/remote.h`）让目标进程的中继线程在目标那边渲染，按传输块（`KERNEL_TRANSFER_BLOCK`）一段段取回。目标已不在（`ESRCH`）算 `ENOENT`。
- **锁**：中继线程答这个请求时持 `MM_READ`、`PATH`、`SIGNAL`（`kernel_signal_relay`，按 `kernel_lock.h` 的顺序取），所以渲染时目标的地址空间和文件表不会被同时改。只在进程表说有人在等远程答复时才取这些锁，平时的信号中继只取 `SIGNAL`。
- **程序的布局**：`environ` 和 `auxv` 要知道初始栈上环境变量字符串的范围和辅助向量。`guest_initial_stack` 把它们记进 `GuestMemory.program`（`GuestProgramLayout`，最多 64 个辅助向量字），fork 拷贝，`execve` 重置后重记。`environ` 读的是那段内存的当前内容，和 Linux 一样；读不出的部分截止。
- `root` 显示命名空间里的根路径（`kernel_files_root_name`，没有 chroot 时是 `/`）；打开 `/proc/PID/root` 本身是 `ELOOP`（还没有按它进入那个根）。

### /proc/sys 的若干只读值和用户命名空间上限

- `kernel/cap_last_cap`（`KERNEL_CAP_LAST`）、`kernel/overflowuid`/`overflowgid`（`KERNEL_OVERFLOW_ID`）、`kernel/randomize_va_space`（0：布局是确定的，快照要它如此）、`vm/max_map_count`（65530，**不强制**）、`vm/mmap_min_addr`、`vm/overcommit_memory`、`kernel/random/uuid`（每次读一个新的 v4 UUID），以及 `/proc/cmdline` 和 `/proc/devices`（列出实例里真有的字符设备主号）。数值用 `_Static_assert` 绑在 core 的常量上，不会各说各的。
- **`user/max_user_namespaces`**：Linux 的 `ucounts` 上限按用户命名空间分层。每个用户命名空间（`core/instance/user_namespace.h`）存自己的 `max_user_namespaces`（新建的是 `INT32_MAX`），初始命名空间的上限在表头（默认 `KERNEL_USERNS_MAX`）。`kernel_userns_create` 沿父链向上，每一层数一遍该层之下、同一 uid 创建的活着的命名空间（`kernel_userns_charged`），任何一层到上限就是 `ENOSPC`，和 Linux 的 `inc_ucount` 一致。不存计数而是现数，所以失败、退出和快照恢复都不需要退还。写这个文件要在打开者的命名空间里有 `CAP_SYS_RESOURCE`。全在进程表的锁下。
- **初始命名空间的链接**：`/proc/PID/ns/` 下的 `net`、`uts`、`ipc`、`cgroup`、`time`、`time_for_children` 指向初始命名空间（固定 inode，`KERNEL_INITNS_HANDLE`），`NS_GET_NSTYPE` 答对应的类型。实例还没有这些命名空间的 `unshare`。
- **快照**：进程表第 11 版在第 10 版之后追加上限（u8 是否设过、u32 初始上限，然后每个用户命名空间一个 u32）；都是默认值时仍写旧版本。
- **写的权限**（Linux 的 `proc_sys_permission`）：这个文件写得进去，看的是打开者在它所在的用户命名空间里有没有 `CAP_SYS_RESOURCE`（`kernel/ucount.c` 的 `set_permissions`），不看 uid 和 stat 里的 0644。所以 nobody `unshare(CLONE_NEWUSER)` 之后能写自己那层的上限。决定由 procfs 的 `KernelFsOps.access` 给出，`open` 和 `access(2)` 都先问它（15-credentials.md 第 5 节），不在打开路径里为这个文件开特例。

### 多 UID：别的用户看到的 /proc

gVisor 以前只以 nobody 跑（原生和 worker 两边都是），worker 里的 guest 却是 root，两边身份并不对称，要 root 的用例在两边都被跳过。现在 cell 带一个身份维度（`tests/external/README.md` 的"Identities"），以 root 跑一遍量出的差距在这里补上：

- **`/proc/PID/fdinfo`**：`fdinfo` 目录是 0555（`fd` 仍是 0500），同一用户、能 ptrace 读的进程可以看别的进程的 `fdinfo/N`。内容和 `maps` 一样经 `KERNEL_REMOTE_PROC_FILE` 由目标进程渲染：请求字的低 8 位是种类（`KERNEL_PROC_PRIVATE_FDINFO`），其上是 fd 号（`kernel_proc_private_request`）；渲染和读自己的共用 `render_fdinfo`。打开时就取回内容，之后读的是这份。
- **`/proc/PID` 下文件的属主**（Linux 的 `task_dump_owner`）：是进程的有效 uid 和 gid；进程不可 dump 时（换过身份，或 `PR_SET_DUMPABLE` 0），除 0555 的目录（`/proc/PID` 本身、`task`、`fdinfo`）外都是 root 的，即进程自己用户命名空间里的 0（id 在这里按命名空间内的值存）。统一在 `procfs_stat` 的 `dump_owner` 一处决定。原先一律是有效 uid，guest 以 root 跑时看不出来；以 65534 跑时又恰好落在 gVisor 允许的 overflow uid 上，直到 CI 的 runner 以 uid 1001 跑才暴露（`ProcPid.RootDumpableOwner`）。
- **进程进入自己的 fd 目录**（Linux 的 `proc_fd_permission`）：按上一条，换过身份的进程的 `/proc/PID/fd`（0500）是 root 的，按 mode 它自己也进不去；Linux 对同一线程组放行，别的进程仍按 mode 和 ptrace 判断。路径查找对每个经过的目录先问文件系统自己的权限规则（`KernelFsOps.access`，带 `KERNEL_ACCESS_LOOKUP`，对应 `inode_operations.permission`），没有规则或回答 `KERNEL_FS_ACCESS_BY_MODE` 时才按 mode 和 ACL；procfs 在这里放行进程自己的 fd 目录（`procfs_access`），open 也走同一条规则。同一入口下，没有 `default_permissions` 的 FUSE 在查找时不检查（`fuse_permission`），原先按 mode 检查是错的。bionic 的链接器在 zygote、surfaceflinger 换 uid 之后读 `/proc/self/fd/N` 求库的路径，原先每次 EACCES（`tests/linux/cred.c`，`own-fds-after-setuid`）。
- **`/proc/PID/stat`**：第 18、19、40、41 列是调度属性给出的优先级、nice、实时优先级和策略（实时为 `-1 - priority`，否则 `20 + nice`）。
- **`/proc/PID/oom_score`**：按 Linux 的 `oom_badness` 算：`oom_score_adj` 为 -1000 时是 0，否则 `resident + adj × total / 1000`，`total` 取 `KERNEL_RAM_KB / 4` 页，再换到 0..1000 的分数（`proc_oom_score` 的 `× 1000 / total` 再乘 2/3）。`resident` 是目标的驻留页数。
- **`/proc/sys/fs/protected_hardlinks`** 为 1，`link` 照此检查（15-credentials.md 第 5 节）。
- **只读的生成文件**（`kernel_blob_open`）：以写方式打开先按 0444 检查权限（非 root 是 `EACCES`），root 打开得了、写是 `EINVAL`，和 Linux 对只读 proc 文件的回答一样。
- **管道的 `fchown`**：匿名管道和 FIFO 记着创建者的 uid、gid 和权限（快照已经存它们），`fchown` 在实例锁下改它们；tmpfs 上的 FIFO 交给 tmpfs 的 inode（`KernelFifoInodeOps.chown`，在 tmpfs 的 store 锁下）。

### msync 和 ELF 头

- `msync`、`mincore`、`mlock`、`madvise` 判断"范围里有没有未映射的部分"只问 VMA（`mm.c` 的 `mapped`，Linux 的 `find_vma`），不再问宿主页，所以 `PROT_NONE` 的映射算映射了（gVisor `msync_test` 全部 110 例）。
- ELF 头的检查和 Linux 的 `load_elf_binary` 一样只看魔数、`ELFCLASS64`、小端、机器和类型（`elf_header_is_ours`）；`e_ehsize`、`e_version` 不看（gVisor 的 `exec_binary_test` 写的 `e_ehsize` 是 0）。入口不必在可执行段里，程序头不必在某个 `PT_LOAD` 里（此时 `AT_PHDR` 是装载偏移）。

没有做的：`exec_binary_test` 余下的装载器边角（只有匿名段的 bss 权限、乱序段、解释器错误码 `ELIBBAD`、`MaxRecursion` 的 `ELOOP`）；`/proc/sys/fs/suid_dumpable`；`/proc/PID/task/TID/comm` 的写入；进程的 RSS 统计；快照不带 `GuestMemory.program`，恢复后读 `environ`、`auxv` 是空的（`auxv` 是缺省的 PAGESZ/CLKTCK）。

## 本阶段完成后的状态

- `GuestOperation`、`GuestHost`、`core/linux.c` 的两个 `switch` 都不存在了。描述表是 syscall 的唯一登记处。
- 三个 worker 的 `operation()` 删除。`darwin_guest.c` 里剩下的是 `Host` 各表的 Darwin 实现和代理文件系统。
- 引擎的 syscall 入口不再按 syscall 号拦截任何调用。
- 信号投递的流程和 aarch64 的信号帧与宿主无关。
- 三个 worker 对同一个 syscall 的行为差异只来自宿主原语的能力差异（例如 Windows 的 `HostProc.can_fork` 为假），不来自各自的语义实现。
