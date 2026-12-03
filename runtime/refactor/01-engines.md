# 阶段 1：执行引擎划界，归档 Unicorn 路径

目的：每个平台的执行方式收敛成边界清楚的**引擎**，选择哪个引擎的逻辑只在一处；不再维护的 Unicorn 加 AOT 路径移到 `archive/exec-legacy/`。

**原地执行是必备能力，保留。** guest 与宿主同架构时，guest 代码原地映射、由宿主 CPU 直接执行，只改写宿主不能直接执行的少数指令。它和影子翻译是两种并列的引擎，不是新旧关系。早先"只留影子引擎、归档原地执行"的方案已由项目负责人否决。

| 引擎 | 适用 | 做法 | 现在的实现 |
| --- | --- | --- | --- |
| native（原地执行） | guest 与宿主同架构 | 原地映射，直接执行；`svc`/`syscall`、线程指针、宿主保留寄存器等在执行前改写（构建期 profile 或运行时扫描）；guest 写代码靠写监视和双映射 | macOS：`worker.c` 的 `map_image`、`enter_guest`、`dispatch_syscall`，加 `guest_code.c`、`guest_jit.c`、`syscall_entry.c`、`entry.S`。Windows x64：`windows/worker.c` 的模式 (i) |
| shadow（影子翻译） | 任意组合；跨架构时是唯一选择 | 代码页对宿主只是数据，按页或按块翻译到影子区执行 | macOS：`fixed_native.c`。Windows：`x86_shadow.c`、`aarch64_worker.c` |

## 现状：macOS 的五条路径和两个引擎

| 编号 | 路径 | 入口 | 何时被选中 | 归属 |
| --- | --- | --- | --- | --- |
| 1 | profile 改写 | `install_program` 里的 `#ifdef ELF_RUNTIME_ALPINE` 分支（`worker.c:1282-1335`） | 带解释器的动态 PIE，且程序和 musl 的 SHA-256 都命中构建期生成的 profile | native，构建期 profile |
| 2 | Unicorn 加 AOT | `fixed_elf_install`、`fixed_elf_run`（`worker.c:1534-1541`） | 固定地址 `ET_EXEC`，且链接了 Unicorn，且没有设置 `ELFRUN_FIXED_NATIVE` | **归档**（1.3） |
| 3 | native rebase | `map_image` 里的 rebase 分支 | 静态 `ET_EXEC`，设置了 `ELFRUN_NATIVE_REBASE`，且 rebase 规划成功 | native，加载期 rebase（实验，环境变量开启） |
| 4 | 原地原生执行 | `install_program` → `map_image` → `enter_guest` | **不带解释器的静态 PIE，所有构建配置下都走这条** | native |
| 5 | 影子引擎 | `fixed_native_install`、`fixed_native_run`（`worker.c:1525-1533`） | 没命中 profile 的动态 PIE；没链接 Unicorn 时的固定地址 `ET_EXEC`；从路径 5 里 `execve` 出来的任何程序 | shadow |

启动时的选择逻辑在 `prepare_program`（`worker.c:1193-1273`）和 `main`（`worker.c:1525-1549`）：

| 程序类型 | 未链接 Unicorn | 链接了 Unicorn |
| --- | --- | --- |
| 静态 PIE，无 `PT_INTERP` | 路径 4 | 路径 4 |
| 动态 PIE，无匹配 profile | 路径 5 | 路径 5 |
| 动态 PIE，profile 和 musl 都匹配 | 路径 1 | 路径 1 |
| 固定地址 `ET_EXEC` | 路径 5 | 路径 2 |
| 静态 `ET_EXEC` 加 `ELFRUN_NATIVE_REBASE=1` | 路径 3 | 路径 3 |

`execve` 时的选择逻辑在 `replace_program`（`worker.c:1416-1464`）。从路径 5 出发的 `execve` 一律留在路径 5，包括静态 PIE（`fixed_native.c:268-283` 的非固定地址分支）。

## 现状：Windows x64 的两种模式

`windows/worker.c` 用 `ELF_RUNTIME_X86_SHADOW` 在编译期区分，产出两个可执行文件：

| 模式 | 构建脚本 | 做法 | 归属 |
| --- | --- | --- | --- |
| (i) 静态 profile 陷阱改写 | `windows/build.py` | 构建期用 objdump 找出每个受支持 ELF 里的 `syscall` 和 `%fs:` 指令，运行时改成 `ud2`，由向量化异常处理函数 `handle_trap` 模拟。没有 profile 的 ELF 直接拒绝 | native |
| (ii) 影子翻译 | `windows/build_x86_64_shadow.sh` | `x86_shadow.c` 加 `arch/x86_64/shadow_emit.c` | shadow |

回归套件目前只运行模式 (i) 的可执行文件。Windows ARM64 只有 shadow。

两种模式都保留。把它们合进一个可执行文件、像 macOS 一样在运行时选择，是阶段 5 的工作（5.5），不在本阶段做。

## 步骤

### 1.1 引擎选择集中到一处

**状态：已完成，未在 macOS 上运行。** `select_engine` 在 `macos/worker.c`，规则表写在它上方的注释里。

**做什么。** macOS 现在在三处各自决定走哪条路径：`prepare_program`（设置 `use_shadow`、`rebased`、`rewrite`）、`main`（`worker.c:1525-1549`）、`replace_program`（`worker.c:1416-1464`），外加 `use_fixed_native()` 和 `fixed_native_active()` 的组合判断。改为：

```c
typedef enum { ENGINE_NATIVE, ENGINE_SHADOW } EngineKind;
// 只看程序本身和当前引擎，不看构建开关以外的任何状态。
static EngineKind select_engine(const InputProgram *input, EngineKind current);
```

`main` 和 `replace_program` 都只调用它，再按结果分派到 native 的 `install_program` 或 shadow 的 `fixed_native_install`。选择规则保持现状，写成函数顶部的一张注释表：

| 程序 | 当前引擎 | 结果 |
| --- | --- | --- |
| 任意 | shadow | shadow（影子引擎不能把进程交还原地执行，见下） |
| 动态 PIE，无匹配 profile | native 或启动 | shadow |
| 动态 PIE，程序和 musl 的 profile 都匹配 | native 或启动 | native |
| 固定地址 `ET_EXEC`，设置了 `ELFRUN_NATIVE_REBASE` 且规划成功 | native 或启动 | native（rebase） |
| 其他固定地址 `ET_EXEC` | native 或启动 | shadow |
| 静态 PIE | native 或启动 | native |

"shadow 不能切回 native"是现状的限制，不是设计要求：影子引擎激活后进程的线程状态、信号处理都由它持有。阶段 5 的 `Engine.reset` 之后可以重新评估。

**不改行为。** 只是把分散的判断合并。`InputProgram.use_shadow` 删除，改用返回值。

**完成标准。** `worker.c` 里除 `select_engine` 外没有任何按程序类型或环境变量选择引擎的判断；`main` 和 `replace_program` 只按它的返回值分派。`fixed_native_install` 仍有三个调用点（启动、shadow 内部的 `execve`、native 到 shadow 的 `execve`），它们装载的引擎相同，只是时机不同。

### 1.2 定义执行后端钩子，解开 `guest_code` 的转发

**状态：已完成。** 只把直接调用换成间接调用，不改行为。

**接口。** `core/exec_hooks.h`、`core/exec_hooks.c`（清单 `core` 节）：

```c
typedef struct ExecHooks {
    void (*invalidate)(uint64_t start, size_t size);  // guest 内存内容或权限变了
    void (*host_block)(void);                         // 当前线程将在宿主里阻塞（持进程锁）
    void (*host_unblock)(void);
    int (*thread_signal_pending)(void);               // 后端自己持有、内核信号状态还看不到的线程信号
    int translates_all;                               // guest 代码只从翻译结果执行
} ExecHooks;
void exec_hooks_set(const ExecHooks *hooks);          // NULL 恢复空操作
const ExecHooks *exec_hooks(void);
// 调用方用 exec_invalidate()、exec_host_block()、exec_host_unblock()
```

与早先草稿的差别，以及原因：

- **没有 `host_enter`、`host_leave`。** 它们只在后端自己的 syscall 分发里调用（`worker.c` 的 `dispatch_syscall`、`fixed_native.c` 的分发），内核层从不调用，不属于后端对内核的接口。
- **增加了 `thread_signal_pending` 和 `translates_all`。** `darwin_guest.c` 原来直接调用 `fixed_native_has_thread_pending()`（三处阻塞等待）和 `fixed_native_active()`（`is_translated_memory`），不收进钩子就去不掉对 `fixed_native.h` 的依赖。前者在阶段 2 移入任务的信号状态，后者在阶段 5 成为 `Engine` 的能力标志。（`thread_signal_pending` 已删除：线程信号在 `KernelTask` 的队列里。）

**注册时机：后端激活时，而不是在 `main` 里注册一次。** macOS 的执行路径会在运行时切换：路径 1 到 4 的进程 `execve` 时可以进入 `fixed_native_run`（`worker.c` 的 `replace_program` 和 `run_guest`）。所以：

- `worker.c` 的 `main` 先注册 `guest_code_exec_hooks`（`guest_code.c`）。
- `fixed_native_run` 在置 `engine.active = 1` 的地方注册自己的钩子。此时进程只有一个 guest 线程（`execve` 的前提），注册不需要同步。
- 原来两处失效都无条件调用，现在只调用当前后端的。这与原行为一致：切到 `fixed_native` 之前 `remove_program` 已经调用 `guest_code_reset`，`guest_code_invalidate` 在 `code.entries` 为 0 时什么也不做。
- Windows x64 影子引擎在 `x86_shadow_init` 里注册。`windows/worker.c` 里六处包在 `#ifdef ELF_RUNTIME_X86_SHADOW` 里的 `x86_shadow_invalidate_range` 改为无条件的 `exec_invalidate`；静态改写构建不注册，钩子为空操作，与原来编译掉的效果相同。`x86_shadow_invalidate_range` 不再导出。
- Windows x64 模式 (i) 不注册：它没有需要失效的翻译结果。
- Windows ARM64 不改：`aarch64_worker.c` 的 `invalidate_range_locked` 是同一文件里引擎自己的调用，内核层不经过它。阶段 5 把引擎拆出时再接入。

`fixed_native.c` 的 `invalidate`、`host_*`、`has_thread_pending` 改为 `static`，只经钩子表暴露；`guest_code.c:208-224` 的转发删除。

**结果。** `fd_events.c`、`guest_futex.c` 不再包含 `guest_code.h`；`darwin_guest.c` 不再包含 `fixed_native.h`。`darwin_guest.c` 仍包含 `guest_code.h`（`guest_code_available`）和 `guest_jit.h`（12 处 `guest_jit_*`）：它们是 native 引擎向内核层暴露的能力（可执行映射、JIT 双映射），在阶段 2.6 和 5 并入 `Engine` 接口。

**与目标架构的关系。** `ExecHooks` 是 `Engine` 接口（见 [ARCHITECTURE.md](ARCHITECTURE.md)）的前身。它现在是全局注册、无参数的，因为进程对象和线程对象要到阶段 2 才存在。后续演进：

| 阶段 | 变化 |
| --- | --- |
| 2.6 | 全局的 `exec_hooks()` 改为 `process->engine`，函数加上 `KernelTask *` 或 `KernelProcess *` 参数，改名为 `Engine`；`thread_signal_pending` 并入任务的信号状态后删除 |
| 4b、4d | 增加 `context_get`、`context_set`、`kick` |
| 5.2 | 增加 `load`、`run`、`reset`，实现移入 `engine/shadow/`；`translates_all` 成为能力标志，`windows/memory.c` 里按 `ELF_RUNTIME_X86_SHADOW` 区分的权限规则改为读它 |

### 1.3 归档 Unicorn 加 AOT（路径 2）

**状态：已完成**（与 1.5 同一次提交）。`loader.fixed-arm64`、`app.claude-*` 改走影子引擎后尚未在 macOS 上运行。

只在设置 `ELFRUN_UNICORN` 的构建里存在，默认构建不包含，也不在回归套件的默认运行里。归档不需要真实宿主上的闸门。

**归档目录。** `archive/exec-legacy/`，保持原有相对结构（`runtime/...`、`tests/...`）。新增 `archive/exec-legacy/README.md`，写明：归档时的提交号、路径简介、当时的构建命令、"冻结状态，不保证能与当前代码一起编译"。

**移动的文件。**

| 文件 | 说明 |
| --- | --- |
| `macos/fixed_elf.c`、`fixed_elf.h`、`fixed_aot.c`、`fixed_aot.h` | Unicorn 执行和 AOT 缓存 |
| `macos/unicorn-2.1.4-block-budget.patch` | Unicorn 补丁 |
| `runtime/aot_cache.py`、`runtime/TRACE_COMPILATION.md` | AOT 工具和设计文档 |
| `tests/elf-runtime/fixtures/fixed_aot_aarch64.S` | 只被 AOT 用例使用（迁移时确认） |

**同步修改。**

| 文件 | 改动 |
| --- | --- |
| `macos/worker.c` | 删除 `ELF_RUNTIME_FIXED_ARM64` 分支和 `use_fixed_native()`（固定地址 `ET_EXEC` 一律走 shadow）；`prepare_program` 不再检查 `ELFRUN_FIXED_AOT` 和 `WORKER_AOT_EXPORT_ENV`；删除 "AOT pack requires..." 的错误 |
| `macos/process.h`、`process.c` | 删除 `WORKER_AOT_FD`、`WORKER_FIXED_AOT`、`WORKER_AOT_EXPORT`、`WORKER_HOT_TRACES`、`WORKER_FIXED_NATIVE` 及对应环境变量；`worker_spawn` 去掉 `aot_pack` 参数；`worker_open_aot_pack` 删除 |
| `macos/launcher.c` | 删除 `aot-pack` 子命令 |
| `macos/instance.c` | 选项掩码随 `process.h` 调整（顺带消除 `ELFRUN_FIXED_NATIVE=1` 下 `run --instance` 返回 `EINVAL` 的缺陷） |
| `runtime/build.sh` | 删除 `ELFRUN_UNICORN` 处理 |
| `tools/check_build.sh` | 检查 B 不再有"未检查"的文件 |
| `tests/elf-runtime/suite.py`、`bun_jsc.py`、`claude_startup.py` | 见 1.5 |

**完成标准。** `grep -rn 'ELF_RUNTIME_FIXED_ARM64\|ELFRUN_FIXED_AOT\|ELFRUN_AOT\|ELFRUN_FIXED_NATIVE\|ELFRUN_HOT_TRACES\|unicorn' runtime/ tests/` 只剩归档说明；交叉编译检查通过。

### 1.4 修正 native 到 shadow 的 `execve`

**状态：已完成（与 1.1 同一次提交），未在 macOS 上运行。** 读代码确认原来的问题不是"可能"而是必然：`exec_guest`（`darwin_guest.c`）在 `dispatch_syscall` 持有 `process_lock` 时调用 `replace_program`，而 `fixed_native_run` 在翻译入口前对同一把非递归锁加锁，所以从静态 PIE `execve` 一个没有 profile 的动态 PIE 会卡死。现在 `replace_program` 只装载，记下 `exec_engine = ENGINE_SHADOW`；`dispatch_syscall` 释放锁后 `siglongjmp(guest.completed, 2)`，由 `run_guest` 在主栈上调用 `fixed_native_run`。顺带：`exec_guest` 在 `execve` 成功后登记可执行文件和 `/proc/self` 信息的两步，原来在这条路径上被 `_exit` 跳过，现在会执行。`execve` 只在 `live_threads == 1` 时允许（`dispatch_syscall`），而主 guest 线程退出后宿主主线程仍计入 `live_threads`，所以执行 `execve` 的一定是主线程，`guest.completed` 指向 `run_guest`。

`replace_program`（`worker.c:1448`）在 native 引擎里处理 `execve` 时直接调用 `fixed_native_run`。这时它仍持有进程锁，并且运行在 64 KiB 的调度栈上，而 `fixed_native.c:1705` 会再次加锁（见 [90-known-defects.md](90-known-defects.md)）。原方案是随路径 4 删除这段代码，现在路径 4 保留，要正面修正。

**做什么。** `run_guest` 已经有一条从主栈进入影子引擎的路径（`outcome == 2`，`worker.c:1054`）。`replace_program` 选中 shadow 时只做 `fixed_native_install` 并记下入口，然后按 native 引擎完成 `execve` 的方式回到 `run_guest`（释放进程锁、离开调度栈），由那里调用 `fixed_native_run`。

**验证。** 需要 macOS：从静态 PIE `execve` 一个动态 PIE（无 profile），以及反复 `execve` 的用例。执行者没有 macOS 时只提交代码，在提交说明里写明未在 macOS 运行。

### 1.5 迁移测试和文档（只涉及路径 2）

**状态：已完成。** 删除的用例代码和文档段落原样放在 `archive/exec-legacy/`（`tests/elf-runtime/suite_excerpts.py`、`README.md`）。`loader.fixed-arm64` 去掉了 `UC_ERR_*` 断言和轨迹编译部分，其余断言不变；影子引擎的故障信息同样以 `elfrun: translated ARM64 stopped at` 开头。

| 用例（`suite.py` 行号） | 处理 |
| --- | --- |
| `loader.fixed-arm64`（1362）：断言里有 `UC_ERR_*` 字符串 | 改写为在影子引擎下运行同一个 ELF，去掉 Unicorn 专有断言 |
| `rewrite.fixed-aot-arm64`（1523） | 归档 |
| `app.claude-version-arm64`（1537）、`app.claude-install-arm64`（1340） | 保留，去掉 `--unicorn` 和 AOT 相关的环境变量与断言 |

`suite.py` 的 `--unicorn` 参数删除，`clean_environment` 里的 AOT 变量名删除。`bun_jsc.py`、`claude_startup.py` 同步清理。

| 文档 | 处理 |
| --- | --- |
| `runtime/README.md` 的 "Fixed-address AArch64 ELF on macOS"、"Load-time AOT"、"Offline packages and RocksDB" | 移到 `archive/exec-legacy/README.md`；固定地址 ELF 一节改写为"走影子引擎" |
| `runtime/README.md` | 新增一节"执行引擎"，说明 native 和 shadow 两个引擎、各自适用范围和选择规则（1.1 的表） |
| 根 `README.md`、`PERFORMANCE_HANDOFF.md`、`tests/elf-runtime/README.md` | 去掉指向 `TRACE_COMPILATION.md` 和 Unicorn 的内容，改指 `archive/exec-legacy/` |

## 本阶段完成后的状态

- macOS：两个引擎，选择逻辑只在 `select_engine`；内核层只经 `ExecHooks` 与引擎交互（`guest_code_available`、`guest_jit_*` 除外，见 1.2）。
- Windows x64：两种模式明确为 native 和 shadow 两个引擎，失效经 `ExecHooks`。
- 不再有依赖 Unicorn 的源文件；交叉编译检查覆盖 `macos/` 下全部文件。
- native 到 shadow 的 `execve` 不再持锁跨栈进入影子引擎。
