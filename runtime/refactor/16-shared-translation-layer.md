# 共享翻译层：设计（尚未实施）

本文只是设计，等评审后再动手。目的：x86-64 和 aarch64 两个影子引擎里做同一件事的部件，凡是能零成本共享的就只留一份；做不到的留两份，但互相标明对方在哪里，并说明为什么分开。

**性能是硬约束，共享排第二。** 只在能证明不增加开销的地方共享：`static inline`、编译期特化（宏或按架构的头文件，类似模板），或者冷路径。热路径上不允许函数指针、虚表或运行时分派：块入口、查找、调度器的检查、系统调用的跳板、写故障路径。两份拷贝是可以接受的结果。

每个模块标为三种之一：

- **共享**：一份代码，两个架构直接调用（只用于冷路径，或本来就与架构无关的部分）。
- **编译期特化共享**：一份源码，按架构的头文件或宏在编译时展开成各自的代码，运行时没有间接调用。
- **有意重复（原因）**：两份代码，各自的函数上一行有 `// Mirror:` 注释指向对方。

## 1. 对照清单

“较成熟”一栏指今天哪一边的机制更完整、测试更充分。文件名相对于 `runtime/`。

| 领域 | x86-64 | aarch64 | 较成熟 | 说明 |
| --- | --- | --- | --- | --- |
| 翻译 | `arch/x86_64/shadow_emit.c`，按块（`engine/shadow/x86_64.c:translate`） | `arch/aarch64/shadow_emit.c:aarch64_translate_page`，按页 | 各自 | 指令格式完全不同，有意重复 |
| 块和页的查找 | `engine/shadow/x86_64.c:x86_shadow_lookup_or_translate`、`find_block`、`publish_table_slot`（按块的哈希表加直接表） | `macos/fixed_native.c:enter_guest_pc_locked`、`windows/aarch64_worker.c:enter_guest_pc_locked`（按页的桶表 `table_index`） | x86 | aarch64 的查找在两个 worker 里各有一份，见“后续” |
| 间接、直接跳转的解析 | `engine/shadow/x86_64.c:x86_64_shadow_resolve_indirect`、`x86_64_shadow_resolve_direct`、`link_block` | 两个 worker 各自的 `aarch64_shadow_resolve_indirect`、`aarch64_shadow_resolve_direct` | x86 | aarch64 两份几乎相同 |
| 代码区（code bank） | `engine/shadow/x86_64.c:x86_shadow_allocate_bank`、`x86_shadow_commit`、`bank_for` | `macos/fixed_native.c:allocate_bank`、`windows/aarch64_worker.c:allocate_bank`，表头 `arch/aarch64/shadow_emit.c:aarch64_build_bank_header` | x86 | x86 按需提交、可接管 AOT 的 bank（`x86_shadow_adopt_bank`） |
| 写监视和失效 | `engine/shadow/x86_64.c:watch_page_locked`、`x86_shadow_write_fault`、`invalidate_range_locked` | `macos/fixed_native.c:arm_watch`、`handle_write_watch_fault`、`fixed_native_invalidate`；`windows/aarch64_worker.c:arm_watch_locked`、`invalidate_range_locked` | x86 | 状态机相同：写保护、首次写入时撤销翻译、恢复可写 |
| 自修改代码的再翻译 | 失效后重新翻译 | `arch/aarch64/shadow_emit.c:aarch64_page_same_source`：源码页的摘要不变就复用旧翻译 | aarch64 | x86 可借用：JIT 反复写同一页而内容不变时省去再翻译（见“后续”） |
| 故障到精确的 guest pc | `engine/shadow/x86_64.c:x86_shadow_catch_fault`、`find_instruction`、`x86_shadow_catch_exception` | `arch/aarch64/shadow_emit.c:aarch64_shadow_guest_pc`（`offset_map`）；故障投递 `engine/shadow/aarch64.h:aarch64_shadow_trap_signal` | x86 | aarch64 的同步故障还不带 ESR（90-known-defects.md） |
| 安全点、kick 和 steer | `engine/shadow/x86_64.c:x86_shadow_steer`、`x86_shadow_request_safe_point`；`windows/worker.c:kick_thread`、`linux/shadow.c:shadow_kick` | `arch/aarch64/shadow_emit.c:aarch64_shadow_guest_pc_exact`；`windows/aarch64_worker.c:kick_thread`；`macos/fixed_native.c:interrupt_guest`、`divert_to_signals` | x86 | aarch64 只在精确的指令起点改道（异步信号跳板），否则稍后重试 |
| 安全点里的信号投递和停驻 | `windows/worker.c:shadow_safe_point`、`linux/shadow.c:safe_point` | `engine/shadow/aarch64.h:aarch64_shadow_safe_point`（两个 aarch64 worker 共用） | 相同 | 都是 `kernel_signal_deliver` 后 `kernel_signal_park` |
| 冻结和停驻 | core 的 `kernel_signal_freeze`、`kernel_signal_park`；worker 在系统调用退出处停驻 | 同一套 core；Windows ARM64、macOS 在系统调用退出处停驻；HOST 锁模式下冻结者持 `KernelLocks.host`（`core/kernel_lock.c:kernel_lock_host`） | 相同 | 一份实现 |
| 系统调用跳板 | `windows/worker.c:x86_64_shadow_handle_syscall`、Linux 的同名函数 | `windows/aarch64_worker.c:aarch64_shadow_handle_syscall`、`macos/fixed_native.c:aarch64_shadow_handle_syscall` | 相同 | 汇编入口在 `arch/*/shadow_entry.S`，有意重复 |
| 线程状态和上下文转换 | `engine/shadow/x86_64.c:x86_shadow_save_context`、`x86_shadow_load_context` | `engine/shadow/aarch64.h:aarch64_shadow_save_context`、`aarch64_shadow_load_context` | 相同 | 状态布局由汇编决定，有意重复 |
| 快照恢复线程 | `engine/shadow/x86_64.c:x86_shadow_thread_restore`；`windows/worker.c:restore_thread`、`restore_guest` | `engine/shadow/aarch64.h:aarch64_shadow_thread_restore`；`windows/aarch64_worker.c:restore_thread`、`restore_guest` | x86 | 进程级部分共享（`windows/snapshot.c`、core） |
| 控制通道 | `windows/snapshot.c:windows_snapshot_control`（两个 Windows worker 共用）、`linux/worker.c` 的 FIFO | 同 Windows；macOS 没有 | x86 | |
| fork | `windows/fork.c`、Linux 的宿主 `fork` | Windows ARM64 无；macOS 的宿主 `fork` | x86 | |
| CPU 模型和指令集策略 | `abi/cpu_model.h`、`arch/x86_64/insn_isa.c`、`arch/x86_64/insn_policy.c:x86_insn_policy_set_cpu` | `arch/aarch64/insn_isa.c`、`aarch64_isa_translator` | x86 | 模型检查共享（`guest_cpu_model_check`）；aarch64 的 worker 只编译过 SIGILL 投递 |
| AOT 和翻译缓存 | `engine/shadow/x86_64_image.c`（整镜像翻译，按 sha256 键缓存） | 无 | x86 | |

**Mirror 对照表**（`// Mirror:` 注释现已加上的成对函数）：

| 领域 | x86-64 | aarch64 |
| --- | --- | --- |
| 快照恢复线程 | `engine/shadow/x86_64.c:x86_shadow_thread_restore` | `engine/shadow/aarch64.h:aarch64_shadow_thread_restore` |
| 安全点 | `windows/worker.c:shadow_safe_point` | `engine/shadow/aarch64.h:aarch64_shadow_safe_point` |
| steer 到精确 pc | `engine/shadow/x86_64.c:x86_shadow_steer` | `arch/aarch64/shadow_emit.c:aarch64_shadow_guest_pc_exact` |
| kick | `windows/worker.c:kick_thread` | `windows/aarch64_worker.c:kick_thread` |
| 恢复的线程 | `windows/worker.c:restore_thread` | `windows/aarch64_worker.c:restore_thread` |
| 恢复入口 | `windows/worker.c:restore_guest` | `windows/aarch64_worker.c:restore_guest` |
| 冻结测试 | `tests/core/test_snapshot_freeze_x86_64.c:arch_stop` | `tests/core/test_snapshot_freeze_aarch64.c:arch_stop` |

其余各行（查找、解析、写监视、故障到 pc、系统调用跳板、上下文转换）在评审后批量加注。

## 2. 建议的共享模块

| 模块 | 冷热 | 方式 | 接口 |
| --- | --- | --- | --- |
| 写监视状态机（`engine/shadow/watch.h`） | 热（写故障路径） | 编译期特化：`static inline`，页大小、桶数由包含者的宏给出 | `shadow_watch_arm(table, page)`、`shadow_watch_fault(table, address) → 0/1`、`shadow_watch_release(table, start, size)`；表是普通结构体，不含回调 |
| 源码页比较（`engine/shadow/page_source.h`） | 冷（只在再翻译时） | 共享：摘要和 `immutable` 判定与指令集无关；aarch64 的 `aarch64_page_same_source` 移到这里，x86 按块的源码范围调用 | `shadow_source_digest(bytes, size, out)`、`shadow_source_same(digest_a, digest_b)` |
| 代码区（`engine/shadow/bank.c`） | 冷（分配和提交），热（地址判定） | 分配、提交共享；`in_bank` 判定是 `static inline` 的区间比较，放在头文件 | `shadow_bank_allocate(hint)`、`shadow_bank_commit(...)`、`shadow_bank_contains(pc)` |
| 页到翻译的表（aarch64 两个 worker 之间） | 热（查找） | 先在 aarch64 内部合并成 `engine/shadow/aarch64.c`，与 x86 有意重复（x86 按块、aarch64 按页，键和粒度不同） | `aarch64_shadow_enter(state, pc)`、`aarch64_shadow_translate_page_locked(page)` |
| 安全点和停驻 | 冷（只在有信号或冻结时） | 已共享：core 的 `kernel_signal_park` 等；各架构只保留上下文转换 | 已有 |
| kick | 冷 | 有意重复（宿主不同：`SuspendThread`/`SetThreadContext` 与信号处理函数）；Windows 两个 worker 的骨架可合成 `windows/threads.c` 的一个函数，把“pc 是否可改道”作为编译期选择的 `static inline` | `windows_kick(guest, steer)`，`steer` 按 worker 编译期确定 |
| 故障到 pc | 冷（故障时） | 有意重复（x86 变长解码、aarch64 用 `offset_map`）；出口统一为 `GuestContext` 加 `KernelTask.fault_*` | 已有 |
| 翻译和 AOT 缓存 | 冷（装入时） | 缓存键、文件格式、sha256 共享（`x86_64_image.c` 的 `image_key`、`copy_code` 中与架构无关的部分）；翻译器本身重复 | `shadow_cache_key(image, isa, out)`、`shadow_cache_open/store` |
| CPU 模型和指令策略 | 冷 | 已共享（`abi/cpu_model.h`、`GuestIsaTranslator`）；aarch64 补上 `--cpu` 入口 | 已有 |
| 控制通道 | 冷 | 已共享到 Windows 两个 worker（`windows/snapshot.c`）；macOS 接入时用 core 的流，宿主部分（FIFO）照 Linux | 已有 |

## 3. 按架构特化的办法

- 热路径的共享代码只能是头文件里的 `static inline` 函数，参数是常量的地方由包含者 `#define`（例如 `SHADOW_WATCH_PAGE_SHIFT` 在 x86 是 12，aarch64 guest 是 14）。不得在热路径上取函数地址。
- 每个架构一个配置头（`engine/shadow/x86_64_config.h`、`engine/shadow/aarch64_config.h`），给出页大小、表大小和状态结构体的名字；共享头文件只依赖这些宏。
- 冷路径可以是普通的外部函数；若需要回到架构代码，用直接调用一个按架构命名的函数（链接时确定），不用回调表。
- 每个重复的函数上一行写 `// Mirror: 文件:函数`；没有对应者写 `// Mirror: none (原因)`，例如 `// Mirror: none (x86 only: variable-length decode)`。只写文件和函数名，不写行号。

## 4. 迁移顺序

每一步单独提交，提交前 check_build 全部通过，并在同一台机器上用 `tests/perf/run.sh` 比较前后（`calls.c`、`pyloop.py` 的时间，`forks.c` 的内存；结果记在 perf-shadow.md），时间退步超过噪声（取三次最快值，差 1% 以上）就不合入。

1. **Mirror 批量注释和检查脚本。** 按第 1 节的表给所有成对函数加注；检查脚本 `tools/check_mirror.sh` 由 check_build 调用：列出所有 `// Mirror:` 行，检查目标文件存在、目标函数在该文件里定义，并且目标的 Mirror 指回来（对称）；`none` 必须带括号里的原因。不改代码，零风险。
2. **aarch64 两个 worker 合并引擎核心**：`translate_page_locked`、`enter_guest_pc_locked`、`aarch64_shadow_resolve_*`、`aarch64_shadow_handle_trap`、bank 分配和写监视移到 `engine/shadow/aarch64.c`，worker 只留宿主部分（如 x86 的 `X86ShadowHost`，这里是编译期的宿主函数）。测试：`tests/arch/aarch64`（qemu）、check_build 的 B、D、G。
3. **源码页比较共享**，x86 在失效后再翻译前先比较摘要。测试：`tests/linux` 的自修改代码用例，`pyloop.py` 计时。
4. **写监视状态机**抽成 `static inline` 头文件，两边包含。这是热路径，单独一步，必须有 perf 对比。
5. **代码区分配**共享。
6. **AOT 缓存键和存储**共享，然后给 aarch64 做整页预翻译的缓存（新功能，另行立项）。
7. **Windows kick 骨架**合并。

## 5. 风险

- **内联失败。** 共享头文件里的函数若因体积不被内联，热路径会多一次调用。对策：热路径函数用 `__attribute__((always_inline))`，perf 对比把关。
- **页大小混淆。** aarch64 guest 页 16K、宿主页可能 4K（Windows ARM64）；写监视必须以 guest 页为单位，宿主保护按宿主页逐个设置。宏参数化时容易写错，要有单元测试覆盖跨宿主页的写。
- **锁模式不同。** x86 worker 用 COARSE/FINE，aarch64 worker 用 HOST；共享的冷路径不能假设某一种锁已持有，接口要写明“调用者持有引擎锁”。
- **macOS 的并行改动。** `macos/worker.c` 正在大幅删减；第 2 步只动 `fixed_native.c` 和新文件。
- **硬件验证不足。** aarch64 的 worker 只能在 qemu 和交叉编译下检查，`SuspendThread`/`SetThreadContext` 和 macOS 的信号改道要在真机上跑。每一步都要列出未在真机验证的部分。

## 6. 后续（不在本次范围）

- aarch64 的 `aarch64_page_same_source` 机制更好，x86 应采用（第 3 步）。
- x86 的整镜像 AOT 和缓存，aarch64 应采用（第 6 步）。
- aarch64 引擎核心在 `macos/fixed_native.c` 和 `windows/aarch64_worker.c` 里各有一份（第 2 步）。
- macOS 的快照：guest 内存还不在 `core/mm.h` 的 `MmSpace` 上（`mmap(NULL)` 由宿主选地址），控制通道和 `--restore` 要动 `macos/worker.c`（11-snapshot.md“aarch64”）。
