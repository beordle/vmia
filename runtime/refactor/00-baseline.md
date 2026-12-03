# 阶段 0：基线、构建和测试手段

目的：在动任何语义之前，建立能反复运行的检查手段，并修掉已经存在的构建缺陷。本阶段不改运行时行为。

本阶段比通常的"准备工作"多做一件事：让 `core/` 在 Linux 上编译并能跑单元测试（0.7、0.8）。原因是后面每个阶段收回到 `core/` 的都是纯逻辑，而执行者很可能没有 macOS 和 Windows 宿主。没有这一步，整个重构期间唯一的验证手段就只有"能编译"。

## 0.1 记录基线

**做什么。** 在 macOS（Apple Silicon）和 Windows 上各跑一遍下列套件，把结果写进 `tests/elf-runtime/BASELINE.md`。

| 套件 | 入口 | 提交信息里记录的数字（提交 `2a9b31f`） |
| --- | --- | --- |
| 回归套件 | `tests/elf-runtime/suite.py --backend macos-runtime` 和 `--backend windows-runtime` | 无 |
| gVisor syscall 测试 | `tests/elf-runtime/gvisor/build.py` 构建，`suite.py --gvisor-elf` 运行 | 83 个套件共 883 项通过 |
| musl libc-test | 仓库内没有入口，待确认运行方式 | 135/144 |
| Open POSIX Test Suite | 仓库内没有入口，待确认运行方式 | 566/580 |
| 性能 | `runtime/PERFORMANCE_HANDOFF.md` 的"重跑命令"一节 | 见该文档的表格 |

**记录格式。** 每个套件一节，写明：宿主系统版本、构建命令和环境变量、通过数和总数、失败用例名单。失败名单比通过数更重要，后续每一步对比的是名单。

**完成标准。** `BASELINE.md` 存在，且每个平台至少有回归套件和 gVisor 两项的失败名单。musl libc-test 和 Open POSIX 如果找不到运行方式，在文件里写明"未能复现"。

## 0.2 交叉编译检查脚本

**做什么。** 新增 `runtime/tools/check_build.sh`，在 Linux 上对三个目标做编译检查。它是之后每个子步骤都要跑的最低门槛。

zig 的获取方式（已在 Linux x86-64 上验证可用，版本 0.15.2）：

```sh
pip download ziglang==0.15.2 -d "$tmp/whl" --no-deps
pip install --target "$tmp/zigpkg" "$tmp"/whl/*.whl
chmod +x "$tmp/zigpkg/ziglang/zig"
```

脚本包含四项检查，下面是每项在提交 `2a9b31f` 上的实测结果：

| 检查 | 命令要点 | 当前结果 |
| --- | --- | --- |
| A. `core/` 在 Linux 上的语法检查 | `clang -std=c11 -D_GNU_SOURCE -fsyntax-only`，逐个编译 `core/*.c` | `futex.c`、`waiter.c`、`socket.c` 失败，共 5 处错误，其余通过 |
| B. macOS 目标编译到目标文件 | `zig cc -target aarch64-macos -O2 -Wall -Wextra -Werror -c`，逐个编译 `core/*.c`、`macos/*.c`、`arch/aarch64/*` 和 `macos/entry.S` | `core/` 全部通过；`macos/` 有 6 个文件因缺头文件失败，见下 |
| C. Windows x64 影子引擎完整构建 | `sh windows/build_x86_64_shadow.sh "$out" --zig "$zig"` | 通过，产出 `elfrun-shadow.exe` |
| D. Windows ARM64 完整构建 | `sh windows/build_aarch64.sh "$out" --zig "$zig"` | **链接失败**，见 0.3 |

检查 A 的 5 处错误：

| 位置 | 原因 |
| --- | --- |
| `core/futex.c:167`、`core/waiter.c:22` | `CLOCK_UPTIME_RAW` 是 macOS 专有 |
| `core/futex.c:245`、`core/waiter.c:133` | `pthread_cond_timedwait_relative_np` 是 macOS 专有 |
| `core/socket.c:704` | `getpeereid` 是 BSD 专有 |

前 4 处在 0.7 修复。`socket.c` 那一处要等阶段 6.1 把宿主 socket 调用拆出去，在那之前脚本把 `socket.c` 列为唯一的"已知失败"，其他文件出现新错误就算检查失败。

检查 B 中无法编译的 6 个文件：

| 文件 | 缺少的头文件 | 处理 |
| --- | --- | --- |
| `macos/darwin_guest.c` | `sys/xattr.h` | 需要 macOS SDK |
| `macos/fixed_native.c`、`macos/jit_alias.c` | `mach/mach_vm.h` | 需要 macOS SDK |
| `macos/rootfs.c` | `removefile.h` | 需要 macOS SDK |
| `macos/fixed_elf.c`、`macos/fixed_aot.c` | `unicorn/unicorn.h` | 阶段 1 归档后不再需要 |

zig 自带的 macOS 头文件不含上面三个 SDK 头文件。脚本支持一个可选环境变量 `MACOS_SDK`：设置后给 zig 加 `-isysroot "$MACOS_SDK"`，这四个文件也纳入检查；未设置时跳过它们并在输出里列出"未检查的文件"。`darwin_guest.c` 和 `fixed_native.c` 是改动最多的两个文件，没有 SDK 时它们得不到任何编译检查，这一点要在每次提交说明里如实写出。

**脚本的注意事项。**

- `zig cc` 不接受 `-fsyntax-only` 和 `-Werror` 同时使用（会报 `argument unused during compilation: '-c'`），所以检查 B 用 `-c -o` 输出到临时目录。
- 不要在 `runtime/` 目录下留下 `a.out` 之类的产物，所有输出写到调用者给的目录。
- `core/wayland.c` 参与检查 A 和 B。

**完成标准。** 脚本退出码为 0 表示：检查 A 除已知失败的文件外无错误，检查 B 除跳过的文件外无错误，检查 C 通过，检查 D 在 0.3 完成后通过。

## 0.3 修复 Windows ARM64 worker 的链接错误

**现象。** `build_aarch64.sh` 链接时报 `undefined symbol: aarch64_shadow_handle_async_signal`。

**原因。** 共用的 `arch/aarch64/shadow_entry.S:206-217` 定义了异步信号跳板 `aarch64_shadow_async_signal_trampoline`，它调用 `aarch64_shadow_handle_async_signal(AArch64ThreadState *, uint64_t guest_pc)`，返回值是要继续执行的影子代码地址。这个函数只在 `macos/fixed_native.c:1028` 有定义。

**做什么。** 在 `windows/aarch64_worker.c` 里补一个定义。Windows 目前没有任何信号投递，没有代码会跳到这个跳板，所以这个函数不会被执行，实现为"不投递信号，按 `guest_pc` 查找或翻译影子代码并返回"即可。参照同文件里其他从跳板回到 guest 的函数怎么取得影子地址（待确认具体函数名，搜索 `shadow_table` 的读取处）。

**不要做。** 不要用 `#ifdef` 把跳板从 `shadow_entry.S` 里排除，那会在共用的汇编里引入平台分支。

**完成标准。** 检查 D 通过。

## 0.4 源文件清单只保留一份

**现状。** 四个脚本各自维护一份源文件列表：

| 脚本 | `core/` 文件 | 状态 |
| --- | --- | --- |
| `runtime/build.sh` | 全部，另加 `elf_rebase.c`、`sysvipc.c`、`job_control.c` | 正常 |
| `windows/build_x86_64_shadow.sh` | 16 个 | 正常 |
| `windows/build_aarch64.sh` | 同上 16 个 | 链接失败，见 0.3 |
| `windows/build.py:263-271` | 只有 7 个 | **已过时**：实测缺 40 多个符号，包括 `kernel_vfs_*`、`kernel_signal_*`、`kernel_pipe_create`、`mm_*`、`windows_host_mount_*`、`windows_*`（`win_hal.c`） |

**做什么。**

1. 新增 `runtime/sources.txt`，分段列出：`core`（所有平台共用）、`core-macos-only`、`arch-aarch64`、`arch-x86_64`、`macos-worker`、`macos-launcher`、`windows-common`、`windows-x64`、`windows-arm64`。每行一个相对 `runtime/` 的路径。
2. 三个 shell 脚本改为从这个文件读取对应的段。
3. `windows/build.py` 的 `elfrun.exe` 编译部分（263-275 行）在阶段 1.4 归档。本步骤只做一件事：把它的源文件列表补全到能链接，方法是同样从 `sources.txt` 读取。这样阶段 1.4 之前回归套件在 Windows 上仍能运行。

**为什么 `build.py` 不能直接删。** 它还负责三件套件依赖的事：构建测试用的 ELF（186-221 行）、打包 rootfs 镜像 `*-rootfs.bin`（132-157、235、243、252 行）、生成 `static_profile.h`。`suite.py` 通过 `--windows-dir` 使用这些产物，并且只运行 `elfrun.exe` 或 `elfrun-engine-test.exe`（`suite.py:1206-1212`），从不运行影子引擎的可执行文件。

**完成标准。** 仓库里只有 `sources.txt` 一处列出 `core/*.c`；补全后的 `build.py` 清单经交叉编译验证能链接（生成 `static_profile.h` 需要 objdump 和测试 ELF，交叉编译验证时可以用一个只含一条空记录的占位头文件）。

## 0.5 编译产物移出仓库

**现状。** 根目录的 `vmia` 和 `dist/vmia` 是同一个 705,008 字节的 arm64 Mach-O 可执行文件，随提交 `2a9b31f` 加入。

**做什么。** 这一步需要仓库所有者确认后再做：从版本库删除这两个文件，在 `.gitignore` 加入 `/vmia` 和 `/dist/`，在根 `README.md` 说明如何用 `runtime/build_standalone_macos.sh` 产出。

**完成标准。** `git ls-files` 里没有二进制可执行文件。

## 0.6 文档里的小错误

- `runtime/PERFORMANCE_HANDOFF.md:60` 写的是 `build_aarch64.py`，实际文件是 `build_aarch64.sh`。
- 同一行说 ARM64 worker"已交叉编译通过"，与 0.3 的现状不符。0.3 完成后这句话才成立。

## 0.7 同步原语从 `core/` 里分离，`core/` 在 Linux 上编译

新增 `core/host_sync.h`，只声明，不含任何 `#ifdef`：

```c
typedef struct KernelMutex KernelMutex;   // 大小和对齐由平台头文件给出
typedef struct KernelCond KernelCond;

void kernel_mutex_init(KernelMutex *m);
void kernel_mutex_destroy(KernelMutex *m);
void kernel_mutex_lock(KernelMutex *m);
void kernel_mutex_unlock(KernelMutex *m);
void kernel_cond_init(KernelCond *c);
void kernel_cond_destroy(KernelCond *c);
void kernel_cond_signal(KernelCond *c);
void kernel_cond_broadcast(KernelCond *c);
void kernel_cond_wait(KernelCond *c, KernelMutex *m);
// 相对超时，单调时钟。返回 0 或 -LINUX_ETIMEDOUT。
int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns);
// 单调时钟，纳秒。
int64_t kernel_monotonic_ns(void);
```

这些类型要作为结构体成员内嵌（`KernelSignalState`、futex 桶、等待队列），所以需要完整类型。做法：`core/host_sync.h` 包含一个由构建时 `-I` 路径决定的 `host_sync_types.h`，每个宿主提供一份。新文件直接放在目标架构规定的位置（见 [ARCHITECTURE.md](ARCHITECTURE.md)）：

| 宿主 | 类型头文件 | 实现 |
| --- | --- | --- |
| Darwin | `host/darwin/host_sync_types.h` | `host/posix/host_sync.c` 加 `host/darwin/host_sync_clock.c` |
| Linux | `host/linux/host_sync_types.h` | `host/posix/host_sync.c` 加 `host/linux/host_sync_clock.c` |
| Windows | `host/win32/host_sync_types.h` | `host/win32/host_sync.c` |

Darwin 和 Linux 只有"带超时的等待"和"取单调时钟"两个函数不同，其余共用 `host/posix/`。

然后：

- `waiter.h:15-70` 的类型定义和内联包装删除，改为包含 `host_sync.h`。
- `signal.h:59-64` 的条件成员改为 `KernelMutex lock; KernelCond changed;`。Windows 现在没有 `changed`，统一后两边都有。
- `signal.c`、`futex.c`、`waiter.c`、`epoll.c` 里的 `_WIN32` 分支改为调用上述函数。`futex.c:150-175` 的取时钟函数和 `futex.c:225-250` 的带超时等待各自合并成一个调用。

这一步对 macOS 和 Windows 是不改行为的替换：每个函数的实现就是原来对应分支里的代码。

**完成标准。** 检查 A 里 `futex.c` 和 `waiter.c` 通过；`grep -c _WIN32 core/signal.c core/futex.c core/waiter.c core/epoll.c core/waiter.h core/signal.h core/futex.h core/epoll.h` 全为 0。

## 0.8 `core/` 的单元测试

**现状。** `tests/elf-runtime/fixtures/` 里已经有直接编译 `core/` 的测试（例如 `fd_table.c`、`fd_events.c`），但它们作为回归套件的一部分，只在 macOS 和 Windows 的构建里运行。

**做什么。**

1. 新增 `tests/core/`，以及 `tests/core/run.sh`：在 Linux 上用宿主编译器把 `core/` 里参与测试的文件和 `host/posix/`、`host/linux/` 的同步原语编成一个静态库，再逐个编译并运行 `tests/core/test_*.c`。每个测试是一个独立的可执行文件，返回 0 表示通过。不引入测试框架，用一个只有断言宏和计数器的头文件。
2. 把现有那些不依赖宿主的测试迁过来：FD 表、内存管道、`core/epoll.c`、`core/futex.c`、`kernel_vfs_normalize`。
3. `tools/check_build.sh` 增加检查 E：运行 `tests/core/run.sh`。

之后每个阶段把语义收回 `core/` 时，同一次提交里给它补单元测试。各阶段细则的"完成标准"里会列出要补的测试。这是没有 macOS 和 Windows 宿主的执行者能给出的最强证据。

**测试替身。** 需要宿主配合的语义（例如 `sys_openat` 要调用文件系统）用测试里的假实现：一个放在内存里的 `KernelFsOps`，一个记录调用的 `HostMem`。这些假实现放在 `tests/core/fake/`，阶段 2 定义了接口之后逐步加入。

**完成标准。** 检查 E 通过，至少包含上面第 2 条列出的五组测试。

## 0.9 持续集成

**做什么。** 新增 `.github/workflows/runtime.yml`，三个任务：

| 任务 | 运行环境 | 内容 |
| --- | --- | --- |
| `check` | `ubuntu-latest` | 安装 zig，运行 `tools/check_build.sh` 的全部检查 |
| `macos` | `macos-14`（Apple Silicon） | `runtime/build.sh`，再跑回归套件里不依赖大型 rootfs 的子集 |
| `windows` | `windows-latest` | 构建 x64 影子引擎，跑同一个子集 |

后两个任务需要测试用的 rootfs 和 ELF，它们的来源待确认（`tests/elf-runtime/` 里哪些可以在 CI 上现场构建）。如果一时无法在 CI 上准备好，先只启用 `check`，并在 `BASELINE.md` 里写明"macOS 和 Windows 任务未启用"。不要启用一个总是跳过全部用例的任务。

`macos` 任务顺带解决 0.2 里"没有 SDK 时 `darwin_guest.c` 和 `fixed_native.c` 得不到编译检查"的问题。

**完成标准。** `check` 任务在每次推送时运行并通过。

## 本阶段完成后的状态

- `runtime/tools/check_build.sh` 可用，五项检查中 B、C、D、E 通过，A 只剩 `socket.c` 一个已知失败文件。
- `core/` 的同步原语不再有平台分支，纯逻辑可以在 Linux 上做单元测试。
- 每次推送都有自动检查。
- `tests/elf-runtime/BASELINE.md` 记录了两个平台的失败名单。
- 源文件清单只有一份。
