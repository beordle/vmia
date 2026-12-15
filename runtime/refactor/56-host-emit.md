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

## 7. 路径 B 已实现内容（跨架构原生 IR JIT：`ir_jit` + 三大基本功 + B2/B4 双向接入）

- `runtime/arch/ir/ir_jit.{h,c}`、`runtime/arch/ir/ir_jit_fast.h` 与 `runtime/arch/ir/ir_jit_share.{h,c}`：
  - 统一跨架构块级 JIT 缓存（2-way set-associative，自动 Arena 满冲刷、`map_gen` + 代码字节比对 SMC 自修改代码失效、未映射/NX 页 `IR_TRAP_FETCH` 单次执行不驻留缓存或直连链、未支持块透明回退 `ir_interp`）。
  - **跨进程 / 跨线程只读映像机器码共享池（`IrJitShare`）、确定性 `.so` 首选基址分配与 `$VMIA_HOME` 跨实例 ASLR 安全磁盘持久化**：基于 `(dev, ino, file_size, mtime_ns, ctime_ns, file_offset, guest_pc, flavor)` 联合指纹（每线程 4 项 `map_gen` 绑定 `stat` 记忆表免重复系统调用）与 `16K × 4-way` 无锁读 / 有界自旋写只增池，将自包含 `IrBlock` 元数据（`insn_pc[]`/`ops[]`）、原始客体字节快照（拦截 `DT_TEXTREL` 与同 tick 文件改写）、重定位表（`IrJitReloc`：AArch64 4 字定长 `MOVZ+3×MOVK` `META`/`EXE` 与 x86-64 10 字节定长 `movabs reg, imm64` `META`/`EXE`）与原生机器码统一收敛至扁平 `meta_buf` + `code_buf`（macOS B4 进程内全局 `MAP_JIT` 共享池；Linux B2 `fork` 前预映射 `MAP_SHARED` 跨 OS 子进程共享池；`--debug shadow-share=off` 可关闭对比，`--debug shadow-stats` 输出命中统计），同时将每线程私有可执行 Arena 从 `16 MiB` 降至 `2 MiB`。在 `core/mm/mm.c`（`MmSpace.lib_hint_low/high`：macOS B4 `[8 GiB, 448 GiB)`，Linux B2 `[24 TiB, 56 TiB)`）为无提示地址的私有只读/可执行 `ET_DYN` 共享库映射（兼容 `PROT_EXEC` 与 `-z separate-code` / glibc 的 `PROT_READ`、`PROT_NONE` 偏移 0 预留段）按 `(dev, ino)` 哈希分配 `2 MiB` 对齐确定性首选基址，哈希冲突或被预占时经 `mm_allocate` 自动无损回退至自顶向下分配。进一步通过 `ir_jit_share_save` / `ir_jit_share_load`（`"vmiaIJC1"` 头部、40 字节 worker 可执行文件指纹、64 位 FNV-1a 有效载荷校验、`expected_guest->helpers` 零信任白名单指针重定位与单次批量 icache 冲刷）经沙箱外受信通道（macOS supervisor 预打开 `WORKER_CACHE_READ_FD`/`WORKER_CACHE_WRITE_FD` + 原子 `rename` 到 `$VMIA_HOME/cache/ir-jit/*.ijc`；Linux `linux_broker_cache` `OPEN`/`TAKEN`/`WRITE`/`KEEP` 落盘到 `$VMIA_HOME/cache/translations/*`）持久化跨 `vmia run` 实例复用，支持 `--debug no-translation-cache` 与 `--debug translation-cache-limit=BYTES`。
  - **三大对称 JIT 基本功 + 算力与信息论下沉**（在 `emit_aarch64.c` 的 `ir_a64_emit_jit` 与 `emit_x86_64.c` 的 `ir_x64_emit_jit` 中双端对称落地）：
    1. **块内线性扫描 SSA 标量与 `IR_V128` 向量寄存器分配 + 状态直通消除**：`IR_CONST` 零内存开销按需重物化、活跃区间无 C 调用的标量值优先分配 caller-saved 寄存器池、跨 C 调用的标量值分配 callee-saved 寄存器池；`IR_V128` 向量值在无 C 调用的活跃区间内线性扫描分配宿主 128 位向量寄存器池（AArch64 `v16..v31` 16 个 Q 寄存器，x86-64 `xmm4..xmm15` 12 个 XMM 寄存器，并在 `IR_OP_COLD`、标量 C helper 与向量 TLB 缺页慢路径上精确按需落栈/回填），配合 `opt.c` 放开 `IR_PUT(V128) → IR_GET(V128)` 块内状态转发（`REG_SLOTS = 48`）与 `x86_64/lift_sse.c` 延迟 VEX 暂存槽写入，使连续 128/256 位 SIMD 指令全程驻留宿主向量寄存器而不落 `values[]` 或 `X86CpuState`；`IR_V128` `IR_GET`/`IR_PUT` 与 `IR_TERM_*`/`IR_EXIT_IF` 全内联发射。
    2. **256 项 4 KiB 页内联软件 TLB**（`IrJitFastCtx.tlb`，覆盖标量 `1/2/4/8B`、向量 `16B` `IR_V128` 含 `IR_MEM_ALIGNED` 对齐校验，以及 `ir_jit_direct_ptr` 驱动的宿主硬件级 `IR_ATOMIC_RMW`/`IR_CMPXCHG` 与跨页非对齐自旋串行化）：读写分离 tag/delta 直接寻址；跨页、权限检查与 CoW 分裂（含 `IR_STORE_STATE` 多字节写触发的 CoW 分裂）统一走慢路径并在 `paged` / `*cow_split` 或 `map_gen` 变更时自动冲刷，与 `core/mm` 完全同步。
    3. **1024 项 `RX & !W` 直接块链接（Direct Block Chaining）、紧凑自循环原生回边（Native Self-Loop Latch）与 16 项内联返回地址栈（RAS）**（`IrJitFastCtx.chain` / `IrJitFastCtx.ras`）：双后端统一将外层序言填充至固定偏移 `IR_JIT_BODY_OFFSET = 128` 字节；仅对只读可执行（`!writable`）且受 `map_gen` 保护的代码块发布内层入口 `fn + 128`，命中时在预算窗口内直接 `BR`/`JMP` 到下一块内层主体，完全跳过外层栈帧序言/尾声与 C 调度循环。对自循环热块（`IR_TERM_JUMP` 或 `IR_TERM_BRANCH` 的任一分支跳回 `block->pc` 且非 `IR_HINT_CALL`），在内层入口预检一次 `chain[idx(block->pc)].pc == block->pc` 并将 `fast->budget` 装入专用被调保存预算寄存器（AArch64 `x24`，x86-64 `RBP`；未入链或可写 SMC 块置 `-2`），热回边浓缩为 **2 条纯寄存器指令 + PC 相对直接条件跳转**（AArch64 `subs x24, x24, #1; b.ge loop_top`，x86-64 `sub rbp, 1; jge loop_top`——零内存读写、零 `chain[]` 重查、零间接跳转），并在非自循环侧出边（直接衔接下一块直连链）与异常/尾声出口精确同步剩余 `fast->budget`。超块前端在原生 IR JIT 模式下启用 `stop_at_call`（`X86LiftOptions`/`AArch64LiftOptions`），在 `CALL`/`BL`/`BLR` 处保留 `IR_HINT_CALL` 与编译期常量返回地址 `pc_false`，发射期零运行时哈希直接读取 `chain[idx(ret_pc)]` 并压入 16 项环形 `ras`；`RET`（`IR_HINT_RETURN`）弹出栈顶校验 `pc` 与非零 `body` 后直接跳转，免除运行时哈希计算并穿越被调函数内部的 `chain` 哈希冲突，同时在 `slot_unlink_chain`（槽位 2-way 逐出 / SMC）与 `ir_jit_chain_flush`（Arena 冲刷 / `map_gen` 变更）时同步清理，杜绝悬垂指针。
    4. **`IR_OP_COLD` 零信息熵热路径消除与冷异常精确恢复**（`ir_jit_recover_cold`）：超块内被后继指令覆盖的中间标志位（`CF/PF/AF/ZF/SF/OF`、`NZCV`）与寄存器计算在正常直通路径上零指令发射、不阻塞寄存器分配；仅在块中途触发访存缺页故障或陷阱早退时于慢路径按需精确重算恢复。
    5. **全量标量浮点 `IR_F*`、打包整数 / 媒体 SIMD / 256 位 AVX2 `IR_V128` 向量与剩余整数算子三端直发**：`IR_FADD`/`FSUB`/`FMUL`/`FDIV`/`FSQRT`/`FEQ`/`FLT`/`FLE`/`FTOSI`/`SITOF`/`FCVT`（含无分支规范化正静默 NaN 与 `FTOSI` 溢出饱和）、`IR_V128` 位运算/`ZEXT`/`TRUNC`/`SELECT`/`EQ`/`NE`/`VBSHL`/`VBSHR`/`VSPLAT`/`VSHUF32`/`VMOVMSK8`/`VADD`/`VSUB`/`VMUL`（16/32 位）/`VEXTMUL`（扩宽乘）/`VCMPEQ`（8..64 位）/`VCMPGT`（有符号比较）/`VMINU`/`VMAXU`/`VMINS`/`VMAXS`（8..32 位有符号与无符号极值）/`VADDS`/`VSUBS`/`VADDUS`/`VSUBUS`（8/16 位有符号与无符号饱和加减）/`VSWIZZLE`（`PSHUFB`/`VPSHUFB`/NEON `TBL` 越界清零语义）/`VUNPCK*`/`VSHLI`/`VSHRI`/`VSARI`/`VSHLV`/`VSHRV`/`VSARV`（32/64 位逐通道可变移位 `(V)PSLLVD/Q`、`(V)PSRLVD/Q`、`VPSRAVD`，含 `count >= bits` 边界掩码）/`VPACKSS`/`VPACKUS`（`(V)PACKSSWB/DW`、`(V)PACKUSWB/DW` 有符号与无符号饱和窄化）/`VPMADDWD`（`(V)PMADDWD` 邻接乘加，含 `-32768 × -32768 × 2` 32 位回绕）/`VPSADBW`（`(V)PSADBW` 绝对差累加），前端 `PMOVZX*`/`PMOVSX*`、`PABS*`、`PAVG*`、`PMULUDQ`/`PMULDQ`、`(V)PMULHW/HUW`、`(V)PMADDUBSW`、`PBLENDD`/`BLENDPS`、立即数与寄存器版 `(V)PERMILPS/PD` 及 256 位跨通道 `VPERMQ`/`VPERMPD`/`VPERMD`/`VPERMPS`（同步覆盖 AArch64、x86-64 SSE2/SSE4.1/AVX2 运行时 `cpuid` 自适应后端与 WebAssembly SIMD 128 后端）以及 `PARITY8`/`POPCNT`/x86-64 `CLZ`/`CTZ`/`UDIV`..`SREM` 全部下沉为宿主原生机器码。
    6. **`MXCSR.PE` 粘滞位信息论先验、FMA3 融合乘加与硬件密码学 / `CRC32C` `IrSimdCall` 原生寄存器直连**：前端 `x86_64/lift_sse.c` 以 `(MXCSR & 0xffe0) == 0x1fa0` 替代逐指令的 Knuth `TwoSum`、`short_product` 与反向转换检查（首次不精确运算走一次 `x86_sse_exact_helper` 置上粘滞 `PE` 后全程单指令直通，MXCSR 100% 逐位精确）；`emit_aarch64.c` 与 `emit_x86_64.c` 进一步消费 `IrGuest.simd_call`（同时覆盖 `XMM0..15` 与 `YMMH0..15` 256 位高半幅，对命中 `vpinned_offsets` 的槽位直接读写常驻宿主向量寄存器 `v8..v15` / `xmm8..xmm15`，零 `X86CpuState` 内存往返）将打包 `(V)ADDPD/SUBPD/MULPD/DIVPD/SQRTPD`、`(V)ADDPS/SUBPS/MULPS/DIVPS/SQRTPS`、`(V)MINPS/PD` 与 `(V)MAXPS/PD`（严格保持 `±0.0` 第二操作数语义）、`(V)CMPPS/PD`（谓词 `0..7`）、`(V)CVTDQ2PS/PD`、`(V)PBLENDVB`/`(V)BLENDVPS/PD`（`CMLT #0` + `BSL` 无分支融合）、16B `SHUF*`/`BLEND*`/`SWIZZLE`、全系 **FMA3**（`VFMADD132/213/231PS/PD/SS/SD`、`VFMSUB*`、`VFNMADD*`、`VFNMSUB*`、`VFMADDSUB*`、`VFMSUBADD*`，含三正规输入乘积抵消下溢 `res == 0 && m1 != 0 && m2 != 0` 回退 SoftFloat 置 `MXCSR.UE` 守卫）以及硬件校验/密码学指令（**`CRC32`** 8/16/32/64 位 → ARMv8 `CRC32C{B,H,W,X}` / SSE4.2 `CRC32`、**`AESENC/AESENCLAST/AESDEC/AESDECLAST/AESIMC`** → ARMv8 `AESE`+`AESMC` / `AESD`+`AESIMC` / AES-NI、**`PCLMULQDQ`** → ARMv8 `PMULL`/`PMULL2` / `PCLMULQDQ`）直接下沉为宿主硬件指令（`IR_JIT_SHARE_DISK_VERSION = 4`）。
    7. **跨直连块与自循环回边的热点 guest 通用寄存器 + 8×128 位向量寄存器驻留与 macOS 惰性 GPU 启动**：`IrGuest.pinned_offsets` 将最高频的 4 个 64 位 guest GPR（x86-64 的 `RAX/RCX/RSP/RDI`，AArch64 的 `X0/X1/X30/SP`）驻留于 `x25..x28`，`IrGuest.vpinned_offsets` 将最高频的 8 个 128 位向量槽位（x86-64 的 `{XMM0..3, YMMH0..3}` 即完整 256 位 `YMM0..3`；AArch64 的 `V0..V7`）驻留于 AArch64 `v8..v15`（外层 160B 栈帧保存 AAPCS64 `d8..d15`，与块内 `v16..v31` SSA 池及 `v0..v7` 暂存池完全正交）和 x86-64 `xmm8..xmm15`（与块内 `xmm4..xmm7` SSA 池及 `xmm0..xmm3` 暂存池完全正交），无缝穿越 `fn + 128` 直连块边界与 2 指令原生自循环回边（支持标量 32/64 位高低半幅零访存提取/插入、跨通道非对齐部分重叠自动同步、所有 C helper 与 TLB 缺页慢路径上全 128 位 `v8..v15` / `xmm8..xmm15` 保护恢复及 `IR_OP_COLD` 双标签尾声精确异常恢复）；macOS 默认 `RUN_GPU_AUTO` 改为通过 `darwin_gles_start_lazy()` 延迟到客体首次触发 `/dev/dri/renderD128` 回调时再加载 OpenGL/CGL 与 MoltenVK。
- **B2（Linux x86-64 直跑 AArch64 ELF 完整容器/Shell 闭环）**：`runtime/worker/cross_aarch64_elf.{h,c}` + `worker/linux_x86_64.c` + `host/linux/program.c`（`sources.txt` 同时链接 `abi-x86_64` 与 `abi-aarch64`）：
  - 自动识别 `EM_AARCH64` ELF（含动态链接 `PT_INTERP` 如 `ld-musl-aarch64.so.1` / `ld-linux-aarch64.so.1`、`#!` 脚本、Zygote `vfork+execve` 与 `vmia exec` 附着进程），支持 `--cpu armv8-*` 基线选择，注入原生 AArch64 vDSO（`__kernel_rt_sigreturn`、`AT_SYSINFO_EHDR`）与 `AT_PLATFORM="aarch64"` 辅助向量。
  - 通过 `LinuxEngine`（`linux_aarch64_ir_jit_engine`）无缝接入 `WorkerProcess` / `WorkerThread`（含 `--debug window` 单宿主多客体）：支持宿主 CoW `fork()`、内联 `vfork()`、`execve()`、`clone(CLONE_THREAD)` 多线程（每线程独立可执行 Arena + `IrJitFastCtx`，经 `ExecHooks.invalidate` `map_gen` 与 `KSYS_LOCK_MM_READ` 跨线程同步 TLB/直连链，支持 `MAP_SHARED` 双映射 W^X JIT 代码修改检测），跨异常/信号/克隆架构级与显式 `CLREX` 独占监视器清理及 `STXR`/`STXP` 失约零内存副作用保护、`IR_TRAP_FETCH` 取指缺页 `SIGSEGV`，以及完整 AArch64 Linux `rt_sigframe`（`FpsimdContext` `V0..V31` + `EsrContext`、`SEGV_MAPERR`/`SEGV_ACCERR`、`rt_sigaction`/`rt_sigreturn`/`sigaltstack`）。
- **B4（macOS Apple Silicon 免 Rosetta 2 直跑 x86-64 ELF 完整容器/Shell 闭环）**：`runtime/worker/cross_x86_64_elf.{h,c}` + `worker/darwin_aarch64.c` + `host/darwin/fixed_native.c` + `host/darwin/launch.c` + `cli/command.c`：
  - 通过 `vmia run --engine ir-jit`（以及在未安装 Rosetta 2 `EBADARCH` 或单架构 arm64 `vmia` `EBADEXEC` 时由默认 `--engine auto` 在 `host/darwin/launch.c:hand_over` 自动无感接管；显式 `--engine shadow` 与 `vmia restore` 仍保持明确引导报错）在 16 KiB Apple Silicon App Sandbox 内启用 4 KiB 子页地址空间（`darwin_space_init_subpages`），将 `--cpu` 模型（默认 `x86-64-v3-crypto`，并通过 `GuestIsaPolicy` 在降级基线下精确触发 `SIGILL`）统一同步至 `AT_HWCAP`/`AT_MINSIGSTKSZ`、`/proc/cpuinfo` 与 `rt_sigframe`，注入 x86-64 vDSO（`AT_SYSINFO_EHDR`）与 `AT_PLATFORM="x86_64"`，直跑未修改动态链接 Alpine Linux x86-64 环境（`ld-musl-x86_64.so.1`、`/bin/sh` 多级管道、`apk add` 包管理与触发器脚本）。
  - 接入 `core/task/inprocess.h`（`KernelInprocessOps`）与零拷贝内联 `vfork`（`CLONE_VM | CLONE_VFORK`，满足 glibc `posix_spawn` 共享内存 `errno` 回传）实现沙盒内多进程 `fork()` / `vfork()` / `execve()`（含非主线程 `execve()` 线程组长晋升与 `mm_reset` 完整句柄/区间释放），接入 `KernelFutexWords` 支持 `set_robust_list` / `PTHREAD_MUTEX_ROBUST`（`EOWNERDEAD`）与 PI futex，`clone(CLONE_THREAD)` 每线程独立 OS `pthread` + 私有 `MAP_JIT` 代码缓存 + `map_gen` 跨线程 TLB/直连链失效同步（含 `MAP_SHARED` 双映射 W^X JIT 检测），以及完整 x86-64 Linux `rt_sigframe`（`XSAVE` 浮点现场、`DF` 进处理函数清零与 `rt_sigreturn` 还原、`SEGV_MAPERR`/`SEGV_ACCERR` 与 NX 取指 `PF_INSTR` 错误码、嵌套 `sigaltstack` `SS_ONSTACK` 与栈溢出 `force_sigsegv`）。

## 8. 验证与后续方向

- **已验证**：
  - M1/M2/M3（AArch64）与 M4（x86-64）：`test_aarch64_asm.c`、`test_ir_emit_aarch64.c`、`test_wasm_jit_aarch64.c`、`test_host_emit_x86_64.c` 在严格 ASan/UBSan 下全部通过。
  - A1/A2（原生 WASM）：`tests/arch/wasm_jit_a1_interop.sh` 与 `\0asm` Linux WASI/syscall 接入验证通过。
  - 路径 B（双向跨架构 ELF JIT）：
    - `tests/arch/ir_jit_cross_arch.sh`：x86-64→AArch64 与 AArch64→x86-64 双向 `-O0`/`-O2` 共 **136,889** 个基本块逐块 Lockstep 全寄存器（含完整 256 位 `YMM0..YMM15` 高低半幅与 `MXCSR`）对比 `ir_interp_exec` 100% 吻合（`fallback=0`，覆盖 24 层超深度互递归/间接调用 RAS 回绕、FMA3 正规数乘积抵消下溢 `MXCSR.UE` 0→1 跃迁与多 NaN 操作数优先级、NIST FIPS-197 AES-128 加解密往返、`PCLMULQDQ`、`CRC32C` 8..64 位、16 路 YMM / 32 路 `IR_V128` 寄存器压力溢出及全系 256 位 AVX2 / NEON 媒体窄化与可变移位边界），外加 500 块随机 IR 差分模糊、原生自循环回边（`budget=0`/`budget=K` 精确块计数、循环出边零退出直连后继块、循环中途访存故障 + `IR_OP_COLD` 常驻向量恢复、可写页自修改自循环 SMC 防锁死、跨 C 调用 `v8..v15` 高 64 位破坏防护及跨通道非对齐部分覆盖）红队对抗、RAS `chain` 索引冲突防投毒与 2-way 槽位逐出/SMC 同步擦除、精确异常 PC、8 KiB 微型 Arena 冲刷、ASan/UBSan 下 `IrJitShare` 跨进程零重编译复用 + `DT_TEXTREL` 脏字节拒绝，以及旧池 `PROT_NONE` 陷阱下 `ir_jit_share_save`/`ir_jit_share_load` 跨 ASLR 基址重定位（含 `delta=0` 向量 TLB 慢路径）测试全部通过。
    - `tests/arch/cross_aarch64_elf_smoke.sh`：x86-64 IR JIT 运行完整静态 musl AArch64 ELF（Zstd 7040B 解压 + SHA-256 + 全套 `libm` + 6 组 NEON 向量循环 + `<arm_neon.h>` + POSIX regex + `setjmp` + C11 原子操作，1,675 JIT 块，`fallback=0`）及红队对抗检查（`IR_EXIT_FAULT` + `GuestContext` 恢复、跨异常与显式 `CLREX` 后 `STXR`/`STXP` 失约零写入保护、未映射 PC `IR_TRAP_FETCH` → `SIGSEGV/SEGV_MAPERR`、`vfork` 共享内存 `errno` 与双映射 `MAP_SHARED` W^X JIT）通过。
    - `tests/arch/macos_x86_64_ir_jit.sh`：Apple Silicon 实机免 Rosetta 2 运行 x86-64 Linux ELF 与 Rosetta 2 输出逐字一致（通用计算基准 `127.2 ms` vs Rosetta 2 `248.3 ms` = `0.51x`；256 位 AVX2 + 深层递归/虚表调用基准热态 `84.3 ms` vs Rosetta 2 `185.2 ms` = `0.46x`；256 位 FMA3 + AES-NI + `PCLMULQDQ` + `CRC32C` + AVX2 媒体算子基准冷态 `66.5 ms` / 热态 `63.2 ms` vs Rosetta 2 `196.8 ms` = **`0.32x`，即 `3.11x` 加速**；客体内 `CLOCK_MONOTONIC` 剥离进程启动底噪的纯算力正面对决中，256 位 AVX2 FMA3 纯核 `29.19 ms` / **`2.19 GFLOPS`** vs Rosetta 2 `28.68 ms` / `2.23 GFLOPS` = **`1.02x` 硬件级持平**，AES-128 + `PCLMULQDQ` 纯核 **`1,138.8 MB/s`**，端到端 `177.9 ms` vs Rosetta 2 `212.9 ms` = `0.84x`），覆盖 `PT_INTERP` 动态加载 + vDSO、`fork`/`vfork`/`execve`/`#!` 脚本、多线程 `pthreads` + TLS + `__unmapself` + 并发 `mmap`/`mprotect`/`munmap` `map_gen` 失效压力、`sigaltstack` + `SIGSEGV` `mprotect` 页故障恢复与 `XSAVE` 浮点还原、8 组红队对抗套件、30x 异构 `PT_INTERP` + 动态 `mmap(PROT_EXEC)` 模块子进程风暴共享缓存校验，以及乱序加载多段 `-z separate-code` PIC `.so`（`[libalpha.so, libbeta.so]` vs `[libbeta.so, libalpha.so]`）确定性基址对齐 + `IrJitShare` 跨进程复用 + 槽位冲突自动回退校验；Alpine 3.21.3 x86-64 实测 100 次动态 `.so` 子进程风暴（50 次 `/sbin/apk --version` 加载 `ld-musl` + `libapk.so` + `libcrypto.so.3` + `libssl.so.3` + `libz.so.1` + 50 次 `/bin/busybox`）端到端耗时从 `2,625 ms` 降至 **`917.5 ms`（`2.86x` 加速，`published=3,445`，`hits=163,977`，命中率 `97.94%`）**。
- **后续方向**：
  - 将更多高频打包 SIMD / 整数向量算子按需从 C helper 下沉为宿主原生向量指令；
  - 探索跨架构 IR JIT 执行态与通用快照（Snapshot/Restore）之间的直接转换衔接。
