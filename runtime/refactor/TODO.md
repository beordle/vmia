# 待办

本文列出以后要做的事：要验证的、要补的、要查的。它们大多不改结构，所以不在 [23-roadmap.md](23-roadmap.md)。已知的错误行为在 [90-known-defects.md](90-known-defects.md)，本文只引用它，不重复它。

做完一项就从本文删掉。如果做出来和这里写的不一样，就去改相应的设计篇。每项都写明需要什么条件：能在 Linux 容器里做的写"本机"，要别的机器的写出是哪种机器。

状态截至 main 的 `c1511f3a`（合并 origin/main 之后）。

## 1. 只编译过、没运行过的

这些代码在 Linux 容器里只经过编译和链接（检查 B、G、D），没有执行过。

- **macOS（要一台 Apple Silicon 的 Mac）。** 先在 Mac 上跑 `tests/elf-runtime`、`tests/vdebug` 的 macOS 脚本和 `tests/gui`，然后逐个看合并带进来的这几处：
  - execve 改走 core 的 `kernel_execve`：`host/darwin/darwin_guest.c` 的 `DarwinExec`；`host/darwin/fixed_native.c` 的 exec 结束路径；`worker/darwin_x86_64.c` 的 `build_program`、`replace_program`。
  - 挂载改走 `kernel_mount_table_build`（`proxy_fs_open` 填 `KernelMountPlan`）。`--upper` 落在 `UPPER_DIR` 上。
  - gdb（`--debug gdb=PORT`）：两个 worker 第一次停住、断点、退出时的通知。
  - x86-64 的线程拉回：Rosetta 下单步陷阱（`TRAP_TRACE`）能否送到 `x86_shadow_steer`。可以拍一个忙循环的快照来确认，也可以给一个纯计算循环发信号（90-known-defects.md 里"polls for safe points from its start"那一行）。如果送不到，有名字的单线程实例就要恢复每块轮询（`worker/darwin_x86_64.c` 的 `reset_shadow(1)`）。
  - 删掉原生 loopback 和宿主 `AF_UNIX` 之后，macOS 的 TCP、UDP、`AF_UNIX` 全走实例自己的路径：跑 `tests/linux/loopback.c`、`inet_local.c`、`unix*.c` 这几组。
- **Windows ARM64（要一台 ARM64 的 Windows 机器）。** 一次都没运行过。合并后它和 x64 是同一个 worker（`host/win32/guest.c`，06-hosts.md 6.5），execve、vfork、fork、`vmia exec` 和 gdb 都有，只是都没跑过。
- **真 Windows x64（要一台 x64 Windows 机器）。** 只在 wine 下跑过。要确认的有：
  - 在 AppContainer 里，`-p` 发布的端口能否被 `127.0.0.1` 上的宿主客户端连到（10-network.md）；
  - gdb；
  - Go 的异步抢占（90-known-defects.md 末尾那一行）。
- **iOS（要真机）。** 编译过，没有在设备上运行过。设备上需要线程化层（06-hosts.md 6.4）。

- **WebAssembly 的分页窗口在 Safari 和 iPhone 上**（要 Mac 或 iPhone）。分支 `claude/blissful-planck-mqln7p` 上做的按块分配内存（34-wasm.md 4.0 节：零块、写时复制、共享匿名内存、mremap 挪块、镜像文件原地读、一个块里共享页和私有页按页分开的 `core/mm/guest_paged_apart.c`），以及降页面内存的改动（39-aot.md 10.8 节），只在 Node 和无头 Chromium 里跑过（检查 V、H）。要在 Safari 和 iPhone 的 web view 里打开页面，跑 `tests/linux/lazy_memory.c`、`page_protection.c`、`mixed_chunks.c`，再量一次页面内存。

- **合并 `claude/blissful-planck-mqln7p` 之后没有跑过任何测试**（本机）。只编译过：`vmia.wasm`、Linux worker、macOS 和 Windows（检查 A、B），`check_layout.sh` 通过。要跑：core 单元测试（含 ASan）、检查 V、H、L、K、E。重点是合并时改写的地方：wasm 上内存对象的共享映射改成直接映射对象的字节（`guest_paged_map_bytes`、`host/wasm/host_memory.c`，`tests/wasm/shared_memory.c`，`--gui` 的 wl_shm）；页面的桌面路径和 AOT、Wisp 合在一起（`embed/web/worker.mjs`、`page.mjs`）；wasm worker 去掉了窗口增长（main 的 Mesa/libLLVM 场景现在靠 4 GiB 的分页地址空间）。

## 2. 要补的代码

- **Windows AArch64 的 `first_safe_point`**（本机，只能编译）。`WindowsGuestEngine.first_safe_point` 只有 x86-64 有。所以 AArch64 上，第一个程序启动前就已经能投递的信号，要等到第一个系统调用才送到；x86-64 在第一条指令前就送到。适配层（`host/win32/shadow_aarch64.c`）要在第一次进入翻译代码前，请引擎停在安全点。
- **macOS 把 TCP 传输停在 broker 上的那套机制**（要 Mac）。涉及 `tcp_park_transport`、`tcp_attach_transport`、`tcp_borrow_transport`、`KernelSocketState.tcp_native_hold`，以及 `Instance.hold_guarded_handle` 和 `KERNEL_BROKER_HOLD_GUARDED`。它原来的理由之一（拒绝之后不让一个进程独占端口）随拒绝状态机一起删掉了（38-loopback.md）。要先在 Mac 上看一个已绑定、还没监听的 TCP socket 在 fork 之后的行为，再决定整套删掉，还是给它写一个新的理由。
- **`host/posix/host_net.c` 里剩下的 `AF_UNIX` 分支**（本机）。core 不再打开宿主的 `AF_UNIX` socket，但 `open` 和地址换算里还认它。`pair` 和 `describe` 可能还要用它：先看清每个调用者，再删没人用的。
- **AArch64 引擎测试里的调试器**（本机）。`tests/arch/aarch64/engine_debugger.h` 只是把调试器的全停打成桩。`gdb_rsp` 的全停（`kernel_debug_stop_others`）在 AArch64 引擎上还没有测试，只有 Linux x86-64 的 `tests/vdebug` 测过。

- **WebAssembly 用 core 的地址布局，然后做 WebAssembly 的快照迁移**（本机）。今天 wasm 的 guest 地址空间只有 4 GiB（分页窗口，`WASM_SPACE_BYTES`），其他宿主都用 core 的布局，程序在 0x400000000000。所以 Linux 拍的快照恢复不到 `vmia.wasm` 里，反过来也不行。要做的是：让分页表能覆盖 47 位地址，访问路径不变慢（可以在前面加两个直通窗口：栈的和其余的，访问时对称地互相试），再做 worker 的快照拍摄和恢复、嵌入方导出和导入快照、检查 V 里加 Linux ↔ wasm 的迁移检查。分支 `claude/serene-curie-x324p4` 在旧的线性窗口上做过一遍（块按需给，两个窗口，AOT 里内联两次检查），没有合并。前因、设计、试过不要的做法、测量和代码都在 [handoff/wasm-core-layout/](handoff/wasm-core-layout/README.md)。顺带两处小问题也写在那里：AOT 翻译器摘要用模块字节数，在 gcc 和 clang 编出来的工具之间不一致；`tools/aot_build.c` 读不到 profile 时用了没初始化的变量。

- **WebAssembly 内存的三项缺口**（本机；34-wasm.md 4.0 节"还没做"）。按先后顺序：
  - 块池满时把冷块换出到 OPFS 或 IndexedDB，`slot` 置 0，访问时读回。这只能压住峰值，wasm 内存只增不减。
  - 私有文件映射在 `MADV_DONTNEED` 之后读回的是零，Linux 读回文件的字节。要让宿主记下映射的来源，再借一次文件的块。
  - 共享文件映射（`MAP_SHARED` 一个文件，包括 `shmat`）今天被拒绝（`ENODEV`）。tmpfs 的文件可以用共享匿名内存那套共享块来做。

## 3. 要查的

- **wine 下 `wine_share` 的四个失败**（本机，有 wine 就行）。失败的是 `patch`、`rejoin` 及其 `-unshared`，报 "the thread never ran the patched code"。合并前的两个父提交（本分支和 origin/main）也一样失败，所以不是合并引入的。可能是这台容器的 wine 版本不同，也可能是 Windows 下打补丁后没有让别的线程看到新代码。`runtime/tools/wine_share.sh` 和 `tests/linux/share.c` 能单独重现。

- **检查 K 在这台容器里报 4563 个进程泄漏**（本机）。报告全在 shadow 引擎的分配上（`engine/shadow/x86_64.c` 的 `index_block`、`code_space.c`），每份开头 LeakSanitizer 都说 "Running thread … was not suspended. False leaks are possible"，看起来是它在这里停不住线程，属于误报。还没在更早的提交上重跑 K 对照，所以没坐实。
- **检查 L 的三个失败**（本机）：`part-shared`、`shell-import-run`、`shell-import-run-stdout`（后两个以 125 退出）。分支 `claude/blissful-planck-mqln7p` 上一直是这三个，和 wasm 的改动无关；原因还没查。

## 4. 还没有的功能

下面这些各宿主现在会明确拒绝，详见 31-cli.md。

- macOS：镜像、`--gui`。
- Windows：取镜像（`vmia shell` 第一次运行时下载 Alpine）。
- Linux：默认环境以外的镜像。
- 所有宿主：`vmia exec -t`。
- `ptrace` 第 4 步：单步、调试寄存器、`NT_X86_XSTATE`（32-ptrace.md 第 5 节）。
- 在 `CLOCK_PROCESS_CPUTIME_ID` 和 `CLOCK_TAI` 上的 `clock_nanosleep`（90-known-defects.md）。
- 实例内的组播回送（38-loopback.md 第 5 节）。

## 5. 要部署的

- **wisp.me 的页面**（要你同意）。分支 `claude/blissful-planck-mqln7p` 上降了页面内存的版本（渲染进程 PSS 117.7 → 109.8 MiB）已经构建好，没有部署：`sh runtime/embed/web/cloudflare/deploy.sh` 发到 wisp.me 之前要确认。

## 6. 性能

- 建进程是最慢的：fork 约为原生的 10 倍，fork+exec 约 20 倍（AGENTS.md "Known sharp edges"）。shell 一多就显出来。量的时候用 `tests/perf/` 交替运行，报告和原生的比值。

## 7. 没合进 main 的分支

远端还有五组提交没有进 main（截至 `e6890946`）：x86-64 块桶按需翻倍（要在 main 上重做并重测）、wasm 用 core 布局（已在第 2 节）、定时器半成品（已被 main 取代，核对后删）、FEXCore 调研文档和 QQ 音乐的截图（要决定收不收）。补丁、现状和接手步骤都在 [handoff/](handoff/README.md)，每组一个文件夹。
