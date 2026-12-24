# 58. AArch32 程序：AArch64 进程里的 32 位 ARM Linux ABI

状态：各宿主共用一个前端、一层系统调用、一种 ABI。Linux x86-64、Linux AArch64（4 KiB 页的宿主）、Windows x64
（只在 wine 下跑过）和 WebAssembly 能运行 ARM 程序；Windows ARM64、macOS 的两个切片和 iOS **只编译过**（第 8 节）。
已做的有 compat 层的拆分（4.1 节）、ARM EABI 的系统调用表（4.2 节）、A32/T32 的整数前端（3.4 节）、
ABI 层与信号帧（5.1 节）、接进 worker（5.2 节、第 8 节），以及 VFP、NEON、ARMv8 的 AArch32 加密
指令和 CRC32（3.5 节）：ARM 和 Thumb 的静态程序，软浮点和 armhf（硬浮点、NEON）都跑起来，输出与 qemu-arm
一致（check L）；Alpine armhf 的动态 busybox 和 apk 能跑（5.3 节）；arm64 ReDroid 带着 32 位 zygote
（`zygote64_32`）开机（5.4 节）。照 57-ia32.md 的路子来：IA-32 怎么接进
x86-64 进程，AArch32 就怎么接进 AArch64 进程。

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
| 4 GiB 地址窗口 | `linux_memory_set_compat32` | 同样的窗口；顶端另有 vectors 页（kuser helpers，0xffff0000）和 sigpage | 推广成通用的 32 位窗口，宿主原语不变 |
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
SVC；BKPT/UDF；MRC/MCR p15 c13 c0 2/3，读 CNTVCT（MRRC）和 CNTFRQ；NOP、YIELD 等提示，PLD/PLI。

**出口。** SVC 和 AArch64 的一样作为系统调用离开块，pc 是它后面那条的键。DSB/ISB 照 `IrGuest.code_sync_offset`
的协议：`sync_hi` 非 0 时离开块到下一条（`cacheflush` 调用要像 IC IVAU 一样扩大 `sync_nlo/sync_hi`，
这在系统调用那边做）。BKPT 是 `IR_TRAP_BREAKPOINT`，pc 是下一条的键（同 BRK）；UDF 和未定义的编码是
`IR_TRAP_ILLEGAL`，info 是编码；其中 `e7f001f0`、`de01`、`f7f0a000` 是 Linux 认作断点的三条，是
`IR_TRAP_BREAKPOINT`（SIGTRAP）。LDRD/LDM 用 `IR_MEM_ALIGNED` 的 32 位访问；STRD/STM 先查地址低两位，
不对齐时 `IR_TRAP_GENERAL`。跳到第 1 位为 1 的 A32 地址（BX）也是 `IR_TRAP_GENERAL`（PC 对齐错误）：
引擎要把两者都报成 SIGBUS（BUS_ADRALN），和 qemu-arm 一致。

**没做的。**
- VFP 和 Advanced SIMD 在第 3 步做了（3.5 节）。
- SETEND（大端数据）、CPS 等特权编码是未定义。
- STREX 不论监视器是否打开都做一次 CMPXCHG 访问（与 AArch64 的 STXR 一样）：监视器关着、地址又不可写时
  会报 SEGV，而 qemu 先看监视器。架构允许两种行为。
- 块可搬动，按文件和偏移找（30-persistent-translations.md 14.10 节）；没有 superblock、`stop_at_call`。

**测试**（check X，`tests/arch/aarch32/`，`sh tests/arch/run.sh aarch32`）。神谕是 qemu-arm（`-cpu max`）：
`a32_oracle.c` 由 zig 编成 `arm-linux-musleabihf` 静态程序，把每个用例的代码页、数据页、寄存器和 APSR
装好，经入口桩跳进片段（ARM 或 Thumb），片段末尾的桩保存寄存器、APSR 和数据页；信号记下帧里的寄存器。
`test_a32_diff.c` 生成同一批用例：手挑的（读 PC、TLS、RRX、屏障、UDF、BKPT、缺页、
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

### 3.5 已做：VFP、Advanced SIMD、加密指令和 CRC32（第 3 步）

`arch/aarch32/vfp.c`（协处理器 10、11：VFP 运算、传送、VMRS/VMSR、VLDR/VSTR/VLDM/VSTM）、
`arch/aarch32/neon.c`（Advanced SIMD 的数据处理和元素/结构载入存储），A32 和 T32 都走它们：T32 的字先换成
A32 的字（NEON 数据处理 `0xf2000000 | hw1 第 12 位 << 24 | (hw1 & 0xff) << 16 | hw2`，NEON 载入存储
`0xf4000000 | (hw1 & 0xff) << 16 | hw2`，VFP 就是 `hw1 << 16 | hw2`），条件和 IT 照整数前端。

**不另写语义。** 3.1 节的映射下，一条 AArch32 指令就是一个或几个 AArch64 字：
- VFP 的运算把操作数（S 是 D0–D15 的 32 位元素，S32 以上照 qemu 是 D16 的低字；D 是 V(n) 的一半）放进
  临时寄存器 V16–V20，让 `aarch64_helper_fp_op`（`advsimd.c` 的标量浮点，看 FPCR，FPCR 就存着 FPSCR 的
  控制位）执行对应的 AArch64 字，再把结果放回去；搬动、VABS/VNEG/VSEL 这类只动位的是 IR。这个调用
  在 x86-64 宿主上由发射器在守卫下换成宿主的标量指令（`simd_call` 把字原样交给 AArch64 的描述，
  56-host-emit.md 第 7 节"标量浮点"；比较、取反和半精度转换仍是调用）。
- NEON 的运算是 AdvSIMD 的字，Q 操作数就地用 V(n)，D 操作数先放进临时寄存器；经 `AARCH32_HELPER_NEON`
  执行：它把 FPCR 换成"标准 FPSCR 值"（FZ、DN、就近舍入，保留 AHP 和 FZ16）跑 `aarch64_advsimd_exec`，
  再换回来，所以 NEON 不看 FPSCR 的控制位，累积标志照常记下。
- VCVT 的定点和取整形式（VCVT{A,N,P,M}、VCVTR、定点转浮点）经 `AARCH32_HELPER_VCVT`，用 `advsimd.c` 新导出
  的值接口 `aarch64_fp_to_fixed`/`aarch64_fixed_to_fp`（多了舍入参数：小于 4 是指定的舍入，否则看 FPCR）。
- VLD1–4/VST1–4 的三种形式（多个结构、复制到所有元素、单个元素）用 `arch/aarch64/lift.c` 从 LDn/STn 里
  抽出来的 `aarch64_lift_struct_multiple`/`_replicate`/`_lane`：寄存器表由调用者给（AArch32 给 D 寄存器的
  槽，可以不连续地绕回 D0），AArch64 的 LDn/STn 现在也走它们。对齐提示先查，查过再访问，最后写回 Rn。
- 加密（AESE/AESD/AESMC/AESIMC、SHA1C/P/M/SU0/H/SU1、SHA256H/H2/SU0/SU1、VMULL.P64）就是 AdvSIMD 的
  加密字；CRC32/CRC32C（A32 和 T32）用 `aarch64_helper_crc32`。
- `advsimd.c` 补了 FPCR.AHP（替代半精度：指数 31 是正规数；NaN 转成带号的 0、无穷转成 sign|0x7fff，都报
  IOC；溢出得最大值、只报 IOC），AArch64 的 FCVT 也因此对了。

**和 qemu-arm 对齐时找到的规则**（都照架构手册核过）：
- AArch32 的 VRECPS/VRSQRTS 不是融合的（FPRecipStep/FPRSqrtStep：乘积先舍入，inf×0 得 +0），和 AArch64
  的 FRECPS 不同，所以单独算（`neon_step`）；NEON 的 VMLA/VMLS 也是乘、加分开舍入。
- VFP 的定点转浮点按就近舍入（`FixedToFP(..., FPRounding_TIEEVEN)`），不看 FPSCR；整数转浮点看 FPSCR。
- 条件不成立时，未定义的编码也不报（qemu 先看条件再解码），`a32_undefined`/`a32_unimplemented` 因此
  先跳过条件不成立的情况，整数部分一样。
- A32 的 `1111 0100 x001` 是未分配的内存提示，当 NOP。
- 64 位 VMOV 到两个核心寄存器而 Rt==Rt2 时得 Rt2 的值。VTRN/VUZP/VZIP 的 Dd==Dm 架构上是 UNKNOWN：这里
  给 Dd 的那一份（先写 Dm），D 形式与 qemu 相同；Q 形式 32 位元素 qemu 是两两交换，生成器不生成 Dd==Dm。
- FPSCR 读出来是 `(FPSR & 0xf800009f) | (FPCR & 0x07ff0000)`，与 5.1 节信号帧里的一致。

**能力位**（5.2 节）：`AT_HWCAP` 加上 VFP、NEON、VFPv3、VFPv4、VFPD32；`AT_HWCAP2` 是 AES、PMULL、SHA1、
SHA2、CRC32（0x1f）。`cross_aarch64_auxv` 把 `aarch32_hwcap2()` 也传下去。翻译的磁盘缓存版本升到 11。

**测试。**
- check X（`tests/arch/aarch32/`）：用例多了 D0–D31 和 FPSCR。入口桩 `vldmia` 装好 32 个 D 寄存器、
  `vmsr` 装好 FPSCR，末尾的桩存回来；神谕的信号处理函数从帧的 `uc_regspace` 找 VFP 记录取 D 和 FPSCR。
  生成器：VFP 的每类编码（数据处理，偏向 opc1 为 1x11 的两寄存器形式；ARMv8 的 VSEL/VMAXNM/VRINT/VCVT
  {A,N,P,M}；各种传送；载入存储）、NEON 的整个数据处理空间、NEON 的载入存储（随机的基址、对齐、写回、
  Rm）、CRC32；输入有特殊值（±0、无穷、各种 NaN、非正规数、整数边界）也有随机位；FPSCR 随机取 RMode、
  FZ、DN、AHP、FZ16 和累积标志。`A32_DIFF_WORDS="a:XXXXXXXX t:XXXXXXXX"` 只跑给的字，查错用。以 PC 为基址
  的 VFP 访问只生成载入：在 qemu 里，存到 PC 附近会盖掉末尾的桩，qemu 接着执行这些数据（曾因此跑出一个真的
  setuid，神谕最后写不了 maps 文件），这里则记为"存到代码"的不确定；改了之后不确定的运行从 20 次降到 0。
  结果：默认 18817 个用例、75268 次比较、0 处不一致、0 次不确定；种子 1–8、各 1200 轮（每个 56417 个用例）
  0 处不一致，每个 0–12 次不确定。
- check L：`tests/linux/cross_aarch32.c` 另以 `-target arm-linux-musleabihf -mcpu=cortex_a53`（硬浮点、NEON）
  编 ARM 和 Thumb 两份（`irjit-aarch32-hf-arm`、`irjit-aarch32-hf-thumb`），多一节浮点和 NEON：能力位、
  libm、舍入模式、fenv 的标志、strtod、处理函数前后的 VFP 状态和帧里的 VFP 记录、NEON 的内建函数（VLD3/4、
  VST4、按元素、VTBL/VTBX、饱和、窄化、宽化、VEXT/VZIP/VUZP/VTRN、倒数估计和步进、VFMA、定点转换、
  VCVTN/VRINTA/VMAXNM、半精度、比较、多项式乘法、VMULL.P64、AES、SHA1、SHA256、CRC32）。输出与 qemu-arm
  逐行一致；`irjit-aarch64-simd` 照旧通过（LDn/STn 的重构和 AHP）。
- 变异检查（改一处再跑 check X 默认的测试）：VFP 整数转浮点不看 FPSCR 的舍入 → 12 处不一致（生成器
  原先几乎碰不到两寄存器形式，0 处；加了偏向才有）；VDUP（标量）丢掉元素号的最高位 → 4 处；VLDn 单个
  16 位元素的元素号取 0 → 476 处（都在生成器最后的样子上量的）。

**没做的。**
- FP16 的运算（ARMv8.2 的 VFP/NEON 半精度算术）、RDM（VQRDMLAH/VQRDMLSH）、BF16、VJCVT、VMOVX/VINS、
  点积和 FHM：这颗 CPU 不报这些能力位，编码是 SIGILL（生成器跳过它们，因为 qemu `-cpu max` 有）。
- VFP 短向量（FPSCR 的 Len/Stride）：ARMv8 没有；Len/Stride 写进去照 qemu 留着，运算仍按标量做。
- 有负数小数位的定点 VCVT（UNPREDICTABLE）在这里是未定义，qemu 会算出一个值；生成器不生成。
- 32 字节的对齐提示：我们查 32 字节，qemu 只查 16 字节（qemu 的局限），生成器避开地址模 32 为 16 的情形。
- 随机对照只在 x86-64 宿主上做（IR 解释器和 x86-64 IR JIT）；wasm 编码器和 AArch64 的 IR JIT 由第 8 节的
  程序执行。没有在真实的 ARM CPU 上跑过。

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
- `core/syscall_ia32.c` 只留 i386 的表和 i386 特有的转换；新的 `core/syscall_aarch32.c` 是 ARM EABI 的表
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

### 4.2 已做：ARM EABI 的表（`core/syscall_aarch32.c`）

- `GuestMachine` 加 `GUEST_AARCH32 = 40`（`EM_ARM`）。入口 `linux_aarch32_syscall`（`core/guest.h`）：
  `GuestSyscall.number` 是 r7 原样（含 0x0f0000 起的私有调用），参数是 r0..r5 零扩展；`run_any(GUEST_AARCH32,
  kernel_aarch32_dispatch)`，锁类别、`--trace` 的类别和重启方式都取它所落到的 AArch64 调用
  （`core/syscall_table.c` 经 `kernel_compat_native_number`）。seccomp 的 arch 是 `AUDIT_ARCH_ARM`
  （0x40000028），TRAP 和 syscall user dispatch 回滚的是 r0（同 arm64 的 `syscall_rollback`）；ptrace 的
  `PTRACE_EVENT_EXIT` 认 ARM 的 exit（1）和 exit_group（248）；robust list、`PTRACE_PEEKUSER` 的字宽对
  每个 compat ABI 都是 4；快照拒绝 AArch32 程序。
- `kernel_compat_aarch32`：`native` 是 AArch64，`dispatch` 是 `kernel_aarch64_dispatch`（`dispatch_aarch64`
  不带锁的那层），`numbers` 是 `compat_native_aarch64`，`pair_aligned = 1`，`flock64_packed = 0`，
  `stat64_encode` 写 ARM 的 104 字节 `struct stat64`（`arch/arm/include/uapi/asm/stat.h`：`__st_ino`
  在 12，`st_size` 在 48，`st_blocks` 在 64，`st_ino` 在 96，填充清零），`beyond` 是私有调用。
- 表按 `arch/arm/tools/syscall.tbl` 的 EABI 编号（zig 带的 `arm-linux-any/asm/unistd-eabi.h`）逐个写到
  asm-generic 的编号上；IA-32 表里有的同名调用沿用它的符号扩展掩码和共有转换函数。ARM 自己的：
  - asm-generic 没有、ARM 保留的路径调用由 `*at` 调用拼出：`open`、`creat`、`link`、`unlink`、`mknod`、
    `chmod`、`access`、`rename`、`mkdir`、`rmdir`、`symlink`、`readlink`、`chown32`、`lchown32`；`dup2`
    （同一个描述符时用 `fcntl(F_GETFD)` 查它开着）、`pipe`、`poll`（`ppoll`，毫秒换 timespec）、
    `epoll_create`、`epoll_wait`（`epoll_pwait`；EABI 的 `epoll_event` 与 AArch64 的一样是 16 字节）、
    `signalfd`、`eventfd`、`inotify_init`、`fork`/`vfork`（`clone`）、`pause`（当前掩码的
    `rt_sigsuspend`）、`getpgrp`、`nice`（`getpriority`/`setpriority`，EACCES 换 EPERM）、`send`/`recv`。
  - arm64 `sys32.c` 的参数顺序：`arm_fadvise64_64(fd, advice, offset, len)`、
    `sync_file_range2(fd, flags, offset, nbytes)`；`statfs64`/`fstatfs64` 的大小 88 当 84 收。
  - 64 位参数在偶数寄存器对里：`pread64`、`pwrite64`、`truncate64`、`ftruncate64`、`readahead`、
    `fallocate` 经共有转换函数的 `compat_arg64`；`preadv`/`pwritev`、`_llseek` 是拆开的两个字，不对齐。
  - `mmap2` 的偏移以 4096 字节为单位；`fcntl64` 的 `struct flock64` 是 32 字节的自然对齐布局。
  - 没有 `socketcall`、`ipc`、旧 `mmap`、旧 `select`、`time` 这些 OABI 调用；socket 与 SysV IPC 各有编号
    （`semop` 直接是 AArch64 的）。`clone` 是 `CLONE_BACKWARDS`，与 AArch64 的参数顺序相同，原样转。
  - 信号：`sigaction`/`rt_sigaction`/`sigaltstack`/`sigsuspend`（`OLD_SIGSUSPEND3`）等用共有的转换函数，
    ARM 的 `old_sigaction`、`compat_sigaction` 与 i386 的相同。
  - 时间：32 位 timespec 的调用走共有转换函数；`clock_gettime64` 一族（403 起）直接是 AArch64 的调用。
- 私有调用（`beyond`）：`cacheflush`（0x0f0002）与 `set_tls`（0x0f0005），同 arm64 的
  `compat_arm_syscall`；`breakpoint`、`usr26`、`usr32`、`get_tls` 在 arm64 上是 ENOSYS，这里也是。
  - `cacheflush(start, end, flags)`：`end < start` 或 `flags` 非 0 为 EINVAL；区间里有一个字节没映射或不
    可读为 EFAULT；否则调 `exec_code_sync`（`ExecHooks.code_sync`，新加的可选钩子，没有时退回
    `invalidate`）。**要 worker 接上的**：AArch32 的执行后端把 `code_sync` 接到 IR 的代码同步
    （`arch/ir/ir_cache.h` 的 `IrCodeSync`、`ir_code_sync_note`），同 AArch64 的 `ic ivau`。锁类别取 msync
    的（读 mm）。
  - `set_tls(value)`：调 `HostTask.thread_bases`，与 x86 的 `arch_prctl` 同一个钩子：线程自己的 TLS
    寄存器，AArch32 线程是 TPIDRURO（`AArch64CpuState.tpidrro_el0`，`mrc p15, 0, Rt, c13, c0, 3`
    读它）；没有这个钩子时 set_tls 是 ENOSYS。带 `CLONE_SETTLS` 的 AArch32 clone 也要把 tls 放进子线程的
    TPIDRRO_EL0 而不是 TPIDR_EL0（arm64 的 `copy_thread` 对 compat 任务如此），这在 worker 的 clone 里做。
  - `sigreturn`/`rt_sigreturn` 走 `kernel_sigreturn_legacy`/`kernel_sigreturn`，即 `GuestAbi` 的
    `signal_frame_pop_legacy`/`signal_frame_pop`。**要 ABI 层给的**：ARM 的 `GuestAbi`（`machine =
    GUEST_AARCH32`）的信号帧压入与弹出（第 5 节）；在它之前这两个调用没有帧可弹。
- 检查：`tests/core/test_syscall_aarch32.c`（check E，AddressSanitizer 与 UBSan 下）。没有 AArch32 执行器，
  调用是合成的 `GuestSyscall`：经 ARM 的表、用记录器代替 AArch64 的调用（`CompatAbi.dispatch`），逐个核对
  落到的 AArch64 调用和参数（寄存器对的 64 位参数、`arm_fadvise64_64` 和 `sync_file_range2` 的顺序、
  `mmap2`、`clone`、`poll`、`dup2`、`nice`、socket 与 IPC 的直接调用、`clock_gettime64`），以及 `stat64`
  的每个字段偏移、`statfs64` 的 84/88、`fcntl64` 的 32 字节 `flock64`；再经 `linux_aarch32_syscall`
  本身：`set_tls` 到钩子（没有钩子时 ENOSYS）、`cacheflush` 到 `code_sync`（EINVAL、EFAULT、退回
  `invalidate`）、其他私有调用与表外编号的 ENOSYS、锁类别。期望值取自 Linux 的 ARM 头文件与 arm64 的
  `sys32.c`、`sys_compat.c`（测试里逐处注明）。把 `pair_aligned` 改成 0，这个测试会失败。

没有做的：

- 0x0f0800 以上的私有调用在 arm64 上是 SIGILL，这里是 ENOSYS。
- 16 位 uid/gid 的调用（`getuid`、`chown`、`setresuid` 等，ARM 的 16、23、24……）没有接，是 ENOSYS：
  bionic 和 musl 都用 `*32` 的版本。`mq_*` 没有接（`compat_mq_attr` 要转换，IA-32 也没有）。
  `ustat`、`adjtimex`、`clock_adjtime`、`io_*`、`kexec`、`bpf`、`fanotify`、`*_module`、keyring、新挂载
  API、landlock、`futex_waitv` 等 AArch64 的表也没有的，照旧 ENOSYS。
- `sync`、`sync_file_range`、`acct`、`vmsplice`、`sched_rr_get_interval`、`execveat`、`syncfs`、`setns`、
  `kcmp`、`vhangup`、`pivot_root`、`sethostname`、`setdomainname`、`swapon`/`swapoff` 已在表里，落到
  AArch64 的编号上，但 `dispatch_aarch64` 还没有它们，所以是 ENOSYS，同 AArch64 程序。
- `ptrace` 直接是 AArch64 的 `ptrace`：ARM 的 `PTRACE_GETREGS`、`GETVFPREGS` 等 32 位请求（arm64 的
  `compat_arm_ptrace`）要等第 5 节的 ptrace 视图。`ioctl` 与 IA-32 一样原样转，没有逐个 ioctl 的 compat 转换。
- 旧 `stat`/`lstat`/`fstat`（106–108）用共有的 `compat_stat` 写法，32 位的 `st_dev`；arm64 的
  `compat_stat` 的 `st_dev` 只有 16 位，设备号大于 0xffff 时两者不同（C 库都用 `stat64`/`fstatat64`）。
- `--record` 把 ARM 的调用记成 x86 的（`REC_LINUX_X86`，IA-32 也是），记录格式还没有 AArch32。
- `poll` 被信号打断后按 `ppoll` 的方式重启（`ERESTARTNOHAND`），Linux 的 `poll` 用 restart block 记住剩余时间。

表的编号与转换逐条对照了 Linux 的头文件，
程序的输出与 qemu-arm 对过（5.2 节、第 8 节），没有和真机对拍。

## 5. 进程、信号、调试

- **地址空间**：4 GiB 窗口（`linux_memory_set_compat32` 推广成通用的 32 位窗口）。0xffff0000 是 `[vectors]`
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

### 5.1 已做：ABI 层（`abi/aarch64/aarch32.c`，`guest_abi_aarch32`）

- **寄存器**：用 AArch64 的 `GuestContext`，同 arm64 Linux 的 compat `pt_regs`：r0–r14 是 x0–x14 的低半，
  pc 不带 Thumb 位，`pstate` 是 AArch32 的 CPSR（M[4] 置位、USR 模式 0x10、T、IT、GE、Q、NZCV）。前端的
  状态存取（`aarch64_cpu_state_save`/`load`）按同样的约定写和读。
- **系统调用**：结果在 r0（零扩展的 32 位）；重启时 pc 退回 SVC 的长度，Thumb 2 字节、ARM 4 字节，r0 换回
  `orig_x0`，r7 不动；重启的种类按它所运行的 AArch64 调用问 AArch64 的 ABI（core 先换编号，
  `kernel_compat_native_number`）。
- **信号帧**（`arch/arm64/kernel/signal32.c`）：带 `SA_SIGINFO` 的是 `compat_rt_sigframe`（siginfo 128 字节、
  ucontext 744 字节、retcode，共 880），否则是 `compat_sigframe`（752，`uc_flags` 为 `0x5ac3c35a`）；帧 8 字节
  对齐。`uc_regspace` 先是 288 字节的 VFP 记录（`VFP_MAGIC`，D(2n)/D(2n+1) 是 V(n) 的两半，FPSCR 由 FPSR 的
  状态位和 FPCR 的控制位合成，FPEXC 为 EN），后跟 0 结束。处理函数从自己的指令集（地址的第 0 位）开始，
  IT 清零，标志字节（NZCV、Q、IT[1:0]、J）清零。没有 `SA_RESTORER` 时返回到向量页 0x500 处（core 的
  `KernelProcess.vdso_sigreturn`）的第 0、2（Thumb）、3、5（Thumb）字，按 `compat_setup_return` 的
  `idx`。sigreturn 要求 sp 8 字节对齐；VFP 记录坏了是 EFAULT（进程得 SIGSEGV）；CPSR 只取用户可写的位，
  模式总是 AArch32 的 USR（`valid_user_regs`）。`error_code` 是故障的 ESR，`fault_address` 在 SIGILL、
  SIGTRAP、SIGBUS、SIGFPE、SIGSEGV 时取 si_addr（Linux 取线程上次故障的地址，这里没有另存）。
- **ptrace 视图**：`NT_PRSTATUS` 18 个字（r0–r15、cpsr、orig_r0）；浮点是 `NT_ARM_VFP` 的 260 字节
  （D0–D31、FPSCR）。core 还没有 `NT_ARM_VFP` 这个名字，暂时用它回答 `NT_PRFPREG`（compat 任务在 Linux
  上没有 `NT_PRFPREG`）；`PTRACE_GETREGS`/`GETVFPREGS` 等 32 位 tracer 的旧请求还没做。
- **快照**：`context_encode` 为空，core 拒绝给 AArch32 程序做快照。
- **测试**：`tests/core/test_signal_aarch32.c`（check E）：ARM 代码里被打断的 read 带 SA_RESTART 重启、
  Thumb 处理函数的入口状态、帧里每个字段的位置、VFP 记录、sigreturn 复原整个 CPSR 和向量、sigpage 四个
  返回入口、Thumb 的 SVC 退回 2 字节、伪造特权 CPSR 被压回 USR、坏的 VFP 记录与不对齐的 sp 得 SIGSEGV。
  改坏 Thumb 返回地址的第 0 位，测试失败。没有 AArch32 程序真正跑过这些帧，也没有和 qemu 比对过。

### 5.2 已做：接进 Linux x86-64 worker

AArch32 程序跑在 AArch64 的路上（`worker/cross_aarch64_elf.c`，IR JIT），进程仍是 `GUEST_AARCH64`，ABI 是
`guest_abi_aarch32`；哪个前端由线程的状态决定（`AArch64CpuState.aarch32`），翻译的共享键带 `GUEST_AARCH32`，
不和 AArch64 的混。

- **认程序**：`KernelProcess.compat` 由 IA-32 一个标志改成位集（`KERNEL_COMPAT_I386`、`KERNEL_COMPAT_AARCH32`，
  `kernel_compat_bit`），fork 继承。`kernel_program_machine` 对位集里有的 compat 机器返回文件本身的机器；
  `elf.c` 认 `ELFCLASS32` 的 `EM_ARM`，要求 EABI 版本非零（老 ABI 不认）。worker 的
  `detect_and_configure_guest_arch` 给每个进程开 `KERNEL_COMPAT_AARCH32`：AArch64 进程里 execve 一个 ARM 程序，
  和 arm64 Linux 一样直接跑。
- **地址空间**：`linux_memory_set_compat32` 由 IA-32 专用改成按 `TASK_SIZE` 收窄（IA-32 是 `0xffffe000`，
  ARM 是 4 GiB，`GUEST_AARCH32_TASK_SIZE`），栈在 4 GiB 顶上，mmap 从栈下 128 MiB 往下放。
- **辅助向量**：指针 4 字节；`AT_HWCAP` 是前端执行得了的 compat 能力位（`aarch32_hwcap`：HALF、THUMB、
  FAST_MULT、EDSP、TLS、IDIVA、IDIVT、LPAE，即 arm64 的 `COMPAT_ELF_HWCAP_DEFAULT`，加上第 3 步的 VFP、
  NEON、VFPv3、VFPv4、VFPD32），`AT_HWCAP2` 是 AES、PMULL、SHA1、SHA2、CRC32（`aarch32_hwcap2`，3.5 节），
  `AT_PLATFORM` 是 `v8l`；没有 `AT_SYSINFO_EHDR`（arm64 不给 compat 进程 vDSO）。
  决定在 `cross_aarch64_auxv`，配置进程和 `show_cpu` 都走它。`/proc/cpuinfo` 仍是 AArch64 的（Linux 对
  compat 读者会改写 Features 行，没做）。
- **信号返回的代码**：六个字：ARM 的 sigreturn、Thumb 的
  sigreturn、ARM 的 rt_sigreturn、Thumb 的 rt_sigreturn（`arch/arm64/kernel/sigreturn32.S`），在向量页
  （5.3 节）的 0x500 处，不另占一页；`vdso_sigreturn` 指向它，帧选哪个字由 ABI 决定（5.1 节）。
- **起点**：入口地址第 0 位定 ARM 或 Thumb，r13 是栈；`AT_ENTRY` 的地址照文件。
- **系统调用**：AArch32 线程的 `svc` 编号在 r7，`GuestSyscall.abi = GUEST_AARCH32`，`handle_syscall` 先认它，
  交给 `linux_aarch32_syscall`。
- **TLS**：线程的"TLS 寄存器"随状态：AArch64 是 TPIDR_EL0，AArch32 是 TPIDRURO（TPIDRRO_EL0）。
  `cross_aarch64_thread_get_tls`/`set_tls`、启动、clone 的 `CLONE_SETTLS` 都按它；ARM 的 `set_tls`
  （`HostTask.thread_bases`）就是设线程的第一个 base。TPIDRURW 由程序自己 `mcr` 写，clone 照抄父线程。
- **cacheflush**：`ExecHooks.code_sync` 记一次 `ir_code_sync_note`，和 AArch64 线程的 `IC IVAU` 一样。
- **故障**：`aarch32_cpu_exit` 把对齐故障（不对齐的 LDRD/LDM/STRD/STM、ARM 状态下 BX 到第 1 位为 1 的
  地址）报成 SIGBUS `BUS_ADRALN`，其余照 AArch64 的。
- **测试**：`tests/linux/cross_aarch32.c`（check L 的 `irjit-aarch32-arm`、`irjit-aarch32-thumb`），
  `-mcpu=generic+v7a` 软浮点，ARM 和 Thumb 各编一份：64 位除法、3 MiB 堆、64 MiB 的 mmap 在 4 GiB 内、
  mremap、5 GiB 处的 pwrite64/pread64/ftruncate64（寄存器对）、stat64、`_llseek`、ARM 和 Thumb 两种
  处理函数经 sigpage 返回、SA_SIGINFO、SIGSEGV 的地址加 siglongjmp、4 个线程各自的 `__thread`、fork、
  cacheflush 后改写的代码、时钟。输出与 qemu-arm 逐行一致；没有 qemu-arm 时只看最后一行。另有 armhf
  （硬浮点、NEON）的两份 `irjit-aarch32-hf-arm`、`irjit-aarch32-hf-thumb`，多一节浮点和 NEON（3.5 节）。
- **没做、没跑的**：（动态程序、busybox 见 5.3 节）ptrace 的 32 位 tracer 请求；`vmia exec` 起 ARM 程序和快照（拒绝）。本节写的是最先接上的 Linux
  x86-64，其余宿主见第 8 节。

### 5.3 已做：AArch64 与 AArch32 之间的 execve、kuser helpers、动态程序（第 2 步）

- **execve 换 ABI**：同一进程里 execve 换程序时（`exec_replace`，也包括进程内 fork 子进程的
  `load_program`），进程的 ABI 和辅助向量随新程序定（`CrossGuest.abi`）：AArch64 进程 exec
  一个 ARM 程序，ABI 换成 `guest_abi_aarch32`，`AT_HWCAP` 换成 compat 的；反过来也一样。原来只在 worker
  起第一个程序时定一次，于是 AArch64 进程 exec 出来的 ARM 程序仍按 AArch64 的 ABI 取栈指针（`sp` 而不是
  r13），compat 层在那里放转换用的临时结构（`compat_scratch`）就落在映射外：`writev`、`fstat64` 这类要转换
  结构的调用都返回 EFAULT，bionic 的 linker 一起来就报 `unable to stat ...: Bad address` 退出 127。
  IA-32 不受影响：它和 x86-64 的栈指针是同一个寄存器。测试 `irjit-exec-a64-a32`、`irjit-exec-a32-a64`
  （`tests/linux/cross_exec_a32.c`）：一个程序编 AArch64 和 armhf 两份，互相 fork+exec 再自己 exec 过去，
  看 stat、writev 和 `AT_PLATFORM`（AArch32 是 `v8l`，AArch64 是 `aarch64`）。改之前两个方向都错。
- **kuser helpers**：arm64 Linux（`CONFIG_KUSER_HELPERS`，默认开）给 compat 进程在 `0xffff0000` 映射一页
  "vectors"，里面是旧代码直接调用的 `__kuser_cmpxchg64`（`0xffff0f60`）、`__kuser_memory_barrier`
  （`0xffff0fa0`）、`__kuser_cmpxchg`（`0xffff0fc0`）、`__kuser_get_tls`（`0xffff0fe0`）和版本号
  （`0xffff0ffc`，5）。ReDroid 的老 protobuf（`libmediadrmmetrics_lite.so`、`libhwui.so`）的原子操作就调
  `__kuser_memory_barrier`：没有这一页时 mediaserver、mediadrmserver 和 32 位 zygote 一起来就在
  `0xffff0fa0` 上 SIGSEGV。现在 `guest_aarch32_vectors_build`（`core/task/vdso.c`）照
  `arch/arm64/kernel/kuser32.S` 的字（已用 llvm-mc 汇编核对）建这一页，`linux_program_install` 映射在
  `0xffff0000`（只读可执行）；栈顶相应地是 `0xffff0000`，即 arm64 的 compat `STACK_TOP`
  （`linux_memory_set_compat32` 多了 `stack_top`，mmap 的上界随它）。`/proc/PID/maps` 里这一页还没有
  `[vectors]` 的名字。`cross_aarch32.c` 加了一行调用五个 helper，与 qemu-arm 一致。
- **Thumb 的 `ADD/SUB SP, SP, #imm7`**：T16 的这条在 misc 表里按 `op>>2 == 0` 认，只认了 ADD，SUB（第 7 位）
  落到 UNDEFINED；入口就是 Thumb 的程序（`thumb-linux-musleabihf`）一进 `_start_c` 就 SIGILL，bionic 的
  32 位程序也一样。改成 `op>>3 == 0`。差分测试原来不生成这条，现在 `t16_alu` 加了一种（只有改之前失败）。
- **动态程序**：Alpine 3.21.3 armhf 的 minirootfs（musl 的动态 busybox、apk）：`vmia run --root ROOT`
  跑 `busybox`、`sh -c`、`sort`、`awk`（浮点）、`tar|gzip`、`sha256sum`、`apk info`，`awk` 和 `sha256sum`
  的结果与 qemu-arm 相同。`apk update` 连不上网络，与 x86-64 的 Alpine 在这个容器里一样（出网要走代理），
  不是 AArch32 的问题。这一项是手工验证，check L 没有 armhf 的根文件系统。

### 5.4 已做：arm64 ReDroid 带 32 位 zygote（第 5 步的一部分）

`tests/android/run_redroid_shadow.sh` 不再把 arm64 镜像改成 64 位专用：`zygote64_32` 照镜像，第二个
zygote 是 AArch32 的 `app_process32`（`VMIA_ANDROID_64ONLY=1` 仍可改回去）。在这台 4 核虚拟机上开机到
`sys.boot_completed=1` 用了 141 秒（64 位专用时约 52 秒），20 秒后复读仍是 1；logcat 里没有 Fatal signal，
`WebViewLoader-armeabi-v7a`（32 位应用进程）起来了，32 位的 mediaserver、cameraserver 等服务也在；
`crash_dump32` 按 system_server 的看门狗（`WAITED_HALF`）抓了 32 位进程的栈。没做的：32 位 `dex2oat`
给应用做 AOT 后冷启动快多少、`armeabi-v7a` 的第三方应用。

### 5.5 已做：AArch32 的翻译进共享池

5.4 那次开机慢在 32 位 zygote 的类预加载：7590 个类 124 秒，64 位 zygote 同样的类 5.6 秒，有一次
system_server 等到看门狗杀了它。perf 看 32 位 zygote 的宿主进程，80% 在 `compile_slot`（提升、优化、
生成各占一份），执行不到两成：它的翻译一个也没进共享池（`published=0`），每个线程的 4096 路缓存被
挤掉的块回来就重新翻译。原因有两个，都不是 AArch32 独有的逻辑：

- 共享池开着"可移动"（按文件和偏移找，`refactor/30-persistent-translations.md`）时，不可移动的块
  （前端没说 `relocatable`，或持有离 pc 太远的地址）根本不发布。AArch32 前端的 PC 相关值是普通常数，
  每一块都是这样。现在 `compile_slot` 先按文件和偏移找，再按文件、偏移和 pc 找；发布时块能移动才
  去掉 pc。fork 出来的进程映射相同，按 pc 也命中。
- 共享键的文件偏移是拿 pc 算的，而 AArch32 的 pc 是键（地址、T 位、IT 状态）：`region_share_key`
  先取出地址再找映射，T 位和 IT 状态留在键的 pc 里。
- 存盘的文件一个池一份，装入时原来只认一个 guest：现在认一组（`ir_jit_share_load` 的 `guests`），
  AArch64 实例的池里两种块都能回来。

改后同一台机器：32 位 zygote 预加载 7590 个类 11.8 秒，`Boot is finished (72348 ms)`。测试
`irjit-aarch32-cache-cold/warm`（检查 L）：改前 `published=0`，改后子进程命中、第二次运行装入第一次的。
没做：让 AArch32 的块可移动（PC 相关值做成 `IR_CONST_PC`，Thumb 的 `Align(PC,4)` 要按 4 KiB 的位移
成立），那样不同地址映射同一个库的进程也能共用；预加载仍是 64 位的两倍，没再分。

## 6. 分步

| 步 | 内容 | 能看到的结果 |
| --- | --- | --- |
| 0 | 拆 compat 层：通用部分加 IA-32 的表，不改行为 | 现有 IA-32 测试全部照旧通过 |
| 1 | ELF 加载、能力位、4 GiB 窗口、`svc` 入口（ARM EABI 的表已做，4.2 节）；A32/T32 整数指令 | 已做（5.2 节）：`arm-linux-musleabi` 的整数静态程序，ARM 和 Thumb 各一份，输出与 qemu-arm 一致 |
| 2 | 动态链接、线程（`set_tls`、`clone`）、futex、信号帧、`cacheflush` | 已做（5.3 节）：Alpine armhf 的动态 busybox、apk；AArch64 与 AArch32 之间的 execve；kuser helpers。没做：Linux 测试集的 `park`、`exec_wait`、`spawn` 的 arm 版 |
| 3 | VFP 和 NEON，接 advsimd 的语义 | 已做（3.5 节）：armhf 的 `cross_aarch32` 的 ARM 和 Thumb 两份（含浮点和 NEON 一节）输出与 qemu-arm 一致；`test_a32_diff.c` 扩展到 VFP、NEON、加密和 CRC32，0 处不一致 |
| 4 | ptrace 视图、剩下的 compat 调用 | crash_dump32 能抓 32 位进程的栈 |
| 5 | arm64 ReDroid 恢复成 `zygote64_32` | 开机已做（5.4 节）；没做：量 dex2oat 预编译后的冷启动、`armeabi-v7a` 应用 |

## 7. 不确定、要先核实的

- AOT 对冷启动的收益没有量过。建议先用 64only 的 Android 12+ 镜像量出数字，再决定排期。
- bionic 在 arm 上是否总设 `SA_RESTORER`；dex2oat 是否用到 kuser helpers。
- ART 的 32 位代码会用到哪些不常见的 T32 指令（`TBB`/`TBH`、`CBZ`、`UBFX`、`BFI` 等）要实测；先用
  qemu 的 `-d in_asm` 统计 dex2oat 实际执行了哪些指令。
- 32 位 ARM 宿主不在考虑之内：前端只翻译到 IR，不原生执行。

## 8. 各宿主的运行器

两种 guest 各是一张 `CrossGuest` 表（`worker/cross_guest.h`；都在 `cross_aarch64_elf.c`：两种线程用同一个
`AArch64CpuState`）：
状态的初始化、存取，系统调用的编号与参数，取块，离开块的原因。执行 IR 的一方只认这张表：

- `worker/linux_cross_engine.{h,c}`：两种 Linux 宿主共用的 `LinuxEngine`，每个线程一个 `cross_elf.h` 的
  线程。x86-64 宿主上它运行 AArch64 与 ARM，AArch64 宿主上只运行 ARM（`engine_of`）。
- `worker/cross_elf.{h,c}`：原生宿主上经 IR JIT 运行的线程。跨进程共享和持久化的翻译对两种 guest 通用：
  键里有 guest 的 machine 和块的键，文件偏移用去掉标记的地址算。
- `worker/wasm_cross.{h,c}`：`vmia.wasm` 里的线程，由解释器和 wasm 编码器执行。实时编译的跳转表同样以
  它为键，按地址作废时先去掉标记（`pc_tags`）。`vmia-aarch64.wasm` 仍只认 AArch64。

同一线程可以在 exec 时换 guest。

**在 exec 时换引擎。** AArch64 宿主上 AArch64 程序由影子引擎运行，ARM 程序由上面的引擎运行，exec 可以从
一种到另一种。引擎跟着程序走：新程序装好后，若它属于另一个引擎，`change_engine` 让旧引擎放开线程和地址
空间，新引擎接过来；这次 execve 的收尾（信号、跟踪者的停顿）写的是新程序 ABI 的寄存器（`exec_regs`），
之后从 `LinuxEngine.enter` 进入新引擎，不再回到发起调用的那个。旧引擎的栈帧留在调度栈上，至多一层：影子
引擎每次从栈顶开始。

**Windows x64**（`worker/windows_cross_engine.c`）。x64 的 worker 有两个引擎：x86-64 的影子引擎，和经 IR
JIT 运行 AArch64 与 ARM 的这一个；一个实例的第一个程序决定用哪个，两者之间不能 exec。
- 每个进程都在自己的 guest 窗口里（22-single-process.md 第 13 节）：Windows 在 4 GiB 以下有宿主自己的
  内存，而 ARM 程序要用整个 4 GiB；JIT 本来就只经 `GuestMemory` 访问 guest 内存，窗口不增加开销。ARM
  程序的窗口是 4 GiB，用到 0xffff0000；AArch64 程序的默认 64 GiB，`--debug window=linear:GIB` 可改，更高的
  固定地址放不下。
- 因此 fork 总在本宿主进程内完成（`core/task/inprocess.h`）。execve 在新窗口里把新程序完整建好，过了不可
  返回点再换过去、关掉旧窗口，页大小和 32 位窗口都跟着新程序走，不需要在旧映像旁边找地方。
- 生成的代码在所有 x86-64 宿主上都按 System V 约定（`IR_JIT_ABI`）；前端的辅助函数（`IrHelper`）是宿主
  约定的普通 C，调用它时才换参数寄存器（`emit_call_helper`）。
- 翻译在宿主进程内共享，不跨宿主进程，也不留到下次运行。

**Windows ARM64**（只编译过）。AArch64 程序由影子引擎运行。进程 exec 一个 ARM 程序时，在新窗口里建好它，换到
`windows_cross_engine.c` 的引擎，从此留在那里：之后再 exec 的 AArch64 程序也由它运行。第一个程序就是 ARM 时
直接从这个引擎开始。

**macOS 与 iOS**（`worker/darwin_cross_engine.c`，只编译过）。一份代码用于两种宿主架构；宿主允许生成代码时用
IR JIT，不允许时（iOS）由 IR 解释器执行每一块。
- 引擎属于进程：`DarwinGuestProcess` 记着自己的 `DarwinGuestEngine`、`Host` 和信号处理，
  `darwin_guest_process_set_engine` 换掉它，之后 fork 出的子进程跟着父进程。
- arm64 的 worker 与 iOS：AArch64 程序由影子引擎运行，exec 一个 ARM 程序时单向换过来。影子引擎不认识新引擎，
  只有 worker 装上的一张表（`FixedNativeSuccessor`，`host/darwin/fixed_native.h`）：装载程序、运行线程、本宿主
  进程内各 guest 进程的操作。execve 的收尾在线程自己的宿主栈上做，影子引擎的调度栈已经退出。
- 地址空间在原处换成一个个独立页（`darwin_space_become_subpages`），所以 16 KiB 页的 Apple Silicon 上也能有
  4 KiB 页的 ARM 程序，4 GiB 以下也不必是宿主的地址。页大小和边界由 `darwin_space_set_machine` 跟着程序换。
- 换过来的进程 fork 时，子进程总在本宿主进程内（`core/task/inprocess.h`），即使影子引擎原来用宿主的 fork。
  两种引擎的 guest 进程用同一张操作表，每个调用按进程属于谁分派。
- x86_64 切片（Intel Mac）：启动方先读第一个程序的 ELF 头，把平台写进启动记录（`WorkerStart.platform`），
  worker 据此从一开始就用这个引擎和它的地址空间，AArch64 与 ARM 都行。它们与 x86-64 程序之间不能 exec。
- `--engine hv` 的进程不接受 ARM 程序（`ENOEXEC`）。换过引擎的进程不能做快照，`vmia snapshot` 会说明原因。
- `worker/cross_x86_64_elf.c` 里在 macOS 上运行 x86-64 的那部分与这里的线程、进程管理相似，还没有合并：两者都
  不能在这里运行，合并要在 Mac 上做。

**装载。** `core/task/program_place.{h,c}` 把准备好的程序放进 `core/mm` 管理的地址空间：栈、程序、解释器、vDSO
或向量页、初始栈。Linux 与 Darwin 的这个引擎共用它。

**运行循环。** `cross_thread_run`（`cross_elf.c`）是两种原生宿主共用的循环：什么时候停在安全点、一次执行多少
块、怎样离开。宿主只提供 `CrossRunHost` 的四个函数。

**页。** AArch64 程序在 VMIA 里是 16 KiB 页，ARM 程序是 4 KiB 页。页大小属于地址空间里的程序，
`linux_memory_set_compat32` 在空的地址空间上与窗口一起换。宿主的页必须是 4 KiB，否则拒绝 ARM 程序
（`ENOEXEC`），与 16 KiB、64 KiB 页的 Linux 内核相同。

验证（字母 L、V 与 S，`tests/linux/arm32.c`）：线程、TLS、独占访问循环、内核辅助函数、两种信号帧、备用栈、修改帧、
断点、通用定时器、调用重启、寄存器对里的 64 位参数、描述符传递、fork、vfork 与两个方向的 exec，A32 与 Thumb-2 各编
一份；同一程序在 qemu-arm 下也须通过（帧里的 `fault_address` 与通用定时器除外，qemu-arm 没有）。在 wasm 里测试用的
文件不超过 4 GiB（`-small-files`）：文件在模块的内存里。Windows x64 只在 wine 下跑过，没有在真正的 Windows 上跑过。
`tests/wasm/run_mixed.sh` 的六种负载，ARM 版与 AArch64、x86-64 版的输出相同。字母 X 的 `tests/arch/arm/test_ir_diff.c`
是另一种对照：它自己是一个 ARM 程序，70 类随机指令每条先经 `aarch32_lift_block`、`ir_check` 和 IR 解释器，再在 CPU
（qemu-arm 的）上原样执行一次，比较寄存器、标志、FPSCR、D0 至 D31 和内存；`tests/arch/aarch32/` 覆盖异常、跳转与
x86-64 的 JIT，两者都保留。

AArch64 宿主的 worker 在这里只能用 qemu-aarch64（用户态）跑，且要一份去掉三处宿主检查的试验构建（装载地址、
subreaper、seccomp，没有提交）：`arm32.c` 与 `cross_aarch32.c` 的各份 ARM、Thumb、软硬浮点程序都通过，输出与 qemu-arm
一致，即 AArch64 的 IR JIT 执行了全部 AArch32 块；ARM 程序 exec AArch64 程序也通过。影子引擎里 AArch64 程序的 exec 在
qemu-aarch64 下崩溃，与 exec 什么无关，合并前的 worker 也一样，所以从 AArch64 到 ARM 的 exec 在 AArch64 宿主上由 CI
（`tests/linux/aarch64.sh` 的 `arm32-exec`）执行。模拟的 CPU 没有检验指令缓存的处理；没有在真实的 ARM CPU 上跑过。

一次粗测（4 核 x86-64 虚拟机，整数加浮点的单循环，各跑一次，含启动）：原生 x86-64 0.42 s，qemu-arm
1.13 s，`vmia` 1.32 s，`vmia.wasm` 1.62 s。只说明 ARM 代码经过了 JIT，不是基准。

## 9. 还没有做的

1. 在 Windows ARM64、macOS 两个切片和 iOS 上实际运行（现在只编译过）；只含 AArch64 的 `vmia-aarch64.wasm`。
   `vmia.wasm` 里 ARM 代码还没有预先编译的映像（39-aot.md），只有实时编译。
2. 快照（现在拒绝 32 位程序；Windows x64 与 macOS 的 x86_64 切片上 AArch64 程序也拒绝）、调试器（`vdebug`）、`--cpu`
   的 AArch32 基线、`vmia exec` 起 ARM 程序。
3. ptrace：32 位跟踪者自己的旧请求（`PTRACE_GETREGS`、`PTRACE_GETVFPREGS` 等）。
4. glibc 的动态 armhf 程序、Android 的 `armeabi-v7a` 第三方应用没有试过。
5. AArch64 的 IR 前端没有覆盖全部标量 AdvSIMD 指令，缺的报 `SIGILL`；经 IR 运行 AArch64 的宿主都受影响。
