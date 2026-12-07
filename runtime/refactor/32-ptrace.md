# 32. ptrace：在 core 里做一次，所有宿主共用

状态：设计。现在所有 worker 的 `ptrace` 都返回 `ENOSYS`（90-known-defects.md，"macOS x86-64 worker（Rosetta）并入实例后"）。

## 1. 为什么重做

原来只有 Rosetta worker 有 ptrace（`host/darwin/ptrace.c`，约 400 行，随 afc0151d 删除），靠 macOS 专有的"家族信箱"：

- 语义在宿主里：停止、等待、寄存器、事件都写在 `host/darwin/`，违反"语义在 core，一次"；
- 只有合成的 `PTRACE_EVENT_STOP`：没有信号投递停止（signal-delivery-stop），`PTRACE_CONT` 的信号参数被忽略，所以 gdb 的断点（`int3` → SIGTRAP → 停）、`PTRACE_ATTACH`（SIGSTOP）都不对；
- 没有 `POKEDATA`、`SETREGS`、`SINGLESTEP`、`GETSIGINFO`，也没有 `process_vm_readv`、`/proc/PID/mem`。

现在每个宿主的进程都属于实例：进程表在共享内存里，进程之间的信号排在进程表里、由接收方宿主进程的中继线程（`kernel_signal_relay`）取走投递，停止靠线程在 core 里"停靠"（`kernel_signal_park`）。ptrace 需要的东西 core 已经全有了，宿主不需要新的原语。

目标：strace、gdb（断点、单步、改寄存器、改内存）、LTP 的 ptrace 用例、`tests/elf-runtime/fixtures/ptrace*_x86_64.c` 在 Linux、Windows x64、macOS 三个宿主上同一套代码通过。

## 2. Linux 的语义（要做到的）

以 Linux 6.x 的 `kernel/ptrace.c`、`kernel/signal.c` 为准，原生 Linux 是对照。

| 概念 | Linux 的行为 |
| --- | --- |
| 跟踪关系 | 按线程：每个被跟踪的线程（tracee）有一个跟踪者线程（tracer）。tracer 所在的线程组用 `waitpid` 收 tracee 的停止。不能跟踪自己线程组的线程 |
| 建立 | `PTRACE_TRACEME`（父进程成为 tracer）；`PTRACE_ATTACH`（发 SIGSTOP）；`PTRACE_SEIZE`（不发信号，可带选项）。权限：`ptrace_may_access(PTRACE_MODE_ATTACH_REALCREDS)`，即现有的 `kernel_ptrace_may_attach` |
| 停止的种类 | 信号投递停止（tracee 要投递任何信号前，SIGKILL 除外）；组停止（job control）；系统调用停止（`PTRACE_SYSCALL`，进入和返回各一次）；事件停止（`PTRACE_EVENT_FORK/VFORK/CLONE/EXEC/VFORK_DONE/EXIT/STOP`）；`PTRACE_SINGLESTEP` 后的 SIGTRAP |
| 报告 | tracer 的 `waitpid` 看到 `WIFSTOPPED`，`status = sig << 8 \| 0x7f`，事件停止再或上 `event << 16`；`TRACESYSGOOD` 时系统调用停止的 sig 为 `SIGTRAP \| 0x80`。tracer 收到 SIGCHLD（`CLD_TRAPPED`）。非主线程的 tracee 要 `__WALL` 才等得到 |
| 停止时 | tracer 可读写寄存器、内存、siginfo、信号掩码；系统调用进入停止时改 `orig_rax` 可以换掉或跳过（-1）这次调用 |
| 恢复 | `PTRACE_CONT/SYSCALL/SINGLESTEP/DETACH` 的 `data` 是要注入的信号：在信号投递停止时替换原信号（0 = 吞掉），在别的停止里被忽略 |
| 自动跟踪 | `TRACEFORK/VFORK/CLONE`：新任务一出生就被同一 tracer 跟踪，先停在 SIGSTOP（SEIZE 的是 `PTRACE_EVENT_STOP`） |
| execve | 非 SEIZE 且没有 `TRACEEXEC` 时，exec 成功后给 tracee 发 SIGTRAP |
| 退出 | tracee 退出时 tracer 先收到退出报告；tracer 不是父进程时，父进程在 tracer 收走之后才看到。tracer 退出时 tracee 自动 detach |
| SIGKILL | 永远不停，tracee 在任何停止里都立即结束 |
| 内存访问 | `PEEK/POKE`、`process_vm_readv/writev`、`/proc/PID/mem` 都按 tracer 的权限访问 tracee 的地址空间，后两者不要求 tracee 停着 |

## 3. 结构

### 3.1 状态在进程表里

tracee 的跟踪状态放在实例的进程表（`KernelPidTable`）里，所有宿主进程都能看见，和 pid、父子关系、等待状态是同一个所有者、同一把锁：

```c
// 与 records[] 同下标：tracee 线程的跟踪状态。
typedef struct {
    int32_t tracer;          // 跟踪者线程的 tid，0：没有被跟踪
    uint64_t tracer_identity;// 那次分配的 identity，防 tid 复用
    uint32_t options;        // PTRACE_O_*
    uint8_t seized, resume;  // SEIZE 建立；恢复方式（CONT、SYSCALL、SINGLESTEP）
    uint8_t phase;           // RUNNING、STOP_REQUESTED、STOPPED、EXITED（KernelPtracePhase）
    uint8_t point;           // 停在哪里（KernelPtracePoint）
    int32_t status;          // 报给 waitpid 的状态
    uint32_t report;         // 还没报给 tracer 的 wait
    int32_t inject;          // 恢复时注入的信号（信号投递停止用）
    uint64_t event_message;  // PTRACE_GETEVENTMSG
    LinuxSignalfdSiginfo siginfo; // 信号投递停止的信号（GETSIGINFO / SETSIGINFO）
} KernelPtraceRecord;
```

现有的 `KernelPtraceStop`（`core/task/ptrace.h`）就是它的前身；`kernel_ptrace_publish` 的状态机保留下来，搬到进程表的锁下面。表的版本号加一（`KERNEL_PID_TABLE_VERSION`）。

### 3.2 tracee 在 core 里停住

一次 ptrace 停止就是一个线程的停靠，和现在 job control 的停止、快照的冻结用同一个机制（`kernel_signal_park`），只是按线程而不是按进程：

- `KernelTask` 加一个 `traced` 标志（只有被跟踪的线程才付出代价，热路径上一个字读）；
- 停止点调用 `kernel_ptrace_stop(task, regs, point, signal, message)`：在表里发布状态、通知 tracer（第 3.4 节），然后像停靠一样放开锁，在 `process->signal_events` 上睡，直到表里自己的 `phase` 回到 RUNNING，或收到 SIGKILL；
- 醒来后读回 tracer 可能改过的寄存器（停靠时它们就在 `task->regs`），以及要注入的信号。

**和 perf 共用观察层，不碰 perf 的性能。** perf（`core/perf/`，perf-events.md）已经在同样的点上观察任务：系统调用进入、返回，exec，线程结束。两者只在"看到之后做什么"上不同：perf 异步、单向（写样本，任务不停），ptrace 同步、双向（任务停下，等 tracer 读写、决定信号）。所以 ptrace 不建在 perf 事件之上，而是和 perf 共用它的闸门和每任务列表：

- **闸门**：一个被跟踪的线程和一个计数任务的 perf 事件一样，算进 `KernelPerfGate.tasks`，并推进 `generation`。热路径仍是 `linux_*_syscall` 里读一个字（`kernel_perf_tasks`），`run_syscall` 的代码不变，不加第二个判断；
- **每任务列表**：`KernelPerfTask` 按 `generation` 重建时，顺带记下这个线程是否被跟踪（一个位，和 `count` 在同一条缓存行）。`kernel_perf_counted` 的判断式不变；它为真时进 `run_checked(counted)`，那里在调用 perf 的钩子之外，多一个"是否被跟踪"的分支。这个分支只出现在已经被计数或被跟踪的任务上（perf-events.md 里约 139 ns 那一档），不出现在没有观察者、或有观察者但本任务不被计数的路径上；
- **观察点**：exec、线程结束等处已有的 `kernel_perf_*` 调用旁边加 ptrace 的调用，各自只在自己的闸门（`software`、任务列表）打开时才进去，互不经过对方的代码。

验收（每一步都做，结果写进本节）：在同一台机器上交错测量改动前后，复现 perf-events.md"测量"表的五档 getpid（无事件；他人被计数；本进程被计数不采样；本进程采样进环）和 `sys.pipe-rw`，每一档都要在噪声以内；并对比 `run_syscall` 的反汇编，应当逐字节相同。任何一档变慢，就改实现，不放宽验收。

停止点全部在 core：

| 停止 | 位置 |
| --- | --- |
| 信号投递停止 | `sys_signal.c` 的 `deliver`：取到一个信号、执行动作之前 |
| 系统调用进入、返回 | `core/syscall.c` 的 `run_checked`，在 seccomp 之后、分派之前；`kernel_syscall_exit` 里返回值写回之后。和 perf 的 `run_gated` 一样另走一条冷路径，未被跟踪的线程不受影响 |
| fork/vfork/clone 事件 | `kernel_clone_task` 成功之后（父线程停，消息是新 pid）；新任务出生即带跟踪 |
| exec 事件 | `kernel_process_exec` 之后、新程序第一条指令之前 |
| exit 事件 | `kernel_task_exit` 之前（`PTRACE_O_TRACEEXIT`） |
| `PTRACE_INTERRUPT`、ATTACH 的 SIGSTOP | 线程被打断（`HostThread.interrupt`），在下一个安全点（系统调用边界或引擎安全点）进入停止，和 job control 停止的到达方式相同 |
| 单步 | 引擎在一条指令后产生 SIGTRAP（`TRAP_TRACE`），走信号投递停止 |

### 3.3 tracer 的请求由 tracee 所在的宿主进程执行

tracer 和 tracee 通常在不同的宿主进程里，tracer 不能直接读 tracee 的内存和寄存器。不引入任何宿主原语（Linux 的 `process_vm_readv`、Windows 的 `ReadProcessMemory`、Mach 的 `vm_read` 各不相同，权限模型也不同），而是让 **tracee 所在宿主进程的中继线程** 代为执行：

1. 实例里有一池请求通道（`KernelPtraceChannel`，放在实例共享内存里，比如 32 个，每个带 16 KiB 数据区）。tracer 线程占一个通道，写入请求：目标 tid、操作（读内存、写内存、读寄存器、写寄存器、读写 siginfo、读写信号掩码）、地址、长度、数据；
2. 按进程表里目标的 `host` 按门铃（`KernelProcessTable.ring`，进程间信号已经在用）；
3. 目标宿主进程的中继线程醒来（`kernel_signal_relay`），除了取排队的信号，再执行发给本宿主进程的 ptrace 请求：
   - 内存：按 `KSYS_LOCK_MM_READ`（读）或写锁取地址空间，用 `guest_copy_in` / `exec_copy_out`（后者通知引擎丢掉被改写的翻译，`POKETEXT` 写断点因此立即生效）；
   - 寄存器、siginfo、掩码：目标线程必须在 ptrace 停止里（停靠中，`task->regs` 有效），在 SIGNAL 锁下读写；
4. 中继写回结果，按 tracer 的宿主进程通知（`KernelProcessTableHost.notify`，"在共享内存的一个字上唤醒"）；tracer 在这个字上睡（`KernelProcessTableHost.wait`，可被 tracer 自己的信号打断）。

这样内存类请求不需要 tracee 停着，所以 `process_vm_readv/writev`、`/proc/PID/mem` 用的是同一条通道。同一宿主进程里的 tracer 和 tracee（比如跟踪一个 vfork 子进程）也走同一条路，不分两套。

代价：一次 `PEEKDATA` 往返是两次跨进程唤醒（门铃、通知），预计几十微秒，原生约 1 微秒。strace 读字符串用 `process_vm_readv`，一次最多 16 KiB，所以实际开销取决于往返次数而不是字节数。要做的时候按 `tests/perf/README.md` 量 `strace -f` 一个 shell 脚本相对原生的倍数。

### 3.4 等待和 SIGCHLD

- tracee 停止时，进程表在锁下设好状态和 `report`，给 tracer 的进程记录的 `events` 加一，并把 `CLD_TRAPPED` 的 SIGCHLD 排给 tracer 的进程（`kernel_ptable_queue_signal`）；
- `kernel_ptable_wait_once` 在找子进程之外，再找 tracer 属于调用者（或 `__WNOTHREAD` 时就是调用线程）的 tracee：有 `report` 的就返回它的 tid 和状态，`WNOWAIT` 不清 `report`；
- tracee 退出：tracer 不是父进程时，先给 tracer 报退出（僵尸对父进程暂不可见），tracer 收走或 detach 之后再按普通退出通知父进程；
- tracer 退出（`kernel_ptable_exit`）：它的 tracee 全部 detach，停着的恢复运行（有待处理的组停止的仍停着，同 Linux）。

### 3.5 寄存器

寄存器格式是 guest ABI 的事，放进 `GuestAbi`：

```c
// Linux 的 NT_PRSTATUS（user_regs_struct / user_pt_regs）与 GuestContext 互转；
// 线程基址（x86-64 的 fs_base、gs_base，aarch64 的 tpidr_el0）由 `base` 给出和收回。
size_t ptrace_regs_size;
void (*ptrace_regs_get)(const GuestContext *regs, const uint64_t base[2], int64_t orig_syscall, void *out);
int (*ptrace_regs_set)(GuestContext *regs, uint64_t base[2], int64_t *orig_syscall, const void *in);
// NT_PRFPREG（x86-64 的 user_fpregs_struct，aarch64 的 user_fpsimd_state），从 xsave 区或向量寄存器。
size_t ptrace_fpregs_size;
void (*ptrace_fpregs_get)(const GuestContext *regs, void *out);
int (*ptrace_fpregs_set)(GuestContext *regs, const void *in);
```

线程基址在引擎的线程状态里，不在 `GuestContext` 里：每个 worker 已经为 `arch_prctl`、`set_tls`、快照读写它，加一个 `GuestHost` 成员 `thread_base(task, get/set)` 即可，这是唯一一处每个 worker 要接的（已有的函数，接线而已）。`abi/x86_64/ptrace.h` 的 `linux_x86_ptrace_regs` 并入。`PEEKUSER/POKEUSER` 按 `struct user` 的偏移映射到同一组寄存器（x86-64 的调试寄存器读为 0、写返回 `EIO`，见第 6 节）。

### 3.6 引擎

- **改代码**：`POKETEXT` 经 `exec_copy_out` 写入，引擎已有的写监视和 `invalidate` 会丢掉旧翻译，下次执行看到 `int3`。不需要新接口；
- **单步**：x86-64 引擎已经支持 guest 的 TF（`engine/shadow/x86_64.c`，`TRAP_TRACE` 的 SIGTRAP）。`PTRACE_SINGLESTEP` 就是恢复时在寄存器里置 TF、下一次停止时清掉，和 Linux 的 `user_enable_single_step` 一样。aarch64 引擎没有对应的单步（MDSCR_EL1.SS），第一步返回 `EIO`，记进已知缺陷；
- **系统调用跳过**：进入停止后 tracer 把 `orig_rax` 改成 -1，core 不分派，返回值取 tracer 写的 `rax`（Linux 的 `syscall_trace_enter` 返回 -1 时的行为）。

### 3.7 宿主

不需要新原语。用到的都是已有的、每个宿主都实现了的：进程表共享内存、门铃（`ring`）、在共享字上等和唤醒（`KernelProcessTableHost.wait/notify`）、线程打断（`HostThread.interrupt`）、中继线程。所以 Linux、Windows x64、macOS（两个 worker 共用 `darwin_guest.c`）一次接上；Windows ARM64 跟着 AArch64 的 ABI 函数走。

### 3.8 快照

被跟踪的进程不能快照（和 FUSE 挂载一样拒绝，`vmia snapshot` 说明原因），第一版不保存跟踪关系。

## 4. 系统调用和请求

| 请求 | 第一版 | 说明 |
| --- | --- | --- |
| `TRACEME`、`ATTACH`、`SEIZE`、`DETACH`、`KILL` | 是 | 权限用 `kernel_ptrace_may_attach`；ATTACH 发 SIGSTOP |
| `CONT`、`SYSCALL`、`SINGLESTEP`、`LISTEN`、`INTERRUPT` | 是 | aarch64 上 `SINGLESTEP` 为 `EIO` |
| `PEEKTEXT/DATA`、`POKETEXT/DATA` | 是 | 通道 |
| `PEEKUSER`、`POKEUSER` | 是 | 寄存器部分 |
| `GETREGS`、`SETREGS`、`GETFPREGS`、`SETFPREGS` | 是 | x86-64 |
| `GETREGSET`、`SETREGSET` | `NT_PRSTATUS`、`NT_PRFPREG` | `NT_X86_XSTATE`、aarch64 的 `NT_ARM_TLS` 等第二步 |
| `GETSIGINFO`、`SETSIGINFO`、`GETSIGMASK`、`SETSIGMASK` | 是 | |
| `SETOPTIONS`、`GETEVENTMSG`、`GET_SYSCALL_INFO` | 是 | 选项含 `EXITKILL`、`TRACESECCOMP`（与 seccomp 的 `SECCOMP_RET_TRACE` 接上） |
| `PEEKSIGINFO`、`SECCOMP_GET_FILTER`、`GET_RSEQ_CONFIGURATION`、`SET_SYSCALL_USER_DISPATCH_CONFIG` | 否 | `EIO`，记进已知缺陷 |
| `process_vm_readv`、`process_vm_writev` | 是 | 同一通道，`PTRACE_MODE_ATTACH_REALCREDS` |
| `/proc/PID/mem` | 是 | 同一通道 |

`kernel_ptrace` 不再通过 `operate(GUEST_PTRACE)` 绕到 worker，直接在 `core/syscall.c` 的两张表里分派（x86-64 101，aarch64 117），`KernelPtraceOps` 删除。

## 5. 步骤

每一步先写 guest 测试、在原生 Linux 上通过、在 worker 上失败，再实现；每一步 Linux 和 Windows（wine）都跑，macOS 只编译。

1. **状态和等待**：进程表的 `KernelPtraceRecord`；`TRACEME`、`SEIZE`、`ATTACH`、`DETACH`、`INTERRUPT`、`CONT`、`KILL`；按线程停靠；`wait` 和 SIGCHLD；tracer 退出时 detach；信号投递停止和信号注入。测试：新的 `tests/linux/ptrace.c` 的基本用例，LTP ptrace01、02、05。
2. **通道和寄存器**：请求通道、中继执行；`PEEK/POKE`、`GETREGS/SETREGS`、`FPREGS`、`REGSET`、`USER`、`SIGINFO`、`SIGMASK`；`process_vm_readv/writev`、`/proc/PID/mem`。测试：断点（写 `int3`、命中、改回、`rip - 1`）、改寄存器，`elf-runtime` 的 `ptrace_x86_64.c`。
3. **系统调用停止和事件**：`PTRACE_SYSCALL`、`TRACESYSGOOD`、`GET_SYSCALL_INFO`、跳过系统调用；fork/vfork/clone/exec/exit 事件和自动跟踪；`TRACESECCOMP`。测试：`ptrace_syscalls_x86_64.c`、LTP 其余 ptrace 用例、真实的 strace（`strace -f sh -c ...` 的输出与原生逐行对比，去掉地址和时间）。
4. **单步和 gdb**：`SINGLESTEP`；gdb 的 `break`、`step`、`info registers`、`x`、`set var`、多线程。测试：gdb 批处理脚本，原生对照。
5. 性能：`strace -f` 相对原生的倍数，按 `tests/perf/README.md` 交错测量并提交结果。

## 6. 已知会不同的

- 硬件断点、观察点（x86-64 的 DR0–DR7，aarch64 的 `NT_ARM_HW_BREAK`）：引擎没有，`POKEUSER` 写调试寄存器返回 `EIO`；gdb 回退到软件断点，观察点不可用；
- aarch64 单步：见 3.6；
- 跟踪不跨实例：tracer 和 tracee 必须在同一个实例里（进程表的范围），这与 Linux 的 pid 命名空间可见性一致；
- 快照：被跟踪时拒绝（3.8）。
