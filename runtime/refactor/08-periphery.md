# 阶段 8：外围整理和目录归位

8.1 到 8.4 与主线没有依赖，阶段 0 之后任何时候都可以做。8.5 必须在阶段 7 之后做。

## 8.1 显示子系统移出 `core/`

- `core/wayland.c`（2127 行）是宿主一侧的 Wayland 合成器，包含 POSIX 头文件（`poll.h`、`sys/socket.h`、`sys/mman.h`、`pthread.h`），不属于 Linux 语义层，也不参与 worker 的构建，只被 `cli/vmia.c:27` 使用。
- 新建 `runtime/display/`，移入 `core/wayland.c`、`core/wayland.h`、`core/display_hal.h` 和 `macos/display_cocoa.m`、`macos/display_cocoa.h`。
- 更新 `build.sh` 里 `vmia` 的编译命令和 `sources.txt`。

**状态：已完成，未在 macOS 上运行。** 五个文件用 `git mv` 移到 `runtime/display/`，内容只改了 `display_cocoa.h` 包含 `display_hal.h` 的相对路径。`build.sh` 的 `vmia` 从 `sources.txt` 的 `[macos-cli]` 取文件，改 `sources.txt` 即可；`build_standalone_macos.sh` 列了路径，同步更新。`wayland.c` 原先因为在 `core/` 里由检查 A、B 顺带编译，移出后检查 B 加上 `display/*.c`，继续覆盖 aarch64-macos；检查 A 不再编译它（它不属于 `core/`）。`display_cocoa.m` 需要 Cocoa 头文件，没有 macOS SDK 时不编译。

## 8.2 拆分命令行工具

`cli/vmia.c`（1499 行）混合了四类职责。按职责拆成四个文件，`main` 和 `usage` 留在 `vmia.c`：

| 新文件 | 内容（现有函数） |
| --- | --- |
| `cli/images.c` | `resolve_image`、`cmd_images`、`extract_tar`、`register_image`、`cmd_import`、`cmd_pull`、`cmd_commit`、`pack_rootfs_c`、`cmp_pack_entry` |
| `cli/instances.c` | `start_instance_daemon`、`clone_container_rootfs`、`cmd_run`、`cmd_exec`、`cmd_ps`、`stop_one`、`cmd_stop`、`cmd_rm`、`parse_volume`、`pid_alive`、`meta_read` |
| `cli/runtime_locate.c` | `init_paths`、`ensure_macos_elfrun`、`run_x64_crossover`、`to_win_path` |
| `cli/gui.c` | `wayland_thread_fn`、`gui_runner_thread_fn`、`cmd_screenshot`、`on_winch`、`run_wait_pty` |

`ensure_macos_elfrun`（369-441 行）在找不到运行时的时候会调用 `runtime/build.sh` 现场构建。阶段 1.3 删除了 `ELFRUN_UNICORN`，确认这里没有传它。

## 8.3 文档

- `runtime/README.md` 的分层说明按 [ARCHITECTURE.md](ARCHITECTURE.md) 重写。
- "Host-backed Linux ABI"一节的子系统表（19-26 行）更新"Host to use"一列，对应 `Host` 接口族的各张表。
- `ARCHITECTURE.md` 移到 `runtime/ARCHITECTURE.md`，作为长期文档保留，并补上"如何增加一个宿主、一个 guest 架构、一个文件系统、一个设备"四节，每节列出要实现的接口和要登记的位置。本计划的其他文件移到 `archive/` 或删除。

## 8.4 归档目录里的旧探针

`experiments/macos-native-poc/` 是更早的概念验证，根 `README.md` 已标为归档。移到 `archive/macos-native-poc/`，与 `archive/exec-legacy/` 放在一起，删除 `experiments/` 目录。`suite.py` 的 `--backend macos-poc` 和 `--poc-dir`（1835、1837 行）及相关的 `check_interrupt`、`check_isolation`、`sandboxed_worker` 随之归档（待确认 `isolation.*` 用例是否还依赖它们）。

## 8.5 目录归位

前面各阶段在现有目录里按目标接口重组代码，新文件直接放在目标位置，旧文件原地不动。这一步把剩下的文件搬到 [ARCHITECTURE.md](ARCHITECTURE.md) 规定的目录。**只移动和改名，不改任何一行逻辑**，这样 `git log --follow` 和 `git blame` 仍然可用。

| 现在 | 目标 |
| --- | --- |
| `macos/` 里的宿主原语和代理文件系统 | `host/darwin/` |
| `macos/` 里的 launcher、沙箱设置、supervisor、rootfs 代理进程 | `launcher/darwin/` |
| `windows/` 里的宿主原语、镜像文件系统、目录文件系统 | `host/win32/` |
| `windows/` 里的 AppContainer 启动代码 | `launcher/win32/` |
| `core/linux.c` 拆分后剩下的分发器 | `core/syscall.c` |

`sources.txt`、三个构建脚本、CI 配置、`cli/runtime_locate.c` 里的路径同步更新。

**完成标准。** `runtime/` 顶层目录为：`abi/`、`arch/`、`cli/`、`core/`、`display/`、`engine/`、`host/`、`launcher/`、`tools/`、`worker/`。`macos/` 和 `windows/` 不再存在。交叉编译检查和单元测试通过。
