# 待办

本文列出以后要做的事：要验证的、要补的、要查的。它们大多不改结构，所以不在 [23-roadmap.md](23-roadmap.md)。已知的错误行为在 [90-known-defects.md](90-known-defects.md)，本文只引用它，不重复它。

做完一项就从本文删掉。如果做出来和这里写的不一样，就去改相应的设计篇。每项都写明需要什么条件：能在 Linux / macOS 本机做的写「本机」，要别的机器的写出是哪种机器。

状态已同步至 `main`（跨平台能力矩阵见 `tests/matrix/CAPABILITY_MATRIX.md`）。

## 1. 只编译过、没在目标原生宿主运行过的

- **Windows ARM64（要一台 ARM64 的 Windows 机器）。** 交叉编译与链接已通过（`moon run vmia:build-win32-arm64`），但从未在真机运行过。它与 x64 共用 `host/win32/guest.c`，`first_safe_point`、execve、vfork、fork、`vmia exec`、`vmia images`、gdb、gui/gpu/audio 均已接入，待实机验证。
- **真 Windows x64（要一台 x64 Windows 机器）。** 只在 Wine 下跑过。待真机确认：
  - AppContainer 里 `-p` 发布的端口能否被 `127.0.0.1` 上的宿主客户端连到（10-network.md）；
  - gdb、原生 Win32 `--gui` 窗口、`vmia images`；
  - Go 的异步抢占（90-known-defects.md 末尾）。
- **iOS 真机（要 iPhone 真机）。** `VMIA.xcframework`（`ios-arm64` + `ios-arm64-simulator`）与 SwiftUI 示范 App（`runtime/embed/ios/`）已编译通过，且在 iOS Simulator 无 JIT 实测通过 smoke / fork+exec / 4 线程 / PTY / AudioQueue / EAGL / Wayland / 三向热迁移；真机（`ios-arm64`）尚未实跑。
- **WebAssembly 分页窗口在 Safari 和 iPhone 上**（要 Mac Safari 或 iPhone）。已在 Node 与无头 Chromium 跑通，需在 Safari / WKWebView 下跑 `lazy_memory.c`、`page_protection.c`、`mixed_chunks.c` 并测量页面内存。

## 2. 要补的代码

- **WebAssembly 内存冷块换出**（本机；34-wasm.md 4.0 节）：块池满时把冷块换出到 OPFS 或 IndexedDB，`slot` 置 0，访问时读回（私有文件 `MADV_DONTNEED` 重载与 `imagefs`/`tmpfs` 共享文件映射已在 `host/nommu/map_file.c` 为 WASM 和 ESP32 统一补齐）。

- 宿主文件的只读共享映射进快照：glibc 程序（`/bin/sh` 为 dash 时）把 `gconv-modules.cache` 以 `MAP_SHARED`、`PROT_READ` 映射，于是 `--root /` 下这类进程一概不能拍快照（"a shared file mapping at 0x...: only shared mappings of tmpfs files are saved"）。文件只读打开时映射永远不会可写，可以像 CRIU 那样按"路径 + 偏移 + 文件身份"保存，恢复时重新共享映射，文件变了则拒绝恢复。设计放进 11-snapshot.md"内存"，测试是检查 L 的 `snapshot-shared-file` 的只读变体。

## 3. 要查的

- **Wine 下 `wine_share` 的四个失败**（有 Wine 环境即可）。`patch`、`rejoin` 及其 `-unshared` 报 `"the thread never ran the patched code"`（`runtime/tools/wine_share.sh` 与 `tests/linux/share.c`）。
- **检查 K（LeakSanitizer）在容器里的误报**（Linux 容器）：shadow 引擎分配报告附带 `"Running thread … was not suspended. False leaks are possible"`，需进一步确认。
- **宿主进程持着进程表锁结束**（Linux 容器）：worker 的一个线程（例如信号中继正在取信号）还在进程表的临界区里，另一个线程就让整个宿主进程退出了，锁只能等别人接管（07-instance.md "Lock"）。2026-12-13 在 `vfork` 加 `execve` 的压力复现里遇到过（zygote 因此死锁，已修接管那一侧）。还没查：哪条退出路径会这样，以及接管之后表是否处于一致状态。退出前应当让本进程的线程都离开临界区（Linux 的 exit_group 等其他线程走到安全点），而不是依赖接管。
- **检查 L 的三个既有失败**（Linux 容器）：`part-shared`、`shell-import-run`、`shell-import-run-stdout`。
- **检查 U 的 `vendored-trees` 在不是 git 检出的源码树里第二次起必然失败**（CI 的 Linux 机器，2026-12-14，`84320e23`，扩 guard 子集时）：`import.py --check` 不在 git 里时把 `upstream/` 下每个文件都算进摘要，而 LTP 的构建在 `tests/external/ltp/upstream/include/lapi/syscalls.h` 生成文件，所以同一棵解包的树跑完一次 U 后，之后每次都报 `ltp: upstream/ differs from UPSTREAM.txt`；git 检出里这个文件被 LTP 自己的 `.gitignore` 排除，CI 不受影响。要么构建不写进 `upstream/`，要么不在 git 里时也按 LTP 的 `.gitignore` 排除。扩 guard 时加进去的 73 个用例在 5 次 U（在 git 里的树）和 3 路并行 `--repeat 5` 里都没有失败或与原生不一致，没有因此剔除的用例。
- **FIFO 的读端在还没有过写端时就报 `POLLHUP`**（Linux 容器，2026-12-15，`d59a87ed`，扩 guard 子集时）：gVisor 的 `fifo_test:FifoTest.HangupDependsOnWhenReaderOpened` 在 worker 下每次都失败，期望文件没列：`mkfifo` 后以 `O_RDONLY|O_NONBLOCK` 打开读端，从没有写端打开过，`poll(timeout 0)` 本机返回 0，worker 返回 1（`POLLHUP`）。Linux 只在这个读端打开之后有过写端、写端又都关了时才报 `POLLHUP`（之后才打开的读端仍然不报）。同一次挑选里还看到：`wait_test` 里子进程立即退出的 25 个用例（`Fork`、`NormalExit`、`MultipleFork*`、`SiblingChildren`、`WNOHANG`、`BadOption`、`BadChild`、`WaitTest.SignalExit`/`Waitid*`/`WaitPid`）都通过，挂住的那一批在别的用例里，还没二分；期望文件把这台机器上 worker 已经通过的 `close_range_test`（13 个）、`copy_file_range_test`（12 个）、`mlock_test`（12 个）、`sendfile_test`（17 个）、`socket_unix_stream_test`（12 个）、`sysret_test`（3 个）、`alarm_test`（5 个）等仍列为 fail，要在 CI 的环境里重新生成后才能进 guard。
- **原生 `vmia restore` 接到终端上时屏幕空白**（Linux 容器，2026-12-14）：恢复一个 `run -t` 拍下的 shell，在调用者的终端里什么也不显示，按一个键（或改窗口大小）才出提示符。页面里已修（39-terminals.md 6.7 节"恢复后的屏幕"：`kernel_pty_console_attached`，首进程的宿主）。在 `linux_x86_64.c` 接上终端处（`posix_pty_bridge_attach` 之前）调同一个函数，大小取到了（80x24），提示符仍不出来；之后真改大小发的 SIGWINCH 能让它重画。没查：那一刻排进去的信号为什么没送到恢复出来的线程。
- **WebKit 里多线程的恢复偶尔停住**（Linux 容器，Playwright 的 WebKit 26.6；2026-12-14）：跨源隔离的页面（`vmia-mt.wasm`）打开分享链接，worker 按绝对 URL 取 `rootfs-SHA256.pack`（而不是相对的 `rootfs.pack`）时，8 次里 2 次停在 "Loading…"：取快照、取包、`vmia-mt.wasm` 的请求都已完成，卡在恢复里，检查 H 的 WebKit 因此在 save 的几步超时。包是同一个文件（硬链接），换回 `rootfs.pack` 后 10 次里 0 次，`84320e23` 上也是 0 次，所以页面现在仍让 worker 取 `rootfs.pack`（39-terminals.md 6.3 节）。没查：只改了 URL 为什么会影响多线程恢复的时序；复现时先抓卡住时各线程停在哪里。

### 间歇失败

间歇失败（偶发一次、单独重跑能过的）都登记在 `tests/flaky/known.txt`（50-flaky.md）：CI 和 `check_build.sh` 遇到它们时自动单独重跑，带匹配特征的不让检查失败，但每次触发都报告。下面几条是它们查原因的地方；查清修好后，在同一提交里删掉这里的条目和登记项。新的间歇失败先登记（报告里有草稿），再在这里写调查。

- **check L 的 `shadow-dynamic-on-v2` 挂在 `lease-write` 一次**：2026-12-13 在 `0482bc03` 的构建上跑完整 L 时，smoke 打完 `ok lease-read-break` 后停住，被看门狗在 1200 s 时结束（之前用行缓冲输出，所以停在那一行就是卡在那里：`check_leases` 里本进程 `open(O_RDWR)` 到 `lease-write` 之间）。租约的等待最长 45 s（`core/instance/lease.c`），挂满 1200 s 不像租约本身，更像有人持着租约表的锁不放（与 `宿主进程持着进程表锁结束` 同类）。在 `f322e415` 上，`smoke_dynamic --cpu x86-64-v2` 三个并行跑 12 次、单独循环租约序列（4 个 CPU 占满）都没有复现。再遇到时先抓 gdb 的各线程栈和租约表的 `lock` 字。
- **`sigchld-once` 偶发失败一次**（`--debug interp`，检查 L 满负载时；2026-12）：`39 of 40 rounds saw one, 0 more than one`，即某一轮 waitpid 返回时 handler 还没收到这个子进程的 SIGCHLD，或收到的 `si_pid` 不是它。单独放大到几千轮（空闲、16 个忙循环加压、有无第二个线程、shadow 和 interp）都没复现，wait 返回前取走子进程信号、按 forking 线程选接收者这两处也与 Linux 一致。可疑点：smoke 里更早的检查留下的子进程在这一轮退出，SIGCHLD 合并后 `si_pid` 不同。下次复现时先看 smoke 前面有没有没收尸的子进程。
- **aarch64 `engine_threads` 偶发 fault 一次**（检查 X，`qemu-aarch64 -cpu cortex-a57`；2026-12-13，`bf0f639c`）：`fault at 0x40000510faec`。同一个二进制在 cortex-a57 下单独重跑 8 次都通过；这次合并只动了 x86 的翻译器，不涉及 aarch64 引擎。可疑点：多线程下翻译缓存的失效与另一线程正在执行之间的竞争（与 `engine_sync` 那次"引擎有权随时丢掉翻译"同一类时序），或 qemu 本身的多线程模拟。再遇到时记下 fault 地址落在哪个翻译块、当时其他线程在做什么。
- **gVisor 全量结果与 `x86_64-linux-worker-shadow` 期望文件对不上**（CI 的 Linux 机器，在 CI 的沙箱里以非特权用户跑；2026-12-14，`613f00cd`）。为挑检查 U 的 guard 子集（tests/external/README.md 第 6 节）跑了一次全量：本机通过、期望文件没列、worker 却没通过的有 562 个（最多的是 `socket_inet_loopback_test` 90、`proc_test` 70、`socket_ip_tcp_generic_loopback_test` 64、`socket_inet_loopback_isolated_test` 51、`socket_ip_udp_loopback_test` 42、`socket_ipv6_unbound_test` 32、`tcp_socket_test` 32、`exec_binary_test` 24 的 `ElfTest.*`），列为 fail 却通过的有 623 个（`socket_unix_pair_test` 102、`socket_unix_unbound_stream_test` 60、`socket_abstract_test` 54、`process_vm_read_write_test` 49 等）。期望文件是 2026-12-04 在别的环境生成的；要先分清哪些差别来自沙箱（非 root、`PrivateTmp`、`IPAddressDeny=link-local`），哪些是代码的变化，再在 CI 的环境里重新生成。另外 `wait_test` 在 worker 下有一批挂住，25 分钟内一个结果都没有（全量那次也没跑完；`suite.py --case 'wait_test:*'` 可复现），`timers_test` 有 9 个（如 `IntervalTimerTest.IsInitiallyStopped`、`MultipleTimers`、`OtherThreadGroup`）已经通过而期望文件整个列为 fail，3 个 CPU 时间上限的用例 90 s 超时。guard 子集选的用例跑了 5 次检查 U、再 3 个并行各 `--repeat 5`，没有一个失败或不一致，所以没有因不稳定剔除的用例。
- **`process-state-host` 偶发失败一次**（原生 Linux 这一份，不是 vmia；`--all-quick` 4 核满负载、load 7 以上时；2026-12）：`SIGCHLD's si_utime and si_stime count the child's CPU time`，即子进程烧了 300 ms 的线程 CPU 时间，SIGCHLD 里的 si_utime+si_stime 却不到 27 个时钟滴答。单独跑 6 次、L 单独跑都通过。内核按滴答采样再按 `sum_exec_runtime` 缩放，满负载下的偏差可能超过 10%。若再出现，考虑把门槛定成"大于 0 且不超过 rusage"，而不是 90%。

## 4. 还没有的功能

- `ptrace` 第 4 步：单步、调试寄存器、`NT_X86_XSTATE`（32-ptrace.md 第 5 节）。

## 5. 要部署的

- **wisp.me 页面更新**（需确认后执行 `sh runtime/embed/web/cloudflare/deploy.sh`）。

## 6. 性能

- 建进程是最慢的：fork 约为原生的 10 倍，fork+exec 约 20 倍（AGENTS.md "Known sharp edges"）。shell 密集场景下最明显，优化需用 `tests/perf/` 交替跑出与原生的比值。
