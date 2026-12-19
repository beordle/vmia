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

## 3. 要查的

- **Bambu Connect（Electron 33，Wine 12）在 vmia 下停在转圈**（要 AMD 构建机上的 Bambu 环境）。描述符表和实例容量放开之后（03-files.md「描述符表有多大」），在负载低的机器上它仍停在转圈的那一帧，原生在同一机器上 15 s 内画出欢迎页。已知：(1) 屏幕从约 60 s 起不再有新帧（转圈动画也停了），第一个 renderer 进程的主线程再忙两三分钟（宿主上约 88% 的一个核），然后空闲；browser 进程一直约 1.2 个核。(2) 在 150 s 时 `kill -9` 这个 renderer，一秒内欢迎页就出现（浏览器没有再起 renderer）；改杀 GPU 进程则画面退回更早的一帧，之后不动。旧的定长 65536 表的构建里 wineserver 因 `ENFILE` 杀掉了一个客户进程，欢迎页同样随即出现（两次都是）。所以欢迎页的帧已经做出来了，卡在呈现上，而且与第一个 renderer 的状态有关。(3) 同一时刻在实例里跑 `wine cmd /c ping -n 4` 用时 3.46 s，Wine 的定时器正常。(4) 原生在重负载下、限 1 个 CPU 时、或带 `--js-flags=--prof` 时也会停在转圈，所以「慢」本身就能触发；vmia 下 `--js-flags=--prof` 让 browser 进程的 V8 日志停在 2.1 s，原生不会，这是另一处未解释的差异。Chromium 的 `--v=1` 日志被应用关掉，`--remote-debugging-port` 让应用直接退出，宿主上的 perf 被 `perf_event_paranoid=4` 挡住。下一步：用 `--debug gdb=PORT --debug gdb-follow-fork` 在 renderer 忙的那段采样客体 RIP，或比较 renderer 与 GPU 进程之间的 Mojo 消息（帧确认、BeginFrame）。

  第二轮（AMD 构建机，`claude/bambu-r3`）：(5) 第一个 renderer 主线程忙的一大块是 Wine 的 `VirtualAlloc`/`VirtualProtect` 把保留区按页拆成几万个映射之后，每次 `mmap`/`mprotect` 都走遍全部区域（core 两遍，引擎的 `holds_code` 每区一次树查找），已改为只看碰到的区域（04-kernel.md「一次改动只看它碰到的区域」，`tests/linux/regions_many.c`）。(6) 之后 browser 进程有一个线程在 renderer 空闲后仍以 100% 的一个核转，几乎全在 Wine 的服务调用上（每次是一条 64 字节的管道消息）：wineserver 的 epoll 关注约 560 个管道和 20 个 socket，每次等待逐项判定，每次跨进程唤醒又走遍进程的全部监听，每次门铃还对每个宿主描述各做一次 `poll`；已改为只看动了的（21-object-scope.md「空闲的关注项不看」，07-instance.md 的门铃一段，`tests/linux/epoll_many.c`）。改完以后 browser 不再空转，renderer 约 37 s CPU、wineserver 约 46 s，到约 95 s 时所有进程都空闲（原生 renderer 约 16 s、wineserver 约 14 s），屏幕从约 30 s 起停在转圈的那一帧，仍无欢迎页：现在像是一个没人叫醒的等待，不再是忙。(7) 重负载（负载 25 到 90，CI 作业在跑）下的一次运行里 Bambu Connect 弹出崩溃框：`wine: Unhandled exception 0x80000004`（单步，`EXCEPTION_SINGLE_STEP`）`in thread 168 at address 00004FFFFF516E0C`，即客体收到了一个 `#DB` 的 `SIGTRAP`。客体自己不单步，嫌疑是引擎为投递信号单步到安全点（`host/linux/shadow_x86_64.c` 的 `TRAP_TRACE` 分支）时漏出的一次陷阱，例如 `si_code` 不是 `TRAP_TRACE` 的 `#DB`，或线程没有 `state` 的时刻；没有复现，没有修。(8) 构建机不是空闲的：本轮的成对运行（n4、v9、v10）时负载 7 到 90，原生在这样的负载下也停在转圈（n4），所以本轮没有一组有效的空闲机交替对比。下一步：在所有进程都空闲之后（约 100 s）看每个客体线程在等什么（`/proc/PID/task/*/syscall` 或 `--debug gdb=PORT --debug gdb-follow-fork` 逐个线程取栈），找出没被叫醒的那个等待；外来输入叫不醒它：v12 在 120 s 时从实例里经 X 协议移动指针（`WarpPointer`，`vmia exec` 里的一个小 Python 客户端），截图只多了指针，仍是转圈，到 180 s 没有欢迎页（负载约 20；同一时段原生 n5 在负载 36 到 70 下也停在转圈）。
  第三轮（AMD 构建机，空闲时负载 1 到 4，`claude/bambu-r3`）：(9) (7) 的单步异常查清修好了：Wine 的系统调用分派器从内核侧回来时 `push %r11; popf; push %rcx; ret`（ntdll.so 偏移 0x3ae0c 就是那条 `ret`），引擎为投递信号单步到安全点时置了宿主 TF，单步正好停在一条 `PUSHFQ` 之后，TF 就被存进了客体栈上的标志字，随后客体的 `POPF` 把它当成自己的单步打开（05-engine.md「单步时的 PUSHF」，`tests/linux/pushf_steer.c`）。(10) 欢迎页不出现的原因找到了，不是 vmia 丢了唤醒，而是 Wine 的一个缺口加上时序：Chrome 的软件合成在 GPU 进程里用 GDI 把每帧 `BitBlt` 到 browser 进程的窗口，winex11 对别的进程的窗口直接在 GPU 进程的 `gdi_display` 上画（`X11DRV_PutImage` 经一个像素图：分成每条 51 行的 `PutImage`，再 `CopyArea` 到窗口），画完不 `XFlush`。大的条带超过 Xlib 的缓冲立即写出，最后一条小条带和把整帧搬上窗口的 `CopyArea` 留在 Xlib 的输出缓冲里，直到这条连接上有下一帧，或这个进程有 GUI 线程处理消息（`X11DRV_ProcessEvents` 末尾的 `XFlush( gdi_display )`）。证据：原生 n16 上 strace Xvfb，欢迎帧的 15 条大条带在 56.948 s 到达，最后一条和 `CopyArea` 在 57.508 s 才随下一帧到达，屏幕上欢迎页恰在那时出现；那下一帧是 browser 进程合成器的第 2 次提交（Chrome 跟踪里 `FrameSinkId(0, …)` 的 `CommitFrame`，原生在欢迎帧后约 0.4 到 0.6 s）。vmia 下 renderer 相对 browser 慢约 3 倍（renderer 的欢迎帧在跟踪的 11.6 s，原生 3.9 s），browser 的那次提交在 6.9 s 就已发生，欢迎帧之后再没有帧，于是它永远留在缓冲里。跟踪里 vmia 和原生都画了这一帧（20 个四边形的 `DrawRenderPass`，`SoftwareRenderer::FinishDrawingFrame`），屏幕变化的逐帧记录（每 20 ms 比较一次帧缓冲文件）在两边都看不到它的一闪。佐证：`WINEDEBUG=+synchronous`（Xlib 同步模式，每个请求立即写出）下 vmia 在 25 s 的截图上有欢迎页（截图每 5 s 一张，这是第一张有它的；每 20 ms 比较一次帧缓冲的记录看到它在 21.1 s 出现），不加时到 90 s 以上都没有（交替运行，空闲机，负载 1 到 4，截图每 5 s 一张：原生默认 n17 在 10 s，vmia 加 `+synchronous` 的 v34 在 25 s，原生加 `+synchronous` 的 n18 在 10 s，vmia 默认的 v35 到 90 s 没有；另一次 v33 加 `+synchronous` 也在 25 s）；在实例里对 browser 窗口 `RedrawWindow` 会多出一帧，5 s 内出现欢迎页，而只发 `WM_NULL`、只连一下 X、只跑一个不开窗口的 Wine 程序都不行（v26、v28）；早先 (2) 里杀掉 renderer 和 ENFILE 杀掉客户进程之所以能让它出现，也是因为引起了重画。原生在负载下的「半幅欢迎页」（n14）是同一回事：最后一帧没写出。(11) 所以 vmia 这边剩下的是慢，不是语义：要在默认的 Wine 设置下画出欢迎页，renderer 相对 browser 的速度要接近原生（或 Wine 在给别的进程的窗口画完时 `XFlush`，那是 Wine 的修正，不归 vmia）。已知的量：一个进程里影子引擎的「陷阱」（`shadow-stats` 的 `traps`：引擎代为执行的系统指令和基线之外的指令，系统调用不算，本轮在容器里用十万次 `getppid` 核对过是 0）约每秒 1.3 万次，是哪几条指令还没分出来，每次的代价也没测；strace 看 renderer 主线程（v16），futex 约每秒 9400 次（Wine 的 `NtWaitForAlertByThreadId` 一类，多数 `EAGAIN`），`mmap(PROT_NONE, MAP_FIXED)` 约 160 次，`madvise(DONTNEED)` 约 110 次，broker 的 socketpair/sendmsg/recvmsg 约 400 次。下一步是把 renderer 到欢迎帧之前的那段按函数比一比（`--debug shadow-perfmap` 配宿主 perf，后者在构建机上被 `perf_event_paranoid=4` 挡住）。(12) 本轮加的 `/proc/PID/task/TID/syscall`（07-instance.md 7.5）让 `vmia exec` 里能看每个客体线程睡在哪个调用上；空闲时 Wine 的线程都在读自己的等待管道（16 字节的唤醒）或等服务回复（64 字节），wineserver 在 `epoll_pwait2`，Xvfb 在 `epoll_wait`（v26、v27：45 s 和 60 s 时各有一两个线程在等 64 字节的回复，75 s 时都已拿到）。(13) 顺带：`--debug shadow-perfmap` 单独用时客体被 seccomp 过滤器以 `SIGSYS` 杀掉，要加 `--debug no-seccomp`，原因没查，没修。构建机上有一个早先某轮留下的 `grep`（从 `diag-l/czw/x` 起，已跑了十几个小时 CPU），本轮没有动它。

- **Wine 下 `wine_share` 的四个失败**（有 Wine 环境即可）。`patch`、`rejoin` 及其 `-unshared` 报 `"the thread never ran the patched code"`（`runtime/tools/wine_share.sh` 与 `tests/linux/share.c`）。
- **检查 K（LeakSanitizer）在容器里的误报**（Linux 容器）：shadow 引擎分配报告附带 `"Running thread … was not suspended. False leaks are possible"`，需进一步确认。
- **检查 L 的三个既有失败**（Linux 容器）：`part-shared`、`shell-import-run`、`shell-import-run-stdout`。
- **gVisor 期望文件同步**：`wait_test` 里子进程立即退出的 25 个用例（`Fork`、`NormalExit`、`MultipleFork*`、`SiblingChildren`、`WNOHANG`、`BadOption`、`BadChild`、`WaitTest.SignalExit`/`Waitid*`/`WaitPid`）都通过，挂住的那一批在别的用例里，还没二分；期望文件把这台机器上 worker 已经通过的 `close_range_test`（13 个）、`copy_file_range_test`（12 个）、`mlock_test`（12 个）、`sendfile_test`（17 个）、`socket_unix_stream_test`（12 个）、`sysret_test`（3 个）、`alarm_test`（5 个）等仍列为 fail，要在 CI 的环境里重新生成后才能进 guard。
- **WebKit 里多线程的恢复偶尔停住**（Linux 容器，Playwright 的 WebKit 26.6；2026-12-14）：跨源隔离的页面（`vmia-mt.wasm`）打开分享链接，worker 按绝对 URL 取 `rootfs-SHA256.pack`（而不是相对的 `rootfs.pack`）时，8 次里 2 次停在 "Loading…"：取快照、取包、`vmia-mt.wasm` 的请求都已完成，卡在恢复里，检查 H 的 WebKit 因此在 save 的几步超时。包是同一个文件（硬链接），换回 `rootfs.pack` 后 10 次里 0 次，`84320e23` 上也是 0 次，所以页面现在仍让 worker 取 `rootfs.pack`（39-terminals.md 6.3 节）。没查：只改了 URL 为什么会影响多线程恢复的时序；复现时先抓卡住时各线程停在哪里。

### 间歇失败

间歇失败（偶发一次、单独重跑能过的）都登记在 `tests/flaky/known.txt`（50-flaky.md）：CI 和 `check_build.sh` 遇到它们时自动单独重跑，带匹配特征的不让检查失败，但每次触发都报告。下面几条是它们查原因的地方；查清修好后，在同一提交里删掉这里的条目和登记项。新的间歇失败先登记（报告里有草稿），再在这里写调查。

- **check L 的 `shadow-dynamic-on-v2` 挂在 `lease-write` 一次**：2026-12-13 在 `0482bc03` 的构建上跑完整 L 时，smoke 打完 `ok lease-read-break` 后停住，被看门狗在 1200 s 时结束（之前用行缓冲输出，所以停在那一行就是卡在那里：`check_leases` 里本进程 `open(O_RDWR)` 到 `lease-write` 之间）。租约的等待最长 45 s（`core/instance/lease.c`），挂满 1200 s 不像租约本身，更像有人持着租约表的锁不放（与 `宿主进程持着进程表锁结束` 同类）。在 `f322e415` 上，`smoke_dynamic --cpu x86-64-v2` 三个并行跑 12 次、单独循环租约序列（4 个 CPU 占满）都没有复现。再遇到时先抓 gdb 的各线程栈和租约表的 `lock` 字。
- **`sigchld-once` 偶发失败一次**（`--debug interp`，检查 L 满负载时；2026-12）：`39 of 40 rounds saw one, 0 more than one`，即某一轮 waitpid 返回时 handler 还没收到这个子进程的 SIGCHLD，或收到的 `si_pid` 不是它。单独放大到几千轮（空闲、16 个忙循环加压、有无第二个线程、shadow 和 interp）都没复现，wait 返回前取走子进程信号、按 forking 线程选接收者这两处也与 Linux 一致。可疑点：smoke 里更早的检查留下的子进程在这一轮退出，SIGCHLD 合并后 `si_pid` 不同。下次复现时先看 smoke 前面有没有没收尸的子进程。
- **aarch64 `engine_threaded_diff` 偶发 34 处内存差异一次**（ubuntu-24.04-arm 的 E,X,L，真机 AArch64；2026-12，没有登记，日志没留下）：单独重跑通过。测试是单线程的（翻译的引擎对线程化层逐一比较），`engine_threads` 那次 fault 的原因（别的线程清返回栈与本线程压栈的竞争，perf-shadow.md"返回栈与 bank 回收"）在这里不存在，所以不是同一个问题。再遇到时先保存 `engine_threaded_diff.host.log`（或对应 CPU 的日志），看差异落在哪个程序、哪种窗口模式，再登记进 `tests/flaky/known.txt`。
- **gVisor 全量结果与 `x86_64-linux-worker-shadow` 期望文件对不上**（CI 的 Linux 机器，在 CI 的沙箱里以非特权用户跑；2026-12-14，`613f00cd`）。为挑检查 U 的 guard 子集（tests/external/README.md 第 6 节）跑了一次全量：本机通过、期望文件没列、worker 却没通过的有 562 个（最多的是 `socket_inet_loopback_test` 90、`proc_test` 70、`socket_ip_tcp_generic_loopback_test` 64、`socket_inet_loopback_isolated_test` 51、`socket_ip_udp_loopback_test` 42、`socket_ipv6_unbound_test` 32、`tcp_socket_test` 32、`exec_binary_test` 24 的 `ElfTest.*`），列为 fail 却通过的有 623 个（`socket_unix_pair_test` 102、`socket_unix_unbound_stream_test` 60、`socket_abstract_test` 54、`process_vm_read_write_test` 49 等）。期望文件是 2026-12-04 在别的环境生成的；要先分清哪些差别来自沙箱（非 root、`PrivateTmp`、`IPAddressDeny=link-local`），哪些是代码的变化，再在 CI 的环境里重新生成。另外 `wait_test` 在 worker 下有一批挂住，25 分钟内一个结果都没有（全量那次也没跑完；`suite.py --case 'wait_test:*'` 可复现），`timers_test` 有 9 个（如 `IntervalTimerTest.IsInitiallyStopped`、`MultipleTimers`、`OtherThreadGroup`）已经通过而期望文件整个列为 fail，3 个 CPU 时间上限的用例 90 s 超时。guard 子集选的用例跑了 5 次检查 U、再 3 个并行各 `--repeat 5`，没有一个失败或不一致，所以没有因不稳定剔除的用例。
- **`process-state-host` 偶发失败一次**（原生 Linux 这一份，不是 vmia；`--all-quick` 4 核满负载、load 7 以上时；2026-12）：`SIGCHLD's si_utime and si_stime count the child's CPU time`，即子进程烧了 300 ms 的线程 CPU 时间，SIGCHLD 里的 si_utime+si_stime 却不到 27 个时钟滴答。单独跑 6 次、L 单独跑都通过。内核按滴答采样再按 `sum_exec_runtime` 缩放，满负载下的偏差可能超过 10%。若再出现，考虑把门槛定成"大于 0 且不超过 rusage"，而不是 90%。

## 4. 还没有的功能

（当前已无主线缺失功能；硬件观察点 `#DB` 触发见 `32-ptrace.md` 第 6 节。）

## 5. 要部署的

- **wisp.me 页面更新**（需确认后执行 `sh runtime/embed/web/cloudflare/deploy.sh`）。

## 6. 性能

- 建进程是最慢的：fork 约为原生的 10 倍，fork+exec 约 20 倍（AGENTS.md "Known sharp edges"）。shell 密集场景下最明显，优化需用 `tests/perf/` 交替跑出与原生的比值。
