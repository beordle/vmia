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

## 7. A2 已实现内容（`core/` 零拷贝 syscall 桥接 + `vmia run` 原生 `.wasm` 执行）

- `runtime/worker/native_wasm.{h,c}`（`sources.txt` 中 `[native-wasm]`，架构与 OS 无关）：
  - 直接通过 `GuestMemory.fixed_backing = inst->mem` 将 `WasmJitInstance` 线性内存零拷贝映射给 `core/` Linux 内核（`core/` 零改动），每次 `vmia.syscall(nr, a0..a5)` 刷新内存基址后直接路由至 `linux_aarch64_syscall()`；
  - 可执行内存分配、W^X 切换（Darwin `MAP_JIT` + `pthread_jit_write_protect_np` + `sys_icache_invalidate`，Linux `mmap` + `__builtin___clear_cache`）与目标 JIT 编译器通过 `NativeWasmExecOps` 注入；
  - 自动按需扩容 JIT 缓冲并预留 `const WasmJitSnapshot *restore_snap` 恢复入口（供 A3 `vmia restore` 直接复用）。
- `runtime/worker/darwin_aarch64.c` 与 `runtime/worker/linux_x86_64.c`（含 `linux_aarch64.c`）：在首程序加载时识别 `\0asm` 魔数，直接路由至 `native_wasm_run_task`。
- `tests/arch/native_wasm_run_smoke.sh`：在真实 `vmia` 二进制下执行 359 KB 上游 Zstandard `.wasm` 客体，完整验证 `--root` VFS `openat`/`read`/`write`/`close`/`uname`/`getpid`/`exit_group(42)`。

## 8. A3 已实现内容（`vmia snapshot` / `vmia restore` 全平台 `VMIAWASM` 双向热迁移）

- `runtime/worker/native_wasm.{h,c}`：在 `NativeWasmExecOps` 中新增 `should_snapshot` / `on_snapshot` 回调；触发快照时在最近一个 `vmia.syscall` 边界置 `asyncBase` 为 `UNWINDING (1)`，自然退栈后编码 `VMIAWASM` v1 字节流并经控制通道交付（`--exit` / `CHECKPOINT_COMMIT` 则以 0 退出，否则置 `REWINDING (2)` 原地无缝继续跑）。
- `runtime/worker/darwin_aarch64.c` 与 `runtime/host/darwin/instance.c`：
  - `vmia snapshot [--exit] NAME FILE` 通过 `WORKER_CHECKPOINT_CONTROL_FD`（非阻塞 `MSG_DONTWAIT` 检测，零额外线程）与 `WORKER_CHECKPOINT_FD` 实时导出 `VMIAWASM` v1 快照；
  - `vmia restore --root ... FILE` 自动识别 `VMIAWASM` 魔数（含 supervisor `snapshot_pid`/`probe_session_file` 放行与标准流 `0/1/2` 挂载），直接恢复线性内存并从断点继续执行。
- `runtime/worker/linux_x86_64.c`（含 `linux_aarch64.c`）：`vmia restore` 自动识别 `VMIAWASM` 魔数并恢复执行。
- `tests/arch/native_wasm_migrate_e2e.sh`：实机跑通 **macOS Apple Silicon `vmia run` → `vmia snapshot --exit`（202 KB）→ Node V8 恢复并推进 4 拍再快照 → macOS Apple Silicon `vmia restore` 跑完并写入 `--root` VFS**（`tick 0..14` 零断点零重复，最终摘要 `DONE=2865a8d3fb0edff5` 逐位一致）。

## 9. 验证与后续方向

- **已验证**：
  - M1/M2/M3（AArch64）：`test_aarch64_asm.c`、`test_ir_emit_aarch64.c`、`test_wasm_jit_aarch64.c` 在 Apple Silicon `MAP_JIT` 与严格 ASan+UBSan 下全部通过，且实机跑通 387 KB 上游 Zstandard 解压。
  - M4（x86-64）：`tests/arch/x86_64/test_host_emit_x86_64.c` 在本机 x86-64（macOS Rosetta `arch -x86_64`）实机执行并通过 `zig cc -target x86_64-linux-gnu -Werror` 编译校验。
  - A1（跨端互操作）：`tests/arch/wasm_jit_a1_interop.sh` 实测 JS vs C 流式插桩器 3,246 字节 100% 逐字节一致，并跑通 **Node V8 → AArch64 JIT → x86-64 JIT → Node V8** 四棒三引擎 `VMIAWASM` v1 热迁移接力（输出摘要逐位一致）。
- **后续方向**：
  - A2：把 `engine/wasm_jit/` 经零拷贝 `MemorySpace` 接入 `core/` 完整 Linux syscall 与 `vmia run` `\0asm` 识别；
  - A3：把 `VMIAWASM` 接入 `vmia snapshot` / `vmia restore` 控制面完成浏览器 ↔ 桌面全平台命令级热迁移；
  - 路径 B：把 `ir/emit_*` 接入 `engine/ir_jit/` 块缓存循环以直接运行跨架构 ELF；
  - 按需为 `wasm_jit` 补栈顶寄存器缓存、Win64 ABI 入口包装与 libFuzzer harness。
