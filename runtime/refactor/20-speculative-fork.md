# 推测式 fork：没有写时复制的宿主上的 fork

本文是设计。第 11 节的第 1、2 步已经实施，第 13 节是它们的记录（设计改动、测量、与本文原先说法的出入）；第 3、4 步暂停（第 13.3 节）。其余各节的行号和函数名对应提交 `870b55c`（`integ`）。第 12 节列出代码和最初的模型对不上的地方，以及本文怎样处理。

## 0. 结论

- **只用于没有写时复制 fork 的宿主**，即 Windows 的 x64 worker（ARM64 worker 今天根本没有 `fork`：`GUEST_FORK` 返回 `ENOSYS`，`windows_run_fork` 拒绝启动；它只需要能编译、共用 core）。宿主在 `HostProc` 里声明这项能力；Linux 和 macOS 的 worker 不声明，永远不进这条路。机制在 core：`core/spec_fork.{h,c}`，建在 `core/task/vfork.c` 的模型上（子进程有自己的 `KernelProcess`、pid、描述符表副本、信号处理方式，在 fork 的那个线程上运行）。
- **fork 不立刻造宿主进程。** 子进程先在父进程的线程上、在父进程的内存里运行（"推测"），父进程的其他线程停在安全点。推测以四种方式之一结束：子进程 `execve`（新程序放进一个宿主进程，不拷贝内存）、子进程退出（不需要宿主进程）、子进程被信号杀死（同今天的 vfork 子进程）、**物化**（用今天的拷贝路径从子进程当前的内存造一个真正的 fork 子进程，它从推测停下的地方继续）。四种结束之后父进程都**回滚**：记下的页写回原样，页保护还原，线程放行，`fork` 返回子进程的 pid。
- **最坏情况等于今天的代价加一点开销。** 物化不丢掉子进程已经做的事，它只是"晚一点的 fork"；多出来的是保护和回滚的开销，以及父进程晚返回的那段时间（有时间预算封顶）。
- **写记录分两级。** 第一级（正确性的基础）：推测开始时把所有可写的私有区域按区域设成只读，第一次写某页时异常处理把原页存进撤销日志，再把这页设回可写；guest 指令、原子操作、串操作、向量存储、XSAVE，以及 worker 自己的 C 代码写 guest 内存（`guest_copy_out` 之类）都由它覆盖。宿主内核直接写 guest 缓冲区（`ReadFile`、`recv` 等）不产生异常，所以第一级还要在 `guest_memory_prefix(..., GUEST_WRITE)` 上预先记录（第 5.2 节，这是与最初模型不同的一处）。第二级是优化，只在测量证明值得时才做：先做按"上次写了哪些页"的预记录（2a），翻译器的存储检查（2b，单独的翻译模式）排在最后，并有明确的放弃条件。
- **物化的触发**用白名单：推测中的子进程只能执行一张表里的系统调用；表外的、会睡眠的、会改地址空间的、会建线程的，以及时间预算用完，都先物化，再在新进程里重新执行那条系统调用（`exec_vfork_child` 今天已经这样做 `execve`）。
- **两个前置修正**本身就有收益，排在最前：(1) vfork 子进程的 `execve` 今天要拷贝整个内存到新 worker 再重做一次 `execve`，改为把已经准备好的程序交给新 worker；(2) `MADV_WIPEONFORK` 和 `MADV_DONTFORK` 今天在 Windows 上完全没有记录，`fork` 也不理会它们。
- **worker 池**（预先启动、等待接收状态的 Windows worker）是 `execve` 出口和物化的依赖，不是本设计的一部分，第 8 节只画出它的接口。

## 1. 动机

Windows 没有写时复制的 `fork`。今天的 Windows worker 用 `spawn_child`（`host/win32/shadow_x86_64.c`）实现 `fork`：把 guest 的全部私有内存、寄存器、描述符和 worker 的状态写进一个可继承的 section（`host/win32/fork.c`），`CreateProcessW` 启动一个新的 worker，新 worker 读 section 把一切放回原处（`restore_fork`）。vfork 子进程的 `execve` 也走这条路（`exec_vfork_child`）：先拷贝整个内存造出子进程，子进程再重新执行一次 `execve`。

### 1.1 wine 下的测量

wine 是 Linux 上的 Win32，它的系统调用和进程创建都不是 Windows 的，数字只有参考价值。机器：4 核 Xeon 2.3 GHz 的容器，其他任务共用（负载 2–4）；worker 是 `44199ac`（`870b55c` 加第 12 节最后一行的修正）的 engine-test 构建，在 `env -u TMPDIR` 下运行（第 12 节）；每个 case 用 `micro -b 1000` 跑 3 次取中位数，测量时持有 `flock /tmp/claude-0/check.lock`。native 和 Linux worker 的数字取自同一台机器的 `tests/perf/bench.py`（`870b55c`，`--matrix full`，重复 10 次的中位数）。

| case | native | Linux worker | Windows worker，wine | wine / native |
| --- | ---: | ---: | ---: | ---: |
| `sys.getpid`（native 是本次在宿主上直接运行 `micro`） | 70.9 ns | — | 215 ns | 3.0x |
| `proc.thread` | 41.7 µs | 358 µs | 780 µs | 19x |
| `io.walk`（每个目录项） | 0.81 µs | 2.4 µs | 2.19 ms | 2700x |
| `io.small-files`（每个文件） | 6.3 µs | 13.0 µs | 5.84 ms | 930x |
| `proc.fork-exit-wait` | 26.4 µs | 297 µs | 68.6 ms | 2600x |
| `proc.fork-exec` | 48.4 µs | 609 µs | 70.2 ms | 1450x |
| `proc.posix-spawn` | 30.6 µs | 580 µs | 71.8 ms | 2350x |

同一天早些时候负载较轻时，`bench.py` 在同一台机器上测得 wine 下的 `proc.fork-exit-wait` 是 26.5 ms（native 的 1000 倍，Linux worker 是 11 倍）；上表测量时负载在 2.2–3.7 之间，三个进程 case 都约 70 ms。要看的是三者几乎相等：`fork` 加 `_exit`、`fork` 加 `execve`、`posix_spawn` 的时间都是创建一个宿主进程、启动一个 worker 的时间，内存拷贝和 `execve` 本身看不出来。

`proc.fork-exec` 和 `proc.posix-spawn` 在 `870b55c` 的 Windows worker 上根本跑不起来：`execve` 一个固定地址的静态程序，而当前程序占着那个地址，返回 `ENOMEM`（第 12 节的修正）。

同一台机器上用一个独立的 Windows 小程序测了推测式 fork 要用到的宿主原语（`VirtualProtect`、向量化异常处理、`CreateProcessW`）：

| 原语（wine） | 时间 |
| --- | ---: |
| `VirtualProtect` 一个 64 MiB 的已提交区域（其中 2048 页触碰过），只读和可写各一次的平均 | 39–41 µs |
| `VirtualProtect` 一页 | 2.2–2.5 µs |
| 首次写：访问违例，向量化处理函数拷贝这页、`VirtualProtect` 这页为可写，重做写入 | 5.5–6.2 µs |
| 拷贝 4 KiB | 0.4–0.6 µs |
| `CreateProcessW` 一个什么都不做的 exe，再等它结束 | 25.6–26.9 ms |

结论：在 wine 下，一次 `fork` 的时间几乎全部是宿主进程的创建和新 worker 的启动；一次首次写异常（含拷贝一页、`VirtualProtect` 一页）约 6 µs，按区域设一次保护几十微秒，一个 fork 子进程在 `execve` 或 `_exit` 之前通常只写几页到几十页。真 Windows 上 `CreateProcess` 加 worker 启动是毫秒级，异常分发约 2–5 µs，`VirtualProtect` 一页约 1 µs，比例相近。

## 2. 范围

- 宿主在 `HostProc` 里声明：新增可选字段 `const HostSpeculation *speculation`（第 4.6 节）。没有它，core 的 `clone` 走今天的路，一个字节都不变。Linux worker 有真正的 `fork`，macOS worker 用宿主的 `fork`，都不填。
- 只有 `fork`（`clone` 不带 `CLONE_VM`）进推测。`vfork` 和 `posix_spawn`（`CLONE_VM | CLONE_VFORK`）本来就在父进程的线程上运行子进程，保持 `core/task/vfork.c` 的样子，只换掉 `execve` 出口（第 3.2 节）。
- 推测在以下情况直接不做，走今天的拷贝路径：进程有 `MADV_DONTFORK` 的区域（第 7 节）；进程正在冻结或停止；上一次推测因为同一原因物化的次数超过阈值（第 6.3 节的自适应）；`HostSpeculation` 的某个原语失败。

## 3. 现状

### 3.1 vfork 模型（`core/task/vfork.c`）

`kernel_vfork_start` 给子进程一个 `KernelProcess`（`KernelVforkChild`，宿主可以把它嵌进自己的结构，Windows 是 `WindowsVfork`），调用线程从父进程的线程表移到子进程上：子进程有自己的 pid（`kernel_clone_task` 在进程表里给出，宿主进程是父进程的）、描述符表和文件状态的副本（`guest_fd_table_copy`、`kernel_files_inherit`）、处理方式的副本、空的待决信号。父线程的寄存器、信号掩码、备用栈、凭据和待决信号存进 `KernelVfork`，`kernel_vfork_join` 时还给父线程。子进程结束有三条路：`kernel_vfork_exit`（只在进程表里结束）、宿主让它变成自己的进程（`execve`）、信号的默认动作（`kernel_vfork_kill`，在线程投递信号时生效）。推测式 fork 原样复用这些。

vfork 和推测的两点不同：vfork 子进程的写入父进程要看见（`posix_spawn` 的错误码就是这样传回的），推测子进程的写入要撤销；vfork 时父进程的其他线程照常运行（父子共享内存，Linux 也如此），推测时它们必须停住，否则回滚会抹掉它们的写入，它们也会看到子进程的写入。

### 3.2 vfork 子进程的 `execve` 今天拷贝内存

`exec_guest`（`host/win32/shadow_x86_64.c`）发现调用者是 vfork 子进程时，丢掉已经准备好的程序，转到 `exec_vfork_child`：把寄存器改成"重新执行系统调用 59"，用 `spawn_child` 把整个私有内存（包括 8 MiB 的栈区域，`MM_STACK_BYTES`）写进 section，新 worker 恢复内存后重新执行 `execve`。也就是说，`posix_spawn` 今天的代价是一次完整的 `fork` 加一次 `execve`。`execve` 需要的东西（路径、argv、envp）`kernel_exec_copy` 已经拷进了 `KernelProgram`，程序文件 `kernel_program_prepare` 已经打开读好，新进程不需要旧内存。

### 3.3 停线程（`core/task/sys_signal.c`）

`kernel_signal_stop_others(task, KERNEL_STOP_PARK)` 置 `KernelProcess.freezing`，中断其他线程（`HostThread.interrupt`；Windows 上正在运行的线程由 `kick_thread` 引到安全点，睡在可中断等待里的线程被叫醒），它们在下一次进入内核时停在 `kernel_signal_park`，持有的锁全部放开；`held()` 为真时 `kernel_signal_deliverable` 把 `SIGSTOP` 算作可投递，所以每个可中断等待都会醒来。快照的冻结（`kernel_signal_freeze`）用的就是它。

### 3.4 写监视（`engine/shadow/x86_64.c`）

影子引擎从可写内存翻译代码时把那一页设为只读（`X86ShadowHost.protect_page`），写入触发访问违例，`shadow_exception`（`host/win32/shadow_x86_64.c`）先问 `x86_shadow_write_fault`：是被监视的页就丢掉从它翻译的块、把页设回可写、重试写入。这个处理对**任何线程**的写入都生效，包括 worker 自己的 C 代码。推测的写记录要和它共用同一个异常入口（第 5.1.3 节）。

## 4. 状态机

```
            fork（clone 不带 CLONE_VM）
                     │  条件不满足（第 2 节）──────────────► 今天的拷贝路径
                     ▼
      ┌──────── 进入推测 ────────┐
      │ 1. 停住父进程的其他线程（KERNEL_STOP_PARK 的变体）
      │ 2. kernel_vfork_start：子进程的 KernelProcess、pid、描述符表副本
      │ 3. 写记录开始：可写私有区域设只读，WIPEONFORK 区域存档并清零
      │ 4. 启动时间预算
      └────────────┬─────────────┘
                   ▼
            子进程在本线程上运行
     ┌──────────┬──┴──────────┬────────────────┐
     ▼          ▼             ▼                ▼
  execve      _exit /      信号杀死         物化触发
  (exec 出口) exit_group   (killed 出口)    (第 6 节)
     │          │             │                │
     │ 新宿主进程 │ 只在进程表   │ 只在进程表      │ 从当前内存造真正的子进程
     │ 跑新程序  │ 里结束       │ 里结束          │（spawn_child），它从这里继续
     └──────────┴──────┬──────┴────────────────┘
                       ▼
                     回滚
      1. 日志里的页写回原样；从这些页翻译的块作废
      2. 页保护还原（被引擎监视的页保持只读）
      3. kernel_vfork_join：线程回到父进程，寄存器、掩码、fs base 还原
      4. CLONE_PARENT_SETTID 写进父进程内存（此时内存已还原）
      5. 放行其他线程；fork 返回子进程 pid（或物化失败时的 errno）
```

### 4.1 进入

1. **停线程。** 父进程只有一个线程时（shell、make、大多数 fork 调用者）这一步什么都不做。有其他线程时，复用 `kernel_signal_stop_others` 的机制，但不能用 `freezing` 这个标志：快照的 `kernel_signal_thaw` 会把它清零，放走推测期间停着的线程。新增 `KernelProcess.speculating`，`held()` 把它也算进去；推测结束时清零并 `signals_changed`。停线程有代价（每个正在运行的线程一次 `SuspendThread`/`GetThreadContext`/`SetThreadContext`），等待有上限：超过 1 ms 还有线程没停下，放弃推测，放行，走今天的路。
2. **子进程记录。** `kernel_vfork_start`，加一个标记说明这是推测子进程（`KernelVfork.speculative`）。`kernel_clone_task` 里 vfork 的分支（`KERNEL_CLONE_VM`）对推测同样适用：子进程的宿主进程是本进程，发给它的信号在进程表里排队，由本进程的 relay 投递（`kernel_signal_receive` 沿 `KernelProcess.vfork_first`）。
3. **写记录**（第 5 节）。
4. **时间预算**（第 6.2 节）。
5. 子进程的寄存器：父进程的寄存器，`rax` = 0，`CLONE_CHILD_SETTID` 写进（将被回滚的）内存，`CLONE_SETTLS` 设 fs base。和今天 `fork_process` 给 `spawn_child` 的一样。

### 4.2 四个出口

| 出口 | 子进程 | 宿主进程 | 父进程的 `fork` 返回 |
| --- | --- | --- | --- |
| `execve` 成功 | 新程序在新 worker 里从入口开始（第 8 节）；pid 不变 | 一个，来自池或现造 | 子进程 pid |
| `execve` 失败 | 在推测里拿到 errno，继续运行 | 无 | — |
| `_exit`、`exit_group` | `kernel_vfork_exit`：先走 robust list（第 7 节），关描述符，进程表里成为僵尸，父进程收到 `SIGCHLD` | 无 | 子进程 pid |
| 被信号杀死 | 同今天的 vfork（`kernel_vfork_kill`，`end_killed_vfork`），状态是那个信号，core dump 位按进程表的规则 | 无 | 子进程 pid |
| 物化 | `spawn_child` 用子进程当前的寄存器、内存、描述符、处理方式造出真正的子进程；若在系统调用入口触发，寄存器改成重新执行该调用 | 一个（今天的路径，或池） | 子进程 pid；物化失败时 `-EAGAIN`/`-ENOMEM`，子进程在表里丢弃，如同 `fork` 失败 |

`execve` 失败要多看一步：`execvp` 会在 `PATH` 的几个目录上依次 `execve`，前几个 `ENOENT`。错误在父 worker 里就能判定（`kernel_exec_copy`、`kernel_program_prepare` 都在拷贝内存之前），子进程在推测里收到 errno 继续，不需要宿主进程。

### 4.3 回滚

1. 撤销日志里每一页写回原内容（`memcpy`，页此时可写）。
2. 对写回的页调用引擎的失效（`x86_shadow_invalidate` 一类）：子进程可能从它改过的字节翻译了代码，这些块对父进程是错的。没有翻译的页，失效只是一次哈希查找。
3. 还原保护：每个区域恢复它的宿主保护（`windows_image_data_protection`），**然后**把引擎监视着的页重新设只读（引擎的 `watch` 集合是权威）。
4. WIPEONFORK 区域从存档写回。
5. `kernel_vfork_join`，`finish_vfork` 的其余部分（fs base、`clear_tid`、vfork 邮箱）。
6. `kernel_clone_task` 在 `create` 返回之后写 `CLONE_PARENT_SETTID`，这时内存已经是父进程的。Linux 的 `kernel_clone` 也是在复制完之后才写父进程的这个字，子进程看不到它，两者一致。
7. 清 `speculating`，叫醒停着的线程。

撤销日志的存储（页的副本）留给下一次推测复用，不归还给系统。

### 4.4 引擎状态

子进程就在父进程的引擎里运行，它翻译的块留在缓存里，回滚之后父进程和下一个推测子进程都能用（第 4.3 节第 2 步作废的除外）。今天每个 fork 子进程都是新 worker，翻译缓存从空开始；推测把这部分也省掉了。线程的 `X86ThreadState`（fs base、`stage`、`xsave`）属于线程，vfork 的保存和还原已经覆盖 fs base；guest 寄存器由 `KernelVfork.regs`（`context_save`）保存，包括 XSAVE 区。

### 4.5 嵌套

- 推测中的子进程 `fork`：先物化，真正的子进程再在自己的 worker 里 `fork`（它自己可以再推测）。撤销日志不做嵌套。
- 推测中的子进程 `vfork`/`posix_spawn`：允许。vfork 孙进程写的内存就是推测子进程的内存，写记录照常覆盖，回滚到父进程的状态；孙进程 `execve` 走 `execve` 出口（第 3.2 节的修正之后不拷贝内存）。shell 的子 shell 用 `posix_spawn` 跑命令的情形因此不需要物化。

### 4.6 宿主接口

```c
// HostProc.speculation: a host without copy-on-write fork (core/spec_fork.h).
typedef struct HostSpeculation {
    // Sets the host protection of [start, start + size) to read-only (writable 0) or back to what
    // `permissions` (GUEST_*) give. Per region, or per page for the fault path.
    int (*protect)(uint64_t start, uint64_t size, unsigned permissions, int writable);
    // Makes `task`'s process (a speculative child) a host process of its own, from its memory and
    // registers `regs` as they are now: today's spawn_child. The host identity or -errno.
    int64_t (*materialize)(KernelTask *task, const GuestContext *regs);
    // Starts prepared `program` as the child's new image in a host process of its own (section 8):
    // no guest memory goes along. The host identity or -errno.
    int64_t (*spawn_exec)(KernelTask *task, KernelProgram *program);
    // Arms or disarms the time budget: when it runs out, the host interrupts `task`
    // (HostThread.interrupt), which then reaches a safe point.
    void (*budget)(KernelTask *task, uint64_t ns);
} HostSpeculation;
```

宿主的异常处理在 `shadow_exception` 的最前面调 `kernel_spec_write_fault(address)`（第 5.1.3 节）。

## 5. 写记录

### 5.1 第一级：页保护（正确性的基础）

#### 5.1.1 进入时

遍历 `GuestMemory` 的区域（`memory->stack` 和 `memory->regions`）：可写（`GUEST_WRITE`）且不共享（不带 `GUEST_SHARED`）的区域，按区域调用一次 `protect(..., writable 0)`。一个区域在 Windows 上可能跨几个保留（`host/win32/memory.h`：一个区域可能落在已有的保留和新保留里），`VirtualProtect` 不能跨保留，所以宿主按保留切开调用（`windows_commit` 已经这样做）。区域数通常是几个到几十个（静态程序：数据段、bss、堆、栈、TLS 的映射；动态程序再加每个库两三个），所以进入和回滚各几次到几十次系统调用，不随页数增长。

没有访问权限、未提交的页不受影响（`set_protection` 的 lazy 模式：`PROT_NONE` 的页保持保留不提交）。

#### 5.1.2 首次写

写一个只读的页产生 `EXCEPTION_ACCESS_VIOLATION`（写，`ExceptionInformation[0] == 1`）。处理：查日志，页不在日志里且属于推测保护的区域，就把整页拷进日志，按区域权限设回可写，返回 `EXCEPTION_CONTINUE_EXECUTION`，写入重做。覆盖：

- guest 的普通存储、`push`/`call`（影子翻译原样搬运这些指令，`emit_plain`）、引擎自己生成的存储（`emit_push_guest_ret` 写的返回地址，`emit_indirect_jump` 在 guest 栈的红区以下暂存寄存器）。
- 带 `lock` 的原子操作、`xchg`、`cmpxchg`、`cmpxchg16b`：处理器在写之前检查权限，故障时内存没有变化，重做是完整的原子操作。
- `rep movs`/`rep stos`：故障停在出错的那一次迭代，`rcx`/`rdi` 是那一刻的值，重做从那里接着做。
- 向量存储、掩码存储、scatter、`xsave`/`xsaveopt`/`xsavec`/`fxsave`、`movdir64b`：都在写之前检查整个目标，跨页时第二页的故障再处理一次。
- worker 自己的 C 代码（`guest_copy_out`、`core/file_io.c` 的回弹缓冲拷贝、futex 的 `cmpxchg`、`store_tid`）：同一个异常处理，它对任何线程生效。
- 信号帧：`enter_handler` 用 `guest_copy_out` 写 guest 栈，同上。

#### 5.1.3 与写监视、共享代码的顺序

`shadow_exception` 今天第一件事是 `x86_shadow_write_fault`。推测的检查放在它前面：

1. `kernel_spec_write_fault(address)`：不在推测中、或页不属于推测保护的区域，返回 0，往下走。否则记录这页；若引擎没有监视这页，设可写，返回 1（重做写入）；若引擎监视着它，**不**设可写，返回 0。
2. `x86_shadow_write_fault`：引擎照旧丢掉这页的翻译、设可写、返回 1。

回滚时（第 4.3 节第 3 步）先按区域还原，再把引擎 `watch` 集合里的页重新设只读，`released` 集合（`page_add(engine.released, ...)`）里的页保持可写。

#### 5.1.4 宿主内核写 guest 内存：要预记录（与模型不同）

最初的模型假定页保护也覆盖"内核写进 guest 内存"。对 worker 自己的代码是对的，对**宿主内核**不对：`ReadFile`、`recv`、`WSARecv` 这类调用把数据直接写进调用者给的缓冲区时，若页只读，Windows 不产生用户态异常，而是让调用失败（`ERROR_NOACCESS`、`WSAEFAULT`；wine 是 `EFAULT` 转成的 `STATUS_ACCESS_VIOLATION`）。代码里这样的路径：

- `windows_kernel_fd_rw`（`host/win32/win_hal.c`）：`kernel_file_read` 直接读进 `guest_memory_data`。
- `core/net/socket.c` 的 `ops->recvfrom(..., guest_memory_data(...))` 和宿主套接字的 `recv`。
- 将来任何把 guest 指针交给宿主 API 的地方。

`core/file_io.c` 和 `core/sys_file.c` 的读写大多经过 `malloc` 的回弹缓冲，再 `memcpy` 进 guest，那一步是用户态写，没有问题。

处理：每条写 guest 内存的路径之前都会用 `guest_memory_prefix(memory, ..., GUEST_WRITE)` 检查可写（`mapped()`、`tid_word()`、`guest_copy_out` 都是它）。推测中，`guest_memory_prefix` 带 `GUEST_WRITE` 时把检查通过的范围预先记录（拷贝、设可写）。代价只在推测中出现，平时是一次分支。会多记录一些最后没写的页（读失败），无害。第一级就要有这个钩子，不能等到第二级。为了不漏掉以后新加的直接写，推测中宿主 API 返回 `ERROR_NOACCESS`/`WSAEFAULT` 时，worker 在调试构建里断言失败，在发布构建里物化并重新执行那条系统调用。

#### 5.1.5 其他写者

推测中，父进程的其他 guest 线程停着，不写。worker 自己的线程：信箱线程（`drain_mailbox`）不写 guest 内存；vDSO 时钟线程写 vDSO 页，那一页对 guest 只读（`GUEST_READ | GUEST_EXEC`），不在保护范围内；broker 的连接线程不碰 guest 内存。停着的线程发起的重叠 I/O 在它被中断时已经 `CancelIoEx` 并等到完成（`overlapped_io`），不会在推测中写进 guest 内存。

### 5.2 第二级：减少首次写异常（优化，按测量决定做不做）

第一级的开销是每个首次写的页一次异常分发、一次页拷贝、一次 `VirtualProtect`。真 Windows 上约 3–6 µs 一页，wine 上约 6 µs。一个 `fork` 后很快 `execve` 的子进程写几页到几十页，开销几十到几百微秒，相对今天毫秒级的 `fork` 是小数。所以第二级只有在第一级上线、池到位之后，测量显示首次写异常仍占推测式 `fork` 时间的 30% 以上时才做。

#### 5.2.1 2a：按历史预记录

fork 子进程做的事高度重复：同一个 shell 每次 `fork` 都写同一些页（栈顶几页、TLS、libc 的几个全局变量、`errno` 所在的页）。每次推测结束时记下写过的页（按"区域编号 + 页在区域里的偏移"，地址随 ASLR 变也认得出），下一次进入推测时，把上次写过且仍在可写区域里的页先拷进日志、留着可写，只保护其余部分（区域被切成几段，`VirtualProtect` 次数增加，但每段一次）。命中的页省掉异常，猜错的页只多一次拷贝。不改翻译器，代码量小，先做它。

#### 5.2.2 2b：推测专用的翻译模式

存储之前插入一次位图检查，页不在日志里时走慢路径（调用 C 记录这页），快路径几条指令；块在多次 fork 之间缓存；`guest_copy_out` 的钩子即第 5.1.4 节那个；页保护保留为兜底。核对翻译器之后，这一级的工作量比模型估计的大得多：

- **翻译器不知道哪些指令写内存。** `arch/x86_64/decode.c` 只算长度和字段；`emit_plain` 把 ALU、x87、SSE/AVX、普通读写、`push`/`pop` 原样搬运。要加一张"写内存"的分类表：所有 r/m 作目的操作数的 ALU 指令（`00`–`3F` 的偶数组、`80`–`83`、`C0`/`C1`/`D0`–`D3` 移位、`F6`/`F7` 的 `NOT`/`NEG`、`FE`/`FF` 的 `INC`/`DEC`）、`88`/`89`/`C6`/`C7`、`0F 90`–`9F`（`SETcc`）、`0F AB`/`B3`/`BB`/`BA`（`BTS`/`BTR`/`BTC`）、`0F B0`/`B1`/`C0`/`C1`/`C7 /1`（`CMPXCHG`、`XADD`、`CMPXCHG8B/16B`）、`86`/`87`、`0F 38 F1`（`MOVBE`）、SSE/AVX/AVX-512 的存储形式（`0F 11`、`0F 29`、`0F 2B`、`0F 7F`、`0F E7`、`0F D6`、`66 0F 3A 14`–`17`、`VMASKMOV`/`VPMASKMOV` 存储、`VPCOMPRESS`/`VCOMPRESS` 存储、EVEX 的掩码存储）、x87 的 `FST`/`FSTP`/`FIST`/`FISTP`/`FBSTP`/`FNSTENV`/`FNSAVE`/`FNSTSW m`/`FNSTCW`、`0F AE` 的 `FXSAVE`/`XSAVE*`/`STMXCSR`、`MOVDIRI`、`MOVDIR64B`（目的地址在寄存器里）、`ENTER`、`PUSHF`。还有隐式的存储：`push`、`call`（引擎改写）、`movs`/`stos`（`[rdi]`，带 `rep` 时长度是 `rcx` 乘元素大小，方向看 `DF`）、`maskmovq`/`maskmovdqu`（`[rdi]`）。
- **地址不总能事先算出。** `VSIB` 的 scatter 每个元素地址不同；`XSAVE` 的长度取决于 `XCR0` 和 `rdx:rax`；`rep stos` 的范围可以很大。这些只能交给兜底（页保护），或者按"整个可能范围"检查。
- **检查不能碰标志位。** guest 的 `RFLAGS` 在块里是活的。`shr`、`bt`、`cmp`、`test` 都改标志；引擎已有的无标志比较是 `lea` 加 `jrcxz`（`emit_indirect_jump`），需要把 `rcx` 暂存再还原。算页号不改标志要用 `shrx`（BMI2），没有 BMI2 的宿主只能 `lahf`/`sahf`（不含 `OF`）或 `pushf`/`popf`（很慢）。所以"几条指令"实际是：暂存一个寄存器、`lea` 地址、`shrx`、取位图字节进 `rcx`、`jrcxz`、还原，跨页的存储再来一遍，约 8–12 条指令。
- **两套翻译。** 引擎今天是一个全局的 `engine`（`engine/shadow/x86_64.c`），一张查找表（`x86_shadow_table`，地址放在每个 bank 的 `table_slot` 里）。推测模式的块要和普通块分开：分开的 bank、分开的查找表、直接跳转只在同一模式内链接、写监视和失效对两套都生效。这是把引擎状态从单例改成两份实例，或给块的键加上模式位。
- **只对推测中的线程有效。** 推测时只有一个线程运行 guest 代码，切换模式就是让这个线程从另一张表查块。

估计：每个存储多 2–4 ns。推测通常只运行几十微秒的 guest 代码，存储检查的总开销和省下的几次异常（每次几微秒）相当，所以 2b 只在 2a 之后仍有大量首次写（例如子进程在 `execve` 之前写大块内存）时才值得。放弃条件见第 11.3 节。

## 6. 物化的触发

### 6.1 白名单

推测中的子进程每次系统调用先查一张表（按 x86-64 和 aarch64 的调用号各一张），表里给出三类：**允许**、**出口**（`execve`、`execveat`、`exit`、`exit_group`）、其余全部**先物化**。用白名单而不是黑名单：漏掉一条调用的后果只是一次不必要的物化（今天的代价），不是错误的语义。物化在入口触发时寄存器改成重新执行这条调用（`syscall_restart`，`exec_vfork_child` 已经这样用），新进程里这条调用从头执行一次。

允许的调用（fork 和 `execve` 之间常见的那些）：

| 类别 | 调用 | 说明 |
| --- | --- | --- |
| 身份和查询 | `getpid`、`getppid`、`gettid`、`getuid` 一族、`getpgrp`、`getsid`、`getgroups`、`uname`、`getcwd`、`getrlimit`、`prlimit64`（只读）、`clock_gettime`、`gettimeofday`、`time`、`getrandom` | 子进程有自己的 pid，进程表给出 |
| 描述符 | `close`、`close_range`、`dup`、`dup2`、`dup3`、`fcntl`（`F_GETFD`、`F_SETFD`、`F_GETFL`、`F_SETFL`、`F_DUPFD*`）、`open`、`openat`、`pipe2`、`socketpair`、`eventfd2`、`lseek`、`read`、`write`、`pread64`、`pwrite64`、`readv`、`writev`、`ioctl`（终端的 `TCGETS`、`TCSETS*`、`TIOCSPGRP`、`TIOCGPGRP`、`TIOCSCTTY`、`FIONBIO`）、`fstat`、`newfstatat`、`statx`、`access`、`faccessat2`、`readlink` | 描述符表是子进程的副本（`kernel_vfork_start`），打开文件描述共享，正如 fork 之后 |
| 信号 | `rt_sigaction`、`rt_sigprocmask`、`sigaltstack`、`rt_sigreturn`、`kill`、`tgkill`、`tkill` | 处理方式和掩码是子进程的 |
| 进程属性 | `setpgid`、`setsid`、`setuid` 一族、`setgroups`、`umask`、`chdir`、`fchdir`、`prctl`（`PR_SET_NAME`、`PR_SET_PDEATHSIG`、`PR_SET_DUMPABLE`、`PR_GET_*`）、`set_robust_list`、`set_tid_address`、`arch_prctl`（`ARCH_SET_FS`、`ARCH_GET_FS`）、`setrlimit`（Windows 上只有 `RLIMIT_CORE` 有效，在进程表的子进程一行） | vfork 的保存和还原覆盖凭据、fs base、`clear_tid`；`comm` 和 core 限制在进程表里按 pid 存 |
| 等待（不睡的） | `wait4`/`waitid` 带 `WNOHANG`，`poll`/`ppoll`/`select`/`pselect6`/`epoll_wait` 超时为 0 | 会睡的由第 6.2 节处理 |
| 嵌套 | `vfork`、`clone(CLONE_VM \| CLONE_VFORK)` | 第 4.5 节 |

先物化的（举例，不必穷举，因为不在白名单就是物化）：`fork`/`clone` 不带 `CLONE_VM`（嵌套 fork）、`clone` 建线程、`mmap`、`munmap`、`mprotect`、`mremap`、`brk`、`madvise`、`mlock` 一族（地址空间的变化，撤销日志不记录区域表）、`fcntl` 的 `F_SETLK`/`F_SETLKW`/`F_GETLK`（POSIX 记录锁的所有者是宿主进程，`host/win32/file_locks.h`，推测子进程会被当成父进程）、`shmat`/`shmdt`/`semop`/`msg*`、`io_uring_*`、`io_setup`、`timer_create`、`setitimer`、`alarm`（定时器是进程的，31-timers.md）、`mount`、`umount2`、`chroot`、`pivot_root`、`unshare`、`setns`、`personality`、`getrusage`、`times`、`clock_gettime(CLOCK_PROCESS_CPUTIME_ID)`（宿主进程的 CPU 时间是父进程的）、`ptrace`、`sched_yield`（子进程想让出处理器，即在等别人）、`nanosleep`、`clock_nanosleep`、`pause`、`sigsuspend`、`rt_sigtimedwait`。

### 6.2 会睡的调用：在睡之前物化

`read` 一个空管道、`write` 一个满管道、阻塞的 `wait4`、`futex(FUTEX_WAIT)`、`poll` 带超时、`accept`、`connect`、`flock`、`F_OFD_SETLKW`……调用本身在白名单里，只是这一次要睡。做法和信号打断等待一样：

1. 推测中的线程每次要睡时都会经过 `kernel_task_sleeping(task, 1)`（`870b55c` 加的，"a call begins only once its checks that could end it at once are done"）和 `kernel_block_begin`。推测中，这里置"要物化"，并对自己 `interrupt`。
2. "要物化"像冻结时的 `SIGSTOP` 一样让 `kernel_signal_deliverable` 非零（一个不能被屏蔽的伪信号），所以 core 的可中断等待（`kernel_blocker_wait_interruptible`）和 Windows 的 `windows_wait_interruptible` 都立刻返回 `-EINTR`/`-ERESTART*`。
3. 调用照信号打断时的规则返回：已经做了一部分的（管道写了一部分）返回已做的数量，没做的返回重启码。
4. `kernel_syscall_exit` 里投递信号的位置看到"要物化"：重启码就把寄存器改成重新执行，否则带着结果；然后物化。新进程从这里继续，那条调用在新进程里重新睡。

不可中断的等待（`wait_children` 在没有任务时、`host/win32/file_locks.c` 的超时重查）在推测中也要能被打断，否则推测会卡住：逐个改成在"要物化"时返回。

这同时解决了"父进程的其他线程停着会不会死锁"：子进程等的东西若要靠父进程（父进程的线程持有的互斥量、要父进程写的管道），子进程一睡就物化，父进程放行。Linux 上多线程进程 fork 之后子进程里"别的线程持有的锁永远不会释放"的问题照旧存在，语义相同。

### 6.3 时间预算

子进程一直不做系统调用（计算、自旋等一个 `MAP_SHARED` 里的标志）时靠时间预算：进入推测时 `HostSpeculation.budget(task, ns)`，到时宿主 `interrupt` 这个线程，引擎把它引到安全点（`kick_thread`、`x86_shadow_steer`），`shadow_safe_point` 里 `kernel_signal_deliver` 看到"要物化"，从安全点的寄存器物化。Windows 上用线程池定时器（`CreateThreadpoolTimer`），回调里调 `windows_thread_interrupt`。

预算多长：物化不浪费子进程的进度，预算只决定父进程最多晚返回多久，以及多付一次保护和回滚的开销。取 2 ms（真 Windows 上约等于一次 `CreateProcess` 加 worker 启动的十分之一），可由环境变量调整。

自适应：每个进程记最近 8 次推测的结局。最近 8 次中有 6 次以上是"预算用完"，以后的 `fork` 直接走今天的路，过 64 次再试一次推测。按"系统调用入口物化"结束的不计入：它们触发得早，开销小。

### 6.4 其他触发

- 写一个页，引擎发现它是翻译过代码的页（写监视）：不是触发。日志记下它，引擎照旧作废（第 5.1.3 节）。
- 快照请求（控制管道）：冻结今天就等 vfork 子进程结束（`all_stopped` 要求 `vfork_children == 0`）。推测中收到快照请求时，置"要物化"并中断推测线程，物化之后冻结照常进行。
- 父进程收到默认动作是结束进程的信号（第 7 节）：置"要物化"，让子进程尽快成为独立的进程，父进程回滚之后再死。
- `HostSpeculation` 的原语失败（`VirtualProtect` 失败、日志内存分配失败）：能物化就物化，物化也失败就让 `fork` 返回 `-ENOMEM`，回滚，表里丢弃子进程。

## 7. 语义

| 项目 | 推测中的行为 | 与 Linux 的差别 |
| --- | --- | --- |
| 父进程的其他线程 | 停在安全点（`speculating`），持有的锁已放开，系统调用被打断并在放行后重新执行（`-ERESTART*`）；`/proc` 显示它们睡着（S） | 只有延迟；推测最长等于时间预算，子进程要等它们时会物化 |
| 发给父进程的信号 | 留在父进程的队列里，回滚、放行之后投递。默认动作是结束进程的信号不能当场执行（`arrives()` 今天会立刻 `default_action`，即 `TerminateProcess`，子进程跟着死）：推测中 `arrives()` 把它留作待决，并触发物化 | 父进程晚死一点；子进程活下来，与 Linux 相同 |
| 发给子进程的信号 | 与 vfork 相同：所有发给它的信号都在进程表里排队，由宿主进程的 relay 投递；默认动作结束子进程时走"被信号杀死"出口；停止信号在 Windows 上不生效（今天就是） | 同 vfork 今天 |
| 子进程的身份 | 自己的 pid 和 tid（`kernel_clone_task`），`getppid` 是父进程，`/proc/self` 是子进程（`win_vfs_pid` 用 `kernel_current->process->pid`） | 无 |
| 描述符表、工作目录、umask | 副本（`guest_fd_table_copy`、`kernel_files_inherit`）；打开文件描述共享 | 无 |
| 信号处理方式、掩码、备用栈、待决信号 | 处理方式是副本；掩码和备用栈随线程，join 时还原；子进程开始时没有待决信号（`kernel_signal_on_fork` 的语义） | 无 |
| 凭据 | `setuid` 等改子进程自己的（`KernelVfork.cred` 保存父线程的） | 无 |
| `MAP_SHARED` | 不保护，不记录：写入对父进程可见，与 Linux 一致 | 无 |
| `MADV_WIPEONFORK` | 进入时把区域存档并清零，回滚时写回；物化时子进程带着它当前的内容（就是推测里的内容，开头是零） | 无。前提（`mm_advise` 把建议记进区域、拷贝路径把它清零）已由第 2 步做到（第 13.2 节） |
| `MADV_DONTFORK` | 有这种区域就不推测，走今天的路 | 无。拷贝路径已经不拷贝它（第 13.2 节） |
| 不继承的东西 | POSIX 记录锁（会触发物化）、定时器（会触发物化；今天 Windows 没有）、待决信号（清空）、`PR_SET_PDEATHSIG`（子进程在表里的新一行，清零） | 无 |
| CPU 时间 | 读进程 CPU 时间的调用触发物化 | 无 |
| robust futex | 子进程 `set_robust_list` 记在它自己的一行；`_exit` 出口在 `kernel_vfork_exit` 之前走它的 robust list（今天的 `kernel_vfork_exit` 不走，vfork 子进程不注册，推测子进程会注册：glibc 的 `fork` 在子进程里重新注册，musl 在子进程第一次锁 robust 互斥量时注册）。私有内存里的标记随回滚消失，共享内存里的留下，正是 Linux 的结果 | 无 |
| 退出状态和 `SIGCHLD` | 进程表里成为僵尸，`SIGCHLD` 发给父进程，父进程在回滚后收到 | `SIGCHLD` 一定在 `fork` 返回之后才被父进程处理（Linux 上也可能如此） |
| rlimit、core dump | `RLIMIT_CORE` 和 dumpable 按 pid 在进程表里（`870b55c`），子进程那一行；被会 dump 的信号杀死时 core 位按表的规则 | 无 |
| `atfork` 处理函数 | guest 代码，在子进程里照常运行，写入被记录 | 无 |
| 快照 | 推测中不能冻结（第 6.4 节：先物化） | 快照晚一点开始 |
| `/proc` | 子进程看自己的 `maps` 就是父进程的（fork 之后本来相同）；看父进程的 `status`，父进程的线程睡着 | 父进程调用 `fork` 的那个线程在 `/proc` 里显示为子进程的线程，直到回滚 |
| `vfork` 子进程计数 | 推测计入 `vfork_children`，`execve` 别的线程、冻结都等它 | 无 |

## 8. worker 池（依赖）

`execve` 出口和物化都需要一个新的宿主进程。今天它是现造的：`windows_snapshot_spawn` 调 `CreateProcessW`，新 worker 加载、初始化、连 broker、映射实例的 section，再读 fork 的 section。池把这些移到关键路径之外。

接口草图：

- **谁持有池。** broker（启动器，`host/win32/broker.c`）：它在沙箱之外，能在实例的 AppContainer 里、在实例的作业对象里创建进程（13-broker.md 第 2 节），所有成员共用一个池，补充可以异步。
- **池里的 worker 做到哪一步。** 进程已创建、在作业里、DLL 已加载、引擎已配置（`x86_shadow_configure`）、实例的 section 已映射、broker 的管道已连上；然后等一个事件。它还不是 guest 进程，进程表里没有它。
- **交接。** 请求者（父 worker）向 broker 要一个池 worker，broker 把它的进程句柄（带 `PROCESS_DUP_HANDLE`）复制给请求者。请求者用 `DuplicateHandle` 把描述符的句柄、状态 section 复制进池 worker，而不是今天的"创建时继承"（`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`）。然后写一个"开始"消息：物化时是今天的 fork section（`restore_fork` 读的那种），`execve` 出口时是一个**exec 记录**：pid、准备好的程序（路径、argv、envp、程序文件的句柄）、描述符（已关掉 close-on-exec 的）、工作目录、umask、挂载、处理方式（被捕获的复位为默认，忽略的保留）、信号掩码、待决信号、凭据、`comm`。新 worker 走 `windows_image_open_program` 那条"拿到打开的程序就运行"的路径，加上 `kernel_process_forked` 的身份。
- **池空了。** 现造一个，即今天的代价。补充的速度受 `CreateProcess` 限制，突发的 fork 会把池用空。
- **大小。** 每个实例 1–2 个空闲 worker，每个占几 MB 私有内存。

exec 记录不依赖池：没有池时，`spawn_exec` 用今天的 `CreateProcessW` 加继承句柄，只是 section 里放 exec 记录而不是内存。这一步（第 11 节第 1 步）先于池做，也立刻让 `posix_spawn` 不再拷贝内存。

## 9. 代价

### 9.1 每一步的估计

| 步骤 | 次数 | 真 Windows（估计） | wine（第 1.1 节测得） |
| --- | --- | --- | --- |
| 停其他线程 | 每个正在运行的线程一次 | 20–50 µs | 未测 |
| 区域设只读 | 每个可写区域（按保留切开）一次 | 1–3 µs，随已触碰页数增长 | 约 40 µs（64 MiB 区域） |
| 首次写（异常 + 拷贝 + 单页 `VirtualProtect`） | 每个写过的页一次 | 3–6 µs | 5.5–6.2 µs |
| 预记录（`guest_memory_prefix` 钩子） | 每个被内核写的页一次 | 1–2 µs | 约 3 µs |
| 回滚：写回 | 每个记录的页一次 | 0.2–0.5 µs | 0.4–0.6 µs |
| 回滚：区域还原 | 每个区域一次 | 1–3 µs | 约 40 µs（64 MiB 区域） |
| 存储检查（2b） | 每次存储 | 2–4 ns | — |
| 物化 | 一次 | 今天的 `fork` | 今天的 `fork` |
| `execve` 出口，无池 | 一次 | `CreateProcess` 加 worker 启动加 `execve`，没有内存拷贝 | 约等于今天的 `proc.fork-exit-wait` |
| `execve` 出口，有池 | 一次 | 交接（几次 `DuplicateHandle`、一个 section）加 `execve` | 未测 |

一个典型的 `fork` 加 `_exit`（静态程序，约 6 个可写区域，子进程写 4–8 页）：真 Windows 约 50 µs，wine 约 0.3–0.6 ms（大部分是按区域的 `VirtualProtect`），今天是 26–70 ms。

### 9.2 测量计划

全部在 `tests/perf/bench.py` 里，Windows worker 的配置；真 Windows 机器上测才算数，wine 只用来确认方向。比较对象是同一台机器上推测关掉（环境变量 `ELFRUN_SPECULATIVE_FORK=0`）的同一个构建。

| case | 目标（相对推测关闭） |
| --- | --- |
| `proc.fork-exit-wait` | 快 20 倍以上（只剩保护、几次异常、表的操作） |
| `proc.fork-exec` | 无池：至少快 1.5 倍（省掉内存拷贝和第二次映像构建）；有池：快 5 倍以上 |
| `proc.posix-spawn` | 第 1 步（exec 记录）之后：至少快 1.5 倍；有池：快 5 倍以上 |
| shell 循环：`sh -c 'i=0; while [ $i -lt 200 ]; do /bin/true; i=$((i+1)); done'` | 有池：快 3 倍以上 |
| `app.compile`（`make` 加 `cc`） | 不变慢；有池时墙钟时间下降 |
| 新 case：`proc.fork-touch`（子进程写 N 页再 `_exit`，N = 1、16、256） | 用来定第二级做不做：N = 16 时首次写占比 |
| 新 case：`proc.fork-spin`（子进程自旋 10 ms 再 `_exit`） | 最坏情况：不超过推测关闭时的 1.1 倍加预算 |

`ELFRUN_SHADOW_STATS` 加推测的计数：进入次数、每种出口的次数、每种物化原因的次数、记录的页数、预记录的页数、回滚时间。

## 10. 测试

确定性的测试放在 `tests/linux/spawn.c` 旁边一个新程序 `tests/linux/fork_spec.c`，在 Linux worker 上和 native 上也跑（结果必须一样，那里没有推测），在 wine 下的 Windows worker 上跑（`runtime/tools/wine_smoke.sh`）。每个检查用"父进程内存逐字节不变"作为主要断言：父进程在 `fork` 之前对一组页（栈、bss、堆、`mmap` 的匿名页、TLS）算一个校验和，`fork` 返回后再算。

1. **每个出口：** 子进程 `_exit`；`execve` 成功；`execve` 失败（`ENOENT`）后再 `execve` 成功（`execvp` 的情形）；子进程被 `SIGSEGV`、`SIGKILL`（自己 `raise`）杀死，状态和 core 位；物化。
2. **每个触发：** 子进程读空管道（父进程写之后子进程拿到数据）、写满的管道、阻塞 `waitpid` 自己的孙进程、`futex` 等父进程的另一个线程持有的锁（物化之后永远等不到，测试用超时）、`nanosleep`、`sched_yield`、`mmap`、`munmap`、`mprotect`、`brk`、`pthread_create`、嵌套 `fork`、`F_SETLK`、自旋 50 ms（预算）。每个都检查：子进程的结果对，父进程内存不变，父进程的 `fork` 返回了 pid。
3. **回滚的正确性：** 子进程写大量页（`memset` 一块 1 MiB 的堆、`rep stos`、AVX 存储、`cmpxchg16b`、`xsave` 到 guest 内存、信号处理函数里写栈）后 `_exit`，父进程逐字节检查；子进程写一页可执行的代码（JIT 的情形）并执行，父进程再执行原来的代码，结果是原来的。
4. **内核写：** 子进程 `read` 一个文件、`recv` 一个 socketpair 进一块全新的页，`getrandom` 进另一块，然后 `_exit`；父进程内存不变，子进程读到的数据对。
5. **WIPEONFORK：** 父进程的一页 `MADV_WIPEONFORK`，子进程看到零，物化后的子进程也看到零（推测里写的值保留），父进程的内容不变。`MADV_DONTFORK`：子进程访问那页得到 `SIGSEGV`。
6. **信号：** 父进程有第二个线程，推测期间另一个进程给父进程发 `SIGUSR1`（`fork` 返回后由处理函数收到）、发 `SIGTERM` 默认动作（父进程死，子进程活着并能 `execve`）、发 `SIGKILL` 给子进程。子进程给父进程发信号。
7. **线程停住：** 父进程的另一个线程在一个紧循环里递增计数器，在 `read` 一个管道里阻塞；推测前后计数器连续，`read` 在放行后照常完成。
8. **快照：** 推测中请求快照，快照之后恢复，子进程和父进程都对。
9. **压力和模糊：** 一个程序随机选子进程的行为（写 0–300 页、随机组合第 2 条里的调用、随机 `_exit` 状态、随机 `execve` 自己的一个模式），每轮把子进程的输出和退出状态、父进程内存的校验和写出来；在 native Linux 和 wine 下的 Windows worker 上各跑同一个种子序列（1000 轮），输出逐行比较。

## 11. 实施顺序

每一步一个或几个小提交，每一步结束时 `check_build.sh` 的默认级别和 `--only C,S,W` 都通过。

1. **exec 记录**（不依赖推测）：`exec_vfork_child` 不再拷贝内存，把准备好的 `KernelProgram` 和状态放进 section，新 worker 直接运行程序。测量 `proc.posix-spawn`。
2. **WIPEONFORK、DONTFORK**：`mm_advise` 把它们记进区域（`GUEST_WIPEONFORK` 已定义，加 `GUEST_DONTFORK`），`windows_snapshot_add_memory` 跳过 DONTFORK 区域，`windows_snapshot_restore_memory` 把 WIPEONFORK 区域清零。smoke 加检查。
3. **`HostProc.speculation` 和 `core/spec_fork.c` 的骨架**：只有 `_exit` 出口和"一切调用都物化"（白名单为空）。写记录第一级：区域保护、异常处理、撤销日志、回滚、`guest_memory_prefix` 钩子。只在单线程进程上推测。此时语义上已经完整（除 `_exit` 外都物化），`proc.fork-exit-wait` 应当已经大幅变快。
4. **白名单**和会睡的调用（第 6.2 节）。
5. **`execve` 出口**（用第 1 步的 exec 记录）。
6. **时间预算**和自适应。
7. **多线程父进程**：`speculating`、停线程、信号的 `arrives()` 改动、快照的交互。
8. **测试程序 `fork_spec.c`** 随第 3–7 步逐步加检查；**模糊测试**在第 7 步之后。
9. **worker 池**（第 8 节，单独的设计）。
10. **第二级 2a**，按第 9.2 节的测量决定。
11. **第二级 2b**，同上。

### 11.1 风险

- **漏掉的宿主内核写**：一个直接把 guest 指针交给宿主 API 的新路径，在推测中失败成 `EFAULT`。缓解：`guest_memory_prefix` 钩子；调试构建里断言；`ERROR_NOACCESS`/`WSAEFAULT` 时物化重做。
- **父进程的线程停不下来**：一个线程在不可中断的宿主调用里（同步 `ReadFile` 一个慢设备）。缓解：1 ms 上限，超时放弃推测。
- **回滚和引擎的交互**：写监视、共享代码（`SHARED_*`）、被释放的页集合。缓解：第 3 条测试里的 JIT 情形，`ELFRUN_SHADOW_STATS` 计数。
- **白名单里的调用改了不该改的进程状态**：例如某个 `prctl` 选项写的是 worker 全局变量而不是进程表的一行。缓解：白名单按选项列出，每加一项要说明状态存在哪里；模糊测试和 Linux 比较。
- **wine 和真 Windows 的差异**：wine 的异常分发、`VirtualProtect` 的代价和语义（wine 用 `mprotect`）与 Windows 不同。缓解：真 Windows 机器上测量（第 9.2 节）。

### 11.2 放弃整个设计的条件

第 3 步之后，真 Windows 上 `proc.fork-exit-wait` 快不到 5 倍，或者 smoke、`spawn.c`、模糊测试里出现无法在白名单和触发上解决的语义差异。

### 11.3 放弃第二级的条件

- 2a：池到位后，`proc.fork-exec` 和 shell 循环里首次写异常的时间占推测式 `fork` 总时间不到 30%，不做。做了之后命中率（预记录的页中真被写的比例）低于 50%，或省下的时间不到 10%，撤掉。
- 2b：2a 之后首次写异常仍占 30% 以上才开始；`proc.fork-touch` N = 16 时快不到 1.5 倍，或者引擎的双实例让 `cpu.*` 任何一项变慢 2% 以上，放弃。

## 12. 代码与最初模型不一致的地方

| 模型的说法 | 代码的实际情况 | 本文的处理 |
| --- | --- | --- |
| 页保护覆盖内核写进 guest 内存 | worker 自己的写（`guest_copy_out`、回弹缓冲的 `memcpy`）会触发异常，被覆盖；宿主内核的写（`windows_kernel_fd_rw` 的 `ReadFile`、`core/net/socket.c` 的 `recv`）不触发用户态异常，调用直接失败 | `guest_memory_prefix(GUEST_WRITE)` 上的预记录钩子放进第一级（第 5.1.4 节） |
| `execve` 出口不拷贝内存 | 今天 vfork 子进程的 `execve` 就拷贝整个内存（`exec_vfork_child` → `spawn_child`），新 worker 再执行一次 `execve` | exec 记录作为第 1 步，单独先做；`posix_spawn` 立刻受益 |
| `MADV_WIPEONFORK` 进入时存档清零、`MADV_DONTFORK` 物化或拒绝 | Windows 上这两个建议完全没有记录，今天的 fork 拷贝路径也不理会它们 | 第 2 步先在区域里记录并修好拷贝路径；推测遇到 DONTFORK 就不推测 |
| 用现有的安全点停线程机制停住父进程的其他线程 | 机制可用，但它的标志 `freezing` 属于快照，快照的 `thaw` 会清掉它；冻结又要等 vfork 子进程结束 | 新增 `speculating` 计入 `held()`；推测中来的快照请求先物化 |
| 父进程的其他线程暂停只影响延迟 | 发给父进程的、默认动作结束进程的信号今天在到达时就执行（`arrives()` → `TerminateProcess`），会连同推测中的子进程一起杀掉 | 推测中把它留作待决并触发物化（第 7 节） |
| 存储前的位图检查只要几条指令，块在 fork 之间缓存 | 解码器不知道哪些指令写内存，`emit_plain` 原样搬运；检查不能改标志位，需要暂存寄存器和 `shrx`；引擎是单例，一张查找表 | 第二级拆成 2a（按历史预记录，不改翻译器）和 2b（翻译模式），2b 有放弃条件；第一级本身已经让块在 fork 之间缓存（子进程用父进程的引擎） |
| 推测子进程的 `_exit` 和 vfork 子进程一样结束 | `kernel_vfork_exit` 不走 robust list（vfork 子进程不注册）；推测子进程可能注册 | `_exit` 出口先走 robust list |
| POSIX 记录锁按进程 | Windows 的锁表以宿主进程为所有者（`host/win32/file_locks.h`），推测子进程会被当成父进程 | `F_SETLK`、`F_SETLKW`、`F_GETLK` 触发物化 |
| 测试 `proc.fork-exec`、`proc.posix-spawn` 的 wine 数字 | `870b55c` 的 Windows x64 worker 上，`execve` 一个固定地址的静态程序、而当前程序正占着那个地址时返回 `ENOMEM`（`windows_image_exec_build` 在旧映像还在时构建新映像）；`micro` 和 `hello` 都链接在 `0x1000000` | 已修正（提交 `44199ac`：`windows_image_exec_overlaps`、`windows_image_exec_clear`：这种程序过了不可返回点之后先放掉旧映像再构建，如 Linux），wine smoke 的 `spawn.c` 加了固定地址的构建。手工运行时看到的 `free(): invalid pointer` 是 wine 自己的：Ubuntu 的 wine 9.0 在设置了 `TMPDIR`、前缀里又记着服务器目录时一启动就中止，与 worker 无关；`bench.py` 和 `wine_smoke.sh` 都用清空的环境运行 wine |
| 第 0 节："Windows（x64 和 ARM64 两个 worker）" | ARM64 worker 没有 `fork`（`GUEST_FORK` 返回 `ENOSYS`） | 第 0 节已改；ARM64 只需编译、共用 core（第 13.1 节） |

## 13. 已实施的部分

### 13.1 第 1 步：exec 记录（两个宿主共用）

协调后的范围比第 11 节第 1 步大：exec 记录不是 Windows 的私有格式，而是 core 里宿主无关的东西，Linux 和 Windows 经同一个 `HostProc` 能力消费它。普通的 `fork`（不带 `execve`）不在这一步里。

- **格式在 core**（`core/exec_record.{h,c}`）。记录是 `core/snapshot/snapshot.h` 的 TLV 流，有三种段：描述符（`HANDOFF_DESCRIPTOR`）、进程（`HANDOFF_PROCESS`：pid、`secure_exec`、信号掩码、umask、工作目录、64 个处理方式）、程序（`HANDOFF_PROGRAM`：`execve` 拿到的路径、ELF 文件的路径、argv、envp、文件本身）。凭据、rlimit、进程组、会话、ppid 不进记录：它们在实例共享的进程表里按 pid 存，父 worker 在不可返回点（`kernel_process_exec`）已经把 `execve` 给的凭据写进表，新 worker 用 `kernel_process_forked` 按 pid 认领（`kernel_cred_adopt`）。robust list 和 `clear_child_tid` 随旧程序结束（`kernel_process_exec` 走 robust list），与 Linux 相同，不必交接。待决信号放进进程表的信号队列，新 worker 启动时取走。`execve` 对处理方式的改动由新 worker 做（`kernel_signal_on_exec`）。
- **描述符的交接也在 core**（`kernel_handoff_put_files`、`kernel_handoff_get_files`；`KernelHandoffFiles` 是宿主的那一份）：宿主文件（句柄在流旁边走：Linux 用 `SCM_RIGHTS`，Windows 的新进程继承）、实例的 tmpfs 文件（挂载名、inode、偏移）、实例的 `AF_UNIX` 套接字（端点；父进程先替子进程持有，`kernel_files_fork_prepare`）。共享同一个打开文件描述的描述符在新 worker 里仍然共享。Windows 的 fork 快照改用同一套代码，原来 `host/win32/shadow_x86_64.c` 里的 `ForkFile`、`ForkTmpFile`、`ForkSocket` 删掉了。宿主可以限制一个流带多少句柄（`handle_limit`：Linux 是一条 `SCM_RIGHTS` 消息能带的 31 个，Windows 不限）。
- **一个宿主能力**：`HostProc.start_exec(task, pid, record)`，"用这份 exec 记录起一个干净的 worker"，返回新 worker 的宿主身份。core 的 `kernel_exec_record_start` 是唯一的调用者：先写描述符和程序（这里失败返回负 errno，宿主可以走自己的老路），过不可返回点，关掉 close-on-exec 的描述符，写进程段，调 `start_exec`；之后的失败按 Linux 的 `execve` 处理，子进程以 `SIGSEGV` 结束。新 worker 一侧是 `kernel_exec_record_adopt`。新 worker 起来时的挂载表是它启动时带的那份，guest 在那之后挂上的 tmpfs 还不在里面；记录按挂载点名字找文件（`kernel_snapshot_tmpfs_named`），所以 `kernel_exec_record_adopt` 和 `kernel_handoff_get_files` 先 `kernel_files_sync` 到实例当前的挂载表。原来没有这一步，vfork 子进程 `execve` 一个在 guest 自己挂的 tmpfs 上的程序时新 worker 找不到它（`ENOENT`），子进程以 `SIGSEGV` 结束（check L 的 `shadow-file-mount`，`vfork-exec-tmpfs`）。没有做：记录不带进程的挂载命名空间，用了 `unshare(CLONE_NEWNS)` 的进程 exec 后回到实例初始的命名空间。
- **程序文件和描述符一样以打开的文件交过去**（`PROGRAM_OPEN`），所以没有路径能指到它的文件也行（`/proc/self/exe`、已经删掉的文件）。交不过去的（例如不是宿主文件的镜像文件，或 Linux 上句柄已满）按路径重新打开并核对身份（设备、inode、大小、mtime、ctime，`PROGRAM_NAMED`），不一致返回 `ETXTBSY`，保证新 worker 运行的就是父 worker 按它给出凭据的那个文件。不传内容。解释器照 `execve` 的做法按路径读。
- **Linux：zygote**（`host/linux/zygote.{h,c}`）。实例的第一个 worker 做完准备（实例、挂载、引擎配置、标准流、系统调用过滤器）、加载任何 guest 程序之前 fork 出 zygote；zygote 不运行 guest 代码，阻塞所有信号，按请求 fork 子进程，子进程从 zygote 被 fork 的那一点作为新 worker 继续，读 exec 记录运行程序。请求经所有 worker 继承的 `SOCK_SEQPACKET` 套接字送达（pid、记录大小，应答套接字和描述符在 `SCM_RIGHTS` 里），记录本身写在应答套接字上，应答是新 worker 的宿主 pid。zygote 用 worker 自己的 `fork_child` 来 fork（进程表拿到宿主 pid，reaper 回收它，`SIGCHLD` 照孤儿的办法发给 guest 父进程）。zygote 是必需的：起不来就是 worker 起不来，因为过了不可返回点就没有退路。描述符里有不能跨 worker 的（不是宿主文件、tmpfs 文件或 `AF_UNIX` 套接字的，例如 epoll；或句柄超过 31 个）时，Linux 在不可返回点之前退回原来的宿主 fork（`KERNEL_HANDOFF_EVERY`）。
- **Windows：同一份记录**，放进 fork section 的 `PART_HANDOFF`，没有内存和线程部分；新 worker 看到没有 `PART_THREAD` 就走 `start_record`。第 4 步的池以后消费的也是它。ARM64 worker 没有 fork，把 `start_exec` 设为 NULL（`windows_signals_init` 的参数）。

为了让 zygote 的子进程起得便宜，顺带改了三处，否则 Linux 上的 `posix_spawn` 反而变慢（第一版是 1.29 ms，旧路径约 0.6–0.9 ms）：

- `run_on_dispatch_stack` 不再逐页探测 1 MiB 的分发栈。Ubuntu 的 GCC 默认 `-fstack-clash-protection`，它在每个新 worker 里写遍这 1 MiB（256 次缺页，`perf` 里占缺页的 56%）；原来的路径里子进程是已运行 worker 的拷贝，从不重新进入这个函数，所以看不出来。只对 GCC 关掉这一个函数的探测（clang 默认不探测）；下面的页本来就是这个线程自己的栈。
- `x86_shadow_init` 不再 `memset` 引擎的静态状态：每进程只初始化一次，静态存储本来就是零（`perf` 里占 5%）。
- 系统调用过滤器在 fork zygote 之前装一次，所有 worker 继承，不再每个 worker 装一次。

测量。Linux worker，4 核机器、其他任务共用，持有 `check.lock`。`micro -b 1000`，旧（`5cc73cc`）、新 worker 交替各 7 次的中位数（测量时负载较高，绝对值比 `bench.py` 的高）：

| case | 旧 | 新 |
| --- | ---: | ---: |
| `proc.posix-spawn` | 996 µs | 943 µs |
| `proc.fork-exec`（不走 exec 记录） | 946 µs | 910 µs |
| `proc.fork-exit-wait`（不走 exec 记录） | 631 µs | 569 µs |

`bench.py run --matrix main`（新）：`proc.posix-spawn` 801 µs、`proc.fork-exec` 684 µs、`proc.fork-exit-wait` 333 µs、`proc.thread` 103 µs、`sys.getpid` 113 ns；同一台机器早些时候负载较轻时旧 worker 是 600 µs、707 µs、328 µs、326 µs、120 ns，负载不同，只能看量级。宿主 `fork` 本身（`strace -T`，`posix_spawn` 循环里的 `clone`，中位数）：旧路径 fork 正在运行的 worker 233 µs，zygote fork 157 µs。`perf stat` 看每次 `posix_spawn` 的缺页：旧 258 次、新 220 次。结论：Linux 上 zygote 和原来持平略好，它的价值在于两个宿主共用一条路径、子进程不带父进程的任何内存，而不在 Linux 的速度。

wine 下的 Windows worker（engine-test 构建，`micro -b 3000`，旧、新交替各 3 次的中位数；测量时负载很高）：

| case | 旧 | 新 |
| --- | ---: | ---: |
| `proc.posix-spawn` | 95.5 ms | 77.5 ms |
| `proc.fork-exec`（不走 exec 记录） | 68.3 ms | 70.0 ms |
| `proc.fork-exit-wait`（不走 exec 记录） | 56.8 ms | 57.8 ms |

负载较轻时另测的一次：`proc.posix-spawn` 61.6 ms → 54.3 ms。wine 下时间几乎全是 `CreateProcessW` 和 worker 启动（第 1.1 节），省下的是内存拷贝和第二次 `execve`；`micro` 本身小，大进程省得更多。`tests/perf/workloads.py` 把 `proc.fork-exec` 和 `proc.posix-spawn` 标为 wine 可跑（`44199ac` 之后它们在 Windows worker 上能运行）。

测试：`tests/linux/spawn.c`（fork、fork+exec、vfork+exec、`posix_spawn`、嵌套的 fork+exec、多线程进程里的这些、vfork 子进程的三个语义检查、robust 互斥量，新加的 `many-descriptors`：40 个描述符经 fork 和 `posix_spawn` 都到子进程，超过一条 `SCM_RIGHTS` 消息，Linux 走退回路径）在 native、Linux worker 和 wine smoke（PIE 8 轮、固定地址 2 轮）都通过；fork 快照的描述符换成共用代码后，wine smoke 的 `unix.c`、tmpfs、dlopen 的 fork 模式照常通过。

### 13.2 第 2 步：`MADV_WIPEONFORK`、`MADV_DONTFORK`

这是安全问题：OpenSSL 的随机数生成器靠一页 `MADV_WIPEONFORK` 内存发现自己在 fork 出的子进程里（页里的非零字在子进程里读成零，于是重新播种）。以前 Windows worker 的 fork 把这页原样拷给子进程，父子进程会产出同样的随机数；`MADV_DONTFORK` 的内存子进程也照样拿到。

- **core 记录建议**：`mm_advise` 把 `MADV_DONTFORK`/`MADV_DOFORK` 记成区域的 `GUEST_DONTFORK`（新加，16），`MADV_WIPEONFORK`/`MADV_KEEPONFORK` 记成 `GUEST_WIPEONFORK`（原来就定义了，没人用），区域在建议的边界上分开，`mprotect` 保留它们，`mmap` 覆盖时清掉。与 Linux 一样，`MADV_WIPEONFORK` 只接受私有匿名内存，其余返回 `EINVAL`。宿主照样收到这条建议：自己 fork 的宿主（Linux）由宿主内核执行它。区域记录里的"替换一组位"（`record` 的 `RECORD_FLAGS`）也给 `mm_record_protect` 用，不是另一份代码。栈在这里是一个区域，只对栈的一部分给的这两种建议返回 `EINVAL`（Linux 会把栈的 VMA 分开）。
- **Windows 的 fork 快照执行它**（`host/win32/fork.c`）：`GUEST_DONTFORK` 的区域不进快照的区域表、不保留地址、不拷内容，子进程里没有它（栈是 `DONTFORK` 时子进程没有栈区域）；`windows_allocations_list` 只列出子进程还有区域在其中的分配，所以只属于 `DONTFORK` 区域的共享视图和保留也不交给子进程。`GUEST_WIPEONFORK` 的私有区域照样保留地址，但不写内容部分，子进程里提交成新内存（读出来是零）。
- 第 2 节"进程有 `MADV_DONTFORK` 的区域就不推测"和第 7 节表里这两行的前提现在成立了。

测试：`tests/linux/spawn.c` 的 `fork-advice` 按 OpenSSL 的做法检查（`MADV_WIPEONFORK` 的页在子进程里是零，下一页不是；`MADV_DONTFORK` 的页在子进程里 `mprotect` 返回 `ENOMEM`；`MADV_KEEPONFORK`、`MADV_DOFORK` 之后子进程又都有；共享内存上的 `MADV_WIPEONFORK` 是 `EINVAL`；父进程的页不变），在 native、Linux worker、wine smoke 上通过；旧的 Windows worker 上失败。`tests/core/test_mm.c` 检查区域的记录（分开、经过 `mprotect`、撤销、共享内存的 `EINVAL`）。

### 13.3 暂停的部分

第 3 步（第一级推测式 fork）和第 4 步（池）暂停：正在评估另一条路，一个实例的所有 guest 进程放在同一个宿主进程里（每个进程一个地址窗口，翻译器给内存操作数加上窗口的基址），那样 Windows 上的 `fork` 是进程内的写时复制映射，推测可能就不需要了。第二级（2a、2b）本来就不在这次的范围内，保持第 5.2 节的样子。第 1、2 步与那条路不冲突：exec 记录是"从一份记录起一个干净的进程"，`MADV_WIPEONFORK`、`MADV_DONTFORK` 的区域记录在 core，任何靠拷贝做 `fork` 的宿主都要用。
