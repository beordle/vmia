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

## 5. 验证与尚未完成项

- **已验证**：
  - `tests/arch/aarch64/test_aarch64_asm.c`（M1）：任意宿主逐位校验编码字与越界检测 + AArch64 宿主实机 JIT 执行；
  - `tests/arch/aarch64/test_ir_emit_aarch64.c`（M2）：4 轮对抗 + 随机块 + 分页 `GuestWindow` + 多块循环 + ASan/UBSan 全量差分对拍；
  - `tests/arch/aarch64/test_wasm_jit_aarch64.c`（M3）：任意宿主解析/编译/畸形输入校验 + AArch64 宿主实机 `MAP_JIT` 执行（递归斐波那契、循环求和、内存读写/越界陷阱、除零与 `INT_MIN/-1` 陷阱、`br_table`、`call_indirect` 类型校验、宿主 import 回调、`f64` 浮点、`memory.grow/copy/fill`）。
- **尚未完成**：
  - M3 后续：接入 `core/` 完整 Linux syscall 与 `VMIAWASM` 跨端快照恢复；
  - M4：`arch/emit/x86_64_asm.h` 及对应的 x86-64 后端。
