# 32. ptrace：在 core 里做一次，所有宿主共用

状态：第 1 步已做（见第 5 节）：跟踪关系、信号投递停止、等待、tracer 退出时解除跟踪，在所有 worker 上是同一份代码。寄存器、内存、系统调用停止、事件和单步在后面几步。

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

**建在任务观察层上**（33-task-observe.md）。ptrace 和 perf、seccomp、`--trace` 一样，是"看着线程的系统调用"的观察者之一，它们共用每线程一个的工作字（进程表记录里的 `work`）和同一个慢路径：tracer attach、`PTRACE_SYSCALL`、`PTRACE_INTERRUPT` 都是给 tracee 的字加 REFRESH，tracee 下一次系统调用时算出自己要停在哪里。进入停止在 seccomp 之前，返回停止在 perf 之后，顺序同 Linux。没有被跟踪的线程不付任何代价；perf 的性能按 33 号文档第 5 节验收。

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

### 3.3 对另一个进程的请求：中继线程读写内存，停住的线程读写寄存器

tracer 和 tracee 通常在不同的宿主进程里，tracer 不能直接读 tracee 的内存和寄存器。不引入任何宿主原语（Linux 的 `process_vm_readv`、Windows 的 `ReadProcessMemory`、Mach 的 `vm_read` 各不相同，权限模型也不同，macOS 的 `task_for_pid` 没有授权不能用），而是让目标宿主进程里的线程代为执行（`core/task/remote.h`）：

- **内存**（`PEEK/POKE TEXT/DATA`、`process_vm_readv/writev`、`/proc/PID/mem`）由目标宿主进程的**中继线程**执行（`kernel_signal_relay` 取完排队的信号后调用 `kernel_remote_serve`）。目标停不停都一样：中继线程拿地址空间读锁，和运行中的线程并发读写，与 Linux 的 `access_process_vm` 一样不保证原子性。强制写（下面）也是它做：worker 的 `GUEST_MPROTECT` 约定可以由只有 `process` 的替身任务调用（`core/guest.h`），各 worker 的实现本来就只用进程级的状态；
- **寄存器、信号掩码**（`GETREGS` 一族、`SIGMASK`）由**停住的 tracee 线程自己**执行：它停着时每次问 `kernel_ptrace_hold` 都先取排队的请求（3.2，`35-exec-phases.md` 第 4 节），手里有自己的 `GuestContext`，FS/GS 基址只有它自己能取（`GUEST_THREAD_BASES` 是调用线程的）。

请求记录（`KernelRemoteRequest`，`KernelPidTable.remote`）放在**发请求线程**的槽位里：一个线程同一时刻只有一个同步请求，所以不需要分配；多个进程可以同时读同一个目标。字段是执行者种类、操作、目标、地址、长度、结果、状态（`POSTED`、`TAKEN`、`ANSWERED`）和序号。

数据放在发请求线程槽位对应的**传输块**里（`KernelTransferBlocks`，每槽 16 KiB，共 16 MiB），位于实例共享内存末尾、管道缓冲之后的保留区：Linux 和 macOS 上没碰过的页不占内存；Windows 上这一段只保留不提交，块在第一次使用时由 `Instance.commit_reserved` 提交（原来管道缓冲专用的 `commit_pipe_payload` 改成这个通用名字）。进程表里每槽只多约 60 字节。

流程（`kernel_ptable_remote_call`）：

1. 发请求的线程把输入写进自己的块，在表锁下确认目标（内存：活着的进程，记下它的宿主进程；寄存器：自己的、停着的 tracee），记录置为 `POSTED`，`remote_open` 加一；
2. 唤醒执行者：内存请求按目标宿主进程的门铃（`KernelProcessTable.ring`），寄存器请求推进 tracee 的 `wake` 并 `notify`；
3. 自己在本进程记录的 `events` 字上睡（`KernelProcessTableHost.wait`，放开锁，可被信号打断）；
4. 执行者在表锁下取走请求（`kernel_ptable_remote_take`：置为 `TAKEN`，把输入复制到自己的缓冲），不持表锁执行，再在表锁下确认请求还是那一个（序号、发请求的线程），把结果写进块、置为 `ANSWERED`，推进发请求进程的 `events` 并 `notify`（`kernel_ptable_remote_answer`）；
5. 发请求的线程醒来，取结果，从块里读出返回的数据。

块只有两种写法：发请求的线程在没有请求时写它；执行者只在表锁下、确认请求还在时写它。所以发请求的线程中途死掉（`release` 清掉它的请求、序号加一），即使槽位被新线程复用，迟到的应答也不会写坏新请求的数据。

失败和打断：

- 目标线程或进程结束（`trace_ends` → `remote_ends`：线程或进程结束、`execve` 去掉其他线程时），等着它的请求以 `ESRCH` 结束；
- `remote_open` 为 0 时，中继线程和结束路径都不扫描请求，对不用 ptrace 的程序没有代价；
- 信号在请求被取走之前到来：请求撤回，系统调用返回 `ERESTARTNOINTR`，信号处理完后重新发起（`process_vm_*` 已经完成一部分时返回已完成的字节数）。已被取走的请求不撤回，等到应答为止。

执行的内容：

- 读内存：可读的前缀（`guest_memory_prefix` + `guest_copy_in`），返回读到的字节数；PEEK 读不满 8 字节是 `EIO`，`process_vm_readv` 一个都读不到是 `EFAULT`；
- 普通写：可写的前缀（`guest_copy_out_prefix`，经 `exec_copy_out` 让旧翻译失效），`process_vm_writev` 不带 `FOLL_FORCE`，写代码页是 `EFAULT`；
- 调试器的读写（`PEEK/POKE`、`/proc/PID/mem`）按 Linux 的 `FOLL_FORCE`：guest 能读写的直接读写；目标页 guest 不可读（`PROT_NONE`）或不可写（代码页，写断点）时，把锁扩到 `KSYS_LOCK_ALL`（`kernel_lock_widen`，地址空间写锁，其他线程看不到中间状态），经 worker 的 `mprotect`（`GuestHost.operation(GUEST_MPROTECT)`）临时加上所缺的权限、读写、恢复原权限（区域记录随后合并回原样），再缩回原来的锁（`kernel_lock_narrow`）。每个宿主都已有 `mprotect`，不需要新原语；
- 寄存器、掩码：读写停止时的 `GuestContext` 和任务的信号掩码（3.5）。

目标就是调用者自己时（`process_vm_readv` 读自己、`/proc/self/mem`）直接复制，不发请求。

**`/proc/PID/mem`**（`core/fs/proc_mem.c`）：打开时按 `PTRACE_MODE_ATTACH` 检查（进程自己除外，否则 `EACCES`），并记下进程此刻的地址空间号（`kernel_ptable_space`：`KernelPidTable.spaces`，每次 `execve` 加一，此时还在等的内存请求一律 `ESRCH`）。读写的偏移就是地址（`lseek` 支持 `SEEK_SET`、`SEEK_CUR`），读写都按 `FOLL_FORCE`，到第一个做不了的字节为止；一个字节都做不了是 `EIO`；目标换了程序或已结束，读写返回 0，与 Linux 的 `mem_rw` 相同。权限按 `PTRACE_MODE_ATTACH_FSCREDS`（`kernel_ptrace_may_attach` 的 `creds` 参数：ptrace、`process_vm_*` 和 perf 用真实身份，打开 `/proc` 的文件用文件系统身份，同 Linux）。它的打开文件描述和 `/dev` 的设备一样（`core/fd/shared_status.h`）：只有一个进程持有时是进程自己的；fork 或经 `SCM_RIGHTS` 传给别的进程后放进实例（`KernelDescriptionStatus`，多了一个 `position`），位置大家共用，别的进程由 procfs 的 `adopt_description` 按描述里的 pid 和地址空间号重建文件。快照遇到它拒绝。

一次往返是两次跨进程唤醒（门铃或 `wake`，然后是 `events`）。大块传输按 16 KiB 一段往返。`strace -f` 一个 shell 脚本相对原生的倍数在第 5 步量（`tests/perf/README.md`）。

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

实际的成员是 `ptrace_regs_bytes`、`ptrace_fpregs_bytes` 和上面四个函数（`abi/x86_64/ptrace.c`、`abi/aarch64/ptrace.c`），外加 `ptrace_user_bytes`、`ptrace_user_debug`：x86-64 的 `struct user` 的大小（912）和调试寄存器的偏移（848），`PEEKUSER/POKEUSER` 按它把偏移映射到同一组寄存器（调试寄存器读为 0，只能写 0，其他位置读为 0、写返回 `EIO`，同 Linux 的 `arch_ptrace`）；AArch64 为 0，它的 Linux 没有 `PEEKUSER` 和 `GETREGS` 这一族，都返回 `EIO`。

x86-64 的 FS、GS 基址在引擎的线程状态里，不在 `GuestContext` 里：worker 操作 `GUEST_THREAD_BASES`（`core/guest.h`，读或写调用线程的两个基址；Linux、Windows x64、Rosetta worker 接了，引擎侧是 `x86_shadow_thread_bases`）。AArch64 的 `tpidr_el0` 在 `GuestContext` 里，worker 返回 `ENOSYS` 即可。`orig_rax` 是停止所在的系统调用号（信号投递停止在系统调用返回时是它，其他时候 -1），由 `deliver` 传给 `kernel_ptrace_stop_signal`，停着时记在 `task->trace_stop.syscall`；tracer 改它暂时不影响重启（第 3 步的系统调用停止才用到）。

`GUEST_THREAD_BASES` 和强制读写内存时的 `GUEST_MPROTECT`（`core/task/remote.c`）都经过 tracee 进程自己的 `KernelProcess.guest_host`。窗口模式下进程内 fork 出来的 guest 进程（22 号文档第 15 节）由 worker 的 `make_process` 建，它也必须填上自己的 `guest_host`：Windows x64 worker 原来只在启动、恢复和宿主 fork 的路径上填，进程内的子进程是 NULL，于是 `GETREGS` 读出的 FS 基址是 0、`SETREGS` 返回 `EIO`（wine 下 `--debug window=linear` 的 `getregs`、`breakpoint`、`setregs-resume`）。

### 3.6 引擎

- **改代码**：`POKETEXT` 经 `exec_copy_out` 写入，引擎已有的写监视和 `invalidate` 会丢掉旧翻译，下次执行看到 `int3`（代码页的写法见 3.3）。不需要新接口；
- **同步信号**：`int3` 的 SIGTRAP、缺页的 SIGSEGV 这类强制信号（`force_signal`）也先进入信号投递停止，tracer 可以吞掉、换掉或放行，同 Linux（`force_sig` 排队后在 `get_signal` 里经 `ptrace_signal`）；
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

1. **状态和等待**（已做）：进程表的 `KernelPtraceRecord`（`KernelPidTable.ptrace`，与记录同一个槽位）；`TRACEME`、`ATTACH`（给线程发 SIGSTOP）、`SEIZE`、`DETACH`、`CONT`、`KILL`、`SETOPTIONS`（先只记下）、`GETEVENTMSG`、`GETSIGINFO`、`SETSIGINFO`；信号投递停止（`sys_signal.c` 的 `deliver`：取到信号、执行动作之前），恢复时传入的信号可以原样投递、换成别的或吞掉，换了的信号来自 tracer（`SI_USER`），新信号被阻塞时重新挂起；被跟踪线程收到被忽略的、或默认致命的信号也先停下（`arrives`）；`wait` 在找子进程之前先找调用者的 tracee，ptrace 停止不看 `WUNTRACED`，只报一次，非主线程要 `__WALL`；停下时 tracer 的进程收到 SIGCHLD（`CLD_TRAPPED`）；tracer 的进程或线程结束时，它的 tracee 被解除，停着的恢复运行。

   停下的做法和第 3.2 节不完全一样：tracee 在自己记录的 `wake` 字上等（`KernelProcessTableHost.wait`，放开锁），不在进程的 `signal_events` 上；但和作业控制停止一样，是宿主在投递之后的 `kernel_signal_park`/`kernel_signal_hold` 里等：投递在停止处返回宿主，`kernel_signal_hold` 先问 `kernel_ptrace_hold`，放行后接着投递（`35-exec-phases.md` 第 4 节）；tracer 恢复它时改记录、推进 `wake`，再用 `KernelProcessTableHost.notify` 唤醒 tracee 所在的宿主进程。这两个原语每个宿主本来就有（`wait4` 用的就是它们），跨宿主进程可用。SIGKILL 不需要叫醒它：它的默认动作由宿主立即执行。

   测试：`tests/linux/ptrace.c`（15 项，原生和 Linux worker 都通过，`tests/linux/run.sh` 的 `shadow-ptrace`；Windows worker 在 wine 下与原生逐行对比，`tools/wine_smoke.sh`）。LTP 的 ptrace01、03、05、06 在 Linux worker 上通过（原来是 ENOSYS）；ptrace07 到 10 要寄存器和硬件断点。

   没做的：`PTRACE_INTERRUPT`、`LISTEN` 和 job control 的组停止在被跟踪时的报告方式；tracer 不是父进程时，tracee 的退出先报给 tracer（现在只报给父进程）；`PTRACE_O_EXITKILL`。
2. **寄存器和内存**（已做）：对另一个进程的请求（3.3）；`PEEKTEXT/DATA/USER`、`POKETEXT/DATA/USER`、`GETREGS/SETREGS`、`GETFPREGS/SETFPREGS`、`GETREGSET/SETREGSET`（`NT_PRSTATUS`、`NT_PRFPREG`）、`GETSIGMASK/SETSIGMASK`；写代码页按 `FOLL_FORCE`；强制信号（断点的 SIGTRAP）先停给 tracer；`process_vm_readv/writev`（目标不必停着，权限同 `PTRACE_MODE_ATTACH_REALCREDS`，部分完成返回已完成的字节数）。

   测试：`tests/linux/ptrace.c` 共 49 项（读写数据、读未映射地址 `EIO`、`GETREGS` 的 `orig_rax`/`rax`/`fs_base`、`PEEKUSER`、`GETREGSET`、`GETFPREGS` 的 MXCSR、`GETSIGMASK`、改 `rax`、写 `int3`、命中后 `rip` 是断点加一、改回代码并退回 `rip` 继续；对一个在 `read` 里睡着的子进程 `process_vm_readv` 100 KiB（跨多个传输块、分两段本地缓冲）、读未映射地址 `EFAULT`、读到一半遇到未映射返回部分字节数、`flags` 非零 `EINVAL`、不存在的进程 `ESRCH`、读自己、`process_vm_writev` 后子进程看到新值、写子进程的代码 `EFAULT`；一次投递里的两次停止、停在被信号打断的 `read` 里（放行和吞掉两种，之后 `read` 重启）），原生、Linux worker 和 wine 下逐行相同。LTP 的 ptrace01、03、05、06 和 process_vm_readv02、03、process_vm_writev02 在 Linux worker 和 wine 下都通过；ptrace07 要 `NT_X86_XSTATE`，08 到 10 要调试寄存器。

   `/proc/PID/mem`（见 3.3）：测试加了 11 项（`pread`、`lseek` 后 `read`、未映射地址 `EIO`、写子进程代码再读回并改回、`pwrite`、`PROT_NONE` 的页 `process_vm_readv` 是 `EFAULT` 而它读得出、fork 子进程的 `read` 移动父进程的位置、`/proc/self/mem`、子进程看到写入、子进程 `execve` 之后旧描述符读到 0）。`FSCREDS` 没有测试：测试以 root 运行，`CAP_SYS_PTRACE` 让两种身份都通过。`PROT_NONE` 那一项在 wine 下暴露了 Windows worker 的 fork 不复制不可读私有页的内容（子进程看到的是 0），已在 `host/win32/fork.c` 修正，并有独立的 smoke 检查 `fork-prot-none`。

   没做的：`NT_X86_XSTATE` 和 AArch64 的 `NT_ARM_TLS` 等其他寄存器组；`PEEKSIGINFO`。
3. **系统调用停止和事件**：`PTRACE_SYSCALL`、`TRACESYSGOOD`、`GET_SYSCALL_INFO`、跳过系统调用；fork/vfork/clone/exec/exit 事件和自动跟踪；`TRACESECCOMP`。测试：`ptrace_syscalls_x86_64.c`、LTP 其余 ptrace 用例、真实的 strace（`strace -f sh -c ...` 的输出与原生逐行对比，去掉地址和时间）。
4. **单步和 gdb**：`SINGLESTEP`；gdb 的 `break`、`step`、`info registers`、`x`、`set var`、多线程。测试：gdb 批处理脚本，原生对照。
5. 性能：`strace -f` 相对原生的倍数，按 `tests/perf/README.md` 交错测量并提交结果。

## 6. 已知会不同的

- 硬件断点、观察点（x86-64 的 DR0–DR7，aarch64 的 `NT_ARM_HW_BREAK`）：引擎没有，`POKEUSER` 写调试寄存器返回 `EIO`；gdb 回退到软件断点，观察点不可用；
- aarch64 单步：见 3.6；
- 跟踪不跨实例：tracer 和 tracee 必须在同一个实例里（进程表的范围），这与 Linux 的 pid 命名空间可见性一致；
- 快照：被跟踪时拒绝（3.8）。
