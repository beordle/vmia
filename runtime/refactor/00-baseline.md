# 阶段 0：基线、构建和测试手段

目的：在动任何语义之前，建立能反复运行的检查手段，并修掉已经存在的构建缺陷。本阶段不改运行时行为。

本阶段比通常的"准备工作"多做一件事：让 `core/` 在 Linux 上编译并能跑单元测试（0.7、0.8）。原因是后面每个阶段收回到 `core/` 的都是纯逻辑，而执行者很可能没有 macOS 和 Windows 宿主。没有这一步，整个重构期间唯一的验证手段就只有"能编译"。

## 进度

| 步骤 | 状态 |
| --- | --- |
| 0.1 记录基线 | **未完成，需要真实宿主。** 回归套件、gVisor、libc-test 都要在 macOS 和 Windows 上运行，Linux 容器里做不了。失败名单不能编造，`BASELINE.md` 等到有人在两个平台上跑过再建 |
| 0.2 交叉编译检查脚本 | 完成，`runtime/tools/check_build.sh` |
| 0.3 Windows ARM64 链接错误 | 完成，`aarch64_shadow_handle_async_signal` 按 Windows 侧已有的 `enter_guest_pc_locked` 实现 |
| 0.4 源文件清单 | 完成，`runtime/sources.txt` |
| 0.5 编译产物移出仓库 | **未做，等仓库所有者确认** |
| 0.6 文档小错 | 完成 |
| 0.7 同步原语 | 完成，范围有调整，见下文 |
| 0.8 单元测试 | 完成，`tests/core/` |
| 0.9 持续集成 | `check` 任务完成；`macos`、`windows` 任务未启用 |

## 0.1 记录基线

**做什么。** 在 macOS（Apple Silicon）和 Windows 上各跑一遍下列套件，把结果写进 `tests/elf-runtime/BASELINE.md`。

| 套件 | 入口 | 提交信息里记录的数字（提交 `2a9b31f`） |
| --- | --- | --- |
| 回归套件 | `tests/elf-runtime/suite.py --backend macos-runtime` 和 `--backend windows-runtime` | 无 |
| gVisor syscall 测试 | 当时由 `tests/elf-runtime/gvisor/build.py` 构建（现为 `suite.py --suite gvisor`，见 `tests/external/`） | 83 个套件共 883 项通过 |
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
| C. Windows x64 影子引擎完整构建 | `sh windows/build_x86_64.sh "$out" --zig "$zig"` | 通过，产出 `elfrun-shadow.exe` |
| D. Windows ARM64 完整构建 | `sh windows/build_aarch64.sh "$out" --zig "$zig"` | **链接失败**，见 0.3 |

检查 A 的 5 处错误：

| 位置 | 原因 |
| --- | --- |
| `core/futex.c:167`、`core/waiter.c:22` | `CLOCK_UPTIME_RAW` 是 macOS 专有 |
| `core/futex.c:245`、`core/waiter.c:133` | `pthread_cond_timedwait_relative_np` 是 macOS 专有 |
| `core/net/socket.c:704` | `getpeereid` 是 BSD 专有 |

前 4 处在 0.7 修复。`socket.c` 那一处原计划等阶段 6.1 把宿主 socket 调用拆出去，期间脚本把它列为唯一的"已知失败"。Linux x86-64 原地引擎（见 06-hosts.md 6.3）要链接完整的 `core/`，所以提前在 `socket.c` 里加了 `peer_ids`：Linux 用 `SO_PEERCRED`，其他系统用 `getpeereid`。检查 A 不再有已知失败，`tests/core/` 也把 `socket.c` 编进了库；6.1 把 `peer_ids` 移到 `host/posix/host_net.c` 的 `peer_credentials`。

检查 B 中无法编译的 6 个文件：

| 文件 | 缺少的头文件 | 处理 |
| --- | --- | --- |
| `macos/darwin_guest.c` | `sys/xattr.h` | 需要 macOS SDK |
| `macos/fixed_native.c`、`macos/jit_alias.c` | `mach/mach_vm.h` | 需要 macOS SDK |
| `macos/rootfs.c` | `removefile.h` | 需要 macOS SDK |
| `macos/fixed_elf.c`、`macos/fixed_aot.c` | `unicorn/unicorn.h` | 阶段 1.3 归档 |

zig 自带的 macOS 头文件不含上面三个 SDK 头文件。**实际做法：**`runtime/tools/macos-sdk-stubs/` 按 macOS SDK 的原型和常量值，只声明运行时用到的几个函数（`fgetxattr`、`fsetxattr`、`mach_vm_copy`、`mach_vm_remap`、`removefile`）。没有设置 `MACOS_SDK` 时检查 B 用 `-isystem` 引入它们，于是 `darwin_guest.c`、`fixed_native.c`、`jit_alias.c`、`rootfs.c` 也进入了编译检查；设置了 `MACOS_SDK` 时改用真正的 SDK。声明桩只用于类型检查，真正的构建始终经 `xcrun clang` 使用 SDK。运行时开始使用这些头文件里的其他声明时，检查 B 会失败，届时在声明桩里补上。只剩 `fixed_elf.c`、`fixed_aot.c`（需要 Unicorn，阶段 1 归档）不在检查范围内。

另加检查 G：用 zig 把 macOS worker 和启动器链接成 Mach-O 可执行文件。产物没有签名，不能运行，作用是发现"某个符号在任何文件里都没有定义"这类单独编译每个文件发现不了的错误（0.3 的 ARM64 链接错误就属于这一类）。

后来声明桩扩展到 `CoreFoundation`、`CFNetwork`、`Security`、`CoreGraphics`、`ImageIO`、`IOKit/IOKitLib.h`、`IOSurface`、`servers/bootstrap.h`、`sys/fsgetpath.h`，仍然只声明用到的部分（`CFSTR` 按 SDK 在编译器有该内建时的定义，用 `__builtin___CFStringMakeConstantString`）。`serial_discovery.c` 以 `__has_include(<IOKit/serial/IOSerialKeys.h>)` 选择实现，桩里故意没有这个头，所以检查里编译的是它的退路。检查 B 不编译 `display/` 里 Windows 的显示（`display-win32` 一节，要 `<windows.h>`，由检查 C 编译）。检查 G 链接时可以未定义的只有：zig 没有 SDK 可链接的系统库的符号（`CF`、`kCF`、CFSTR 的 `__CFConstantStringClassReference`、`CG`、`Sec`、`IO`、`kIO`，以及 libobjc 的 `objc_`、`sel_`，`host/darwin/gles_eagl.c` 直接调 Objective-C 运行时），和 zig 编译不了的 Objective-C 单元（`display-cocoa`、`darwin-metal` 两节，`build_macos.sh` 另行编译后一起链接）在文件作用域定义的名字；iOS worker 的链接探针用同一个名单。其余任何未定义的符号都算失败。

**脚本的注意事项。**

- `zig cc` 不接受 `-fsyntax-only` 和 `-Werror` 同时使用（会报 `argument unused during compilation: '-c'`），所以检查 B 用 `-c -o` 输出到临时目录。
- 不要在 `runtime/` 目录下留下 `a.out` 之类的产物，所有输出写到调用者给的目录。
- `core/wayland.c` 参与检查 A 和 B。

**实际增加的检查。** 除上面四项外，脚本还有：

- 检查 F：`windows/build.py` 那个静态 profile 版 worker 的链接检查。0.4 补全了它的源文件清单。生成 `static_profile.h` 需要 objdump 和测试 ELF，检查里用一个只含一条空记录的占位头文件。**已删除：** 原地执行退役时这个 worker 随 Windows x64 模式 (i) 删除（[01-engines.md](01-engines.md)"退役的进度"）。
- 检查 E：`tests/core/run.sh`，见 0.8。
- 检查 H（阶段 1.1 加入）：用占位的 profile 头文件，在打开全部构建期 profile 开关（`ELF_RUNTIME_ALPINE`、`NODE`、`PYTHON`、`CLI_TOOLS`、`INSTALL_TOOLS`、`INSTALL_ZSTD`、`MUSL_FIXTURES`）的情况下编译 `macos/worker.c`。这是 native 引擎实际使用的配置，检查 B 只覆盖默认配置。**已删除：** 构建期 profile 随 macOS 路径 1 删除（[01-engines.md](01-engines.md)"退役的进度"）。
- 检查 L（Linux x86-64 原地引擎提前完成时加入，见 06-hosts.md 6.3）：`tests/linux/run.sh` 构建 `linux/` 的 worker，用 zig 把测试程序编成 musl 静态的 `ET_EXEC` 和静态 PIE，先在宿主内核上原生运行确认预期，再经 worker 运行。只在 x86-64 Linux 上执行，其他机器上报告"skipped"。

已知失败登记在脚本开头的 `known_failures` 里，每条写明原因。某个已知失败的文件开始能编译时，检查会报错，提醒把它从名单里删掉，免得名单过时。

用法：`ZIG=/path/to/zig sh runtime/tools/check_build.sh [--full | --only A,B,...] [OUT_DIR]`。默认是开发检查（A B C D E G W X L R，约一分钟，每次改动都跑）；`--full` 再加上 wine 下运行 guest 的慢检查（S N M），合并进主分支、改 Windows worker、网络或快照时跑，CI 也跑它。

**完成标准。** 脚本退出码为 0 表示：检查 A 除已知失败的文件外无错误，检查 B 除两个待归档文件外无错误，检查 C、D、E、F、G 通过。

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
| `windows/build_x86_64.sh` | 16 个 | 正常 |
| `windows/build_aarch64.sh` | 同上 16 个 | 链接失败，见 0.3 |
| `windows/build.py:263-271` | 只有 7 个 | **已过时**：实测缺 40 多个符号，包括 `kernel_vfs_*`、`kernel_signal_*`、`kernel_pipe_create`、`mm_*`、`windows_host_mount_*`、`windows_*`（`win_hal.c`） |

**做什么。**

1. 新增 `runtime/sources.txt`，分段列出：`core`（所有平台共用）、`core-macos`（目前只有 macOS 构建的 `core/` 文件）、`host-darwin`、`host-linux`、`host-win32`、`arch-aarch64`、`arch-x86_64`、`macos-worker`、`macos-launcher`、`macos-cli`、`windows-common`、`windows-x64`、`windows-x64-shadow`、`windows-arm64`。每行一个相对 `runtime/` 的路径；`include DIR` 行给用到这一段的构建加 `-I`。
2. 三个 shell 脚本经 `runtime/tools/sources.sh` 的 `runtime_sources` 和 `runtime_cflags` 读取对应的段；`windows/build.py` 用同样规则的 Python 实现 `runtime_manifest`。请求了不存在的段时两者都报错退出，拼错段名不会静默漏掉文件。
3. `windows/build.py` 的 `elfrun.exe` 编译部分（263-275 行）是 Windows x64 native 引擎的构建。本步骤把它的源文件列表补全到能链接，方法是同样从 `sources.txt` 读取。

**为什么 `build.py` 不能直接删。** 它还负责三件套件依赖的事：构建测试用的 ELF（186-221 行）、打包 rootfs 镜像 `*-rootfs.bin`（132-157、235、243、252 行）、生成 `static_profile.h`。`suite.py` 通过 `--windows-dir` 使用这些产物，并且只运行 `elfrun.exe` 或 `elfrun-engine-test.exe`（`suite.py:1206-1212`），从不运行影子引擎的可执行文件。

**完成标准。** 仓库里只有 `sources.txt` 一处列出 `core/*.c`；补全后的 `build.py` 清单经交叉编译验证能链接（生成 `static_profile.h` 需要 objdump 和测试 ELF，交叉编译验证时可以用一个只含一条空记录的占位头文件）。

**后来。** 原地执行退役后 `build.py` 不再编译 worker，也不生成 `static_profile.h`：它构建测试 ELF、打包 rootfs，再调用 `windows/build_x86_64.sh`（原 `build_x86_64.sh`），产出 `elfrun.exe` 和 `elfrun-engine-test.exe`（[01-engines.md](01-engines.md)）。

## 0.5 编译产物移出仓库

**现状。** 根目录的 `vmia` 和 `dist/vmia` 是同一个 705,008 字节的 arm64 Mach-O 可执行文件，随提交 `2a9b31f` 加入。

**做什么。** 这一步需要仓库所有者确认后再做：从版本库删除这两个文件，在 `.gitignore` 加入 `/vmia` 和 `/dist/`，在根 `README.md` 说明如何用 `runtime/build_standalone_macos.sh` 产出。

**完成标准。** `git ls-files` 里没有二进制可执行文件。

## 0.6 文档里的小错误

- `runtime/PERFORMANCE_HANDOFF.md:60` 写的是 `build_aarch64.py`，实际文件是 `build_aarch64.sh`。
- 同一行说 ARM64 worker"已交叉编译通过"，与 0.3 的现状不符。0.3 完成后这句话才成立。

## 0.7 同步原语从 `core/` 里分离，`core/` 在 Linux 上编译

**状态：已完成。** 下面记录的是实际采用的做法。

`core/host_sync.h` 定义契约，不含任何 `#ifdef`。锁和条件变量要作为成员内嵌在内核对象里（`KernelSignalState`、futex 桶、等待队列），所以需要完整类型；加锁解锁在热路径上，所以保持内联。分工如下：

| 内容 | 放在哪里 |
| --- | --- |
| 类型 `KernelMutex`、`KernelCond`；内联的 `kernel_mutex_init/destroy/lock/unlock`、`kernel_cond_signal/broadcast` | 每个宿主的 `host_sync_host.h`，由 `-I` 选择 |
| `kernel_cond_init/destroy`、`kernel_cond_wait`、`kernel_cond_wait_ns`、`kernel_clock_monotonic_ns`、`kernel_clock_realtime_ns` | 每个宿主的 `host_sync.c` |

| 宿主 | `-I` 目录 | 实现 |
| --- | --- | --- |
| Darwin | `host/posix` | `host/darwin/host_sync.c`：`CLOCK_UPTIME_RAW`，`pthread_cond_timedwait_relative_np` |
| Linux | `host/posix` | `host/linux/host_sync.c`：`CLOCK_MONOTONIC`，条件变量用 `pthread_condattr_setclock` 绑定单调时钟后按绝对时间等待 |
| Windows | `host/win32` | `host/win32/host_sync.c`：`QueryPerformanceCounter`，`SleepConditionVariableSRW` |

`host/posix/host_sync_posix.h` 放 Darwin 和 Linux 共用的辅助函数。`-I` 目录和宿主源文件登记在 `sources.txt` 的 `host-darwin`、`host-linux`、`host-win32` 三段里（段内的 `include` 行），构建脚本经 `tools/sources.sh` 的 `runtime_cflags` 取得。

`kernel_cond_wait_ns` 的约定：返回 0 表示被唤醒（允许虚假唤醒），只有请求的时长确实过去才返回 `-LINUX_ETIMEDOUT`。Windows 的实现内部处理毫秒取整和时长上限，调用方不再各自重查时钟。

`signal.h` 的 `changed` 条件变量原来只在 POSIX 上存在，统一后两边都有（全仓库目前只有广播，没有等待者）。

**范围调整。** 原计划把 `epoll.c` 和 `signal.c` 的全部 `_WIN32` 分支也列进本步骤。实际看下来，那些分支不是同步原语：`epoll.c` 是 Windows 上用 WSAPoll 加自唤醒 socket 等待宿主 socket，`signal.c` 是 POSIX 上给 signalfd 配的通知管道，让 kqueue 能等待它。两者都属于"等待宿主对象就绪"，归阶段 6 的 `HostEvents`。

**顺带做的两件事。**

- `guest_memory_prefix`、`guest_copy_string`、`guest_copy_string_vector` 从 `core/linux.c` 移到新文件 `core/mm/guest_memory.c`，只移动不改动。原因：futex、vfs 等模块都要访问 guest 内存，留在 `linux.c` 里会让任何单元测试都把整个 syscall 分发器链接进来。
- 在 Linux 上用 gcc 编译时暴露了两处被 `(void)` 掩盖的返回值忽略（glibc 的 `warn_unused_result` 不认 `(void)`），都按语义修正而不是压制：`core/ipc/sysvipc.c` 新建共享内存段时清零失败，现在回收槽位并返回 `ENOMEM`，不再把含有旧内容的段交出去；`core/wayland.c` 写非阻塞的唤醒管道时，`EAGAIN` 表示已有未读的唤醒，显式处理并加注释。

**完成标准。** 检查 A 在 gcc 和 clang 下只剩 `socket.c` 一个已知失败；`core/waiter.*`、`core/futex.*` 没有 `_WIN32`；`core/signal.*` 剩下的 `_WIN32` 只和 signalfd 通知管道有关；`core/epoll.*` 剩下的只和 WSAPoll 有关。

## 0.8 `core/` 的单元测试

**状态：已完成。** `tests/core/` 有六组测试：`test_fd_table`（从 `tests/elf-runtime/fixtures/fd_table.c` 迁来，回归套件的 `core.fd-table` 用例改为指向新位置）、`test_pipe`、`test_epoll`（eventfd、边沿和水平触发、超时、`poll`）、`test_futex`、`test_path`（`kernel_vfs_normalize`）、`test_waiter`（直接覆盖 0.7 的宿主同步层）。它们在 gcc、clang、AddressSanitizer 加 UndefinedBehaviorSanitizer、ThreadSanitizer 下都通过。`CFLAGS` 环境变量可以给 `run.sh` 加编译选项。

`core/net/socket.c`（阶段 6.1 之前编译不过）和 `core/wayland.c`（不是内核代码）不进测试库。

**原来的现状描述。** `tests/elf-runtime/fixtures/` 里只有 `fd_table.c` 是直接编译 `core/` 的宿主侧测试；`fd_events.c` 是在 guest 里运行的 ELF，不属于单元测试。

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

`darwin_guest.c` 和 `fixed_native.c` 的编译检查已经由检查 B 和 G 借助 `tools/macos-sdk-stubs` 完成，不再依赖 `macos` 任务；`macos` 任务的价值在于真正运行。

**状态。** `.github/workflows/runtime.yml` 已加入 `check` 任务：交叉编译检查、单元测试，以及单元测试在 clang、ASan 加 UBSan、TSan 下的三次运行。`macos` 和 `windows` 任务没有启用，原因同上。

**完成标准。** `check` 任务在每次推送时运行并通过。

## 本阶段完成后的状态

- `runtime/tools/check_build.sh` 可用，五项检查中 B、C、D、E 通过，A 只剩 `socket.c` 一个已知失败文件。
- `core/` 的同步原语不再有平台分支，纯逻辑可以在 Linux 上做单元测试。
- 每次推送都有自动检查。
- `tests/elf-runtime/BASELINE.md` 记录了两个平台的失败名单。
- 源文件清单只有一份。
