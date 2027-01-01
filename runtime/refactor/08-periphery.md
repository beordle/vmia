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

`experiments/macos-native-poc/` 是更早的概念验证，根 `README.md` 已标为归档。移到 `archive/macos-native-poc/`，与 `archive/exec-legacy/` 放在一起，删除 `experiments/` 目录（`archive/` 后来整个删除）。`suite.py` 的 `--backend macos-poc` 和 `--poc-dir`（1835、1837 行）及相关的 `check_interrupt`、`check_isolation`、`sandboxed_worker` 随之归档（待确认 `isolation.*` 用例是否还依赖它们）。

**状态：已完成，未在 macOS 上运行。** 已确认 `isolation.*` 不依赖探针：`isolation.raw-open` 和 `isolation.inherited-fd` 在 `macos-runtime` 上走 `check_runtime_isolation`，`isolation.windows-appcontainer` 走 `check_windows_isolation`；`check_isolation` 只在 `macos-poc` 后端上被调用。探针的文件用 `git mv` 原样移到 `archive/macos-native-poc/`（`build.sh` 按自身位置找文件，不受影响），`experiments/` 删除。`suite.py` 删除 `--backend macos-poc`、`--poc-dir`，以及只为它服务的 `sandboxed_worker`、`check_interrupt`、`check_isolation`、`macos_fixture`、`with_fds`、`ALPINE_ARM64`、`guest()` 的 `executable` 参数、ABI 用例的双跑分支、线程用例的 `--thread-fixture` 分支，和只能在探针上运行的用例 `rewrite.x18-interrupt`（`MAC_CASES` 随之删除，`isolation.raw-open` 直接列出）。删掉的代码原样放在 `archive/macos-native-poc/tests/elf-runtime/suite_excerpts.py`。用例分派的末尾原来落到 `check_isolation`，现在对没有运行方式的用例报 FAIL，而不是在 `None / 'run'` 上抛出未捕获的异常。`tests/elf-runtime/README.md`、`THREADING.md`、根 `README.md`、`.gitignore` 同步更新。后来 `experiments/macos-native-poc/` 仍留在树里，连同 `tests/legacy/elf-runtime/suite.py` 的同一后端一并删除（legacy 套件用例分派末尾同样改为报 FAIL）。在 Linux 上 `suite.py --list` 和 `--backend linux-native` 的线程、信号、`loader.dlopen` 用例正常；`core.fd-table` 在 Linux 上失败（找不到 `host_sync_host.h`），改动前同样失败，与本步无关。

## 8.5 目录归位

由 [19-layout.md](19-layout.md) 取代并完成：`runtime/` 顶层是 `abi/`、`arch/`、`cli/`、`core/`、`display/`、`engine/`、`host/`、`tools/`、`worker/`（另有文档目录 `refactor/`），`linux/`、`macos/`、`windows/` 不再存在。与本节原来的设想不同，没有 `launcher/<os>/`：launcher、broker、supervisor 这些宿主进程和宿主原语一起在 `host/<os>/`，免得出现第二条按宿主分的目录轴（19-layout.md 第 1 节）。`core/linux.c` 拆成 `core/trace.c`、`core/sys_misc.c`、`core/syscall.c`，`guest_initial_stack` 进了 `core/task/program.c`。

## 8.6 启动预算

Linux worker 跑一个静态 hello 的测法是 `perf stat -r 200`，在 4 核虚拟机上，CPUID 每次陷出约 7 µs。改动前是 3.4 ms CPU、3.9 ms 墙钟、1351 次缺页；原生约 0.03 ms CPU、0.2 ms 墙钟、4 次缺页。按 perf 采样，时间花在：实例共享内存的格式化（把约 36 MB 的表清零）、CPUID（每次启动 99 次，其中 ld.so 79 次、我们 20 次）、栈探测、ld.so 的重定位、broker 和 seccomp。改动按归属分成下面四条约定。宿主无关的部分在 core 和 abi，各宿主自己的部分只在适配层。

- **新实例的共享内存是零，零就是空**（`core/instance.h`）。
  - `KernelInstanceShared` 来自新的匿名共享映射（Windows 上是新 section），本来就是零。各表的 `*_format` 只写不为零的头部和计数，不再清整张表，所以只碰到用到的页。
  - 复用内存的路径自己清零：快照恢复（`core/snapshot/snapshot.c`）用 `calloc`，macOS 的 `instance_jobs.c` 也一样。
  - 进程表记下用过的槽数（`KernelPidTable.used`），查找和遍历只走用过的槽。所以 4096 个槽的表在启动时只碰头一页。新记录总放在编号最小的空槽里，碰过的页不归还，所以表占的内存只随同时存在的进程和线程数走，不随累计启动过多少个走。
- **宿主的 CPU 每个实例只读一次**（`abi/cpu_model.h` 的 `GuestHostCpu`）。
  - 记录的内容是模型、XSAVE 布局、`xstate_aligned` 和不变 TSC。
  - 实例格式化时探测一次，结果放进共享内存。同一实例的每个 worker 经 `guest_host_cpu_adopt` 收养这份记录，不再各自执行 CPUID。
  - 引擎的向量状态、信号帧的 XSAVE 位置、`XGETBV` 模拟和 vDSO 计数器都读这份记录。
  - 没有实例的进程（工具、测试）在第一次用到时自己探测。
- **系统调用过滤器每个实例只装一次**。Linux broker 在 fork 第一个 worker 之前装上（`host/linux/broker.c`）。过滤器随 fork、clone 继承，所以 worker 和 keeper 不再各装一次。
- **Linux worker 是静态 PIE**（`tools/build_linux.sh`）。这样就没有 ld.so 的装载和重定位，也没有 ld.so 自己的 CPUID 探测。
  - 当时比较过 musl：线程创建快约 40%，但 fork、exec 的微基准和 glibc 静态 PIE 相当，启动也不更快，还要另一套 libc 的构建链。所以当时用 glibc。
  - 2026-12-08 改为默认链接 musl（`tools/build_linux.sh`）。理由：一个小 C 库，没有 NSS、运行时不加载任何东西，同一个二进制在任何发行版的 x86-64 Linux 上都一样。构建只要一个面向 musl 的 C 编译器，依次找：zig cc（钉住的 0.15.2，自带 musl 和内核头文件，发行版无关，解压或 pip 即用，也是其余宿主的构建链，所以排第一）、Alpine 的 `cc`、`musl-gcc`（Debian/Ubuntu 的 musl-tools）。musl 把内核头文件（`linux/`、`asm/`、`asm-generic/`）留给系统，musl-tools 不带：编译器找不到时，脚本只把系统的这三个目录给它，不给 `/usr/include` 的其余部分（glibc 的头文件不能和 musl 的混）。先修了让 musl 吃亏的地方：socket 收发的暂存改用任务自己保留的中转缓冲（`core/task/call_memory.h` 的 `kernel_transfer_take`），不再每次接收取还一块 musl 会立即还给宿主的内存（每次一对 `munmap`/`mmap`）。之后交错测量（`tests/perf`，4 核 Xeon 2.1 GHz 虚拟机，musl 与 glibc 的比）：多数在噪声内，启动 0.89，tcp 吞吐 1.02，`mmap`/`munmap` 1.08，线程创建 1.29。线程创建慢在 musl 给每个 guest 线程的宿主线程重新映射栈和信号栈，glibc 留着复用；真实程序很少在热路径上创建线程（线程池），所以不在此时处理，需要时的办法是 worker 自己的宿主线程池（原型使两种 libc 都快约 35%）。mimalloc 盖在 musl 的 malloc 之上没有更多收益，反而使启动慢 27%、`posix_spawn` 慢 44% 以上，不用。`CC=cc` 仍构建 glibc 的静态 PIE；检查 K 的泄漏检查 worker 是 glibc 的（LeakSanitizer）。

另外两处小改动：
- `run_on_dispatch_stack` 的大栈帧去掉了 GCC 的栈冲突探测。那块栈由 worker 自己分配、整块映射，探测只是逐页碰一遍。
- 影子引擎的静态状态本来就是零，不再清零。

结果（同一台机器，持锁交错测量）：

| | CPU | 墙钟 | 缺页 | CPUID | 执行指令 |
| --- | --- | --- | --- | --- | --- |
| 之前 | 3.37–3.40 ms | 3.93–3.95 ms | 1351 | 99 | 4.85 M |
| 之后 | 1.67 ms | 2.08 ms | 286 | 84 | 1.27 M |
| 原生 hello | 0.03 ms | 0.2–0.3 ms | 4 | 0（静态）/ 69（glibc 动态） | |

`tests/perf/bench.py`（`--matrix main`，中位数，毫秒）在共用的机器上测，噪声大，原生一列在两次之间也差到 ±30%：

| 用例 | 之前 原生 / vmia | 之后 原生 / vmia |
| --- | --- | --- |
| `start.static` | 2.30 / 6.49（2.82×） | 2.09 / 3.70（1.77×） |
| `start.static-pie` | 1.88 / 5.22（2.78×） | 2.06 / 3.91（1.90×） |
| `start.dynamic-glibc` | 1.85 / 8.29（4.49×） | 3.07 / 8.30（2.70×） |
| `start.python` | 9.25 / 53.8（5.81×） | 10.3 / 62.4（6.04×） |

`start.dynamic-glibc`、`start.python` 的 vmia 一列受机器负载影响，比例看不出改进。这两个用例的额外时间主要在 guest 自己：ld.so 的 69 次 CPUID 和翻译。

逐步的效果：

| 步骤 | 效果 |
| --- | --- |
| 零即空 | CPU 3.4 → 2.3 ms，缺页 1351 → 673 |
| CPU 记录 | CPU 约 −6% |
| 去掉栈探测 | CPU −0.35 ms，缺页 584 → 337 |
| 静态 PIE | CPU 约 −0.1–0.3 ms，缺页 322 → 285 |

**剩下的 1.67 ms 花在哪里，为什么还在：**

- **glibc 自己的 CPUID：约 26%。** glibc 的 `init_cpu_features` 和缓存信息（`intel_check_word`、`handle_intel`）在每个 glibc 进程里执行约 69 次 CPUID，静态、动态都一样，在虚拟机里约 0.45 ms。只要 worker 用 glibc 就去不掉。物理机上 CPUID 不陷出，这一项会小得多。
- **我们的 15 次 CPUID：约 6%。** 这是实例里第一个 worker 的探测，之后的 worker 直接收养记录。
- **其他各项：**

  | 项目 | 占比 |
  | --- | --- |
  | 翻译 | 约 9% |
  | fork 和 exec 本身 | 约 7% |
  | 路径解析 | 约 3% |
  | owner xattr | 约 3% |
  | broker 经 `/proc` 监视子进程 | 约 3% |
  | seccomp | 约 2% |
  | 信号处置的继承（57 次查询、约 69 次设置） | 未单独计 |

- **guest 的 CPUID 不走缓存。**
  - `host` 基线下，guest 直接执行 CPUID，不陷入。
  - 具名基线下，guest 陷入 `emulate_cpuid`，它仍执行真实的 CPUID，再按基线屏蔽。
  - 所以 glibc 的 guest 每次 exec 付 69 次 CPUID：hello-glibc 在 worker 下共 153 次，即 worker 84 次加 guest 69 次。
  - 后续：模拟的 CPUID 从 `GuestHostCpu` 和缓存的叶子回答；`host` 基线也可以选择陷入，再从缓存回答。
- **其余缺页：**
  - `guest_fd_table_init` 清零整张表，17 次。测试把表放在栈上，所以没有改成零即空。
  - owner 缓存的 `calloc`，21 次。
  - 通道、FUSE、唤醒各自的 `process_gone` 扫描，约 20 次。

## 8.7 无头显示后端（未开始）

远程桌面和让 agent 操作图形程序都落在 `display/` 上：合成器本来就在 vmia 手里，而在 Wayland 上只有合成器知道窗口在屏幕上的位置。所以不先抓帧再从外面推断，而是给 `HostDisplayHal` 加一个无头后端，在进程内一次给出三样东西：帧（整屏或单个窗口）；窗口树（每个窗口的全局矩形、xdg window-geometry 的偏移、pid、标题、app_id）；经 seat 直接注入的输入。要求：

- **原子的"动作后观测"**：执行一个动作，等客户端 commit 之后再取帧。单输出、固定缩放，绝对坐标就没有歧义。
- **文本**：已提交的整段文本经 text-input-v3 一次送出，不逐键模拟，输入法和键位布局都不受影响。
- **无障碍树**：Wayland 上 AT-SPI 给的屏幕坐标不可靠；取 `GetExtents(WINDOW)` 加合成器给的窗口原点、减去客户端装饰的阴影偏移，按 pid 对上窗口；能用 `DoAction`、`EditableText` 的地方不用坐标。
- **对外的标准协议**（若要让外部工具接入）：ext-image-copy-capture-v1、ext-foreign-toplevel-list-v1、virtual-pointer、virtual-keyboard。标准协议不给窗口几何，几何仍走自己的接口。
- **编码**：只在有 damage 时出帧，新帧覆盖旧帧（按 ack 流控）；变化区域用有损 H.264，静止区域逐步补成无损，文字清楚、能做 OCR。给 agent 的截图从同一帧无损缩放，不拉低给人看的流的分辨率。
- **传输**：默认 TLS 上的 WebSocket 加浏览器的 WebCodecs，最容易穿过防火墙；丢包的网络上另走 WebRTC。分辨率由服务端定，坐标以服务端为准。
- **控制权**：人看像素流，agent 用结构化的调用；人接管时暂停 agent、停止给它截图，交还时给它一次新的观测。只读和可操作用不同的令牌；浏览器的 WebSocket 加不了 header，用短时效的签名 URL。
- **录制**：录结构化事件（合成器事件、agent 的动作）加关键帧，不录连续视频。
- **以后**：合成器渲染到 dmabuf、直接交给硬件编码器的零拷贝推流，前提是合成器先支持 dmabuf（今天只有 shm）。
