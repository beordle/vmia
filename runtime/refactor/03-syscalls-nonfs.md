# 阶段 3：收回非文件类操作

目的：把时间、信号、线程、内存、进程这几类操作的 Linux 语义从平台的 `operation()` 收回 `core/`，平台只实现宿主原语。

前置：阶段 2 完成。行号是阶段 1 之前的，按函数名定位。`darwin_guest.c` 的 `operation()` 在 2477 行，`windows/worker.c` 的在 1103 行，`windows/aarch64_worker.c` 的 `win_operation()` 在 376 行。

## 每个子步骤的固定流程

1. 在 `core/` 新文件里实现语义，函数签名为 `int64_t sys_xxx(KernelTask *task, const uint64_t args[6])`。
2. 需要宿主配合时，给 `HostHal` 增加原语，三个平台各实现一份。
3. `core/linux.c` 的两张分发表改为直接调用 `sys_xxx`，不再调用 `host->operation(GUEST_XXX, ...)`。
4. 删除三个 worker 里对应的 `case` 和处理函数。
5. 从 `GuestOperation` 枚举（`core/guest.h:71-95`）删掉对应的项。
6. 跑交叉编译检查和下文列出的用例。

**一个子步骤必须同时改完三个 worker 才能删枚举项。** Windows ARM64 的 worker 缺很多功能，对它来说，收回之后原来返回 `ENOSYS` 的调用会开始工作，这是预期的改进，在提交说明里列出。

## `HostHal` 的最终形态

现在的 `core/host_hal.h` 只有 5 个函数，只有 `windows/win_hal.c:74-80` 实现，只有一个调用点（`aarch64_worker.c:378`）。本阶段逐步扩展它，每个子步骤只加自己需要的部分：

```c
typedef struct HostHal {
    // 3a：时间和随机数（已有）
    int (*sample_clock)(uint32_t clock_id, int resolution, int64_t out_ts[2]);
    int (*get_random)(void *buf, size_t len);
    int (*nanosleep_ns)(int64_t duration_ns, const KernelBlockHooks *hooks);
    void (*yield_thread)(void);
    int64_t (*host_pid)(void);
    int64_t (*host_ppid)(void);

    // 3b：信号
    void (*kick_task)(KernelTask *task);                       // 把线程从 guest 代码或宿主等待中踢出来
    int (*send_signal)(int64_t pid, int signo, int to_group);  // 发给别的进程或进程组
    _Noreturn void (*terminate_by_signal)(int signo);          // 按信号的默认动作终止

    // 3d：线程
    int (*spawn_task)(KernelTask *parent, const KernelCloneArgs *args, KernelTask **child);
    _Noreturn void (*exit_task)(KernelTask *task, int status);

    // 3e：内存
    int64_t (*mem_reserve)(uint64_t hint, uint64_t size, int exact, uint64_t *out);
    int64_t (*mem_commit)(uint64_t addr, uint64_t size, unsigned perms);
    int64_t (*mem_map_file)(uint64_t addr, uint64_t size, unsigned perms,
                            GuestFdResource file, uint64_t offset, int shared);   // 可返回 -ENOTSUP
    int64_t (*mem_protect)(uint64_t addr, uint64_t size, unsigned perms);
    int64_t (*mem_discard)(uint64_t addr, uint64_t size);       // 内容归零
    int64_t (*mem_release)(uint64_t addr, uint64_t size);
    uint64_t (*mem_granularity)(void);                          // 宿主分配粒度

    // 3f：进程
    int64_t (*fork_process)(KernelTask *task);                  // Windows 返回 -ENOSYS
    int64_t (*replace_image)(KernelTask *task, const KernelExecImage *image);
    int64_t (*wait_child)(int64_t pid, int options, int *status, KernelRusage *usage);
    int64_t (*job_control)(int op, int64_t pid, int64_t pgid);  // setpgid/getpgid/setsid/getsid
} HostHal;
```

执行后端的失效通知不放进 `HostHal`，走阶段 1.2 定义的 `ExecHooks`。

## 3a 时间、随机数、身份

**涉及的操作。** `CLOCK_GETTIME`、`CLOCK_GETRES`、`GETTIMEOFDAY`、`TIME`、`NANOSLEEP`、`CLOCK_NANOSLEEP`、`GETRANDOM`、`GETPID`、`GETPPID`、`GETTID`、`YIELD`、`POLL_NOW`。

**现状。**

| 操作 | macOS | Windows x64 | Windows ARM64 | 重复和差异 |
| --- | --- | --- | --- | --- |
| 时钟类 | `darwin_guest.c:2489` → `linux_clock_operation`（`linux.c:453`）加 `sample_clock`（2174） | `worker.c:1382` 加 `windows_sample_clock`（`win_hal.c:13`） | 383 | 语义已在 `core/`，但三个平台各自绕一圈调用 `linux_clock_operation` |
| `NANOSLEEP` | 2491 → 2194 | 1384 → 1094 → `win_hal.c:82` | 385 | macOS 有 `EINTR` 和"是否有会被投递的信号"的判断，同样的代码出现三次（1534-1556、2200-2222、2370-2392）；Windows 没有 `EINTR`，不回写剩余时间 |
| `CLOCK_NANOSLEEP` | 2492 → 2354 | 1385，`clock > 1` 或带标志时返回 `ENOSYS` | 387 | Windows 不支持 `TIMER_ABSTIME` |
| `GETRANDOM` | 2488 → 2163 | 1376 → 1002 | 431 | 三份实现，长度上限不同 |
| `GETPPID` | 2651，问 supervisor | 1351，固定返回 1 | 379，固定返回 1 | |
| `GETTID` | 后端在进入 `linux_*_syscall` 之前拦截（`fixed_native.c:1366`） | 1353 | 拦截，520 | |
| `POLL_NOW` | 无 | 1342 → 1051 | 无 | **死代码**：`linux.c:835-836` 只在 `events->poll` 为空时才用它，而每个平台都设置了 `.poll` |

**做什么。**

1. 新增 `core/sys_time.c`：`sys_clock_gettime`、`sys_clock_getres`、`sys_gettimeofday`、`sys_time`、`sys_nanosleep`、`sys_clock_nanosleep`、`sys_getrandom`。直接调用 `task->process->host->sample_clock` 等。
2. `sys_nanosleep` 和 `sys_clock_nanosleep` 统一实现：参数校验、`TIMER_ABSTIME`、被信号打断时返回 `EINTR` 并回写剩余时间。"是否有会被投递的信号"的判断用 3b 提供的函数；3b 完成前先用现有的 `kernel_signal_pending_hint`。
3. `sys_getrandom`：标志校验（`& ~7` 返回 `EINVAL`）、单次上限统一为 256 KiB（Windows 现在的值）、按可写的前缀长度截断。
4. `GETPID`、`GETPPID`、`GETTID` 在 `core/` 里直接返回：`host->host_pid()`、`host->host_ppid()`、`task->tid`。后端里对 `gettid` 的拦截删除。
5. 删除 `GUEST_POLL_NOW` 及 `windows/worker.c:1051-1092` 的 `poll_now`。
6. `linux_clock_operation` 改为 `core/` 内部函数，从 `guest.h` 移除声明。

**完成标准。** 上述 12 个枚举项删除；`darwin_guest.c` 里三段重复的 `EINTR` 判断只剩 `core/` 里的一份。

**验证用例。** gVisor 的 `clock_gettime`、`clock_nanosleep`、`getrandom`；`loader.vdso`。

## 3b 信号状态

**涉及的操作。** `SIGACTION`、`SIGMASK`、`SIGPENDING`、`SIGALTSTACK`、`SIGSUSPEND`、`SIGTIMEDWAIT`、`RT_SIGQUEUEINFO`、`KILL`、`SIGNALFD`，以及 `GuestHost.exchange_signal_mask`。`ITIMER` 留在平台（它直接用宿主的 `setitimer`）。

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

**范围划分。** 本步骤收回的是"状态和选择逻辑"，不是"投递机制"：

| 归 `core/signal.c` | 留在平台或执行后端 |
| --- | --- |
| 处置表的读写和校验（`SIGKILL`、`SIGSTOP` 不可改） | 构造和恢复信号帧（依赖架构和后端的寄存器保存方式） |
| 掩码的读写（`SIGKILL`、`SIGSTOP` 不可屏蔽） | 在安全点调用"取下一个信号" |
| 备用栈的读写和校验 | 把线程从 guest 代码里踢出来 |
| 线程级和进程级待决队列、实时信号队列 | 宿主信号的接收和号码映射 |
| 选出下一个要投递的信号，应用 `SA_RESETHAND`、`SA_NODEFER`，算出处理函数运行期间的掩码 | 默认动作里的"终止进程" |
| 默认动作的分类表（忽略、终止、停止、继续） | |
| `SA_RESTART` 的判定和可重启 syscall 列表 | |
| `execve` 时重置处置表（`SIG_IGN` 保留，其余恢复默认） | |
| `sigsuspend`、`sigtimedwait`、`rt_sigqueueinfo`、`kill` 的参数处理和路由 | |
| `ppoll` 等调用期间的临时掩码 | |

**做什么。**

1. 在 `core/signal.h` 增加以 `KernelTask *` 为参数的接口：

```c
int64_t sys_rt_sigaction(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigprocmask(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigpending(KernelTask *task, const uint64_t args[6]);
int64_t sys_sigaltstack(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigsuspend(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigtimedwait(KernelTask *task, const uint64_t args[6]);
int64_t sys_rt_sigqueueinfo(KernelTask *task, const uint64_t args[6]);
int64_t sys_kill(KernelTask *task, const uint64_t args[6]);      // linux.c 已把 kill/tkill/tgkill 归一成 {target, sig, kind, tid}

// 执行后端在安全点调用。返回信号号，0 表示没有；*action 是应用 SA_RESETHAND 之前的处置，
// *previous_mask 是进入处理函数之前的掩码。
int kernel_signal_take(KernelTask *task, LinuxSigAction *action, uint64_t *previous_mask,
                       LinuxSignalfdSiginfo *info);
// 是否有未被屏蔽、且处置不是"忽略"的待决信号。阻塞类 syscall 用它决定是否返回 EINTR。
int kernel_signal_deliverable(const KernelTask *task);
// 给定被打断的 syscall 号和处置，是否应当重启。
int kernel_signal_should_restart(GuestMachine machine, uint64_t syscall_number, const LinuxSigAction *action);
typedef enum { KSIG_DFL_IGNORE, KSIG_DFL_TERMINATE, KSIG_DFL_CORE, KSIG_DFL_STOP, KSIG_DFL_CONTINUE } KernelSignalDefault;
KernelSignalDefault kernel_signal_default(int signo);
void kernel_signal_on_exec(KernelProcess *process);
void kernel_signal_swap_mask(KernelTask *task, uint64_t new_mask, uint64_t *old_mask);
```

2. 实现来源：`kernel_signal_take` 取自 `fixed_native.c:903` 和 `darwin_guest_next_signal`（`darwin_guest.c:1767-1788`）的合并；默认动作表取自 `fixed_native.c:889`；重启列表取自 `fixed_native.c:1526-1533`；`kernel_signal_on_exec` 取自 `darwin_guest_on_exec`（272-281）里处理信号的部分。
3. `sys_rt_sigsuspend` 和 `sys_rt_sigtimedwait` 用 `KernelThreadBlocker`（`core/waiter.h`）等待，替换现在的 5 毫秒轮询。有信号排入时由 `kernel_signal_queue` 唤醒。
4. `sys_kill`：目标是当前进程或当前线程时排入对应队列并调用 `host->kick_task`；目标是别的进程时调用 `host->send_signal`。macOS 的 `send_signal` 实现取自 `darwin_guest.c:2730-2745` 里调用宿主 `kill` 和 supervisor 的部分。
5. `linux.c` 里 `epoll_pwait`、`ppoll`、`pselect` 的临时掩码（770/784/787、817/853/855、904/934/936）改为调用 `kernel_signal_swap_mask`，删除 `GuestHost.exchange_signal_mask` 字段和三个平台的实现。
6. `fixed_native.c` 改为调用上述接口，删除自己的队列操作、选择逻辑、默认动作表、重启列表。保留：`fn_host_signal_handler`（1582）、异步投递的 PC 重定向（1557）、故障信号的分类（1606-1650）、调用 `darwin_signal_enter_ex` 构造信号帧。
7. `darwin_guest.h` 里下列函数删除，调用方改用 `core/` 接口：`darwin_guest_signal_mask`、`darwin_guest_inherit_signal_mask`、`darwin_guest_pending_signals`、`darwin_guest_get_sigaction`、`darwin_guest_reset_sigaction`、`darwin_guest_signal_state`、`darwin_guest_queue_self_signal`、`darwin_guest_next_signal`、`darwin_guest_next_signal_info`。保留宿主相关的：`darwin_linux_to_darwin_sig`、`darwin_darwin_to_linux_sig`、`darwin_guest_record_host_signal`、`darwin_guest_drain_host_signals`。
8. Windows 两个 worker：删除 `guest_sigaction`、`signal_mask` 及对应的 `case`。`kick_task` 先实现为空操作，`terminate_by_signal` 实现为 `ExitProcess(128 + signo)`。

**对 Windows 的影响。** 完成后 Windows 上 `sigaction`、`sigprocmask`、`sigaltstack`、`sigpending`、`rt_sigqueueinfo`、带掩码的 `ppoll` 都能正确读写状态，`signalfd` 照常工作。**信号仍然不会被投递到 guest 的处理函数**，因为 Windows 的执行后端没有在安全点调用 `kernel_signal_take`。这是功能缺失，不在本计划范围内，见缺陷清单。

**完成标准。**

- 上述 9 个枚举项和 `exchange_signal_mask` 删除。
- `fixed_native.c` 里没有直接读写处置表、掩码、待决队列的代码，只通过 `core/signal.h` 的接口。
- `grep -n 'rt_queue\|thread_pending' macos/` 无结果。

**验证用例。** `signal.*`、`thread.*`；gVisor 的 `sigaction`、`sigprocmask`、`sigaltstack`、`sigtimedwait`、`kill`、`signalfd`、`ppoll`、`pselect`、`epoll`。按 `PERFORMANCE_HANDOFF.md` 复测，确认异步投递路径没有变慢。

**风险。** 信号投递的时序对影子引擎的正确性很敏感。分两次提交：第一次只搬处置表、掩码、备用栈的读写（1、5、7、8 中对应的部分）；第二次搬队列和选择逻辑（2、3、4、6）。

## 3c 纯内核对象和杂项

**涉及的操作。** `RLIMIT`、`CAPGET`、`CAPSET`、`GETRUSAGE`、`TIMERFD_CREATE`、`TIMERFD_SET`、`TIMERFD_GET`、`SYSV_IPC`。

| 操作 | 现状 | 做什么 |
| --- | --- | --- |
| `RLIMIT` | aarch64 先调平台，返回 `ENOSYS` 时退回 `linux.c:627` 的 `get_limit` 和 649 的 `prlimit_guest`；x86-64 完全在 `linux.c` 里（1346、1434），没有 `setrlimit`。macOS 用 `task.rlimits`（2705） | 表已在 `KernelProcess.rlimits`。`core/` 统一实现 `getrlimit`、`setrlimit`、`prlimit64`，两个架构共用。`RLIMIT_NOFILE` 的变化同步到 `guest_fd_set_limit` |
| `CAPGET`、`CAPSET` | 只有 macOS（2495、2496） | 移到 `core/`，状态在 `KernelProcess.cap_*` |
| `GETRUSAGE` | 只有 macOS（2494 → 2396） | 结构体编码移到 `core/`，新增宿主原语取 CPU 时间和最大驻留集；Windows 实现可以只填时间 |
| `TIMERFD_*` | macOS 用 kqueue（`macos/fd_events.c:580`、`647`、`637`）；Windows 用 `core/epoll.c` 的 `kernel_timerfd_*`，另有 `windows_timerfd_settime_guest` 等做 guest 内存拷贝（`win_hal.c:93`、`108`） | guest 内存拷贝和参数校验移到 `core/`。两种后端按决策 D2 保留：`core/` 通过 `GuestFdEventOps` 之类的接口调用 |
| `SYSV_IPC` | 只有 macOS（2748），`core/sysvipc.c` 直接调用 POSIX `mmap`（158、642、649、675） | 本步骤不动，阶段 5 处理宿主依赖 |

**完成标准。** `RLIMIT`、`CAPGET`、`CAPSET`、`GETRUSAGE`、`TIMERFD_*` 的枚举项删除；x86-64 的 `setrlimit` 可用。

## 3d 线程的创建和退出

**涉及的操作。** `CLONE_THREAD`、`SET_TID_ADDRESS`、`SET_ROBUST_LIST`、`GET_ROBUST_LIST`、`FUTEX`、`ARCH_PRCTL`，以及线程退出。

**现状。**

- **两个架构的路由不一致。** aarch64 上 `clone`（220）在 `linux.c:1223` 一律转成 `GUEST_FORK`，各后端必须在进入 `linux_aarch64_syscall` 之前自己拦截带线程标志的 `clone`（`fixed_native.c:1428` → 804；`aarch64_worker.c:521`）。x86-64 上 `clone`（56）在 `linux.c:1312` 转成 `GUEST_CLONE_THREAD`，`fork`、`vfork`（57、58）没有路由。
- **`exit` 和 `exit_group` 没有区分。** aarch64 上两者都返回 `.exited = 1`（`linux.c:1118`），后端自己看 syscall 号。
- 阶段 1 之后剩三份线程创建实现：`fixed_native.c:804`、`windows/worker.c:678`（要求标志等于 `0x50f00`）、`aarch64_worker.c:521`（要求 `0x10f00`，不保存 `CHILD_CLEARTID`，忽略 `PARENT_SETTID` 和 `CHILD_SETTID`）。
- 线程退出时写 `clear_child_tid` 并唤醒 futex：`fixed_native.c:1503-1522`（处理 robust list）、`windows/worker.c:1433`（不处理）、`aarch64_worker.c:545-557`。
- `set_tid_address`、`set_robust_list`、`get_robust_list` 在后端里拦截（`fixed_native.c:1333`、`1347`、`1351`）。

**做什么。**

1. 新增 `core/sys_task.c`。`sys_clone` 解析两个架构的参数顺序（aarch64 是 `flags, stack, ptid, tls, ctid`；x86-64 是 `flags, stack, ptid, ctid, tls`），填充：

```c
typedef struct KernelCloneArgs {
    uint64_t flags, stack, tls;
    uint64_t parent_tid, child_tid;   // guest 地址
} KernelCloneArgs;
```

2. `sys_clone` 的判定：带 `CLONE_VM | CLONE_THREAD` 时校验标志组合（接受的集合取三份实现的并集，逐位说明每个标志由谁负责），调用 `host->spawn_task`；不带线程标志时走 3f 的 `fork_process`。`clone3` 继续返回 `ENOSYS`。
3. `core/` 负责：分配 tid；初始化子线程的 `KernelTask`（复制掩码和 `comm`，清空待决信号和备用栈）；`CLONE_PARENT_SETTID`、`CLONE_CHILD_SETTID`、`CLONE_CHILD_CLEARTID` 的写入和保存。宿主的 `spawn_task` 只负责创建宿主线程、设置 TLS 寄存器和栈指针、从 `clone` 返回 0 处开始执行。
4. `sys_exit`：处理 robust list（取自 `fixed_native.c:1503-1522`）、写 `clear_child_tid` 并唤醒 futex，然后调用 `host->exit_task`。`sys_exit_group` 调用进程退出。`GuestSyscallResult.exited` 和 `GUEST_EXIT_PROCESS`、`GUEST_EXIT_THREAD` 随之删除。
5. `sys_set_tid_address`、`sys_set_robust_list`、`sys_get_robust_list` 直接读写 `KernelTask`。
6. `FUTEX`：`core/futex.c` 已有实现。把平台的包装（`guest_futex.c:62`、`windows/worker.c:622`、`aarch64_worker.c:381`）改为 `core/` 直接调用，平台只提供锁的释放和重取（已有 `KernelBlockHooks`）。
7. `ARCH_PRCTL`（x86-64，`windows/worker.c:575`）：`ARCH_SET_FS`、`ARCH_GET_FS` 的参数处理移到 `core/`，新增宿主原语设置和读取线程的 FS 基址。
8. 删除后端里对 `clone`、`exit`、`set_tid_address`、`gettid`、robust list 的拦截。

**完成标准。** 所有 syscall 都经过 `linux_*_syscall`，后端在调用它之前不再检查 syscall 号（`rt_sigreturn` 除外，它需要后端恢复寄存器）；线程创建的标志校验只有一份。

**验证用例。** `thread.*`、`fixtures/clone_tid.c`、`fixtures/pthread_tls.c`、`fixtures/futex_private.c`；gVisor 的 `clone`、`futex`、`exit`。

## 3e 内存映射

**涉及的操作。** `MMAP`、`MPROTECT`、`MUNMAP`、`MREMAP`、`BRK`、`MADVISE`、`MINCORE`、`MSYNC`。

**现状。**

- 区域表 `GuestMemory.regions` 由平台维护，没有合并相邻区域：macOS 在 `darwin_guest.c:1882-1890`、`1920-1972`、`2006-2087`、`2312`、`2321` 和 `fixed_native.c:206`、`287`、`309`、`375`；Windows 在 `memory.c:32`、`97-116`、`120-199`、`253-296`、`351-364` 和 `worker.c:188`、`809`；ARM64 在 `aarch64_worker.c:639-708`。Windows 另有一张 `WindowsAllocation` 表（`memory.c:10`）记录保留的地址范围。
- 策略和校验重复：`darwin_guest.c` 的 `map_guest`（1822）、`change_guest_memory`（1894）、`mremap_guest`（1976）、`guest_madvise`（2092）对应 `windows/memory.c` 的 `windows_mmap`（76）、`windows_mprotect`、`windows_munmap`、`windows_mremap`（299）、`windows_madvise`（206）。支持的标志和 advice 不同。
- `core/mm.c` 已有：`mm_find_region`、`mm_range_free`、`mm_linux_prot_from_perms`、`mm_validate_mremap`、`mm_copy_readable`。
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

1. `core/mm.c` 接管区域表：`mm_insert`、`mm_remove`、`mm_split`、`mm_set_perms`、相邻同权限区域的合并。所有修改在 Level 2 的内存锁下进行。
2. `core/sys_mm.c` 实现 8 个 syscall：
   - 参数校验（对齐、长度溢出、标志组合），errno 按 Linux。
   - 地址选择：`MAP_FIXED`、`MAP_FIXED_NOREPLACE`、提示地址的处理写在 `core/`；没有提示时由 `host->mem_reserve` 返回地址。不实现 Linux 的自顶向下布局。
   - 按 `host->mem_granularity()` 处理宿主粒度大于 guest 页的情况（Windows 的 64K 保留粒度）。
   - 文件映射调用 `host->mem_map_file`；宿主返回 `-ENOTSUP` 且是私有映射时，`core/` 退回"匿名映射加读文件内容"（Windows 现在的做法，取自 `worker.c:804-813`），通过文件的 `KernelFileOps.pread` 读取。
   - 权限或内容变化后调用 `exec_hooks()->invalidate`。调用点统一在 `core/`，平台里的失效调用全部删除。
   - `brk`：实现增长和收缩，堆区作为一个普通区域登记。
3. 平台实现 7 个 `mem_*` 原语。macOS 的实现取自 `darwin_guest.c` 里实际调用 `mmap`、`mprotect`、`munmap`、`madvise` 的部分；Windows 取自 `memory.c` 里调用 `VirtualAlloc`、`VirtualProtect`、`VirtualFree` 的部分，`WindowsAllocation` 表留在 Windows 的实现内部。
4. `fixed_native.c` 里固定地址镜像的 4 GiB 低地址窗口（229-264）是加载器行为，保留在后端，但区域登记改用 `mm_insert`。
5. memfd 封印对 `mmap` 的限制（`darwin_guest.c` 里 `MAP_SHARED` 加可写时检查封印）留到阶段 4 和 memfd 一起处理，本步骤通过文件对象上的一个查询保留现有行为。

**行为变化（都是向 Linux 靠拢，逐条写进提交说明）。**

- `brk` 能增长。
- Windows 上 `MAP_FIXED_NOREPLACE`、`mincore` 可用。
- Windows 上 `munmap`、`mremap` 不再因 futex 等待者返回 `EBUSY`。
- Windows 上"写隐含读"的行为在 `mem_protect` 的实现里保留（宿主限制），但区域表里记录的是 guest 请求的权限。

**完成标准。** 8 个枚举项删除；`grep -n 'regions\[' macos/darwin_guest.c windows/memory.c windows/worker.c` 无结果（区域表只由 `core/mm.c` 修改）；平台代码里没有 `exec_hooks()->invalidate` 以外的失效调用，且这些调用也都在 `core/`。

**验证用例。** `fixtures/memory_permissions.c`、`fixtures/mmap_alias.c`；`rewrite.elf-jit-*` 中保留下来的用例；`node.*`（V8 大量使用 `mprotect`）；gVisor 的 `mmap`、`mprotect`、`mremap`、`munmap`、`brk`、`madvise`、`mincore`、`msync`。**必须**按 `PERFORMANCE_HANDOFF.md` 复测 Bun 和 Claude Code 的启动指标。

**风险。** 这是本阶段风险最高的一步。JIT 引擎依赖 `mprotect` 之后旧翻译被及时丢弃，漏掉一处失效会表现为偶发的错误执行。单独合并，不与其他子步骤混在一起。

## 3f 进程

**涉及的操作。** `FORK`、`EXECVE`、`WAIT`、`SETPGID`、`GETPGID`、`GETSID`、`SETSID`。

**现状。**

| 操作 | macOS | Windows |
| --- | --- | --- |
| `EXECVE` | `exec_guest`（`darwin_guest.c:1421`）：拷贝参数和环境、解析 shebang（`parse_shebang`）、处理 `/proc/self/exe`、检查可执行位，然后调用 `replace_program`（`worker.c:1416`）。成功后 `darwin_guest_on_exec`（272-281）：通知 supervisor、关闭 close-on-exec 的 fd、分离 SysV 共享内存、清空待决信号和 SROP cookie、重置处置表 | `exec_guest`（`worker.c:498-565`）：只接受启动器通过 `--exec` 预先传入的那一个目标（505），要求只有一个线程（499），拒绝需要解释器的目标（525） |
| `FORK` | `fork_guest`（2231）：实例外直接 `fork()`，实例内通过 socketpair 与 supervisor 握手（`instance_jobs.c:72`、`140-150`）。子进程里重置信号状态、futex、fd 事件、SysV 附着 | 未实现 |
| `WAIT` | `wait_guest`（1517），直接调用宿主 `wait4`，把状态编码成 Linux 格式 | 未实现 |
| 进程组和会话 | 2654，经 `job_call`（263）→ `instance_jobs.c:24` → `core/job_control.c:168`；实例外返回 `ENOSYS` | 未实现 |

**做什么。**

1. `core/sys_exec.c` 的 `sys_execve`：
   - 拷贝路径、`argv`、`envp`（用现有的 `guest_copy_string_vector`）。
   - 通过阶段 4 的文件打开接口打开目标；阶段 4 完成前先用一个临时的宿主原语 `open_executable`。
   - 检查可执行位，解析 shebang（取自 `parse_shebang`），最多递归一层。
   - 读 ELF 头并规划（`elf_plan_executable`），需要解释器时打开解释器。
   - 调用 `host->replace_image`，传入：

```c
typedef struct KernelExecImage {
    GuestFdResource program, interpreter;   // 已打开的文件
    const char *path;                        // 给 AT_EXECFN 和 /proc/self/exe
    size_t argc; char **argv;
    size_t envc; char **envp;
} KernelExecImage;
```

   - 成功后在 `core/` 里做：`guest_fd_close_on_exec`、`kernel_signal_on_exec`、SysV 分离、更新 `KernelVfs` 的进程信息（`kernel_vfs_set_process_info`）、重置 `KernelTask` 的备用栈和 robust list。
2. `replace_image` 的平台实现只做：卸载旧镜像、让执行后端安装新镜像、构造初始栈（`guest_initial_stack` 已在 `core/`）、设置入口。macOS 的实现是精简后的 `replace_program`；Windows 的实现保留"只接受预先传入的目标"和"拒绝解释器"这两个限制，以 errno 返回。
3. `sys_fork`（由 3d 的 `sys_clone` 在没有线程标志时调用，以及 x86-64 的 `fork`、`vfork`）：调用 `host->fork_process`，在子进程里由 `core/` 重置信号状态、futex 表、SysV 附着；fd 事件的重建留在平台（`darwin_fd_events_after_fork`）。Windows 的 `fork_process` 返回 `-ENOSYS`。
4. `sys_wait4`、`sys_waitid`：选项校验和状态编码在 `core/`，调用 `host->wait_child`。
5. 进程组和会话：参数处理在 `core/`，调用 `host->job_control`。

**完成标准。** 7 个枚举项删除；`darwin_guest.c` 里没有 `parse_shebang`。至此阶段 3 涉及的枚举项全部删除，`GuestOperation` 里只剩文件类和 socket 类。

**验证用例。** `fixtures/fixed_exec_aarch64.S`、`exec_target_x86_64.S`、`fork_x86_64.S`；`instance.*`；`cli.*`（shell 管道大量使用 `fork` 加 `execve`）；gVisor 的 `exec`、`fork`、`wait`、`setpgid`、`setsid`。

## 本阶段完成后的状态

- `darwin_guest.c` 的 `operation()` 只剩文件类操作。
- `fixed_native.c` 的 syscall 入口不再按 syscall 号拦截，除 `rt_sigreturn` 外全部交给 `linux_aarch64_syscall`。
- 三个 worker 对同一个 syscall 的行为差异只来自 `HostHal` 原语的能力差异（例如 Windows 的 `fork_process` 返回 `ENOSYS`），不来自各自的语义实现。
