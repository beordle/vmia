# 阶段 1：执行后端收敛，旧执行路径归档

目的：每个平台只留一条执行路径（影子翻译引擎），其余移到 `archive/exec-legacy/`。完成后 `macos/worker.c` 和 `windows/worker.c` 里不再有选择执行路径的 `#ifdef` 和 `getenv`。

## 现状：macOS 的五条路径

| 编号 | 路径 | 入口 | 何时被选中 |
| --- | --- | --- | --- |
| 1 | profile 改写 | `install_program` 里的 `#ifdef ELF_RUNTIME_ALPINE` 分支（`worker.c:1282-1335`） | 带解释器的动态 PIE，且程序和 musl 的 SHA-256 都命中构建期生成的 profile |
| 2 | Unicorn 加 AOT | `fixed_elf_install`、`fixed_elf_run`（`worker.c:1534-1541`） | 固定地址 `ET_EXEC`，且链接了 Unicorn，且没有设置 `ELFRUN_FIXED_NATIVE` |
| 3 | native rebase | `map_image` 里的 rebase 分支 | 静态 `ET_EXEC`，设置了 `ELFRUN_NATIVE_REBASE`，且 rebase 规划成功 |
| 4 | 原地原生执行 | `install_program` → `map_image` → `enter_guest` | **不带解释器的静态 PIE，所有构建配置下都走这条** |
| 5 | 影子引擎 | `fixed_native_install`、`fixed_native_run`（`worker.c:1525-1533`） | 没命中 profile 的动态 PIE；没链接 Unicorn 时的固定地址 `ET_EXEC`；从路径 5 里 `execve` 出来的任何程序 |

启动时的选择逻辑在 `prepare_program`（`worker.c:1193-1273`）和 `main`（`worker.c:1525-1549`）：

| 程序类型 | 未链接 Unicorn | 链接了 Unicorn |
| --- | --- | --- |
| 静态 PIE，无 `PT_INTERP` | 路径 4 | 路径 4 |
| 动态 PIE，无匹配 profile | 路径 5 | 路径 5 |
| 动态 PIE，profile 和 musl 都匹配 | 路径 1 | 路径 1 |
| 固定地址 `ET_EXEC` | 路径 5 | 路径 2 |
| 静态 `ET_EXEC` 加 `ELFRUN_NATIVE_REBASE=1` | 路径 3 | 路径 3 |

`execve` 时的选择逻辑在 `replace_program`（`worker.c:1416-1464`）。从路径 5 出发的 `execve` 一律留在路径 5，包括静态 PIE（`fixed_native.c:268-283` 的非固定地址分支）。

### 路径 5 对旧代码的依赖

归档前必须先解开这些依赖：

| 文件 | 路径 5 是否需要 | 说明 |
| --- | --- | --- |
| `macos/signal_frame.c` | **需要** | `fixed_native.c:1020`、`1039`、`1418` 调用它构造和恢复信号帧 |
| `macos/guest_futex.c` | **需要** | `fixed_native.c:1090`、`1103`、`1161`、`1343`、`1510`、`1513` |
| `macos/jit_publish.h` | **需要** | `fixed_native.c:397`、`595` |
| `macos/guest_code.c` | 间接 | `darwin_guest.c`、`fd_events.c`、`guest_futex.c` 调用 `guest_code_host_block` 等函数，`guest_code.c:208-224` 在路径 5 激活时把它们转发给 `fixed_native_host_block` 等 |
| `macos/guest_jit.c` | 仅为链接 | 路径 5 下 `jit.code` 为空，所有函数是空操作；`darwin_guest.c` 有 12 处调用 |
| `macos/syscall_entry.c` | 仅为链接 | `worker.c:1494` 无条件调用 `syscall_entry_set_pid` |
| `macos/entry.S` | 仅为链接 | 被 `guest_code.c`、`guest_jit.c`、`syscall_entry.c` 引用 |
| `macos/jit_alias.h` | 仅常量 | `worker.c:202`、`1118-1120` 和 `guest_jit.c:18-20` 用了 `JIT_*_PAGE_SIZE` |

`darwin_guest.c:1792-1794` 的 `is_translated_memory()` 根据当前路径改变 `mmap` 和 `mprotect` 的语义（`GUEST_SHADOW_EXEC`、`can_protect`、地址提示）。归档后只剩"已翻译"这一种情况，相关分支要一并简化。

## 现状：Windows x64 的两种模式

`windows/worker.c` 用 `ELF_RUNTIME_X86_SHADOW` 区分：

| 模式 | 构建脚本 | 做法 |
| --- | --- | --- |
| (i) 静态 profile 陷阱改写 | `windows/build.py` | 构建期用 objdump 找出每个受支持 ELF 里的 `syscall` 和 `%fs:` 指令，运行时改成 `ud2`，由向量化异常处理函数 `handle_trap` 模拟。没有 profile 的 ELF 直接拒绝 |
| (ii) 影子翻译 | `windows/build_x86_64_shadow.sh` | `x86_shadow.c` 加 `arch/x86_64/shadow_emit.c` |

回归套件目前只运行模式 (i) 的可执行文件。

## 步骤

### 1.1 闸门：静态 PIE 启动时走影子引擎

**做什么。** 改 `prepare_program` 和 `main`，让不带 `PT_INTERP` 的 `ET_DYN` 也走 `fixed_native_install`。

- `prepare_program` 在 `worker.c:1204` 提前返回时，对非固定地址的程序设置 `use_shadow = 1`。
- `fixed_native_install` 的参数 `interpreter` 此时指向一个全零的 `ElfImage`（`region_count` 为 0）。`fixed_native.c:204` 只读它的 `region_count`。函数其余部分在没有解释器时是否正确，**待确认**：从路径 5 `execve` 一个静态 PIE 已经走这段代码（`worker.c:1426-1437`），可以作为参照。

**在 macOS 上验证。** 跑下面这些依赖路径 4 的用例（`suite.py` 行号）：

| 用例 | 行号 | 预期 |
| --- | --- | --- |
| `loader.static-pie` | 1782 | 通过 |
| `loader.vdso` | 1317 | 通过 |
| `fd.epoll-eventfd-aarch64` | 1293 | 通过 |
| `net.udp-arm64`、`net.tcp-http` | 1331、1342 | 通过 |
| `instance.unix` | 1356 | 通过 |
| `isolation.*` | 1818 | 通过 |
| `syscall.veneer-aarch64` | 1289 | **预期失败**：它检查的是路径 4 的 syscall 跳板，见 1.5 |
| `rewrite.elf-jit-shadow-aarch64`、`rewrite.elf-jit-batch-aarch64` | 1648、1656 | **待确认**：检查 `guest_code` 的行为，影子引擎下输出可能不同 |
| `rewrite.elf-jit-alias`、`-inflight`、`-hot` | 1675 | **待确认**：依赖 `guest_jit` 的 memfd 双映射，影子引擎下 `guest_jit_memfd` 返回 `-ENOSYS` |

同时按 `PERFORMANCE_HANDOFF.md` 的命令测一个静态 PIE 负载在路径 4 和路径 5 下的耗时。

**闸门条件。** 表中"预期通过"的用例全部通过。不满足就停下来报告，不要继续 1.3。（1.2 是不改行为的解耦，不依赖这个闸门，可以先做。）"待确认"的用例如果失败，记录失败原因，在 1.5 决定是改写用例还是随路径 4 归档。

**完成标准。** 默认构建下，任何 ELF 启动都进入 `fixed_native_run`。路径 1 到 4 的代码还在，但默认构建下已不可达（路径 2 和 3 仍可通过环境变量进入）。

### 1.2 定义执行后端钩子，解开 `guest_code` 的转发

**状态：已完成。** 不依赖 1.1 的闸门：只把直接调用换成间接调用，不改行为。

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
- **增加了 `thread_signal_pending` 和 `translates_all`。** `darwin_guest.c` 原来直接调用 `fixed_native_has_thread_pending()`（三处阻塞等待）和 `fixed_native_active()`（`is_translated_memory`），不收进钩子就去不掉对 `fixed_native.h` 的依赖。前者在阶段 2 移入任务的信号状态，后者在阶段 5 成为 `Engine` 的能力标志。

**注册时机：后端激活时，而不是在 `main` 里注册一次。** macOS 的执行路径会在运行时切换：路径 1 到 4 的进程 `execve` 时可以进入 `fixed_native_run`（`worker.c` 的 `replace_program` 和 `run_guest`）。所以：

- `worker.c` 的 `main` 先注册 `guest_code_exec_hooks`（`guest_code.c`）。
- `fixed_native_run` 在置 `engine.active = 1` 的地方注册自己的钩子。此时进程只有一个 guest 线程（`execve` 的前提），注册不需要同步。
- 原来两处失效都无条件调用，现在只调用当前后端的。这与原行为一致：切到 `fixed_native` 之前 `remove_program` 已经调用 `guest_code_reset`，`guest_code_invalidate` 在 `code.entries` 为 0 时什么也不做。
- Windows x64 影子引擎在 `x86_shadow_init` 里注册。`windows/worker.c` 里六处包在 `#ifdef ELF_RUNTIME_X86_SHADOW` 里的 `x86_shadow_invalidate_range` 改为无条件的 `exec_invalidate`；静态改写构建不注册，钩子为空操作，与原来编译掉的效果相同。`x86_shadow_invalidate_range` 不再导出。
- Windows ARM64 不改：`aarch64_worker.c` 的 `invalidate_range_locked` 是同一文件里引擎自己的调用，内核层不经过它。阶段 5 把引擎拆出时再接入。

`fixed_native.c` 的 `invalidate`、`host_*`、`has_thread_pending` 改为 `static`，只经钩子表暴露；`guest_code.c:208-224` 的转发删除。

**结果。** `fd_events.c`、`guest_futex.c` 不再包含 `guest_code.h`；`darwin_guest.c` 不再包含 `fixed_native.h`。`darwin_guest.c` 仍包含 `guest_code.h`（只为 `guest_code_available`）和 `guest_jit.h`，留到 1.3。

**与目标架构的关系。** `ExecHooks` 是 `Engine` 接口（见 [ARCHITECTURE.md](ARCHITECTURE.md)）的前身。它现在是全局注册、无参数的，因为进程对象和线程对象要到阶段 2 才存在。后续演进：

| 阶段 | 变化 |
| --- | --- |
| 2.6 | 全局的 `exec_hooks()` 改为 `process->engine`，函数加上 `KernelTask *` 或 `KernelProcess *` 参数，改名为 `Engine`；`thread_signal_pending` 并入任务的信号状态后删除 |
| 4b、4d | 增加 `context_get`、`context_set`、`kick` |
| 5.2 | 增加 `load`、`run`、`reset`，实现移入 `engine/shadow/`；`translates_all` 成为能力标志，`windows/memory.c` 里按 `ELF_RUNTIME_X86_SHADOW` 区分的权限规则改为读它 |

### 1.3 归档 macOS 的路径 1 到 4

**归档目录。** `archive/exec-legacy/macos/`，保持原有相对结构。新增 `archive/exec-legacy/README.md`，写明：归档时的提交号、每条路径的简介、当时的构建命令、"冻结状态，不保证能与当前 `core/` 一起编译"。

**移动的文件。**

| 文件 | 属于哪条路径 |
| --- | --- |
| `macos/worker.c` 的**副本** | 1、3、4 的全部逻辑在这里。归档一份完整副本，原文件按下文精简 |
| `macos/rewrite_x18.py` | 1 |
| `macos/fixed_elf.c`、`fixed_elf.h`、`fixed_aot.c`、`fixed_aot.h` | 2 |
| `macos/unicorn-2.1.4-block-budget.patch` | 2 |
| `runtime/aot_cache.py` | 2 |
| `runtime/TRACE_COMPILATION.md` | 2，整份文档 |
| `core/elf_rebase.c`、`core/elf_rebase.h` | 3 |
| `macos/guest_code.c`、`guest_code.h`、`code_dispatch.h` | 1（Node）、3、4 |
| `macos/guest_jit.c`、`guest_jit.h`、`jit_dispatch.h` | 1（Node）、3、4 |
| `macos/jit_alias.c`、`jit_alias.h` | 仅 JIT 探针测试 |
| `macos/syscall_entry.c`、`syscall_entry.h` | 1、3、4 |
| `macos/entry.S` | 1、3、4 |

**保留的文件。** `signal_frame.c/.h`、`guest_futex.c/.h`、`jit_publish.h`、`fixed_native.c/.h`、`runtime/elf_dependencies.py`（`windows/build.py:15` 也导入它）。

**精简 `macos/worker.c`。** 保留的部分：

| 保留内容 | 现在的位置 |
| --- | --- |
| `report`、`free_elf`、`read_elf` | 138-162 |
| `InputImage`、`InputProgram`（去掉 `rebase`、`rebased`、`use_shadow`、`rewrite`、`application` 字段）、`read_image`、`destroy_input` | 1154-1191 |
| `prepare_program`：读 ELF、读解释器、校验解释器是不带 `PT_INTERP` 的 `ET_DYN` | 1193-1195、1204-1213、1264-1272 的合并 |
| `replace_program`：只留从路径 5 出发的分支 | 1417-1437 |
| `main`：初始化、`prepare_program`、`fixed_native_install`、`fixed_native_run` | 1470-1533 中不属于其他路径的部分 |
| `process_lock`，以及 `execution` 里的 `memory`、`rootfs`、`trace`、`diagnostic_fd` | 113、117-134 |

删除的部分（已在归档副本里）：42-97 的全部 profile 类型和头文件；`GuestThread` 和线程局部的 `guest`；`map_image`；`bind_x18`、`install_x18`、`map_library`、`library_mmap`；`dispatch_syscall`；`capture_signal`、`dispatch_fault`、`generated_control`；全部 rebase 重放函数；`run_guest`、`use_fixed_native`；`enter_thread`、`clone_thread`；`install_program`、`remove_program`；`ELF_RUNTIME_JIT_PROBE` 分支。

**同步修改的其他文件。**

| 文件 | 改动 |
| --- | --- |
| `macos/darwin_guest.c` | 删除 `guest_jit_*` 的 12 处调用（324、363、927、1851、1874、1905、1984、2026、2573、2576、2580、2628）及其分支；删除 `guest_code_available`（1810）；`is_translated_memory()`（1792-1794）恒为真，删除函数并化简所有调用点 |
| `macos/process.h`、`process.c` | 删除选项 `ELFRUN_FIXED_NATIVE`、`ELFRUN_NATIVE_REBASE`、`ELFRUN_AOT_EXPORT`、`ELFRUN_FIXED_AOT`、`ELFRUN_AOT_PACK`、`ELFRUN_HOT_TRACES` 及 `WORKER_AOT_FD` |
| `macos/launcher.c` | 删除 `aot-pack` 子命令（48、82 行） |
| `macos/instance.c` | 198-200 的选项掩码随 `process.h` 调整 |
| `runtime/build.sh` | 删除 19-49 行的 profile 生成和全部 `-DELF_RUNTIME_*` 开关（`ALPINE`、`NODE`、`PYTHON`、`CLI_TOOLS`、`INSTALL_TOOLS`、`INSTALL_ZSTD`、`MUSL_FIXTURES`、`JIT_PROBE`、`FIXED_ARM64`）；删除 `ELFRUN_UNICORN` 处理；第二个参数（rootfs 路径）不再需要 |
| `runtime/sources.txt` | 去掉已归档的文件 |
| `runtime/build_standalone_macos.sh` | 随 `build.sh` 的参数变化调整 |
| `cli/vmia.c` | 419-441 行调用 `build.sh` 的参数随之调整 |

**完成标准。**

- `grep -rn 'ELF_RUNTIME_ALPINE\|ELF_RUNTIME_FIXED_ARM64\|ELF_RUNTIME_SHARED_LIBRARIES\|ELF_RUNTIME_NODE\|ELF_RUNTIME_PYTHON\|ELF_RUNTIME_CLI_TOOLS\|ELF_RUNTIME_INSTALL\|ELF_RUNTIME_MUSL_FIXTURES\|ELF_RUNTIME_JIT_PROBE' runtime/` 无结果。
- `macos/worker.c` 里没有 `#ifdef`，没有选择执行路径的 `getenv`。
- 交叉编译检查通过。归档后 `macos/` 下不再有依赖 Unicorn 头文件的源文件。

**这一步顺带消除的问题。** `worker.c:1448` 在仍持有进程锁、且运行在 64 KiB 调度栈上的情况下调用 `fixed_native_run`，而 `fixed_native.c:1705` 会再次加锁，可能死锁（待确认）。这段代码随路径 1/3/4 的 `execve` 分支一起删除。

### 1.4 归档 Windows 的模式 (i)

**前置。** 先把回归套件切到影子引擎的可执行文件，确认通过，再删模式 (i)。

**步骤。**

1. `suite.py:1206-1212` 改为运行 `elfrun-shadow.exe` 和 `elfrun-shadow-engine-test.exe`。在 Windows 上跑一遍 `--backend windows-runtime`，与阶段 0 的基线对比。**闸门：失败名单不增加。** 增加了就停下来报告。
2. 把 `windows/build.py` 拆开：构建测试 ELF（186-221 行）和打包 rootfs（132-157、235、243、252 行）保留，移到新文件 `tests/elf-runtime/windows_fixtures.py`；`fs_operand`、`profile`、`static_profile.h` 生成、`elfrun.exe` 编译（17-129、256-275 行）随 `build.py` 原文件归档到 `archive/exec-legacy/windows/`。
3. `windows/worker.c` 删除模式 (i) 的代码，并归档删除前的完整副本：

| 删除内容 | 位置 |
| --- | --- |
| `TrapKind`、`FsOperands`、`TrapSite`、`RewriteProfile`、`static_profile.h` | 27-57 |
| `MappedElf.profile`、`WindowsThread.saved` 和 `.dispatch_sp`、`worker.initial` | 65-67、86-87、118-120 |
| `find_profile` | 160-173 |
| `map_elf` 里的陷阱改写 | 189-191、214-241、245-249、252-259 |
| `set_entry_context` | 484-496 |
| `mmap_guest` 里的库 profile 检查 | 782-803 |
| 模式 (i) 的 `unmap_exits_thread`、`integer_register`、`store_register`、`emulate_fs`、`dispatch`、`find_trap`、`handle_trap` | 1517-1711 |
| `start_guest` 的模式 (i) 分支 | 1745-1752 |

4. 所有 `#ifdef ELF_RUNTIME_X86_SHADOW` 保留"真"分支，去掉宏本身。`windows/memory.c:220`、`236` 同样处理，删除 223-226、245-247 的 `#else` 分支。
5. `windows/build_x86_64_shadow.sh` 改名为 `windows/build_x86_64.sh`，产物改名为 `elfrun.exe` 和 `elfrun-engine-test.exe`，去掉 `-DELF_RUNTIME_X86_SHADOW`。步骤 1 里对 `suite.py` 的改动随之改回原来的文件名。
6. `core/vdso.c:211` 为模式 (i) 生成 `ud2`，`windows/worker.c:291-296` 再把它改回 `syscall`。改为直接生成 `syscall`，删除回改代码。

**完成标准。** `grep -rn ELF_RUNTIME_X86_SHADOW runtime/` 无结果；交叉编译检查 C 用新脚本名通过。

### 1.5 迁移测试和文档

**测试用例的去向。**

| 用例（`suite.py` 行号） | 处理 |
| --- | --- |
| `loader.fixed-arm64`（1362）：断言里有 `UC_ERR_*` 字符串 | 改写为在影子引擎下运行同一个 ELF，去掉 Unicorn 专有断言 |
| `loader.native-rebase-arm64`（1480） | 归档 |
| `rewrite.fixed-aot-arm64`（1523） | 归档 |
| `app.claude-version-arm64`（1537）、`app.claude-install-arm64`（1340） | 保留，去掉 `--unicorn` 和 AOT 相关的环境变量与断言 |
| `rewrite.jit-alias-macos`、`rewrite.jit-cross-thread-macos`（1283） | 归档，连同 `fixtures/jit_alias_macos.c` |
| `syscall.veneer-aarch64`（1289） | 归档，连同 `fixtures/syscall_entry_aarch64.S`（待确认该文件只被这个用例使用） |
| `rewrite.elf-jit-*`（1648、1656、1675） | 按 1.1 的验证结果：能在影子引擎下通过的保留，否则归档 |
| `node.*`（1610）、`python.*`（1576）、`cli.*`（1590）、`thread.*`、`signal.*`（1763）、`rootfs.*`、ABI 用例（1692-1705）、`vfs.install`（1546） | 保留。它们原本走路径 1，现在走路径 5。去掉构建时的 profile 开关（`suite.py:220-228`） |

`suite.py` 的命令行参数 `--unicorn`（1859）删除；`clean_environment`（166-172）里清理的旧环境变量名随之删除。`tests/elf-runtime/bun_jsc.py`、`claude_startup.py` 引用了 `ELFRUN_FIXED_AOT` 等变量，同步清理。

归档的用例和文件放到 `archive/exec-legacy/tests/`。

**文档。**

| 文档 | 处理 |
| --- | --- |
| `runtime/README.md` 的 "Fixed-address AArch64 ELF on macOS"（47）、"Experimental native rebase"（83）、"Load-time AOT"（87）、"Offline packages and RocksDB"（95） | 移到 `archive/exec-legacy/README.md` |
| 同文件的 "Alpine rootfs"（212）、"musl threads"（249）、"Original Alpine Node.js on the macOS worker"（255）、"Alpine CPython"（269）、"Alpine CLI tools"（288）、"Lightweight Linux syscall entry"（300）、"Freestanding static PIE"（304） | 删掉其中关于 profile、x18 补丁、syscall 跳板的实现描述，保留"能运行什么"的部分 |
| 同文件 | **新增一节介绍影子引擎**，现在没有。内容可以取自 `PERFORMANCE_HANDOFF.md` 的"路线 B"一节 |
| 同文件的 "Windows x86-64 smoke backend"（157）及其子节 | 改为描述影子引擎模式 |
| `tests/elf-runtime/README.md` 第 32、46、65、79、97、265、287、304、334、345 行起的各节 | 涉及路径 1 到 4 的部分移到归档 |
| 根 `README.md` | 去掉指向 `TRACE_COMPILATION.md` 的链接，加上指向 `archive/exec-legacy/` 的链接 |

**完成标准。** 两个平台的回归套件失败名单与阶段 0 的基线相比，只少了已归档的用例，没有新增失败。

## 本阶段完成后的状态

- macOS：`worker.c` 只做"读 ELF、调用影子引擎"，预计只剩几百行。
- Windows x64：`worker.c` 没有执行路径相关的条件编译。
- 需要随语义改动同步修改的 syscall 入口从 macOS 三处（`worker.c:570`、`fixed_native.c` 五处、`fixed_elf.c` 两处）减为只有 `fixed_native.c`。
- 克隆线程的实现从五份（`worker.c:1108`、`fixed_native.c:804`、`fixed_elf.c` 约 395 行、`windows/worker.c:678`、`aarch64_worker.c:521`）减为三份。
