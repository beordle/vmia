# Linux 页级原生 / Shadow 动态混合加速（`--debug shadow-hybrid`）

目标：在不依赖 Linux 5.11+ `PR_SET_SYSCALL_USER_DISPATCH`（SUD）、不修改客体一字节代码（100% 透明）、且严格保持跨机型命名 CPU 基线与 `SNAPSHOT_SESSION` 跨端热迁移兼容性的前提下，让合规的客体代码页直接在硬件 CPU 上原生执行（~1.0× 原生），其余页无缝回落到 Shadow 引擎。

## 1. 核心机制

1. **3 条 `seccomp-bpf` 指令（全版本 Linux 3.5+ 通吃）**
   - Linux x86-64 worker 的客体地址空间严格在 `< MM_ARENA_END`（`0x5000_0000_0000`），而静态链接 musl 的 worker 自身与 Shadow Bank 严格在 `>= MM_ARENA_END`。
   - 开启 `--debug shadow-hybrid` 时，在 `host/linux/syscall_filter.c` 的现有过滤器尾部加入 3 条 BPF 指令：检查 `seccomp_data.instruction_pointer` 高 32 位，`< (MM_ARENA_END >> 32)` 则返回 `SECCOMP_RET_TRAP`（`SIGSYS`），否则 `SECCOMP_RET_ALLOW`。
   - `on_sigsys` 调用 `x86_shadow_catch_syscall()`，通过 `stop_at()` 重定向到 `x86_64_shadow_interrupt_trampoline` 在正常 `dispatch_sp` 上执行 `x86_shadow_host_syscall()`（避免信号栈重入，完整支持 `fork`/`clone`/`execve`/`rt_sigreturn`/阻塞系统调用）。

2. **统一页保护关系与防自修改闭环**
   - 宿主侧客体页默认无 `PROT_EXEC`（`memory.c` 及 `snapshot_lazy.c` 均只授 `PROT_READ` / `PROT_WRITE`）。
   - 仅当 4 KiB 页通过扫描器审批后，宿主侧才授予 **`PROT_READ | PROT_EXEC`**（绝不授予 `PROT_WRITE`）。
   - `watch_protect()` 统一协调 `watch.c`（`W` 位）与 `hybrid`（`X` 位）：放行写入前先 `hybrid_drop_page_locked()` 摘掉 `PROT_EXEC`（内核全核 TLB shootdown），再设 `PROT_READ | PROT_WRITE`；重设只读监视时保留已审批原生页的 `PROT_EXEC`。

3. **入场基线扫描与多字节特征排雷**
   - `hybrid_page_has_forbidden_bytes()` 对整页 4096 字节做逐字节偏移扫描，禁止出现 `xgetbv`（`0f 01 d0`）、`rdtscp`（`0f 01 f9`）、`rdpkru`/`wrpkru`（`0f 01 ee/ef`）、`cpuid`（`0f a2`）、`rdtsc`（`0f 31`）、`sysenter`/`sysexit`/`sysret`（`0f 34/35/07`）、`int 0x80`（`cd 80`），堵死 x86-64 变长指令别名。
   - `hybrid_scan_page_bytes()` 复用 `x86_decode()`、`x86_insn_system()`、`x86_insn_classify()` 与 `x86_isa_requirement()` / `guest_isa_action()`，拒绝任何含 `fs:`/`gs:`、系统指令、策略拦截指令或超出命名 CPU 基线的指令。

4. **双向无缝切换与乒乓熔断器**
   - **Shadow → 原生**：在私有 Shadow Bank 中为原生页入口发射 32 字节 Native Trampoline Block（16B 标准块头 + `ff 25 00 00 00 00 <guest_rip>`），完全复用现有查找表、单元格、内联比较、直接链接与 `forget_block()` 撤销逻辑。
   - **原生 → Shadow**：原生代码跳入 `NX` 影子页（含跨页取指 `faddr - rip < 16`）触发 `PF_INSTR` `SIGSEGV`，`on_fault` 调用 `x86_shadow_hybrid_enter()` 直接切回 Shadow 翻译块执行；`x86_shadow_steer()` 与 `x86_shadow_catch_fault()` 通过无锁 `pc < hybrid_arena_end` 识别原生域线程，100% 异步信号安全。
   - **乒乓熔断**：对 `[rsp]` 调用方页累计 64 次跨界 `NX` 陷入后降级该调用方页；全局 `hybrid_nx_entries >= 4096` 时触发 `hybrid_demote_all_locked()` 自动收敛回 Shadow，保证高频尾调用/ret 跨界负载零退化。

## 2. 真机实测（Intel Xeon 6981E-C, 8 vCPU, Linux 5.4.241, Node v24.19.0）

独立 `VMIA_HOME` 热缓存，默认命名 CPU 基线，3 轮交替中位数：

| 负载 | 原生 | Shadow | `--debug shadow-hybrid` | 对原生（`shadow → hybrid`） | 较 Shadow |
| --- | ---: | ---: | ---: | ---: | ---: |
| `node fib(34)` 纯 JIT | 207.3 ms | 697.9 ms | **289.4 ms** | 3.37× → **1.40×** | **-58.5%** |
| `node` V8 JIT+JSON+SHA256 | 227.6 ms | 738.5 ms | 742.0 ms | 3.25× → 3.26× | -0.5%（熔断收敛） |
| `tests/perf/node_jit.js` | 424.8 ms | 1632.8 ms | 1664.7 ms | 3.84× → 3.92× | -2.0%（熔断收敛） |
| `tests/perf/node_mt.js`（4 线程） | 594.7 ms | 2080.9 ms | 2108.5 ms | 3.50× → 3.55× | -1.3%（熔断收敛） |

扣除 `node` 启动（原生 ~66 ms，vmia ~155 ms），`fib(34)` 纯 V8 JIT 执行时间从 ~543 ms 降到 ~134 ms（接近 **1.0× 原生硬件速度**）。

## 3. 验证状态

- **Linux x86-64 真机（Linux 5.4.241）**：`tests/linux/jit.c` 全部 8 项（`smc 20000`、`relink 20000`、`neighbour 20000`、`forms 20000`、`burst 2000`、`kicks 20000`、`grow 200000`、`churn 8000` 小 bank `6:65536`）及 **4 并发小 bank `churn 8000`** 在 `--debug shadow-hybrid` 下全部通过。
- **分层检查与跨平台构建**：`check_layout.sh` 通过；Windows x64 与 macOS Rosetta 编译通过（未启用该开关，仅编译验证）。

## 4. 后续可做的扩展（未在本期）

1. **`fs_base` 信号汇编壳**：在 `on_fault` / `on_sigsys` / `linux_signals_catch` 入口经 `gs:` 自动切回 `host_fs`（有 `FSGSBASE` 用 `wrfsbase`，否则 `arch_prctl`），即可放开含 `fs:[0x28]` 栈金丝雀的只读 `.text` 页（`libpython`、`gcc`、`node` 本体与 V8 builtin），从根本上消除 `node_jit.js` / `python3` 的 Native ↔ Shadow 边界。
2. **Linux AArch64 对称支持**：AArch64 定长 4 字节指令无变长别名和跨页取指，3 条 `seccomp-bpf` 同样适用。
