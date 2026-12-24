# 56. 宿主原生指令编码层（`arch/emit/`）与原生 JIT 分层

## 1. 动机与边界

VMIA 在原生宿主（macOS Apple Silicon、Linux x86-64/ARM64、Windows x64/ARM64）上有两条互相独立的原生 JIT 需求：

1. **跨架构 ELF JIT**：消费 `arch/ir/` 的直线 SSA `IrBlock`（无 phi、精确异常），脱离 Rosetta 或 QEMU 直接生成宿主机器码。
2. **原生 WASM 基线 JIT**：消费 `.wasm` 字节码（函数级结构化控制流），在原生宿主上以接近原生速度运行 `54-native-wasm-guest.md` 的客体及 `VMIAWASM` 快照。

这两条路径的中间表示和编译语义完全不同（强行合并进同一个 IR 会互相污染），但它们**共用最底层的纯机器码编码和跳转回填**。因此采用三层解耦：

- **Layer 0（`runtime/arch/emit/`）**：纯 C、`standard-only` 的宿主指令编码器（`aarch64_asm.h`，后续补 `x86_64_asm.h`）。零宿主 OS 头文件、零 guest/IR/WASM 语义。
- **Layer 1A（`runtime/arch/ir/emit_*.c`，后续）**：`IrBlock → 宿主机器码`，只向下依赖 `arch/emit/`。
- **Layer 1B（`runtime/engine/wasm_jit/`，后续）**：单遍 WASM 基线 JIT，只向下依赖 `arch/emit/` 与 `core/` syscall 接口，与 `arch/ir/` 完全解耦。

`runtime/tools/layout_rules.txt` 强制上述单向依赖：
- `from arch/emit: arch/emit`
- `from arch/ir: arch/ir arch/emit arch/window.h`

## 2. M1 已实现内容

- `runtime/arch/emit/aarch64_asm.h`：覆盖整数 ALU、立即数构造（`mov_imm32`/`mov_imm64`）、位运算与移位、乘除（`mul`/`madd`/`msub`/`smulh`/`umulh`/`udiv`/`sdiv`）、位段与扩展、条件选择（`csel`/`csinc`/`cset`）、GPR 访存（无符号偏移、符号扩展、寄存器偏移、`stp`/`ldp`）、标量 IEEE-754 浮点运算与类型转换、屏障（`dmb ish`）以及 `B`/`BL`/`B.cond`/`CBZ`/`CBNZ`/`TBZ`/`TBNZ` 前向与后向标签回填。
- 错误处理：`A64Buf` 记录 `overflow`（缓冲区满）和 `error`（立即数或跳转位移越界），调用方只需在发射结束后检查 `a64_ok(&buf)`。

## 3. M2 已实现内容（`IrBlock → AArch64` 原生 JIT）

- `runtime/arch/ir/emit_aarch64.{h,c}`（`sources.txt` 中独立节 `[ir-emit-aarch64]`）：
  - 入口签名 `void fn(void *state, const IrMemory *mem, IrExit *exit, uint64_t *values)`，固定 callee-saved 寄存器 `x19..x24` 分别缓存 `state`、`mem`、`exit`、`values`、`mem->delta` 与线性直通区上限 `mem->limit`。
  - 所有高频标量操作（`CONST`/`GET`/`PUT`、整数 ALU、位运算、移位/旋转、`CLZ`/`CTZ`/`BSWAP`、`UMULH`/`SMULH`、`UDIV`/`UREM`/`SDIV`/`SREM`、有符号/无符号比较、`SELECT`、`ZEXT`/`SEXT`/`TRUNC`、线性直通区快速 `LOAD`/`STORE`、`CALL`/`CALL_IF`、`EXIT_IF`）全部通过 `aarch64_asm.h` 直接生成 AArch64 机器码。
  - 复杂操作（`V128` 向量、128 位除法、原子 RMW/CMPXCHG、`LOAD_STATE`/`STORE_STATE`、规范化 NaN 浮点以及慢路径/分页访存）通过 `ir_a64_helper_op` 复用 `ir_ops.h` 语义，保证第一版即 100% 覆盖全部 `IrOpcode` 且与 `ir_interp` 逐位一致。

## 4. M3 已实现内容（`engine/wasm_jit/` 原生 WASM 单遍基线 JIT）

- `runtime/engine/wasm_jit/{wasm_jit.h,module.c,emit_aarch64.c}`（`sources.txt` 中独立节 `[wasm-jit-aarch64]`，与 `arch/ir/` 零耦合）：
  - `module.c`：边界安全的 `.wasm` 二进制解析器（全段解析 + 畸形输入防御）与运行实例生命周期管理（64 KiB 线性内存、`memory.grow`、globals、indirect table、宿主 import 回调）。
  - `emit_aarch64.c`：基于 `arch/emit/aarch64_asm.h` 的纯 C 单遍基线 JIT，固定 `x19..x24` 分别缓存 `inst`/`mem`/`mem_size`/`locals`/`vsp`/`args_res`；原生发射全部结构化控制流（`block`/`loop`/`if`/`else`/`br`/`br_if`/`br_table`/`return`/`call`/`call_indirect`）、23 种线性内存读写（内联越界检查）、全量 `i32`/`i64` 算术/位运算/移位/旋转/除余（含精确除零与 `INT_MIN / -1` 陷阱）、核心 `f32`/`f64` 运算与比较；冷门指令（`popcnt`、`memory.copy/fill`、`trunc_sat_*`、`ceil/floor/trunc/nearest/min/max/copysign`）走 C helper。

## 5. M4 已实现内容（x86-64 编码器与双后端）

- `runtime/arch/emit/x86_64_asm.h`：Layer 0 纯 C x86-64 指令编码器与 `rel32` 标签回填器（REX/ModRM/SIB、ALU、移位/旋转、乘除、条件移动/置位、标量 SSE2 浮点）。
- `runtime/arch/ir/emit_x86_64.{h,c}`（`[ir-emit-x86_64]`）：`IrBlock → x86-64`（System V AMD64 ABI）原生 JIT 后端，与 `ir_interp_run` 逐位等价。
- `runtime/engine/wasm_jit/emit_x86_64.c`（`[wasm-jit-x86_64]`）：单遍 WASM → x86-64 基线 JIT，覆盖结构化控制流、全量标量/浮点（含 `UCOMI` 精确 `NaN` 比较与陷阱版浮点转整数）、线性内存越界检查与 `call`/`call_indirect`/`memory.grow/copy/fill`。

## 6. A1 已实现内容（纯 C 流式插桩 + Imported Global + `VMIAWASM` v1 跨端编解码）

- `runtime/engine/wasm_jit/module.c`：补齐导入可变全局变量（`kind == 3`，如 `vmia.__async_base`）解析与 `wasm_jit_module_find_import_func` / `wasm_jit_module_find_import_global`，全局索引空间与规范一致（导入全局在前、定义全局在后）。
- `runtime/engine/wasm_jit/instrument.{h,c}`：纯 C 零 AST 流式插桩器，与 `runtime/embed/js/wasm_stream_instrument.mjs` 1:1 逐字节等价（支持 `vmia.meta` 零毫秒旁路、未染色函数零解码透传、`-O2` 跨调用操作数栈 spill、`br`/`br_if`/`br_table` 深度修正及动态 `vmia.__async_base` 注入）。
- `runtime/engine/wasm_jit/snapshot.{h,c}`：平台无关 `VMIAWASM` v1 快照编解码与严格边界校验（与 `vmia.mjs` 字节兼容），支持 `wasm_jit_snapshot_apply_mem` 直接恢复非零 64 KiB 线性内存页。
- **桌面端统一 Wasm32 JIT 运行时（`engine/wasm_jit/` + `engine/wasm32/` 彻底合流）**：
  - 删除重复的 `engine/wasm32/wasm32_asyncify.c`，将 `engine/wasm_jit/instrument.{h,c}` 扩展为唯一 C 侧流式插桩器（`wasm_jit_instrument_ex(..., WASM_JIT_INST_DYLINK)` 支持 `dylink.0`、Wasm EH Tag、Atomics 与 `__vmia_thread_entry` 循环染色对齐；默认 `wasm_jit_instrument()` 保持与 JS A1 逐字节一致，同时修复 `rd_sleb` 5 字节负数 SLEB128 解码边界）。
  - 为 `emit_aarch64.c` / `emit_x86_64.c` 增加按函数部分编译（`wasm_jit_compile_{a64,x64}_partial`）、`dylink.0` 共享全局指针间接读写（`use_global_ptrs`）、外部调用/间接调用/内存扩容回调（`ext_call`/`ext_call_indirect`/`ext_mem_grow`）以及 `WASM_TRAP_EXCEPTION` 异常跨栈穿透，经 `engine/wasm32/wasm32_jit_bridge.{h,c}` 无缝接入 `Wasm32Vm`。
  - `worker/wasm32_guest.c` 在宿主侧提供 16 MiB 可执行代码区（macOS arm64 `MAP_JIT` + `pthread_jit_write_protect_np` + `sys_icache_invalidate`，Linux `mmap` RWX + `__builtin___clear_cache`，Windows `VirtualAlloc(PAGE_EXECUTE_READWRITE)` + `FlushInstructionCache`）与 **8 GiB（4 GiB 地址空间 + 4 GiB 保护区）Guard-Page 零边界检查线性内存**（POSIX `SIGSEGV`/`SIGBUS` 与 Win32 VEH 越界捕获转 `WASM_TRAP_MEM_OOB`），`engine/` 继续严格保持零 OS 头文件；`emit_aarch64.c` 进一步引入 **9 槽虚拟寄存器栈（`Reg-Stack`）+ 局部变量 `0..3` 常驻 `x25..x28` + 模块内 JIT→JIT 原生 `BLR`/`CALL` 直调 + 70+ 条 Wasm SIMD128（`0xfd`）硬件 NEON 直发**。实测 Apple Silicon 上 2,000 万次计算循环 + 700 万次递归 `fib(32)` 组合耗时 `125.8 ms` vs 解释器 `2633.1 ms`（**20.93× 加速**），8.2M 次 `f32x4` SAXPY/点积（3,280 万浮点）耗时 **`15.3 ms`（>2.14 GFLOP/s）**，且完整通过 `native_wasm_desktop_interop.mjs` 与 8 层 JIT 栈帧 Wasm EH 穿透恢复。

## 7. 路径 B 已实现内容（跨架构原生 IR JIT：`ir_jit` + 三大基本功 + B2/B4 双向接入）

- `runtime/arch/ir/ir_jit.{h,c}`、`runtime/arch/ir/ir_jit_fast.h` 与 `runtime/arch/ir/ir_jit_share.{h,c}`：
  - 统一跨架构块级 JIT 缓存（组相联，每组 `IR_JIT_WAYS` = 4 个槽、替换最久未查到的，自动 Arena 满冲刷、`map_gen` + 代码字节比对 SMC 自修改代码失效、未映射/NX 页 `IR_TRAP_FETCH` 单次执行不驻留缓存或直连链、未支持块透明回退 `ir_interp`）。
  - **跨进程 / 跨线程只读映像机器码共享池（`IrJitShare`）、确定性 `.so` 首选基址分配与 `$VMIA_HOME` 跨实例 ASLR 安全磁盘持久化**：基于 `(dev, ino, file_size, mtime_ns, ctime_ns, file_offset, guest_pc, flavor)` 联合指纹（每线程 4 项 `map_gen` 绑定 `stat` 记忆表免重复系统调用）与 `16K × 4-way` 无锁读 / 有界自旋写只增池，将自包含 `IrBlock` 元数据（`insn_pc[]`/`ops[]`）、原始客体字节快照（拦截 `DT_TEXTREL` 与同 tick 文件改写）、重定位表（`IrJitReloc`：AArch64 4 字定长 `MOVZ+3×MOVK` `META`/`EXE` 与 x86-64 10 字节定长 `movabs reg, imm64` `META`/`EXE`）与原生机器码统一收敛至扁平 `meta_buf` + `code_buf`（macOS B4 进程内全局 `MAP_JIT` 共享池；Linux B2 `fork` 前预映射 `MAP_SHARED` 跨 OS 子进程共享池；`--debug shadow-share=off` 可关闭对比，`--debug shadow-stats` 输出命中统计），同时将每线程私有可执行 Arena 从 `16 MiB` 降至 `2 MiB`。在 `core/mm/mm.c`（`MmSpace.lib_hint_low/high`：macOS B4 `[8 GiB, 448 GiB)`，Linux B2 `[24 TiB, 56 TiB)`）为无提示地址的私有只读/可执行 `ET_DYN` 共享库映射（兼容 `PROT_EXEC` 与 `-z separate-code` / glibc 的 `PROT_READ`、`PROT_NONE` 偏移 0 预留段）按 `(dev, ino)` 哈希分配 `2 MiB` 对齐确定性首选基址，哈希冲突或被预占时经 `mm_allocate` 自动无损回退至自顶向下分配。进一步通过 `ir_jit_share_save` / `ir_jit_share_load`（`"vmiaIJC1"` 头部、40 字节 worker 可执行文件指纹、64 位 FNV-1a 有效载荷校验、`expected_guest->helpers` 零信任白名单指针重定位与单次批量 icache 冲刷）经沙箱外受信通道（macOS supervisor 预打开 `WORKER_CACHE_READ_FD`/`WORKER_CACHE_WRITE_FD` + 原子 `rename` 到 `$VMIA_HOME/cache/ir-jit/*.ijc`；Linux `linux_broker_cache` `OPEN`/`TAKEN`/`WRITE`/`KEEP` 落盘到 `$VMIA_HOME/cache/translations/*`）持久化跨 `vmia run` 实例复用，支持 `--debug no-translation-cache` 与 `--debug translation-cache-limit=BYTES`。
  - **三大对称 JIT 基本功 + 算力与信息论下沉**（在 `emit_aarch64.c` 的 `ir_a64_emit_jit` 与 `emit_x86_64.c` 的 `ir_x64_emit_jit` 中双端对称落地）：
    1. **块内线性扫描 SSA 标量与 `IR_V128` 向量寄存器分配 + 状态直通消除**：`IR_CONST` 零内存开销按需重物化、活跃区间无 C 调用的标量值优先分配 caller-saved 寄存器池、跨 C 调用的标量值分配 callee-saved 寄存器池；`IR_V128` 向量值在无 C 调用的活跃区间内线性扫描分配宿主 128 位向量寄存器池（AArch64 `v16..v31` 16 个 Q 寄存器，x86-64 `xmm4..xmm15` 12 个 XMM 寄存器，并在 `IR_OP_COLD`、标量 C helper 与向量 TLB 缺页慢路径上精确按需落栈/回填），配合 `opt.c` 放开 `IR_PUT(V128) → IR_GET(V128)` 块内状态转发（`REG_SLOTS = 48`）与 `x86_64/lift_sse.c` 延迟 VEX 暂存槽写入，使连续 128/256 位 SIMD 指令全程驻留宿主向量寄存器而不落 `values[]` 或 `X86CpuState`；`IR_V128` `IR_GET`/`IR_PUT` 与 `IR_TERM_*`/`IR_EXIT_IF` 全内联发射。
    2. **256 项 4 KiB 页内联软件 TLB**（`IrJitFastCtx.tlb`，覆盖标量 `1/2/4/8B`、向量 `16B` `IR_V128` 含 `IR_MEM_ALIGNED` 对齐校验，以及 `ir_jit_direct_ptr` 驱动的宿主硬件级 `IR_ATOMIC_RMW`/`IR_CMPXCHG` 与跨页非对齐自旋串行化）：读写分离 tag/delta 直接寻址；跨页、权限检查与 CoW 分裂（含 `IR_STORE_STATE` 多字节写触发的 CoW 分裂）统一走慢路径并在 `paged` / `*cow_split` 或 `map_gen` 变更时自动冲刷，与 `core/mm` 完全同步。
    3. **1024 项 `RX & !W` 直接块链接（Direct Block Chaining；x86-64 宿主上直接出口、调用与间接跳转站点改走链接槽，见下文「块出口：链接槽」）、紧凑自循环原生回边（Native Self-Loop Latch）与 16 项内联返回地址栈（RAS）**（`IrJitFastCtx.chain` / `IrJitFastCtx.ras`）：双后端统一将外层序言填充至固定偏移 `IR_JIT_BODY_OFFSET = 128` 字节；仅对只读可执行（`!writable`）且受 `map_gen` 保护的代码块发布内层入口 `fn + 128`，命中时在预算窗口内直接 `BR`/`JMP` 到下一块内层主体，完全跳过外层栈帧序言/尾声与 C 调度循环。对自循环热块（`IR_TERM_JUMP` 或 `IR_TERM_BRANCH` 的任一分支跳回 `block->pc` 且非 `IR_HINT_CALL`），在内层入口预检一次 `chain[idx(block->pc)].pc == block->pc` 并将 `fast->budget` 装入专用被调保存预算寄存器（AArch64 `x24`，x86-64 `RBP`；未入链或可写 SMC 块置 `-2`），热回边浓缩为 **2 条纯寄存器指令 + PC 相对直接条件跳转**（AArch64 `subs x24, x24, #1; b.ge loop_top`，x86-64 `sub rbp, 1; jge loop_top`——零内存读写、零 `chain[]` 重查、零间接跳转），并在非自循环侧出边（直接衔接下一块直连链）与异常/尾声出口精确同步剩余 `fast->budget`。超块前端在原生 IR JIT 模式下启用 `stop_at_call`（`X86LiftOptions`/`AArch64LiftOptions`），在 `CALL`/`BL`/`BLR` 处保留 `IR_HINT_CALL` 与编译期常量返回地址 `pc_false`，发射期零运行时哈希直接读取 `chain[idx(ret_pc)]` 并压入 16 项环形 `ras`；`RET`（`IR_HINT_RETURN`）弹出栈顶校验 `pc` 与非零 `body` 后直接跳转，免除运行时哈希计算并穿越被调函数内部的 `chain` 哈希冲突，同时在 `slot_unlink_chain`（槽位 2-way 逐出 / SMC）与 `ir_jit_chain_flush`（Arena 冲刷 / `map_gen` 变更）时同步清理，杜绝悬垂指针。
    4. **`IR_OP_COLD` 零信息熵热路径消除与冷异常精确恢复**（`ir_jit_recover_cold`）：超块内被后继指令覆盖的中间标志位（`CF/PF/AF/ZF/SF/OF`、`NZCV`）与寄存器计算在正常直通路径上零指令发射、不阻塞寄存器分配；仅在块中途触发访存缺页故障或陷阱早退时于慢路径按需精确重算恢复。
    5. **全量标量浮点 `IR_F*`、打包整数 / 媒体 SIMD / 256 位 AVX2 `IR_V128` 向量与剩余整数算子三端直发**：`IR_FADD`/`FSUB`/`FMUL`/`FDIV`/`FSQRT`/`FEQ`/`FLT`/`FLE`/`FTOSI`/`SITOF`/`FCVT`（含无分支规范化正静默 NaN 与 `FTOSI` 溢出饱和）、`IR_V128` 位运算/`ZEXT`/`TRUNC`/`SELECT`/`EQ`/`NE`/`VBSHL`/`VBSHR`/`VSPLAT`/`VSHUF32`/`VMOVMSK8`/`VADD`/`VSUB`/`VMUL`（16/32 位）/`VEXTMUL`（扩宽乘）/`VCMPEQ`（8..64 位）/`VCMPGT`（有符号比较）/`VMINU`/`VMAXU`/`VMINS`/`VMAXS`（8..32 位有符号与无符号极值）/`VADDS`/`VSUBS`/`VADDUS`/`VSUBUS`（8/16 位有符号与无符号饱和加减）/`VSWIZZLE`（`PSHUFB`/`VPSHUFB`/NEON `TBL` 越界清零语义）/`VUNPCK*`/`VSHLI`/`VSHRI`/`VSARI`/`VSHLV`/`VSHRV`/`VSARV`（32/64 位逐通道可变移位 `(V)PSLLVD/Q`、`(V)PSRLVD/Q`、`VPSRAVD`，含 `count >= bits` 边界掩码）/`VPACKSS`/`VPACKUS`（`(V)PACKSSWB/DW`、`(V)PACKUSWB/DW` 有符号与无符号饱和窄化）/`VPMADDWD`（`(V)PMADDWD` 邻接乘加，含 `-32768 × -32768 × 2` 32 位回绕）/`VPSADBW`（`(V)PSADBW` 绝对差累加），前端 `PMOVZX*`/`PMOVSX*`、`PABS*`、`PAVG*`、`PMULUDQ`/`PMULDQ`、`(V)PMULHW/HUW`、`(V)PMADDUBSW`、`PBLENDD`/`BLENDPS`、立即数与寄存器版 `(V)PERMILPS/PD` 及 256 位跨通道 `VPERMQ`/`VPERMPD`/`VPERMD`/`VPERMPS`（同步覆盖 AArch64、x86-64 SSE2/SSE4.1/AVX2 运行时 `cpuid` 自适应后端与 WebAssembly SIMD 128 后端）以及 `PARITY8`/`POPCNT`/x86-64 `CLZ`/`CTZ`/`UDIV`..`SREM` 全部下沉为宿主原生机器码。
    6. **`MXCSR.PE` 粘滞位信息论先验、FMA3 融合乘加与硬件密码学 / `CRC32C` `IrSimdCall` 原生寄存器直连**：前端 `x86_64/lift_sse.c` 以 `(MXCSR & 0xffe0) == 0x1fa0` 替代逐指令的 Knuth `TwoSum`、`short_product` 与反向转换检查（首次不精确运算走一次 `x86_sse_exact_helper` 置上粘滞 `PE` 后全程单指令直通，MXCSR 100% 逐位精确）；`emit_aarch64.c` 与 `emit_x86_64.c` 进一步消费 `IrGuest.simd_call`（同时覆盖 `XMM0..15` 与 `YMMH0..15` 256 位高半幅，对命中 `vpinned_offsets` 的槽位直接读写常驻宿主向量寄存器 `v8..v15` / `xmm8..xmm15`，零 `X86CpuState` 内存往返）将打包 `(V)ADDPD/SUBPD/MULPD/DIVPD/SQRTPD`、`(V)ADDPS/SUBPS/MULPS/DIVPS/SQRTPS`、`(V)MINPS/PD` 与 `(V)MAXPS/PD`（严格保持 `±0.0` 第二操作数语义）、`(V)CMPPS/PD`（谓词 `0..7`）、`(V)CVTDQ2PS/PD`、`(V)PBLENDVB`/`(V)BLENDVPS/PD`（`CMLT #0` + `BSL` 无分支融合）、16B `SHUF*`/`BLEND*`/`SWIZZLE`、全系 **FMA3**（`VFMADD132/213/231PS/PD/SS/SD`、`VFMSUB*`、`VFNMADD*`、`VFNMSUB*`、`VFMADDSUB*`、`VFMSUBADD*`，含三正规输入乘积抵消下溢 `res == 0 && m1 != 0 && m2 != 0` 回退 SoftFloat 置 `MXCSR.UE` 守卫）以及硬件校验/密码学指令（**`CRC32`** 8/16/32/64 位 → ARMv8 `CRC32C{B,H,W,X}` / SSE4.2 `CRC32`、**`AESENC/AESENCLAST/AESDEC/AESDECLAST/AESIMC`** → ARMv8 `AESE`+`AESMC` / `AESD`+`AESIMC` / AES-NI、**`PCLMULQDQ`** → ARMv8 `PMULL`/`PMULL2` / `PCLMULQDQ`）直接下沉为宿主硬件指令（`IR_JIT_SHARE_DISK_VERSION = 4`）。
    7. **跨直连块与自循环回边的热点 guest 通用寄存器 + 8×128 位向量寄存器驻留与 macOS 惰性 GPU 启动**：`IrGuest.pinned_offsets` 将最高频的 4 个 64 位 guest GPR（x86-64 的 `RAX/RCX/RSP/RDI`，AArch64 的 `X0/X1/X30/SP`）驻留于 `x25..x28`，`IrGuest.vpinned_offsets` 将最高频的 8 个 128 位向量槽位（x86-64 的 `{XMM0..3, YMMH0..3}` 即完整 256 位 `YMM0..3`；AArch64 的 `V0..V7`）驻留于 AArch64 `v8..v15`（外层 160B 栈帧保存 AAPCS64 `d8..d15`，与块内 `v16..v31` SSA 池及 `v0..v7` 暂存池完全正交）和 x86-64 `xmm8..xmm15`（与块内 `xmm4..xmm7` SSA 池及 `xmm0..xmm3` 暂存池完全正交），无缝穿越 `fn + 128` 直连块边界与 2 指令原生自循环回边（支持标量 32/64 位高低半幅零访存提取/插入、跨通道非对齐部分重叠自动同步、所有 C helper 与 TLB 缺页慢路径上全 128 位 `v8..v15` / `xmm8..xmm15` 保护恢复及 `IR_OP_COLD` 双标签尾声精确异常恢复）；macOS 默认 `RUN_GPU_AUTO` 改为通过 `darwin_gles_start_lazy()` 延迟到客体首次触发 `/dev/dri/renderD128` 回调时再加载 OpenGL/CGL 与 MoltenVK。
    8. **访存信息论三连刀——块内同基址 TLB 包络合并（Envelope CSE）+ 内核连续无 CoW 超页快道（`rw_ext`）+ 线程栈专属超页快道（`stk_ext`）**（`ir_jit_fast.h`、`emit_aarch64.c`、`emit_x86_64.c`、`cross_x86_64_elf.c`、`cross_aarch64_elf.c`，`IR_JIT_SHARE_DISK_VERSION = 6`）：
       - **块内同基址包络合并（`ir_jit_analyze_mem_envelopes`）、冷慢路径外置（Out-of-Line Cold Stubs）、16B/32B `IR_STORE_STATE` 直通与 AArch64 10 寄存器标量池 / 立即数折叠 / 三地址直出**：编译前静态分解 `IR_I64` `IR_ADD`/`IR_SUB` 常量偏移链（最多 16 跳，并支持嵌套 SIB `(base + disp) + index` 与 `base + (idx << k)` 结构等价根基址匹配，覆盖 256 位 AVX2 `vmovdqu` 32B `IR_STORE_STATE`、`LDP`/`STP` 对、连续 `push`/`pop` 链及结构体/数组展开），将同基址键且跨度 `span <= 256B` 的非 `IR_MEM_ALIGNED` 访存及 16B/32B `IR_STORE_STATE` 聚合为 `[Leader, Follower...]` 滑窗包络（遇 C 调用、`IR_EXIT_IF` 或跨组访存即断组）。双端将所有 4 KiB TLB 回退与 C 慢路径辅助调用统一外置到块尾声 `RET` 之后的冷存根区（`emit_a64_mem_stubs` / `emit_x64_mem_stubs`），热循环内零内联冷代码、零无条件前跳 `B`/`JMP`，同时允许 `IR_V128` 向量值跨越 `IR_LOAD`/`IR_STORE`/`IR_STORE_STATE` 驻留于宿主向量寄存器池（AArch64 `v16..v31`、x86-64 `xmm4..xmm15`，仅在极低频冷存根内按 `vreg_live_mask` 临时压栈保护），并将环形 RAS 扩容至 32 项（`IR_JIT_RAS_BITS = 5`）；AArch64 标量 caller-saved SSA 池进一步由 2 个（`x14..x15`）扩至 10 个（`x14..x15` + `x0..x7`，冷存根按 `x07_live_mask` 保存恢复且纯内联 `CRC32/AES/CLMUL/SHUFFLE/BLEND/SWIZZLE` 不破坏 `x0..x7`），叠加 `IR_ADD/SUB/AND/SHL/SHR/SAR/CMP` 立即数折叠（`ADD/SUB/CMP #imm12`、`LSL/LSR/ASR #imm`、`UBFM` 低位掩码）与标量三地址直出（`a64_src_gpr`/`a64_dst_gpr`）。`Leader` 走 C 慢路径时将 `env_start` 写入 `IrJitFastCtx.env_guest_base`，`Follower` 冷存根直接由 `env_guest_base + env.off` 还原客体地址，配合 `ir_jit_mark_dead_ops` 反向死代码消除将热路径上仅服务于 `Follower` 的冗余地址算术与 `values[]` spill 清零。仅在 `Leader` 处通过环精准恒等式 `env_start = addr_L - off_L` 校验一次 `[env_start, env_start + span)` 并将宿主基址缓存于 `R_ENV`（AArch64 专用 `x17`；x86-64 外层栈槽 `[RSP + 0]`；走慢路径时清零），其余 $N-1$ 次 `Follower` 坍缩为 `cbz`/`test+jz` 守卫加单条原生访存指令（AArch64 对齐偏移用 `LDR`/`STR`，非对齐偏移用单条 `LDUR`/`STUR`/`LDUR Q`/`STUR Q`；x86-64 用 `[rcx + off]`）。当包络跨越保护页或含 `LOAD` 后 `STORE` 只读页时，`Leader` 拒绝建包络并执行精确单 op 慢路径、`R_ENV` 置 0，`Follower` 逐条走精确慢路径保留中间 `IR_PUT` / `IR_OP_COLD` 与精确 `si_addr`。
       - **内核连续无 CoW 超页直通（`IrJitFastCtx.rw_ext`）与线程栈专属快道（`IrJitFastCtx.stk_ext`）**：`cross_x86_64_elf.c` 与 `cross_aarch64_elf.c` 通过 `ir_jit_set_extent_host` 向 JIT 暴露非 `paged`/非 `lazy`/非 `swap`、纯数据 `RW & !X`（排除受 `within_file()` 截断的共享文件映射）的单块物理连续宿主区间 `(base, limit256 = span - 256, delta, end)`（对合并 VMA 如多段 `brk()` 以 $O(\log K)$ 二分 `guest_memory_piece` 精确截取单段物理连续块）。热路径单次无符号区间判断 `(uint64_t)(addr - base) < limit256`（`limit256 == 0` 在空区间下对含 `~0ULL` 在内的所有 $2^{64}$ 地址恒假）直接绕过 4 KiB 跨页检查与 256 项 TLB 查表，支持超页内跨 4 KiB 边界非对齐 8B/16B/32B 读写零慢路径直通；按 `IR_MEM_STACK` 与 `IrGuest.stack_offsets`（`RSP`/`RBP`、`SP`/`X29`）将栈访存路由至独立 `stk_ext`（同时覆盖主线程栈、`pthread` `mmap` 栈与 Go goroutine 栈），与堆数组 `rw_ext` 互不驱逐，并在 `ir_jit_tlb_flush` / `map_gen` 变更时自动失效。
- **B2（Linux x86-64 直跑 AArch64 ELF 完整容器/Shell 闭环）**：`runtime/worker/cross_aarch64_elf.{h,c}` + `worker/linux_x86_64.c` + `host/linux/program.c`（`sources.txt` 同时链接 `abi-x86_64` 与 `abi-aarch64`）：
  - 自动识别 `EM_AARCH64` ELF（含动态链接 `PT_INTERP` 如 `ld-musl-aarch64.so.1` / `ld-linux-aarch64.so.1`、`#!` 脚本、Zygote `vfork+execve` 与 `vmia exec` 附着进程），支持 `--cpu armv8-*` 基线选择，注入原生 AArch64 vDSO（`__kernel_rt_sigreturn`、`AT_SYSINFO_EHDR`）与 `AT_PLATFORM="aarch64"` 辅助向量。
  - 通过 `LinuxEngine`（`linux_cross_engine`，`worker/linux_cross_engine.c`）无缝接入 `WorkerProcess` / `WorkerThread`（含 `--debug window` 单宿主多客体）：支持宿主 CoW `fork()`、内联 `vfork()`、`execve()`、`clone(CLONE_THREAD)` 多线程（每线程独立可执行 Arena + `IrJitFastCtx`，经 `ExecHooks.invalidate` `map_gen` 与 `KSYS_LOCK_MM_READ` 跨线程同步 TLB/直连链，支持 `MAP_SHARED` 双映射 W^X JIT 代码修改检测），跨异常/信号/克隆架构级与显式 `CLREX` 独占监视器清理及 `STXR`/`STXP` 失约零内存副作用保护、`IR_TRAP_FETCH` 取指缺页 `SIGSEGV`，以及完整 AArch64 Linux `rt_sigframe`（`FpsimdContext` `V0..V31` + `EsrContext`、`SEGV_MAPERR`/`SEGV_ACCERR`、`rt_sigaction`/`rt_sigreturn`/`sigaltstack`）。
- **B4（macOS Apple Silicon 免 Rosetta 2 直跑 x86-64 ELF 完整容器/Shell 闭环）**：`runtime/worker/cross_x86_64_elf.{h,c}` + `worker/darwin_aarch64.c` + `host/darwin/fixed_native.c` + `host/darwin/launch.c` + `cli/command.c`：
  - 通过 `vmia run --engine ir-jit`（以及在未安装 Rosetta 2 `EBADARCH` 或单架构 arm64 `vmia` `EBADEXEC` 时由默认 `--engine auto` 在 `host/darwin/launch.c:hand_over` 自动无感接管；显式 `--engine shadow` 与 `vmia restore` 仍保持明确引导报错）在 16 KiB Apple Silicon App Sandbox 内启用 4 KiB 子页地址空间（`darwin_space_init_subpages`），将 `--cpu` 模型（默认 `x86-64-v3-crypto`，并通过 `GuestIsaPolicy` 在降级基线下精确触发 `SIGILL`）统一同步至 `AT_HWCAP`/`AT_MINSIGSTKSZ`、`/proc/cpuinfo` 与 `rt_sigframe`，注入 x86-64 vDSO（`AT_SYSINFO_EHDR`）与 `AT_PLATFORM="x86_64"`，直跑未修改动态链接 Alpine Linux x86-64 环境（`ld-musl-x86_64.so.1`、`/bin/sh` 多级管道、`apk add` 包管理与触发器脚本）。
  - 接入 `core/task/inprocess.h`（`KernelInprocessOps`）与零拷贝内联 `vfork`（`CLONE_VM | CLONE_VFORK`，满足 glibc `posix_spawn` 共享内存 `errno` 回传）实现沙盒内多进程 `fork()` / `vfork()` / `execve()`（含非主线程 `execve()` 线程组长晋升与 `mm_reset` 完整句柄/区间释放），接入 `KernelFutexWords` 支持 `set_robust_list` / `PTHREAD_MUTEX_ROBUST`（`EOWNERDEAD`）与 PI futex，`clone(CLONE_THREAD)` 每线程独立 OS `pthread` + 私有 `MAP_JIT` 代码缓存 + `map_gen` 跨线程 TLB/直连链失效同步（含 `MAP_SHARED` 双映射 W^X JIT 检测），以及完整 x86-64 Linux `rt_sigframe`（`XSAVE` 浮点现场、`DF` 进处理函数清零与 `rt_sigreturn` 还原、`SEGV_MAPERR`/`SEGV_ACCERR` 与 NX 取指 `PF_INSTR` 错误码、嵌套 `sigaltstack` `SS_ONSTACK` 与栈溢出 `force_sigsegv`）。

### AArch64 前端的浮点和 AdvSIMD（`arch/aarch64/advsimd.c`）

B2 跑 ReDroid 10（arm64）时，开机停在 `SIGILL`：`/vendor/bin/ipconfigstore` 的 `UADDLV h0, v0.8b`，
`surfaceflinger` 的 `SHLL v0.2d, v0.2s, #32`。这不是两条指令的事：AArch64 前端的两个兜底 helper
（`AARCH64_HELPER_FP_OP`、`AARCH64_HELPER_SIMD_OP`）只认一部分类，`emit_checked_helper` 在翻译时
探测 helper，不认的字以 `IR_TRAP_UNIMPLEMENTED` 结束块，guest 得到 `SIGILL`。

**做法。** 先量后做：`tests/arch/aarch64/lift_coverage.sh OUT [--cpu BASELINE] ROOT...` 把真前端
（`sources.txt` 的 `ir`、`ir-aarch64`、`softfloat3`、`abi`、`aarch64-decode`）链进一个宿主程序，
取 ROOT 下每个 AArch64 ELF 可执行节（没有节头时取 `PF_X` 段）里每个不同的字，单条翻译，记下
不能翻译的；再用 `llvm-mc` 给它们起名，按助记符和操作数的形状分组，分成三类：模型宣告的
（要做的）、模型不宣告或 EL0 下 Linux 也拒绝的（`arch/aarch64/insn_isa.c` 的要求不在
`--cpu` 的模型里，或系统寄存器、`SYS`、异常类的 EL1 编码；`llvm-mc` 只开模型的特性再解一遍，
作为 FP8、LUT、CPA、THE 这类表里没有的扩展的第二意见）、`llvm-mc` 也解不出的（代码节里的数据）。
它只读文件，不运行。

然后 `arch/aarch64/advsimd.c` 是一个完整的译码加执行：标量浮点（两源、一源、三源、比较、
条件比较和选择、立即数、与整数和定点数的转换，含 `FMOV` 的通用寄存器和 `D[1]`），AdvSIMD 的
全部类（三同、三异、两寄存器杂项、跨通道、成对、按立即数移位、按元素、复制、修改的立即数、
查表、排列、提取，及各自的标量形式），模型宣告的 AES、SHA-1、SHA-256、`PMULL`（64 位）。两个
helper 只是它的入口，id 不变，版本改成 2（结果变了，提前做好的代码按 id 加版本认 helper）。
浮点照 Arm ARM 算：SoftFloat 3e（`third_party/softfloat3`，线程局部的舍入和标志）按 FPCR 的
RMode 舍入，FZ 冲刷输入和输出的非规格化数（置 IDC、UFC），DN 给默认 NaN；NaN 先按 Arm 的规则
处理（信号 NaN 优先、再按操作数次序，`FPMulAdd` 的 `0 × ∞ + qNaN`），双精度到半精度和 `FCVTXN`
用"舍入到奇数"；FPSR 的 IOC、DZC、OFC、UFC、IXC、IDC 累积，饱和置 QC。估计值指令
（`FRECPE`、`FRSQRTE`、`URECPE`、`URSQRTE`、`FRECPX`）用架构给的表算法。FPCR 的 AHP、FZ16
当作 0：模型不宣告半精度运算（`fphp`、`asimdhp`），半精度只出现在转换里。

`lift.c` 一并改了几处译码：`LD1R`..`LD4R` 只认了不带偏移的一半且拒绝 `.1D`；单通道结构加载存储的
后变址掩码拒绝了 `R = 1` 的形式（`LD2`/`LD4` 的通道）；多结构加载存储、修改的立即数（o2）、
`EXT`（op2）、`UMOV`（Q 与元素大小）、标量浮点（M、S 位，`FCMP` 的 op）的掩码漏了位，把未分配的
编码当成了别的指令；`DC CVAC` 与 `DC CVAU` 一样是空操作。原生的 `SQADD`、`UQADD`、`SQSUB`、`UQSUB`
补上 QC（饱和结果与回绕结果不同时）。

**覆盖（`--cpu armv8-crypto`，B2 在 x86-64 宿主上的默认模型）。**

| 输入 | ELF | 不同的字 | 之前：宣告而不能翻译 | 之后 |
| --- | --- | --- | --- | --- |
| ReDroid 10 arm64 根（system、vendor、apex） | 1258 | 3 858 270 | 350 种形状，8 018 个字，出现 38 199 次 | 0 |
| 一个应用的 160 个 arm64-v8a `.so` | 160 | 1 937 484 | 373 种形状，5 271 个字，出现 22 554 次 | 0 |

之后仍不能翻译的：ReDroid 18 种形状、2 734 个字是模型不宣告的或 EL0 未定义的（`UDF`、
`asimddp` 的 `SDOT`、SVE、`LDAPUR*`、PAC），94 043 个字是数据；应用库 984 种形状（I8MM、MTE、
SHA-512、SHA-3、SM3/4、FCMA、半精度运算、LSE、SVE、RCPC……），34 420 个字是数据。

**检查。** `tests/linux/cross_aarch64_simd.c`（检查 L 的 `irjit-aarch64-simd`）把数据处理类
SIMD 和浮点的整个编码空间（第 28..25 位 `x111`，Rd = 0、Rn = 1，其余位全遍历，524 288 个字）和
结构加载存储（Rt = 0、Rn = x1、Rm 取 x2、x3、立即数，6 144 个字）每个字放进自己的可执行槽，
在六组输入（单、双、半精度的特殊值和随机通道，整数的边界，四种 RMode、FZ、DN）上运行，散列
全部 32 个向量寄存器、x0..x3、FPSR、NZCV 和存储写的内存，`SIGILL` 也计入；与
`qemu-aarch64 -cpu cortex-a53`（模型所宣告的那套特性）的输出逐组比较，没有 qemu 时比较 qemu
给出的总摘要。之前还检查几个手算的答案（`UADDLV`、`SHLL`、QC、FPSR 的标志、AES 的 S 盒）。
它与 qemu 一致之前找出的：未分配编码被执行（约 1.2 万个字）、原生饱和加减不置 QC、64 位饱和左移
不置 QC。由宿主自己算的标量浮点（`FADD` 一类，见下）只比 FPCR 为 0 的输入、不比 FPSR 的浮点
标志、NaN 换成默认 NaN。`tests/arch/aarch64/test_ir_diff.c` 加了一族 174 个模板（新的各类），
在 AArch64 宿主上与 CPU 比较（这里在 `qemu-aarch64 -cpu max` 下跑过，`IR_DIFF_COUNT=3000`
51 000 次一致）。

**没做的和没跑的。**
- 标量 `FADD`、`FSUB`、`FMUL`、`FDIV`、`FSQRT`、`FCVT`（单双之间）、`SCVTF`、`UCVTF`（W）、
  `FCVTZS`、`FCMP`、`FCCMP` 仍由 `lift.c` 降成宿主的浮点（快）：不看 FPCR，不置 FPSR 的浮点
  标志，NaN 一律默认 NaN（90-known-defects.md"引擎待办"）。
- 其余每条浮点和 AdvSIMD 指令都是一次 helper 调用，每次执行都重新译码。整数的置换已改成 IR（下一节）；
  向量浮点和 SHA-256 仍是 helper 调用。

### AdvSIMD 的置换写成 IR 的 v128 操作

ReDroid 10（arm64）里打开小红书时量了一次（`aarch64_simd_op` 按指令字计数，本地插桩，没有提交）：
surfaceflinger、launcher、systemui 的软件渲染里，落到 helper 的前几位是 `ZIP1`/`ZIP2`、`UZP1`/`UZP2`、
两个表寄存器的 `TBL`、`XTN`、`SHRN`、`USHLL`，和向量浮点（`FMUL`、`FADD`、`FCMGT`、`SCVTF`、`FCVTZS`）；
system_server 装 APK 时是 SHA-256（`SHA256H`/`H2`/`SU0`/`SU1`）和 `REV32`。

整数置换没有舍入、标志的问题，`lift.c` 的 `lift_simd_fast` 现在把它们写成 IR 已有的、x86 前端也在用的
v128 操作，不加新的 IR：

- 一般的做法是字节映射（`permute_bytes`）：结果的每个字节来自 Vn 或 Vm 的哪个字节，在翻译时算出，
  每个用到的源一次 `IR_VSWIZZLE`（下标 16 以上得 0），两个源的结果相或。`UZP1/2`、`TRN1/2`、
  `ZIP1/2`（Arm ARM 的定义逐元素照写）、`REV16`/`REV32`/`REV64`、`XTN`/`XTN2` 都是这样。
- `TBL`/`TBX` 一到四个表寄存器：第 r 个寄存器用 `idx - 16r`（按字节减，越界的都成了 16 以上）
  swizzle，结果相或；`TBX` 在 `idx >= 16n` 的字节保留 Vd（`max(idx, 16n) == idx`）。
- `SHRN`/`RSHRN`（及 `2`）：宽通道上（`RSHRN` 先加舍入常数，回绕不影响留下的低半）`IR_VSHRI`，
  再按 `XTN` 的字节映射取低半；`2` 形式只写 Vd 的高 8 字节。
- `USHLL`/`SSHLL`（及 `2`，即 `UXTL`/`SXTL`）：与零（无符号）或与符号掩码（`0 > x` 的 `IR_VCMPGT`，
  有符号）交错（`IR_VUNPCKL`/`H`），再 `IR_VSHLI`。不用 64 位通道的算术右移：x86-64 的 SSE 没有，
  发射器会退回 C。

检验：`irjit-aarch64-simd`（整个编码空间对 `qemu-aarch64` 逐位比较）通过；把 `ZIP` 的映射故意
写错（取另一半）时它失败，说明这条路径在被比较。微基准（这台 4 核虚拟机，`ZIP`/`UZP`/`TBL` 两表/
`XTN`/`USHLL`/`REV32`/`SHRN2` 混合的循环 2000 万次，`vmia run --root /`，交错两轮）：之前 3.37 s、3.95 s，
之后 0.55 s、0.66 s，输出与 qemu 相同。ReDroid 里同一个场景（开机、装 APK、打开小红书）之后，
surfaceflinger 的 helper 调用从约 6.5 亿次降到约 4.7 亿次，剩下的几乎都是向量浮点。

### AdvSIMD 的向量浮点：接到 `IrSimdCall` 上

剩下的向量浮点没有新写一套 IR 操作，而是接到 x86 前端已有的 `IrSimdCall`（`ir.h`）上：前端的
`IrGuest.simd_call` 把一次 helper 调用（参数都是常量）描述成通用的浮点操作，后端生成"守卫成立就
用宿主的浮点指令、否则照常调 helper"的代码。守卫在三个后端是同一个：控制字是默认值（最近舍入，
不冲刷，没有陷阱）且粘滞的"不精确"已置，每个操作数通道是规格化数或零（除数不能是零），每个结果
通道是大于最小规格化数的规格化数或精确的零（和；有零因子的积；被除数是零的商），比较只看操作数。
这样结果和 helper 的逐位相同，FPSR 也不会少置一个标志。

- **`IrSimdCall` 加了四个通用字段**：`lhs`（三操作数的第一个操作数，x86 前端填 `dst`）、`rhs_zero`
  （与零比较）、`half`（只算低 8 字节、高 8 字节清零：`2S`）、`control2/mask2/expected2`（第二个
  守卫字：AArch64 的控制在 FPCR，粘滞标志在 FPSR，是两个寄存器）。`ir_simd_call_extended` 说一个
  描述用没用到它们；arm64 宿主的发射器和 wasm 后端还不读这些字段，遇到就照常调 helper。
- **AArch64 前端**（`arch/aarch64/cpu_state.c` 的 `simd_call`）：`FADD`、`FSUB`、`FMUL`、`FDIV`、
  `FCMEQ`/`FCMGE`/`FCMGT`（寄存器）、`FCMGT`/`FCMGE`/`FCMEQ`/`FCMLE`/`FCMLT`（与零）、32 位通道的
  `SCVTF`、`FCVTZS`（整数），`2S`/`4S`/`2D`。控制字是 FPCR 的 RMode、FZ、DN 和陷阱使能位（掩码
  `0x03c09f00`）为 0；会舍入的再要 FPSR.IXC 已置。`emit_checked_helper` 的 helper 调用改成三个参数
  都是常量（原来后两个是 `IR_NONE`，后端认不出）。
- **x86-64 宿主的发射器**（`emit_x86_64.c` 的 `emit_x64_simd_float`）原来只做 AES、PCLMULQDQ、CRC32，
  现在照 arm64 发射器的语义做打包的加减乘除、比较、`CVTDQ2PS`、`CVTTPS2DQ`：`CMPPS` 和 `MOVMSKPS`
  算每个通道的类别，守卫不成立时跳到和普通 `IR_CALL` 一样的 helper 调用。只用 XMM0..XMM5 和 RAX、
  RCX、RDX、RSI、RDI、R8、R9（helper 调用前后它们本来就不留值）。x86-64 宿主上 x86 客体不走 IR JIT，
  所以这条路径现在只服务 AArch64 客体。

检验：`irjit-aarch64-simd` 多了两组输入（FPSR.IXC 预置、FPCR 为默认值，v1 分别是双精度和单精度），
原来的六组 FPSR 都从 0 开始，算术永远走 helper，测不到快路径；整个编码空间仍对 `qemu-aarch64` 逐位
比较，通过；把发射器里的 `ADD` 故意换成 `SUBPS` 时它失败。存的 qemu 摘要随之更新。
`tests/arch/ir_jit_cross_arch.sh`（逐块对照解释器）通过。微基准（这台 4 核虚拟机，`FMUL`/`FADD`/
`FCMGT`/`FSUB`/`FCVTZS`/`SCVTF` 的 `4S` 循环 2000 万次，交错两轮）：之前 13.62 s、13.65 s，之后
2.23 s、2.23 s，输出与 qemu 相同。

没做的见下一节的末尾。

### 融合乘加、按元素、定点转换、最值，以及整数的三不同、移位立即数组

Android 冷启动的剖析（surfaceflinger、launcher、小红书；RenderThread 里 SwiftShader 生成的光栅化例程）
里还走 helper 的，浮点是 `FMLA`/`FMLS`（向量和按元素）、按元素的 `FMUL`、定点数的 `FCVTZS`/`FCVTZU`/
`SCVTF`/`UCVTF`（如 `4f30fc00`）、`UCVTF`、`FMIN`/`FMAX(NM)`；整数是 `simd_three_diff`（占全部 CPU
的 4.9%）、`simd_shift_imm`（1.5%）、`simd_two_misc`（0.8%）。浮点的仍接 `IrSimdCall`，整数的仍是
x86 前端已有的 v128 IR，没有新的 helper：

- **`IrSimdCall` 又加了四个通用字段**，都算进 `ir_simd_call_extended`（arm64 宿主的发射器和 wasm
  后端遇到就调 helper）：`src_lane`（第二个操作数是 `src` 的某一个通道广播到每个通道：按元素的
  形式）、`fbits`（定点数的小数位）、`int_unsigned`（无符号整数）、`signed_zero`（`MIN`/`MAX` 里
  -0 小于 +0，与操作数次序无关：Arm 和 IEEE 754-2019 的语义；没有它就是 x86 `MINPS` 的"相等取
  第二个"）。
- **`FMLA`/`FMLS`** 描述成 x86 前端已有的 `IR_SIMD_FMA`（`fma_order` 2：`dst = mask_reg * src + dst`，
  `mask_reg` 是 Vn；`FMLS` 是 `fma_kind` 2，`-(Vn * Vm) + Vd`，和 helper 的 `(-Vn) * Vm + Vd` 逐位相同），
  x86-64 发射器用宿主的 `VFMADD231Px`/`VFNMADD231Px`（CPUID 有 FMA 且 OS 开了 AVX 状态才用，否则调
  helper）。守卫和 arm64 发射器的 FMA 一样：三个操作数都是规格化数或零，结果是大于最小规格化数的
  规格化数，或者是精确的零且有一个因子是零（此时结果就是加数本身，精确）。融合的结果只舍入一次，
  宿主和 helper（SoftFloat 的 `mulAdd`）一样；不融合的乘加即使守卫证明了"不溢出"也不等于融合，
  所以这里不用 `MULPS`+`ADDPS`。积和加数相消得到的零、以及很小的结果都交给 helper（判断不了是不是
  下溢）。
- **按元素的 `FMUL`/`FMULX`/`FMLA`/`FMLS`**：先 `PSHUFD` 广播 Vm 的那个元素，再做向量运算。`FMULX`
  只在"无穷乘零"上和 `FMUL` 不同，守卫排除了无穷，所以向量和按元素的 `FMULX` 都按 `MUL` 做。
- **转换**：`UCVTF`（32 位通道）用 `(x >> 16) * 2^16 + (x & 0xffff)`：两项都精确，只有最后的加法
  舍入一次，所以是正确舍入的；定点数再乘 `2^-fbits`（结果的绝对值至少 `2^-32`，是规格化数，乘
  2 的幂精确）。`FCVTZS`/`FCVTZU` 的定点形式先乘 `2^fbits`（操作数是规格化数或零，放大精确，溢出成
  无穷的通道过不了范围检查），再 `CVTTPS2DQ`；无符号的要 `-1 < x < 2^31`（`(-1, 0)` 截成 0，Arm
  也是 0 且只置 IXC），`[2^31, 2^32)` 交给 helper。都要 FPSR.IXC 已置。64 位通道的转换（SSE 没有
  打包的 int64 转换）仍调 helper。
- **`FMAX`/`FMIN`/`FMAXNM`/`FMINNM`**：没有 NaN 时四者相同，不舍入，FZ 为 0 时也不置任何标志
  （不冲刷输入），所以只要求 FPCR.FZ 为 0、两个操作数都不是 NaN（`CMPORDPx`），不要求 IXC，
  无穷和次正规数都可以。`MAXPx(a, b)` 和 `MAXPx(b, a)` 只在两个零时不同（各取第二个），两者按位与
  就是 +0 除非都是 -0；`MIN` 用按位或。
- **整数**（`lift.c`，v128 IR）：三不同组的 `S/UADDL`、`S/UADDW`、`S/USUBL`、`S/USUBW`（窄的一半用
  `VUNPCKL/H` 加零或符号掩码扩宽，`widen_half`）、`S/UABDL`、`S/UABAL`（窄通道里 `max - min` 是精确的
  差，再零扩展）、`ADDHN`/`SUBHN`/`RADDHN`/`RSUBHN`（宽和的高半，`narrow_lanes`）；`MULL`/`MLAL`/`MLSL`
  原来就有。移位立即数组的 `S/USRA`、`S/URSHR`、`S/URSRA`（舍入：`(v >> s) + v 的第 s-1 位`，等于
  `(v + 2^(s-1)) >> s` 而不会在通道里溢出，`shift_right`）、`SLI`、`SRI`（保留 Vd 被移空的位），
  以及饱和窄化 `SQXTN`/`UQXTN`/`SQXTUN`、`SQSHRN`/`UQSHRN`/`SQSHRUN` 和它们的舍入形式（到 1 或 2 字节
  的元素：`VPACKSS`/`VPACKUS`，`UQXTN` 先 `VMINU`；通道"缩窄再扩宽回来不等于自己"时置 FPSR.QC，
  `narrow_sat`；到 4 字节的仍调 helper）；两寄存器杂项的 `CMGT`/`CMGE`/`CMEQ`/`CMLE`/`CMLT #0`。
  原来的 `SQADD` 等置 QC 的代码改用同一个 `or_qc`。
- **x86-64 发射器补了 SSE 没有的移位**：字节的 `VSHLI`/`VSHRI`（按字移位，再用一个同样移位的全 1
  字取出每个字节自己的掩码）、字节的 `VSARI`（字节复制成字 `b << 8 | b`，算术右移 count + 8，
  `PACKSSWB` 回去）、四字的 `VSARI`（逻辑右移，或上左移 64 - count 的符号）、字节的 `VEXTMUL`
  （扩宽成字后 `PMULLW`）。原来这些都走 `x64_op_uses_val_helper` 的 C 调用；8/16 位通道的扩宽乘加
  和 `USHR` 是 SwiftShader 最常见的。

检验：`irjit-aarch64-simd` 又多了两组输入（FPSR.IXC 预置，每个寄存器都是"中等大小"的单精度或
双精度：多数在 2^-7 到 2^8 之间，有小整数和 ±0，偶尔夹一个特殊值），让整条向量的融合乘加、转换、
最值能走快路径；还加了五个已知答案（两种符号的零的 `FMAX`/`FMIN`；一个分开乘加会舍入成 1、融合
则精确的 `FMLA`；`(-1, 0)` 的定点 `FCVTZU`；大于 2^31 和 2^24 + 1 的 `UCVTF`），都先在 qemu 上验过。
整个编码空间对 `qemu-aarch64` 逐位比较，通过；存的 qemu 摘要更新。逐条做了变异检验（每条新路径
故意改坏一处：FMA 的种类、广播的通道、最值的与/或、`UCVTF` 的低半、`FCVTZU` 的 -1 检查、两个
方向的定点比例、`USRA` 的累加、舍入位、`ADDHN` 取高半、`CMLT`/`CMEQ`/`CMGE #0`、`SLI`/`SRI` 的保留
掩码、三种饱和的 QC、`UQXTN` 的 `VMINU`、`VPACKSS`/`VPACKUS`、`ABDL` 的零扩展、`ADDL`/`ADDW` 两个
操作数的符号、`RADDHN` 的舍入、字节乘的符号扩展、字节移位的掩码、字节算术移位的打包、四字算术
移位的符号），每一处都让测试失败。`tests/arch/ir_jit_cross_arch.sh`，检查 A、B、C、D、E、G、W、X
通过。

微基准（这台 4 核虚拟机，x86-64 宿主、AArch64 客体，`vmia run --root /`，交错两轮，2000 万次）：
浮点的循环（`FMLA`/`FMLS` 4S，按元素的 `FMLA`/`FMLS`/`FMUL`，定点 `FCVTZS`/`SCVTF` #16，`UCVTF`，
`FCVTZU`，`FMAX`，`FMINNM`）之前 26.61 s、24.84 s，之后 0.77 s、1.13 s；整数的循环（`UADDL`、`UMLAL2`
8 位通道、`UABDL`、`USRA`、`URSHR`、`ADDHN`、`UQXTN`、`SQRSHRN`、`CMLT #0`、`SLI`、`UADDW`、
`USHR` 16B）之前 29.93 s、31.17 s，之后 0.67 s、0.90 s；输出（含 FPSR）与 qemu 相同。

没做的：标量浮点的旧快速路径（`lift.c` 第 5 节，不看 FPCR、不置 FPSR，90-known-defects.md）还没有
换成这套守卫；64 位通道的整数与浮点转换、`[2^31, 2^32)` 的 `FCVTZU`、成对的 `FMAXP`/`FADDP` 等、
`FRECPS`/`FRSQRTS`、`FABD`、标量的按元素形式仍调 helper；到 4 字节元素的饱和窄化、`SQDMULL` 一族、
`PMULL`、`SQSHL`/`UQSHL`、`SRSHL`/`URSHL` 等按寄存器的移位仍调 helper；x86-64 发射器的 `IR_SIMD_FMA`
只接 `fma_order` 2、不接标量和 `maddsub`；arm64 宿主和 wasm 后端不接新字段（遇到就调 helper，
只编译过）。改动之后 ReDroid 没有重新开机，Android 里的 helper 调用次数没有重新统计。
- 半精度运算、dotprod、RDM、FHM、FCMA、JSCVT、BF16、I8MM、SHA-3、SHA-512、SM3、SM4 拒绝
  （模型不宣告）；`MRS` 读 ID 寄存器仍返回 0。
- 只在 Linux x86-64 上跑过（B2）；wasm 的 AArch64 worker 和 Windows ARM64、macOS 的 IR 路径
  链接了同一个 `advsimd.c`，只编译过或没编译过；改动之后 ReDroid 没有重新开机。

### AArch64 的 SHA-256 指令：`IR_SIMD_SHA256`

ReDroid 里 system_server 装 APK（验签名）时，`aarch64_simd_op` 约 5.87 亿次调用几乎都是
`SHA256H`/`SHA256H2`/`SHA256SU0`/`SHA256SU1`。它们没有舍入和标志，结果只由三个向量寄存器决定，
所以和 AES、PCLMULQDQ 一样接到 `IrSimdCall` 上，不加 IR 操作、不加守卫：

- **`ir.h`**：新的 `IR_SIMD_SHA256`，`sha_kind` 是 `IR_SHA256_HASH`/`HASH2`/`SU0`/`SU1`，语义照 Arm ARM
  写在枚举旁（d 是 `dst`，读也写；n 是 `lhs`；m 是 `src`）。`ir_simd_call_extended` 对它总是真：
  不认识它的后端（wasm.c，以及以后的）照常调 helper。
- **AArch64 前端**（`arch/aarch64/cpu_state.c` 的 `simd_call`）：三寄存器 SHA 的 opcode 4..6 和
  两寄存器 SHA 的 opcode 2。SHA1 的六条没有接：Intel 的 `SHA1RNDS4` 自己加 K、要 E 预先加进 W、
  通道顺序相反，`SHA1MSG1`/`MSG2` 也只做 Arm 的一部分，换算不是一两条指令；profile 里也不显著。
- **x86-64 宿主**（`emit_x86_64.c` 的 `emit_x64_sha256`）：CPUID 叶 7 的 EBX 第 29 位
  （`X64_FEAT_SHA`，不需要 OS 的状态位）且有 SSSE3 时生成，否则调 helper。只用 XMM0..XMM3。
  - `SHA256SU0` 就是 `SHA256MSG1`。
  - `SHA256SU1` = `SHA256MSG2(d + {n1,n2,n3,m0}, m)`：`PALIGNR` 取 `{n1,n2,n3,m0}`，`PADDD` 加 d。
    MSG2 只读源的高两个通道，后两个结果用前两个结果的 sigma1，和 Arm 的定义一样。
  - `SHA256H`/`H2`：Arm 的一半状态是 `{a,b,c,d}`、`{e,f,g,h}`（通道 0 是 a、e），一条指令四轮；
    `SHA256RNDS2` 的源是 `{f,e,b,a}`（ABEF，通道 0 是 f），目的是 `{h,g,d,c}`（CDGH），XMM0 低两个
    通道是两轮的 W+K，结果是新的 ABEF，而旧的 ABEF 正是新的 CDGH。所以：两次 `SHUFPS`（0x11、0xBB）
    把 Arm 的两半变成 ABEF、CDGH，`RNDS2`，`PSHUFD` 0x0E 把 W+K 的第 3、4 个移到低位，两半交换
    再 `RNDS2`，最后一次 `SHUFPS` 取回 `{a,b,c,d}`（H，0xBB）或 `{e,f,g,h}`（H2，0x11）。两边的轮函数
    都是 FIPS 180-4 的 Ch、Maj、Σ0、Σ1，W+K 都在外面加好，结果逐位相同。`H` 和 `H2` 各算一遍同样的
    四轮（Arm 的指令本来如此），没有把相邻的一对合起来。
- **AArch64 宿主**（`emit_aarch64.c`）：`a64_host_has_sha2()`（Apple 上总有；别处按编译时的
  `__ARM_FEATURE_SHA2`/`__ARM_FEATURE_CRYPTO`，和 `a64_host_has_crypto` 一样保守）时生成同一条指令
  （`aarch64_asm.h` 的 `a64_vsha256h`/`h2`/`su0`/`su1`，编码和汇编器的逐字相同），只用 v0..v2；
  `a64_call_is_pure_inline_simd` 也认它。这台机器是 x86-64：只编译过（检查 B、D、G），没有运行。

检验：`irjit-aarch64-simd` 原来就遍历这四条指令（Rd 0、Rn 1、Rm 0..31，八组输入），现在它们走
新路径，整个编码空间仍对 `qemu-aarch64` 逐位相同，存的摘要不变（`407a03edbf2fc777`）；已知答案里
加了用这四条指令（intrinsics，循环里由编译器分配寄存器，碰到 v8 以上未钉住的寄存器）算 SHA-256：
"abc" 对 FIPS 180-4 的摘要，4 KiB 数据从 13 个起始状态对同一程序里的 C 实现。故意把 H 的最后一个
`SHUFPS` 写错（0xBB 改 0xBE）或把 SU1 的 `PALIGNR` 改成 8 时，已知答案和编码空间的摘要都不对。
`tests/arch/ir_jit_cross_arch.sh` 通过；检查 A、B、C、D、E、G、X 通过（X 的 `test_ir_diff` 要
AArch64 宿主，跳过了）。没有 SHA 扩展的 x86-64 宿主上走的是原来的 helper，这里没法关掉 CPUID 位
单独跑。

微基准（这台 4 核虚拟机，Intel Xeon 2.30GHz，有 SHA-NI；`vmia run --root /`，交错）：
寄存器上 `SHA256H`/`H2`/两对 `SU0`+`SU1` 的循环 2000 万次（1.2 亿条 SHA 指令）：之前 1.41 s、1.29 s
（另一次三轮 1.26、1.27、1.25 s），之后 0.19 s、0.15 s（0.16、0.17、0.16 s），约 8 倍，输出与 qemu
相同。用 intrinsics 的 SHA-256 算 128 MiB：之前 1.66 s、1.71 s，之后 0.70 s、0.68 s；把四条 SHA
指令换成普通向量加和异或的同一个循环 0.62 s，即 SHA 指令本身从约 1.05 s 降到约 0.07 s，剩下的是
装载、`REV32`、加 K。改动之后 ReDroid 没有重新开机量 system_server。

### x86-64 后端的整数指令选择（`emit_x86_64.c`，`IR_JIT_SHARE_DISK_VERSION = 12`）

此前每个整数操作都是「两个操作数装入 `RAX`/`RCX`，运算，结果搬回分配的寄存器」，常量先物化，比较先做出 0/1 再被分支重新 `test`。现在的做法：

- **寄存器不变式**。`i8`/`i16`/`i32` 的值在 64 位寄存器（和它的 `values[]` 槽）里零扩展存放，与 `ir.h` 对值的规定一致。所以整数 `ZEXT` 不产生代码：结果就是操作数（`X64RegAlloc.alias`）。唯一的例外是 `TRUNC`：当它的每一处使用都只读其类型的低位时（`x64_use_bits` 按使用者逐个判定：同宽的算术与逻辑、`PUT`/`STORE` 的值、`SEXT` 的源、32 位比较等），它同样是操作数的别名，高位保持原样；凡是需要高位为零的使用（更宽的比较、`i8`/`i16` 的右移、C helper、间接跳转目标等）都会让这个 `TRUNC` 变成真实的 `mov r32,r32` / `movzx`。别名在需要 `values[]` 槽时（冷操作恢复读取）在原位置把根值存进自己的槽。
- **直接在分配的寄存器上运算**（`emit_x64_int_binop`/`_andn`/`_unop`/`_shift`）：两地址形式，只有当结果寄存器不是第一个操作数的寄存器时才有一次 `mov`；可交换的操作在结果寄存器等于第二个操作数时交换；`a - b` 在结果占用 `b` 时写成 `neg; add`。常量是立即数（`x64_val_imm`：对 64 位操作要求可由 `imm32` 符号扩展得到；随块移动的地址 `IR_CONST_PC` 不是立即数），加常量与三地址加法用 `lea`，乘常量用 `imul r, r, imm`，移位与循环移位按常量计数（计数对宽度取模）。32 位形式自动清零高半，`i8`/`i16` 的结果运算后 `movzx`。`PUT` 常量是 `mov [state+off], imm`，访存快路径的 `STORE` 直接从值的寄存器或立即数写入。
- **寄存器的复用**。分配器在给结果分配之前先释放在本操作结束生命期的值（`x64_ra_init` 第 4 遍），并优先把结束于此的操作数的寄存器给结果，于是 `v2 = add v0, v1`（`v0` 到此为止）就是一条 `add`。发射器的每个分支都先读操作数再写结果。
- **比较与使用者融合**（`X64_DEFER_CMP`）。一个整数比较的所有使用都是块的条件分支、`EXIT_IF` 或标量 `SELECT` 的条件时，不生成 0/1：每个使用处重新发出 `cmp`/`test`，紧接 `jcc`/`cmovcc`（`emit_x64_cond_flags`）。比较的操作数的生命期延长到这些使用处（`x64_ra_use`）。只被这样的「与 0 比较」使用一次的 `AND` 变成 `test`（`X64_DEFER_TEST`）。`cmp` 与其使用者之间只有 `mov`（装入常量用不改标志的 `mov r, imm`，不用 `xor`）；直连链与预算代码都在 `jcc` 之后。真正需要 0/1 的比较（例如写入 NZCV 槽）是 `cmp; setcc r8; movzx`。条件不是被延迟的比较时是 `test r, r; jne`。
- **值跨越访存留在寄存器里**。快路径模式下，走内联快道加块尾冷存根的 `LOAD`/`STORE`/`STORE_STATE` 不再算作一次 C 调用（`x64_op_uses_mem_stub`）：存根在调用 C 慢路径前后自己保存、恢复那些生命期越过该访存的 caller-saved 池寄存器（`X64RegAlloc.gpr_live`，与活跃 XMM 同一块 16 字节对齐的栈区；先恢复寄存器与 `RSP`，再判断故障并跳向尾声）。故障精确性不依赖寄存器内容：客体访存故障只经 C 慢路径报告，冷操作恢复（`ir_jit_recover_cold`）只读 `values[]`，被冷操作读取的值照旧有 `need_mem` 槽。区间探测改用内存操作数形式（`sub rdx,[ext.base]; cmp rdx,[ext.limit256]`），地址用 `lea`。
- **优化器**（`opt.c`，所有后端共享）：可交换操作（`ADD`/`MUL`/`AND`/`OR`/`XOR`/`EQ`/`NE`）的常量规范到第二个操作数，于是 `0 | x`、`0 + x`、`-1 & x`、`1 * x` 与 `x | 0` 一样被恒等消除，各后端的立即数形式也只需看第二个操作数。

位置无关性不变：没有新增的自身绝对地址或代码修补，重定位项仍只有 `emit_x64_ptr` 的 `movabs`。

测量（4 核 x86-64 虚拟机，同一个静态 AArch64 musl 基准，各 9 轮交替运行取最小值，单位秒；机器上有其他负载，单次波动可达 ±30%）：

| | 整数循环 | 访存 | libc（`snprintf`+`strlen`） |
| --- | --- | --- | --- |
| 本机原生（同一源码的 x86-64 构建） | 0.39 | 0.33 | 0.13 |
| 之前 | 2.93 | 0.43 | 3.43 |
| 指令选择（第 1 步） | 1.39 | 0.33 | 2.81 |
| + 比较融合（第 2 步） | 1.26 | 0.35 | 2.74 |
| + 值跨越访存留在寄存器（第 3 步） | 1.25 | 0.30 | 2.56 |
| + 优化器常量规范化（第 4 步） | 1.20 | 0.30 | 2.55 |

基准热循环的块（9 条客体指令，45 个 IR 操作）：之前 825 字节、分支前约 150 条宿主指令；现在 569 字节、分支前 43 条。

验证：`tests/arch/x86_64/test_host_emit_x86_64.c` 的 `test_x64_isel`（6000 个混合宽度随机块 × 3 组状态，两种发射形式、三种访存后端，含立即数边界、常量与变量移位、`TRUNC`/`ZEXT`/`SEXT` 链、同操作数、越界与只读页故障及其间的冷 `PUT`；六种比较 × 四种宽度 × 五种操作数形式在 15×15 个边界值上分别作为值、`SELECT` 条件、`EXIT_IF` 与分支使用，比较与使用之间隔着会改标志的运算；占满寄存器池的值跨越走 C 慢路径与发生故障的访存）与 `test_ir_opt_commutative_constant`；故意破坏新路径（交换操作数后的条件码、存根不恢复寄存器、`imm32` 符号扩展判定）时这些测试分别失败。

没有做的：

- 跨块的寄存器驻留与多块区域；客体寄存器仍在每个块的出口写回 `state`，入口读出。
- 标志位的表示：当时前端把 NZCV 逐位算成四个 0/1 写入状态槽（每位一次 `cmp; setcc; movzx; mov`），后端没有把宿主标志与客体标志对应起来。后来做了，见下面「条件标志」一节。
- `i8`/`i16` 的移位与循环移位、除法、`CLZ`/`CTZ`/`POPCNT`/`BSWAP`、原子操作与全部浮点/向量分支仍是 `RAX`/`RCX`/`RDX` 上的旧形式。
- 4 参数形式（`ir_x64_emit`，无快路径上下文）的访存仍算作调用。
- 别名与延迟比较的分析（`x64_use_bits`、`x64_ra_use`）只在 x86-64 后端；AArch64 后端有自己的立即数折叠与三地址直出，两者尚未提到共享层。

### 块出口：链接槽（`emit_x86_64.c`、`ir_jit.c`、`ir_jit_fast.h`，`IR_JIT_SHARE_DISK_VERSION = 14`）

此前每个可链接的出口都走 1024 项的链接表（`IrJitFastCtx.chain`，按目标 PC 散列）：直接跳转约 10 条宿主指令加预算的读、判、减、写；调用再加一次返回栈压栈，而压进去的返回块地址也是从同一张表查的；返回先比栈顶，再查表。表按 PC 散列，冲突的两个热块互相顶替，每次都回到 C 调度循环。

**先数再改**（`--debug ir-jit-exits`，在已有的调试开关表里；计数时不链接，每个块都回调度器，由 `ir_jit.c` 的 `count_exit` 按出口种类归类，并模拟链接表与返回栈是否会命中；进程结束时打印 `[ir-jit-exits]` 一行，括号里是链接表不会命中的次数）：

| 负载（AArch64 客体） | 自循环 | 直接跳转 | 条件分支 | 直接调用 | 间接调用 | 返回 | 其他间接跳转 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 基准整轮（整数、访存、浮点、libc） | 1.11 亿 | 44 | 3.62 亿（600 万未命中） | 2.70 亿（200 万） | 200 万 | 2.72 亿（返回栈全中） | 800 万 |
| busybox `sh` 计数循环 30 万次 | 0.83 亿 | 0.13 亿（120 万） | 4.11 亿（4916 万） | 1.00 亿（1440 万） | 120 万（90 万） | 1.01 亿（返回栈全中） | 0.25 亿（330 万） |
| `head -c 20000000 /dev/zero` | — | — | 0.40 亿 | 0.40 亿 | — | 0.40 亿 | 0.40 亿（PLT 式间接跳转） |

结论：条件分支、调用、返回三者占绝大多数，返回栈几乎全中；shell 循环里约一成出口因散列冲突落回调度器。所以四种出口一起改成不经散列的形式，而不是只改其中一种。

**链接槽**。发射后的代码不改写（它位置无关、跨进程共享、落盘），所以块与块的连接放在数据里：每个线程一张链接槽表（`IrJitFastCtx.links`，65536 个 `IrJitLink {key, body}`，`key` 是目标 PC 加 1，0 为空），每个出口在表里有一个固定下标，是发射时写进代码的常数：`(block->link_base + 序号) & 0xFFFF`。序号 0 是终结指令的目标（跳转、条件成立的一支、间接跳转的站点缓存），1 是条件不成立的一支或调用的返回地址块，2 起是块内的旁路出口（`IR_EXIT_IF`）。`link_base` 在发射前分配：共享块取自共享区头里的原子计数器（`ir_jit_share_take_links`，所以同一份共享代码在每个进程、每个线程里用同一组下标，槽的内容各线程自己的）；私有块取自 `IrJit.link_next`，从表的后半段起，随 arena 冲刷归零。两个块的下标回绕后相同也只是互相顶替：槽里带着目标 PC，出口先比再跳。

出口的代码（x86-64）：

- 都先 `sub qword [fast+budget], 1; jb`：预算为 0 的出口不碰槽也不碰返回栈，直接填 `IrExit` 返回（先把减掉的加回去）。预算的语义与界限不变：每次进入 `ir_jit_run` 的一个块最多再链接 `max_blocks - ran - 1` 个（上限 4095），`ir_jit_step` 为 0，所以单步、异步信号和调度器的介入点与之前相同。没有把预算检查挪到回边上：见「没有做的」。
- 直接出口：`mov rdx, [fast+links]; lea rcx, [rax+1]; cmp rcx, [rdx+槽]; jne 询问; jmp [rdx+槽+8]`。
- 调用：把自己的 1 号槽（返回地址块）压入返回栈（槽空时压一个任何返回都对不上的项），再按直接或间接出口走。返回地址块在调用块第一次被调度器进入时就翻译并填槽（`link_call_return`），之后每次调用的压栈就是两次读两次写，不再查散列表。预算为 0 离开的调用由 `ir_jit_run` 代为压栈（`push_call_return`）。
- 返回：比返回栈顶的 PC，相同则弹出并 `jmp [栈顶+8]`；否则走链接表（旧路径）。
- 其他间接跳转：自己的 0 号槽当站点缓存（上次去的目标）；对不上走链接表；槽空则询问。
- 询问：把槽下标加 1 写进 `fast->link_req`，退回调度器。调度器照常找到下一个块，若它可以链接（`slot_chainable`：只读代码且受代际保护，或客体自报改写范围）就把它填进那个槽（`link_to_slot`）。`IrJit.link_exits` 在第一次见到非零 `link_req` 时置位，所以不发 `link_req` 的发射器（AArch64 宿主）下调度器的行为与之前完全相同。

**失效**。链接槽与链接表、返回栈同生共死：`ir_jit_chain_flush` 现在也清空所有链接（`ir_jit_links_flush`），它的每个调用点因此都覆盖到：初始化、`ir_jit_enable_fast`、`ir_jit_flush`、arena 冲刷的两处、`sync_fast_ctx`（映射代际、属主或内存上下文变了：`mprotect`、`munmap`、`exec`；以及客体自报代码改写的计数变了）、`take_code_sync`。单个槽被别的块占用或重编译时（`slot_unlink_chain`）只撤掉指向它的链接：每填一个链接记一条日志（`IrJitLinkNote`，每线程 32768 条），同一目标的日志串成链挂在 `IrJitSlot.link_head` 上，撤销按链走；日志满了就全清重来；全清只把日志里记过的槽清零，并换一个纪元（`link_epoch`），旧纪元的链头作废。

**块缓存**。改完出口后 shell 循环仍有每次迭代约 24 次回到调度器重新收养共享块：2 路组相联、4096 个槽的块缓存里，热块多于 2 个的组在循环里互相顶替，每顶替一次就撤一次链接。改为每组 `IR_JIT_WAYS` = 4 路、替换最久未查到的（`IrJitSlot.used` 对 `IrJit.use_clock`），AArch64 客体每线程 8192 个槽；`ir_jit_flush` 跳过从未用过的槽。该循环里重新收养降到 0。

每线程的内存：链接槽表 1 MiB、日志 256 KiB、块缓存 3.4 MiB（之前 1.7 MiB），都是按需触碰的匿名内存；共享块的下标连续分配，所以一个程序触碰的链接槽页数与它翻译过的块数成正比。

位置无关性不变：没有代码修补，没有新增重定位项；代码里新增的只是槽下标常数。

测量（4 核 x86-64 虚拟机，同一台机器上另有任务在跑，负载 2 到 5；改前改后交替运行，秒，括号外是最小值、括号内是中位数；`--debug no-translation-cache`）：

| | 本机原生（同一源码的 x86-64 构建） | 之前 | 之后 |
| --- | --- | --- | --- |
| 基准：整数循环（12 轮，单独运行） | 0.40 | 1.32（1.60） | 1.19（1.46） |
| 基准：libc（`snprintf`+`strlen`，7 轮） | 0.19 | 3.23（3.58） | 2.91（3.22） |
| 基准：访存（7 轮） | 0.27 | 0.37（0.44） | 0.33（0.50） |
| 基准：浮点（7 轮） | 0.08 | 0.80（0.89） | 0.78（1.03） |
| busybox `sh` 计数循环 30 万次（7 轮） | 未运行 | 10.46（12.99） | 6.11（7.25） |
| busybox `head -c 20000000 /dev/zero \| gzip \| sha256sum`（7 轮，三个进程的 CPU 时间） | 未运行 | 1.64（1.72） | 1.38（1.67） |
| busybox `ls -lR /etc /lib` 20 次（10 轮） | 未运行 | 0.47（0.54） | 0.46（0.53） |

噪声大：同一构建的单次结果相差可到 ±30%，访存与浮点两行的差别在噪声之内（这两段几乎没有块出口）。只有链接槽、块缓存还是 2 路 4096 槽时的一组交替运行（3 到 4 轮最小值）：整数 1.39 → 1.26，libc 3.07 → 2.62，shell 循环 10.35 → 8.72；shell 循环其余的提升来自块缓存。四种出口是一起改的，没有逐项分别测量。

验证：

- `tests/arch/ir_jit_cross_arch.sh`（检查 X）：直接出口链接后目标随代际变化而改写、目标的槽被别的块占用（不变代际）、`ir_jit_flush`；两个互相链接的块组成的循环在预算 64、101、1、4 下恰好运行那么多块且状态是该处的状态，其间 `ir_jit_step` 一步一块；一个间接跳转站点在两个目标间交替，再改写、再占用被记住的目标；预算为 1 的调用之后返回栈顶仍是返回地址块。这些用例只在 AArch64 客体（x86-64 宿主）一侧。
- `tests/linux/cross_aarch64_link.c`（检查 L 的 `irjit-aarch64-link` 与 `irjit-aarch64-link-warm`，后者用前一次落盘的翻译）：运行时生成的 A 页直接跳到 B 页，循环调用到每个出口都链接上之后，B 被原地改写（`mprotect` 写 `mprotect`）、被同地址的新映射替换、在可写可执行状态下改写（靠客体的缓存刷新）、条件分支两支都链接后各自改写、一个调用点在两个目标间交替后改写、`munmap` 后必须在 B 处 `SIGSEGV`；以及链接代码空转时定时器信号 20 次逐一送达。期望输出与 `qemu-aarch64` 的输出相同（有 qemu 时现场比对）。
- 用例确实咬人（各破坏一次后恢复）：`ir_jit_chain_flush` 不清链接槽时，单元测试以 -43 失败，客体测试的「rewritten」「replaced」「rewritten in place」「both ways」各行都是旧代码的值；`slot_unlink_chain` 不撤链接时单元测试以 -46 失败；出口不扣预算时单元测试崩溃。`munmap` 那一行在第一种破坏下仍然通过（A 在此之前被重译过），所以它没有被证明能单独抓住这类错误。

没有做的、没有运行的：

- 预算仍在每个出口上扣一次（内存里的一次读改写），没有只放在回边与调用返回上：那样需要证明任何无回边的链接路径长度有界，而间接跳转的站点缓存能连成任意长的环。
- 多块区域与跨块的寄存器驻留。整数循环里每块约 6 个周期的下限来自经过内存的依赖链：状态里的 PC、预算、返回栈顶，以及每块出口写回、入口读出的客体寄存器。
- AArch64 宿主的发射器（`emit_aarch64.c`）没有改，仍走链接表；`engine/aot/ir_wasm.c` 没有改。链接槽的数据结构、分配与失效都在共享层（`ir_jit_fast.h`、`ir_jit.c`、`ir_jit_share.c`），另一个发射器接入时只需发 `link_req` 与读槽。
- AArch32 客体的出口计数没有单独测（它走同一个发射器与调度器，检查 L 的 `irjit-aarch32-*` 覆盖其正确性）。
- libc 一段里出口之外更大的两块没有动（不在出口路径上）：AArch64 `STP` 先以两次 8 字节写入状态暂存区、再以一次 16 字节读取回来，触发存储转发失败；以及 `simd_across` 等 C helper。
- 未运行：macOS、Windows、WebAssembly 各宿主的构建与测试只经检查 B 的交叉编译，没有运行；AArch64 Linux 宿主上的 `ir_jit_cross_arch.sh` 反向一侧没有运行。

### 标量浮点：同一个 `IrSimdCall`，`scalar` 加 `zero_rest`

AArch64 的标量浮点里 `lift.c` 第 5 节自己降成 IR 的只有 `FADD`/`FSUB`/`FMUL`/`FDIV`/`FSQRT`、单双精度间的
`FCVT`、`SCVTF`、W 寄存器的 `UCVTF`、`FCVTZS`、`FCMP(E)`/`FCCMP(E)`（这些不看 FPCR、不置 FPSR，
90-known-defects.md）和不算数的 `FMOV`/`FABS`/`FNEG`/`FCSEL`；其余的每条都调 `AARCH64_HELPER_FP_OP`
（SoftFloat）：`FMADD`/`FMSUB`/`FNMADD`/`FNMSUB`、`FMAX`/`FMIN`/`FMAXNM`/`FMINNM`/`FNMUL`、`FRINT*`、
`FCVT{N,P,M,A}{S,U}`、`FCVTZU`、X 寄存器的 `UCVTF`、定点转换、半精度的 `FCVT`、`FJCVTZS`。AArch32 的 VFP
（`arch/aarch32/vfp.c`）每条算术都是这个 helper 的一个 AArch64 字，加减乘除也是。编译器把 `a * b + c`
合成 `FMADD`，所以普通的双精度循环几乎每次迭代都调 helper。

现在这个 helper 的调用也由前端的 `simd_call` 描述（`arch/aarch64/cpu_state.c` 的 `scalar_fp_call`；
AArch32 的 `simd_call` 把 VFP 的字原样交给它，守卫不变，因为 VFP 的字在 FPCR 下执行，FPCR 装着 FPSCR 的
控制位），没有新的机制，`IrSimdCall` 加了：

- `zero_rest`：和已有的 `scalar` 一起用，结果是通道 0，目的寄存器其余的通道清零（AArch64 的 Sd/Dd；
  x86 的 `ADDSS` 是保留）。这时操作数是 `lhs` 和 `src`；`fma_order` 2 的加数是 `lhs`（`FMADD` 有四个
  寄存器：`dst = mask_reg * src + lhs`；向量的 `FMLA` 本来就填 `lhs = dst`）；转换里的整数是通用寄存器的
  64 位槽（`TO_INT` 整个写，按 `int64` 说的宽度零扩展；`FROM_INT` 读那个宽度）。
- `negate`：结果取反（`FNMUL`）。
- `IR_SIMD_ROUND` 和 `round_mode`（`IR_ROUND_*`：就近取偶、向下、向上、向零、就近远离零）：`FRINT*`，
  标量 `TO_INT` 也用它（`FCVTMS` 等）。
- `exact_ok`：第二个守卫字是客体的粘滞"不精确"标志；它没置的时候，后端如果能判断结果是精确的，也可以
  自己算。
- 这些都算进 `ir_simd_call_extended`：arm64 宿主的发射器和 wasm 后端遇到就照常调 helper（只编译过）。

前端的守卫：按 FPCR 舍入的（融合乘加、加减乘除、开方、`FNMUL`、`UCVTF`）要 FPCR 的默认值和 FPSR.IXC
已置（或 `exact_ok`）；`FMAX`/`FMIN`/`FMAXNM`/`FMINNM` 只要 FZ 为 0（没有 NaN 时四者相同，不舍入）；
`FRINTN/P/M/Z/A` 和到整数的转换自己带舍入方式，不读 RMode，只要 FZ 为 0（被冲刷的操作数是另一个值，
还置 IDC），转换另要 IXC；`FRINTI` 再要 RMode 为 0；`FRINTX` 是置"不精确"的 `FRINTI`，要 IXC。

x86-64 宿主（`emit_x64_simd_scalar`）用标量指令，只动 XMM0..XMM4 和 RAX、RCX、RDX，操作数从钉住的
向量寄存器或用 `MOVSS`/`MOVSD` 只取那个元素（前面按元素写的 store 能转发）。守卫看结果就够：

- **算术**（`ADDSx`/`SUBSx`/`MULSx`/`DIVSx`/`SQRTSx`，`VFMADD231Sx` 一族：`FMADD` 是 kind 0，`FMSUB` 2，
  `FNMADD` 3，`FNMSUB` 1；没有 FMA 的宿主调 helper，绝不拆成乘和加）：宿主的结果是大于最小规格化数的
  规格化数时，客体的结果逐位相同且不置新标志——无效运算和 NaN 操作数的结果是 NaN，除零和上溢是无穷，
  下溢（舍入前判微小）的结果不超过最小规格化数；FZ 为 0 时次正规操作数在客体里不置标志，宿主按
  IEEE 754 照算。零结果只有和、开方、有零因子的积、被除数是零的商是精确的，其余的（下溢成零的积、
  相消的融合和）以及 NaN、无穷、次正规结果都调 helper。比较在通用寄存器里做（位模式左移一位后一次
  无符号比较）。
- **`exact_ok`**：FPSR.IXC 没置时先 `LDMXCSR` 默认值（清宿主的标志；发射的代码本来就假定这个控制字），
  算完 `STMXCSR` 看 PE：宿主没有舍入就用它的结果，舍入了就调 helper（它置 IXC，之后不再碰 MXCSR）。
  只做精确运算的程序（值都是整数的双精度）因此不会每条都调 helper。临时的字压在栈上。
- **`FRINT*`**：`ROUNDSx`（SSE4.1，没有就调 helper）。就近远离零 `ROUNDSx` 没有：`t = trunc(x)`，再加
  `trunc(2 (x - t))`（`x - t` 精确且绝对值小于 1），最后把 x 的符号或回去（-0 和 (-0.5, 0) 得 -0）；
  无穷在这条路上得 NaN，和 NaN 一样调 helper。
- **最值**：和向量的一样，两个次序的 `MAXSx` 相与（`MINSx` 相或），有 NaN 调 helper。
- **到整数**：先按方式 `ROUNDSx`（向零不用），再 `CVTTSx2SI`；有符号的结果是"整数不定值"（只有符号位）
  时调 helper（NaN、超范围，以及恰好是最小整数的）；无符号的按 int64 转，32 位的要高 32 位是 0，64 位的
  要非负，`[2^63, 2^64)` 调 helper；`(-1, 0)` 舍入后是 0 的在客体里也是 0。
- **X 寄存器的 `UCVTF`**：最高位是 0 时就是 int64，`CVTSI2Sx` 舍入一次；否则调 helper。

检验：`irjit-aarch64-simd` 加了标量扫描（`scalar_sweep`）：上面每个字（Rd 0、Rn 1、Rm 2、Ra 3）在边界值的
全部组合上（零、次正规、最小规格化数及其邻居、舍入的中点、各整数类型的界、最大数、无穷、quiet 和
signalling NaN、积会下溢/上溢/相消的操作数；一个和两个操作数各 57 个值，三个操作数 21 个值的立方），
十种 FPCR/FPSR 设置（默认且 IXC 已置、标志全清、除 IXC 外全置、全置、三种非默认舍入、FZ、DN、三者一起），
每个字每种设置一行摘要，对 `qemu-aarch64` 逐行比较，共 700 行，全部相同；没有 qemu 时比存的总摘要
（`scalar words`）。另加五个已知答案。原来的整个编码空间也仍然相同。变异检验 21 处（FMA 的种类表、
舍入方式表、最值的与/或、`FNMUL` 的取反、无符号 32 位的范围检查、远离零的加倍和符号、单双精度的
最小规格化数界、零因子检查、`UCVTF` 的符号检查、`FRINTX` 的 IXC、单双精度的清零、有符号的不定值检查、
转换的 FZ、FMA 的 IXC 和 FPCR、两处 NaN 检查、PE 检查），每一处都让测试失败；只有"不先清 MXCSR"不让
结果变（那样只是总走 helper）。AArch32 这边 `test_a32_diff` 原来的 VFP 用例 FPSCR 是随机的，几乎不走快
路径（把标量加法故意改成减法它照样通过），所以加了 `g_vfp_plain`（就近舍入、无 FZ/DN、IXC 已置，操作数
多是中等大小）：21217 个用例对 `qemu-arm` 0 处不同，把加法、开方、除法分别改坏各有 415、28、49 处不同。
"非零除以无穷得零也收下"这一处变异两个测试都没有发现（那个零是精确的，只有次正规数除以大数下溢成零时
才不同，随机用例没有碰到；乘法的同一个检查由标量扫描盖到）。

微基准（这台 4 核虚拟机，x86-64 宿主有 FMA3/AVX2，`vmia run --root /`，交错三轮，"之前"是整数指令选择
之后的同一棵树）：`d = d * 1.0000001 + 0.5 / (i + 1)` 五千万次（`UCVTF`、`FDIV`、`FMADD`）：之前 4.39、
5.43、5.94 s，之后 1.03、0.97、0.94 s，原生 0.07 s；混合循环两千万次（`FMADD`/`FMSUB`、`FRINTM/A/X/Z`、
`FMAXNM`/`FMINNM`、`FCVTZU`/`FCVTMS`/`FCVTAS`、X 的 `UCVTF`，单双精度）：之前 17.35、15.30、15.43 s，之后
1.70、1.87、1.78 s，原生 0.27 s；同两个程序编成 armhf：5.51/5.95 s 到 1.03/1.03 s，36.51/35.79 s 到
11.69/14.95 s。单条的循环五千万次：`FMADD` 2.91 到 0.20 s，`FCVTZU` 4.41 到 0.28 s，`FCVTMS` 4.59 到 0.34 s，
结果全是整数（IXC 从不置）的 X `UCVTF` 加 `FMADD` 4.18 到 0.97 s，`FMAXNM` 2.68 到 0.84 s，`FRINTM` 3.36 到
2.17 s，`FRINTA` 2.87 到 2.09 s（这台机器上同时有别的任务，各轮之间有两三成的起伏）。后三个剩下的时间不在这些指令上：循环里的 `FMUL`/`FADD` 仍是 `lift.c` 的 IR，x86-64 发射器对
"往钉住的向量寄存器写 8 字节"（`put_vreg_scalar` 的两次 `IR_PUT`）的做法是把八个钉住的寄存器全部写回
状态再读回来，每条标量结果两次；`d += (double)i` 这样只有 `SCVTF` 和 `FADD` 的循环每次迭代约 42 ns。试过
把 `FADD`/`FSUB`/`FMUL`/`FDIV` 也改成调这个 helper（于是走上面的标量路径，并且变得精确）：第一个微基准
0.95 到 0.57 s，混合循环 1.64 到 0.97 s，`FRINTM` 的循环 1.63 到 0.45 s（这三组是整数指令选择合入之前量的）；没有提交，因为别的后端不认这些
描述，会变成每条都调 helper，而且该修的是 `IR_PUT`。

没做的：`lift.c` 自己降成 IR 的那几条（见本节开头）没有动，仍不精确（上面说的写回开销后来在 `IR_PUT` 上修了，
见「钉住的向量寄存器的部分读写」一节）；标量的
`FCMP`/`FCCMP` 没有接（AArch32 的 `VCMP` 仍调 helper）；定点的标量转换、半精度、`FJCVTZS`、`[2^63, 2^64)`
的无符号转换、恰好是最小整数的有符号转换、相消成零的融合和、次正规结果仍调 helper；x86 前端的标量形式
（保留高位的 `ADDSS`）在 x86-64 发射器里仍不做；arm64 宿主的发射器和 wasm 后端不认新字段（只编译过）；
没有 SSE4.1 或没有 FMA 的宿主走的是 helper，这里没法关掉 CPUID 位单独跑。存的翻译版本
（`IR_JIT_SHARE_DISK_VERSION`）升到 13，旧文件不再使用。

### 条件标志：四个槽不变，写它们的是宿主的标志（`IR_JIT_SHARE_DISK_VERSION = 14`）

ARM 客体的 N、Z、C、V 在状态里各是一个 `uint32_t`，值只有 0 和 1（`arch/aarch64/cpu_state.h`）。这个布局和
含义没有动：信号帧、`ptrace`、快照、`MRS`/`MSR`、C helper 读写的还是这四个槽，任何时刻槽里的值就是客体
可见的值，没有需要在边界上换算的第二种表示。变的是这四个值怎么算、怎么写、怎么被条件用到。

**IR 层（所有后端共享）**

- 新增两个纯操作 `IR_ADDV`、`IR_SUBV`（`ir.h`，排在操作表末尾，原有编号不变）：`a + b`、`a - b` 按 `sty`
  （`i32`/`i64`）有符号溢出时为 1。定义在 `ir_ops.h`（`ir_op_addv`/`ir_op_subv`），解释器、JIT 的冷值补算
  （`ir_jit_fast.h` 的求值表里加了两个 `case`）、`ir_check.c`、常量折叠与 CSE 都认它。arm64 宿主是
  `adds/subs` 到零寄存器再 `cset vs`；wasm 是 `((a ^ r) & (b ^ r)) >> (n-1)` 一类的内联式子，与此前前端自己
  写的式子等价，不调 helper。
- `IrGuest.flags_bool`：声明标志区（`flags_offset`/`flags_size`）里的每个 `i32` 槽只存 0 或 1。AArch64 和
  AArch32 客体置位；x86 客体不置位。后端可以据此只读写槽的低字节。写这些槽的 C 代码本来就规范到 0/1
  （`aarch64_cpu_state_set_pstate`、`advsimd.c` 的 `set_nzcv`）。
- 前端共用一个入口 `aarch64_lift_addsub()`（`arch/aarch64/lift.h`）：不带进位的加减，标志写成固定的形状
  `n = (res <s 0)`、`z = (res == 0)`、`c = (rhs <=u lhs)`（减）或 `(res <u lhs)`（加）、`v = SUBV/ADDV(lhs, rhs)`。
  AArch64 的 `ADDS`/`SUBS`/`CMP`/`CMN` 和 AArch32 的 `ADDS`/`SUBS`/`RSBS`/`CMP`/`CMN` 都走它；AArch32 的 N
  也改成 `res <s 0`（原来是 `res >> 31`）。
- 优化器（`opt.c`）把「由标志组合出的条件」还原成一次比较：
  - 比较的取反：`c ^ 1`、`c == 0` 变成相反的比较（`EQ`↔`NE`，`LTU(a,b)`↔`LEU(b,a)`，`LTS`↔`LES`），`c != 0`
    就是 `c`（`opposite()`）。前端读回标志槽再取反（`B.NE`、`CSEL ... NE`、IT 块的 else）经块内的
    `GET`/`PUT` 转发后都落到这里。
  - 减法标志的两位组合（`flags_condition()`）：`n == v` 是 `rhs <=s lhs`（GE），`n != v` 是 `lhs <s rhs`（LT），
    `c & ~z` 是 `rhs <u lhs`（HI），`(rhs <=s lhs) & ~z` 是 `rhs <s lhs`（GT）；LS、LE 是它们再取反。AArch32
    前端的条件一律是「读槽再组合」，靠这一步变成一次比较；AArch64 前端在同一条指令序列里还有自己的
    `FlagHint`，跨指令丢了 hint 时也靠它。
- 块内的死标志本来就由 `opt.c` 的死 `PUT` 消除处理（被同块后面的写覆盖、中间没有读也没有出口的 `PUT`
  变冷，只在出错时补算），没有改；现在一组标志变冷后，剩下的只是结果本身的那条 `add`/`sub`。

**x86-64 后端（`emit_x86_64.c`）**

- 宿主标志描述 `X64EmitState.hf`：记下最近一条设置标志的指令是什么（`cmp a, b` / `sub`，或 `add a, b`，或
  只定义了 Z、S 的逻辑运算）、操作数和结果是哪些 IR 值、以及此后代码写到了哪里。只有当 `hf.pos` 等于当前
  发射位置时它才有效；不改标志的指令（`mov`、`lea`、`setcc`、`movzx`、读写状态槽）发完后用 `x64_flags_kept`
  把位置跟上，其余任何发射都让它自动失效，不需要逐处作废。告诉 `x64_flags_kept`「这段不改标志」的代码里，
  每一条指令都得真的不改：取操作数用 `x64_use_keep_flags` / `emit_load_val_ex(..., keep_flags = 1)`，常量 0
  发成 `mov r32, 0` 而不是 `xor`（见下面「`PUT` 里的 `xor` 毁掉宿主标志」）。
- `x64_flags_hold()`：一个比较若能由当前宿主标志直接回答，就不再发 `cmp`：同操作数或交换操作数的六种比较、
  结果与 0 的比较（ZF/SF）、加法的进位（`res <u lhs`，CF）、`ADDV`/`SUBV`（OF）。于是一条 `CMP x, y` 是
  一条 `cmp` 加四条 `setcc byte [state+off]`；`SUBS` 是 `sub` 加四条 `setcc`。
- 被延迟的比较（`X64_DEFER_CMP`）现在也可以喂给写标志槽的 `PUT`（`x64_use_takes_flags`）：`setcc m8` 直接
  写槽的低字节（`x64_setcc_disp`），高三个字节按 `flags_bool` 本来就是 0。读标志槽是 `movzx r32, byte`。
  常量写槽是 `mov byte [..], imm8`。
- 只被「与 0 比较」使用的 `SUB` 不计算结果（`X64_DEFER_SUB`），每个使用处是 `cmp`；`AND` 的 `X64_DEFER_TEST`
  放宽到多个这样的使用。结果的标志有人要用的 `ADD`/`SUB` 不走 `lea`（`X64RegAlloc.want_flags`）。
- 所以客体的 `CMP x, y; B.cond`：标志在块内死掉时是一条 `cmp` 加一条 `jcc`；活着出块时是 `cmp`、四条
  `setcc m8`、`jcc`（`setcc` 不改标志，`jcc` 仍用同一次 `cmp`）。

**没有采用的做法**

- 惰性标志（状态里存「最近一次设标志的操作和操作数」）与打包的 NZCV 字（`lahf`/`seto` 一类）：都要改状态
  槽的含义，信号帧、快照、`ptrace`、C helper、解释器、另外两个后端的每个读写点都得换算，打包格式还是
  宿主相关的；而 `setcc m8` 四条的代价已经接近一次打包存储。
- 在后端里按树形匹配前端写的溢出式子（`((a ^ r) & (b ^ r)) < 0`）：脆，前端稍改就失配；改成 IR 里一个有
  定义的操作，各后端各自选指令。
- 跨块的标志活性（出口处不写后继块会覆盖的标志）：没有做。块可以在任何块边界被异步信号打断、被失效
  重译或换成另一个后继，出口处少写的标志在信号帧里就是错的；在这套机制下没有便宜又站得住的证明办法。
  活着出块的标志照旧全部写回。

**测量**（4 核 x86-64 虚拟机；同一机器上另有别的任务在跑，负载 1.5 到 8，单次波动 ±30%，故取交替运行的
最小值，单位秒；基准是一个没有调用的标志密集小程序：Collatz、插入排序、双字加减、二分查找、
`min`/`max`/`abs` 选择；「原生」是宿主编译器对同一源码的 x86-64 构建，编译器不同，只作量级参考）：

| | collatz | sort | carry | bsearch | select |
| --- | --- | --- | --- | --- | --- |
| 原生 | 0.45 | 0.06 | 0.21 | 1.32 | 0.42 |
| AArch64 之前（7 轮） | 0.60 | 0.85 | 0.52 | 1.10 | 0.46 |
| AArch64 现在 | 0.46 | 0.52 | 0.41 | 1.01 | 0.29 |
| Thumb 之前（5 轮） | 1.58 | 0.79 | 0.39 | 1.44 | 0.47 |
| Thumb 现在 | 1.21 | 0.60 | 0.35 | 1.24 | 0.47 |

上一节那个基准的热循环块（9 条客体指令）：45 个 IR 操作、569 字节、分支前 43 条宿主指令，变成 41 个操作、
509 字节、分支前 26 条；其中标志部分是 `cmp; sets; sete; setae; seto; je`。那个基准的整数循环本身以调用和
返回的分派为主，12 轮交替的最小值 1.29 到 1.26 s，在噪声之内。

**验证**

- `test_host_emit_x86_64.c`：`test_x64_flags`（带 `flags_bool` 标志区的测试客体；6000 个随机块 × 3 组状态，
  两种发射形式、三种访存后端：设标志的运算后跟 1 到 5 个比较，取操作数、交换、结果与 0、结果与操作数
  八种配对和包括 `ADDV`/`SUBV` 在内的八种比较，写槽、读回、取反、组合、`SELECT`、`EXIT_IF`、分支，中间夹着
  保持和破坏宿主标志的操作以及会出错的访存；然后是 ARM 前端的形状在 19×19 个进位与溢出边界值上的穷举；
  以及标志全部变冷后在其后出错的块），`test_ir_opt_inverted_comparison`，`test_ir_opt_flag_conditions`
  （十二种写法的六个条件各自变成对操作数的一次比较，并与从操作数直接算出的条件一致）。
- `test_ir_emit_aarch64.c` 的 `test_diff_overflow_ops`：arm64 发射器的 `ADDV`/`SUBV`。本机不是 arm64，
  是用 zig 交叉编译后在 qemu-aarch64 下手工跑的（通过）；`tests/arch/aarch64/test_ir_diff.c`（单条指令的块对
  真实执行，含 NZCV）同样手工在 qemu-aarch64 下跑了 3400 与两组 51000 个用例，无差异。这两个在 x86-64
  宿主的检查 X 里不运行。
- `tests/arch/aarch32/test_a32_diff.c`（检查 X，对 qemu-arm）：21217 个用例，含 IT 块与逐条指令成块的模式，
  无差异。
- 检查 L 新增 `irjit-aarch64-flags`、`irjit-aarch32-flags-arm`、`irjit-aarch32-flags-thumb`
  （`tests/linux/cross_flags.c`）：每种设标志的形式（AArch64 46 种，AArch32 39 种，含 `CCMP`/`CCMN` 链、
  `ADCS`/`SBCS` 链、`CSEL` 族、`FCMP`、IT 块内再设标志）在边界操作数对上、从四种初始 NZCV 出发，记录 `MRS`
  读回的 NZCV、每个条件码经选择（Thumb 上是 IT 块）和经分支的结果（后者落在只读不写标志的后继块里）；
  比较与使用之间出错时信号帧里的标志（处理函数还改写它们）；标志全冷时出错的帧；系统调用里到达的信号的帧；
  定时器信号打断循环时帧里的标志。输出与 qemu 对同一文件的输出逐字相同，并存为
  `cross_flags.aarch64.txt`/`cross_flags.aarch32.txt`（没有 qemu 时只与存的比，有 qemu 时两者都比）。
- **`PUT` 里的 `xor` 毁掉宿主标志（已修）。** `IR_PUT` 发完后调 `x64_flags_kept`，但它取操作数用的是
  `x64_use`，常量 0 在那里发成 `xor eax, eax`：ZF=1、CF=0。能走到这条路的是往钉住的向量寄存器写整数的
  `emit_x64_put_vpin_part`（`movq xmm, rax`，常量不能作立即数）。于是 AArch64 的
  `cmp w8, #0x45; movi v0.2d, #0; csel w8, w8, w22, lo` 发成 `cmp r9d, 0x45; setcc ×4; xor eax, eax;
  movq xmm8, rax; cmovae r9d, esi`，`cmovae` 读到的是 `xor` 的标志，恒取 w22。`hidl_vec::resize`
  内联后正是这个形状，ReDroid 10 的 keystore（`authToken2HidlVec`）每次走到都从空指针拷 0x45 字节而崩溃。
  现在 `PUT` 的各条路取操作数都用 `x64_use_keep_flags`；`IR_JIT_SHARE_DISK_VERSION` 升到 19，
  之前留在盘上的翻译不再取用。验证：`test_x64_flags` 第 4 段（带 `flags_bool` 且有钉住
  向量寄存器的测试客体 `xflagpin_guest`：比较写四个标志槽之后、`SELECT` 与分支之前夹一个 `PUT`，九种目标
  × 五种来源 × 两种宽度）在修之前 252 处不一致；检查 L 的 `irjit-aarch64-closure`
  （`tests/linux/cross_aarch64.c` 的 `flags_kept`：`cmp` 与 `csel`/`cset`/`b.cond` 之间夹 `movi`、`fmov dN, xzr`、
  `fmov sN, wzr`、`movi dN, #0`、`fmov dN, xM`）在修之前以 `flags_kept: 1` 失败。arm64 后端没有这个问题：
  它不记宿主标志描述，装常量的 `movz`/`movk` 也不改标志。
- 故意改坏后的结果：把一处条件映射改错（结果与 0 的 `LTS` 取 `NS` 而不是 `S`）时
  `test_host_emit_x86_64` 报 19135 处不一致；`flags_condition` 的 GE 不交换操作数时单元测试 160 处失败、
  两个 AArch32 客体用例失败；`x64_flags_hold` 不检查发射位置（用了过期的宿主标志）时单元测试 254 处不一致、
  三个客体用例全部失败；出错时不补写冷的标志 `PUT`（`ir_jit_fast.h`）时单元测试 1610 处不一致、三个客体
  用例的 `fault-dead` 一行不同。

**没做的、没跑的**

- 跨块标志活性（见上）。
- 带进位的 `ADCS`/`SBCS`/`RSCS` 仍是原来的式子（两次无符号比较相或、异或与式的溢出），`CCMP`/`CCMN` 仍是
  对每个标志各做一次 `SELECT`；AArch32 的移位进位、乘法的标志没有动。
- AArch32 条件执行的指令（`cond` 不是 AL 且没有整块跳过时）写标志是 `SELECT(cond, 新值, 旧值)`，不匹配上面
  的形状，仍逐位计算。
- 单步：这条路径上的单步就是逐条指令成块（`max_insns = 1`），由 `test_a32_diff` 的 `MODE_SINGLE` 和手工跑的
  `test_ir_diff` 覆盖；没有经 `ptrace(PTRACE_SINGLESTEP)` 或调试器服务对 ARM 客体跑过。
- 定时器信号那一项只能证明「被打断处帧里的标志正确」，打断点落在哪由运行时决定（块边界），不保证落在
  比较与分支之间；确定性的那几项（出错、系统调用里的信号）覆盖了比较与使用之间的帧。
- arm64 宿主：只在 qemu-aarch64 下跑了上面两个测试，没有在真机上跑，也没有量；arm64 发射器没有做
  宿主标志复用，`flags_bool` 它不看。wasm 后端：`tests/wasm/ir_wasm_diff.c` 的随机 IR 块加进了 `ADDV`/`SUBV`，
  `tests/wasm/ir_diff.sh`（检查 V 的一步）手工在 Node 里跑过，无差异、没有模块被拒；检查 V 整体在这棵树和
  改动之前的树上都在构建 `vmia.wasm` 时失败（`worker/wasm_x86_64.c` 的一个初始化器缺字段，与本改动无关，
  没有动），所以 wasm 里的客体没有跑，也没有量。
- x86 客体前端不受影响（不置 `flags_bool`，也不生成 `ADDV`/`SUBV`），它的标志表示没有动。

### 钉住的向量寄存器的部分读写（`emit_x86_64.c`，`IR_JIT_SHARE_DISK_VERSION = 15`）

x86-64 发射器在快路径形式下把客体的前八个向量寄存器整块钉在 `XMM8..XMM15`（`IrGuest.vpinned_offsets`）：块内
寄存器是准的，状态里那 16 字节是旧的。对整个寄存器的 `GET`/`PUT`（`IR_V128`）和从基址读 `i32`/`i64` 一直是
寄存器上的指令；其余任何碰到钉住区域的读写，原来的做法是「把八个钉住的寄存器全部写回状态，对状态做这次
读写，（写的话）再把八个全部读回来」。AArch64 的标量结果恰好是这样的写：`put_vreg_scalar` 是两次 `IR_PUT`
（值写低 8 字节，0 写高 8 字节），于是每条标量浮点结果是 16 次 `movdqu` 存、16 次 `movdqu` 取，外加两次
经内存的存取转发。IR 没有问题，其他后端也没有这个代价，所以只改发射器，IR 和前端不动：

- `emit_x64_put_vpin_part`：`i64` 写到钉住寄存器的低半且紧跟着（中间只隔常量、冷操作、死操作）把常量 0
  写到高半时，是一条 `movq xmm_pin, r64`（高半自动清零），后一个 `PUT` 不再发码；单独写低半是
  `movq xmm0, r64; movsd xmm_pin, xmm0`（高半保留）；单独往高半写 0 是 `movq xmm_pin, xmm_pin`；往高半写值
  是 `movq xmm0, r64; punpcklqdq xmm_pin, xmm0`（AArch32 的奇数号 D 寄存器）；`i32` 写到最低 4 字节是
  `movd xmm0, r32; movss xmm_pin, xmm0`。只用 SSE2。
- 其余的部分写（`i8`/`i16`、不在这些位置上的 `i32`、跨两个寄存器的）和所有的部分读：只写回（并读回）与这段
  字节重叠的那一两个钉住寄存器（`emit_x64_vpins_spill_span`/`_load_span`），不再是八个。

上一节例子里 `FDIV` 的结果写回从 34 条指令（32 条 `movdqu`）变成一条 `movq %r8, %xmm11`；那个块从 1274 字节、
入口之后 263 条指令变成 973 字节、197 条（剩下的 `movdqu` 是块入口、出口和 helper 调用前后的整组存取）。

测量（同一台 4 核虚拟机，另有任务在跑，负载 3 到 5；交替运行 5 轮的最小值，秒；「之前」是上一节「条件标志」
之后的树；「原生」是宿主编译器对同一源码的 x86-64 构建，编译器不同，只作参考）：

| AArch64 客体 | `d += (double)i` | `a*k+b; b/k; c+=a-b` | 单精度乘加除 | `floor`+`fmax` | 浮点数组读写 | 前述基准的 fp 段 |
| --- | --- | --- | --- | --- | --- | --- |
| 原生 | 0.03 | 0.15 | 0.09 | 0.09 | 0.07 | 0.10 |
| 之前 | 1.15 | 1.15 | 2.31 | 1.47 | 2.29 | 0.96 |
| 现在 | 0.16 | 0.27 | 1.41 | 0.16 | 1.48 | 0.29 |

同一程序编成 Thumb（armhf，3 轮）基本不变（0.98/0.84、0.39/0.34、4.06/3.17、0.38/0.29、4.36/4.56）：VFP 的
差别在各轮的起伏之内。没有逐块看它们剩下的时间在哪；AArch64 的单精度和数组那两项也没有看。

验证：`test_host_emit_x86_64.c` 的 `test_x64_vpin_parts`（一个钉四个向量寄存器的测试客体；6000 个随机块 × 2 组
状态、三种访存后端、优化与否：标量结果的两次写的各种次序与间隔、任意宽度写读任意字节位置含跨两个寄存器、
整寄存器的读/运算/写、读状态的 helper 调用、出错的访存与提前出口，对解释器；并数了只含一次标量结果写的块里
向量寄存器到状态的存储条数）；`irjit-aarch64-simd`（检查 L，对 qemu 的逐字比较，含标量字的边界值扫描）与
`tests/arch/ir_jit_cross_arch.sh` 的逐块对照（x86 客体的 XMM 同样钉住，`MOVSD`/`MOVQ`/`MOVSS` 的部分写走新路径）。
故意改坏时：单独写低半时清掉高半，`test_x64_vpin_parts` 1831 处不一致；跳过了后一个 `PUT` 而前一条没有清
高半，3828 处；不在寄存器上做，存储条数检查失败（6 条而不是 4 条）。

没做的：`i32` 写到非最低位置、`i8`/`i16` 的写和所有部分读仍经内存（一存一取或一存），没有用 `pinsr`/`pextr`
（要 SSE4.1 的分支）；标量浮点值本身仍在通用寄存器里往返（`movq r, xmm` / `movq xmm, r` 各一次），`lift.c`
的这几条仍是整数类型的 IR；`IR_STORE_STATE` 碰到钉住区域时仍整组写回；arm64 发射器和 wasm 后端没有动
（它们没有这个代价）。没有在别的宿主上跑。

### 地址空间的内核知识：按范围失效（`IrJitSpace`，`ir_jit.c`、`worker/cross_aarch64_elf.c`，`IR_JIT_SHARE_DISK_VERSION = 18`）

客体的内核就是 vmia 自己（`core/mm`）：每次 mmap、mprotect、munmap、madvise、调试器的写，都先经它。它知道哪段
内存变了，所以引擎不必在每个块上重新确认「代码没变、页还在」。此前只有一个代次（`map_gen`）：变一次，线程的
每个块下次被查到时都重读代码比较一次，TLB、链表、链接槽全清。

**量出来的**（arm64 ReDroid 10 开机，4 核，`perf record -a -g`，帧指针构建；计数来自 `--debug shadow-stats`，
fork 的子进程带着父进程的计数，所以各进程之和偏大，只比前后）：

| | 之前 | 现在 |
| --- | ---: | ---: |
| 执行的块 | 1869 M | 1869 M |
| 进 `lookup_or_compile` | 19.6 M | 10.4 M |
| 重读代码比较（`slot_code_matches`） | 6.0 M | 0 |
| 槽被别的块挤掉 | 3.05 M | 0.56 M |
| 从池里按文件找（读代码、比较字节） | 3.26 M | 1.01 M |
| 从地址空间已找到的表里取 | — | 0.33 M |
| 链表整清 | 9962 | 384 |

之前代次变的原因：有可执行内存的变动 211 次，新建共享视图 9509 次（每个进程约 170 次，Binder、ashmem、
图形缓冲区）。`memcmp` 的 4.2% 里 3.5% 在池的查找（`entry_bytes_match_host`），0.7% 在 `slot_code_matches`；
`accessible` 的 3.9% 里 2.4% 来自 TLB 未命中（`guest_page_host`）；`guest_tree_region` 大半来自
`guest_extent_host`，它 55–92% 的时候答「这里没有区间」。

**现在的规则**，每条写成「内核保证什么；什么事件让它作废」：

1. *块的代码没变。* `IrJitSpace.code` 是一个带范围的日志（`IrCodeSync`，32 项），它的计数就是代次。块上次核对
   以来的每个事件范围都不碰它，就不重读（`slot_code_matches`）；日志翻过去了或碰到了才读。保证：翻译只来自可执行
   内存，块所在的映射不可写、不共享、同一文件没有共享视图时，它的字节只能被映射的变动改。事件：
   `ExecHooks.invalidate`（munmap、覆盖映射、mremap、mprotect、丢页的 madvise、`/proc/pid/mem` 与 ptrace 的强制
   写，都在改之前、地址空间写锁下调用）范围内有可执行内存时记一条；`ExecHooks.shared_view` 见第 3 条；execve
   全部作废（`ir_jit_space_reset`；原来 `cross_exec` 用空范围调 `invalidate`，什么也不做）。
2. *页还在、权限没变*（TLB 与 `stk_ext`/`rw_ext`）。`IrJitSpace.memory` 记每个 `invalidate` 的范围，不管有没有
   代码；线程下次进 `ir_jit_run` 时只丢这些范围（`ir_jit_tlb_forget`），超过 32 条才全清。这同时修了一个错：
   代次只为可执行范围变之后，数据页 mprotect 成只读或 munmap 后，TLB 里的旧项还在，客体的写直接落到宿主页上
   （宿主 SIGSEGV，worker 死）。`guest_extent_host` 答「没有」时带回整个区域的范围，记在
   `IrJitFastCtx.no_ext_lo/hi`，同一区域不再问；同一个事件作废它。
3. *私有可执行文件映射的字节不被别的视图改。* 同一地址空间里新建一个可写（或能变成可写：没有
   `GUEST_SHARED_NO_WRITE`/may-not-write）的共享文件视图时，`cross_aarch64_space_shared_view` 找出映射同一文件
   （设备号、inode）的私有可执行映射，只让它们的范围作废，并把文件记进 `CrossAArch64Space.shared_files`：此后
   这些映射算「可写」（`region_code_writable`），不进池，按 IC IVAU / cacheflush 的日志核对。认不出文件身份的
   共享视图让所有文件映射都算可写。原来每个共享视图都让全部块作废，而且只在建视图那一刻：之后经视图写的代码，
   只要私有映射自己不可写，就永远看不到（`code_events` 的第 4 步在旧代码上失败）。为了让引擎能看到新视图映射的
   是什么，`core/mm/mm.c` 的 `map_new` 改成记录区域之后再调 `exec_shared_view`，`MAP_FIXED` 那条路径原来不调，
   现在也调。
4. *地址空间里已经核对过的池块*（`IrJitSpace.found`，2^16 项的两路表；每项两个字：池内偏移 + 运行地址与制作
   地址之差，和核对它时 `code` 的计数）。一个线程从池里按文件、偏移找到并比较过字节的块，同一地址空间的别的
   线程（和它自己被挤掉之后）按 pc 直接取，不问文件身份、不查池的目录、不比较：条件同第 1 条，那一项的计数
   以来的事件都不碰它（碰到的、比日志还旧的，回到池里重新找、重新比较）。保证同第 1、3 条。事件只记日志，
   不扫表。两个字之间没有锁：写的线程都持着地址空间的读锁，它核对到写入之间计数不会动。宿主 fork 的子进程
   原样继承这张表和线程自己的槽、链接（内存相同）。
5. 槽改小了（72 字节；线程自己的块的 `IrBlock`、解释器代码、原字节移到按需分配的 `IrJitOwn`，串成一条链，
   销毁和清私有代码时只走这条链，不碰没用过的槽），键单独放一个数组（一组 4 个键一条缓存行），AArch64 线程的
   槽从 2^13 加到 2^15。

**x86-64 后端的 `IR_STORE_STATE`（16 字节）**：AArch64 的 `STP Xa, Xb` 是两次 8 字节 `PUT` 到状态的暂存槽再一条
16 字节的 `IR_STORE_STATE`；发射器原来用一次 `movdqu` 读这 16 字节，读不到存储缓冲里两条 8 字节写的转发，每个函数
的序言都等一次。现在 16 字节的拷贝是经 RDX 的两次 8 字节读写（32 字节的仍是 `movdqu`，那是一对 Q 寄存器）。只在
TLB 或区间已确认整段可写的宿主页上执行，两半都不会出错；跨页、缺页仍走原来的慢路径，出错时的状态不变。

**结果**（同一台 4 核机器，与另一组测量共用，每次开机前等别的实例结束、删掉翻译缓存；交替各 3 次）：

| 开机到 `sys.boot_completed`（秒） | 之前 | 现在 |
| --- | --- | --- |
| 机器上别的负载小（各自单独跑的几次） | 59、66 | 43、48、48、50 |
| 交替，机器上另有一组检查在跑（load 3–10） | 68、63、61 | 64、49、50 |
| 交替，机器上另有几个 Android 实例在开机（load 6–30） | 55、89、68 | 43、失败一次（见下）、82 |

机器很吵：同一个构建相邻两次能差 1.5 倍，所以只能说「负载相近时少 1/5 左右」。整机 profile（62 秒，`perf record -a`）
里别的任务占的份额每次不同，所以按翻译出的代码的样本数为 100 来比：

| | 之前 | 现在 |
| --- | ---: | ---: |
| vmia 自己的 C 代码合计（不算实例结束时存缓存的 `ir_jit_share_save`，它只落在前一次的窗口里） | 178 | 146 |
| 占（自己 + 翻译代码）的比例 | 64% | 59% |
| `lookup_or_compile` | 20.7 | 15.5 |
| `memcmp` | 15.7 | 3.6 |
| `accessible` | 14.0 | 12.1 |
| `ir_x64_emit_impl` + `ir_optimize` | 18.3 | 19.4 |
| `memcpy` | 9.5 | 8.6 |
| `ir_jit_share_lookup` | 8.6 | 2.6 |
| `guest_tree_region` | 8.5 | 4.7 |
| `ir_x64_helper_op` | 7.7 | 10.3 |
| `ir_x64_tlb_load_miss` | 5.7 | 5.5 |
| `mm_find_region` | 4.0 | 2.4 |
| `ir_jit_decompose_addr_key` | 3.3 | 2.8 |
| `slot_clear_code` | 3.1 | 0.7 |
| `mem_read_slow` | 1.9 | 3.3 |
| `compile_slot` | 1.3 | 5.8 |

剩下的：`lookup_or_compile` 是每个线程对它跑到的每个块查一次自己的槽（每个线程的槽表是冷的）；翻译本身
（`ir_x64_emit_impl`、`ir_optimize`）是删了缓存的第一次开机才有的；`accessible` 来自 4 KiB TLB 的未命中；
`ir_x64_helper_op`、`mem_read_slow` 是 AArch32 的对齐访存走 helper。

基准程序（静态 AArch64，`int`/`mem`/`fp`/`libc` 四项的秒数，交替 3 次的中位数；原生 x86-64 为 0.40/0.28/0.10/0.19）：
之前 1.32/0.40/0.26/2.59，现在 1.20/0.36/0.33/2.05（`fp` 的差别在各次的起伏之内）。`libc` 一项（malloc、字符串、格式化，函数调用密）从原生的
13.6 倍到 10.8 倍，其中 `STP` 的改动和槽、TLB 的改动没有分开量。


**验证**：`irjit-aarch64-code-events`（检查 L；`tests/linux/cross_aarch64.c` 的 `code_events`：munmap 后同地址映射
另一个文件、原地覆盖映射、代码跑过之后才建的共享视图写两次、`MAP_FIXED` 的共享视图、RX→RWX 后写、
`/proc/self/mem` 写只读代码、`MADV_DONTNEED` 让私有页回到文件内容、fork 后子进程改而父进程不变；qemu-aarch64
跑出同样的结果）、`irjit-aarch64-memory-events`（数据页 mprotect 只读/无权限、munmap、同地址重映射、大映射中间
一页只读/丢弃/取消映射之后的访问）、`tests/arch/ir_jit_cross_arch.sh` 的 `test_ir_jit_space`（第二个线程全部从表里
取、别处的事件不引起任何重读、事件范围内的新字节被执行）。故意改坏时：`found` 不看日志或不记 `code` 日志，
`code_events` 报 1；别名视图不作废，报 3；不记共享文件，报 4；`MAP_FIXED` 不调 `shared_view`，报 5；不记
`memory` 日志、`ir_jit_tlb_forget` 不丢区间或不丢 TLB 项，`memory-events` 里 worker 崩溃；单元测试在 `found` 不看日志时报
-25，在每个事件都记成全范围时报 -7。旧代码（改动前）在 `code_events` 报 4，`memory-events` 里崩溃。

**没做的、没跑的**：
- 新构建的 13 次开机里有一次失败（机器上同时有另外几个 Android 实例在开机、load 约 30、同一个内存 cgroup 里
  有 OOM 杀进程的那一轮）：`keystore` 的一个新线程在 `libkeymaster4support.so` 里读到一个刚写成 0 的栈上字段
  不是 0，空指针 SIGSEGV，随后 system_server 退出、实例结束。之后 6 次开机和一个「不断新建线程 + 并发
  mmap/mprotect/munmap」的压力程序（base 与新构建各 1500 轮）都没有再出现；原因没有找到，也不能排除是这次
  改动引入的。改动前的构建在约 10 次开机里没有失败。
- 别的进程经共享映射或 `write(2)` 改一个本进程私有只读映射着的文件，不是本地址空间的事件，和以前一样看不到。
- ptrace 的 POKE 没有单独的测试；它和 `/proc/pid/mem` 的写走同一条路（`MmHost` 的强制写经 `mm_protect`）。
- 池的查找仍比较字节（`entry_bytes_match_host`）：没有用「这一页映射以来没被写过」来省掉它。
- 代次变时链表和链接槽仍整清（现在一次开机 391 次）。
- 标量的 `IR_MEM_ALIGNED` 访存（AArch32 的 LDM/POP、LDRD、LDREX、VFP）在 x86-64 后端仍经通用 helper
  （`ir_x64_helper_op`、`mem_read_slow`）；`STP Wa, Wb` 和一对 S 寄存器（8 字节的 `IR_STORE_STATE`）也是。
- TLB 仍是 256 项直接映射；它的未命中是 `accessible` 剩下的来源。
- arm64 发射器（`emit_aarch64.c`）、wasm worker、`cross_x86_64_elf.c` 没有接 `IrJitSpace`（`jit->space` 为空时
  行为与以前相同）；只编译过，没有在 macOS 或 AArch64 宿主上跑。

### 与宿主同址的内存：不经 TLB 的访存（`IrBlock.direct`）

Darwin 客体的地址空间是 39 位的，从 0 到 0x7000000000，在 x86-64 Linux 宿主上按原地址映射（客体地址 = 宿主地址），
客体页的权限就是宿主页的权限（写时复制、只读、`PROT_NONE` 都在宿主的页表里）。软件 TLB 和区间在这里只是把宿主
MMU 要做的检查先做一遍。这样的线程（`cross_thread_set_direct`）翻译出的块带 `IrBlock.direct`，整数、V128 的
`LOAD`/`STORE` 和 `STORE_STATE` 直接用客体地址：

- **条件**（`linux_cross_engine.c` 的 `memory_is_direct`，线程开始时问一次）：没有窗口、分页、固定后备、惰性内存和
  换出，空间的上界不超过 `1 << IR_DIRECT_BITS`（39），而且 worker 自己的映像、堆、栈和 arena 都在这之上。worker 是
  PIE，平时成立；不成立就照旧走 TLB。AArch64 Linux 客体有 47 位，和 worker 的地址混在一起，不用。
  `--debug no-direct-mmu` 关掉它。键的 flavor 第 63 位分开两种代码，文件格式号升到 21。
- **范围检查**：每个地址（一个包络只有领头的那个）先 `shr 39`，非零就去线外。线外去掉标签字节（TBI）再检查一次，
  还在范围内就在那里访问，否则进原来的慢路径，由它报客体给出的地址。所以不会读写到 worker 的内存，高位不对的指针也
  不会被截成一个看似正确的地址。跟随者离领头不到 `IR_JIT_ENV_MAX_SPAN`，领头出错时块已经离开。
- **单独的访存**：地址是"基址加减一个不超过 4096 的常量"、且只有这一处用它时，不单算，作为 `[基址 + 位移]` 折进访存
  （`x64_direct_fold_addr`），检查的是基址，线外重新算出客体给的地址。同一个块里查过的基址（至多记 8 个）不再查：执行到
  后面，它要么在 39 位以内，要么带标签；带标签的地址对宿主不是规范地址，访问出错，仍走线外。
- **出错**：宿主的 SIGSEGV/SIGBUS 处理程序（`direct_fault`）只看 PC 是不是翻译代码里这样一条访存：访存前面是跳到线外
  的 `jnz`，或一条 7 字节的 `NOP`，它的位移就是线外入口的距离（`ir_x64_direct_fault`）。是就把 RIP 改成那个入口再返回，
  别的什么都不做；不是就照原来的办法处理。入口之后就是 TLB 未命中走的那条路：`mm` 说能访问（别的线程刚映射好、
  写时复制刚拆开）就由 C 完成这次访问，接着跑块里的下一条；不能就按 `insn_pc` 报精确的 PC、地址和读写，补算冷值，
  状态与解释器停在这条指令前的一样。处理程序不用 `siglongjmp`：`mm` 的读锁、JIT 的链接和统计都照平常那样放开。
  SIGBUS（映射超出文件末尾）记在 `IrJitFastCtx.host_bus`，报成 `IR_FAULT_BUS`；TLB 的那条路看不到它。
- **没有改的**：原子、独占、`IR_MEM_ALIGNED`、`LOAD_STATE` 和 helper 里的访存仍经 C；自修改代码仍由代码字节的比对和
  `IrCodeSync` 发现，写入走不走 TLB 与它无关；只读页的写由宿主的权限挡下来。

同时加的 AArch64 前端：`FMOV`（向量，立即数）、`INS`（元素到元素）、标量 `DUP`（元素）、向量 `FABS`/`FNEG`（只动符号位，
不看 FPCR，不置 FPSR）不再经 helper。向量四则运算和 `FSQRT` 用的是原有的精确原生路径，没有另写。

**试过没有留的**：直连链表从 1024 项到 8192 项（一次清空从 16 KB 到 128 KB）与每次持锁 1024/256 块到 8192/4096 块，
在下面的基准上（各交替 10 次左右，起伏约一成）几何平均是 0.98 和 0.92 倍，看不出好处；后一项还让等锁的线程多等。链表的下标现在只由 `IR_JIT_CHAIN_BITS` 决定。现在是 4096 项（一次清空
64 KB），为代码多的图形程序选的；这里没有单独量过。

**没有做的**：X0、X1、X30、SP 跨块固定在宿主寄存器里。每个线外路径、C 调用、出口和与状态重叠的 `STORE_STATE` 都要先写回再
取回，出错时的精确状态也要包括它们；现有的块内寄存器分配和链接槽已经省掉大部分读写，没有量过它还剩多少。共享池里没有
重定位的块不存 `IrOp`：出错时的 PC 和冷值要读 `insn_pc` 和 `ops`，没有访存又没有重定位的块很少。

**测试**：检查 L 的 `irjit-darwin-fault-{direct,kept,unshared,tlb}`（`tests/linux/darwin_fault.c`）：40 个访存（含地址带位移的、同一基址查过一次的）在块中间
对只读、无权限、未映射、高位不对和带标签的地址出错，块由前一块链进来，私有和共享的代码各一遍；处理程序里逐个核对 X0–X30、
SP、PC、NZCV、V0–V31 和出错地址，修好映射后继续，再核对结束时的寄存器和内存；另有 fork 后的写时复制、共享页、改写跑过
的代码。`irjit-darwin-fault-bus`：超出文件末尾的读是 SIGBUS。检查 X 的 `test_ir_diff.c` 有新前端的各种宽度。

**测量**：`tests/perf/darwin_memory.c`（见 `tests/perf/README.md`），4 核 x86-64 虚拟机、钉在一个核上、交替运行、每项取最小，交替 40 次，括号里是改之前除以它：

| 每项毫秒 | 改之前 | 现在 | `no-direct-mmu` |
| --- | ---: | ---: | ---: |
| sequential | 2.62 | 2.65 (0.99) | 2.64 (0.99) |
| chase | 4.56 | 4.53 (1.01) | 4.56 (1.00) |
| scattered | 4.47 | 4.03 (1.11) | 4.55 (0.98) |
| wide | 17.34 | 16.42 (1.06) | 17.00 (1.02) |
| constant | 2.78 | 2.00 (1.39) | 2.76 (1.01) |
| vectors | 4.17 | 4.14 (1.01) | 4.18 (1.00) |
| matrix | 2.36 | 2.27 (1.04) | 2.38 (0.99) |
| calls | 2.47 | 2.45 (1.01) | 2.47 (1.00) |
| sort | 3.52 | 3.48 (1.01) | 3.52 (1.00) |
| 几何平均 | | 1.063 | 0.999 |

得益的是区间和 TLB 都帮不上的访存：地址散在许多映射里（`scattered`），或用常量地址读全局数据（`constant`）。一个循环
只碰一两块映射时，原来的区间检查已经几乎不花时间。机器上有别的负载时单次之间差得比这大。

**没有运行的**：macOS 的图形程序和带 dyld 共享缓存的程序（这里没有 macOS 的文件）；AArch64 宿主、macOS、Windows、wasm 的
worker 不设 `direct`，它们的发射器不看它。

## 8. 验证与后续方向

- **已验证**：
  - M1/M2/M3（AArch64）与 M4（x86-64）：`test_aarch64_asm.c`、`test_ir_emit_aarch64.c`、`test_wasm_jit_aarch64.c`、`test_host_emit_x86_64.c` 在严格 ASan/UBSan 下全部通过。
  - A1/A2（原生 WASM）：`tests/arch/wasm_jit_a1_interop.sh` 与 `\0asm` Linux WASI/syscall 接入验证通过。
  - 路径 B（双向跨架构 ELF JIT）：
    - `tests/arch/ir_jit_cross_arch.sh`：x86-64→AArch64 与 AArch64→x86-64 双向 `-O0`/`-O2` 共 **136,889** 个基本块逐块 Lockstep 全寄存器（含完整 256 位 `YMM0..YMM15` 高低半幅与 `MXCSR`）对比 `ir_interp_exec` 100% 吻合（`fallback=0`，覆盖 24 层超深度互递归/间接调用 RAS 回绕、FMA3 正规数乘积抵消下溢 `MXCSR.UE` 0→1 跃迁与多 NaN 操作数优先级、NIST FIPS-197 AES-128 加解密往返、`PCLMULQDQ`、`CRC32C` 8..64 位、16 路 YMM / 32 路 `IR_V128` 寄存器压力溢出及全系 256 位 AVX2 / NEON 媒体窄化与可变移位边界），外加 500 块随机 IR 差分模糊、原生自循环回边（`budget=0`/`budget=K` 精确块计数、循环出边零退出直连后继块、循环中途访存故障 + `IR_OP_COLD` 常驻向量恢复、可写页自修改自循环 SMC 防锁死、跨 C 调用 `v8..v15` 高 64 位破坏防护及跨通道非对齐部分覆盖）红队对抗、**双架构访存包络与超页快道红队对抗**（跨 4 KiB 边界非对齐 `V128` + `8/4/2B` 包络读写、`0xfff8` 有效页 + `0x10000` 保护页精准 Follower 缺页异常与中间 `IR_PUT` 保留、只读页 `LOAD`-then-`STORE` `SEGV_ACCERR`、链式 `SUB` 压栈 `stk_ext` 与 `0xfffffffffffffff8` 64 位回绕防护、以及 `ir_jit_tlb_flush` 即时失效验证）、RAS `chain` 索引冲突防投毒与 2-way 槽位逐出/SMC 同步擦除、精确异常 PC、8 KiB 微型 Arena 冲刷、ASan/UBSan 下 `IrJitShare` 跨进程零重编译复用 + `DT_TEXTREL` 脏字节拒绝，以及旧池 `PROT_NONE` 陷阱下 `ir_jit_share_save`/`ir_jit_share_load` 跨 ASLR 基址重定位（含 `delta=0` 向量 TLB 慢路径）测试全部通过。
    - `tests/arch/cross_aarch64_elf_smoke.sh`：x86-64 IR JIT 运行完整静态 musl AArch64 ELF（Zstd 7040B 解压 + SHA-256 + 全套 `libm` + 6 组 NEON 向量循环 + `<arm_neon.h>` + POSIX regex + `setjmp` + C11 原子操作，1,675 JIT 块，`fallback=0`）及红队对抗检查（`IR_EXIT_FAULT` + `GuestContext` 恢复、跨异常与显式 `CLREX` 后 `STXR`/`STXP` 失约零写入保护、未映射 PC `IR_TRAP_FETCH` → `SIGSEGV/SEGV_MAPERR`、`vfork` 共享内存 `errno` 与双映射 `MAP_SHARED` W^X JIT）通过。
    - `tests/arch/macos_x86_64_ir_jit.sh`：Apple Silicon 实机免 Rosetta 2 运行 x86-64 Linux ELF 与 Rosetta 2 输出逐字一致（256 位 AVX2 + 深层递归/虚表调用基准热态 `78.4 ms` vs Rosetta 2 `190.0 ms` = `0.41x`；256 位 FMA3 + AES-NI + `PCLMULQDQ` + `CRC32C` + AVX2 媒体算子基准冷态 `65.5 ms` / 热态 `61.3 ms` vs Rosetta 2 `175.9 ms` = **`0.35x`**；客体内 `CLOCK_MONOTONIC` 剥离进程启动底噪的纯算力与访存带宽正面对决中，256 位 AVX2 FMA3 纯核 `29.22 ms` / **`2.19 GFLOPS`** vs Rosetta 2 `29.13 ms` / `2.20 GFLOPS` = **`1.00x` 硬件级持平**，AES-128 + `PCLMULQDQ` 纯核 **`1,145.7 MB/s`**，128 MB 跨 4 KiB 边界非对齐 256 位 AVX2 流式读写 **`5.16 ms` / `24.81 GB/s`**（零 C 调用、单包络 12 次访存全合入），680k 递归栈帧高频压栈 **`15.63 ms` / `43.51 Mfrm/s`**，5M 次标量整数+`CRC32C` 紧循环 `49.88 ms`（`>100 Miter/s`）），覆盖 `PT_INTERP` 动态加载 + vDSO、`fork`/`vfork`/`execve`/`#!` 脚本、多线程 `pthreads` + TLS + `__unmapself` + 并发 `mmap`/`mprotect`/`munmap` `map_gen` 失效压力、`sigaltstack` + `SIGSEGV` `mprotect` 页故障恢复与 `XSAVE` 浮点还原、8 组红队对抗套件、30x 异构 `PT_INTERP` + 动态 `mmap(PROT_EXEC)` 模块子进程风暴共享缓存校验，以及乱序加载多段 `-z separate-code` PIC `.so`（`[libalpha.so, libbeta.so]` vs `[libbeta.so, libalpha.so]`）确定性基址对齐 + `IrJitShare` 跨进程复用 + 槽位冲突自动回退校验；Alpine 3.21.3 x86-64 实测 100 次动态 `.so` 子进程风暴（50 次 `/sbin/apk --version` 加载 `ld-musl` + `libapk.so` + `libcrypto.so.3` + `libssl.so.3` + `libz.so.1` + 50 次 `/bin/busybox`）端到端耗时从 `2,625 ms` 降至 **`917.5 ms`（`2.86x` 加速，`published=3,445`，`hits=163,977`，命中率 `97.94%`）**。
- **后续方向**：
  - 将更多高频打包 SIMD / 整数向量算子按需从 C helper 下沉为宿主原生向量指令；
  - 探索跨架构 IR JIT 执行态与通用快照（Snapshot/Restore）之间的直接转换衔接。
