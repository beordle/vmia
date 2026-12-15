# 54. 原生 WebAssembly Guest 执行通道（零 WASI + 零 AST 流式插桩 + ELF 混跑）

## 1. 背景与动机

`vmia.wasm` 通过 IR 解释器和在线/离线 AOT（[39-aot.md](39-aot.md)）在浏览器和 Node.js 中运行未修改的 Linux ELF。对没有源码的二进制程序，这是唯一方案；但对于**有源码的计算密集型 C/C++ 程序**，ELF → WASM 二进制翻译仍受制于两道物理墙：

1. **软件分页查表（SoftMMU）**：每次访存需查 `load/store` 表并做跨 64 KiB 块与越界检查；
2. **软件返回栈（`IrWasmJump`）**：每次 `RET` 和虚函数调用需查表 `return_call_indirect`，无法利用宿主 CPU 硬件返回栈预测器。

本设计为 `vmia.wasm` 新增一条**原生 WebAssembly Guest 执行通道**：允许有源码的 Linux 程序直接编译为 `wasm32-freestanding`（**不依赖 WASI**），直接吃满浏览器/WebKit 的原生 WASM JIT 算力，同时完整接入 VMIA 的 `core/` Linux 内核（VFS/overlay、`/proc`、`/dev`、管道、信号、Wisp 网络、Wayland），并与现有 x86-64 / AArch64 ELF 在同一个实例内通过 `execve` 无缝混跑。

## 2. 架构与接口

### 2.1 `execve` 双模识别（`\x7fELF` vs `\0asm`）

- `worker/wasm_x86_64.c` 在 `instance_start` 与 `exec_host.prepare` 中统一走 `wasm_prepare_program`：
  - 魔数为 `\0asm`（`0x00 0x61 0x73 0x6d`）时，标记 `WasmProcess.native_wasm = 1`，不走 ELF 解析；
  - 否则照旧走 `kernel_program_prepare(..., GUEST_ANY, ...)` 运行 ELF。
- 由此在同一个 VMIA 实例中，ELF 进程（如 `/bin/sh`）可以 `fork()` + `pipe()` + `execve()` 直接拉起原生 `.wasm` 子进程，标准流、管道、FD 继承与 `wait4()` 退出码完全一致。

### 2.2 零 WASI 契约与 64 位 ABI 复用（`core/` 零改动）

- Guest `.wasm` 仅导入一个核心函数：`vmia.syscall(nr: i64, a0..a5: i64) -> i64`。
- `worker/wasm_x86_64.c` 将 `self->process.machine` 设为 `GUEST_AARCH64`（采用现代 Linux `asm-generic` 系统调用号表与 64 位结构体布局），直接路由到 `linux_aarch64_syscall()`，**`core/` 无需任何修改**。

### 2.3 独立线性内存与 O(1) 按需精准同步

- Guest `.wasm` 持有自己独立的 `WebAssembly.Memory`（无需 `-fPIC` 动态重定位，也避免 guest 越界写破坏 VMIA 内核内存）。
- `vmia.mjs` 通过 `#nativeWasmSyncSyscall` 按 syscall 语义做精准字节区间拷贝（`#nativeWasmSyncRange`）：
  - 纯标量 syscall（`getpid`、`close`、`lseek`、`exit_group`、`clone` 等）**同步 0 字节**；
  - `write`/`read`/`openat`/`pipe2`/`uname`/`clock_gettime`/`wait4`/`fstat`/`getdents64` 等仅拷贝实际触碰的指针区间；
  - 当 guest 通过 `memory.grow`（如 `malloc`）扩容内存时，在进入 `core/` 前自动扩展 `WasmSpace` 映射。

### 2.4 `vmia.meta` 特征码与零 AST 流式插桩（`runtime/embed/js/wasm_stream_instrument.mjs`）

原生 WASM 的调用栈对宿主不可见，普通同步 syscall 不受影响，但真 `fork()` 与单线程阻塞 syscall（`KERNEL_PARK`，如读空管道、`wait4`）需要把调用栈落入线性内存：

1. **可选自定义段 `vmia.meta`（Section ID = `0`）**：
   - 格式：`magic "VMIA"` (4B) + `flags` (u32 LE: bit 0 = `NEEDS_ASYNC`, bit 1 = `HAS_BITSET`) + `asyncBase` (u32 LE) + 可选染色函数位图；
   - 当 `flags & 1 == 0` 时，加载器 **0 ms 直接原样透传实例化**，不解析任何代码段。
2. **零 AST 流式重写**：
   - 未调 syscall 的纯算力函数（实际项目中通常占 90%+）**不解码任何指令，整段字节直接 `Uint8Array.set`（`memcpy`）透传**；
   - 仅对染色函数做单遍线性重写：带轻量操作数类型栈追踪（支持 `-O2` 下跨 `call` 的操作数栈自动 spill）、`br`/`br_if`/`br_table` 跳转深度修正，以及 Unwind/Rewind 状态机；
   - 通过导入可变全局 `vmia.__async_base` 在实例化后动态 `memory.grow(1)` 分配 64 KiB `async_stack`，无需特殊的 `--global-base` 链接参数。
3. **真 `fork()`、`KERNEL_PARK` 与可移植热快照（`VMIAWASM`）闭环**：
   - `SYS_clone`（无 `CLONE_VM`）直接复用 `core/` 的 `kernel_inprocess_fork`，触发父进程 Unwind → 整块拷贝独立线性内存给子进程实例 → 父进程 Rewind 返回 `child_pid`，子进程 Rewind 返回 `0`；
   - 阻塞 syscall 返回 `KERNEL_PARK` 时触发 Unwind 并返回 `KERNEL_SLICE_PARKED`；事件就绪后 `run_slice` 重试 syscall 并经 `native_wasm_resume` 注入返回值后 Rewind 恢复执行；
   - **可移植快照（`Vmia.snapshotNativeWasm` / `Vmia.restoreNativeWasm`）**：在任意 syscall 边界触发 Unwind，将 `asyncBase`、线性内存大小、原始未插桩 `.wasm` 与所有非零 64 KiB 内存页打包成平台无关的 `VMIAWASM` v1 二进制流（实测计数器快照仅 136 KB），可在全新实例中逐字节无损恢复继续执行；后续在原生端 `vmia`（Linux / macOS / Windows）集成轻量 WASM JIT（如 WAMR Fast JIT）后，即可直接加载同一份 `VMIAWASM` 快照实现浏览器 ↔ 桌面全平台跨架构热迁移。

### 2.5 SDK 里的 musl：符号表自己读

`tools/build_guest_wasm_sdk.sh` 把上游 wasi-libc 的 musl 对象挑一部分放进 `libvmia_musl_pure.a`：碰到 WASI 的（任何名含 `__wasi_` 或 `__imported_wasi_` 的符号，定义或引用）和与 `libvmia_libc.a` 重复定义全局符号的，都不要。挑选由 `tools/wasm_objects.py` 直接读每个对象的 `linking` 自定义段符号表（未定义且无显式名的符号取 import 段的字段名），不调用宿主的 nm：zig 不带 llvm-nm，GNU nm 读 WebAssembly 对象什么也不列，那样筛不掉任何对象（一度让 CI 的自托管 runner 上检查 V 失败）。与 llvm-nm 18 的结果逐个比对过：zig 0.15.2 的 734 个对象，留 576 个，完全一致。

## 3. 实测结果

测试环境：macOS Apple Silicon，Node v24.3.0，`zig 0.15.2`。

1. **真实上游开源库（未修改 Facebook Zstandard `runtime/third_party/zstd/zstd_decoder.c`）**，40 轮 × 379 KiB（14.8 MiB）解压 + `/tmp` 落盘 + `fork()`/`pipe()`/`waitpid()` 子进程校验（哈希一致 `0x6a859589`）：
   - `zstd_app.wasm`（`vmia-cc` 零 WASI 原生 WASM32，388 KB）：**23.9 ms（618.1 MiB/s）**；零 AST 透传率 **94.4%**（63,392 / 67,183 B），插桩膨胀 **2.7%**；
   - `zstd_app.elf`（同源码 x86-64 Linux 静态 ELF，1.9 MB，VMIA 在线 JIT）：**588.8 ms（25.1 MiB/s）**；
   - **原生 WASM 通道快 24.6×，体积小 5×**。
2. **50 MiB 堆内存 syscall 延迟**：10,000 次 `getpid()` 耗时 **8.2 ms（0.82 μs/次）**。
3. **验证用例**：`tests/wasm/native_wasm_guest.mjs`（接入检查 V `tests/wasm/run.sh`）。

## 4. 尚未完成与已知限制

- **内嵌指针结构体**：借壳 64 位 `aarch64` ABI 时，带内嵌指针的 syscall（如 `iovec`/`msghdr`/`sigaction`/`execve` 参数数组）需由 guest libc 包装层做 32→64 位指针扩展；
- **`call_indirect` 染色**：当前流式重写器仅对直接 `call`（`0x10`）做染色与插桩，通过函数指针/虚函数间接调用 `fork()` 尚未覆盖；
- **`argv`/`envp` 传递与 `vmia-musl` SDK**：当前原型 `_start()` 未接收 `argv`/`envp`，正式 `vmia-musl` 工具链将在后续提交中独立落地；
- **多线程与跨端快照**：`vmia-mt.wasm` 下当前将原生 WASM 线程固定在 worker 0；`CLONE_THREAD`、基于 LLVM `dylink.0` 规范的 `dlopen` 动态库加载，以及原生宿主 WASM JIT 跨端快照保存/恢复将在后续迭代中补齐；
- **未在浏览器和原生 Linux/Windows 宿主上运行**：本次仅在 macOS 上的 Node v24 中实测验证。
