# execve 分阶段，以及"等别的线程"

目的：把 34-wasm.md 第 7.2 节的第 4 类阻塞点（内核等别的线程）改造成和第 1 到 3 类相同的模型：一个线程不在宿主里睡着等别的线程，而是**停下**，由调度决定之后让谁跑。原生宿主上的行为不变，这一步仍然先在 Linux 上一比一做完、测完（34-wasm.md 第 7.4 节）。

要解决的问题：在 M:1 下（34-wasm.md 第 6 节），所有 guest 线程由同一个宿主线程轮流运行。线程 A 在内核里睡着、等线程 B 离开 guest 代码，B 就永远轮不到运行。今天有五处这样的等待，都要拆开。

## 1. 现状：五处等待

| 等待 | 代码 | 谁在等 | 等什么 |
| --- | --- | --- | --- |
| execve 结束其他线程 | `kernel_exec_end_threads` → `kernel_signal_stop_others(task, KERNEL_STOP_END)`（`core/task/sys_signal.c`） | 调用 execve 的 guest 线程，在系统调用里 | 其他线程都离开线程表，并且没有线程在跑 vfork 子进程 |
| 冻结 | `kernel_signal_freeze` → `kernel_signal_stop_others(task, KERNEL_STOP_PARK)` | 发起快照的控制线程（不是 guest 线程） | 其他线程都停在 `kernel_signal_park` |
| 被停住的线程 | `kernel_signal_park`（作业控制的 SIGSTOP，冻结） | 被停住的 guest 线程，在安全点上，不在系统调用里 | `held(process)` 不再成立：SIGCONT、放行 |
| 被跟踪的线程停着 | 原来是 `stay_stopped`（`core/task/ptrace.c`），在信号投递中间；现在是 `kernel_ptrace_hold`（第 4 节） | tracee，在安全点上 | tracer 让它继续；期间替 tracer 回答读写寄存器的请求（`answer`） |
| vfork 子进程 exec | `kernel_exec_record_start` → `HostProc.start_exec` | 跑子进程的那个线程，在 execve 里 | 宿主把新进程起来 |

vfork 本身不算等待：子进程就在父线程上跑（`core/task/vfork.h`），线程一直在执行，只是暂时属于子进程。

## 2. 两种等待，两种做法

1. **系统调用里等别人**（execve、vfork 子进程的 execve）：按第 1 到 3 类的做法停下、之后重做（`core/event/park.h`）。已经做完的部分，即准备好的程序，交给 park 保管（`kernel_park_keep`）；重做时取回，跳过已经做过的阶段。
2. **不在系统调用里，被停在安全点**（作业控制停止、冻结、ptrace 停止）：这本来就是调度状态，"这个线程现在不能跑"。core 不再在里面循环睡眠，而是告诉调用方"等这个字变化，之后再问我一次"。原生宿主就地等这个字，M:1 下由调度器记下这个字，转去跑别的线程。这和 `kernel_park_hold_word` 是同一种等待，只是发生在系统调用之外。

冻结的发起方不是 guest 线程，在两种宿主上做法不同，见第 5 节。

## 3. execve 的三个阶段

```
   A 准备 ──────► B 结束其他线程 ──────► C 不可回头
   可失败          可失败（被杀）          不会失败（失败就 SIGSEGV 结束进程）
   可停下          可停下                  不停下、不等待
   不改进程        只标记别的线程           换掉进程的映像
```

**A. 准备**（`kernel_exec_copy`、`kernel_program_prepare`，宿主自己的准备，比如 Linux worker 的 `LinuxPreparedProgram`）：
- 拷进参数和环境，找到文件，检查权限，读 ELF 头、程序头和解释器。
- 凡是可能失败的都在这里做。不改进程的任何状态。
- 在浏览器上，读文件是异步的（34-wasm.md 第 8.2 节）。这一阶段可以按第 1 类停下：已经读进来的部分随准备好的程序一起保管，重做时接着读。
- 结束时得到一个**准备好的程序**，两个宿主的都是 `KernelProgram`，所以由 core 保管：B 停下时 `kernel_exec_end_threads(task, &program)` 把它移进 park（`kernel_park_keep`），重做时 `kernel_exec_prepared(task, &program)` 取回，跳过 A。没有内存保管时就释放它，重做时再准备一次：A 什么都没改，重做是对的。

**B. 结束其他线程**（Linux 的 `de_thread`）：
- 标记其他线程（`exiting`，挂 SIGKILL）并打断它们。今天的 `stop_others` 本身就是幂等的，已经标记过的不会再标。
- 然后检查条件：其他线程都离开了线程表，并且 `vfork_children` 为 0。不满足就停下：
  - 等进程的 `signal_events` 字（`kernel_park_hold_word_killable`，宿主的 `HostThread.wait_signal`）。线程离开线程表、跑 vfork 子进程的线程回来时，`kernel_signal_stop_woken` 除了唤醒原地等的 `stop_waiter` 链，也让这个字变一次。没有另设队列：每个 `KernelProcess` 的建立和 fork 都要跟着初始化一个队列，而第 4 节安全点上的等待本来就等这个字。线程停在安全点（冻结用）只唤醒 `stop_waiter` 链。
  - 截止时间是现在加 `KICK_AGAIN_NS`。每次重做都再标记、再打断一次还没离开的线程，然后再看。
- 重做时取回准备好的程序，跳过 A，再做一次 B。
- **只有致命信号能打断**：Linux 的 `de_thread` 是 `TASK_KILLABLE` 的等待，普通信号不会让 execve 返回 `EINTR`，而 `kernel_park_hold` 对任何可递送的信号都返回 `EINTR`。所以加了只在 `task->exiting` 或 SIGKILL 挂着时才返回 `-EINTR` 的变体 `kernel_park_hold_word_killable`（判断是 `kernel_signal_fatal_pending`）。`wait_signal` 本身不看信号能不能递送，所以挂着一个普通信号也不会空转；新信号只会唤醒等待，重做后条件仍不满足，就再停下。
- **两个线程同时 execve**：先进入 B 的那个把另一个标记为 `exiting`。另一个在它自己的 B 开头（今天在 `kernel_signal_stop_others` 开头）或重做时看到 `exiting`，返回 `-EINTR`，分发器结束它。它保管的程序由 `kernel_park_done` 释放。
- 被杀时（exit_group、另一个 execve、SIGKILL）也一样：返回 `-EINTR`，park 释放准备好的程序。

**C. 不可回头**（`kernel_process_exec`，宿主换映像）：
- 宿主收回旧的地址空间，装上新程序，重置翻译引擎，线程成为进程的首线程，关掉 close-on-exec 的描述符，重置信号处理。
- 全部是同步的宿主原语，不等待，不停下。所以凡是需要等待的，包括读文件内容，都必须在 A 里完成。今天 Linux worker 的 `linux_program_install` 用的已经是 A 读进来的内容（`kernel_program_loaded`）。
- **结束方式统一成"返回分发器"**：C 把线程的寄存器换成新程序的入口状态，然后像普通系统调用一样返回分发器。Windows x64 worker 一直是这样（`set_entry_state` 后返回 0）。Linux worker 原来在 C 的末尾调用不返回的 `LinuxEngine.enter`；现在改为 `LinuxEngine.start`：它把引擎的线程状态和这次调用的寄存器（`GuestSyscall.regs`）一起换成新程序的入口状态，`exec_program` 返回 0，分发器像从别的调用返回一样进入新程序。进程的第一个线程也用 `start` 再 `resume` 起步，引擎只有这一种设入口状态的办法。M:1 的调度器必须收回控制，wasm 也没有不返回的跳转。这一步对原生 Linux 是纯重构，行为不变。

**vfork 子进程的 execve**：
- 子进程只有这一个线程，没有 B。
- C 换成宿主新建一个进程来跑新程序（`kernel_exec_record_start` → `HostProc.start_exec`），之后线程回到父进程（`kernel_vfork_join`）。
- 在浏览器上，新建进程可能是异步的：要新的 wasm 内存，可能还要实例化模块。所以 `start_exec` 可以回答"已经开始、尚未完成"。execve 就停下，重做时取回保管的交接记录，再问一次。
  - 已实现（core 侧）：能停下时，core 把 `KernelExecStart`（交接记录和回答）交给 `start_exec`，并让 park 保管它。宿主回答 `-EINPROGRESS` 就接着用这份记录，做完时调 `kernel_exec_started(start, 结果)`。
  - 等的是进程的 `signal_events` 字：`kernel_exec_started` 让它变一次（`kernel_signal_events_changed`），不另设完成字，宿主也不用多给等待原语。
  - 这个等待已经过了不可回头点，只有它结束才算完（`kernel_park_hold_word_uninterruptible`）：信号只让它重做一次再停下。
  - 重做时宿主在准备程序之前先调 `kernel_exec_record_pending`：有正在进行的启动，就由它收尾（`exec_started`：描述符、挂着的信号交给新进程，或失败时以 SIGSEGV 结束子进程）。
  - 所有权：记录由调用（经 park）和宿主（从提问到 `kernel_exec_started`）共同持有，后放手的一方释放。线程先结束时，宿主仍可读完记录，之后不再唤醒谁。
  - `kernel_exec_started` 在进程运行内核的那个线程上调（M:1 下就是调度器）。原生宿主总是当场回答，不用这一套。测试：`tests/core/test_exec_start.c`。
- 前提：`start_exec` 开始之前，进程什么都没有提交。今天的 `kernel_exec_record_start` 已经把"可失败的、不需要宿主的"放在前面（它的注释写着 point of no return）。

### 3.1 一处编排：`kernel_execve`

上面的阶段顺序、每段失败之后怎么办，都是 Linux 的语义，所以只写一次，在 `core/task/execve.c` 的 `kernel_execve` 里。宿主只给 `KernelExecHost` 的四个原语，不再自己排顺序：

| 原语 | 阶段 | 做什么 | 失败时 |
| --- | --- | --- | --- |
| `check`（可选） | A 末尾 | 这个宿主能不能跑这个程序（Darwin AArch64 引擎：解释器必须是 ET_DYN） | 返回 errno（ENOEXEC），什么都没变 |
| `start_elsewhere` | vfork 子进程 | 在别处起新程序：同一宿主进程里的新 guest 进程、zygote 的干净 worker，或者宿主 fork 后由本线程继续（返回 0，并交回这个进程现在的文件表） | 回答就是调用的值；没有这个原语的宿主回 ENOSYS |
| `build`（可选） | B 之后、C 之前 | 在旧映像旁边造出新映像里可能失败的部分（Windows 的 `windows_image_exec_build`，Darwin x86-64 的新地址空间） | 返回 errno，旧映像原样 |
| `replace` | C | 引擎丢掉旧翻译，新映像替换旧映像，线程寄存器设成新程序入口 | 进程以 SIGSEGV 结束（`kernel_signal_fatal`；单独结束的 guest 进程由 `kernel_process_end_apply` 收尾，调用返回 0 且 `task->exiting`，分发器结束线程） |

`replace` 之后，调用的寄存器（`task->regs`）就是新程序的入口状态，调用像别的调用一样经 `kernel_syscall_exit` 收尾，返回 0。所以跟踪者在 `PTRACE_EVENT_EXEC` 之后看到 execve 的出口停下，读到的是新程序的寄存器，和 Linux 一样（`tests/linux/ptrace_syscall.c` 的 execve 用例）。原来 Windows x64、Windows ARM64 和 Darwin AArch64 在 execve 成功后跳过这一步，直接进入新程序，那次停下就没了；Darwin x86-64 会停下，但寄存器还是旧程序的。

C 里不属于映像的那些——`kernel_process_exec`（robust list、凭据、名字、ptable）、关 close-on-exec 描述符、重置信号处理、清 `vdso_sigreturn`——由 core 在 `replace` 之前做，宿主不再重复（原来 `windows_image_exec_commit` 和 `darwin_guest_on_exec` 各做一遍）。

统一之前各宿主的差异，以及现在的样子：

| 宿主 | 原来 | 现在 |
| --- | --- | --- |
| Linux x86-64 | 自己排 A/vfork/B/C；C 失败 `die(SIGSEGV)` | `exec_elsewhere` + `exec_replace` |
| wasm | 自己排；C 失败 `end_request/apply` | 只有 `replace`（vfork 子进程在这里就是 fork 子进程） |
| Windows x64 | 自己排；重叠时在 C 里 build，失败 `crash(139)`/`die` | `start_elsewhere` + `build`（重叠时推迟到 `replace`）+ `replace` |
| Windows ARM64 | 多于一个线程就 `EBUSY`，不调 `kernel_process_exec` | 有 B 了：线程在安全点（`AArch64ShadowHost.ended`）和系统调用返回时看 `task->exiting` 结束 |
| Darwin AArch64 | 从不结束其他线程；装载失败 `darwin_host_end(125)` | 有 B；装载失败按 Linux 以 SIGSEGV 结束 |
| Darwin x86-64 | 多于一个线程就 `EBUSY` | 有 B：线程在安全点和系统调用返回时结束；`DarwinGuestEngine.exec` 拆成 `build`/`replace` |

验证：Linux（L）和 wasm（V）在本机跑过；Windows 和 Darwin 只编译过（C、D、B、G），没有运行。多线程 execve 的对照测试是 `tests/linux/exec_wait.c`。

### 3.2 Darwin 主程序的签名标识和构建目标

在只读文件系统上装载 Mach-O 时，主程序可以有签名标识而没有 Team ID。准备阶段按
装载器选定的 ARM64 切片验证页哈希和 Apple 签名链，并核对该 CodeDirectory 的哈希与
标识。只有验证结果与装载器一致，才记录主程序的签名元数据已核实。动态库的同一签发者
检查仍要求主程序有 Team ID。构建目标取自主程序的 `LC_BUILD_VERSION`，由
`proc_pidinfo` 的 flavor 30 返回。例如，macOS 为 1，iOS Simulator 为 7。

提交映像时一并替换进程表中的验证结果、构建目标和审计版本。fork 继承父进程的结果，
下一次 exec 重新验证。版本 7 快照的进程记录末尾可带一个 32 位构建目标，旧记录缺省为
未知。快照不保存新增的主程序签名验证结果。

`csops` 和 `csops_audittoken` 仍执行沙箱和进程版本检查。仅验证主程序时可读
`CS_SIGNED`、标识、Team ID 和 20 字节 CDHash，缺少 Team ID 返回 `ENOENT`。
主程序签名不授予平台身份，不能据此取出授权数据。平台代码、解释器和共享缓存的
验证条件保持原样。

检查 I 的 `darwin_cs_identity` 对照原生 macOS 和 Shadow 中的同一系统程序，比较
CDHash、标识长度、Team ID 缺失和构建目标，另测未验证映像、旧审计版本和授权访问。
`test_darwin_macho` 和 `test_snapshot_process_table` 覆盖构建目标解析、fork、exec 和恢复。

## 4. 被停住的线程：安全点上的字等待

把 `kernel_signal_park(task, regs)` 拆成"问一次"的接口：

```c
// 线程停在安全点 `regs` 上。0：可以继续跑 guest 代码。1：现在不能跑；*wait 是要等的字（`seen` 之后
// 变化）和截止时间（到期再打断还没停下的线程，即今天的 interrupt_running）。等到之后再调用一次。
int kernel_signal_hold(KernelTask *task, GuestContext *regs, KernelHoldWait *wait);
```

- 宿主在安全点的循环：`while (kernel_signal_hold(task, regs, &wait)) 等 wait;`。
  - 原生宿主用今天的 `HostThread.wait_signal` 就地等，行为不变。
  - M:1 下，线程的状态变成"在等字"，调度器转去跑别的线程，字变了再把它放回可运行队列。
- `task->parked`、`regs` 的设置和 `report_stopped`、`report_continued` 都留在 `kernel_signal_hold` 里。哪次调用开始停、哪次调用结束停，由 `task->parked` 区分。
- 已实现：`KernelHoldWait` 和就地睡的 `kernel_hold_wait` 在 `core/event/park.h`。`kernel_signal_park` 就是上面那个循环，加上 `kernel_current` 的切换（`HostThread.wait_signal` 放开的是 `kernel_current` 持有的锁）。截止时间留在 `*wait` 里：下次问时已经过了，就先 `interrupt_running`，和原来"等超时就再打断"一样。
- **ptrace 停止**用同样的形状。每次问先回答 tracer 排队的请求（`answer`），再看是否还停着。tracee 只在它自己的线程上读写寄存器（`32-ptrace.md`），这一点不变；在 M:1 下，"被唤醒回答请求"就是调度器让它跑一下。
  - 已实现，公开为 `kernel_ptrace_hold(task, regs, &wait)`（`core/task/ptrace.h`），和 `kernel_signal_hold` 同形。每次问都先读 `wake` 再看 `stopped` 和请求队列：两者都在表锁下改，改完才动 `wake`。
  - 信号投递拆成了停前、停后两段（`sys_signal.c`）：
    - 停前：`deliver`（或强制信号的 `force_signal`）取到信号，被跟踪就调 `kernel_ptrace_stop_signal` 进入停止，把"从哪接着投递"记在 `task->trace_stop`（系统调用号、是否被打断、重启方式、是不是强制信号；`syscall` 是 tracer 看到、可能改了的 `orig_rax`），然后直接返回宿主。投递时的寄存器不动。
    - 停后：`kernel_signal_hold` 一开始先问 `kernel_ptrace_hold`；返回 0 后 `kernel_ptrace_resume` 取 tracer 给的信号，`resume_delivery` 接着投递（`deliver_after` 处理这个信号再继续循环，或 `force_after`）。接着投递可能又停（几个信号一起挂着），就再问。之后才是作业控制停止和冻结。
  - 所以宿主不用第二个调用点：投递之后本来就调 `kernel_signal_park`/`kernel_signal_hold`。原来投递之后不停的几处补上了 `kernel_signal_park`：Rosetta worker 的系统调用返回和安全点、AArch64 引擎的非法指令陷阱（`aarch64_shadow_trap_signal`）。
  - vfork 子进程：接着投递时默认动作可能结束子进程，所以宿主改成先 `kernel_signal_park`，再看 `kernel_vfork_killed`；`kernel_signal_hold` 对已被结束的子进程直接返回 0。`end_killed_vfork` 投递完父进程的信号后也调一次 `kernel_signal_park`。原生行为不变：原来停在投递中间，现在停在同一组寄存器、同一组锁上。
  - 其他 ptrace 停止（系统调用停止、fork/exec/exit 事件、`PTRACE_INTERRUPT`）还没有实现（`32-ptrace.md` 第 5 节第 3 步）。做的时候用同一个形状：在停止点记下停止、返回宿主，由 `kernel_signal_hold` 先问 `kernel_ptrace_hold`，再接着做停止之后的那一段。

## 5. 冻结的发起方

- **原生宿主**：发起快照的是控制线程，一个真正的宿主线程，不跑 guest 代码。它在 `kernel_signal_stop_others(KERNEL_STOP_PARK)` 里阻塞等待没有问题，保持原样。
- **M:1**：没有别的宿主线程，快照请求在两个时间片之间由嵌入方送进来。做法：
  - 设 `freezing`。和今天一样，这会让停着的系统调用以 `EINTR` 结束、之后重做，进行中的部分（已写的字节）照常作为结果返回。
  - 调度器只跑还没停到 `kernel_signal_hold` 的线程，直到全部停住，然后在调度器自己的循环里拍快照。
  - 判定"全部停住"和原生共用一个函数：从 `all_stopped` 抽出 `kernel_signal_all_stopped(process, how)`。

这样快照里不会有停在系统调用中间的线程：每个线程要么在安全点上，要么在系统调用入口、带着重做标记。和今天一样，不需要把 park 的状态写进快照。

## 6. 宿主要多给的

| 原语或能力 | 原生宿主 | wasm 宿主 |
| --- | --- | --- |
| `kernel_signal_hold` 的字等待 | `HostThread.wait_signal`，已有 | 调度器的等待队列 |
| `HostProc.start_exec` 可以"已开始、未完成" | 不需要：同步完成，或者返回错误 | 新的 wasm 内存和实例异步就绪时用 |
| C 返回分发器而不是不返回地进入 | Linux worker 改一处，Windows 已经是这样 | 只能这样 |

core 的策略不分宿主：A、B 能停下，C 不等待；被停住就返回去等。

## 7. 顺序和测试

全部先在 Linux worker 上做，本机作为对照（AGENTS.md）。

1. **Linux worker 的 C 改成返回分发器**（已完成）。纯重构。测试：`smoke.c` 的 `execve-threads`、`execve-threads-from-thread`，`spawn.c`，快照的 exec 用例。
2. **execve 的 B 停下**（已完成；与设计的出入见第 3 节 A、B）：
   - 准备好的程序交给 park 保管，宿主给释放函数；
   - `stop_changes` 队列；
   - `kernel_park_hold_killable`；
   - 在 `core/syscall.c` 给 execve（59、221）开窗口。
   - 新的 guest 测试放进 `tests/linux/park.c`，或写一个 exec 专用的。本机先过：
     - 其他线程在 guest 代码里打转、在 `read`/`futex`/`ppoll`/`epoll_wait`/`nanosleep` 里停着时 execve；
     - 等待期间不停有带处理函数的非致命信号打进来，execve 也不返回 `EINTR`；
     - 两个线程同时 execve，恰好一个成功，进程只剩新程序；
     - 另一个线程正在跑 vfork 子进程时 execve，等子进程 exec 之后才继续；
     - 被 SIGKILL 时没有泄漏，check K 覆盖准备好的程序。
3. **`kernel_signal_hold` 和 `kernel_ptrace_hold`**（已完成，见第 4 节）。纯重构，原生行为不变。测试：作业控制停止（smoke 的 SIGSTOP/SIGCONT 用例）、快照（L、M、`tests/windows/test_thread_stop.c`）、ptrace（`32-ptrace.md` 列出的测试）。
4. **`start_exec` 的"已开始"回答**（core 侧已完成，见第 3 节 vfork 子进程）：接口和 core 的停下先做好，原生宿主不用。等 wasm 宿主（M4）真正需要时再接上。

5. **execve 的编排进 core**（已完成，见第 3.1 节）：`kernel_execve` 和 `KernelExecHost`，五个 worker 都用它；Windows ARM64 和 Darwin 两个引擎因此有了 B。

做完 1 到 3，core 里就不再有"在宿主里睡着等别的线程"的地方。34-wasm.md 第 7.2 节第 4 类和"现状"一段相应更新。

## 8. 不做的，和待定的

- **exit_group** 不等待：它标记其他线程，宿主结束整个宿主进程。在 M:1 下是调度器丢掉这个进程的线程，不是等待。
- **定时器线程**（`core/task/timer.c`）属于 34-wasm.md 第 7.2 节"另外"一段，由调度器的时间队列代替，不在这里。
- **待定：execve 时进程正被作业控制停住**。Linux 的 `de_thread` 只等致命信号；被 SIGSTOP 停住的其他线程收到 SIGKILL 会醒来结束，所以 B 照样能完成。今天的实现也是这样：被标记为 `exiting` 的线程会离开 `kernel_signal_park` 的循环，然后结束、离开线程表。第 2 步加一个测试确认，先以本机为准。
