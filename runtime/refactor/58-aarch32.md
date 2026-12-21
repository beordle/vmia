# 58. AArch32 程序：AArch64 进程里的 32 位 ARM Linux ABI

状态：第 0 步（拆 compat 层，4.1 节）已做；其余是调研，写怎么做、复用什么、分几步。照 57-ia32.md 的
路子来：IA-32 怎么接进 x86-64 进程，AArch32 就怎么接进 AArch64 进程。

## 1. 为什么要做

- arm64 的 Android 10（ReDroid `10.0.0-latest` arm64）带着 32 位的一半：`dex2oat` 只有 32 位版本
  （`/apex/com.android.runtime/bin/dex2oat`：ELF32、EM_ARM、EABI5），另有 `app_process32`、
  cameraserver、media 的 extractor/codec 和 omx 等服务。vmia 不跑 AArch32，相当于一个没开
  `CONFIG_COMPAT` 的 arm64 内核。
- 后果：installd 执行 dex2oat 时得到 `Exec format error`，没有一个应用被预编译
  （`dumpsys package dexopt` 显示 `run-from-apk`），全部靠 ART 解释器加 JIT 跑。小红书冷启动约
  10.5 秒，其中约 24% 是它自己的代码。脚本现在把镜像配成"只有 64 位"（43-android-devices.md），
  才开得了机。
- 真机上的 arm64 Linux 开了 `CONFIG_COMPAT` 就直接运行 AArch32 的 ELF：进程处在 AArch32 执行状态，
  系统调用走 `svc #0`，编号是 ARM EABI 的（`arch/arm/tools/syscall.tbl`），内核用 `compat_sys_*`
  转换成自己的。这是一个 Linux 接口，按项目原则做在 core 里，所有宿主共用。

不做也有出路：ReDroid 12–16 都有 arm64 的 `*_64only` 镜像，里面 dex2oat 是 64 位的，可以马上拿到
预编译，也能先量出预编译到底让冷启动快多少，再决定这项投入值不值。

## 2. IA-32 的做法，以及能搬过来的部分

57-ia32.md 的要点：**进程仍是 64 位的**（`KernelProcess.machine` 为 `GUEST_X86_64`），它运行的程序是
32 位的（`KernelProcess.abi` 为 `guest_abi_ia32`）；系统调用由 core 按 Linux 的 compat 语义换成 64 位的
那一个，core 里没有第二份 open、mmap、futex。具体分为这几块：

| IA-32 的部分 | 位置 | AArch32 的对应部分 | 能否复用 |
| --- | --- | --- | --- |
| 指令翻译 | shadow 引擎早有的兼容模式（CS 0x23） | **没有**，要新写 A32/T32 前端 | 不能复用，这是主要工作量（第 3 节） |
| 加载 ELFCLASS32 | `core/task/elf.c` | 同一套 ELF32 结构，再收 `EM_ARM`（40），检查 `EF_ARM_EABI_VER5` | 加 machine 即可 |
| 能力位 | `KernelProcess.ia32`，`kernel_program_machine` | 推广成"这个进程能跑哪种 compat 程序" | 改名推广，不另加一个 |
| 4 GiB 地址窗口 | `linux_memory_set_ia32` | 同样的窗口；顶端另有 vectors 页（kuser helpers，0xffff0000）和 sigpage | 推广成通用的 32 位窗口，宿主原语不变 |
| 系统调用表 | `core/syscall_ia32.c`（328 项，其中 44 个转换函数） | ARM EABI 的表 | **拆开**：通用的 compat 结构转换和各架构的表分开（第 4 节） |
| 信号帧 | `abi/x86_64/ia32.c` | `abi/aarch64/aarch32.c`：ARM 的 `sigframe`/`rt_sigframe`，带 VFP 区 | 新写，`compat_siginfo` 共用 |
| ptrace 视图 | `GuestAbi.ptrace_other`，32 位与 64 位两种视图 | AArch64 ↔ AArch32：`NT_PRSTATUS` 18 个字、`NT_ARM_VFP` | 机制直接复用，只加视图 |
| TLS | `set_thread_area` 和 LDT | `__ARM_NR_set_tls`（0xf0005），由 TPIDRRO_EL0 承载 | 简单得多 |
| `personality` | 已有，`PER_LINUX32` 下 `uname` 返回 `armv8l` | 已经做了 | 复用 |
| 测试的标准答案 | 宿主内核原生运行 | 这台 x86 宿主跑不了 ARM，用 `qemu-arm-static`（容器里已有）当标准答案，同 `cross_aarch64` | 复用测试框架 |

## 3. 指令：A32/T32 前端翻译成 IR

### 3.1 CPU 状态直接用 AArch64 的

ARMv8 定义了 AArch32 寄存器在 AArch64 寄存器上的位置，arm64 Linux 的 compat 也用同一个 `pt_regs`：

- R0–R12 是 X0–X12 的低 32 位；SP_usr 是 X13，LR_usr 是 X14；PC 单独存。
- D(2n) 是 V(n) 的低 64 位，D(2n+1) 是高 64 位；Q0–Q15 就是 V0–V15；S 寄存器在 D0–D15 里。
- TPIDRURO 是 TPIDRRO_EL0（只读的 TLS，`set_tls` 设置），TPIDRURW 是 TPIDR_EL0。
- FPSCR 拆进 FPCR/FPSR；CPSR 里的 NZCV 和 AArch64 的一样；另有 Q、GE[3:0]，以及 IT 状态和 T 位。

所以 AArch32 线程就是 `AArch64CpuState` 再加几个字段（T、ITSTATE、GE、Q、TPIDRRO），
**不另起一个 CPU 状态**。这样 IR 的状态偏移、`IrGuest` 的描述、快照、信号的上下文，大部分直接沿用。

### 3.2 前端

- 新目录 `arch/aarch32/`：`decode_a32.c`、`decode_t32.c` 解码到同一种内部表示，`lift.c` 翻译成 IR
  （`arch/ir/ir.h`）。之后由现有的 IR JIT（x86-64、arm64 的发射器）、WebAssembly 和 IR 解释器执行，
  **所有宿主一次得到**。
- macOS 的 Apple 芯片、很多新的 arm64 核心（Cortex-A510 以后、Neoverse V/N2）在硬件上就没有 AArch32
  EL0，所以 arm64 宿主同样要走 IR，不能原生执行。
- **Thumb-2 必须一开始就做**：Android 默认把 32 位代码编译成 Thumb（`LOCAL_ARM_MODE` 默认 thumb）。
- AArch32 特有、要在 IR 上表达的东西：
  - 每条指令都可能带条件（A32 的 cond 字段、T32 的 IT 块），用 IR 的 select 或分支实现。ITSTATE 在
    块中间也可能被信号打断，所以要放在 CPU 状态里。
  - 读 PC 得到当前地址 +8（A32）或 +4（T32）。
  - 移位器的进位输出、`ADC`/`SBC`/`RSC`；Q 标志（饱和运算）；GE 标志（并行加减、`SEL`）。
  - BX、BLX、写 PC 的 LDR/LDM 会切换指令集（地址最低位）。JIT 的块要以 `PC | T` 为键，ARM 和 Thumb
    两种解码不能混用同一个块。
  - `LDREX`/`STREX` 系列：复用 AArch64 `LDXR`/`STXR` 在 IR 里的独占监视器实现。
  - `LDM`/`STM`/`PUSH`/`POP`、`LDRD`/`STRD`；不对齐访问的规则（单字允许；`LDM`/`LDRD` 不对齐时 Linux 是修正还是报 SIGBUS，取决于 `COMPAT_ALIGNMENT_FIXUPS`）要先核实。
  - `MRC p15 c13`（读 TLS）；`DMB`/`DSB`/`ISB`。
  - `BKPT`、`UDF` 产生 SIGTRAP、SIGILL；`SVC` 进入系统调用。
- **VFP 和 NEON**：按"先看兄弟架构已有什么"的原则，不重写语义：
  - 标量 VFP 对应 AArch64 的标量 FP，NEON 对应 AdvSIMD。直接用 `arch/aarch64/advsimd.c` 的语义函数和
    IR 的 v128、`IrSimdCall` 操作（这次刚为 FMLA、按元素运算、定点转换等补齐了宿主快速路径）。
  - 要注意一处差异：AArch32 的 Advanced SIMD 总是用"标准 FPSCR 值"（FZ=1、DN=1、就近舍入），
    不看 FPSCR；VFP 才看 FPSCR。
- **代码同步**：ARM 程序改完代码后调用 `cacheflush`（0xf0002）。它直接接到这次做的 IC IVAU 代码同步
  （`IrCodeSync`，37-ir.md）：32 位 ART 的 JIT 和 V8 用的就是它。

### 3.3 工作量的参照

AArch64 前端：`lift.c` 2210 行，`advsimd.c` 2081 行，`decode.c` 392 行。AArch32 的整数部分要同时覆盖
A32 和 T32 两种编码，条件执行也多一层，估计 4000–6000 行；VFP/NEON 主要是解码，再接到已有的语义上，
估计 2000–3000 行。

## 4. 系统调用：把 compat 层拆成"通用"和"各架构"

`core/syscall_ia32.c` 现在把两件事写在一起：32 位 compat 结构的转换（timespec32、timeval32、iovec、
msghdr/cmsghdr、siginfo、rusage、sigevent、itimerspec、IPC……），以及 i386 特有的东西（表的编号、
packed 的 `stat64`/`flock64`、`socketcall`、`ipc` 多路复用、`CLONE_BACKWARDS`、LDT）。它的目标调用
是 x86-64 的编号（`kernel_x86_64_dispatch`）。

AArch32 不能直接复用这个文件：

1. **目标调用不同**：AArch32 的调用应当落到 AArch64 的调用上（`dispatch_aarch64`）。open 的标志位
   在 ARM 和 x86 上不同（`O_DIRECTORY`、`O_NOFOLLOW`、`O_DIRECT`、`O_LARGEFILE`），交给 x86-64 的
   分派就错了。
2. **ARM EABI 自己的规矩**：
   - 64 位参数放在偶数号寄存器对里（r0/r1、r2/r3），比如 `pread64(fd, buf, count, pad, lo, hi)`。
   - `arm_fadvise64_64` 和 `sync_file_range2` 的参数顺序重排过。
   - `stat64` 的布局和 i386 的不同；`flock64` 不是 packed 的；`epoll_event` 是 16 字节。
   - 没有 `socketcall` 和 `ipc` 多路复用，都是独立调用。
   - `clone` 也是 `CLONE_BACKWARDS`，但 tls 只是一个值，不是 `user_desc`。
   - ARM 私有调用（0x0f0000 起）：`breakpoint`、`cacheflush`、`usr26`、`usr32`、`set_tls`、`get_tls`。

建议的结构与 Linux 一致（`kernel/compat.c`、`fs/compat*.c` 是通用的，`arch/*/` 下才是各自的表）：

- `core/compat/`（或 `core/syscall_compat.c`）：机器无关的 compat 结构和转换函数，加一个
  `CompatAbi` 描述，写明各架构的差异（`stat64` 的写法、64 位参数是否按寄存器对对齐、目标分派和
  它的编号、open 标志的换算）。
- `core/syscall_ia32.c` 只留 i386 的表和 i386 特有的转换；新的 `core/syscall_arm32.c` 是 ARM EABI 的表
  和 ARM 特有的部分。两张表都写"这个编号对应 64 位的哪个调用，用哪个转换函数"。
- **先重构、不改行为**：第一步只把 IA-32 拆成新结构，`ia32*`、`ptrace-views-*`、`ldt` 等现有测试都要
  照旧通过，然后才加 ARM 的表。这样 compat 的结构转换从头到尾只有一份。
- `kernel_siginfo_to_ia32` 改名推广成 `kernel_siginfo_to_compat`（`compat_siginfo` 在各 32 位架构上
  相同）；`execve` 的 4 字节 argv（`KernelTask.compat_call`）、robust list 的 4 字节指针本来就与架构
  无关。

### 4.1 已做：拆开（第 0 步）

- `core/syscall_compat.h`、`core/syscall_compat.c`：通用的一层。
  - `CompatAbi` 描述一个 32 位 ABI：`machine`（自己的，seccomp、`--trace` 用）、`native`（它落到哪个
    机器的调用上）与 `dispatch`（那个机器不带锁、seccomp、跟踪的分派，`kernel_x86_64_dispatch`）、
    `numbers`（共有转换函数要调的本机调用的编号，`COMPAT_NATIVE_CALLS` 一行一个，x86-64 与 AArch64 两列；
    AArch64 没有的 `stat`、`lstat`、`select`、`utimes`、`futimesat` 记 `COMPAT_NO_CALL`，转换函数改调
    `newfstatat`、`pselect6`、`utimensat`，与 Linux 自己的实现一致）、`table`/`names`/`count`（表）、
    `beyond`（表外的编号，留给 ARM 的私有调用）、`stat64_encode`（这个 ABI 的 `struct stat64`）、
    `flock64_packed`（i386 的 24 字节 packed 的，还是 EABI 的 32 字节的）、`pair_aligned`（64 位参数是否
    放在偶数号寄存器对里，`compat_arg64` 按它取）。open 的标志不需要换算：每个 32 位 ABI 都落到标志与它
    相同的本机上（IA-32 → x86-64，ARM → AArch64），这也是 ARM 不能落到 x86-64 的原因。
  - 表项 `CompatEntry`：本机调用的编号（锁类别、`--trace` 的类别、重启方式都取它的）、符号扩展的掩码、
    转换函数（`NULL` 为直接调本机调用）。`kernel_compat_dispatch` 查表、截参数、置
    `KernelTask.compat_call`。
  - 共有的转换函数是 Linux 的 `compat_sys_*`，一个调用一个（`COMPAT_SHARED_CONVERTERS`），参数在
    `CompatCall.a` 里 Linux 的 compat 调用所在的位置；socketcall、ipc 的子调用用的那几个另有带参数的版本
    （`compat_sendmsg`、`compat_ipcctl`……）。本机 `stat` 的布局按 `native` 读（x86-64 的 144 字节、
    AArch64 的 128 字节），IPC 的 `semid64_ds` 按 `native` 决定每个时间后有没有填充字。
  - core 其他地方只问通用的：`kernel_compat_machine`、`kernel_compat_native_machine`、
    `kernel_compat_native_number`、`kernel_compat_syscall_name`（`core/syscall_table.c` 的锁类别、
    `core/trace.c` 的名字、`core/task/sys_signal.c` 的重启）。
- `core/syscall_ia32.c` 只剩 i386 的表和 i386 自己的：packed 的 `stat64`，旧 `mmap`、旧 `select`、`time`、
  `utime`、`waitpid`，`socketcall`、`ipc` 多路复用（含 `ipc_kludge` 和写回地址的 `shmat`），
  `CLONE_BACKWARDS` 的参数对调，线程区，`arch_prctl`，按 i386 方式拆开 64 位参数的 `fadvise64`、
  `fadvise64_64`、`sync_file_range`。
- `kernel_siginfo_to_ia32`/`from_ia32` 改名 `kernel_siginfo_to_compat`/`from_compat`。
- 行为不变：check A、E、X 与 check L 里 IA-32 的那些（`ia32*`、`ldt`、`ptrace-views-*`、`personality`、
  `escape`、`shadow-ia32-android-devices`）照旧通过。

## 5. 进程、信号、调试

- **地址空间**：4 GiB 窗口（`linux_memory_set_ia32` 推广成通用的 32 位窗口）。0xffff0000 是 `[vectors]`
  页，提供 kuser helpers（`__kuser_cmpxchg`、`__kuser_memory_barrier`、`__kuser_get_tls`）：bionic 不用，
  但老的 glibc/静态程序会用，第一步可以先不做，但要写进"没有做的"。
- **信号返回**：arm64 的 compat 进程有一个 `[sigpage]`，放 `mov r7,#NR; svc 0` 形式的返回代码；
  没有 `SA_RESTORER` 时信号处理函数返回到这里。bionic 在 arm 上是否总设 `SA_RESTORER`，要实测再定。
  vDSO 第一步可以不给：没有 `COMPAT_VDSO` 的 arm64 内核也不给，C 库会退回系统调用。
- **信号帧**：`struct sigframe`/`rt_sigframe`，`ucontext` 里有 `sigcontext`（r0–r15、cpsr、
  fault_address 等）和 `VFP_MAGIC` 的 coproc 区（D0–D31、FPSCR）。CPSR 要带 T 位和 IT 状态，
  sigreturn 时恢复它们。
- **ptrace**：`GuestAbi.ptrace_other` 指向 AArch32 视图。`NT_PRSTATUS` 是 18 个 32 位字（r0–r15、cpsr、
  orig_r0），`NT_ARM_VFP` 是 32 个 D 寄存器加 FPSCR。`PTRACE_GETREGS`/`GETVFPREGS` 是 32 位 tracer
  用的旧请求。crash_dump32 要靠这些。
- **快照**：同 IA-32，第一步拒绝（"an AArch32 program runs in the instance"）。T 位和 ITSTATE 是 CPU
  状态的一部分，以后支持快照时一起记下。

## 6. 分步

| 步 | 内容 | 能看到的结果 |
| --- | --- | --- |
| 0 | 拆 compat 层：通用部分加 IA-32 的表，不改行为 | 现有 IA-32 测试全部照旧通过 |
| 1 | ELF 加载、能力位、4 GiB 窗口、`svc` 入口、ARM EABI 表的基本部分；A32/T32 整数指令 | zig 编译的 `arm-linux-musleabihf` 静态 hello，ARM 和 Thumb 各一份，输出与 qemu-arm 一致 |
| 2 | 动态链接、线程（`set_tls`、`clone`）、futex、信号帧、`cacheflush` | busybox（armhf）的常用命令；用 Linux 测试集里的 `park`、`exec_wait`、`spawn` 构建 arm 版，与 qemu 逐行比对 |
| 3 | VFP 和 NEON，接 advsimd 的语义 | `simd` 测试的 arm 版和 qemu 一致；IR 指令对拍（同 check X）扩展到 AArch32 |
| 4 | ptrace 视图、剩下的 compat 调用 | crash_dump32 能抓 32 位进程的栈 |
| 5 | arm64 ReDroid 恢复成 `zygote64_32` | dex2oat 能预编译应用，量冷启动；`armeabi-v7a` 应用能跑 |

## 7. 不确定、要先核实的

- AOT 对冷启动的收益没有量过。建议先用 64only 的 Android 12+ 镜像量出数字，再决定排期。
- bionic 在 arm 上是否总设 `SA_RESTORER`；dex2oat 是否用到 kuser helpers。
- ART 的 32 位代码会用到哪些不常见的 T32 指令（`TBB`/`TBH`、`CBZ`、`UBFX`、`BFI` 等）要实测；先用
  qemu 的 `-d in_asm` 统计 dex2oat 实际执行了哪些指令。
- 32 位 ARM 宿主不在考虑之内：前端只翻译到 IR，不原生执行。
