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

**状态：已完成，未在 macOS 上运行。** 只搬代码，函数体逐行不变；跨文件调用的函数和 `g_*` 目录变量去掉 `static`，声明放在 `cli/cli.h`（cli 内部头文件，另含 `MAX_ARGS`、`MAX_ENVS` 和 `GuiRunnerArgs`）。与上表的差别：表里没有列出的公共函数 `die`、`path_is_dir`、`path_is_file`、`path_exists_or_symlink`、`mkdir_p`、`run_wait`、`append_sh_quoted`、`append_str` 留在 `vmia.c`；`resolve_guest_prog`、`build_guest_argv` 归 `instances.c`；`pack_add`、`pack_write`、`sanitize_name`、`k_builtins` 归 `images.c`；`file_newer_than`、`write_exact_file`、`append_win_quoted` 和 `g_*` 变量的定义归 `runtime_locate.c`（`embedded_runtime.h` 只在这个文件里包含，它定义数组，不能进第二个编译单元）；`write_all_fd` 归 `gui.c`。`ensure_macos_elfrun` 只设置 `ELFRUN_BUILD_NETWORK`，没有传 `ELFRUN_UNICORN`。`sources.txt` 的 `[macos-cli]` 和 `build_standalone_macos.sh` 加上新文件。

验证：`check_build.sh` 不编译命令行工具。在 Linux 上用 zig 按 aarch64-macos 编译（`-std=c11 -O2 -Wall -Wextra -Werror`，加 `-Wmissing-prototypes`，检查 B 用的 `tools/macos-sdk-stubs`）：`vmia.c`、`images.c`、`instances.c`、`runtime_locate.c` 通过，`runtime_locate.c` 另在 `-DVMIA_EMBED_RUNTIME` 下通过；`gui.c` 需要 `<util.h>`（`openpty`），zig 不带，桩目录里也没有，只在临时补一个声明 `openpty` 的头文件后编译通过，没有把它加进仓库。`display_cocoa.m` 需要 Cocoa，没有编译。

## 8.3 文档

- `runtime/README.md` 的分层说明按 [ARCHITECTURE.md](ARCHITECTURE.md) 重写。
- "Host-backed Linux ABI"一节的子系统表（19-26 行）更新"Host to use"一列，对应 `Host` 接口族的各张表。
- `ARCHITECTURE.md` 移到 `runtime/ARCHITECTURE.md`，作为长期文档保留，并补上"如何增加一个宿主、一个 guest 架构、一个文件系统、一个设备"四节，每节列出要实现的接口和要登记的位置。本计划的其他文件移到 `archive/` 或删除。

## 8.4 归档目录里的旧探针

`experiments/macos-native-poc/` 是更早的概念验证，根 `README.md` 已标为归档。移到 `archive/macos-native-poc/`，与 `archive/exec-legacy/` 放在一起，删除 `experiments/` 目录。`suite.py` 的 `--backend macos-poc` 和 `--poc-dir`（1835、1837 行）及相关的 `check_interrupt`、`check_isolation`、`sandboxed_worker` 随之归档（待确认 `isolation.*` 用例是否还依赖它们）。

**状态：已完成，未在 macOS 上运行。** 已确认 `isolation.*` 不依赖探针：`isolation.raw-open` 和 `isolation.inherited-fd` 在 `macos-runtime` 上走 `check_runtime_isolation`，`isolation.windows-appcontainer` 走 `check_windows_isolation`；`check_isolation` 只在 `macos-poc` 后端上被调用。探针的文件用 `git mv` 原样移到 `archive/macos-native-poc/`（`build.sh` 按自身位置找文件，不受影响），`experiments/` 删除。`suite.py` 删除 `--backend macos-poc`、`--poc-dir`，以及只为它服务的 `sandboxed_worker`、`check_interrupt`、`check_isolation`、`macos_fixture`、`with_fds`、`ALPINE_ARM64`、`guest()` 的 `executable` 参数、ABI 用例的双跑分支、线程用例的 `--thread-fixture` 分支，和只能在探针上运行的用例 `rewrite.x18-interrupt`（`MAC_CASES` 随之删除，`isolation.raw-open` 直接列出）。删掉的代码原样放在 `archive/macos-native-poc/tests/elf-runtime/suite_excerpts.py`。用例分派的末尾原来落到 `check_isolation`，现在对没有运行方式的用例报 FAIL，而不是在 `None / 'run'` 上抛出未捕获的异常。`tests/elf-runtime/README.md`、`THREADING.md`、根 `README.md`、`.gitignore` 同步更新。在 Linux 上 `suite.py --list` 和 `--backend linux-native` 的线程、信号、`loader.dlopen` 用例正常；`core.fd-table` 在 Linux 上失败（找不到 `host_sync_host.h`），改动前同样失败，与本步无关。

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
