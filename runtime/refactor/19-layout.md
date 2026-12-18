# 源码布局和组件归属

本文是设计，第 5 节是执行记录：第 3 节的 1-11、13-16 已经做完，17-19 做了 Linux 的一部分，12、20-22 没有做，原因和与设计不同的地方都在第 5 节。第 0-2 节的行号和行数对应提交 `004c3c7`（AOT 引擎退役之后，只剩影子引擎），路径是搬家之前的，映射见第 2.3 节和第 5.3 节。

本文取代 [08-periphery.md](08-periphery.md) 8.5 和 [ARCHITECTURE.md](ARCHITECTURE.md)"对现状的映射"里关于目录的部分：那里设想的 `launcher/<os>/` 和单个 `worker/main.c` 会留下第二条按宿主分的目录轴，本文改为只有 `host/<os>/` 一条（第 3 节）。分层（kernel、abi、engine、host、worker）不变。

## 0. 现状

`runtime/` 下按目录统计（`*.c`、`*.h`、`*.S`、`*.m`）：

| 目录 | 行数 | 内容 |
| --- | --- | --- |
| `core/` | 43,602 | Linux 语义，含 `fs/`、`net/` |
| `abi/` | 2,091 | guest ABI、CPU 模型 |
| `arch/` | 4,576 | 两个翻译器 |
| `engine/` | 2,362 | 只有 x86-64 的影子引擎；aarch64 只有一个 120 行的内联头文件 |
| `host/` | 2,408 | `posix/`（目录文件系统、宿主文件、事件、IPC、内存）、`linux/`（2 个文件）、`darwin/`（1 个）、`win32/`（2 个） |
| `linux/` | 3,969 | Linux x86-64 worker，15 个文件 |
| `windows/` | 10,151 | launcher、broker、两个 worker、Windows 宿主层，44 个文件 |
| `macos/` | 6,718 | launcher、supervisor、rootfs 代理、worker、Darwin 宿主层，32 个文件 |
| `cli/`、`display/` | 1,645、3,472 | 命令行工具、显示 |

`include` 方向（按 `#include "..."` 解析，跨目录的条数）：`core` 只引用 `abi`（5）和 `host/posix/host_sync_host.h`（经 `-I`，设计如此）；`engine/shadow` 引用 `core`（9）、`arch`、`abi`；`host/posix` 引用 `core`（27）；`linux`、`macos`、`windows` 分别引用 `core` 42、43、128 次。`runtime/` 里没有任何文件引用 `linux/`、`macos/`、`windows/`，所以它们只是"最上层"，可以整体搬走而不影响别的目录。

## 1. 目标

**一条按宿主分的轴。** 只有 `host/<os>/` 按宿主系统分目录。宿主相关的代码，不论是实现 core 接口的原语（`Host`、`KernelFsOps`、`KernelFileOps`、`KernelBrokerHost`）、引擎在这个宿主上的胶水（代码页分配、故障、kick），还是 launcher、broker、supervisor 这些宿主进程，都在这里。`worker/` 是 guest 进程的装配，一个构建目标一个文件，加上与宿主无关的共用编排。顶层的 `linux/`、`macos/`、`windows/` 不再存在。

```
runtime/
├── core/                 kernel：Linux 语义（不变）
├── abi/                  guest ABI（不变）
├── arch/                 翻译器（不变）
├── engine/shadow/        x86_64.c、x86_64_system.c、x86_64_config.c，
│                         aarch64.c（新：两份 aarch64 引擎合成一份）、aarch64.h
├── host/
│   ├── posix/            Linux 和 Darwin 共用（不变，另收两者共用的信号信息转换）
│   ├── linux/            ← linux/ 的宿主部分：memory、host_process、thread、syscall_filter、
│   │                       broker、shadow_x86_64.c（原 shadow.c）、signals、async、control
│   ├── darwin/           ← macos/ 的宿主部分：darwin_file、proxy_fs、fd_events、guest_futex、
│   │                       unix_message、tty_mode、rootfs、rootfs_ipc、local_namespace、
│   │                       instance_jobs、process、instance、launcher.c、shadow_aarch64.c、
│   │                       signals、memory、Info.plist、sandbox.plist
│   └── win32/            ← windows/ 除两个 worker 和构建脚本之外的全部（launcher.c 含 wmain）、
│                           shadow_x86_64.c、shadow_aarch64.c
├── worker/
│   ├── common.c/.h       与宿主无关的编排（第 2.2 节）
│   ├── linux_x86_64.c    ← linux/worker.c 剩下的装配和 main
│   ├── darwin_aarch64.c  ← macos/worker.c，加 darwin_guest.c、fixed_native.c 剩下的部分
│   ├── win32_x86_64.c    ← windows/worker.c 剩下的部分（windows_run_worker）
│   └── win32_aarch64.c   ← windows/aarch64_worker.c 剩下的部分
├── cli/  display/
└── tools/                构建脚本（第 2.5 节）、检查、清单解析
```

**引用方向。** 箭头表示"可以 `#include`"。

```
            worker/  ──────────────► 所有下层（cli、display 除外）
              │
   ┌──────────┼───────────────┐
   ▼          ▼               ▼
host/<os>/ ─► host/posix/   engine/shadow/ ─► arch/<isa>/
   │  │  │        │            │      │           │
   │  │  └────────┼──────────► │      │           │
   │  │           ▼            ▼      │           ▼
   │  └──────►  core/  ◄── 入口头文件 ─┘          abi/
   │            │  ▲                              ▲
   │            ▼  │        （core 与 abi 同层）   │
   └─────────► abi/ ◄─────────────────────────────┘

cli/ ─► display/          （与上面互不引用）
```

| 目录 | 可以引用 | 不可以 |
| --- | --- | --- |
| `core/` | `core/`；`abi/` 的接口头（`guest_abi.h`、`signal_layout.h`、`isa_policy.h`、`cpu_model.h`）；`host_sync_host.h`（只经 `-I`） | `engine/`、`arch/`、`host/`、`worker/` |
| `abi/` | `abi/`；`core/` 的规范类型（`guest.h`、`signal.h`、`linux_errno.h`、`types.h`） | 其他 |
| `arch/<isa>/` | 同一 `arch/<isa>/`、`arch/*.h`、`abi/` | `core/`、`engine/`、`host/` |
| `engine/` | `engine/`、`arch/`、`abi/`；`core/` 的入口头（`task.h`、`sys_signal.h`、`kernel_lock.h`、`guest.h`、`clock.h`、`host_sync.h`、`exec_hooks.h`，GDB 远程调试的宿主传输 `host_rsp.h`，GDB 服务器替调试器改写客机内存走的 FOLL_FORCE 远程读写 `remote.h`（仅 `gdb_rsp_remote.c` 引入，由带宿主的构建链接，`sources.txt [shadow-debug-host]`））和 Linux 错误码（`linux_errno.h`：引擎自己实现的系统调用，如 `arch_prctl`） | `host/`、`worker/`、`core/` 的其他头 |
| `host/posix/` | `host/posix/`、`core/`、`abi/` | `host/<os>/`、`engine/`、`worker/` |
| `host/<os>/` | 自己、`core/`、`abi/`、`arch/`、`engine/`；`linux`、`darwin` 另可引用 `host/posix/` | 别的 `host/<os>/`、`worker/` |
| `worker/` | 以上全部 | `cli/`、`display/` |
| `cli/` | `cli/`、`display/` | 其他 |
| `embed/` | 不是 C：`embed/js/` 是 `vmia.wasm` 的 JavaScript 嵌入方（34-wasm 第 8.1 节），只经模块的导入导出和 worker 交互 | |

`core/` 和 `abi/` 现在互相引用（`core/task/task.h:12` 引用 `abi/signal_layout.h`，`abi/guest_abi.h:12` 引用 `core/guest.h`），构建上它们也在同一个 `[core]` 段里。本文把它们当作同一层，只限定互相能引用哪些头，不去拆这个环。

宿主系统头文件（`<windows.h>`、`<winsock2.h>`、`<pthread.h>`、`<unistd.h>`、`<sys/*.h>`、`<mach/*.h>`）只能出现在 `host/` 和 `worker/`。现有的例外列进检查的已知清单，只减不增：~~`core/net/socket.c`~~（6.1 已拆）、`core/epoll.c`、`core/epoll.h`、~~`core/errno_map.h`~~（6.2 已移到 `host/posix/`、`host/win32/`）、`core/task/signalfd.c`、`core/ipc/sysvipc.c`、`core/fs/procfs.c`、`core/fs/sysfs.c`、`abi/cpu_model.c`（[06-hosts.md](06-hosts.md) 6.1、6.2 在处理其中大部分）。

**检查。** 新增 `runtime/tools/check_layout.sh`，由检查 A 在编译之前调用（不需要编译器，一秒以内）：

1. 读 `runtime/` 下每个 `*.c`、`*.h`、`*.S`、`*.m` 的 `#include "..."`，相对引用者的目录解析，得到被引用文件的目录，对照 `tools/layout_rules.txt`（上表的机器可读形式：每行一个"引用者目录 允许的目标…"，头文件白名单另列）。
2. 按上面的规则查宿主系统头文件。
3. `tools/layout_known.txt` 列出现有的违例（`文件:行 → 目标`）。违例不在清单里就失败；清单里的一项已经不再出现也失败（提示删掉它），和 `tests/windows/smoke_expected_failures.txt` 的做法一样。
4. `runtime/` 下每个 `*.c`、`*.S`、`*.m` 必须出现在 `sources.txt` 的某一段（第 2.5 节），`sources.txt` 列出的每个路径必须存在。
5. `runtime/` 顶层只允许目标树里的目录；仓库里不允许有 ELF、Mach-O、PE 可执行文件（第 2.6 节；`tests/` 下的测试数据按目录豁免）。

第一个提交就让它在现状上通过：规则里暂时给 `linux/`、`macos/`、`windows/` 和 `worker/` 一样的权限，目录消失的那个提交同时删掉对应的规则。

## 2. 问题逐条

### 2.1 aarch64 引擎在宿主 worker 里

**现状。** x86-64 的影子引擎在 `engine/shadow/x86_64.c`（1,503 行）加 `x86_64_system.c`，宿主经 `X86ShadowHost`（`engine/shadow/x86_64.h:96-141`：`allocate_code`、`commit_code`、`protect_page`、`fault`、`safe_point`、`kick` 等）提供原语，Linux 和 Windows 共用。aarch64 没有对应的 `.c`：`engine/shadow/aarch64.h`（120 行）只有寄存器和 `GuestContext` 互转、安全点、陷入转信号这几个内联函数。翻译缓存的管理写了两遍：

| | `windows/aarch64_worker.c`（989 行） | `macos/fixed_native.c`（1,326 行） |
| --- | --- | --- |
| 引擎部分 | 100-368 行，约 270 行 | 370-800 行加 1156-1205 行，约 480 行 |
| 同名函数 | `table_index`、`allocate_bank`、`evict_page_from_table`、`page_is_immutable`、`translate_page_locked`、`enter_guest_pc_locked`、`aarch64_shadow_resolve_direct`、`aarch64_shadow_resolve_indirect`、`aarch64_shadow_handle_trap`、`aarch64_shadow_handle_async_signal`、`aarch64_shadow_handle_syscall`，共 11 个 | 同左 |
| 宿主差异 | `VirtualAlloc`、`FlushInstructionCache` | `mmap(MAP_JIT)`、`jit_publish` |

两份已经分叉：macOS 有可写共享映射里的代码的写保护和失效（`arm_shared_locked`、`drop_shared_locked`，`fixed_native.c:443-500`，与 `engine/shadow/x86_64.c` 的同名机制互为"Mirror"），Windows ARM64 没有（`aarch64_worker.c` 里 `shared` 只出现在两处注释里）。按 x86-64 引擎的注释，没有这一套时，guest 经另一个映射改写共享映射里已翻译的代码，旧翻译不会失效。这是读代码得出的，**待确认**，修之前先写复现用例。

**目标。** `engine/shadow/aarch64.c` 一份，宿主经 `AArch64ShadowHost` 回调表提供原语，形状照 `X86ShadowHost`：分配和发布代码页（Windows 刷指令缓存，macOS 走 `jit_publish`）、改 guest 页保护、kick 线程、致命故障。宿主胶水在 `host/win32/shadow_aarch64.c` 和 `host/darwin/shadow_aarch64.c`，各约 100-150 行。

**规则。** `engine/` 不引用 `host/`，不包含宿主系统头文件；翻译缓存的代码只在 `engine/` 里出现（检查第 1、2 条保证前者；后者靠评审）。

**步骤。**

1. `aarch64.h` 加 `AArch64ShadowHost`；把 Windows 的引擎部分搬进 `engine/shadow/aarch64.c`，Windows 特有的调用换成回调；`sources.txt` 加 `[shadow-aarch64]`，Windows ARM64 构建用它。检查 D。
2. macOS 改用同一份：引擎部分从 `fixed_native.c` 删掉，macOS 独有的共享代码机制随之搬进 `engine/shadow/aarch64.c`，但只在宿主提供 `protect_page` 时启用。Windows 这时还不提供，所以 Windows 行为不变。检查 B、G。
3. Windows 提供 `protect_page`，启用共享代码机制。这是 Windows ARM64 的行为改动，单独一个提交，说明里写清楚。检查 D。

**风险。** Windows ARM64 和 macOS 的 worker 在 CI 上只编译和链接（检查 B、D、G），不运行；检查 X 只跑翻译器本身。三个提交都必须在真机上跑过 aarch64 的回归用例（macOS 用 `tests/elf-runtime/suite.py` 的 `macos-runtime` 后端；Windows ARM64 在 ARM64 机器上跑同一组用例，仓库里还没有现成的脚本）才能合并。

**规模。** 新文件约 550 行，两个 worker 共减约 750 行，两份胶水约 250 行。三个提交，各 300-600 行的改动。

### 2.2 worker 太厚

**现状。**

| 文件 | 行数 | 其中 |
| --- | --- | --- |
| `linux/worker.c` | 1,956 | 信号（`HostThread`、`HostProc`，457-695）、信号驱动 I/O（696-838）、进程表的宿主部分（839-1015）、线程和进程（1016-1652）、快照和控制通道（1653-1956） |
| `windows/worker.c` | 1,631 | 引擎胶水（140-460）、fork（660-1170）、`operation`（1187-1253）、快照和启动（1412-1631） |
| `windows/aarch64_worker.c` | 989 | 引擎（第 2.1 节）、`win_operation`（564-659）、快照和启动（849-989） |
| `macos/darwin_guest.c` | 1,401 | 信号（128-396）、guest 内存操作（695-1030，约 350 行）、`operation`（1278-1397） |
| `macos/fixed_native.c` | 1,326 | 引擎、ELF 装入、syscall 入口、宿主信号处理 |
| `macos/worker.c` | 126 | `main` |

`Host` 接口的实现散在三种地方：Windows 在独立的 `windows/signals.c:203-206`，Linux 在 `linux/worker.c:653-825`，macOS 在 `macos/darwin_guest.c:304-307`。

与宿主无关、在 worker 之间重复的部分：

| 内容 | 出现在 | 行数（合计） |
| --- | --- | --- |
| `GuestOperation` 分发（`operation`）：timerfd、时钟、socket 区间、`GUEST_TEST_HANDLE` 的路由在 Linux 和 Windows 两边逐行相同 | 四个 worker | 约 320 |
| 快照恢复：`restore_thread`、`restore_guest`/`restore_snapshot`、`thread_state`、恢复后逐个起线程并登记进程表 | 三个 worker；两个 Windows worker 互相标了 `Mirror:` | 约 350 |
| 加入实例：`open_handle`、`open_instance`（填 `Instance` 的 import/hold/fetch/release/open_handle） | Linux、Windows x64 | 约 70 |
| egress 和 DNS 规则：`kernel_egress_parse`、`kernel_egress_set_dns`、`kernel_egress_attach`、行号报错 | Linux、Windows x64 | 约 70 |
| `kick_thread`、`reject`、`win_vfs_pid` | 两个 Windows worker | 约 50 |

另外，macOS 的 `operation` 里还有 Linux 语义：`GUEST_RLIMIT` 的上下限校验和 `CAP_SYS_RESOURCE`、`GUEST_GETRUSAGE`、`wait_guest`（601-660）。原因是 macOS 的进程没有 core 的进程表，`core/linux.c:532-557` 的 `job_control`、`identity` 对这样的进程退回宿主操作。Windows 的 `operation` 自己处理 core 内核 socketpair 的 `sendto`/`recvfrom`（`windows/worker.c:1189-1203`，经 `windows_kernel_fd_rw`），这也是 `core/net/socket.c` 的事。

**判断。** 粗估的"约 3k 行"大体对，但去向不一样：离开 worker 文件的约 3.2k 行里，约 1.0k 是真正与宿主无关的编排和分发（上表），约 0.75k 是 aarch64 引擎（第 2.1 节），约 1.5k 是宿主相关但写在 worker 里的代码（Linux 的信号、信号驱动 I/O、进程表宿主部分约 560 行，macOS 的信号和内存操作约 620 行，Windows x64 的引擎胶水约 320 行），它们去 `host/<os>/`，不去 core。

**目标。**

- `host/<os>/signals.c` 实现 `HostThread`、`HostProc`（Windows 已经是这样）；`host/linux/async.c` 实现 `HostAsync`；`host/darwin/memory.c` 收 macOS 的 guest 内存操作，与 `host/linux/memory.c`、`host/win32/memory.c` 对应。Linux 和 Darwin 共用的 Linux siginfo 转换（`linux/worker.c:guest_record`、`darwin_guest.c:guest_siginfo`）进 `host/posix/`。
- `worker/common.c`：快照恢复的线程循环（宿主提供"建线程"和"起线程"两个回调）、实例接入、egress 配置。
- core 直接回答进程有 `kernel_files` 时的 timerfd、时钟（宿主经 `HostThread` 之类的表提供采样函数）、socket 区间和内核 socketpair 的收发，worker 的 `operation` 只剩内存、clone、fork、execve、`arch_prctl`、futex 等真正属于宿主的操作。这是 [ARCHITECTURE.md](ARCHITECTURE.md)"删除 `GuestHost`、`GuestOperation`"的一小步，不是全部。
- macOS 里的 Linux 语义（rlimit、itimer、rusage、wait）要等 macOS 进程用上 core 的进程表（[07-instance.md](07-instance.md)）才能删，本文不做，只把它们留在 `worker/darwin_aarch64.c` 里，不搬进 `host/darwin/`，免得宿主目录里出现 Linux 语义。

完成后的大致行数：`worker/linux_x86_64.c` 约 900，`host/win32/shadow_x86_64.c` 约 900（fork 模拟的 500 行仍在，它和 worker 的全局状态缠在一起，以后再看），`host/win32/shadow_aarch64.c` 约 400，`worker/darwin_aarch64.c` 约 1,000，`worker/common.c` 约 400。

**规则。** `worker/` 里不出现 `Host`、`KernelFsOps`、`KernelFileOps` 的实现表（`static const HostProc ... = {`）；检查第 1 条之外，`check_layout.sh` 对 `worker/` 加一条文本规则查这几个类型名。

**步骤。** 都在目录搬家（第 2.3 节）之后，每个 worker 两到三个提交：

1. 纯搬移：宿主服务从 `worker/<target>.c` 移到 `host/<os>/`，函数体不变，只去掉 `static`、补头文件。每个 worker 一个提交。
2. 共用编排进 `worker/common.c`，一次一个主题（快照恢复、实例和 egress）。有逻辑改动：四个 worker 改为调用同一函数。
3. core 回答 timerfd、时钟、socket 区间、内核 socketpair 收发；删掉 worker 里对应的分支。

**风险。** 第 2、3 步改变调用路径。Linux 和 Windows x64 有运行级检查（L、S、N、M、R），macOS 和 Windows ARM64 只有编译。快照恢复的改动影响旧格式拒绝测试（检查 R），必须在 R 通过的前提下合并。

**规模。** 纯搬移约 1.5k 行；共用编排净减约 600 行；core 一侧约 +100、worker 一侧约 -300。共 8-10 个提交。

### 2.3 两条"平台"轴

**现状。** `host/posix/` 放 POSIX 的目录文件系统（`dir_fs.c`）和宿主文件（`host_file.c`），而 Windows 的同类实现 `windows/dir_fs.c`、`windows/host_file.c` 在顶层；`host/linux/` 只有 `host_sync.c`、`host_wake.c`，Linux 的内存和进程原语在 `linux/memory.c`、`linux/host_process.c`；`host/darwin/` 只有 `host_sync.c`。看到一个文件，不能从目录判断它是"宿主原语"还是"worker"。`tests/windows/run.sh:35-38` 为了测 Windows 宿主层，在 `[host-win32]` 段之外手工列了 11 个 `windows/*.c`，正说明这些文件本该属于 `host-win32`。

**目标。** 第 1 节的目录树。逐文件归属：

| 现在 | 目标 |
| --- | --- |
| `linux/worker.c` | `worker/linux_x86_64.c` |
| `linux/engine.h`、`linux/shadow.c` | `host/linux/engine.h`、`host/linux/shadow_x86_64.c` |
| `linux/` 其余（`broker`、`host_process`、`memory`、`program`、`thread`、`syscall_filter`） | `host/linux/`，文件名不变 |
| `linux/build.sh` | `tools/build_linux.sh`（第 2.5 节） |
| `macos/worker.c`，`darwin_guest.c`、`fixed_native.c` 的编排部分 | `worker/darwin_aarch64.c` |
| `macos/` 其余（含 `launcher.c`、`instance.c`、两个 plist） | `host/darwin/`，文件名不变 |
| `windows/worker.c`、`windows/aarch64_worker.c` | `host/win32/shadow_x86_64.c`、`host/win32/shadow_aarch64.c` |
| `windows/` 其余（含 `launcher.c` 的 `wmain`、`worker.h`） | `host/win32/`，文件名不变 |
| `windows/build_x86_64.sh`、`build_aarch64.sh` | `tools/build_windows.sh --arch ARCH`（`x86_64` 或 `aarch64`） |
| `windows/build.py` | `tools/pack_rootfs.py`（`pack_rootfs`、`pack_rootfs_tar`，`wine_smoke.sh` 和 `tests/migrate/run.sh` 引用它）和 `tests/windows/fixtures.py`（构建测试 ELF） |
| `macos/fixed_native.c` 的名字 | 拆完之后不再存在；"fixed_native"是原地执行时代的名字 |

`host/win32/worker.h` 声明 `windows_run_worker`、`windows_run_fork`，由 `worker/win32_*.c` 实现：宿主声明、worker 实现，没有 `host/` 到 `worker/` 的引用。macOS 的 launcher 和 worker 是两个程序，`host/darwin/launcher.c` 有自己的 `main`，`worker/darwin_aarch64.c` 有 worker 的 `main`。

目标目录里没有重名冲突（已逐个核对：`host/linux/` 现有的 `host_sync.c`、`host_wake.c`，`host/win32/` 现有的 `host_sync.c`、`host_memory.c`、`host_sync_host.h`，与搬进来的文件名都不同）。同名文件在不同目录（`core/snapshot/snapshot.c` 和 `host/win32/snapshot.c`、`core/fd_events.c` 和 `host/darwin/fd_events.c`）不冲突，头文件都按相对路径引用。

**规则。** 第 1 节的表；`runtime/` 顶层只允许 `abi arch cli core display engine host tools worker`。

**步骤。** 每个宿主一个提交，只搬不改：`git mv`，改 `#include "../` 的相对路径（三个目录里共 250 行），改 `sources.txt`、`check_build.sh` 的 `scenarios` 表和检查 B 的通配、`tests/*/run.sh`、`tests/linux/broker.c` 的 `#include`、`tests/migrate/run.sh`、`tools/wine_smoke.sh`、`tests/snapshot-compat/run.sh`、`tests/perf/bench.py`、`cli/runtime_locate.c`、`runtime/README.md`、`.github/workflows/runtime.yml` 里的路径，删 `check_layout` 里这个旧目录的规则。先 Linux（15 个文件，检查 L、R 跑得到），再 Windows（44 个，检查 C、D、W、S），最后 macOS（32 个，检查 B、G）。

**风险。**

- 并行分支：仓库里有十几个 `claude/*` 分支，很多改 `linux/worker.c`、`windows/*`。纯搬移提交让 git 能按相似度认出改名，但改了 include 的文件相似度会下降，rebase 时冲突落在 include 行上。在分支少的时候做，提交说明写明"只搬不改"。
- `git blame`：加 `.git-blame-ignore-revs`，列出这几个搬移提交。
- 历史文档：`runtime/refactor/` 里 23 个文档引用旧路径。不改历史文档，在本文附上映射表（上表），`ARCHITECTURE.md` 的"对现状的映射"一节改为指向本文。

**规模。** 三个提交，各约 100-300 行改动（不含 `git mv` 本身）。

### 2.4 core 的命名、三个 broker、重复的辅助函数

**`core/linux.c`（1,705 行）。** 名字说不出它是什么。实际内容：跟踪输出和 syscall 名字表（35-377）、初始栈 `guest_initial_stack`（378-465）、`linux_clock_operation`（466-495）、`operate` 等分发辅助和二三十个小 syscall（496-1220：uname、sysinfo、prctl、prlimit、select、poll……）、两个按架构的大 `switch`（`dispatch_aarch64` 1221-1434、`dispatch_x86_64` 1435-1680）、入口（1681-1705）。`core/syscall_table.c` 已经有按名字的锁类别表，两个 `switch` 还在（[02-context.md](02-context.md) 2.9 打算把它们并进描述表，那是逻辑改动，本文不做）。

目标：只搬不改，拆成 `core/trace.c`（跟踪和名字表）、`core/task/program.c`（收 `guest_initial_stack`，它就是装程序的一部分）、`core/sys_misc.c`（小 syscall）、`core/syscall.c`（剩下的分发器和两个 `switch`，即 8.5 计划的名字）。`linux_clock_operation` 随第 2.2 节的步骤 3 进 `core/task/clock.c`。两个提交（先拆出三个文件，再把剩下的改名），各约 1,700 行移动、几十行新增。

**`core/fs.c` 和 `core/vfs.c`。** `core/fs.c`（952 行）是挂载表、按节点的路径解析、cwd、`KernelFiles` 的 fork 和释放，头文件 `core/fs.h` 定义 `KernelFsOps`，有 27 个文件引用。`core/vfs.c`（77 行）只是"一个进程的内核自带挂载"（procfs、devfs、sysfs、`/tmp` 和 `/dev/shm` 的 tmpfs、`/etc` 默认文件、identity 文件）的初始化和挂载，类型是 `KernelVfs`。两个名字都像"文件系统层"，读者分不出哪个是哪个。

目标：`core/fs.{c,h}` 不动（它就是文件系统层的入口）。`core/vfs.{c,h}` 移到 `core/fs/builtin.{c,h}`，与 `core/fs/` 下的各个文件系统放在一起；引用它的 14 个文件改 include。类型和函数改名（`KernelVfs` → `KernelBuiltinMounts`，`kernel_vfs_*` → `kernel_builtin_*`）可选，单独一个机械提交，约 60 处。

**三个 `broker.c`。**

| 文件 | 行数 | 负责 |
| --- | --- | --- |
| `core/broker.c`、`core/broker.h` | 119、116 | 线上格式（`KernelBrokerRequest`、`KernelBrokerReply`）、每个请求的检查（消息、请求者和目标的成员资格）、HOLD 表；宿主经 `KernelBrokerHost`（`member`、`import`、`take`、`give`、`drop`）提供原语 |
| `linux/broker.c` | 443 | Linux 的 broker 进程：child subreaper、`SOCK_SEQPACKET` 加 `SCM_CREDENTIALS`、`pidfd_getfd`、watch 管道；成员一侧的 `linux_broker_import/hold/fetch/release` |
| `windows/broker.c` | 479 | Windows 的 broker（就是 launcher）：kill-on-close 的 job object、带 DACL 的命名管道、`DuplicateHandle`、完成端口报告进程退出；成员一侧的同名四个函数 |

划分本身是对的：协议和检查一份，传输和原语每宿主一份。问题只在两个宿主实现放在顶层目录。目标：`host/linux/broker.c`、`host/win32/broker.c`，名字不变，`core/broker.c` 不变。规则：只有 `host/<os>/broker.c` 实现 `KernelBrokerHost`。

**重复的辅助函数。** 按"同名 `static` 函数出现在两个以上目录"扫描，去掉同一接口的不同实现（`fs_*`、`file_*` 这类是 `KernelFsOps`、`KernelFileOps` 的实现，应当同名），剩下的：

| 函数 | 位置 | 处理 |
| --- | --- | --- |
| `operation`、`restore_thread`、`thread_state`、`open_instance`、`configure_egress` | worker 之间 | 第 2.2 节 |
| `kick_thread`、`reject`、`win_vfs_pid`、`exec_guest`、`clone_thread` | 两个 Windows worker | `kick_thread` 进 `host/win32/threads.c`；其余随第 2.2 节 |
| `guest_record` / `guest_siginfo` | `linux/worker.c`、`macos/darwin_guest.c` | `host/posix/` |
| `time_ns` | `linux/broker.c`、`linux/worker.c`、`windows/broker.c` | 三行的函数，不值得共用，保留 |
| `host_registers`、`set_host_registers`、`shadow_kick` | `linux/shadow.c`、`windows/worker.c` | 宿主相关（`ucontext` 对 `CONTEXT`），保留，随第 2.3 节进各自的 `shadow_x86_64.c` |

### 2.5 构建清单

**现状。** 已经有一处清单：`runtime/sources.txt`（按段列出编译单元）加 `tools/sources.sh`（`runtime_sources`、`runtime_cflags`，段名写错时失败）。`runtime/build.sh`、`linux/build.sh`、`windows/build_x86_64.sh`、`windows/build_aarch64.sh` 和 `tests/{core,arch,linux,windows}/run.sh` 都读它。`windows/build.py` 已经不编译 worker，只构建测试 ELF、打包 rootfs，再调用 `build_x86_64.sh`。漏出清单的地方：

| 位置 | 内容 |
| --- | --- |
| `runtime/build_standalone_macos.sh:32-35` | 手写 7 个文件，与 `[macos-cli]` 重复 |
| `cli/runtime_locate.c:142-149` | 判断运行时是否过期的 6 个源文件，手写 |
| `tests/windows/run.sh:35-38` | 段之外手写 11 个 `windows/*.c` |
| `tests/linux/run.sh:82,93` | 段之外手写 `linux/broker.c`、`host_process.c`、`syscall_filter.c` |
| `tests/arch/run.sh:37,95` | 手写 `abi/cpu_model.c`、`signal_layout.c`、`isa_policy.c`、`core/util/sha256.c`（最后一个只有测试用） |
| 段的组合 | 同一个目标的段列表写了两遍：`build.sh:20-22` 和 `check_build.sh` 检查 G（`check_build.sh:262`）；Windows 两个脚本各写一遍 |
| 检查 A、B 和 `tests/core/run.sh` | 按目录通配（`core/*.c` 等），这是有意的："整个目录都要能编译"，不算漏 |

**目标。** 不引入新的构建系统（make、CMake 都不需要：没有增量需求，对象缓存 `tools/objects.sh` 已经解决重复编译）。`sources.txt` 增加"目标"：

```
target linux-x86_64-worker:  core host-linux abi-x86_64 arch-x86_64 shadow-x86_64 worker-linux-x86_64
target win32-x86_64-worker:  core host-win32 abi-x86_64 arch-x86_64 shadow-x86_64 worker-win32-x86_64
target win32-aarch64-worker: core host-win32 abi-aarch64 arch-aarch64 shadow-aarch64 worker-win32-aarch64
target darwin-worker:        core core-macos host-darwin abi-aarch64 arch-aarch64 shadow-aarch64 worker-darwin-aarch64
target darwin-launcher:      core host-darwin darwin-launcher
target darwin-cli:           host-darwin macos-cli
target win32-host-tests:     core host-win32 abi-x86_64
```

`tools/sources.sh` 加 `runtime_target_sources NAME` 和 `runtime_target_cflags NAME`。编译器、目标三元组、链接库仍留在各构建脚本里：清单管"编哪些文件"，脚本管"怎么编"。第 2.3 节之后 `[host-win32]` 自然包含 `host/win32/*.c`，`tests/windows/run.sh` 的手写清单消失；`tests/linux/run.sh` 的 broker 测试用 `core host-linux abi-x86_64` 就够了。`build_standalone_macos.sh` 用 `darwin-cli` 目标。`cli/runtime_locate.c` 读 `sources.txt`，取 `darwin-worker` 和 `darwin-launcher` 的所有路径判断是否过期（约 40 行 C；读不到清单时当作过期，重新构建）。

构建脚本跟着目录走：`linux/build.sh` → `tools/build_linux.sh`，两个 Windows 脚本合成 `tools/build_windows.sh --arch`，`runtime/build.sh` 留在原处（`cli/runtime_locate.c` 和 README 用它）。

**规则。** 检查第 4 条：每个编译单元都在某一段里，每个列出的路径都存在；加上 `grep` 规则：`tools/`、`tests/` 的脚本里不出现 `runtime/.../*.c` 形式的手写路径（`tests/arch/run.sh` 的 `core/util/sha256.c` 改为一个 `[test-support]` 段）。

**步骤。** 三个提交：加目标语法和函数（约 60 行）；所有调用者改用目标，删手写清单（约 100 行）；`runtime_locate.c` 读清单（约 50 行）。都在第 2.3 节之前做，这样搬目录时只改 `sources.txt` 一处。

**风险。** `build.sh` 和 `build_standalone_macos.sh` 只能在 macOS 上运行，CI 不跑它们；检查 G 用同一个目标链接，可以覆盖文件列表本身，覆盖不到 `xcrun` 的参数。

### 2.6 提交进仓库的二进制

| 路径 | 内容 | 来源 |
| --- | --- | --- |
| `vmia` | arm64 Mach-O 可执行文件，705,008 字节 | `2a9b31f` |
| `dist/vmia` | 与 `vmia` 逐字节相同 | `2a9b31f` |
| `runtime/a.out` | 空文件，可执行位 | `8f262d3`（加检查 H 的提交，看来是编译时的副产物；`check_build.sh` 里现在已经没有检查 H） |

`tests/snapshot-compat/` 只保留合成旧格式头的测试脚本，快照文件不入库。

[00-baseline.md](00-baseline.md) 0.5 已经提出删除前两个，等仓库所有者确认。建议：三个都从版本库删除；`.gitignore` 加 `/vmia`、`/dist/`、`a.out`；根 `README.md` 说明用 `runtime/build_standalone_macos.sh` 产出 `dist/vmia`；`check_layout.sh` 第 5 条防止再次提交可执行文件。不重写历史（两个文件内容相同，历史里只多一个约 690 KB 的对象，代价小于改写所有分支）。**已做**（用户确认，第 5 节）。

### 2.7 其他发现

- **`outputs/`。** 顶层的 `outputs/cross-platform-linux-android-runtime.md`（27,933 字节）和指向 `../tests/elf-runtime` 的符号链接 `outputs/elf-runtime-tests`，看起来是某次会话的输出。**已做**：文档里仍有用的部分（Android 宿主、Android 用户态的验收顺序、图形的分层）并进了 [06-hosts.md](06-hosts.md) 第 6.5 节和 [ARCHITECTURE.md](ARCHITECTURE.md)，文档和链接删除，`.gitignore` 加 `/outputs/`。
- **`linux/engine.h` 的 `LinuxEngine`。** AOT 退役后只剩一个实现 `linux_shadow_engine`（`linux/shadow.c:506`），函数表成了多余的间接层。搬到 `host/linux/` 之后可以去掉，属于逻辑改动，单独做，不急。
- **两份 ELFROOT3 打包器。** `windows/build.py` 的 `pack_rootfs`（Python）和 `cli/images.c` 的 `pack_rootfs_c`（C）各写一份 `core/fs/imagefs.h` 的格式。本文只把 Python 版移到 `tools/pack_rootfs.py`；以后加一个用例让两者对同一目录产出相同的字节。
- **过期注释。** `tests/core/run.sh:28-29` 说 `wayland.c` 要排除、"moves out in stage 8.1"，8.1 早已完成，`excluded` 变量已无作用。
- **`check_build.sh` 的 `scenarios` 表**按旧目录写（`runtime/linux/*` 等）。没有匹配的路径会退回开发级别，所以搬家后不会漏检，只会多检；仍然在搬家提交里同步改。

## 3. 执行顺序

每一行一个提交，按顺序做。每个提交之后 `check_build.sh --all-quick` 通过；标"真机"的还要在对应机器上跑过回归用例。

| # | 提交 | 性质 | 改动 | 检查 |
| --- | --- | --- | --- | --- |
| 1 | 删除 `vmia`、`dist/vmia`、`runtime/a.out`，改 `.gitignore`、`README.md`（等用户确认） | 删文件 | 约 10 行 | — |
| 2 | `tools/check_layout.sh`、`layout_rules.txt`、`layout_known.txt`，接进检查 A | 新检查 | 约 200 行 | A |
| 3 | `sources.txt` 的目标语法，`runtime_target_*` | 构建 | 约 60 行 | 全部 |
| 4 | 所有构建和测试脚本改用目标，删手写清单 | 构建 | 约 100 行 | 全部 |
| 5 | `cli/runtime_locate.c` 读清单 | 构建 | 约 50 行 | （cli 不在检查里，按 8.2 的方式用 zig 编译确认） |
| 6 | `core/linux.c` 拆出 `trace.c`、`sys_misc.c`，`guest_initial_stack` 进 `program.c` | 只搬 | 约 1,000 行移动 | A、E、L |
| 7 | `core/linux.c` 改名 `core/syscall.c` | 只搬 | 约 10 行 | 全部 |
| 8 | `core/vfs.*` → `core/fs/builtin.*` | 只搬 | 约 30 行 | 全部 |
| 9 | （可选）`KernelVfs` 等改名 | 机械 | 约 60 行 | 全部 |
| 10 | `engine/shadow/aarch64.c`，Windows ARM64 改用 | 搬加接口 | 约 500 行 | D，真机 |
| 11 | macOS 改用 `engine/shadow/aarch64.c` | 搬加接口 | 约 600 行 | B、G，真机 |
| 12 | Windows ARM64 启用共享代码失效 | 行为 | 约 60 行 | D，真机 |
| 13 | `linux/` → `host/linux/`、`worker/linux_x86_64.c`，`tools/build_linux.sh` | 只搬 | 约 150 行 | A、E、L、R |
| 14 | `windows/` → `host/win32/`、`worker/win32_*.c`，`tools/build_windows.sh`、`tools/pack_rootfs.py`、`tests/windows/fixtures.py` | 只搬 | 约 300 行 | C、D、W、S、N、M、R |
| 15 | `macos/` → `host/darwin/`、`worker/darwin_aarch64.c` | 只搬 | 约 200 行 | B、G |
| 16 | 加 `.git-blame-ignore-revs`（列 6-8、13-15） | 元数据 | 约 10 行 | — |
| 17-19 | 宿主服务从三个 worker 移到 `host/<os>/`，每个 worker 一个提交 | 只搬 | 各 400-600 行移动 | 对应宿主的检查 |
| 20 | `worker/common.c`：快照恢复的线程循环 | 逻辑 | 约 -250 行 | L、S、M、R，真机 |
| 21 | `worker/common.c`：实例接入和 egress | 逻辑 | 约 -100 行 | L、N、S |
| 22 | core 回答 timerfd、时钟、socket 区间、内核 socketpair 收发 | 逻辑 | core 约 +100，worker 约 -300 | 全部，真机 |
| 23 | `ARCHITECTURE.md`"对现状的映射"、08-periphery 8.5 改为指向本文；`runtime/README.md` 的目录说明 | 文档 | 约 80 行 | — |

为什么是这个顺序：

- **检查先行（2）。** 之后的每一次搬移都由它验证方向，搬家提交里删旧规则，等于在同一提交里证明"旧目录已经空了"。
- **清单先于搬家（3-5）。** 搬目录时只需改 `sources.txt` 一处，而不是七八个脚本。
- **core 的改名独立（6-9）。** 不依赖别的步骤，改动集中在 `core/`，越早做，和别的分支冲突越少。
- **aarch64 引擎先于搬家（10-12）。** 引擎直接落在最终位置，13-15 的搬家提交随之变小；而且这一步需要真机验证，早做早暴露问题。
- **搬家先于瘦身（13-15，17-22）。** 搬家只搬不改；瘦身时宿主服务直接移进 `host/<os>/`，不用搬两次。
- **逻辑改动最后（20-22）。** 它们改变调用路径，放在布局稳定之后，出问题时容易二分。

总量：约 23 个提交；只搬不改的占 13 个。新增代码约 1,000 行（检查、引擎接口、胶水、共用编排），删除约 1,300 行（重复的引擎和编排）。

## 4. 不在本文范围

- 删除 `GuestHost`、`GuestOperation`，把两个 `switch` 并进描述表（ARCHITECTURE.md、02-context.md 2.9）。本文只做其中 core 回答 timerfd、时钟、socket 的一小步；其余已在之后完成（`HostMem`、`HostTask`，23-roadmap.md）。
- macOS 进程改用 core 的进程表（07-instance.md），之后 `worker/darwin_aarch64.c` 里的 rlimit、itimer、rusage、wait 才能删。
- 两个 Windows worker 合成一个、按 ELF 头选 guest 架构（ARCHITECTURE.md"一个 `worker/main.c`"）。布局上 `host/win32/shadow_x86_64.c` 和 `host/win32/shadow_aarch64.c` 并列，合并时不需要再搬目录。
- `core/` 和 `abi/` 的互相引用；`core/` 里剩下的 `_WIN32`、`__APPLE__`（06-hosts.md 6.1、6.2）。检查只防止它们变多。
- `tests/` 下 `linux/`、`windows/` 这类按宿主分的测试目录：它们测的就是各宿主，保持不变。

## 5. 执行记录

基于 `fc2b6fe`。每个提交之后按 `check_build.sh` 的默认级别检查（由改动的路径选字母），涉及构建清单和搬家的提交跑过 `--full`（A B G C D E W X L S N M R）。

### 5.1 提交

| 第 3 节 | 提交 | 说明 |
| --- | --- | --- |
| 1 | Remove the committed binaries vmia, dist/vmia and runtime/a.out | 已做（用户确认） |
| — | Remove the top-level outputs/ directory | 第 2.7 节，已做（用户确认） |
| 2 | tools: check the source layout in check A | 已做 |
| 3 | sources.txt: targets, and runtime_target_sources/runtime_target_cflags | 已做 |
| 4 | Build every program and test from a target of sources.txt | 已做 |
| 5 | cli: tell an out-of-date macOS runtime by the targets of sources.txt | 已做（zig 交叉编译 aarch64-macos 确认，另在 Linux 上测过清单解析） |
| 6 | core: split trace.c, sys_misc.c and guest_initial_stack out of linux.c | 已做 |
| 7 | core: rename linux.c to syscall.c | 已做 |
| 8 | core: move vfs.{c,h} to fs/builtin.{c,h} | 已做 |
| 9 | core: name the built-in mounts KernelBuiltinMounts, kernel_builtin_* | 已做（可选项） |
| 10 | engine: the AArch64 shadow engine in engine/shadow/aarch64.c; Windows ARM64 uses it | 已做，**待真机** |
| 11 | macos: run on the AArch64 shadow engine in engine/shadow/aarch64.c | 已做，**待真机** |
| 12 | Windows ARM64 启用共享代码失效 | **没做**：行为改动，等 Windows ARM64 真机 |
| 13 | layout: linux/ moves to host/linux/ and worker/linux_x86_64.c | 已做 |
| 14 | layout: windows/ moves to host/win32/ and worker/win32_*.c | 已做 |
| 15 | layout: macos/ moves to host/darwin/ and worker/darwin_aarch64.c | 已做 |
| 16 | Add .git-blame-ignore-revs | 已做；列 6-9、13-15 |
| 17 | host/linux: the worker's signals and signal-driven I/O move to signals.c | 已迁出信号和宿主进程表服务，见 5.4 |
| 18、19 | Windows、macOS 的宿主服务 | **没做**：见 5.4 |
| — | check_layout: no table of the host's interfaces in worker/ | 第 2.2 节的文本规则 |
| 20-22 | `worker/common.c`、core 回答 timerfd 等 | **没做**：见 5.4 |
| 23 | 本节、ARCHITECTURE.md、08-periphery.md、README | 已做 |

10、11 只在 CI 上编译链接（B、D、G），aarch64 翻译器的用例（X，qemu-aarch64）通过；按第 2.1 节，合并前要在 Apple Silicon 和 Windows ARM64 上各跑一遍 aarch64 回归用例。

### 5.2 与设计不同的地方

- **已知违例清单不带行号**（第 1 节检查第 3 条）。`tools/layout_known.txt` 每行 `文件 目标`：带行号的话，那个文件的任何改动都要改清单。
- **宿主系统头文件的规则写成白名单。** `layout_rules.txt` 的 `standard-only core abi arch engine` 加 `standard` 列出的 C 标准头和编译器头（`cpuid.h`、`immintrin.h`）：这四个目录只许用它们。`cli/`、`display/` 是宿主程序，不在限制之内。`refactor/` 是文档目录，也在 `top` 里。
- **检查第 4 条的"手写路径"规则**查 `runtime/` 和 `tests/` 下的 `*.sh`、`*.py`；读源文件当数据的行（`tools/syscall_gaps.sh` 读 `core/syscall_table.c`）用 `# data` 注释豁免。
- **新增第 6 条**：`worker/` 里不许出现 `Host`、`HostThread`、`HostProc`、`HostAsync`、`KernelFsOps`、`KernelFileOps`、`KernelBrokerHost` 的表（第 2.2 节的规则），现在没有违例。
- **段的划分。** 新增 `[abi]`（`abi/*.c`，原在 `[core]`）和 `[test-support]`（`core/util/sha256.c`，`tests/arch` 用）。宿主服务没有并进 `[host-linux]`、`[host-win32]`，而是单独的 `[host-linux-services]`、`[host-win32-services]`：`tests/core` 用 `-I core` 编译 `[host-*]`，`core/task/signal.h` 会遮住 `<signal.h>`，服务文件在那里编不过。目标里多了 `linux-host-tests`、`arch-x86_64-tests`、`arch-aarch64-tests`；`darwin-cli` 只有 `macos-cli`。
- **`core/sys_misc.c` 不含 poll、select、epoll**：它们用 `syscall.c` 里静态的 `operate()`，留在分发器旁边。
- **aarch64 引擎的回调表。** 共享代码的机制以 `AArch64ShadowHost.protect_shared` 是否提供来开关（设计里叫 `protect_page`）。两个宿主的行为差别用两个字段表达：`restore_on_invalidate`（Windows 失效时把受监视的页改回可写，macOS 由改内存的那次调用自己设保护）和两个写故障入口（macOS 的 `aarch64_shadow_write_fault`，Windows VEH 的 `aarch64_shadow_unwatch`）。引擎在第 10 步就是两份的并集，第 11 步只是 macOS 改用。Windows 改用了按页的桶查找已翻译的页，结果与原来逐个扫描相同。`engine/` 可以引用 `core/util/sha256.h`（引擎按内容识别不可变的页）。
- **构建脚本。** `windows/build.py` 拆成 `tools/pack_rootfs.py`（打包器）和 `tests/windows/fixtures.py`（构建测试 ELF、打包 rootfs、再调用 `tools/build_windows.sh`），命令行参数不变。`tools/build_windows.sh` 的 `--arch` 默认 `x86_64`，输出文件名不变（`elfrun.exe`、`elfrun-engine-test.exe`、`elfrun-arm64.exe`）。
- **macOS 的搬家先整体进 `host/darwin/`。** `darwin_guest.c`、`fixed_native.c` 被 `host/darwin/` 里的文件引用（`fd_events.c`、`unix_message.c` 引用 `darwin_guest.h`），放进 `worker/` 会出现 host 到 worker 的引用，所以第 15 步把它们和其余文件一起放进 `host/darwin/`，`worker/darwin_aarch64.c` 只有原来的 `macos/worker.c`。按第 2.3 节拆开它们属于第 19 步。
- **`.git-blame-ignore-revs` 也列了第 9 步**（机械改名）。

### 5.3 现在的位置

| 原来 | 现在 |
| --- | --- |
| `linux/worker.c` | `worker/linux_x86_64.c` |
| `linux/shadow.c` | `host/linux/shadow_x86_64.c` |
| `linux/` 其余 | `host/linux/`，文件名不变；`linux/worker.c` 的信号和信号驱动 I/O 在 `host/linux/signals.c` |
| `linux/build.sh` | `tools/build_linux.sh` |
| `windows/worker.c`、`windows/aarch64_worker.c` | `host/win32/shadow_x86_64.c`、`host/win32/shadow_aarch64.c` |
| `windows/` 其余 | `host/win32/`，文件名不变 |
| `windows/build_x86_64.sh`、`build_aarch64.sh` | `tools/build_windows.sh [--arch x86_64\|aarch64]` |
| `windows/build.py` | `tools/pack_rootfs.py`、`tests/windows/fixtures.py` |
| `macos/worker.c` | `worker/darwin_aarch64.c` |
| `macos/` 其余（含 `darwin_guest.c`、`fixed_native.c`、两个 plist） | `host/darwin/`，文件名不变 |
| `macos/fixed_native.c`、`windows/aarch64_worker.c` 的引擎部分 | `engine/shadow/aarch64.c` |
| `core/linux.c` | `core/trace.c`、`core/sys_misc.c`、`core/task/program.c`（`guest_initial_stack`）、`core/syscall.c` |
| `core/vfs.{c,h}`（`KernelVfs`、`kernel_vfs_*`） | `core/fs/builtin.{c,h}`（`KernelBuiltinMounts`、`kernel_builtin_*`） |

### 5.4 没做的和原因

- **第 12 步（Windows ARM64 的共享代码失效）。** 按要求不做：它改变 Windows ARM64 的行为，而仓库里没有能跑 Windows ARM64 的机器。做法不变：Windows 的宿主表提供 `protect_shared`（`VirtualProtect`），引擎就会启用；做之前先在真机上写复现用例。
- **第 17–19 步已迁出 Linux 的信号和进程表宿主服务。** 设计说"函数体不变，只去掉 `static`"，这不成立：这些服务读写 worker 的全局状态（Linux 的 `worker.process`、`worker.engine`、`worker.files`、进程表、宿主终端；Windows 的引擎胶水读 worker 的线程和 fork 状态；macOS 的信号和内存操作在 `darwin_guest.c` 里和编排交织）。搬出去要给每个宿主设计一个"worker 交给宿主服务的东西"的接口。Linux 的信号和信号驱动 I/O 按这个做法搬进了 `host/linux/signals.c`（`LinuxSignalsHost`：进程、描述符表、进程表、宿主终端、引擎、线程和任务的互换），L、S、N、M、R 都通过，可以作为另外两个宿主的样板。Linux 的进程表宿主服务在 `host/linux/process_table.c`，通过 `LinuxProcessHost` 使用实例和可被 guest 信号中断的宿主调用。待迁出的还有 Windows x64 的引擎胶水（约 320 行）进 `host/win32/shadow_x86_64.c`；Windows ARM64 和 macOS 的引擎胶水进 `host/<os>/shadow_aarch64.c`；macOS 的信号和内存操作进 `host/darwin/signals.c`、`memory.c`，`fixed_native.c` 的其余部分并进 `worker/darwin_aarch64.c`；`kick_thread` 进 `host/win32/threads.c`。后两个宿主只能编译，不能运行，接口改动在这里验证不了。
- **第 20-22 步。** 第 3 节的表要求 20、22 在真机上验证（它们改 macOS 和 Windows ARM64 的快照恢复和 `operation`），这里没有真机，按本文的规则不能合并，所以没做。21（实例接入和 egress）只涉及 Linux 和 Windows x64，可以在这里验证，但两边的流程不同（Windows 要把 egress 设置存进 fork 快照，attach 的时机和报错方式也不同），真正相同的只有十几行，单独抽一个 `worker/common.c` 得不偿失；等 18、19 把 worker 里的宿主部分搬走以后再看。

### 5.5 发现的问题

- **Windows ARM64 的写监视有一个竞争。** 两个线程同时写同一个受监视的页时，第二个线程的异常到 VEH 时监视已经被第一个解除，`aarch64_shadow_unwatch` 返回 0，VEH 把它当作 guest 的故障，进程结束；macOS 的 `aarch64_shadow_write_fault` 在这种情况下返回 1，让写重试。合并引擎时保持了两边各自的行为（第 10、11 步只搬不改），修正（Windows 也走 `aarch64_shadow_write_fault`）要在真机上验证，和第 12 步一起做。（已改：写监视合并进 `engine/shadow/watch.c` 时 `aarch64_shadow_unwatch` 删去，Windows VEH 也调 `aarch64_shadow_write_fault`；仍待 Windows ARM64 真机验证。）
- **检查 N 偶发失败。** wine 下 `net-refused` 的 `refused-einprogress` 用例在一次运行里失败（`Connection refused`），重跑两次都通过，和本文的改动无关（那次提交只改了名字）。
- **外部测试套件分支的 `tests/external/README.md`** 提到旧路径 `runtime/linux/`、`windows/build_x86_64_shadow.sh`，只是说明文字；那个分支合并时改成 `worker/linux_x86_64.c`、`tools/build_windows.sh`。

### Darwin guest 与构建检查

Darwin guest 的签名验证依赖 Mbed TLS 与 SHA-256，Mach 设备和文件系统使用显式的
GPU、音频与沙箱接口。Metal 宿主单元和五个 guest 插件分别列入 sources.txt，
由构建脚本选择对应 SDK 和链接选项。检查手写单元路径时区分 runtime/ 与 elf-runtime/。
可执行文件检查用 Python 3 一次读取 NUL 分隔的文件清单，逐文件检查前四个字节。
Moon 每次运行布局检查，以覆盖新增和未跟踪文件。
