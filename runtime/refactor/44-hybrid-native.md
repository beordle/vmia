# Linux 页级原生 / Shadow 动态混合加速（`--debug shadow-hybrid`）

目标：在不依赖 Linux 5.11+ `PR_SET_SYSCALL_USER_DISPATCH`（SUD）、不修改客体一字节代码（100% 透明）、且严格保持跨机型命名 CPU 基线与 `SNAPSHOT_SESSION` 跨端热迁移兼容性的前提下，让合规的客体代码页直接在硬件 CPU 上原生执行（~1.0× 原生），其余页无缝回落到 Shadow 引擎。

## 1. 核心机制

1. **3 条 `seccomp-bpf` 指令 + 宿主域高危系统调用封杀表（全版本 Linux 3.5+ 非特权通吃）**
   - 原生域是 `< MM_ARENA_END`（`0x5000_0000_0000`）的客体页，而静态链接 musl 的 worker 自身与 Shadow Bank 严格在 `>= MM_ARENA_END`。客体内存**并不**都在其下：内核替客体选址的都在竞技场里，但客体自带地址的映射（`MAP_FIXED`、窗口里宿主共享部分的提示地址，`core/mm/mm.h`）可以在竞技场之上——Wine 把 Windows 程序的映像放在 `0x7ff7xxxxxxxx`。因此：
     - 原生升级只给竞技场内的页：`hybrid_check_page_locked`（`engine/shadow/x86_64.c`；`translate_locked` 与 `x86_shadow_hybrid_enter` 的升级都经过它）对 `page >= hybrid_arena_end` 一律返回 0，那里的代码始终走 Shadow 翻译，`seccomp` 按地址划的陷入范围与 `x86_shadow_steer` 的判断对原生页仍然成立。
     - 但原生页仍可**跳进**竞技场之上的客体代码（例如竞技场里的 JIT 页调用 `.exe` 映像里的代码；Bambu 那次具体是哪段代码跳过去的没有查）。这次取指失败（`SIGSEGV`，`#PF`，error 含取指位 `0x10`，`RIP` 即目标）发生时 `FS` 还是客体的，而 `RIP >= MM_ARENA_END`。信号汇编壳原先只按 `RIP` 判断，把它当作宿主代码直接尾跳 C 处理函数、不切回 `host_fs`；C 处理函数经客体 `FS` 读 `__thread` 的 `current`，得到 NULL（或垃圾），把这次故障当作 worker 自身的而结束进程（`pc == address`，error `0x15`，`guest_thread=0`：Wine 12 + Bambu Connect 即如此），只修升级一处则会卡死。现在壳对 `RIP >= MM_ARENA_END`、窗口外的信号多看一步：若是取指的 `#PF`（`SIGSEGV`、`REG_TRAPNO == 14`、`REG_ERR & 0x10`），就问这是哪个线程：只在本进程确有原生执行时（`linux_hybrid_native_live`：有空间开了 `protect_exec`，即 hybrid 开着且没有客体窗口，此时客体线程的 GS 才是线程块；同一进程的空间窗口种类相同），用 `arch_prctl(ARCH_GET_GS)` 取 GS、`gettid` 取本线程的宿主 tid，GS 非 0 且线程块的 `tid`（偏移 16，`LinuxGuestThread.tid`，宿主 tid）等于它，才走客体线程的路径。只看 GS 非 0 不够：x86-64 的 `clone` 把父线程的 GS 复制给子线程，musl 的 `pthread_create` 只设 FS，所以 worker 从客体线程起的辅助线程（broker 的 FIFO 打开线程、`snapshot_lazy` 的 uffd 线程、新客体线程在 `ARCH_SET_GS` 之前那一段）都带着父线程的线程块；它们的 tid 不同，这样认出来，它们自己的故障仍是 worker 的、带诊断地结束。两次系统调用只在这种原本致命或少见的故障上发生。
       壳切回 `host_fs` 时：信号打断的是窗口外的原生代码，`in_native_fs` 置 2（`X86_NATIVE_FS_SIGNAL`，`arch/x86_64/shadow_abi.h`），打断的是窗口（worker 自己进出原生域的路）则同从前置 0，窗口里的故障仍是 worker 的。返回时 `RIP` 在竞技场之下或窗口内则回原生域（置 1）；在竞技场之上时，只有进入时是 2、且处理函数原样留下 `RIP`（重试这条取指：建页、lazy 快照换入、写监视）才回原生域，否则置 0。C 处理函数的 NX 入口与 `x86_shadow_catch_fault` 认 `pc < hybrid_arena_end` **或** `in_native_fs == 2` 为原生线程，于是跳进竞技场之上的代码回到 Shadow 继续，跳进那里不可执行的内存则是客体自己的 `SIGSEGV`（`si_addr` 为目标）：客体映射了那里是 `SEGV_ACCERR`；客体没映射、宿主有（worker 自己的内存，或客体窗口的预留）则是 `SEGV_MAPERR`，与原生内核一致（`x86_64_shadow_safe_point` 对每个 `SEGV_ACCERR` 按客体的映射改正，不再只在窗口里）。
     - 检查：L 的 `hybrid_high-native`、`shadow-hybrid_high`、`shadow-hybrid_high-hybrid`（`tests/linux/hybrid_high.c`，原生为准）：竞技场之上的 RWX 页调用下一页（未修时 worker `SIGSEGV`）；竞技场里的 RWX 页调用竞技场之上的代码（只修升级时卡死）；竞技场里的 RWX 页调用竞技场之上不可执行的页（客体 `SIGSEGV`）。`-hybrid` 一项还带 `--debug shadow-stats`，断言竞技场里那页确实升级成了原生页（`native_pages` 非 0）；在审计未通过、hybrid 不开启的宿主 CPU 上它说明跳过了原生路径，只验证纯 Shadow。没有用例覆盖的：竞技场之上的取指故障被重试（lazy 快照换入、写监视），以及辅助线程继承 GS 后的故障，这两条是读代码定的。
   - 开启 `--debug shadow-hybrid` 时，在 `host/linux/syscall_filter.c` 中先用 3 条 BPF 指令拦截客体域：`seccomp_data.instruction_pointer` 高 32 位 `< (MM_ARENA_END >> 32)` 则返回 `SECCOMP_RET_TRAP`（`SIGSYS`），由 `on_sigsys` 经 `x86_shadow_catch_syscall()` 切到 `dispatch_sp` 执行 `x86_shadow_host_syscall()`（完整支持 `fork`/`clone`/`execve`/`rt_sigreturn`/阻塞调用）。
   - 对所有宿主域系统调用（`RIP >= MM_ARENA_END`，以及默认模式与 AArch64），`syscall_filter.c` 进一步按 `nr` 封杀 broker 与 worker 永不使用的宿主高危调用（`SECCOMP_RET_KILL_PROCESS`）：`execve`/`execveat`、`ptrace`/`process_vm_readv`/`process_vm_writev`/`kcmp`、`bpf`/`io_uring_*`/`userfaultfd`/`perf_event_open`、`unshare`/`setns`/`mount`/`umount2`/`pivot_root`/`chroot`、`kexec_*`/`*_module`/`keyctl`/`add_key`/`request_key`/`reboot`/`swapon`/`swapoff`/`acct`/`quotactl`/`sethostname`/`setdomainname`/`settimeofday`/`clock_settime`/`adjtimex`/`modify_ldt`/`ioperm`/`iopl`。全程仅依赖 Linux 3.5+ 非特权 `seccomp-bpf` + `PR_SET_NO_NEW_PRIVS`，容器与老内核（如 5.4）均 100% 可用。

2. **`fs_base` 信号汇编壳与双路径原生入口跳板**
   - 硬件 `FS` 在 Shadow 引擎、C 代码与信号处理函数里始终保持 `host_fs`（musl TLS），仅在进入原生域（`RIP < MM_ARENA_END`）及原子过渡窗 `[linux_hybrid_fs_window_start, linux_hybrid_fs_window_end)` 内切换为客体 `state->fs_base`（同步置位 `state->in_native_fs = 1`）。
   - **原生入口跳板**：Shadow Bank 里的 64 字节 Native Trampoline Block 通过 `gs:0x20` 暂存 `r11`（不碰客体栈、不改 `RFLAGS`、零寄存器破坏），跳转至 `linux_hybrid_enter_native_fsgsbase`（内核支持 `AT_HWCAP2` `HWCAP2_FSGSBASE` 时单指令 `wrfsbase`）或 `linux_hybrid_enter_native_syscall`（Linux 5.4 等老内核走 `syscall(SYS_arch_prctl, ARCH_SET_FS)`），随后 `jmp *%gs:0x38` 直达 `guest_rip`。
   - **信号汇编壳**：`linux_hybrid_on_fault_asm`、`linux_hybrid_on_sigsys_asm` 与 `linux_hybrid_signals_catch_asm` 在入口检查 `ucontext->uc_mcontext.gregs[REG_RIP]`：若在 `>= MM_ARENA_END` 且不在 `fs_window` 内，直接尾跳 C 处理函数（零 `gs:` 访问，broker/reaper 等非客体线程安全；取指的 `#PF` 例外，先用 `arch_prctl(ARCH_GET_GS)` 认线程，见上文第 1 项）；否则经 `gs:0x28` 取 `X86ThreadState*`，在调用 C 处理函数前将硬件 `FS` 切回 `host_fs`，返回时若 `new_rip` 回到原生域或 `fs_window` 则切回 `state->fs_base`。信号掩码置满（`sigfillset` / `~0ULL`），确保整个 `FS` 恢复与 `rt_sigreturn` 原子不可打断。
   - **与客体窗口互斥**：信号汇编壳认定 `GS` 是线程块（`gs:0x28` 为 `engine_state`），而窗口模式（`--debug window=linear|chunked`，`arch/x86_64/window.h`）下翻译代码运行时 `GS` 是窗口基址（linear）或分块的 delta 表（chunked）；翻译代码缓存（`0x5000000` 起）又在 `MM_ARENA_END` 之下，壳便把这类信号当作原生域的：客体 `int3` 的宿主 `SIGTRAP`、踢线程的 `SIGWINCH` 都会经 `gs:0x28` 读到客体内存（linear：客体地址 0x28）或 delta 表项，再读写其 `+0xda8`（`in_native_fs`）、甚至把那里的值 `wrfsbase`。`shadow_open` 对窗口本就不开原生页（`protect_exec` 为 NULL），所以两者互斥：`instance_run`（`worker/linux_x86_64.c`）有 `--debug window` 时不自动开启 hybrid，两者同时显式给出则以 125 拒绝（`--debug shadow-hybrid: does not run with --debug window`）。此前 `shadow-ptrace-window-*` 的 `breakpoint` 子测试以 worker 的 `SIGSEGV`（`SEGV_ACCERR`，窗口基址 + 0x28 / + 0xda8）结束，而 `--debug no-seccomp` 能通过只因它同时关掉了 hybrid 的自动开启；`--debug no-seccomp --debug shadow-hybrid` 同样崩溃，与过滤器无关。检查：L 的 `shadow-ptrace-window-*` 与 `shadow-window-hybrid-refused`。

3. **统一页保护关系与防自修改闭环**
   - 宿主侧客体页默认无 `PROT_EXEC`（`memory.c` 及 `snapshot_lazy.c` 均只授 `PROT_READ` / `PROT_WRITE`）。
   - 仅当 4 KiB 页通过扫描器审批后，宿主侧才授予 **`PROT_READ | PROT_EXEC`**（绝不授予 `PROT_WRITE`）。
   - `watch_protect()` 统一协调 `watch.c`（`W` 位）与 `hybrid`（`X` 位）：放行写入前先 `hybrid_drop_page_locked()` 摘掉 `PROT_EXEC`（内核全核 TLB shootdown），再设 `PROT_READ | PROT_WRITE`；重设只读监视时保留已审批原生页的 `PROT_EXEC`。

4. **入场基线扫描、全集指令穷举排雷与宿主机 CPUID 门禁**
   - `hybrid_page_has_forbidden_bytes()` 对整页 4096 字节做逐字节偏移扫描（零硬件/内核特性依赖），已对照 2026-03-29 版 `uops.info/instructions.xml` 全部 **22,276 条** x86-64 指令形态做自动穷举对账（32/32 项全部覆盖，$D \setminus \text{Covered} = \varnothing$）：覆盖 `cpuid`（`0f a2`）、`rdtsc`（`0f 31`）、`rdpmc`（`0f 33`）、`sysenter`（`0f 34`）、`int 0x80`（`cd 80`）、`xgetbv`（`0f 01 d0`）、`vmfunc`（`0f 01 d4`）、`enclu`（`0f 01 d7`）、`uiret`/`testui`/`rdpkru`/`clui`/`wrpkru`/`stui`（`0f 01 ec..ef`）、`rdtscp`（`0f 01 f9`）、AMD `monitorx`/`mwaitx`（`0f 01 fa..fb`）、AMD `rdpru`（`0f 01 fd`）、Intel `user_msr` `urdmsr`/`uwrmsr` 与 `enqcmd`（`0f 38 f8`）、`rdfsbase`/`rdgsbase`/`wrfsbase`/`wrgsbase`（`0f ae c0..df`）、Intel `tpause`/`umwait`/`umonitor`（`0f ae f0..f7`）、`senduipi`/`rdpid`/`rdrand`/`rdseed`（`0f c7 f0..ff`）；ring-0 特权指令及 I/O 端口指令由 CPU 硬件直接 `#GP`/`#UD` 拦截。
   - **宿主机 CPUID 门禁（`hybrid_host_cpu_audited()`）**：`shadow_init()` 运行时检查宿主机 CPUID（如 Leaf 7.1 `EDX[21]` `APX_F` 等引入 EVEX 编码系统指令的未审计未来扩展），若检测到未审计扩展则自动关闭 `--debug shadow-hybrid` 退回纯 Shadow。
   - `hybrid_scan_page_bytes()` 复用 `x86_decode()`（允许跨越页尾最多 15 字节解码避免截断误拒）、`x86_insn_system()`、`x86_insn_classify()` 与 `x86_isa_requirement()` / `guest_isa_action()`，放行 `fs:` 指令及 `fs:` 间接跳转，拒绝 `gs:`、未允许的系统指令、`rdtsc`/`rdtscp`、策略拦截指令或超出命名 CPU 基线的指令。
   - **模式分级与理论边界**：vmia 提供三档执行模型——① Shadow 窗口模式（访存掩码隔离）；② 默认 Shadow 无窗口模式（受信任程序、100% 翻译语义）；③ `--debug shadow-hybrid`（受信任程序、页级原生加速）。x86-64 变长指令的单字节前缀（`0x65` `GS:`、`0x62` EVEX）及同进程普通访存无法靠裸字节扫描限制，强隔离场景仍应使用默认纯 Shadow 或窗口模式。

5. **双向无缝切换、`jit` / `all` 两档与乒乓熔断器**
   - **默认 `--debug shadow-hybrid`（JIT 页）**：仅对可写可执行（RWX，已加写监视）JIT 页启用原生升级（支持含 `fs:` 的 JIT 页）。实测只读 `.text` 页（`--debug shadow-hybrid=all`）因保守禁扫导致 5%–20% 的 `.text` 页留在 Shadow，形成“瑞士奶酪”调用图，在 Linux 5.4（`arch_prctl` + `SIGSEGV` ~3.5 µs/次）上会产生数万次跨界陷入导致退化；而自包含的 JIT 页几乎不触碰跨界边界。
   - **原生 → Shadow**：原生代码跳入 `NX` 影子页（含跨页取指 `faddr - rip < 16`）触发 `PF_INSTR` `SIGSEGV`，`on_fault` 调用 `x86_shadow_hybrid_enter()`：首次冷页直接原地升级返回 `guest_rip`，其余直接切回 Shadow 翻译块；`x86_shadow_steer()` 与 `x86_shadow_catch_fault()` 通过无锁 `pc < hybrid_arena_end` 识别原生域线程，100% 异步信号安全。
   - **乒乓熔断**：对 `[rsp]` 调用方页累计 64 次跨界 `NX` 陷入后降级该调用方页；全局 `hybrid_nx_entries >= 4096` 时触发 `hybrid_demote_all_locked()` 自动收敛回 Shadow，保证零退化。

## 2. 真机实测（Intel Xeon 6981E-C, 8 vCPU, Linux 5.4.241, Node v24.19.0, Python 3.6.8, GCC 8.5.0）

默认命名 CPU 基线，3 轮交替中位数（`--debug shadow-hybrid` 含 `fs_base` 信号汇编壳）：

| 负载 | 原生 | Shadow | `--debug shadow-hybrid` | 对原生（`shadow → hybrid`） | 较 Shadow |
| --- | ---: | ---: | ---: | ---: | ---: |
| `node fib(34)` 纯 JIT | 191.9 ms | 801.8 ms | **245.1 ms** | 4.18× → **1.28×** | **-69.4%** |
| `node` V8 JSON+SHA256 | 123.9 ms | 483.0 ms | 494.9 ms | 3.90× → 3.99× | +2.5% |
| `node` 4 线程 `worker_threads` | 216.1 ms | 631.5 ms | 663.5 ms | 2.92× → 3.07× | +5.1% |
| `python3` JSON+dict+re | 145.3 ms | 540.3 ms | 530.9 ms | 3.72× → 3.65× | -1.7% |
| `python3` pure loop (2M) | 342.1 ms | 6089.3 ms | 6124.5 ms | 17.80× → 17.90× | +0.6% |
| `python3` sqlite3 20k | 45.3 ms | 582.5 ms | 574.2 ms | 12.85× → 12.67× | -1.4% |
| `gcc -O2` compile | 598.5 ms | 1921.7 ms | 1910.3 ms | 3.21× → 3.19× | -0.6% |
| `gzip -1` 16 MiB | 67.6 ms | 84.3 ms | 84.1 ms | 1.25× → 1.24× | -0.3% |

## 3. 验证状态

- **红队对抗测试（Linux 5.4.241 真机）**：全部 6 项核心对抗用例 + `--insn-policy rdtsc=forbid` 全部通过——① 原生 JIT 高频 `fs:[0]` 循环 + 112 次 `SIGALRM` 密集打断零串台；② 原生 JIT `syscall` 被 3 条 BPF 拦截转交 vmia 内核；③ 原生 JIT 同步 `SIGSEGV` + `rt_sigreturn` 后 `fs_base` 完好；④ 藏在 `mov` 立即数 `+1` 偏移里的 `cpuid` aliasing 被拦回 Shadow（`AVX512F=0`）；⑤ `+1` 偏移 `wrgsbase` aliasing 触发 `SIGILL` 且硬件 `GS` 完好；⑥ 带 `fs:[0]` 的原生 JIT 自修改（SMC）完全透明；⑦ `--insn-policy rdtsc=forbid` 严格拦截 `rdtsc`。
- **JIT 与多线程压力测试（Linux 5.4.241 真机）**：`tests/linux/jit.c` 全部 8 项（`smc 20000`、`relink 20000`、`neighbour 20000`、`forms 20000`、`burst 2000`、`kicks 20000`、`grow 200000`、`churn 8000`）在 `--debug shadow-hybrid` 下全部通过。
- **分层检查与跨平台构建**：`check_layout.sh` 通过；Windows x64 与 macOS Rosetta 编译通过（未启用该开关，仅编译验证）。
- **未验证**：Linux 5.9+ `WRFSBASE` 快速路径（测试机内核为 5.4.241，已验证 `arch_prctl` 路径；`wrfsbase` 路径已编译但未在 5.9+ 真机运行）。

## 4. 后续可做的扩展

1. **Linux 5.9+ `WRFSBASE` 真机验证**：验证 `wrfsbase` 路径及 `--debug shadow-hybrid=all` 在免 `arch_prctl` 系统调用时的表现。
2. **Linux AArch64 对称支持**：AArch64 定长 4 字节指令天然无变长 aliasing 与跨页取指问题，3 条 `seccomp-bpf` 与页级原生/Shadow 混合同样适用。
