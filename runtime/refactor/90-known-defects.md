# 盘点时发现的缺陷

这些问题是为写重构计划而读代码时发现的。除"已用构建验证"一节外，**都没有运行验证**，修复前先写出能复现的用例。

"处理"一列说明它与重构计划的关系：

- **阶段 N 消除**：按计划改完后这个问题自然不存在，不需要单独修。
- **单独修**：与重构无关，可以随时修。
- **单独立项**：是功能缺失，超出本计划范围。

行号对应提交 `2a9b31f`。

## 已用构建验证

| 问题 | 位置 | 处理 |
| --- | --- | --- |
| Windows ARM64 worker 链接失败，缺符号 `aarch64_shadow_handle_async_signal` | `arch/aarch64/shadow_entry.S:215` 调用，只在 `macos/fixed_native.c:1028` 定义 | 阶段 0.3 |
| ~~`windows/build.py` 的源文件清单过时，缺 40 多个符号~~ | ~~`windows/build.py:263-271`~~ | 已消除：Windows 只有 `windows/build_x86_64.sh` 和 `build_aarch64.sh` 两个构建，源文件取自 `sources.txt`；`build.py` 只打包 rootfs，不再生成 profile 构建 |
| `core/` 的非 Windows 分支用了 macOS 专有接口，在 Linux 上有 5 处编译错误 | `futex.c:167`、`245`；`waiter.c:22`、`133`；`socket.c:704` | 阶段 0.7（`socket.c` 那一处在阶段 6.1） |

## 信号

| 问题 | 位置 | 处理 |
| --- | --- | --- |
| ~~Windows 两个 worker 都不向 guest 的信号处理函数投递信号。x64 只保存处置表和掩码，ARM64 连处置表都没有。排队的信号只能通过 signalfd 看到~~ | `windows/worker.c:984-1000`、`593-610`；`aarch64_worker.c` | 已消除：两个 worker 在 syscall 出口调用 `kernel_syscall_exit`，帧在 `abi/x86_64`、`abi/aarch64` 的 `signal_frame.c`；别的线程收下的信号经 `windows_thread_interrupt` 打断可中断的等待 |
| ~~Windows x64 上带信号掩码的 `ppoll`、`epoll_pwait` 返回 `ENOSYS`，`pselect` 静默忽略掩码~~ | `GuestHost.exchange_signal_mask` 未设置；`linux.c:770`、`817` | 已消除：掩码由 core 交换（`kernel_signal_swap_mask`） |
| macOS 上信号掩码存了两份，`exchange_signal_mask` 只更新其中一份 | `darwin_guest.c:80` 和 `fixed_native.c:55`；`darwin_guest.c:2763` | 阶段 2.3 消除 |
| ~~进程级待决信号每个信号只有一个槽位，实时信号不排队（影子引擎的线程级队列除外）~~ | `core/task/signal.h` 的 `KernelSignalState` | 已消除：`KernelSignalQueue`，实时信号先进先出 |
| 发给其他进程的实时信号被静默丢弃 | `darwin_guest.c:2745`、`fixed_native.c:1118` | 单独修 |
| macOS 的 `GUEST_KILL` 忽略 tid 参数 | `darwin_guest.c:2735-2738` | 阶段 4b 消除 |
| ~~x86-64 没有路由 `rt_sigtimedwait`、`rt_sigqueueinfo`；`rt_sigreturn`、`sigaltstack`、`rt_sigpending`、`rt_sigsuspend`、`pause` 只在提供 `KernelProcess.abi` 和 `host` 的 worker（目前是 Linux）上可用，其余返回 `ENOSYS`~~ | `core/linux.c` 的 x86-64 分发表；`core/task/sys_signal.c` 的 `delivers` | 已消除：两个架构都路由到 core（`kernel_sigtimedwait`、`kernel_rt_sigqueueinfo`） |
| ~~只在 syscall 出口投递：在纯计算循环里的线程收不到信号，直到它下一次进入 syscall~~ | `core/task/sys_signal.h` 的 `kernel_syscall_exit`；Linux worker 没有让运行中线程回到安全点的手段 | 已消除（Linux worker，影子和 AOT 引擎）：core 投递信号后调用 `HostThread.interrupt`，Linux 的实现是引擎的 `kick`：置 `X86ThreadState.safe_point`，再发宿主信号 64（与 guest 的 64 号信号共用，按 `si_value` 区分）。处理函数把被打断的寄存器交给 `x86_shadow_steer`：在块入口（块头里存着入口自身的地址）立即停下，在块中间用 TF 单步到下一个块入口，在调度器回到翻译代码的路上退回检查点（`shadow_entry.S` 的 `x86_64_shadow_restore_check`）。停下后引擎调用宿主的 `safe_point`，worker 在那里调用 `kernel_signal_deliver`。guest 自己设置的 TF 不生效（单步陷阱一律归引擎） |
| ~~阻塞调用开始前的竞态：`blocking_syscall` 检查完可投递信号、到宿主调用真正睡下之间到达的、由别的线程收下的进程级信号，不会打断这次调用~~ | `linux/worker.c` 的 `blocking_syscall` | 已消除：收下信号的线程若屏蔽它，core 置 `KernelProcess.forward_signals` 并 kick 它；它在投递自己的信号时（`deliver` 末尾的 `forward`）kick 一个不屏蔽该信号的线程（线程表 `KernelProcess.tasks`）。`blocking_syscall` 经 `linux_thread_host_call` 进宿主：被 kick 的线程在 `syscall` 指令之前就返回 `EINTR`（处理函数把落在检查和 `syscall` 之间的 PC 改到取消出口）。仍有的窗口：`host/posix/host_file.c` 经 C 库直接做的读写和 `poll` 不走这个入口，kick 若早于它们睡下就落空，信号要等调用自己返回 |
| ~~guest 的 `SIGSEGV`、`SIGBUS`、`SIGILL`、`SIGFPE`、`SIGTRAP` 处理函数不会运行，无论信号是故障还是别人发来的：这五个信号的宿主处置归引擎~~ | `linux/shadow.c` 的 `on_fault`，`linux/worker.c` 的 `engine_signal` | 已消除（Linux worker）：别的进程发来的（`si_code <= 0`）交给 worker 的 `catch_signal`；翻译代码里的故障和陷阱由 `x86_shadow_catch_fault` 停在安全点，引擎按原请求重新翻译该块找出 guest 指令（`X86InsnBoundary`），worker 调用 `kernel_signal_fault`（Linux 的 `force_sig_fault`）。禁止的指令（SIGILL）和跳到不可执行内存（SIGSEGV）也走这里。限制：故障必须落在某条 guest 指令译文的第一条宿主指令上，guest 寄存器才确定；落在引擎多指令改写序列中间的故障（例如 fs 前缀改写的第二条指令）仍以该信号结束进程 |
| The guest's red zone (128 bytes below RSP) under Windows exception dispatch | Windows dispatches synchronous faults and traps (INT3, UD2 and page faults) on the guest's stack below RSP. Asynchronous kicks use a translated block's safe-point check and deliver signals on the dispatch stack. Wine leaves the red zone alone (smoke.c `fault-redzone-sigtrap`, `fault-redzone-sigill`, and `isa skip red zone 16` for translate-time SIGILL, pass under wine and on Linux); Windows itself is not verified to, and its ABI has no red zone. The guest's signal frame (`abi/x86_64`) skips the red zone on every host. Translate-time SIGILL (forbidden instructions, `--cpu`) raises no host exception: the engine stops at its safe point on the dispatch stack, and the guest's handler gets si_code `ILL_ILLOPN`, si_addr and RIP of the instruction, and may longjmp or return past it (`smoke isa` under `--cpu=x86-64-v2` in tools/wine_smoke.sh) | Verify on Windows; if it overwrites the red zone, translated code must keep host RSP 128 bytes below the guest's while it can fault (a separate engine project). The engine's own state no longer waits below RSP on Windows (`X86ShadowHost.frames_on_stack`, 05-engine.md "Engine audit fixes"): only the guest's red zone is left exposed |
| 影子引擎的 `sigsuspend` 和 `sigtimedwait` 每 5 毫秒轮询一次 | `fixed_native.c:1247`、`1174` | 阶段 4b 消除 |
| ~~`SA_RESETHAND` cleared the whole action on delivery~~ | `core/task/sys_signal.c` | Fixed: delivery resets only the handler to `SIG_DFL`; `sa_flags` (`SA_SIGINFO`, `SA_RESETHAND`) and the mask stay, as Linux keeps them (LTP sigaction01). |

## 内存

| 问题 | 位置 | 处理 |
| --- | --- | --- |
| `MAP_LOCKED` is the only way memory becomes locked | `core/mm/mm.c` (`GUEST_LOCKED`) | `mmap(MAP_LOCKED)` marks the region, so `msync(MS_INVALIDATE)` is `EBUSY` and `madvise(MADV_DONTNEED/MADV_FREE)` is `EINVAL` there (LTP msync03). `mlock`, `munlock`, `mlockall` and `munlockall` do not set or clear the mark (x86-64 has no table entry for them), `MCL_FUTURE` is not kept, a fork child keeps the mark Linux would drop, and macOS (`darwin_guest.c`) does not record it. |
| `brk` 在 macOS 和 Windows ARM64 上不增长，只返回保存的值 | `darwin_guest.c:2660`、`aarch64_worker.c:380` | 阶段 4e 消除。Linux 和 Windows x64 已消除（`core/mm/mm.c` 的 `mm_brk`，堆紧接程序最后一个段） |
| ~~Windows x64 上有 futex 等待者时 `munmap`、`mremap` 返回 `EBUSY`，Linux 不会~~ | `windows/worker.c` | 已消除：等待者按地址登记，内存没了也继续等，直到被唤醒或超时，与 Linux 相同 |
| ~~Windows 上 `MAP_FIXED_NOREPLACE` 和 `mincore` 返回 `ENOSYS`；文件映射只支持私有的拷贝方式~~ | `windows/memory.c` | 已消除：前两项在 `core/mm/mm.c`；`MAP_SHARED` 的宿主文件映射是 section 视图，写入到达文件（04-kernel.md 的“Windows 的共享文件映射”） |
| Windows 的共享文件映射与 Linux 的差别 | `windows/memory.c`、`windows/memory.h` | 宿主限制，保留：越过文件末尾的页访问是 `SIGSEGV`，不是 `SIGBUS`（aarch64 guest 的 16K 页里，文件末尾所在的 4K 宿主页之后的部分也是）；映射后文件变长，已有映射看不到新的部分；有映射时缩短文件是 `EBUSY`；增长或搬移共享映射的 `mremap` 是 `ENOMEM`；`MAP_FIXED` 的共享映射与别的映射共用 64K 粒度、或地址与偏移对 64K 不同余时是 `EINVAL`；tmpfs、overlay 上层等不在宿主上的文件的共享映射是 `ENODEV` |
| ~~影子引擎模式下，Windows 仍把匿名的可执行映射在宿主上映射为可执行，虽然 guest 代码从不在那里直接运行~~ | `windows/memory.c` | 已消除：`ExecHooks.translates_all` 为真时 `core/mm/mm.c` 不向宿主要执行权限（Linux 同样） |
| 区域表不合并相邻区域 | `macos/darwin_guest.c`、`fixed_native.c` | 阶段 4e 消除。Linux 和 Windows 已消除：`mm_record_*` 之后相邻同权限的区域合为一个，跨越多个映射的 `mremap` 因此按 Linux 返回 `EFAULT` |

## 线程和进程

| 问题 | 位置 | 处理 |
| --- | --- | --- |
| `clone` of a process that shares the address space (`CLONE_VM` without `CLONE_THREAD` or `CLONE_VFORK`), and other flag sets core does not run | `core/task/sys_task.c` (`kernel_clone_decode`) | Returns `EINVAL`, as a Linux kernel built without the feature does, instead of `ENOSYS` (LTP clone02 now reports `EINVAL`, still TFAIL). A process sharing memory with its parent needs a second process over the same guest memory: its own feature. |
| aarch64 上 `clone` 一律转成 `GUEST_FORK`，后端必须自己拦截线程创建；`exit` 和 `exit_group` 不区分 | `linux.c:1223`、`1118` | 阶段 4d 消除 |
| ~~x86-64 上 `fork`、`vfork`（57、58）没有路由~~ | `core/linux.c` | 已消除。Windows x64 的 `fork` 已实现（`windows/fork.c` 的快照，见下一行） |
| Windows ARM64 创建线程时不保存 `CLONE_CHILD_CLEARTID`，忽略 `PARENT_SETTID` 和 `CHILD_SETTID`，`pthread_join` 可能挂起（待确认） | `aarch64_worker.c:521-540` | 阶段 4d 消除 |
| Windows ARM64 在一把全局锁下执行阻塞的标准输入读取，会卡住所有线程 | `aarch64_worker.c:322-334`、`516-560` | 阶段 3b 走 `KernelBlockHooks` 后消除 |
| Windows x64 上 `exit_group` 之后，其他线程有时还会再跑一小会儿（LTP exit_group01 时过时不过："Counter value has changed for thread[N]"） | `worker/win32_x86_64.c`、`host/win32/threads.c` 停线程的路径 | 未修；期望文件里标 flaky。Linux 在 `exit_group` 返回前同步结束所有线程，Windows worker 的停止是异步的，应当在 core 的退出编排里等到所有线程停在安全点再结束进程 |
| ~~Windows x64 的线程退出不处理 robust list~~ | `windows/worker.c` | Fixed: every thread that ends goes through `kernel_task_exit`, which walks its robust list (core/task/sys_process.h, "Futexes whose words hold tids") before the CLONE_CHILD_CLEARTID word is cleared |
| Core dumps | `core/process_table.c` (`with_core_bit`) | No core file is written. The wait status of a process a signal ends (and its `SIGCHLD`'s `CLD_DUMPED`) has the core dump bit exactly when Linux's `do_coredump` would dump to a `core_pattern` of `core`: the signal's default action dumps core (`SIGQUIT`, `SIGILL`, `SIGTRAP`, `SIGABRT`, `SIGBUS`, `SIGFPE`, `SIGSEGV`, `SIGXCPU`, `SIGXFSZ`, `SIGSYS`), the process is dumpable (`PR_SET_DUMPABLE` 1; 0 once its euid, egid, fsuid or fsgid changes or it gains capabilities, until an `execve` under its own ids) and its soft `RLIMIT_CORE` is a page at least. The process table keeps both per process (`KernelPidRecord.core_limit`, `dumpable`: a fork child inherits them, `execve` keeps the limit, snapshots record them) and sets the bit whatever the host reported, for every worker with a table; the default is Linux's init's, soft 0 and hard unlimited. The Linux worker dumps nothing of itself on the host (its host `RLIMIT_CORE` goes to 0 as it dies). Smoke `core-dump-*` (checked on the host too), LTP kill11. Not covered: `/proc/sys/kernel/core_pattern` and `suid_dumpable` do not exist; the other limits are still `RLIM_INFINITY` and their `setrlimit` is ignored; macOS keeps its own limits and reports its host's status. | Write an ELF core file to the cwd when a tool needs one |
| 影子引擎在 `execve` 和 `fork` 前不检查线程数（待确认是否有别处保证） | `fixed_native.c:1428-1461`、`1480-1501` | 阶段 4f 在 `core/` 统一检查 |
| ~~路径 1/3/4 的 `execve` 进入影子引擎时仍持有进程锁，且运行在 64 KiB 的调度栈上~~：必然死锁 | `worker.c:1448`、`fixed_native.c:1705` | 阶段 1.4 已修正 |
| ~~Windows ARM64 的 `getppid` 固定返回 1~~；线程号从 Windows 进程号开始递增 | `windows/threads.c` | `getppid`: the ARM64 worker is its instance's only process and answers 0 (no parent in the instance); x64 answers from the process table (refactor/07-instance.md 7.5). ARM64 pids and tids are still Windows numbers until it joins the table. 线程号单独修 |
| Windows `fork` 的限制：只有 x64 影子引擎能 `fork`（静态引擎把 guest 栈放在宿主线程栈上；ARM64 已有快照，但 fork 还没有改用它）；子进程只继承管道、宿主文件和标准流，socket、rootfs 镜像里的 fd、eventfd、timerfd、epoll 返回或变成已关闭；`execve` 只能执行 `/proc/self/exe` 和替换程序 | `windows/worker.c` 的 `snapshot_files`、`exec_file`；`windows/children.c` | 阶段 7 的作用域清单（7.1）和实例级对象（7.3）；`execve` 任意程序要等 Windows worker 接入挂载表 |
| ~~core 的 futex 等待不可中断：等在 futex 上的线程要等超时或被唤醒才看到信号~~ | `core/futex.c` | 已消除：`FUTEX_WAIT`、`FUTEX_WAIT_BITSET` 睡在 `kernel_blocker_wait_interruptible` 上，可投递的信号使其返回 `EINTR`，Windows 的 `windows_thread_interrupt` 经 `kernel_task_interrupt` 也叫醒它们（单元测试 `tests/core/test_futex.c`）。~~`FUTEX_LOCK_PI` 仍不被信号结束~~ Fixed: a signal ends its wait with `-LINUX_ERESTARTNOINTR`, which `kernel_syscall_exit` starts again after the handler whatever its flags (`GUEST_RESTART_ALWAYS`), as Linux does;带相对超时的 `FUTEX_WAIT` 在 `SA_RESTART` 处理函数后以完整超时重启，Linux 返回 `EINTR` |
| ~~`run --instance` 加 `ELFRUN_FIXED_NATIVE=1` 返回 `EINVAL`~~ | `macos/instance.c:198-200` | 阶段 1.3 已消除（该选项删除） |

### The process table (refactor/07-instance.md, 7.5)

| Gap | Now | Handling |
| --- | --- | --- |
| ~~Terminal job control on the Linux worker~~ | Fixed: a host terminal names itself to core (`KernelFileOps.terminal`, its device number), and `TIOCSPGRP`, `TIOCGPGRP`, `TIOCSCTTY`, `TIOCNOTTY`, `TIOCGSID` and the SIGTTIN/SIGTTOU checks of reads, writes (`TOSTOP`), `tcsetattr` and `tcsetpgrp` are the table's, in guest groups and sessions (core/task/sys_process.h, "Terminals"). The host's groups never change, so no id crosses the host boundary; the worker's controlling terminal is the first session's (smoke.c `terminal-job-control`) | |
| ~~Typed signals, `/dev/tty`, taking a terminal on open, hangups and orphaned groups on the Linux worker~~ | Fixed (core/task/sys_process.h, "Terminals"; tests/linux/tty.c, pty_expect.py and the `rootfs-tty-*` runs of busybox sh): ^C, ^\\ and ^Z reach the guest foreground group of their terminal only. The host's line discipline keeps the characters; on a pseudo-terminal the guest made, what a guest writes to its master sends the signals its replica's modes give (`kernel_terminal_typed`), and on the host's own controlling terminal each worker drops a terminal signal (SI_KERNEL) unless its process is in the guest foreground group (`kernel_terminal_signal_reaches`, read without the lock). `/dev/tty` opens the caller's guest controlling terminal (`KernelDevFs.open_terminal`), `ENXIO` without one; a session leader without one takes the terminal it opens without `O_NOCTTY`, and the host never does (every host open is `O_NOCTTY`). `TIOCNOTTY` from a leader sends the foreground group SIGHUP and SIGCONT, a leader's exit SIGHUP (Linux's rule for a pseudo-terminal), and the session loses the terminal; a group an exit orphans that has a stopped member gets SIGHUP and SIGCONT; a background read, or a write with `TOSTOP`, from an orphaned group fails with `EIO`. `WUNTRACED` and `WCONTINUED` see the stops and continues | |
| What terminal job control still leaves out | The host itself discards a stop by SIGTSTP, SIGTTIN or SIGTTOU (the guest's default action is the host's) when the worker's host group is orphaned: when the worker leads its host session (`setsid vmia ...`, a terminal emulator's or `script`'s direct child); run as a shell's job, it is not. `TIOCSWINSZ` on a pseudo-terminal the guest made sends no SIGWINCH (the host terminal's SIGWINCH is routed like ^C). `stat` of `/dev/tty`, and `fstat` of what it opens, read the host's numbers (5:0 for the name; the terminal's own for the file, where Linux reads 5:0); a guest controlling terminal that is neither a pseudo-terminal replica nor the host's own reads `ENXIO` at `/dev/tty`. Characters written to a master other than by `write`/`writev` (`sendfile`, `splice`) are not looked at, and `VLNEXT` does not quote one. A leader's exit hangs up the host's own terminal as a pseudo-terminal's (SIGHUP to the foreground group), not with Linux's `vhangup` of a real terminal. One change hangs up at most 8 groups. A worker restored from a snapshot does not know which terminal is the host's, and takes every terminal signal, as before. SIGTTIN and SIGTTOU from the checks are sent as `kill` from the caller (SI_USER), not as the kernel's. The Windows worker parks guest threads cooperatively for job stops. The Windows console lacks guest process-group routing for Ctrl+C (`SetConsoleCtrlHandler` receives events for every attached process) and guest pseudo-terminals are still missing (`posix_openpt` fails; tty.c skips). | Route Windows console events through the table; core pseudo-terminals |
| ~~PI and robust futex owner tids on the Linux worker~~ | Fixed: core/ runs every PI command and the robust lists on guest tids (`kernel_futex_pi`, `kernel_futex_exit_robust_list`, the heads in the process table), with the host's futexes (Linux) or the process's futex table (Windows) for its waits (`KernelFutexWords`). Unit test tests/core/test_futex.c, smoke.c `pi-futex-*`, `pi-mutex`, `robust-mutex-*`, `get-robust-list`. A process that SIGKILL or a crash of its worker ends has its lists walked by its keeper (core/instance.h, "Keepers"; linux/host_process.h; only a worker whose guest has a shared mapping starts one, since a robust mutex in private memory dies with the process), a host process in the Linux worker's address space that walks once the worker is gone; its reaper waits for the walk (`kernel_instance_process_ending`), so the mutexes read `EOWNERDEAD` by the time the parent's wait returns (smoke `robust-mutex-process` with SIGTERM and SIGKILL, `robust-mutex-process-waiter`; unit test `check_robust_lists`). The Windows worker walks its lists before an engine fault or an unhandled exception ends it, and its SIGKILL comes through its mailbox as a signal. Still missing: a Windows worker that another program terminates (`TerminateProcess`, the job closing) leaves its lists unwalked, since Windows keeps no memory of a process past its end; a Linux worker whose keeper could not start (no `pidfd_open`, more than `KERNEL_PID_SLOTS` workers) goes without; priority is never inherited (an unlock wakes every waiter, which take the word in turn); on macOS futex waits do not cross processes (each has its own table; the Windows x64 worker's do since G1, 21-object-scope.md), so a contended process-shared PI mutex whose owner is another process is not handed over at the unlock there, and a waiter sleeps until its timeout | Windows: keep a copy of the shared-memory words a process holds, for the broker to walk at its death |
| ~~A guest child subreaper on the Linux worker~~ | Fixed with the instance broker (13-broker.md, section 7): the broker is the host subreaper, and the table sends the `SIGCHLD` of an orphan, or of any child whose reporter is not its guest parent's host process, as `SI_QUEUE` with the `CLD_*` code in `si_errno`, which the receiving worker turns back into the guest's siginfo | |
| ~~Orphans after their handle owner died on Windows~~ | Fixed with the instance broker (13-broker.md, sections 6 and 7): the launcher holds every member, which the job's completion port announces, and reports every death from the port (smoke `broker-orphan`). A member that ends before the broker has opened it, with no handle of it left anywhere, is reported killed by `SIGKILL`: that takes a fork child that ends, and a parent that has closed its handle, before the broker has read the port's message of its start | |
| ~~Wait before the host process is gone on Windows~~ | Fixed on x64: the worker closes guest descriptors and samples CPU counters before exit. The job broker publishes the wait status and reconciled CPU times after host death. Core credits the parent's `RUSAGE_CHILDREN` when a guest wait consumes the exit. | Windows live stop/continue reports still lack live CPU samples. |
| ~~A child's `SIGCHLD` can arrive after the parent's wait returned it, on Windows~~ | Fixed: a zombie whose parent's notice has not gone out yet (`KERNEL_PID_NOTICE_PENDING`, core/process_table.h) is not waitable; the change that ends it sends the notice once it lets go of the lock, then makes it waitable and wakes the parent's waits again (`deliver`); a host process that dies in between has its end send the notice (`kernel_ptable_host_exited`). A wait that returns a child first has the host hand over the signals it holds (`KernelProcessTableHost.receive`: the Windows worker drains its mailbox from the waiting thread, one drainer at a time). Smoke `signal-sigchld` no longer yields before it looks; `smoke sigchld N` is the stress test (fork, `_exit`, `waitpid`): 2000 rounds with no late signal under wine (shadow engine) and on the Linux worker, where 1 to 5 waits in 200 had been early under wine. Unit test `check_notice_pending` | |
| `SO_PEERCRED` on macOS | Never a host pid: the guest pid of the pair's creator for `socketpair`; a pathname or abstract socket's peer (through the broker) reads pid 0 (core/net/socket.c). On the Linux and Windows x64 workers `AF_UNIX` is the instance's own and `SO_PEERCRED` is Linux's (14-unix-sockets.md, section 5) | With `KernelInstanceShared` on macOS |
| Control messages of internet sockets on the Linux and Windows workers | `sendmsg` with control data fails with `EOPNOTSUPP`, `recvmsg` reports none (core/net/socket.c). `AF_UNIX` sockets carry `SCM_RIGHTS` and `SCM_CREDENTIALS` (guest ids only; 14-unix-sockets.md) | `IP_PKTINFO`, `SO_TIMESTAMP` and the like when a program needs them |
| ~~`F_SETOWN`, `F_GETOWN`~~ | Fixed: signal-driven I/O is core's (core/fasync.h). `F_SETOWN`, `F_GETOWN`, `F_SETOWN_EX`, `F_GETOWN_EX`, `F_SETSIG`, `F_GETSIG` and `O_ASYNC` keep the owner (a guest pid, process group or tid; `ESRCH` for none), the signal and the descriptor with the open file description (`GuestFileAsync`), and `F_GETFL` shows `O_ASYNC`. The host watches the file (`HostAsync.watch`); the Linux worker has the host kernel do it, owned by a watch thread of its own (`F_SETOWN_EX` `F_OWNER_TID`, `F_SETSIG` 63), which takes the changes with `sigwaitinfo` and has core send `SIGIO` (`SI_KERNEL`) or the `F_SETSIG` signal (`POLL_*`, `si_band`, `si_fd`) to the owner through the process table, as kill does (the Linux worker queues every signal it sends another worker with the guest's own siginfo, `queue_guest_signal`). Out-of-band data sends `SIGURG` to a socket's owner (stream `send` takes `MSG_OOB`), and a host queue overflow `SIGIO` to every owner. Smoke `async-owner`, `async-pipe` (a child writes, the reader gets `SIGIO` naming its descriptor), `async-other-owner`, `async-terminal`, `async-socket`, `async-socket-rt`, `async-urgent`, `async-urgent-ahead` (the pointer arrives before its byte: the watch thread peeks at the byte under the socket's lock, `has_urgent_data`), on both engines; unit test tests/core/test_fasync.c. Not covered: the Windows and macOS workers have no `HostAsync` (fcntl keeps what it is given, nothing is sent); the kernel's own files (eventfd, timerfd, signalfd: Linux sends nothing for them either; `/dev/fuse` and netlink sockets, which Linux does signal) are not watched; a fork child's inherited watched files stay watched by the parent's thread until the child sets an owner or `O_ASYNC` on them, so nothing is sent once the parent has closed its copy; a snapshot does not record the state; no permission check (Linux's `sigio_perm`) | |
| ~~`F_SETLEASE`, `F_GETLEASE`~~ | Fixed: core/lease.h keeps read and write leases in the instance's shared table (`KernelInstanceShared.leases`; a process-local one without shared memory), with Linux's checks (`EACCES` for a file the caller does not own, `EAGAIN` for a conflicting open or lease or an unlock already pending, `ENOLCK` when the 64 records are used). An open (`sys_openat`) or `truncate` that conflicts sends the holder `SIGIO`, or its `F_SETSIG` signal with `POLL_MSG` and the descriptor, then fails with `EWOULDBLOCK` under `O_NONBLOCK` or waits until the holder lets go or `/proc/sys/fs/lease-break-time` (45 s) passes (LTP fcntl23-26, fcntl32). | Gaps: a lease checks only the setter's own descriptor table for other opens; a fork child's copy of the description does not hold the lease; no `sigio_perm`-style check on the signal; `lease-break-time` is read-only; the waiting opener polls every 10 ms and a signal ends the wait with `EINTR` rather than restarting it. |
| ~~Blocked signals the guest ignores on the Linux worker~~ | Fixed: core tells the host to drop a signal the guest ignores only while no thread of the process blocks it (core/task/sys_signal.c, "What the host catches"; `KernelProcess.ignored`, `ignored_caught`). A thread that blocks an ignored signal has the host catch it, at the cost of a fence when its mask grows and one `rt_sigaction` the first time (1M block and unblock pairs: about 170 ns a call before and after); a new disposition looks at every thread's mask again. As on Linux, a thread that waits for a signal it does not block (`sigtimedwait` unblocks the set only while it waits) does not keep it: Linux's `real_blocked` is the mask before the wait. Unit test tests/core/test_signal.c `check_ignored_routes`, smoke.c `signal-ignored-blocked` (`SIGUSR1` and `SIGCHLD` ignored and blocked, sent by a child, taken by `sigtimedwait`, both engines). The Windows workers have no host routes: every signal reaches `kernel_signal_post`, which keeps a blocked one. The host keeps catching an ignored signal a thread unblocked until its disposition changes again; the kernel drops it as it arrives | |
| ~~`/proc/<pid>` of other processes~~ | core/fs/procfs.c | Fixed: `/proc` lists every process of the table, and each pid serves `stat`, `status`, `comm`, `cmdline`, `exe` and `task/<tid>` from it (guest pid, ppid, pgrp, sid, state, threads, exit code). The table owns what another process could only tell from its memory: a process publishes its program's path and command line (`KernelPidProgram`, 256 bytes each, cut at a whole byte with a NUL) at its start and at each `execve` (`kernel_process_show`), and a fork inherits its parent's. A process's own `/proc/self` still reads its own (`KernelProcFs`, a 4096-byte command line). A zombie's `cmdline` is empty and its `exe` is `ENOENT`, as on Linux. What only another process's memory or descriptors could answer (`environ`, `maps`, `statm`, `limits`, `auxv`, `cwd`, `fd/`) is `EACCES`, as Linux answers for a process that is not dumpable |
| What `/proc/<pid>` of another process leaves out | `vsize` and `rss` read 0 (busybox `ps` shows such a process as `W`, a kernel thread); `cmdline` and `exe` stop at 256 bytes (a longer `exe` reads `ENOENT`); `Uid`/`Gid` are the reader's (the table keeps no credentials); `tty_nr` is 0; `utime`/`stime` are those the table recorded at exit; the state is `R`, or `S` from the moment the thread sleeps in an interruptible wait until it wakes (`kernel_task_sleeping`, published by the outermost `kernel_block_begin`, after the checks that could end the call at once: smoke `proc-state-*`, LTP futex_wait07), so a call that only may wait (a read of a regular file, `fsync`) shows `S` while it lasts and Linux's `D` never shows; `thread-self` names the process, not the thread; without a table (macOS, Windows ARM64) only the process itself is listed; on Windows no process reads `T` (it cannot stop one), and a program exec'd through `/proc/self/exe` shows that path for `exe`, since its file is a host file no guest mount names | Publish credentials, memory sizes and the controlling terminal in the table when a tool needs them |
| A parent's `wait4` on the Linux worker that never returns | Seen in check L on origin/main (46e8c6a's parent f0ce8a3, `shadow-spawn`) and on the merged tree (`shadow-smoke`, after `preadv-pipechild`): the parent waits in `kernel_ptable_wait` (`wait_children`, `host/linux/process_table.c`) for a child whose host process is already gone, the reaper thread idle in `waitid`, and the zygote waiting for its next request; three of four check L runs on 2026-12-05 met it, two of them in `shadow-spawn`. A later run stopped in `shadow-smoke_pie` (the same output) with its guest process's threads in futex waits and a host process of its in `recvmsg` on a socket; that one was not traced to `kernel_ptable_wait`, so it may be another fault. Neither the exit nor its notice reaches the table's waiter | Find where the child's end is lost between the reaper and the table (a notice sent before the waiter's `seen` was taken?) |
| A child's `SIGCHLD` handled twice, or after the parent's wait returned it, on the Linux worker | Since the child-signal mailbox (`child_signal_mailbox`, `notify_parent` and `linux_signals_receive_child` in `host/linux/`): a program that counts `SIGCHLD` with an `SA_RESTART` handler while it forks and waits one child at a time sees 2 (sometimes 3) signals for one child in most rounds, on origin/main dea79f9 as on the merged tree; with a second, idle thread as well. The smoke check `signal-sigchld` (one handler run by the time `waitpid` returns) fails on every run of the merged tree (53c6bb2, 6c4fe5e) and passed in the one run of dea79f9 | Find which path posts the second one: the watch thread's `sigwaitinfo` (`async_main`), the wait's `receive`, or a host `SIGCHLD` that reaches a guest thread's handler with `si_code` not above 0 |
| macOS orphans' `getppid` | The supervisor's table (macos/instance_jobs.c) reparents orphans to pid 1, which is not a process there: `getppid` reads 0, where the old job table answered 1 | Mark the instance's first process a child subreaper |

### The instance broker (refactor/13-broker.md)

| Gap | Now | Handling |
| --- | --- | --- |
| `SCM_RIGHTS` does not import yet | `Instance.import_handle` works on Linux and Windows x64; its users are FUSE passthrough opens (12-fuse.md, section 9) and the test-only ioctls (`GUEST_TEST_IOCTL_*`, core/guest.h). `SCM_RIGHTS` on the Linux worker is the one to come | 13-broker.md, section 11 |
| Import on macOS | `import_handle` is NULL: Darwin has no `pidfd_getfd`, and `task_for_pid` needs an entitlement | An export model (13-broker.md, section 10), once macOS has `KernelInstanceShared` |
| The `/proc` fallback of a Linux import | Taken under Yama `ptrace_scope` 2 or 3 or before Linux 5.6; the test machine has no Yama, so only `pidfd_getfd` is exercised. A socket or anonymous inode cannot be reopened (-EPERM) | Test on a host with Yama scope 2 |
| Snapshots of a multi-process instance | The broker holds no guest state, but it does not coordinate snapshots yet: one process is saved, by its own control thread | 13-broker.md, section 9 |
| Linux orphans end with pid 1 | As in a pid namespace, the instance ends when guest pid 1 does: the broker kills every member still running. Before the broker, orphans outlived pid 1 | Intended (13-broker.md, section 2) |

## 文件

| 问题 | 位置 | 处理 |
| --- | --- | --- |
| ~~Socket calls on a file that is not a socket, and `recv` flags stream sockets refused~~ | `core/net/socket.c`, `windows/worker.c` | Fixed: core sends a socket call to a kernel file's socket operation only when the file is a socket (`guest_socket_kernel`), so `/dev/null` and the like get `ENOTSOCK`; `recv(MSG_OOB)` without urgent data is `EINVAL` at once and `MSG_ERRQUEUE` on an empty queue `EAGAIN` (LTP recv01, recvfrom01, send01, sendto01, listen01). On Windows, Winsock reports no urgent data as would-block, which core maps to `EINVAL`. |
| ~~`/proc/sys` was missing~~ | `core/fs/procfs.c` | Fixed: `/proc/sys` and the directories below it list the generated `sys/` files, now with `fs/lease-break-time`. |
| macOS 上对内核对象的 fd 执行 `ftruncate`、`fallocate`、`flock`、`FIONREAD`、`FIONBIO`，实际操作的是宿主的 0 号 fd | `darwin_guest.c:1690-1705`、`1817`、`2599-2644` | 阶段 3b 消除 |
| macOS 的 `statfs(path)` 返回的是当前目录所在文件系统的信息 | `darwin_guest.c:891` | 阶段 3c 消除 |
| macOS 的 `readv`、`writev` 和 `flock` 阻塞时一直持有进程锁 | `darwin_guest.c:350`、`2643-2649` | 阶段 3b 消除 |
| macOS 的 `mkdir`、`unlink`、`rename`、`symlink` 等不查虚拟挂载 | `mutate_guest`，`darwin_guest.c:448-462` | 阶段 3c 消除 |
| macOS 的 `/proc/self/cmdline` 为空，因为设置进程信息时 `argc` 传的是 0（待确认） | `darwin_guest.c:246` | 阶段 4f 的 `sys_execve` 里统一设置 |
| macOS 上 `mkfifo` 可能被应用两次 umask（待确认） | `darwin_guest.c:2514-2519`、`rootfs_ipc.c:176` | 阶段 3c 消除 |
| macOS 的 `mknod` 对普通文件模式返回 `EPERM` | `darwin_guest.c:2514-2519` | 阶段 3c 消除 |
| Windows 上相对于真实目录 fd 的路径一律返回 `EBADF` | `windows/worker.c:856`、`904` | 阶段 3c 消除 |
| Windows 上 `access(X_OK)` 对 rootfs 镜像里的文件返回 `EACCES` | `windows/worker.c:1150` | 阶段 3c 消除 |
| Windows 上 `AT_EMPTY_PATH` 加 `AT_FDCWD` 的 `stat` 得到的是根目录 | `windows/worker.c` 的 `file_status` | 阶段 3c 消除 |
| Windows 的宿主挂载被多个操作忽略：`rename`、`symlink` 返回 `EROFS`，`getdents` 返回 `ENOTDIR`，`chdir` 不查它 | `windows/worker.c:1170-1185`、`1292`、`1207-1224` | 阶段 3a 补 `getdents`，阶段 3c 消除 `chdir`；`rename` 等单独立项 |
| Windows 宿主挂载的 `stat` 用默认 uid 而不是有效 uid | `windows/host_dir.c` | 单独修 |
| ~~Windows 的 `FIONBIO` 会清掉 `O_APPEND`~~ | ~~`windows/win_hal.c:153`~~ | 已消除：那段代码没有调用方，已删除 |
| Windows 上 rootfs 镜像里已存在的文件用 `O_CREAT` 打开返回 `EROFS` | `windows/worker.c:1121-1137` | 阶段 3c 消除 |
| Windows 的 `fcntl` 可能解引用空指针（待确认 `core/` 是否对所有命令预先检查了 `EBADF`） | `windows/worker.c:1318-1323` | 阶段 3b 消除 |
| Windows 把 rootfs 镜像文件和宿主挂载文件报告为永远可读可写；只有 socket 和管道能加入 epoll | `windows/fd_events.c:38-65` | 单独修 |
| `stat` 结构体的布局取决于平台而不是 guest 架构 | `darwin_guest.c` 的 `emit_stat`、`windows/worker.c` 的 `fill_kernel_stat_*` | 阶段 3b 消除 |
| `pread`、`pwrite` 只传 fd 号，没有取文件引用，阻塞期间 fd 被关闭并复用时会操作到错误的文件 | `linux.c:517-530` | 阶段 3b 消除 |
| 虚拟文件系统：`access` 忽略模式；创建文件不应用 umask；tmpfs 不跟随符号链接（打开得到 `ELOOP`） | `core/vfs.c`、`core/fs/tmpfs.c` | 前两项由阶段 3c 的 core 路径 syscall 消除；`/dev` inode 已修 |
| `SEEK_DATA`、`SEEK_HOLE` 在所有平台被拒绝 | 各平台的 `lseek` | 单独立项 |

## syscall 表的缺口

`sh runtime/tools/syscall_gaps.sh`（需要 `ZIG`）对照 zig 自带的 Linux UAPI `<asm/unistd.h>`，列出 `core/syscall_table.c` 没有表项的调用号；有表项但故意返回 `ENOSYS` 的不算缺口。下表按该脚本的输出整理（x86-64 共 379 个调用，没有表项的 186 个；aarch64 共 322 个，没有表项的 130 个）。`chmod`、`creat`、`truncate`、`prctl` 早已路由；`utime`、`utimes`、`futimesat`、旧版 `getdents`、`preadv`、`pwritev`、`preadv2`、`pwritev2`、`fchmodat2` 已路由到 `utimensat`、`getdents64`、`pread`/`pwrite` 和 `fchmodat` 的 core 路径。

| 类别 | 只缺 x86-64 | 两个架构都缺 |
| --- | --- | --- |
| 资源和计时 | `setrlimit`、`getitimer`、`setitimer`、`alarm`（`getrusage`、`sysinfo`、`getpriority`、`setpriority` 已路由，见"应用矩阵"） | `times`、`timer_create` 一族、`clock_settime`、`clock_adjtime`、`settimeofday`、`adjtimex` |
| 调度和内存 | `mlock`、`munlock`、`mlockall`、`munlockall`、`modify_ldt`、`set_thread_area`、`get_thread_area` | `sched_rr_get_interval`、`sched_setattr`、`sched_getattr`、`mlock2`、`mbind`、`set_mempolicy`、`get_mempolicy`、`migrate_pages`、`move_pages`、`remap_file_pages`、`pkey_*`、`mseal`、`map_shadow_stack` |
| 线程和进程 | `set_robust_list`、`get_robust_list`、`capget`、`capset` | `execveat`、`pidfd_open`、`pidfd_send_signal`、`pidfd_getfd`、`process_vm_readv`、`process_vm_writev`、`kcmp`、`unshare`、`setns`、`futex_waitv`、`futex_wait`、`futex_wake`、`futex_requeue`、`restart_syscall`、`ptrace`、`seccomp`、`setfsuid`、`setfsgid`、`personality`；aarch64 另缺 `setregid` |
| 文件 | — | `sendfile`、`vmsplice`、`copy_file_range`、`close_range`、`sync`、`syncfs`、`sync_file_range`、`readahead`、`fadvise64`、`name_to_handle_at`、`open_by_handle_at`、`fanotify_*`、`*xattrat`、`cachestat` |
| I/O 和事件 | — | `epoll_pwait2`、`io_setup` 一族、`io_uring_*` |
| IPC | SysV 的 `shm*`、`sem*`、`msg*` | `mq_*` |
| 挂载、模块和系统管理 | `ustat`、`sysfs`、`_sysctl`、`iopl`、`ioperm` 和已废弃的号码 | `mount`、`umount2`、`pivot_root`、`open_tree`、`move_mount`、`fs*`、`mount_setattr`、`statmount`、`listmount`、`swapon`、`swapoff`、`reboot`、`sethostname`、`setdomainname`、`syslog`、`acct`、`quotactl`、`*_module`、`kexec_*`、`bpf`、`userfaultfd`、`landlock_*`、`lsm_*`、`keyctl` 一族 |

`preadv2`、`pwritev2` 接受 `RWF_HIPRI`、`RWF_DSYNC`、`RWF_SYNC`（后两者写完后 `fsync`），其余标志（`RWF_NOWAIT`、`RWF_APPEND`、`RWF_NOAPPEND`）返回 `EOPNOTSUPP`。

`splice`、`tee` 有表项，对任何一对有效的描述符都回答 `EINVAL`（Linux 对不能 splice 的描述符的回答），调用方于是改用 read/write 复制（见"应用矩阵"）。

处理：只缺 x86-64 的调用多数已有 aarch64 的处理函数，补一行号表即可；两个架构都缺的按需要逐个立项。

其他不一致：

- `sysinfo` 是固定的假数据（16 GiB 内存）。`sched_getaffinity` 的掩码与 /proc/cpuinfo、/sys 一致（`kernel_online_cpus`）。
- `prlimit_guest` 调用 `GUEST_GETPID`（`linux.c:651`），是对宿主的隐含依赖。阶段 4a 消除。

## perf 事件

`perf_event_open` 在 core 里（`core/perf/`，设计和测量见 `perf-events.md`），每个宿主都可用。原来 macOS x86-64 worker 自己那一套实现的九个问题都已消除：钩子在 worker 里并读 x86 的 `rip`、每次系统调用拿全局锁加一次 `fcntl`、启动时建 256 MB 文件、环空间不回收、`poll` 每 5 ms 轮询、状态在宿主内存里、fork 子进程读继承描述符得到 `EOPNOTSUPP`、没有软件计数器。还剩下：

| 问题 | 位置 | 处理 |
| --- | --- | --- |
| `group_fd` 不支持，返回 `EOPNOTSUPP`（perf 退回逐个打开） | `core/perf/perf.c` 的 `kernel_perf_open` | 单独立项 |
| `mmap` 不检查偏移，`MAP_PRIVATE` 和只读映射（overwrite 模式）不拒绝 | `core/perf/perf.c` 的 `file_memory_object` | 单独修 |
| Windows 的 fork 和经新 worker 的 `execve` 不带 perf 描述符，新进程也拿不到任务的事件列表（`inherit` 不跟过去） | 描述符表的序列化（`worker/win32_x86_64.c`） | 单独修；未在 Windows 上运行验证 |
| macOS 和 Windows 没有逐线程缺页数，`page-faults` 只含 guest 自己的 `SIGSEGV`/`SIGBUS`；`context-switches` 只计阻塞 | `host/*/host_sync.c` 的 `host_thread_faults` | 单独修 |
| macOS x86-64 的环是具名共享内存，worker 崩溃时名字会留下；进程间没有 dumpable 状态，只对父进程近似成 dumpable | `host/darwin/perf.c` | 单独修 |
| `__ulock` 唤醒在 `host/darwin/host_wake.c` 和 `host/darwin/instance_shared.c` 各有一份 | 两个文件 | 后者的工作完成后合并 |
| macOS 代码只用 zig 对 x86_64-macos 编译过，没有在 Mac 上链接或运行 | `host/darwin/perf.c`、`host_wake.c`、`signal_mailbox.c`、`worker/darwin_x86_64.c` | 在 Mac 上跑 `process.perf-trace` 和 `process.perf-events` |

## 无用代码

| 内容 | 位置 | 处理 |
| --- | --- | --- |
| `GUEST_POLL_NOW` 和 Windows 的 `poll_now`：每个平台都设置了 `events->poll`，这条路径不会执行 | `linux.c:835-836`、`windows/worker.c:1051-1092` | 阶段 4a |
| ~~`run_guest` 里 `outcome == 2` 时调用 `fixed_native_run` 的分支：只有 Unicorn 构建会走到~~ | `macos/worker.c:1054-1057` | 阶段 1.4 起 native 到 shadow 的 `execve` 走这里 |
| `windows_events_notify` 是空函数，仍被调用 | `windows/fd_events.c:96-98`；`windows/worker.c:425`、`451` | 单独修 |
| ~~Windows ARM64 的 `fd_lock` 创建后从未使用；`win_engine.trace` 从未设置~~ | `aarch64_worker.c` | 已消除：两个字段都已删除，跟踪掩码来自 `WindowsWorkerOptions.trace` |
| ~~Windows ARM64 编译了 `host_dir.c` 和 `vfs.c` 但没有使用~~ | `windows/build_aarch64.sh` | 已消除：ARM64 worker 的文件在 core 的挂载表上（`windows/mounts.h`），入口与 x64 相同（`windows/launcher.c` → `windows_run_worker`） |
| macOS 代理的 `DEV_NULL`、`DEV_URANDOM` 请求可能已无调用方（待确认） | `macos/rootfs.h:8-13` | 单独修 |
| ~~`HostHal` 五个函数里只有 `host_pid` 有调用方~~ | ~~`windows/win_hal.c:74-80`~~ | 已消除：`core/host_hal.h` 和它在 `win_hal.c` 里的表已删除，主机接口按 ARCHITECTURE.md 的 `Host` 接口族建 |

## 原地执行退役之后（01-engines.md）

macOS 和 Windows 上的原地执行（macOS 的原地静态 PIE、双映射 JIT、`svc` 入口，Windows 的模式 (i)）已全部删除，每个 guest 都经影子引擎。以下是删除后尚未验证或尚未做完的部分。

| 问题 | 现状 | 处理 |
| --- | --- | --- |
| macOS 的改动只做了编译验证 | `macos/worker.c` 改写成只有影子引擎的 worker，`darwin_guest.c`、`darwin_file.c` 去掉原地路径，`fixed_native.c` 加了共享代码的失效；check_build 的 B、G 只编译和链接，没有在 Mac 上运行 | 在 Mac 上跑 `tests/elf-runtime/suite.py`，尤其是 `rewrite.elf-jit-alias-aarch64`、`rewrite.elf-jit-inflight-aarch64` 和 node |
| aarch64 影子引擎相对原地执行的性能未测 | x86-64 的数字（01-engines.md）来自 Linux；aarch64 在真实 Mac 上影子对原生没有测过 | 在 Mac 上跑 `tests/perf` 的同一组程序 |
| ~~aarch64 没有 AOT~~ | 已随 AOT 退役消除（05-engine.md"AOT 退役"）：两个架构都只按需翻译，不提前翻译，不留翻译缓存 | — |
| 双映射代码的失效是全局的 | 一个共享可执行映射被翻译后，所有可写共享映射都被写保护，任何一次写都丢弃全部共享代码（`engine/shadow/x86_64.c`、`macos/fixed_native.c` 的 `arm_shared_locked`）。不按对象（dev/ino、memfd）区分，有很多共享可写映射且频繁写的程序会反复丢弃和重译 | 按对象记录别名，见 05-engine.md"原地执行退役"的后续 |
| 双映射代码的其他写入途径 | 经 `write`/`pwrite` 写共享代码背后的文件、另一个进程写同一对象，都不会使翻译失效；宿主系统调用写入被保护的可写别名（如 `read` 进 JIT 区）在 x86-64 上返回 `EFAULT`（macOS 的宿主写区间会先放开保护） | 文件写入时按对象使翻译失效；宿主写入前放开保护 |
| Windows ARM64 没有双映射代码的失效 | `windows/aarch64_worker.c` 不认 `GUEST_SHARED`，经另一个映射改写的代码继续执行旧的翻译 | 移植 `fixed_native.c` 的 `arm_shared_locked`，或随两个 aarch64 worker 合并 |

## 其他

- `windows_events_is_virtual` 名不副实：它对所有内核对象都返回真，包括宿主挂载的文件和管道（`windows/fd_events.c:92-94`）。阶段 3b 之后这个函数不再需要。
- ~~Windows 启动器把 guest 环境、挂载、trace 和 stats 交给 worker~~：`WindowsWorkerOptions` 由 `windows_run_worker` 直接接收；挂载来源（rootfs、宿主目录句柄、交给 worker 的文件）由 `windows/mounts.c` 统一挂载并随 fork 继承。沙箱里的宿主目录挂载仍需启动器给 AppContainer SID 授权。
- `arch/x86_64/shadow_entry.S:92-94` 有一段像草稿的注释（"Wait: … No, gs:[0x28] is state!"），整理成对最终结论的说明。
- `PERFORMANCE_HANDOFF.md:60` 把 `build_aarch64.sh` 写成了 `build_aarch64.py`。阶段 0.6。
- ~~native rebase 在代码里不依赖 Unicorn，但 `README.md` 和 `suite.py` 说它依赖~~：native rebase 已随原地执行一起删除（01-engines.md"退役的进度"）。

## 引擎待办

这些是已知没做完的部分，不是缺陷回归。

| 待办 | 现状 | 处理 |
| --- | --- | --- |
| wine 下 `jit churn`（代码空间回收，`ELFRUN_SHADOW_BANKS=6:65536`）约 10% 的运行里 guest 以状态 11 退出 | 合并前（0b8e0d8）20 次失败 2 次，合并 ofd-instance、conformance-net 后 10 次失败 1 次，频率相同；Linux worker 上不出现 | 未查。疑与回收时另一个线程仍在旧代码里有关（Windows 上靠 SuspendThread 踢线程）。检查 S 失败时单独重跑确认 |
| ~~Windows x64 影子构建接入翻译缓存和指令策略~~ | 已完成：`--insn-policy`、`--cpu` 经 `x86_shadow_configure` 与 Linux 同一处读。翻译缓存一半已随 AOT 退役消除（05-engine.md"AOT 退役"）；`--engine` 只接受 `shadow`，`aot`、`aot-wait` 警告后照样运行 | — |
| ~~Windows 的缓存条目不共享页~~ | 已随 AOT 退役消除（05-engine.md"AOT 退役"）：没有缓存条目了 | — |
| ~~缓存条目由 worker 写~~ | 已随 AOT 退役消除（05-engine.md"AOT 退役"）：没有翻译缓存，worker 不再写下别的运行会执行的代码；Windows 启动器的缓存目录和 `vmiaContentCache` 能力一并删除 | — |
| `execve` 后的程序在 Windows 上换了地址 | 新程序在旧程序还在时装入（`windows_image_exec_build`），`MM_ARENA_PROGRAMS` 被占，程序落在 arena 顶部之下（如 `0x4fffff7c0000`），与 Linux 和首次启动时不同 | 随"地址布局"一项（快照一行）：先清空再装入 |
| ~~Windows 模式 (i)（构建期 profile 改写）改由 AOT 模式取代~~ | 已删除：Windows x64 只有影子引擎（01-engines.md"退役的进度"；AOT 模式后来也退役） | — |
| 快照 | Linux worker 和 Windows x64 影子 worker 已能保存和恢复单个进程，并互相迁移（11-snapshot.md"跨主机迁移"，`tests/migrate/run.sh`，check_build 的 M）：Windows 上 `elfrun run --control NAME` 加 `elfrun control NAME snapshot|snapshot-exit FILE` 拍，`elfrun run --restore FILE [--remap /GUEST]` 恢复，宿主目录挂载按 guest 路径重新绑定，Linux 目录根和 Windows pack 之间用 `--remap /`（`ELFRUN_SNAPSHOT_REMAP`），Linux 的目录上层 overlay 对应 Windows 的 `--rootfs-upper`。共享匿名映射在 Windows 上恢复成 section 的视图（同一批粒度里的几段合成一个视图，`core/snapshot/snapshot.c` 的 `shared_run_end`）；tmpfs（`/dev/shm` 等）的文件、打开的 tmpfs 文件和 tmpfs 文件的共享映射进快照，跨主机恢复（TMPFS 节，`*-shm`）；宿主文件的共享映射在拍摄时拒绝（"only shared mappings of tmpfs files are saved"，Windows 上的 section 视图同样，`windows-shared-file`）。跨主机已验证：计数、状态、fake-ip 名字（恢复的 worker 要有相同的 `--dns`/`ELFRUN_DNS`，否则拒绝）、拍摄时在信号处理函数里的 x86-64-v3 帧（宿主不是 v3 时 M 跳过这两项）、Alpine busybox sh。Windows 上尚缺：固定地址程序（`ET_EXEC`，在 arena 外）、恢复后的库列表（`dlopen` 中途拍摄的库恢复后 `dlopen` 失败）、宿主目录根下的符号链接、宿主目录里 Windows 要编码的名字（大写字母等，`core/fs/namecodec.h`：Linux 写的 `OUT/M` 在 Windows worker 的同一 guest 路径上是 `ENOENT`）；Windows ARM64 worker 已能拍和恢复（11-snapshot.md"aarch64"，未在真机验证），静态配置的 x64 worker 拒绝 `--control`、`--restore`。Linux worker：`ELFRUN_CONTROL` 的控制 FIFO 上 `snapshot FILE` 冻结所有线程（`kernel_signal_freeze`，线程停在系统调用退出和安全点处）后写出 core 的流格式，`elfrun-linux --restore FILE` 在新 worker 里继续；内存、寄存器（含 FP/向量）、信号状态、进程表（pid、tid 不变）、挂载（含 `/etc` 的网络身份文件）、fd（路径文件、生成的文件、宿主管道连同未读字节、eventfd、timerfd、epoll、signalfd，socket 恢复为 `ECONNRESET`，loopback 表不保存）和 guest 单调时钟（实例级偏移，`core/task/clock.h`）都接得上。尚缺：多进程（有子进程时拒绝）、宿主文件的共享映射、`core/pipe.c` 的管道、相对睡眠和超时按原时长重来、CPU 时间时钟从零开始、原生 RDTSC 不受偏移影响、间隔定时器（robust list 的头在进程表里，随表恢复）、macOS worker 的接入、`windows/fork.c` 改用 core 的流（寄存器编码和文件种类可以复用）。**地址布局**：跨宿主恢复的前提是布局相同：Linux 和 Windows worker 已共用 core 的布局规则（`core/mm/mm.h`，04-kernel.md 4e），尚不相同的有：Windows 的 `execve` 在旧程序还在时装入新程序，旧程序占着的地址被跳过（Linux 先清空再装入）；Windows 不支持 `MAP_32BIT`；Windows 静态引擎的 guest 栈在宿主线程栈上；Windows ARM64 worker 的 mmap 和 macOS worker 仍由宿主选地址（macOS 的镜像装在 JIT 区间里改写，固定地址镜像有 `fixed_backing` 另一份地址），要在 macOS 机器上验证后再接入。**页大小**：guest 页大小已由 guest 架构的 ABI 决定（`GuestAbi.page_size`：x86-64 4K，aarch64 16K，04-kernel.md 4e），同一个 aarch64 进程在 macOS 和 Windows ARM64（宿主 4K 页）上的页粒度相同。**CPU**：guest 看到的 CPU 已可记录和检查（`abi/cpu_model.h` 的 `GuestCpuModel`、`guest_cpu_model_check`，见 05-engine.md"guest 的 CPU 模型"），跨机器恢复要求 guest 以具名基线启动（Linux worker 的 `ELFRUN_CPU`，Windows x64 影子 worker 的 `--cpu`；推荐 `x86-64-v3`、`armv8-crypto`；默认的 `host` 只能在同型号机器上恢复）。x86-64 的具名基线也是 guest 的指令集：基线没有的指令在翻译时变成 SIGILL，宿主缺而引擎能模拟的（POPCNT、LZCNT）走慢路径（05-engine.md"guest 的指令集"）。aarch64 同样执行指令集（`arch/aarch64/insn_isa.c`，禁止的指令得到 SIGILL，LSE 在没有它的宿主上模拟，05-engine.md"aarch64 的指令集"）。尚缺：worker 的 SIGILL 投递（Windows ARM64、macOS）只编译过，macOS 没有选基线的入口（只用 `host`），SVE 和 SVE2 不分开，ID 寄存器里模型不记录的字段为 0；AVX-512 的 F、CD、BW、DQ、VL 不分开（只按 psABI 级别区分）；宿主缺 AVX2 等向量扩展时不能降级，只能拒绝启动；Windows x64 静态改写 worker 只能用 `host`。信号帧已按模型（05-engine.md"信号帧随 CPU 模型"），恢复时按快照记下的模型重设（`kernel_signal_set_cpu`），两个 worker 相同；剩下见下一行 | 11-snapshot.md"尚缺" |
| 信号帧和 CPU 模型的剩余差异 | 信号帧的 fpstate、`AT_MINSIGSTKSZ` 和备用栈溢出已按 guest 的 CPU 模型（`abi/signal_layout.h`）。尚不一致的：(1) guest 自己执行的 `XSAVE`/`FXSAVE` 是原生指令，按宿主真实的 XCR0 和宿主的分量位置写，所以 CPUID 0xd.0 的 EBX、ECX 仍取宿主值与 2696 中较大者，不是模型的大小；(2) 分量位置不是 Intel 标准格式的宿主（如部分 AMD CPU）上，具名基线的帧和 CPUID 用标准位置，guest 原生 `XSAVE` 写宿主位置，两者不同；(3) `host` 基线的帧报宿主的 PKRU、XTILECFG 分量，但引擎不保存它们（帧里 `xstate_bv` 对应位为 0，`rt_sigreturn` 不恢复）；(4) 帧不含 AMX 的 XTILEDATA，`arch_prctl(ARCH_REQ_XCOMP_PERM)` 未实现，guest 用不了 AMX；(5) aarch64 的 `esr_context` 由 core 写，但还没有 worker 把同步故障投递给处理函数时带上 ESR（`KernelTask.fault_esr` 无人设置）；aarch64 模型有 SVE、SME 时没有布局（worker 拒绝启动，目前没有这样的模型） | (1)(2) 需要在 guest 的 XSAVE 类指令上陷入或改写；(3) 引擎的 XSAVE 掩码加上 PKRU，或从 `host` 帧去掉它；(5) 随 aarch64 worker 的故障投递 |
| 快照：guest 看得到的接口尚未全部冻结 | 11-snapshot.md"兼容"第 3 条要求 guest 看得到的接口冻结并带版本。快照的节和文件记录已带版本，寄存器记录有格式号，信号帧和 auxv 跟随记录的 CPU 模型和凭据；(1)–(3) 已部分做到：vDSO 带版本（`VDSO_VERSION`，数据页的 `version` 字，原来的保留字），PROCESS 末尾记下 x86-64 worker 维护的 vDSO 页的基址和版本（11-snapshot.md"vDSO 的时钟页"），恢复时只维护认识的版本。尚未做到的：(1) aarch64 宿主（macOS、Windows ARM64）不记录页的版本，把时钟写进快照带来的旧页，仍只靠 `core/task/vdso.c` 的静态断言保持布局不变；(2) 恢复的构建仍按自己的常量找存根（`OFFSET(code)`、每个存根 16 字节、最多 4 个、aarch64 的 sigreturn 是第 3 个；`guest_vdso_trap`、`guest_vdso_arm64_sigreturn`），记下的版本还没有用来选旧布局，所以存根的位置仍不能动；(3) 恢复的 worker 的 `image.vdso` 仍来自它自己的装入，不来自 PROCESS 记下的基址，按基址认出 vDSO 里系统调用的路径（`windows/worker.c` 的 `vdso_syscall`、macOS worker）在恢复的进程里认不出；(4) `/proc` 的格式没有版本，也没有黄金测试；(5) 恢复时路径文件和 cwd 以恢复的 worker 的身份重新打开，不以快照里进程的凭据 | 改动 (1)、(2) 前先给 vDSO 加版本（数据页用 `reserved` 字，代码页记在 PROCESS 里），恢复时按记录的版本处理；(3) 把 vDSO 基址加到 PROCESS 末尾；(4) 给 `/proc` 的文件加黄金输出测试 |
| x86-64 miss and fault paths serialise | A lookup that misses the table and cell takes the engine lock and a full XSAVEOPT/XRSTOR even when the block exists; `find_instruction` (a fault in translated code) scans every block, then translates again. With libpython's 155k blocks a SIGSEGV used as a null check costs about 100 us | Lock-free reads of the block hash (blocks are freed only once an epoch has passed, which code-space reuse already tracks); an index of blocks by bank offset (image blocks are already sorted by RIP, not by code offset); measured before and after, since both are on hot paths |
| x86-64 write watch failures are untested | A page whose protection the host cannot change makes its block transient (05-engine.md "Engine audit fixes"), but no test makes `mprotect` or `VirtualProtect` fail | A host hook for failure injection, or a guest that reaches `vm.max_map_count` |
| SMC in the running block | A store into the block that is running faults and drops it, but the thread finishes the old translation up to its exit; x86 sees the change at the next instruction | Rare (packers, hand-written patchers); end the block after a store to its own page when it is mutable |
| 间接分支的剩余开销 | 内联查表、8 字节压返回地址、每个跳转点的格子之后（05-engine.md，翻译器第 5 版），qsort 是宿主的 1.5 倍，函数指针调用约 2 倍，直接调用加返回约 2 倍。剩下的是每次 `ret` 和间接跳转十几条指令，以及经内存的 `jmp [rsp - 160]` | (1) 返回地址栈：针对多态的 `ret`（被很多地方调用的函数），`call` 时记下（guest 返回地址，影子返回点），`ret` 先比对栈顶；(2) 改写代码的内联缓存（命中时直接 `jmp rel32`）：要处理跨核改写代码的同步，收益只在单一目标的跳转点，先用真实负载（rootfs 里的 busybox、python）的 perf 数据确认值得再做 |
| ~~动态加载的库也做 AOT~~ | 做过，已随 AOT 退役消除（05-engine.md"AOT 退役"）：库和程序一样按需逐块翻译 | — |
| ~~vDSO 的 AOT~~ | 做过，已随 AOT 退役消除（05-engine.md"AOT 退役"） | — |
| vDSO 时钟在 guest 长时间不做系统调用时的漂移 | x86-64 的 vDSO 时钟（`core/task/vdso.h` 的时钟维护者）只在 guest 的系统调用入口刷新数据页。guest 长时间不做系统调用时，时钟沿用最后测出的计数器速率：单调、不倒退，但与宿主时钟的差随速率误差和宿主 NTP 的调整增长。速率在启动后几毫秒内只测过很短的一段，误差约 10 ppm（实测启动后安静 5 秒，落后宿主 40–60 µs）；测量段到秒级后低于 1 ppm。下一次系统调用即纠正（落后则向前跳，超前则最多以 0.1% 减速追平）。Linux 宿主时钟源不是 TSC、宿主 TSC 不是 invariant 时，页读模拟的计数器（每次读要陷入引擎，约 120 ns，仍比系统调用快）；RDTSC 为 forbid 时页不开 | 需要时由 worker 的一个线程定时刷新（Linux 的 vvar 由时钟中断刷新） |

## 文件系统和动态链接待办（根文件系统之后）

| 待办 | 现状 | 处理 |
| --- | --- | --- |
| ~~绝对符号链接经挂载表解析~~ | ~~`dir_fs` 把绝对目标解析在它自己之内，不经 guest 的挂载表；rootfs 里指向 `/proc/...` 的链接因此找不到~~ | 已消除：`core/fs.c` 的 `kernel_path_resolve` 逐个分量解析、自己跟随符号链接，绝对目标从挂载表的根重新开始（03-files.md"路径解析"）。代价是每个分量一次 `stat`，macOS 的代理文件系统上是每个分量一次 IPC；要减少可以给 `KernelFsOps` 加一个可选的批量查找（一次请求走完一段不含挂载点的路径，遇到链接时返回） |
| procfs 的 `describe` 带链接名 | 经 `/proc/self/...` 打开的目录，`describe` 给出的路径里还是 `self`，`..` 从它往上走时按字面解析 | 低优先级 |
| tmpfs：被杀死的进程不放引用 | Linux worker 正常退出时放掉打开的 tmpfs 文件持有的引用（`kernel_vfs_exit`），被信号杀死（`SIGKILL`、默认动作终止）的进程来不及：它打开的、已删除的文件的节点和内存对象一直留到实例结束（`core/fs/tmpfs.c`、`linux/worker.c`） | broker 记下每个成员持有的引用，成员死亡时代为释放 |
| tmpfs：FIFO 只在进程内 | tmpfs 里的 FIFO 节点是实例的，但连接两端的管道在每个进程里各一个（`TmpCached.fifo`）：不同进程分别打开读端和写端时互相等不到（`core/fs/tmpfs.c`） | 用实例的命名管道（Linux 的 FIFO、Windows 的命名管道）承载 |
| tmpfs：Windows 的对象容量固定 | Windows 的 section 容量在创建时固定（至少 1 MiB，按需要的两倍）；文件长过容量时字节搬到一个新的对象，搬之前的 `MAP_SHARED` 映射还是旧对象，此后看不到新的写入。提交的页在文件缩小时不退还（`host_memory_trim` 在 Windows 上是 `ENOTSUP`）；映射时把映射覆盖到的页一起提交，文件长度不变（`host/win32/host_memory.c`、`core/fs/tmpfs.c`） | 按需要的上限预留大容量的 `SEC_RESERVE` section；用 `VirtualFree(MEM_DECOMMIT)` 的视图退还 |
| ~~tmpfs：Windows `fork` 的描述符不共享偏移~~ | 普通文件已通过实例对象号共享偏移和状态标志（`core/fs/tmpfs.c`、`core/task/exec_record.c`） | `scope` 的 `ofd-offset-fork-tmpfs`、`ofd-flags-fork-tmpfs` |
| tmpfs：只映射着、已关闭并删除的文件不进快照 | 节点在最后一个打开文件关闭时释放，映射还在用对象，但快照找不到这个文件，拍摄失败（恢复时 "does not hold"）（`core/fs/tmpfs.c`、`core/snapshot/snapshot.c`） | 映射也持有节点的引用 |
| tmpfs：容量 | 一个实例所有 tmpfs 共 16384 个节点、16384 个名字（`KERNEL_TMPFS_NODES`、`KERNEL_TMPFS_ENTRIES`），超过时 `ENOSPC`；记录放在实例共享内存里（约 7 MiB，按需分页）（`core/fs/tmpfs.h`） | 按需扩展的记录区 |
| overlayfs：属主和权限 | 运行时没有 `chown`，复制上提的文件和目录属于 guest 的用户；之后对它们的检查按副本的属主，所以非 root 的 guest 可以在复制上提过的 root 目录里建文件。以写方式打开下层文件时按下层文件的权限检查 | 有 `chown` 之后复制属主 |
| overlayfs：复制上提 | 一次复制整个文件（大文件也是）；之前以只读打开的描述符继续读旧数据；非目录的 `st_ino` 在复制上提后改变；下层的硬链接复制上提后不再共享 | 按需：元数据先上提、数据延迟复制，见 overlayfs 的 `metacopy` |
| overlayfs：目录改名 | 下层有的目录改名是 `EXDEV`（没有 `redirect_dir`）；打开的 overlay 目录按路径记位置，目录被改名后它看到的是新路径上的东西 | 需要时实现 redirect 标记 |
| `/proc/self/fd/N` 的描述 | 宿主文件的路径经 worker 的回调（`describe_host_file`）取得 | `KernelFileOps` 加 `describe` 槽位，打开它的文件系统负责 |
| 打开时阻塞期间的当前目录 | `dir_fs` 的 `open` 阻塞时会释放进程锁，此时另一个线程 `chdir` 可能释放起点目录的描述符 | 起点节点带引用计数，或打开前复制描述符 |
| ~~多线程进程的 `execve`~~ | ~~Linux worker 返回 `ENOSYS`（`vfork` 的子进程除外）~~ | 已消除：新程序准备好之后，`kernel_signal_stop_others` 把其他线程标为 `exiting`、给它们挂上 SIGKILL（core 的等待因此结束）并 kick；它们一到内核（系统调用入口或出口、安全点）就结束而不回到 guest，worker 等它们走完（每 10 毫秒再 kick 一次剩下的）才替换镜像。两个线程同时 `execve` 时后者被前者结束。~~限制：从非主线程 `execve` 后，`gettid` 仍是该宿主线程的 tid，不等于 pid~~ Fixed: tids come from the process table, and `kernel_process_exec` makes the calling thread the first one, its tid the pid. The orchestration is core's, `kernel_exec_end_threads` (core/task/sys_process.h), which the Linux and Windows x64 workers both call. It is `kernel_signal_stop_others(task, KERNEL_STOP_END)`, the primitive a snapshot's freeze also uses (`KERNEL_STOP_PARK`, refactor/11-snapshot.md): it marks the others, lets go of the call's locks and sleeps on `KernelProcess.stop_waiter`, which `kernel_task_unlink` and `kernel_signal_park` wake, interrupting the ones left every 10 ms (`HostThread.interrupt`). The workers only end a marked thread where it reaches the kernel: the dispatcher's `GUEST_EXIT_THREAD`, or their engine's safe point. On Windows the thread list `KernelProcess.tasks` is under the SIGNAL class's locks (`files` in fine mode), `HostThread.interrupt` is `windows_thread_interrupt` (kick, events, kernel waits), and a thread's host identity is the tid it was registered with (`windows_thread_tid`), which stays when execve from another thread makes its task's tid the pid (smoke.c `execve-threads`, `execve-threads-from-thread`, which also check `gettid` and `tgkill` in the new program). An execve during a snapshot's freeze sleeps as any other: the two waits are chained (`KernelStopWait`), each woken as a thread leaves or parks, and the freezer sleeps on the locks the execve holds while it loads the new program; tests/core/test_thread_stop.c ends a parked thread that way and checks that neither waiter takes CPU time nor interrupts the execve's thread meanwhile. Not covered: the Windows ARM64 worker still returns `EBUSY` (it now has the thread list and kicks that snapshots use, but its execve does not call `kernel_exec_end_threads` yet); the Windows x64 static-profile worker has no kick, so a thread computing in guest code holds the execve up until it enters the kernel; a thread in a host call that no interrupt ends (a blocking read outside `windows_wait_interruptible`, or outside `linux_thread_host_call` on Linux) does the same |
| ~~`vfork` 子进程的 pid~~ | ~~子进程在父进程里运行到 `execve` 或退出，期间 `getpid` 仍是父进程的；`CLONE_PARENT_SETTID` 对 `vfork` 不写~~ | Fixed: `kernel_clone_task` gives the vfork child its own pid and tid in the process table while it runs on its parent's thread, writes the tid words, and `kernel_vfork_join` gives the parent its own back (Linux and Windows x64 workers) |
| ~~`vfork` in a process with other threads~~ | ~~While a vfork child ran on its parent's thread, it held the process's identity: the pid, the descriptor table, the dispositions, the working directory and umask, so the parent's other threads saw the child's (a `waitpid` of theirs failed with `ECHILD`)~~ | Fixed on the Linux and Windows x64 workers: the child is a `KernelProcess` of its own (core/task/vfork.c `kernel_vfork_start`, `KernelVforkChild`), with its own pid, dispositions, signal queue and, in the worker, a copy of the descriptor table and of the file system state (`kernel_files_inherit`), sharing the parent's memory and locks; the vforking thread moves to it until execve or `_exit` (`kernel_vfork_join`, or `kernel_vfork_become` in the host child of the execve) and the other threads keep the parent's. Signals for the child reach its thread (`HOST_SIGNAL_VFORK`), and while it runs the host catches every signal for the two. tests/linux/spawn.c `vfork-sibling` (a sibling thread checks its pid, children, descriptors and dispositions while the main thread vforks and execs) and the `threads` check, now with `vfork_execs` and `spawns`. Since then: a signal whose default action ends the vfork child before its execve ends the child alone: it stays pending until the thread delivers it, which marks the child killed (`kernel_vfork_kill`), and the Linux worker forks a host child that dies of it, the Windows worker ends it in the table (`kernel_vfork_exit`); the parent's wait gets the signal and its vfork returns (spawn.c `vfork-killed`). The signals pending on the vforking thread, and those sent to that thread of the parent while the child runs, stay the parent's (`kernel_vfork_thread_pending`): the child starts with nothing pending (spawn.c `vfork-pending`). Terminal signals for the foreground group reach a vfork child in it too, through its thread: the guest's pseudo-terminals through the table (`signal_group`, `HOST_SIGNAL_VFORK`) and the host's terminal through `kernel_ptable_foreground_vfork` (tty.c `foreground-vfork`, `terminal-vfork`). The Windows x64 worker has the same model: an execve starts a worker of the child's own, an exit or a fatal signal ends it in the table, and other processes reach it through a mailbox of its thread (windows/signals.c); tools/wine_smoke.sh runs spawn.c. Left: with nested vforks on one thread, a signal for a middle child goes to the innermost; the SIGCHLD of a child that a vfork child made before its execve goes to the process the vfork child runs in (its host process's own) |
| ~~Linux worker 未路由的调用~~ | ~~x86-64 的 `select`（23）、`truncate`（76）；epoll、eventfd 没有宿主实现~~ | 已消除：`select` 与 `pselect6` 共用 `core/linux.c` 的 `select_fds`，经宿主的 `poll`；`truncate`（两个架构）是 `GUEST_TRUNCATE`，`core/sys_file.c` 经挂载表打开再 `ftruncate`；epoll、eventfd、`poll` 经 `host/posix/host_events.c` 接 `core/epoll.c`，等待睡在宿主的 `poll` 上（宿主 fd 加本线程的唤醒管道，内核对象和信号写管道，`KernelHostPollOps.wait_native`）。未覆盖：fork 后父子进程不共享 eventfd、epoll 对象；timerfd 仍未接到 Linux worker |
| ~~文件锁~~ | ~~`flock`、`fcntl` 的 `F_SETLK*` 返回成功但不加锁，`F_GETLK` 总是 `F_UNLCK`~~ | 已消除：宿主文件经 `KernelFileOps.flock`、`.lock` 用宿主的 `flock`、`fcntl` 记录锁和 OFD 锁（跨 fork 有效，等待可被信号打断）；其他文件由 `core/file_lock.c` 在进程内按打开文件描述记账（`flock` 和 OFD 锁的冲突、`F_GETLK` 报告冲突、`F_SETLKW` 可中断地等待）。未覆盖：非宿主文件上进程自己的 POSIX 锁不记账（只与其他描述的 OFD 锁比较）；没有 `F_OFD_*` 的宿主（macOS）上 OFD 锁只在进程内有效；实例锁表的阻塞 POSIX 请求已检测循环等待（`EDEADLK`） |
| `fallocate` | `core/sys_file.c` 只检查参数，范围超出文件末尾时以 `ftruncate` 延长，不预留空间 | 宿主有 `fallocate`/`F_PREALLOCATE` 时转交 |
| ~~带 fs 前缀的 EVEX~~ | ~~翻译器拒绝~~ | 已做：fs 改写只把内存操作数的基址换成暂存寄存器（fs 基址 + 原基址），索引、比例和按原编码保留的位移都不动，所以 EVEX 的压缩 disp8 和 VSIB 都不用特殊处理；测试在 `tests/arch/x86_64/test_fs_rewrite.c`（check_build 的 X） |
| ~~VEX 指令的 fs 改写~~ | ~~用的是 `d->rex`，VEX/EVEX 的寄存器扩展位不在那里（此前就有）~~ | 已做：解码把 REX、VEX、XOP、EVEX 的 W/R/X/B 统一放进 `ext`，vvvv 放进 `vvvv`，fs 改写和远 RIP 相对改写都从这里取。同类问题一并修了：暂存寄存器避开 vvvv 指名的寄存器、优先 rsi/rdi/rbp 以避开隐式使用的 rax 到 rdx（`shl … cl`、`cmpxchg8b`）；XOP 按前缀解码（此前当作 `pop`）；EVEX `0F 7A/7B` 有 ModRM；REX 后接旧前缀时被忽略、REX 后接 VEX/XOP/EVEX 为 #UD；无内存操作数的 fs 前缀原样保留，作用于隐式内存操作数（moffs、串指令、`xlat`、`maskmov`、`monitor`、`clzero`）的 fs 前缀翻译为 ud2。仍未处理：`call/jmp fs:[…]`（`emit_indirect_rm` 丢掉段前缀）、APX 的 REX2。gs 前缀（和 fs 以外的其他段前缀）现在去掉：guest 的 GS 基址恒为 0（16-isolation.md） |

## Network (10-network.md)

Guest sockets are host sockets. Those on the guest's own addresses (loopback, the wildcard, eth0's `10.0.2.15`) are the instance's loopback network (`core/net/loopback.h`); the gateway `10.0.2.2` is the host's loopback; the instance's egress handler (`core/net/egress.h`) routes every other destination directly, through a SOCKS5 server, or refuses it. The guest's interfaces, names and files come from one network identity (`core/net/identity.h`). `/dev/net/tun` opens with `ENODEV` by design. What is not done yet:

| Gap | State | Handling |
| --- | --- | --- |
| macOS does not take an egress setting | the kqueue event layer (`macos/`) waits on host descriptors without `guest_socket_poll`/`guest_socket_wait_events`, so readiness would not follow a SOCKS5 handshake | wire it as `host/posix/host_events.c` does, then read the setting in the macOS launcher |
| Windows ARM64 worker has no egress | it has no `Instance` (`aarch64_worker.c`) | with its instance |
| SOCKS5 BIND, raw sockets, ICMP | `listen`/`accept` stay local; raw sockets are not supported | separate project |
| A proxied connection across a snapshot restore | a restore (Linux or Windows worker) turns every socket into a descriptor whose next use fails with `ECONNRESET` (11-snapshot.md); no connection, proxied or not, is carried over | with snapshots of sockets |
| SOCKS5 server given by name | `kernel_egress_parse` accepts only numeric addresses | resolve at launch, outside the guest |
| IPv6 SOCKS5 server for an `AF_INET` socket | the handshake runs on the guest's own host socket, which is IPv4: `EAFNOSUPPORT` | a separate host socket for the server, or an IPv6 one for every proxied socket |
| Options lost after a failed proxied `connect` | the next `connect` takes a new host socket (`renew_handle`) | replay the options the guest set |
| UDP association waits | the first proxied datagram of a nonblocking socket waits for the association with the locks dropped | an association state that `poll` reports |
| ~~DNS hook sees UDP only~~ | ~~a TCP query (`connect` to port 53) can only be routed, not answered~~ | Done: the stream answer path (`core/net/socket.c`): with a DNS hook, a TCP connection to port 53 outside is answered by the kernel, each framed message through the hook |
| ~~Configured handler has no DNS strategy~~ | ~~`KernelEgressConfig` leaves `dns_query` NULL~~ | Done: DNS rules (`ELFRUN_DNS`, `--dns`; `core/net/dns.h`) with fake-ip, remote, direct, static answers and blocks; fake-ip's names are the instance's (`core/net/dns_map.h`) and are in a snapshot |
| DNS rules are fixed for the instance's life | the rules are read once, from the worker's setting | replace them through the broker; the rules hold no state, so swapping the value is enough |
| No asynchronous DNS upstream | the hook must not block; `remote` and `direct` forward the query, and a TCP exchange waits with the locks dropped | a DoH/DoT strategy with an asynchronous completion of the queued answer |
| fake-ip table of 4096 names | the name used longest ago gives its address up; a guest that kept that address gets `EHOSTUNREACH` | a larger table, or one that grows |
| No launcher sets the egress audit callback | `KernelEgressConfig.audit` is a core interface | a log or broker sink in the launcher |
| Credentials in the worker's memory | in-process engines share the address space with the guest | an out-of-process relay, or isolated host memory |
| Windows AppContainer and a loopback SOCKS5 server | the container needs `--network` and blocks loopback | a server on another address; the engine-test build has no container |
| ~~Linux worker has no `AF_UNIX` sockets~~ | Fixed: `AF_UNIX` sockets are the instance's own, in its shared memory, named through the guest's mounts (14-unix-sockets.md; section "AF_UNIX" below) | |
| `connect` to `AF_UNSPEC` | a socket in the instance's loopback network (Linux and Windows x64 workers) dissolves a UDP peer as Linux does; elsewhere `read_address` rejects it with `EAFNOSUPPORT` | with the instance on macOS |
| macOS guest loopback is the host's | no `Instance`, so no loopback table; the identity's addresses (`10.0.2.15`) are not its sockets' | with the macOS instance |
| Windows `TIME_WAIT` holds a guest TCP port | the liveness probe (`host_name_free`) cannot bind past `TIME_WAIT` without `SO_REUSEADDR`, which Windows treats differently | probe with `SO_EXCLUSIVEADDRUSE`, or record closes |
| A socket that leaves the loopback network | a TCP socket bound to a guest address and then connected outside takes a new host socket: options set before are lost, its local port is the host's | replay the options |
| Published ports on Windows and macOS | only the Linux worker reads `ELFRUN_PUBLISH` | a launcher option |
| A connection whose client closed before `accept` | the listener admits a connection by looking its host peer up in the loopback table (`loopback_admit`); a connected TCP socket's name leaves the table as it closes (`loopback_release`), so a client that connects and closes before the listener's `accept` runs is taken for a host process: the connection is dropped and `accept` goes on waiting. LTP `accept02` hangs about one run in three | keep a closed connection's name until its listener has accepted it or closed |
| `/proc/net/tcp` lists listeners only | connections are not in the table | record connections in the table |
| `sethostname` and a per-instance identity | the identity is a build-time constant | an identity per instance, set by the launcher |
| IPv6 on eth0, and the gateway over IPv6 | eth0 has no IPv6 address; an outside IPv6 socket reports `::` as its address | give eth0 an IPv6 address |

### Socket options

What an internet socket's options read back, their defaults, ranges and errors are Linux's, on every host (`core/net/sockopt.c`, kept in the socket's `KernelSocketState` in `core/net/socket.c`, so processes that share the socket see the same; an accepted connection takes its listener's). `SO_RCVTIMEO`, `SO_SNDTIMEO`, `SO_LINGER`, `SO_RCVLOWAT`, `SO_SNDLOWAT`, the `SO_TIMESTAMP*` options, `SO_DOMAIN` and `SO_PROTOCOL` are `core/net/socket.c`'s own (10-network.md) and act in core's waits and close. The others are handed to the host socket in one place (`host_apply` in `core/net/socket.c`); where the host has no such option, or refuses the value, the value is kept and reads back but does not act:

| Option | Linux host | Windows | macOS |
| --- | --- | --- | --- |
| `SO_PRIORITY` | yes | kept only | kept only |
| `TCP_CORK` | yes | kept only | `TCP_NOPUSH` |
| `TCP_KEEPIDLE`, `TCP_KEEPINTVL`, `TCP_KEEPCNT` | yes | yes | `TCP_KEEPALIVE` for the idle time |
| `TCP_SYNCNT`, `TCP_LINGER2`, `TCP_QUICKACK` | yes | kept only | kept only |
| `TCP_USER_TIMEOUT` | yes | `TCP_MAXRT`, whole seconds; 0 leaves the host's as it was | `TCP_RXT_CONNDROPTIME`, the same |
| `IP_TOS`, `IP_TTL`, `IP_MULTICAST_*`, `IP_ADD_MEMBERSHIP`, `IP_DROP_MEMBERSHIP`, `IPV6_TCLASS` | yes | yes | yes |
| `TCP_INFO` | the host's | made up: the state (only `ESTABLISHED`, `SYN_SENT`, `LISTEN`, `CLOSE`), the host's segment size, Linux's initial window of 10; the rest 0 | the same as Windows |

Also: an interface of the guest's other than `lo` (`IP_MULTICAST_IF`, a membership's) is the host's default interface (`INADDR_ANY`), `lo` the host's loopback; a membership the host refuses fails with its error. Options set on a socket whose host socket is replaced (`renew_handle`, above) are not replayed; a TCP socket whose transport is replaced (`copy_tcp_transport_options` in `core/net/socket.c`) keeps only the host options that function copies (`SO_REUSEADDR`, `SO_KEEPALIVE`, `TCP_NODELAY`, `SO_REUSEPORT`, `TCP_NOPUSH`, `IPV6_V6ONLY` and the buffer sizes), not the others `host_apply` set, though they still read back.

## AF_UNIX (14-unix-sockets.md)

`AF_UNIX` sockets are kernel state in the instance's shared memory (`core/net/unix.c`,
`core/net/unix_socket.c`), woken across processes by `core/wake.c`, with host files in flight held
by the broker. The Linux worker and the Windows x64 worker (wine) run the same test
(`tests/linux/unix.c`). What is not done yet:

| Gap | State | Handling |
| --- | --- | --- |
| macOS keeps host sockets | No `KernelInstanceShared` on macOS: `AF_UNIX` is still `GuestSockets.local_path` with `macos/local_namespace.c` and `macos/unix_message.c` for `SCM_RIGHTS`. A transition: the two implementations differ in names (host paths), credentials and snapshots | With the macOS instance, `Instance.unix_sockets` and delete the host path |
| Windows host directories hold no socket node | `windows/dir_fs.c` has no `mknod`, so `bind` to a path on a host directory mount (`--mount`, the root) is `EPERM`; pathname sockets work on the process's tmpfs (`/tmp`), which no other process sees, so a pathname socket cannot be reached from another process on Windows. Abstract names work across processes. `wine_smoke.sh` runs the pathname checks in `/tmp` and the fork check with an abstract name | `mknod(S_IFSOCK)` in dir_fs as an `IO_REPARSE_TAG_AF_UNIX` reparse point (what Windows' own `AF_UNIX` makes), reported `S_IFSOCK` by `nt_stat`; check what wine supports |
| Windows ARM64 | No instance: `socketpair` uses a private area of the process (`kernel_unix_private`), `socket(AF_UNIX)` is `EAFNOSUPPORT` | With an instance on that worker |
| Snapshots | A snapshot refuses while the process holds an `AF_UNIX` socket (`snapshot-unix` in `tests/linux/run.sh`); nothing is lost silently | Save the area's records and chunks in use, endpoint references in the descriptor records, re-identify path bindings at restore, refuse while a host file is in flight (14-unix-sockets.md, section 10) |
| Latency | A socketpair ping-pong between two processes takes about 33 µs per round trip on the Linux worker against 3.6 µs natively (3.1 GB/s against 13.5 GB/s for 64 KiB writes): each wake-up crosses the relay thread of the receiving process | Let a blocked thread sleep on the shared point itself (a futex on the endpoint's word on Linux) when it is its process's only waiter, and keep the relay for poll and epoll |
| Files that cannot travel | `SCM_RIGHTS` of a process-scoped kernel object fails the whole `sendmsg` with `EOPNOTSUPP`: epoll with process-local watches, signalfd, inotify, `core/pipe.c` pipes, procfs and sysfs files, `/dev/fuse`, FUSE files and netlink sockets. Host files, host pipes, instance tmpfs regular files, memfd, eventfd, timerfd, instance tmpfs FIFO ends, epoll with instance-backed watches and `AF_UNIX` sockets travel. Windows x64 also passes TCP listeners, established TCP and UDP. The Linux worker still rejects internet sockets | Make those objects instance-scoped (or hold their state in the instance) one kind at a time |
| Unsupported options | `MSG_OOB` (`EOPNOTSUPP` on send, `EINVAL` on receive), `SO_PEEK_OFF`, `SO_PEERSEC`/`SCM_SECURITY`, `SO_PEERGROUPS`, `SIOCOUTQ`; `SO_LINGER`, `SO_RCVLOWAT` and the like are accepted and ignored | When a program needs them |
| `/dev/fuse` readiness | `poll`/`epoll` on `/dev/fuse` is not on `core/wake.h` yet (FUSE section below) | Give the channel a wake point |
| Capacities | `core/instance_limits.h`: 1024 endpoints (`ENFILE`), 8192 queued messages and 16 MiB of queued bytes (`ENOBUFS`), 4096 files in flight (`ENOBUFS`), 4096 (socket, process) holds (`ENFILE`; at fork the child's descriptors beyond close), 16 users with files in flight (`ETOOMANYREFS`), 1024 wake doorbells (beyond, a process is woken only by its own); the broker holds 4096 handles (`ENOBUFS`) | Raise them, or let the area grow, when a workload needs it |
| One lock for the area | Every operation takes the area's lock word, also while bytes are copied between a queue and the caller (at most the socket's buffer): sockets of unrelated processes contend | A lock per endpoint pair, with the name index and the collector under the area's |

## FUSE (12-fuse.md)

A FUSE daemon is an ordinary guest process: `/dev/fuse` (10:229), `mount(2)`/`umount2(2)` and the instance's mount namespace are core code (`core/fs/fuse/`, `core/channel.c`, `core/fs/mount_space.c`, `core/fs/sys_mount.c`) over `KernelInstanceShared`; the Linux worker and the Windows x64 worker (wine) run the same end-to-end test (`tests/linux/fuse.c`). What is not done yet:

| Gap | State | Handling |
| --- | --- | --- |
| ~~Passthrough (`FUSE_PASSTHROUGH`) does not bypass the daemon~~ | Fixed: a passthrough open fetches the backing file from the broker's hold into the client's process (`Instance.fetch_handle`, then `Instance.open_handle`) and does its reads, writes and mappings there (12-fuse.md, section 9; `tests/linux/fuse.c` on both workers counts no READ or WRITE). Not offered on macOS and Windows ARM64 (no broker hold) | |
| ~~`MAP_SHARED` of a FUSE passthrough open on Windows~~ | Fixed: windows/image.c `map_shared_file` finds the host file through `guest_resource_host_file`, as the Linux worker's `map` does. The `ENOMEM` was not the passthrough's: windows/memory.c asked for a view of whole pages, more than the section of a file that ends inside a page holds (`STATUS_INVALID_VIEW_SIZE`, reported as `ERROR_ACCESS_DENIED`), for every such file; the view now asks for the section's bytes (`section_size`). `tests/linux/fuse.c` maps the passthrough open shared on both workers, `mmap-shared-partial-page` in `tests/linux/smoke.c` a file of 100 bytes | |
| ~~The daemon's descriptor is the backing file~~ | Fixed with the broker's hold (13-broker.md, "Holding a handle"; 14-unix-sockets.md, section 9): BACKING_OPEN gives the broker a copy, BACKING_CLOSE or the connection's end releases it, and clients fetch from it; `tests/linux/fuse.c`'s daemon closes its descriptor right after BACKING_OPEN | |
| `poll`/`epoll` on `/dev/fuse` woken from another process | A blocking `read` sleeps on the channel's event word and wakes from any process; a `poll`/`epoll` sleeps on its process's `KernelThreadBlocker` and is woken only by a request from its own process (the channel's listener). The hook is `wake_receivers` in `core/channel.c`, which bumps the word and notifies every holder's host process | `core/wake.h`, the cross-process wake-up the AF_UNIX work added, is that step: give the channel a wake point that `wake_receivers` notifies and have the `/dev/fuse` description watch it (14-unix-sockets.md, section 7, "FUSE"); not done yet |
| macOS and Windows ARM64 | No `KernelInstanceShared`: `/dev/fuse` answers `ENODEV`, `mount(2)` `EPERM` | with an instance on those workers |
| Snapshots | `core/snapshot/snapshot.c` refuses while the instance has a runtime mount ("a fuse file system is mounted at …"); a `/dev/fuse` descriptor cannot be saved either. The channel records are pointer-free, and the payload pool (`KernelChannelPayloads`) is transient and kept last, never saved | drain, then save the channel records and the mount space (12-fuse.md, section 10) |
| Mount points of 64 bytes or more | `KernelMountRecord.prefix` is `KernelMount.prefix` (64 bytes): `mount(2)` answers `ENAMETOOLONG` | longer prefixes in both tables |
| No page cache, no `mmap` | Every read and write is a request (direct I/O), but for passthrough opens. `mmap` of a FUSE file answers `ENODEV` on the Linux worker, as for every file without a host descriptor (tmpfs too); a passthrough open maps its backing file | 12-fuse.md, section 6: `MAP_PRIVATE` and read-only `MAP_SHARED` as a copy made at mmap time, for every such file; then an instance-scoped page cache keyed by nodeid |
| FLUSH once per description and process | `KernelFileOps.close` sees the last close of a description in a process; Linux sends FLUSH on every `close` of a descriptor | a per-descriptor close hook |
| Every unmount is lazy | `umount2` without `MNT_DETACH` succeeds with open files (Linux: `EBUSY`); they stay usable until closed | count a mount's open files in the mount space |
| Cache coherence is coarse | Each process keeps its own entry and attribute caches; a change of names anywhere (unlink, rename, rmdir, an invalidation) drops every process's entry cache, a change of attributes expires every process's attributes | per-node generations, or an instance-scoped cache |
| Capacities | `core/instance_limits.h`: 16 connections (`ENFILE`), 64 messages in flight (callers wait), 16 holders per connection and 8 processes per open file (`ENFILE`), 256 open files (`ENFILE`), 16 backing files (`ENOMEM`), 8 runtime mounts (`ENOSPC`) | raise them when a workload needs it |
| libfuse, go-fuse in the tests | The end-to-end daemon speaks the raw protocol; no libfuse program runs in the tests | add Alpine's `fuse3` examples to a test rootfs |

## Isolation (16-isolation.md)

The x86-64 engines' first step of in-process isolation is built (only translated code runs, the
system instructions as on Linux, W^X code banks, the Linux worker's seccomp filter). What is left:

| Gap | State | Handling |
| --- | --- | --- |
| Guest memory confinement | Translated code reads and writes guest addresses in the worker's own address space: a guest that finds the engine's data (the cells and table hold host pointers) can write a dispatch stack or a cell and take the worker's control flow, and then make any x86-64 system call | protection keys on Linux (16-isolation.md, section 6: worker mappings on a key translated code may not use, `WRPKRU` in the trampolines, cells and the state's host pointers moved behind it); software bounds on guest operands elsewhere, at a hot-path cost |
| Cells written by translated code | A guest that can write a cell redirects an indirect branch to any address with a matching key word | with the confinement above |
| seccomp is not an allow-list | Every x86-64 system call is allowed | an allow-list only if it stays maintainable (every host library and core/ path) |
| Deviations from Linux | `SYSENTER` is #GP everywhere (#UD on AMD); a far branch to `0x23` is #GP (no compatibility mode); the virtual PKRU is not enforced; guest `XSAVE`/`XSAVEOPT`/`XSAVEC` store the host's PKRU; the emulated `XRSTOR` does not load MPX or AMX state; an `XRSTOR` area that passes the checks but that the CPU still refuses ends the process | as needed |
| Informational instructions | `SGDT`, `SIDT`, `SLDT`, `STR`, `SMSW`, `LAR`, `LSL`, `VERR`, `VERW`, `RDPID`, `RDSSPQ` run as they are | emulate if a host answer ever matters |
| aarch64 | Mirror: RWX banks (`windows/aarch64_worker.c`, macOS `MAP_JIT`); system instructions to check against the same rule (`arch/aarch64/shadow_emit.c`); no seccomp | the aarch64 engine's owner (16-isolation.md, "Mirror") |

## Credentials (15-credentials.md)

Per-thread credentials live in the process table (record v3); core/ makes every permission decision (`core/task/cred.c`, `core/sys_file.c`); host files keep their guest owner in `user.vmia.owner` (Linux, macOS) or the `VMIA.OWNER` EA (Windows). What is not done yet:

| Gap | State | Handling |
| --- | --- | --- |
| `nosuid` does not reach `execve` | `kernel_cred_on_exec` passes `nosuid` 0: with `--allow-setuid`, a set-ID file on a `nosuid` mount (a user's `mount`) counts | pass the mount's `KERNEL_MOUNT_NOSUID` from `exec_credentials` |
| The standard user's files have no record | A file of the `--user` identity without special bits stores nothing, so it changes owner with the next instance's `--user` | by design (15-credentials.md, section 4); a shared directory used under different `--user`s sees it |
| `fchown`/`fchmod` through an overlay's lower-layer descriptor | A read-only open of a lower file returns the lower file system's descriptor: the change reaches the lower layer (or fails on an image) where Linux copies up | wrap lower descriptors, or copy up on `fchown`/`fchmod` |
| Start directory and root not search-checked | Only the directories a path passes through are; `chdir` checks its target | check the cwd and root when a relative or absolute walk starts |
| Tar owners through the macOS CLI | `vmia import`/`vmia pull` extract with the host's tar as the host user: owners are lost (the standard user's). `windows/build.py pack_rootfs_tar` keeps them in `ELFROOT3` | write `user.vmia.owner` after extraction, or pack from the tar |
| Windows EAs untested | `nt_owner_read`/`nt_set_owner` are linked, not run: Wine has neither `NtQueryEaFile` nor `NtSetEaFile`, so the wine smoke covers only the fallback (standard user, `EPERM` for another owner) | run tests/linux/cred.c's host-directory cases on Windows |
| Credentials without a table | Windows ARM64 and macOS keep credentials in the task: `kill` permission against other processes uses host pids there | with an instance on those workers |

## Object scope (21-object-scope.md)

Objects whose state Linux shares between processes but a worker keeps per process. Each is confirmed by a check of `tests/linux/scope.c`, listed as a known failure (`tests/linux/scope_expected_failures.txt`, `tests/windows/scope_expected_failures.txt`); 21-object-scope.md, section 3, ranks them and section 5 gives the fix.

| Problem | Where | Fix |
| --- | --- | --- |
| ~~Shared futexes do not cross processes on Windows~~ (G1) | Fixed on Windows x64: a futex without `FUTEX_PRIVATE_FLAG` on a shared mapping is keyed by the mapping's object and offset (`core/object.h`, `kernel_futex_key`) and waits in the instance's shared table, woken through the process doorbells (`core/futex.h`; probes `futex-shared-*`, `pthread-*-pshared`, `sem-pshared*`, `futex-requeue-pshared`, `robust-mutex-pshared-exit`; unit test `tests/core/test_shared_futex.c`). Still missing on macOS, which has no instance shared memory (G11): its futexes stay in each process's table (`host/darwin/guest_futex.c`), so process-shared waiters sleep to their timeout there. A requeue between a private and a shared key wakes the waiters it would have moved; more than `KERNEL_SHARED_FUTEX_WAITERS` (1024) waiters at once wait in 1 ms rounds | macOS: an instance (G11), then the same `kernel_futex_share` and `GuestMemory.objects` as Windows |
| Process objects after fork (G2) | Windows x64 inherits TCP listeners, established TCP, and UDP sockets, including their SOCKS associations and synthetic DNS queues. Shared epoll reports readiness after the waiter closes its target FD | Windows x64 also passes these socket descriptions over AF_UNIX SCM_RIGHTS |
| tmpfs open file descriptions and FIFOs (G3) | Linux x86-64 and Windows x64 share regular descriptions and FIFO buffers across processes. macOS ARM64 shares regular descriptions on /dev/shm and passes them through AF_UNIX socketpairs | Attach macOS FIFO buffers to the shared instance |
| Locks core keeps (G4) | tmpfs locks share the instance table on Linux x86-64 and Windows x64, as do Windows x64 disk locks. macOS OFD locks are still process-local | Give macOS a shared instance (G11) |
| No SysV IPC or POSIX message queues on the Linux and Windows workers (G7) | `ENOSYS` | `core/ipc/sysvipc.c` in the instance |
| Other processes' attributes and per-process limits (G9) | `prlimit` of another pid `EPERM`, `setpriority` and `setitimer` `ENOSYS`, `setrlimit` keeps only `RLIMIT_CORE`, no pidfd, `/proc/PID/fd` of another process `EACCES` | rlimits and priorities in the process table |
| inotify never fires (G10) | `core/sys_misc.c` `inotify_init_guest` | A watch table by object identity beside the dcache journal |

## Process locks (23-roadmap.md 1.2)

The Linux x86-64, Windows x64 and macOS x86-64 workers run `KERNEL_LOCKS_FINE` (macOS x86-64 only compiled, not run on a Mac): path and descriptor-reading calls (`KSYS_LOCK_PATH`: open, stat, getdents, readlink, getcwd, close, the descriptor commands of fcntl) hold the process's `files` only for reading and run beside each other; the descriptor table has its own spin lock (`GuestFdTable.lock`), the signal dispositions their own mutex (`KernelLocks.signals`). `files` stands in for the read side of `mm` (what changes the address space holds both), so each of these calls takes one lock. What is left:

| Problem | Where | Fix |
| --- | --- | --- |
| Mount table and cwd are behind a read-write lock, not immutable versions | `KernelLocks.files` read side (`core/event/kernel_lock.h`): readers take a writer-preferring rwlock (on Linux a futex word, one atomic operation each way); mount, chdir, umask, the descriptor-replacing calls (dup2, execve) and everything that changes the address space take it for writing. A deviation from the roadmap's "publish a new version, readers lock nothing" | Mount views and cwd as reference-counted immutable objects swapped by one atomic store |
| mmap, munmap and mprotect stop the file calls | Since `files` stands in for `mm` read, MM_WRITE holds `files` for writing: a thread changing its mappings waits for path calls under way and holds back new ones, as it held back every call under the old single lock | Path calls that copy guest memory without `mm` (fault-tolerant copies, as Linux's `copy_from_user`), then MM_WRITE without `files` |
| File systems that are not `KernelFsOps.concurrent` run alone | overlay, indexfs, imagefs, FUSE: a `KSYS_LOCK_PATH` call that reaches one (or any call while one is mounted, detached ones included, `kernel_files_concurrent`) is restarted as `KSYS_LOCK_FD` (`KERNEL_RESTART_EXCLUSIVE`). io.walk-overlay and io.walk-image threads therefore do not scale | Make their own caches safe under the read side, then set the flag |
| Closing an open file that is not `KernelFileOps.concurrent`, and the other fcntl commands, hold the table alone | `guest_fd_close_concurrent` refuses (sockets, pipes, epoll, eventfd: their release paths touch other process state); fcntl other than `F_DUPFD*`, `F_GETFD`, `F_SETFD`, `F_GETFL` restarts as FD | Audit each object's release path |
| The mount namespace changed since the process last took it in | `kernel_files_sync` does nothing under the read side; such a call restarts as FD, which syncs | — (rare) |
| dcache hot entries still meet on a stripe | `core/fs/dcache.c`: lookups take one of 64 bucket spin locks; structural changes take the global lock, then the stripe. Threads that resolve the same directory (`/`, the walk's root) spin on one stripe; no RCU walk (18-path-resolution.md 10) | Seqcount lookups without the stripe lock |
| read, write and the rest of the descriptor calls are still FD | `core/syscall_table.c`: read, write, lseek, ioctl, dup2, ftruncate hold `files` for writing, so threads doing I/O on different descriptors still run one at a time | Per-description position locks (as getdents has) and the same restart for non-concurrent files |
| macOS ARM64 and Windows ARM64 | `KERNEL_LOCKS_HOST`: the host's own process lock around every call | Adopt `KernelLocks` there |
| macOS x86-64 file systems are not concurrent | The proxy file system and the rootfs on macOS do not set `KernelFsOps.concurrent`, so every path call there restarts as FD and runs alone, as before the split | Set the flag once their caches are checked under the read side |

## 应用矩阵（tests/apps）

`tests/apps/apps.py` 在 Alpine 3.21 x86-64 的 rootfs 里运行真实应用（Go、Java、sqlite、redis、nginx、pip、apk、gcc、postgres、node），原生一遍、vmia 一遍，比较结果（`tests/apps/README.md`；`check_build.sh --only T`）。以下是它找到的问题。

### 已修

每一项都有 `tests/linux` 里的用例（括号里是 smoke 或 cred 的检查名）。

| 应用 | 现象 | 根因 | 修在 |
| --- | --- | --- | --- |
| Java | `java -version` 让 worker 死于宿主 SIGBUS | HotSpot 用 POPF 置 RFLAGS.AC 来检测 486，引擎自己的非对齐访问随即触发 #AC（`code-alignment-flag`） | `host/linux/shadow_x86_64.c` 的 `on_fault`：AC 置位时的 `BUS_ADRALN` 清掉 AC 后返回 |
| Java | "Too small maximum heap" | musl 的 `sysconf(_SC_PHYS_PAGES)` 调 `sysinfo`，x86-64 没有路由（`sysinfo`） | 路由 `sysinfo`，以及 `sched_*`、`getcpu`、`getpriority`/`setpriority`（`sched`） |
| Java | JVM 退出时 SIGSEGV | musl 的 `__unmapself` 先 munmap 自己的栈再 `exit`；两者之间落下的安全点（信号或 kick）让引擎的恢复路径写已解除映射的栈（`thread-detached-exit`） | `worker/linux_x86_64.c` 的 `unmap_exits_thread`：munmap 当前栈且后面紧跟 `exit` 时，按线程退出处理（`worker/win32_x86_64.c` 已如此） |
| Go | `net/http` 测试挂住（`TestInterruptWithPanic/h2`） | 边沿触发的宿主 TCP socket 在两次等待之间被读到 `EAGAIN` 后又变可读，边沿丢失（`epoll-edge-tcp`） | `core/epoll.c`：描述上记"读到 EAGAIN"的计数（`guest_file_note_drained`），订阅后再查一次 |
| Go | `os/exec` 的 `TestConcurrentExec` 挂住 | 其他线程正在进行的 vfork 子进程的 fd 表被宿主 fork 复制进新进程，其中 `O_CLOEXEC` 的管道端不会关闭（`vfork-exec-cloexec`） | `worker/linux_x86_64.c` 的 `running_vforks`：新进程关闭别的线程的 vfork 子进程的表 |
| Go | `os/exec` 的并行测试（`TestContextCancel`、`TestCatStdin`）挂住 | 睡在 `epoll_wait`/`poll` 里的线程持有被监视描述的引用；此时宿主 fork（execve、fork）把引用复制进子进程，子进程里没有线程归还它们，管道写端永不关闭，读端读不到 EOF（`epoll-sleep-fork`） | `core/epoll.c` 的 `kernel_epoll_forked`：睡眠期间的引用登记在表上，新进程归还它们 |
| Go | `net/http` 的 `TestTransportProxy` 挂住（经 CONNECT 隧道的 HTTPS） | Go 的 `io.Copy` 在两个 TCP 连接之间先试 `splice`，只把 `EINVAL` 当作"不支持"，`ENOSYS` 当作复制失败，隧道断开（`splice-answer`） | `splice`、`tee` 回答 `EINVAL` |
| nginx | worker 起不来，`ioctl(FIOASYNC)` 得 `ENOTTY` | `FIOASYNC` 没有实现（`async-fioasync`） | `core/sys_file.c`：与 `F_SETFL O_ASYNC` 相同 |
| nginx | 监听 socket 的 `epoll_ctl` 得 `EINVAL` | `EPOLLEXCLUSIVE`、`EPOLLWAKEUP`、`EPOLLPRI` 等标志被拒绝（`epoll-flags`） | `core/epoll.c` 按 Linux 的规则接受它们 |
| postgres | 非 root 用户 `mkdir -p /tmp/...` 得 `EACCES` | 权限检查先于存在检查，已存在的目录也报 `EACCES`（cred `child_eacces`） | `core/sys_file.c` 的 `check_create`：已存在时报 `EEXIST` |
| pip | 证书文件被截断，"PEM lib" | 普通文件的单次 read/write 最多 64 KiB，importlib 只调用一次 `os.write`（`file-large-transfer`） | `core/sys_file.c` 的 `kernel_files_transfer`：普通文件循环到传完 |
| Go、Java | 多 CPU 上时有时无：go.build 的 `compile` 进程 `signal: segmentation fault`（或 `illegal instruction`），约五次三次；java.stress 的 HotSpot `SIGSEGV`（`SEGV_ACCERR`，C1 编译线程或 Java 线程），约三次一到两次。`taskset -c 0` 时 go.build 不再失败 | x86-64 引擎改写或保护别的线程正在用的东西时的两个竞争（`shadow-jit-relink`、`shadow-jit-neighbour`，修之前在本机 1.5 秒内必失败；check X 的 `test_branches`）。(1) 直接跳转的链接：引擎把不可变块出口的 `jmp rel32` 指向目标块（`link_block`），失效时再改回，别的线程可能正在执行它。rel32 不对齐，可能跨两条缓存行，另一个 CPU 取指时取到半旧半新的 rel32，跳进代码银行的任意处：`SIGILL`，或宿主 PC 就是故障地址的 `SEGV_ACCERR`，不在任何 guest 指令上，进程被杀（故障日志 `ELFRUN_SHADOW_FAULTS` 记下的 go.build 的三次失败都是这样）。Go 的 `compile` 四个线程同时跑同一批刚翻译的代码，链接最多。(2) 写监视：`translate` 把块可能伸进的下一页也临时写保护，块用不到就解除，但没有把页记作"已释放"；其间写这页而故障的线程，拿到引擎锁时看到页既没被监视也没被释放，`SEGV_ACCERR` 交给了 guest。HotSpot 的编译线程正是在运行着的代码旁边写新代码 | `arch/x86_64/shadow_emit.c` 的 `emit_exit_jmp`：可链接的出口前填 NOP，rel32 落在 4 字节边界上；`engine/shadow/x86_64.c` 的 `set_rel32` 用一次对齐的 4 字节存储改写（`rel32_to` 不链接没对齐的）；`release_page_locked`：引擎自己解除的监视（写故障、多监视的下一页）都记作已释放，那时故障的写重试。都在共用的引擎和翻译器里，Windows x64 worker 同样得到（wine 下两个用例修前也失败）。aarch64 引擎两者都没有：链接是 B 换成 B，一条对齐的指令，架构允许并发改写；监视按页，解除后记录还在（`Watch.protected`），故障的写按 guest 权限重试 |
| 通用 | `getrusage` 得 `ENOSYS`；`chdir(".")` 失败 | 没有路由；"." 的解析（`getrusage`、`chdir-dot`） | Linux 和 Windows worker 的 `getrusage`；`core/fs.c` |

### 未修的缺口（按需要它的应用数排列）

| 缺口 | 需要的应用 | 现象 | 处理 |
| --- | --- | --- | --- |
| `sendfile` | nginx（默认配置 `sendfile on`）；任何用 sendfile 发文件的服务器 | nginx 的响应体为空，日志 `sendfile() failed (38: Function not implemented)`；`sendfile off` 时 nginx 全部通过（含 reload） | 在 core 里以 pread + write 实现（in_fd 限普通文件，按写出的字节推进偏移）；单独立项 |
| SysV IPC（`shm*`、`sem*`、`msg*`）和 itimer | postgres（`initdb` 的 `shmget`） | `could not create shared memory segment: Function not implemented` | 目前只有 macOS worker 有（`GUEST_SYSV_IPC`、`GUEST_ITIMER`）；挪进 core 后 Linux、Windows 共用；单独立项 |
| `io_setup` 一族（Linux AIO） | nginx（只记日志） | `io_setup() failed (38)`，nginx 照常工作 | 不需要 |
| tmpfs 挂载 | Go 的 `os/exec` 测试 `TestFindExecutableVsNoexec`（矩阵里跳过） | `mount("tmpfs")` 失败 | 随挂载的工作 |
| 真正的 `splice`/`tee`/`vmsplice` | 无（调用方在 `EINVAL` 后自己复制） | — | 需要时再做 |
| 阻塞读写在睡眠时持有的描述引用 | 尚未遇到 | 与 `epoll-sleep-fork` 同类：`host/posix/host_file.c` 阻塞的 read/write 睡眠时持有描述，宿主 fork 后子进程里不会归还 | 若出现，用同样的登记表 |
| AF_UNIX socketpair 的边沿触发 `EPOLLOUT` | 无 | 偶有多余的 `EPOLLOUT` | 小问题 |

`membarrier` 故意返回 `ENOSYS`（没有应用因此失败）。其余 x86-64 路由缺口见上文"syscall 表的缺口"。

### Windows x64 worker（wine 下，`apps.py --wine-worker`）

go、sqlite、redis 在 wine 下另跑一遍（rootfs 打成 pack，改动写进 `--rootfs-upper` 的宿主目录）。已修：

| 应用 | 现象 | 根因 | 修在 |
| --- | --- | --- | --- |
| sqlite.wal | 读者的 shell 循环（busybox sh）在第一、二个命令后永远睡着 | 子进程结束时先给父进程发 SIGCHLD，再变得可等（`KERNEL_PID_NOTICE_PENDING`）；两者之间的 `WNOHANG` 等待回答 0，ash 在 SIGCHLD 处理里这样收割后进 `sigsuspend`，等一个已经来过的信号。Windows 的信箱线程立刻转交信号，窗口几乎每次都碰上（`sigchld-wnohang`） | `core/process_table.c` 的 `kernel_ptable_wait`：`WNOHANG` 遇到通知在途的僵尸时让出再看，直到它可等 |
| sqlite.tx | `CREATE INDEX` 得 "unable to open database file" | sqlite 的临时文件在 `/var/tmp`（01777）；overlay 上拷目录时 chmod 01777，没有扩展属性的 Windows 目录（wine）保存不了粘滞位，`EPERM`，目录已建好但这次创建失败（`overlay-sticky-copy-up`；wine_smoke 的 overlay 检查用 `--rootfs-upper` 再跑一遍） | `core/fs/overlayfs.c` 的 `copy_attributes`：特殊位被拒时只设权限位 |
| python（输出重定向到文件时） | "init_sys_streams: can't initialize sys standard streams"，`EBADF` | wine 把重定向到宿主文件的标准流给成句柄，查卷信息失败（`ERROR_INVALID_HANDLE`），`nt_stat` 因而失败，guest 对标准输出的 `fstat` 得 `EBADF`（`smoke stdio`） | `host/win32/nt.c` 的 `query_stat`：查不到卷时序列号为 0 |

Windows x64 的异步抢占由翻译块入口轮询，信号在调度栈交付。`app.go-preempt-x86-64` 在 CrossOver 上验证 Go 的异步抢占和 GC 回溯。同一 ELF 在旧 worker 复现协程栈回溯失败。固定地址 ELF 仍需要宿主地址可用，Go 回归使用静态 PIE。

未修：

| 缺口 | 需要的应用 | 现象 | 处理 |
| --- | --- | --- | --- |
| Go 高并发 HTTP 回环 | go.stress | CrossOver 上并行回归期间出现过等待响应头超过 30 秒。单独运行同一段 HTTP 负载时，32 个并发客户端完成 1,600 次请求。最终构建独占运行完整负载，默认异步抢占、`GOMAXPROCS=2`，退出 0 且摘要正确 | 区分并行时的负载压力和网络等待 |
| Go 的异步抢占（SIGURG）后运行时状态损坏 | go.stress、go.build、go.test-sync、go.test-nethttp（go.test-time 时过时不过） | `SIGSEGV ... runtime.(*unwinder).next`（`addr=0x118`，在 GC 的 `scanstack` 里）、`fatal error: G waiting list is corrupted`、`fatal error: fault`，时有时无；`GODEBUG=asyncpreemptoff=1` 时 go.stress 三次全过，默认三次失败两次；绑到一个 CPU（`taskset -c 0 wine ...`）不改善，四次全失败。与上文已修的多 CPU 竞争（直接跳转的链接、写监视）不是一回事：链接的撕裂要两个 CPU 同时取指和改写，Go 没有可写的代码也就没有写监视；修了那两个之后的 Windows worker 仍待复查 | Go 把信号上下文里的 PC 压到 goroutine 栈上、改 PC 为 `asyncPreempt`；kick（`worker/win32_x86_64.c` 的 `kick_thread`：SuspendThread、`x86_shadow_steer` 到安全点）之后交给处理函数的上下文，Go 由它恢复或回溯时走进了不该走的帧。需要在 Windows worker 上对照 Linux worker 的安全点取上下文的方式查：处理函数看到的 RIP/RSP 是否就是被打断的那条 guest 指令的。单独立项。main 上的最终构建独占运行 go.stress（默认异步抢占）退出 0，见上一行；两边合并后没有在 wine 下复跑 |
| ~~Windows `fork` 的描述符不共享 tmpfs 偏移~~ | sqlite.wal（`reads.N` 在 `/tmp`） | 子进程的写从偏移 0 开始，互相覆盖：读者的输出只剩 80 行（Linux 2000 行）；RESULT 不受影响，矩阵判为通过 | 已修（实例对象号，见上文"tmpfs：Windows `fork` 的描述符不共享偏移"）；应用矩阵没有在 wine 下复跑 |
| Windows `fork` 不继承 socket | go.test-osexec 的 `TestExtraFilesRace`（`ExtraFiles` 传监听 socket） | 子进程的 fd 3 是 `EBADF` | 见上文"Windows `fork` 的限制" |
| ~~`SO_DOMAIN`、`SO_ACCEPTCONN`~~ | ~~尚未遇到（两个 worker 都是 `ENOPROTOOPT`）~~ | — | 已消除：internet socket 由 `core/net/socket.c` 回答（`SO_ACCEPTCONN` 交给主机），`AF_UNIX` 由 `core/net/unix_socket.c` |
