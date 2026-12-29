# Windows：和 Wine 配合，vmia 当更忠实的 Linux 内核

状态：设计 + 第一步代码（M1：Syscall User Dispatch）+ 一处翻译器修复（第 3 节，Wine 12 的 TEB 读取）。Windows 的 guest 在 vmia 上**经 Wine 运行**：
vmia 不自己做一套 NT 内核，而是把 Wine（PE 侧的 ntdll.dll、kernel32、user32……和 unix 侧的
ntdll.so、wineserver）当作 guest 的系统库，像 Linux personality 把 glibc/musl、Darwin personality
把 dyld/libSystem 当作 guest 的系统库一样。vmia 的职责是**把 Linux 内核这一层做得足够忠实**，让
Wine 在它上面跑得和在真实 Linux 内核上一样，再对少数跨 Linux 系统调用边界、影响 Windows 保真的点
做定点配合。

本文不描述"vmia 自己实现 NT syscall 面"那条路（那是另一种更重的设计，仓库所有者选了轻配合）。

## 0. 结论

- **Wine 作为 Linux guest 跑在 vmia 上**，这是现状，不改。vmia 对 Wine 不打补丁、不替换它的任何一层。
- vmia 补齐 **Wine 依赖、而 vmia 现在缺的 Linux 内核特性**。第一项是 **Syscall User Dispatch**
  （`prctl(PR_SET_SYSCALL_USER_DISPATCH)`），现代 Wine 的 PE ntdll 用它把 Windows 的 syscall 桩
  重定向到 Wine 自己的 dispatcher。
- 对少数 Wine 在 Linux 侧做得与真实 Windows 不一致、又跨系统调用边界的点做**定点配合**（例如周期
  计时的保真，见 `56-virtual-time.md` 的 `--debug tsc-hz`）。纯用户态里算出的值（如
  `NtQueryInformationProcess(ProcessDebugFlags)`，它在 Wine 的 ntdll.so 里算，不经 Linux 系统调用）
  不在本路线的能力范围内——vmia 看不见它，也不该去 hook 它。
- 不引入"Windows personality"这一 personality（`48-personality.md` 的框架是给 Darwin 那种"vmia 自己
  当 guest 内核"的路子准备的）。Windows 的 guest 内核是 Wine，不是 vmia。

## 1. 现状：Wine 怎样接在 vmia 的 Linux 内核上（实测，Wine 9.17，Alpine 3.21 的 `/usr/lib/wine/`）

- PE 侧 `ntdll.dll` 里有 **252 条真 `syscall`（0f 05）指令、0 条 `int 0x2e`**。这些是经典 Windows
  ntdll 的 syscall 桩（`mov eax, N; syscall`）。导出了 `__wine_syscall_dispatcher`、`__wine_unix_call`、
  `KiUserExceptionDispatcher`。
- unix 侧 `ntdll.so` 导出 `__wine_unix_call_dispatcher`、`wine_nt_to_unix_file_name` 等：这是 Wine 把
  PE 侧的 NT 调用落到宿主 Linux 的那一层。
- 现代 Wine 在 Linux 上让 PE 侧那 252 条 `syscall` 不直接打进 Linux 系统调用表，而是经
  **Syscall User Dispatch**：用 `prctl(PR_SET_SYSCALL_USER_DISPATCH)` 把"来自 PE 代码区的 syscall"
  转给 Wine 的 SIGSYS 处理器（`__wine_syscall_dispatcher`），来自 unix 区（ntdll.so）的 syscall 才
  走真 Linux 内核。vmia 现在**没有实现 SUD**（`core/sys_misc.c` 的 prctl 里没有 59 号），所以 Wine 在
  vmia 上只能退回它的非-SUD 路径（seccomp-SIGSYS 或启动时改写 syscall 桩）。补上 SUD 让 Wine 走它在
  真实内核上的首选路径。
- `int 0x2e` 这条老 gate：Enigma 一类反分析代码用它。vmia 对它的 fault 投递**已逐位忠实于原生内核**
  （SIGSEGV、si_code=128、error_code=0x172=#GP(0x2e)、trap=13、RIP 指向该指令、RAX 保留；
  `tests/` 下的 int2e 探针对照原生，vmia 与原生完全一致）。所以这条不是 vmia 的缺陷，也无需配合。

## 2. M1：Syscall User Dispatch（`PR_SET_SYSCALL_USER_DISPATCH`）

### 2.1 语义（以原生 Linux 内核为准）

`prctl(PR_SET_SYSCALL_USER_DISPATCH, op, offset, length, selector)`，作用于调用线程：

- `op = PR_SYS_DISPATCH_OFF(0)`：关闭。此时 `offset`、`length`、`selector` 必须为 0，否则 `EINVAL`。
- `op = PR_SYS_DISPATCH_ON(1)`：开启。`[offset, offset+length)` 是**豁免区**（区内的 `syscall` 永远
  放行，一般是 dispatcher 自己的代码）；`offset` 非 0 时区间不得为空或回绕（`EINVAL`）。`selector` 若非 0，
  须是用户地址，否则 `EFAULT`；这里不查它是否映射着（Linux 只做 `access_ok`），没映射要到下一次调用才
  以 SIGSEGV 结束进程。
- 开启后，每个 `syscall`：
  - 指令指针（syscall 返回地址）落在豁免区内 → 放行。精确判定是无符号式 `ip - offset < length`
    （`ip < offset` 回绕成大数而不命中；`length == 0` 不豁免任何指令）。
  - 否则看 selector：为 0（无 selector）→ 一律拦截；读到 `SYSCALL_DISPATCH_FILTER_ALLOW(0)` → 放行；
    读到 `SYSCALL_DISPATCH_FILTER_BLOCK(1)` → 拦截；读到别的值 → `SIGSYS`，读不出来 → `SIGSEGV`（都是强制、致命，不问处理函数）。
  - 拦截 = 不执行该系统调用，投递 `SIGSYS`，`si_code = SYS_USER_DISPATCH(2)`、`si_syscall = 调用号`、
    `si_arch`、`si_call_addr = ip`；结果寄存器回滚到 syscall 指令处的值（x86-64 是调用号，AArch64 是
    第一个参数），和处理器看到的上下文一致。
- 进程 `fork`/`clone` 出子进程、或 `execve` 换映像时，内核把 dispatch 关掉（回到 `OFF`）：fork 子进程不
  继承武装状态，新映像一上来没有 dispatcher。Wine 正是靠这点——loader 武装 dispatch，被它 exec 起来的
  guest 不能带着它跑。（以原生为准，`sud.c` 的 `fork-resets-sud`/`exec-resets-sud` 两条对照过。）

### 2.2 代码落点

- 状态按线程挂 `KernelTask`（`core/task/task.h`）：`sud_on`、`sud_offset`、`sud_len`、`sud_selector`
  （都是定长值和一个 guest 地址，不是 global）。`kernel_syscall_user_dispatch_reset` 在 fork/exec
  任务迁移钩子（`sys_signal.c` 的 `kernel_signal_on_fork`/`kernel_signal_on_exec`，两 host 共同漏斗）里
  把它清掉——复位动作归 SUD 模块自己拥有，钩子只调用。
- `core/task/syscall_user_dispatch.c`（新单元，`sources.txt` 的 core 两节都加）：
  `kernel_syscall_user_dispatch_set`（prctl 入口）和 `kernel_syscall_user_dispatch_check`（每调用检查）。
- `prctl` 的 59 号在 `core/sys_misc.c` 的 `prctl_task` 里转给 setter。
- 每调用的门控位 `KERNEL_WORK_SYSCALL_USER_DISPATCH = 1u<<5`（`core/task/observe.h`），由
  `kernel_observe_refresh`（`observe.c`）按 `sud_on` 置位；`setter` 改状态后 `kernel_observe_mark`
  触发重算。检查点在 `core/syscall.c` 的 `run_observed` 里、**seccomp 之前**（原生内核也在系统调用入口
  里先做 SUD 再做过滤器）。
- 检查在调用取锁**之前**跑，所以它读 selector 时自己持 `KSYS_LOCK_MM_READ`（`read_selector`）：地址是在
  区域表里查的，另一个线程的 mmap/munmap 会移动表项。最初的版本没持锁，偶尔查不到一直映射着的 selector，
  按"selector 没了"以 SIGSEGV 结束进程；Wine 11 的多线程程序因此随机消失。selector 真的没了
  （SIGSEGV）或值非法（SIGSYS）时，升到 `KSYS_LOCK_SIGNAL` 再结束进程，与 seccomp 的致命分支一样。
- 拦截时复用 seccomp 的 SIGSYS 投递槽（`task->seccomp_trap` + `kernel_observe_exit(KERNEL_EXIT_STATE)`，
  `kernel_syscall_exit` 在调用返回时抬起信号）：一次调用里 SUD 和 seccomp 只会有一个命中（被 SUD 拦下的
  调用根本到不了 seccomp），所以共用一个槽不冲突，只是 `si_code` 不同。

### 2.3 检查

`tests/linux/sud.c`，在检查 L（`tests/linux/run.sh`）里**先原生跑（oracle）再在 worker 下跑**，两次都
必须 exit 0 并打印 `sud ok`：开启后（selector=ALLOW）区外 `getpid` 照跑；selector=BLOCK 时区外 `getpid`
触发 `SIGSYS`（`si_code==SYS_USER_DISPATCH`、`si_syscall==__NR_getpid`、`si_call_addr!=0`）；区内（一段
定长 asm 桩）即使 selector=BLOCK 也照跑；fork 子进程不继承武装（`fork-resets-sud`）；子进程重新武装后
`execve` 回本程序、新映像里武装状态已清（`exec-resets-sud`，靠"若未清则新映像首个越界调用被 SIGSYS 打死"
判别，已用临时去掉 exec 复位的 worker 反证过非空转）；两个线程不停 mmap/munmap 时 selector 始终读得到
（`selector-while-mapping`，不持锁的 worker 上会 SIGSEGV）；selector 被 munmap 时进程以 SIGSEGV
结束、值非法时以 SIGSYS 结束（`selector-unmapped`、`selector-invalid`）；`prctl` 参数的边界
（`arguments`：未映射的 selector 可以武装，内核地址是 EFAULT，非零起点的空区间或回绕是 EINVAL）；关闭后区外照跑。x86-64。

## 3. Wine 12：带 `0x67` 的 FS/GS 操作数（TEB 在 4 GiB 之上）

在 vmia 上跑 Wine 12 时发现：mingw 的 CRT 用 `65 67 48 8b 00`（`mov rax, gs:[eax]`）读 Windows 的 TEB，
Wine 12 把 TEB 放在 4 GiB 之上（如 `0x6d1f6ba000`），这条指令在影子引擎里 SIGSEGV；Wine 9.17 的 TEB 在
`0x7ffc0000`，碰巧不出事。

**语义**（Intel SDM 卷 1 第 3.3.7 节；原生内核为准）：64 位代码里，地址大小前缀 `0x67` 只把**有效地址**
（基址 + 变址 × 比例 + 位移；RIP 相对变成 EIP 相对）截成 32 位、零扩展；FS/GS 的段基址随后**整个**加上，
线性地址不截断。基址、变址寄存器的高半不参与。32 位代码不同：段基址在内的整个线性地址在 4 GiB 回绕。
`insn_policy.c` 的 `x86_insn_operand_address` 和 IR 层的普通操作数（`lift.c` 的 `effective_address`、`segment`）
本来就对。IR 有两处原先先加段基址再截断，也改了：`bt`/`bts`/`btr`/`btc` 以寄存器给位号时，位号挪出的字节
偏移属于有效地址（`lift.c` 的 `bit_test`），截断后再加段基址；VSIB 的 gather 每个元素的偏移先截断再加段
基址（`lift_avx.c`）。两处在 32 位代码里仍整个回绕。

**缺陷**：`shadow_emit.c` 的 `emit_segment_rewritten` 把"段基址 + guest 的 64 位基址寄存器"放进临时寄存器，
再以它为基址重发原指令、保留 `0x67`，于是宿主 CPU 算的是 `trunc32(段基址 + 基址 + 变址 × 比例 + 位移)`。
同类的还有：EIP 相对按 64 位算；`mov r64, fs:[disp32]` 的快速路径不看 `0x67`，把 disp32 符号扩展；分块
窗口按截断后的地址查块、访存时却去掉 `0x67`。另外 64 位代码里带 FS/GS 的 `mov moffs`、串指令和 `xlat`
（不论有没有 `0x67`）被解码器拒绝，是 SIGILL。

**修复**：
- `emit_addr32_operand`（64 位代码里带 `0x67` 的 FS/GS 操作数，以及按 delta 寻址的窗口里任何带 `0x67`
  的操作数）：`tmp2` = 偏移（对 guest 自己寄存器的一条带 `0x67` 的 LEA，CPU 自己截断；窗口里 RSP 当基址时
  先换回 guest 的 RSP；EIP 相对是翻译时就知道的常数，截成 32 位），`tmp` = 段基址 + `tmp2`（再加窗口的
  delta），指令以 `[tmp]` 64 位地址执行：没有变址、位移和 `0x67`。EVEX 的压缩 disp8（LEA 不能按元素大小
  缩放）按原编码保留。32 位代码（`e->compat`）仍走原路径：保留 `0x67` 正好是 4 GiB 回绕。
- 快速路径加 `!has_67` 条件；它的访存登记了故障修复记录（此前故障时 guest 指令找不到，整个 worker 被
  SIGSEGV 打死），故障时目的寄存器里是段基址而不是 guest 的原值（它不另存原值：这是每个栈保护的
  `fs:[0x28]` 加载）。
- 64 位代码里带 FS/GS 的 `mov moffs`、串指令（`movs`、`cmps`、`stos`、`lods`、`scas`）、`xlat`、`ins`、
  `outs` 成为系统指令 `X86_SYSTEM_SEGMENT_STRING`，由 `engine/shadow/x86_64_system.c` 的 `segment_string`
  做：偏移（moffs、RSI、RBX + AL）在 `0x67` 下先截成 32 位再加段基址；STOS、SCAS 和 MOVS、CMPS 的目的
  是 ES:RDI，不受覆盖；`0x67` 下 RSI、RDI、RCX 按 32 位写回（零扩展，REP 一次也不迭代时也是，和 Intel
  的 CPU 一致）；REP 每次最多做 4096 次迭代后从本指令重来，信号在批与批之间投递；guest 单步（TF）时
  每次迭代一个 SIGTRAP；`ins`、`outs` 是 #GP（SIGSEGV），带 LOCK 是 #UD。每个元素一次 `access_guest`，
  慢，但编译器不生成这些带段前缀的形式。IR 层的串指令本来就做对了，解码器放行后 WebAssembly 也能跑。

**检查**：`tests/linux/seg_addr32.c`（检查 L），原生先跑（oracle），再在 worker 的普通模式、
`--debug window=linear:1024`、其 `window-variant=slot`、`window-variant=reg`、`--debug window=chunked`
和 `--debug interp`（IR 解释器）下跑，都要输出 `seg_addr32 ok`：带 `0x67` 的 GS/FS 读、写、`add`、
`lock xadd`、`movdqu`，高半有值的基址、回绕、带变址、绝对 disp32（含 ≥ `0x80000000` 的零扩展）、EIP
相对（代码页在 4 GiB 之上），64 位快速路径的故障是 guest 的 SIGSEGV，`moffs`（4 字节和 8 字节，读和写）、
`lods`（含 DF=1）、`rep movs`、`repe cmpsb`、`xlat`、`stos`/`scas`，以及只有 `0x67` 没有段前缀的读、回绕和 EIP 相对。
未修的 worker 上，最初的 19 例里 16 例是 SIGSEGV 或 SIGILL；到快速路径故障那一例，worker 自己被 SIGSEGV
打死（状态 139）。`tests/linux/step.c` 加了一条单步的
`rep movsb %fs:(%rsi)`，与原生逐行一致。

**没做的、没跑的**：带 FS/GS 和 `0x67` 的 VSIB（gather、scatter）每个元素一个偏移，没有一个基址寄存器能
表示，翻译成 ud2（SIGILL）；只靠 EVEX 压缩 disp8 越过 4 GiB 的 32 位偏移不回绕；带 FS/GS 的 `maskmovq`、
`maskmovdqu`、`monitor`、`monitorx`、`clzero` 和 32 位代码里带 FS/GS 的串指令仍是 SIGILL（另记在
90-known-defects.md）。
macOS 的分块窗口和 Windows 的槽、reg 变体只是编译过，这里用 Linux worker 的同名 `--debug window` 变体跑了
同一份代码；真 Windows、macOS 没有跑过。Wine 12 本身没有在修复后重新跑完整流程。

## 4. 范围边界（本路线不做的）

- 不做完整 NT syscall 内核；`NtQueryInformationProcess` 等在 Wine 用户态里算、不经 Linux 系统调用的值，
  vmia 碰不到，也不 hook（要碰它得走"vmia 当 NT 内核"的重路线，仓库所有者未选）。
- 不替换、不修改、不打补丁 Wine 的任何一层。
- 不引入 Windows personality（见 `48-personality.md`：那套是给 Darwin 式"vmia 自己当 guest 内核"的）。
- Enigma 一类壳里纯用户态的反调试/反篡改判定，若不跨系统调用边界，不在能力范围。

## 5. 没有验证的

- Wine 9.17 实测**不用** SUD（PE 侧仅有的一处非 PLT prctl 传的是魔数 `0x59616d61`、不是 59，没有 raw
  `prctl(59)` 武装）；用 SUD 的是更新的 Wine（10+/staging）、Chrome 沙箱、glibc。M1 的价值要靠"装一个用
  SUD 的 Wine，验证 vmia 的 SUD 让它走首选路径"来坐实——尚未做。
- fork/exec 复位只在 linux、darwin 两 host 经 `kernel_signal_on_fork`/`on_exec` 生效；win32 的 fork
  （`host/win32/instance.c`）不走这条漏斗，SUD 在那里不复位，但 win32 的 fork 支持本就极弱、SUD 也只在
  Linux worker 这条路上有实际意义，未在 win32 上验证。
- `si_call_addr` 是否逐位等于原生（返回地址 vs syscall 指令地址）：`sud.c` 只断言非 0 和行为正确，没有
  断言精确地址；seccomp 的 `si_call_addr` 用同一个 `program_counter`，两者应当一致，但未逐位对照。
- Linux 6.18 新加的 `PR_SYS_DISPATCH_INCLUSIVE_ON`（mode 2，只拦区间内的调用）没有做，返回 EINVAL，
  与更早的内核一样。
- AArch64 的 SUD：实现里 `si_arch` 和回滚寄存器已按 AArch64 分支写了，但 `sud.c` 是 x86-64，AArch64
  没测。
- 非 x86-64 host（wasm、Windows worker）上的 SUD：没有测。
