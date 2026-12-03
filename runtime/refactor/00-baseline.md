# 阶段 0：基线和构建

目的：在动任何语义之前，建立能反复运行的检查手段，并修掉已经存在的构建缺陷。本阶段不改运行时行为。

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

这 5 处在阶段 5 修复。在那之前，脚本把这三个文件列为"已知失败"，其他文件出现新错误才算检查失败。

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

**完成标准。** 脚本退出码为 0 表示：检查 A 除三个已知文件外无错误，检查 B 除跳过的文件外无错误，检查 C 通过，检查 D 在 0.3 完成后通过。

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

## 本阶段完成后的状态

- `runtime/tools/check_build.sh` 可用，四项检查中 B、C、D 通过，A 有三个已知失败文件。
- `tests/elf-runtime/BASELINE.md` 记录了两个平台的失败名单。
- 源文件清单只有一份。
