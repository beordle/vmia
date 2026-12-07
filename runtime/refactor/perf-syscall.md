# guest 系统调用的固定开销（影子引擎，x86-64）

目标：量出一次最便宜的 guest 系统调用（`getpid`）在 Linux x86-64 worker 上的固定开销由哪些部分组成，再按数据削减。只在本容器（4 核 Intel Xeon 2.3 GHz 虚拟机，没有硬件 PMU，同机有其他负载）的 Linux x86-64 上测。

## 怎么量的

- **基准**：两个 guest。`micro` 是 glibc 静态链接的系统调用微基准，含 `getpid`、`pipe-rw`、`futex` 等；`gp` 不链接 C 库，用 `-mgeneral-regs-only` 编译，做 1000 万次 `getpid` 后打印每次的纳秒数，自己不碰向量寄存器，所以能用于“完全不保存向量状态”的消融实验。每组 1 到 2 轮，同一时段内连续测量。
- **采样**：宿主 `perf record -e cpu-clock`，配合 worker 的 perf map，把样本分到翻译代码、跳板和 C 函数。
- **插桩**：一个只用于测量、不提交的构建。从跳板入口到返回翻译代码，每一段前后各读一次 `rdtsc`，按段累计。单次探针本身约 28 周期，表中已扣除。

## 拆解（改动前，提交 `d70b7ff`）

一次 `getpid` 约 281 周期，约 121 ns（原生 Linux 在这台虚拟机里约 60 ns）：

| 段 | 周期 | 约 ns | 说明 |
| --- | ---: | ---: | --- |
| 返回汇编 + guest 循环 + 进入跳板 | 20 | 9 | |
| 保存通用寄存器 | 9 | 4 | |
| `xsaveopt`（掩码 0xe7，含 AVX-512） | 45 | 20 | |
| 调用 `x86_64_shadow_handle_syscall` | 2 | 1 | |
| 构造 `GuestContext`（`save_context`，另有回写 4） | 25 | 13 | |
| 线程查找 + vDSO 时钟刻 | 11 | 5 | |
| seccomp、perf 入口检查 | 8 | 3 | |
| 加锁 + `sync_creds` | 5 | 2 | |
| 分派到 `getpid` | 11 | 5 | |
| `run_call` 其余部分和 trace | 10 | 4 | |
| `kernel_syscall_exit` | 22 | 10 | |
| vfork、park 检查 | 6 | 3 | |
| 放锁 | 4 | 2 | |
| `x86_shadow_continue`（约 79% 是 `running` 的 SEQ_CST 栅栏） | 27 | 12 | |
| `xrstor` | 69 | 30 | |

`perf` 的分布与此一致：`restore_check`（`xrstor` 所在）22%，系统调用跳板（`xsaveopt` 所在）16%，`restore_guest_flags` 10.8%，`save_context` 7.5%，`continue_learning` 7.4%。

消融实验：去掉 `xsave`/`xrstor` 后（只对 `gp` 有效），`getpid` 从 117–120 ns 降到 73–79 ns，所以向量状态的保存和恢复约 43 ns，是最大的一项。把掩码改成 0x7 或 0x3 没有区别：`xsaveopt` 本来就跳过未修改的部分，开销主要是指令本身和 `xrstor` 的固定成本。

## 第 1 项：系统调用快路径不碰向量寄存器（采纳）

做法和 Linux 内核相同：内核自己的代码不用 FPU，所以进内核时不必保存用户的向量寄存器。

**无向量区（`core/no_vector.h`）。** 一个翻译单元如果最先包含这个头文件、以 `NO_VECTOR_END` 结尾，就属于无向量区。编译器对其中每个函数（包括之后包含的头文件里的内联函数）施加 `target("general-regs-only")`，GCC 用 `#pragma GCC target`，clang 用 `#pragma clang attribute`。这样区内代码运行时，guest 的向量寄存器仍然是活的。这个边界在构建时检查：`tools/check_no_vector.sh` 由 `build_linux.sh` 在链接前对区内每个目标文件运行，要求

1. 反汇编里没有任何向量、x87 或掩码寄存器（xmm、ymm、zmm、mm、st、k0–k7）；
2. 没有间接调用或间接跳转，因为检查无法跟踪它们离开区外；
3. 需要的符号要么由区内定义，要么列在 `tools/no_vector_symbols.txt` 里。名单每项都写明理由：离开区的出口 `x86_64_shadow_save_vector`；只在出口之后才调用的 `x86_shadow_continue` 和 `x86_shadow_host_syscall`；`__stack_chk_fail`；两个数据符号。

因此区内既不能调用 C 库（glibc 的字符串函数用 AVX），也不能调用宿主。Windows 的 x64 和 arm64 构建用 zig cc（clang）编译同一份代码，区内目标文件同样没有 xmm。aarch64 上的 clang 不认 `general-regs-only` 这个 target 属性，所以目前只有 x86-64 有无向量区，其他架构上这个头文件不起作用。

区内现有两个文件：

- `core/syscall_fast.c`，平台无关：`kernel_syscall_fast(task, machine, number, &value)` 回答 `getpid`、`gettid`（x86-64 是 39/186，aarch64 是 172/178），条件是入口无事、出口也无事：
  - 入口：没有 seccomp 过滤器，没有 perf 计数任务，`ELFRUN_TRACE` 关闭（新加的 `linux_trace_silent` 标志）；
  - 出口：没有可投递的信号，没有要恢复的掩码，没有 seccomp trap、`no_restart`、vfork、冻结、作业停止或继续、要转发的进程信号、调试停，任务也不在退出中；
  - ID：core 管理 ID，且没有 PID 命名空间。

  任一条件不满足就返回 0，走原来的完整路径。perf 关闭时，perf 检查仍然只有 `kernel_perf_tasks()` 读闸门这一次。
- `engine/shadow/x86_64_syscall.c`，引擎层：新的 `x86_64_shadow_handle_syscall` 先问 `kernel_syscall_fast`。能回答就写入 `rax` 和 `rip`，在查找表里无锁探测下一个块（64 位代码），命中就直接返回块地址，跳板随即回到翻译代码。不能回答，或者探测落空，就经 `leave_zone` 清 `running`、保存向量状态，再进 `x86_shadow_continue` 或宿主的 `x86_shadow_host_syscall`。后者就是原来 worker 里的 `x86_64_shadow_handle_syscall`，改了名，内容不变。

**惰性保存（`arch/x86_64/shadow_entry.S`）。** `X86ThreadState.vector_live` 由系统调用跳板置 1，表示寄存器里还是 guest 的向量值、状态区里的是旧的；`x86_save_vector` 每次保存后清零。恢复路径看到 `vector_live` 为 1 就跳过 `xrstor`。安全点入口改为有条件保存。其他入口（异常、异步信号转入、普通查找落空）一律无条件保存，并清掉这个标志。所以一旦线程离开无向量区，状态区就是完整的：信号投递、快照、ptrace 和 `/proc` 读到的向量状态都与以前相同。宿主信号处理函数打断无向量区时，由宿主内核保存并恢复完整的 FPU 状态。

**`running` 不清零，也就省了查找栅栏（原第 (c) 项在快路径上的部分）。** 快路径上线程始终没有离开翻译代码，`running` 一直是 1。引擎回收翻译时的等待协议（`wait_for_threads_locked`）因此会等它，返回时的无锁探测和普通的内联探测一样安全，不需要 `x86_shadow_continue` 里那道 SEQ_CST 栅栏，也不用拿锁。

**宿主的接线（薄适配）。** `X86ThreadState.task` 指向线程的 `KernelTask`，`NULL` 表示不走快路径：

- Linux worker 在 attach、enter、clone、restore 时设置这个字段；
- Windows worker 在 `--trace` 下设为 `NULL`，因为每次调用都要打印；
- macOS x86-64 worker 不设置，系统调用停是它的 ptrace 语义，所以全部走 `x86_shadow_host_syscall`。

### 结果

| 用例 | 改动前 | 改动后 |
| --- | --- | --- |
| `micro` getpid | 120–123 ns | 19.7–20.2 ns |
| `gp` getpid | 117–119 ns | 18 ns |
| `micro` pipe-rw | ~500 ns | ~500 ns |
| `micro` futex | ~1944 ns | ~1944 ns |
| getppid（慢路径） | 123–125 ns | 126–127 ns（噪声内） |
| `jsc_mt.js` 预热 / 稳态 | 239 / 90 | 247 / 82（校验值 941518 相同） |

快路径比原生 Linux 的 `getpid`（约 60 ns，虚拟机里的真实陷入）还快。不过真实负载里这样的调用很少：`jsc_mt.js` 的系统调用里 `sched_yield` 约 4.4 万次、`futex` 2400、`madvise` 960，`gettid` 只有 29 次，所以它的时间基本不变。

### 测试

- `tests/linux/smoke.c` 新增 `vectors` 模式。每轮用一组图案装满 CPU 支持的全部向量寄存器（XMM0–15、YMM 高半、AVX-512F 下的 ZMM0–31），连续做 64 次系统调用，再把寄存器存回并比较。同时另一个线程不停给本线程发 `SIGUSR1`，信号处理函数把所有向量寄存器置为全 1。分别测 `getpid`、`gettid`（快路径）和 `getppid`（慢路径），有信号和无信号各一遍。之后检查 fork 子进程和主线程的 ID。`tests/linux/run.sh` 增加了 `vectors-host`（原生基线）、`shadow-vectors`（静态）、`shadow-vectors-dynamic`，以及 `shadow-vectors-v2`（预期只到 xmm）和 `shadow-vectors-v3`（预期只到 ymm）两个 CPU 级别的变体。
- 反证：去掉安全点入口的有条件保存后，`vectors` 测试失败，说明它能抓到这类错误。
- Linux 测试套件：`vectors`、fork、多线程、`shadow-jit-*`（churn、kicks、smc、relink、neighbour、forms、burst、dual）都通过。以下失败在改动前的构建上同样出现，或者由环境造成：
  - `shadow-escape` 段错误，改动前同样；
  - `shadow-proc-fdinfo` 返回 1，改动前同样；
  - `shadow-snapshot-*` 和 `snapshot-*`：本容器挂载了 `/sys/kernel/tracing`，它不能存入快照；
  - `shadow-smoke` 在完整套件里偶尔挂住，改动前的构建单独运行也会挂。
- `tests/arch/run.sh x86_64`：10 个通过。`tests/arch/run.sh aarch64`：24 个通过。
- Windows：`build_windows.sh` 的 x64 和 arm64 都编译通过。

## aarch64 的评估（未做）

aarch64 引擎在入口用 `stp`/`ldp` 保存和恢复 32 个 q 寄存器，约 16 对存取，比 x86 的 `xsaveopt` 加 `xrstor`（约 114 周期）便宜得多，而且 clang 在 aarch64 上没有 `general-regs-only` 这个 target 属性，没法得到可检查的边界。`kernel_syscall_fast` 已经认识 aarch64 的调用号。如果以后要做，接法与 x86 相同：在引擎的系统调用处理里先问它，只是保存向量寄存器那一步仍然要做。

## 没有做的和以后的方向

快路径只覆盖 `getpid`、`gettid`。其他调用仍走完整路径（约 120 ns），其中向量保存和恢复约 43 ns，`GuestContext` 约 13 ns，`x86_shadow_continue` 的栅栏约 12 ns，`kernel_syscall_exit` 约 10 ns。

- **第 (b) 项，免去 `GuestContext` 拷贝**：`kernel_syscall` 通过 `GuestContext` 读写寄存器，宿主各自填写。要免掉这次拷贝，需要让 core 直接读引擎的线程状态，也就是在 `KernelTask` 上挂一个按架构定义的寄存器视图，牵涉 Windows 和 macOS 两个 worker 和快照，约 13 ns，不在这一轮做。
- **第 (c) 项在慢路径上的部分**：慢路径返回时仍然走 `x86_shadow_continue`，因为调用期间 `running` 是 0，必须经过栅栏再查找。能否在慢路径上也保持 `running`，取决于调用会不会睡眠：会睡的调用必须让出，否则会挡住翻译回收。要按锁类分开处理。
- **第 (d) 项，锁类 NONE 的调用不做原子操作，出口检查合并成一个标志字**：`quiet()` 现在逐项读十来个字段，量下来只有几个周期。真正的收益是把 `kernel_syscall_exit` 的约 10 ns 和加锁放锁合并起来，这要改 `core/event/kernel_lock*` 和信号代码，这一轮按约定没有碰。
- **可以进快路径的其他调用**：`getppid`、`getuid` 一类只读身份的调用，条件相同，直接加到 `kernel_syscall_fast` 里即可；`clock_gettime` 已经由 vDSO 处理；`sched_yield` 要真的让出 CPU，不适合。
- **macOS x86-64 worker**：系统调用停是 ptrace 语义，所以没有快路径。
