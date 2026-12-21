# 58. AArch32 程序：AArch64 进程里的 32 位 ARM Linux ABI（调研，未实现）

状态：调研；第 3 节的整数前端已经实现（3.4），还没接进 worker。本文写怎么做、复用什么、分几步。
照 57-ia32.md 的路子来：IA-32 怎么接进 x86-64 进程，AArch32 就怎么接进 AArch64 进程。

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

### 3.4 已经做了的：整数前端（A32 和 T32）

代码在 `arch/aarch32/`（`lift.c` 共用的语义和块循环，`decode_a32.c`、`decode_t32.c` 两种编码，
`guest.c` 的 `aarch32_ir_guest` 和 DSP 辅助函数），编进 `sources.txt` 的 `[ir-aarch64]` 段：AArch64
前端在哪里，它就在哪里。`arch/aarch64` 对它一无所知，只多了状态里的几个字段和保存/加载。

**状态。** `AArch64CpuState` 只加了 AArch64 没有位置的东西：`tpidrro_el0`（TPIDRURO，MRC p15 c13 c0 3；
TPIDRURW 就是 `tpidr_el0`）、`aarch32`（线程在 AArch32 里时为 1）、`ge`（GE[3:0]）、`q`，另有一个保留字。
R0–R12 是 `x[0..12]` 的低半，高半保持 0；SP 是 `x[13]`，LR 是 `x[14]`；NZCV 就是 `n/z/c/v`。T 位和
ITSTATE 没有单独的字段，都在 pc 里（见下）。槽位宏 `AARCH64_SLOT_TPIDRRO/GE/Q`；状态布局变了，
`IR_JIT_SHARE_DISK_VERSION` 从 9 升到 10。

**`GuestContext` 里的样子**（信号帧、快照、调试器用它）：`aarch32` 时 `pstate` 是 arm64 Linux 给 compat
任务的 CPSR：M[4:0] = 0x10（User，带 `PSR_MODE32_BIT`），T 在第 5 位，IT[1:0] 在 26:25、IT[7:2] 在 15:10，
GE 在 19:16，Q 在 27，NZCV 在 31:28；`pc` 是不带 T 位的地址。`aarch64_cpu_state_save` 这样写，
`aarch64_cpu_state_load` 见到第 4 位就切到 AArch32（重新拼出带 T 和 ITSTATE 的键），否则是 AArch64。
`tpidrro_el0` 不在 `GuestContext` 里，留在 CPU 状态。

**入口和块的键。** `aarch32_lift_block(b, key, src, options)`，签名同 `aarch64_lift_block`。键
（`arch/aarch32/lift.h` 的 `aarch32_key`）= 地址 | T（第 0 位，和交互工作地址一样）| ITSTATE << 32
（只在 Thumb、且下一条在 IT 块里时非 0）。按 pc 记块的 JIT 因此自然把 ARM 块、Thumb 块、IT 块中间
开始的块分开，块可以停在 IT 块中间，信号也能精确地打断在 IT 块里（指令的 `insn_pc` 就是它的键）。
块读写 64 位槽里的 32 位值，出口的 pc 都是带 T（和 ITSTATE）的键。`b->compat = 1`；`ranges` 是真实地址。

**条件执行。** 只写寄存器和标志的指令用 select（新值、旧值）；访存、间接跳转、系统指令在开头
`EXIT_IF(!cond)` 跳到下一条的键；条件 B 用 `ir_term_branch`。A32 的 cond 字段和 T32 的 IT 块走同一套。

**覆盖的指令**（用户态整数部分）：带移位器和进位输出的全部数据处理（含 RRX、按寄存器移位、写 PC 的
ALU 指令和交互工作）、ADC/SBC/RSC；MUL/MLA/MLS/UMULL/SMULL/UMLAL/SMLAL/UMAAL；SMULxy/SMLAxy/SMULWy/
SMLAWy/SMLALxy/SMUAD/SMUSD/SMLAD/SMLSD/SMLALD/SMLSLD/SMMUL/SMMLA/SMMLS（含 R）；SDIV/UDIV（除以 0 得 0，
如 Linux 所设）；CLZ/RBIT/REV/REV16/REVSH；UBFX/SBFX/BFI/BFC；UXT*/SXT*（含 A 和 16 形式）、PKHBT/PKHTB；
SSAT/USAT/SSAT16/USAT16、QADD/QSUB/QDADD/QDSUB（Q）；并行加减六族（S/Q/SH/U/UQ/UH × ADD16/ASX/SAX/
SUB16/ADD8/SUB8，GE）、SEL、USAD8/USADA8（这些在纯函数辅助 `aarch32_dsp` 里，结果 | GE<<32 | Q<<36）；
MOVW/MOVT；全部寻址方式的 LDR/STR（B/H/SB/SH/D；LDRT 等非特权形式在 EL0 与普通形式相同）、LDM/STM 四种、PUSH/POP（含 PC 和交互
工作）；LDREX/STREX（B/H/D）、LDA/STL/LDAEX/STLEX、CLREX——复用 AArch64 的独占监视器（同一组槽，
STREX 用 CMPXCHG）；B/BL/BX/BLX（立即数和寄存器）、CBZ/CBNZ、TBB/TBH、IT；读 PC（A32 +8，T32 +4，
ADR/LDR 字面量等按 ARM ARM 取 Align(PC,4)）；MRS/MSR APSR；DMB/DSB/ISB 以及 CP15 的三个屏障；
SVC；BKPT/UDF；MRC/MCR p15 c13 c0 2/3；NOP、YIELD 等提示，PLD/PLI。

**出口。** SVC 和 AArch64 的一样作为系统调用离开块，pc 是它后面那条的键。DSB/ISB 照 `IrGuest.code_sync_offset`
的协议：`sync_hi` 非 0 时离开块到下一条（`cacheflush` 调用要像 IC IVAU 一样扩大 `sync_nlo/sync_hi`，
这在系统调用那边做）。BKPT 是 `IR_TRAP_BREAKPOINT`，pc 是下一条的键（同 BRK）；UDF 和未定义的编码是
`IR_TRAP_ILLEGAL`，info 是编码。LDRD/LDM 用 `IR_MEM_ALIGNED` 的 32 位访问；STRD/STM 先查地址低两位，
不对齐时 `IR_TRAP_GENERAL`。跳到第 1 位为 1 的 A32 地址（BX）也是 `IR_TRAP_GENERAL`（PC 对齐错误）：
引擎要把两者都报成 SIGBUS（BUS_ADRALN），和 qemu-arm 一致。

**没做的。**
- VFP 和 Advanced SIMD（含其载入/存储和 VMRS/VMSR）现在一律 `IR_TRAP_UNIMPLEMENTED`（客户看到 SIGILL）。
  第 3 步接 `advsimd.c`。
- kuser helpers（0xffff0fa0 等）：属于内存布局和系统调用一侧；`MRRC` 读 CNTVCT 也还是 SIGILL。
- SETEND（大端数据）、CPS 等特权编码是未定义。
- STREX 不论监视器是否打开都做一次 CMPXCHG 访问（与 AArch64 的 STXR 一样）：监视器关着、地址又不可写时
  会报 SEGV，而 qemu 先看监视器。架构允许两种行为。
- 块不可重定位（`relocatable = 0`）；没有 superblock、`stop_at_call`。
- 还没接进 worker（ELF 加载、`svc` 入口、信号帧在第 4、5 节）；arm64 宿主的 IR JIT（`emit_aarch64.c`）
  和 WebAssembly 没跑过 AArch32 块。

**测试**（check X，`tests/arch/aarch32/`，`sh tests/arch/run.sh aarch32`）。神谕是 qemu-arm（`-cpu max`）：
`a32_oracle.c` 由 zig 编成 `arm-linux-musleabihf` 静态程序，把每个用例的代码页、数据页、寄存器和 APSR
装好，经入口桩跳进片段（ARM 或 Thumb），片段末尾的桩保存寄存器、APSR 和数据页；信号记下帧里的寄存器。
`test_a32_diff.c` 生成同一批用例：手挑的（读 PC、TLS、RRX、屏障、UDF、BKPT、VFP/NEON 陷阱、缺页、
LDRD 不对齐、跳到不对齐的 A32 地址、IT 块中间缺页、MRS/MSR）加上按指令族随机生成的编码（随机寄存器、
特殊值、NZCV/Q/GE、条件、IT 块、内存基址、分支和交互工作、独占、TBB/TBH、CBZ），每个用例经
`aarch32_lift_block` 跑四遍：IR 解释器（优化和不优化）、x86-64 IR JIT、每块一条指令（块从 IT 块中间开始）；
比较 r0–r14、NZCV/Q/GE、数据页，或信号、信号的 pc、T 和 IT。另有不经 qemu 的出口检查（SVC 是系统调用、
IT 块里的 SVC、ISB 的代码同步、块停在 IT 中间时键里的 ITSTATE、`GuestContext` 里 CPSR 的保存和加载）。qemu-arm 或 zig 不在时说 SKIPPED。
片段把地址算到 qemu 自己映射的地方（它的程序、栈）时，这里缺页而 qemu 不缺：这样的运行记为"不确定"，
不算失败（qemu 的 /proc/self/maps 由神谕在最后写出）。

结果：默认（种子 0x41334132，400 轮）10817 个用例、43268 次比较、0 处不一致，3 秒多；另用种子 1–23、
每个 800 轮（每个约 21600 个用例）跑过，全部 0 处不一致，每个种子 0–12 次"不确定"。
变异检查（每次改 `lift.c` 一处再跑默认的测试）：LSL #imm 的进位取错一位 → 160 处不一致；A32 读 PC 改成
+4 → 580 处；ROR #imm 的进位取第 0 位 → 64 处；ITSTATE 不前进 → 出口检查失败。

和 qemu 对齐时修掉的不是前端的错，而是测试的：qemu 把"应为 0"字段不为 0 的编码（MOV/MVN 的 Rn、比较的
Rd、SMULxy 的 Ra、扩展指令的第 9:8 位）当作未定义，生成器只生成合法的编码。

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
| 3 | VFP 和 NEON，接 advsimd 的语义 | `simd` 测试的 arm 版和 qemu 一致；`tests/arch/aarch32/test_a32_diff.c`（已有，整数部分）扩展到 VFP/NEON |
| 4 | ptrace 视图、剩下的 compat 调用 | crash_dump32 能抓 32 位进程的栈 |
| 5 | arm64 ReDroid 恢复成 `zygote64_32` | dex2oat 能预编译应用，量冷启动；`armeabi-v7a` 应用能跑 |

## 7. 不确定、要先核实的

- AOT 对冷启动的收益没有量过。建议先用 64only 的 Android 12+ 镜像量出数字，再决定排期。
- bionic 在 arm 上是否总设 `SA_RESTORER`；dex2oat 是否用到 kuser helpers。
- ART 的 32 位代码会用到哪些不常见的 T32 指令（`TBB`/`TBH`、`CBZ`、`UBFX`、`BFI` 等）要实测；先用
  qemu 的 `-d in_asm` 统计 dex2oat 实际执行了哪些指令。
- 32 位 ARM 宿主不在考虑之内：前端只翻译到 IR，不原生执行。
