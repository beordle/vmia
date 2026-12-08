# Linux ELF 运行时测试

测试覆盖普通用户权限下的 Linux ELF 加载、Linux ABI、同架构指令改写和宿主进程隔离。用例放在这里，临时编译产物和测试报告放在工作目录里。

## 平台基线统计

[平台基线表](BASELINE.md)由实际运行结果生成。首两列是最近一次全部通过的采集批次时间和提交号，批次大小单独列出。统计列使用各用例最近一次结果。有失败时仍保留上次通过记录，工作区不干净时提交号为 `-`。能力表中的 ✅ 表示通过，`-` 表示尚无结果，`跳过` 表示运行时记录了缺少的前提。

`runtime` 回归结束后自动汇总结构化报告，把基线表写到运行摘要和 `platform-baseline-markdown` 制品。推送到 `main` 或手动触发时也运行完整的平台探针。测试失败会写入对应平台，缺少报告、未选中或跳过的用例保留上次实测结果。CI 优先继承历史缓存，并用版本库里的基线快照补齐缺失记录。原生 Windows x64、原生 Windows ARM64 和 CrossOver 分别记录。配置了 `VMIA_CROSSOVER_BOTTLE` 的自托管 Mac 会在手动运行时补 CrossOver 报告。

```sh
python3 tests/elf-runtime/baseline_probe.py build work/platform-fixtures --arch aarch64 --arch x86_64
sh runtime/build.sh work/macos-worker
python3 tests/elf-runtime/baseline_probe.py run --platform macos-arm64 \
  --worker work/macos-worker/vmia --fixtures work/platform-fixtures --out work/platform-results \
  --markdown tests/elf-runtime/BASELINE.md
```

用 `baseline_probe.py run --help` 查看其它路径和可选的 `--go-fixtures`。本地也可以用与 CI 相同的入口批量导入 `suite.py --json` 报告并更新仓库里的 Markdown。
共享 C 夹具使用断言执行并验证系统调用，手工用 Zig 编译时需保留 `-UNDEBUG`。

```sh
python3 tests/elf-runtime/baseline.py work/platform-results \
  --seed tests/elf-runtime/baseline-history.json --reports work/regression-reports \
  --markdown tests/elf-runtime/BASELINE.md
```

旧报告可以用 `--record 平台 结果.json` 显式导入。动态链接使用 Alpine `loader.musl` 报告。`baseline_probe.py linux-snapshots` 把黄金快照套件结果收进 Linux worker 的同一张表。

### 原装 perf trace

Rosetta x86-64 用例通过 `./vmia` 运行 Alpine 的原装 `perf trace`。
它核对两个 pthread 和一个 fork 后 exec 的子进程各自的 TID、系统调用结果与阻塞时间。
将 Alpine perf 软件包及依赖解到独立目录，让该目录包含 `usr/bin/perf` 与 `usr/lib`。

```sh
python3 tests/elf-runtime/baseline_probe.py run --platform macos-rosetta \
  --fixtures work/platform-fixtures --out work/platform-results \
  --worker work/vmia-rosetta --perf-rootfs "$alpine_x64" \
  --perf-tools "$alpine_perf_tools" --case process.perf-trace
```

Linux x86-64 可以用 `--platform linux-native-x86_64 --case process.perf-trace`
运行同一个用例。它使用系统的 `perf`，需要 tracefs 和记录 tracepoint 的权限。
Linux worker 用 `--platform linux-worker-x86_64 --worker work/vmia --perf <perf 可执行文件>`
把同一个 `perf` 当作 guest 程序运行（例如发行版 linux-tools 包里的 `perf`），不需要宿主的权限。
guest 内 perf 事件的实现见 `runtime/refactor/perf-events.md`。

### 快照功能基线

Windows x64 的 CrossOver 路径使用两进程四线程的 `session_process_tree.c`。它先验证发布失败后的原会话可再次保存，再等待源启动器因 `vmia snapshot --exit` 退出。恢复时由宿主创建 `/release` 触发管道和 futex 验证，夹具也检查仅子进程持有的无名共享映射。第二次恢复前把子进程独占的文件换成内容相同的新文件，要求父进程准备完成后，子进程因文件身份变化返回 125。测试确认整个会话未收到放行信号，也未产生 guest 输出或 syscall trace。

```sh
"$zig" cc -target x86_64-linux-musl -O2 -fPIE -pie -static -pthread \
  tests/legacy/elf-runtime/fixtures/session_process_tree.c -o work/windows-session-elf
sh runtime/tools/build_windows.sh work/windows --zig "$zig" --engine-test
python3 tests/elf-runtime/baseline_probe.py session-snapshots --platform windows-crossover \
  --worker work/windows/vmia-engine-test.exe --fixture work/windows-session-elf \
  --crossover-wine "$crossover_wine" --crossover-bottle "$crossover_bottle" --out work/platform-results
```

`objects.scm-tmpfs` 在 Linux ARM64 和 macOS ARM64 上执行同一份 `scope.elf --tmpfs-rights`。macOS 的临时实例提供可写的 `/tmp`，AF_UNIX socketpair 通过 core 传递 `/dev/shm` 普通文件的打开描述。用例检查共享偏移和状态标志、发送方退出后的文件寿命，以及控制消息截断或关闭未读队列后的回收。

`objects.scm-event` 和 `objects.scm-epoll` 使用同一份 `scope.elf` 的 `--event-rights` 和 `--epoll-rights` 模式。事件对象用例检查 eventfd、tmpfs FIFO 和 timerfd 在发送方退出后的状态和操作，以及关闭未读队列后的回收。epoll 用例让接收方在目标 eventfd 或管道创建前启动，发送方登记关注项后退出。接收方通过 `MSG_PEEK` 和普通接收获得同一 epoll 的两个别名，验证阻塞等待可被其他进程唤醒、两个别名共享一次性通知状态，以及关闭未读队列后可回收 epoll 描述。

`devices.serial-pty` 在 Linux 直接打开宿主 PTY，在 macOS ARM64 通过实例 broker 映射成 `/dev/ttyUSB0`。同一份 `serial_port.elf` 检查设备节点、115200 波特率和 raw mode、`dup` 共享状态标志、非阻塞读、收发和 `epoll` 就绪，以及重新打开和对端断开后的 `poll` 通知。`devices.serial-usb` 使用同一份 ELF 的实物回环模式。连接 TX/RX 回环后，在 Linux 或 macOS 的 `baseline_probe.py run` 命令加 `--case devices.serial-usb --serial-loopback <宿主串口路径>`。

`devices.serial-pair` 复用同一份 ELF，使用两个互通的虚拟端口验证双向数据和就绪通知。Linux 自动创建两端 PTY。原生 Windows 已配好虚拟 COM 对时，给 `baseline_probe.py run` 增加 `--serial-pair COM7 COM8`。CrossOver 使用 `--crossover-serial-prefix <测试 bottle 目录>` 创建临时 COM 映射，退出时清理。自托管 CI 可用 `VMIA_CROSSOVER_SERIAL_PREFIX` 指定这一路径，与 `VMIA_CROSSOVER_BOTTLE` 指向同一个专用测试 bottle。

`devices.audio-duplex` 和 `devices.audio-hotplug` 于 2026-12-05 在 Apple Silicon 上使用由 `c7ee3c9` 构建并签名的 `VMIA.app` 复测。同一个 Alpine GStreamer 进程通过 PulseAudio 同时使用 Mac 内建扬声器和麦克风，录音中检测到应用播放的测试音。宿主用 `vmia audio --instance SOCKET detach input` 和 `attach input` 单独虚拟拔插麦克风，期间播放继续。再用 `detach all` 和 `attach all` 同时虚拟拔插两路音频，重新挂接后恢复双工，并在新录音中再次检测到测试音。两次恢复均无需重启 Linux 应用，GStreamer PID 和两条 PulseAudio 流 ID 保持不变。启动直接使用签名包内的 worker 和 Alpine rootfs，无需复制或解压。实体 USB 音频设备尚无实测记录。

2026-12-05 在由 `758ca96` 构建的签名 `VMIA.app` 中，用 Alpine ARM64 的 Audacity 3.7.3 复测这两项。Audacity 经 ALSA 的 PulseAudio 插件把原有音轨播到 Mac 内建扬声器，并用内建麦克风叠录到第二轨。宿主虚拟拔插两路音频后，同一个 Audacity 进程继续播录，无需重启，两条 PulseAudio 流 ID 保持不变。同一条导出的录音长 7.77 秒，拔掉期间有约 2.25 秒静音，挂回后重新录到 697 Hz 测试音。测试将 Audacity 的可写项目暂存目录设在 guest home，启动直接使用签名包内的 worker 和 Alpine rootfs，不复制、不解压。

Windows x64 的 CrossOver `devices.audio-hotplug` 用同一个 Alpine GStreamer 进程同时播录。宿主执行 `audio-detach` 后，WinMM 录放字节计数保持不变，播放数据被丢弃，录音持续收到静音。执行 `audio-attach` 后，WinMM 两路计数继续增长，录音再次收到非静音数据，GStreamer PID 和两条 PulseAudio 流的 ID 保持一致。测试入口见 [Windows 音频虚拟拔插](../../runtime/README.md#host-audio-on-windows-x86-64)。

`devices.audio-device-switch` 在同一路径上列出可用的 Windows 端点，用端点 ID 分别把 GStreamer 的输出切到非默认扬声器、输入切到非默认麦克风。用例检查错误 ID 被拒绝，切换后 WinMM 录放计数继续增长，录音收到新的非静音数据，进程和 PulseAudio 流 ID 保持一致。

`devices.camera-hotplug-audio-duplex` 在同一个使用共享 Darwin worker 的签名 `VMIA.app` 实例里，保持 GStreamer 播放和录制 Mac 内建麦克风，同时从宿主虚拟拔插摄像头。实测检查 eudev 事件、新 V4L2 帧和旧描述符失效，并核对 GStreamer 进程及两条 PulseAudio 流 ID 保持不变。两路 Core Audio 的帧计数在每一步都继续增加，重插后采集到了新的非静音数据。启动直接使用包内 worker 和 rootfs。

Windows x64 的 CrossOver 栏记录共享 Windows worker 的验证。`devices.audio-duplex` 使用 Alpine 原版 `paplay` 和 `parec`，核对 WinMM 完成播放和 guest 实际收到的非静音麦克风数据。`devices.camera-hotplug-pcm-duplex` 使用同一 Linux 进程里的 V4L2 和 PCM 探针，验证拔插时录放继续、guest 收到内核设备事件，重插后新描述符出帧且旧描述符保持失效。`devices.camera-hotplug-audio-duplex` 使用同一实例里的 Alpine GStreamer PulseAudio 播录管线和 V4L2 探针。摄像头拔插前、拔掉后和重插后都收到新的非静音录音，GStreamer 的 PID 保持一致。测试使用无 GUI 的 CrossOver worker，launcher 和 worker 都从原 EXE 路径运行，Alpine rootfs 直接从独立 pack 映射。回归命令见 [Windows 音频说明](../../runtime/README.md#host-audio-on-windows-x86-64)。

## Apple Silicon 双架构回归

`sh tests/elf-runtime/macos_arch_smoke.sh` 在同一台 Mac 上运行 Linux arm64 和 amd64 ELF 用例。arm64 使用原生 Darwin worker，amd64 通过 Rosetta 执行 Darwin x86-64 worker。两组测试分别报告结果。需要 Xcode、Rosetta 和 ELF LLD。脚本会尝试使用 Rust 工具链里的 LLD，也可通过 `VMIA_ELF_LD` 指定。

`signal.cross-process-thread` 检查同进程和跨进程的线程定向信号、无效目标以及回收后的线程 ID。`fs.directory-cookies` 在多批目录项之间前后定位，检查小缓冲区读取、`dup` 共享偏移、目录末尾和回绕。

`fd.pipe-wake` 用父子进程复现 wineserver 的请求和回复模式。服务端用 epoll 等请求，客户端阻塞读取回复。用例也检查关闭原登记 FD 后仍能通过其副本读取、写端关闭后的 EOF，以及其他线程添加已可读的管道时能唤醒 epoll。

`fd.pipe-signal` 检查定向信号打断阻塞的管道读取。普通 handler 让 `read` 返回 `EINTR`，使用 `SA_RESTART` 的 handler 让读取继续等待数据。Rosetta 的宿主调用在入口检查待处理信号，并处理最后一次检查到执行宿主系统调用之间的中断。

Rosetta 的基线可用 `--wine-rootfs /path/to/alpine-x64` 加跑 `wine.cmd` 和 `wine.eventlog`。两项各自从空 Wine 前缀启动。`wine.cmd` 校验 `wine64 cmd.exe /c ver` 的版本输出并记录耗时。`wine.eventlog` 校验服务启动应答和 `RUNNING` 状态。

Wine 9.17 的冷启动采样可给 `./vmia run` 加 `-e WINEDEBUG=+timestamp,+wineboot,+setupapi,+service,+process`。用 `DefaultInstall` 入口到下一次 `Wow64Install` 启动的间隔计量安装阶段，用首尾 `install_fake_dll` 日志计量 DLL 子阶段。一次优化前采样中，两段分别为 16.84 秒和 7.17 秒。安装进程在对应窗口内累计花了 9.14 秒和 3.26 秒读取 wineserver 管道，普通文件的慢读取分别约 0.41 秒和 0.32 秒。

按批保存目录位置后，两轮采样中 `DefaultInstall` 的 `getdents64` 累计耗时为 0.44–0.51 秒，优化前为 0.77–0.81 秒。同机重复枚举镜像的 Wine DLL 目录，三轮中位耗时从 2.11 秒降到 1.12 秒。完整冷启动仍有明显波动，两轮优化后跟踪耗时为 23.42 秒和 48.74 秒，其中安装进程累计读取 wineserver 管道 6.77 秒和 14.69 秒。

管道与 epoll 改动后，在同一台 Mac 上用 Linux x86-64 ELF 交替跑五轮，每轮发送 60,000 个 64 字节请求并等待回复，往返中位耗时从 105.21 微秒降到 68.88 微秒。一次 Wine 冷启动采样中，`DefaultInstall` 期间的 68,250 次 wineserver epoll 等待有 48,421 次直接使用了宿主等待返回的就绪结果。无跟踪的完整冷启动对照组耗时 35.52、47.17、36.26 秒，修复后为 36.03、37.58、25.47 秒。

用相同镜像补采了四轮阶段时间，完整启动耗时 20.47–25.53 秒，`DefaultInstall` 耗时 11.08–14.82 秒。最快和最慢轮中，`DefaultInstall` 占了 5.06 秒差值中的 3.74 秒。DLL 生成、DLL 注册和注册表初始化贡献了大部分差值。原先 25.47 秒和 37.58 秒的记录只有总耗时。

修复宿主调用的中断窗口后，三轮无 Wine 跟踪的空前缀运行均成功，耗时 121.05、30.80 和 45.84 秒。第一轮的宿主侧日志时间戳在 `DefaultInstall` 前半段显示了约 41 秒的间隔，完整启动仍有长尾。单次信号回归另用测试构建扩大了宿主调用入口和最后一次中断检查后的窗口，分别复现并验证了两处漏中断。

121.05 秒一轮只留下前半段的首尾日志。随后两轮同时采集 Wine 日志和管道请求，启动耗时 112.21 秒和 46.84 秒。仅开启 Wine 安装日志的一轮耗时 133.83 秒。前半段从无窗口驱动的日志到加载 `cryptdlg.dll`，实测如下（单位为秒）。

| 阶段 | 112.21 秒一轮 | 46.84 秒一轮 | 133.83 秒一轮 |
| --- | ---: | ---: | ---: |
| 无窗口驱动日志到 `DefaultInstall` 入口 | 0.036 | 0.028 | 0.042 |
| `DefaultInstall` 入口到首个 DLL | 4.893 | 2.186 | 4.707 |
| 首尾 DLL 生成与嵌入资源注册 | 23.695 | 9.562 | 39.660 |
| 最后一个 DLL 到 `RegisterDlls` | 2.333 | 1.140 | 5.155 |
| `RegisterDlls` 到加载 `cryptdlg.dll` | 4.116 | 1.174 | 10.090 |
| 前半段合计 | 35.073 | 14.090 | 59.654 |

三轮都生成了 701 个文件。前两轮的 DLL 循环分别完成 31,002 和 31,003 次 wineserver 请求，累计读取回复 13.24 和 4.62 秒。112.21 秒一轮中 `set_key_value`、`create_key`、`close_handle` 三类请求合计等回复 10.63 秒。最长的单次 `set_key_value` 用了 406 毫秒，几乎都在 wineserver 读到请求之前，服务端开始写回复到客户端读完约 26 微秒。`kernelbase.dll` 注册到下个文件的 2.84 秒内完成了 3,511 次请求。此次采样未复现漏唤醒或 Wine 安装超时。

133.83 秒一轮的 DLL 循环始终有文件生成，每五秒处理 36–175 个文件。`shell32.dll` 调用 `DllRegisterServer` 到下一条安装日志间隔 6.626 秒。前两轮同一注册步骤分别用了 2.048 和 0.717 秒，完成了 2,584 和 2,590 次请求，其中约七成是创建注册表键、写入值和关闭句柄。

用相同的 Rosetta 参数额外选 `--case wine.defaultinstall`，可从空前缀检查 `DefaultInstall`、DLL 生成、`RegisterDlls` 和 `cryptdlg.dll` 注册按顺序出现，同时验证 `cmd.exe /c ver` 正常输出。用例用 Wine 时间戳记录分段耗时，外层保护为带跟踪的长尾留出 240 秒。常规冷启动回归仍使用 150 秒的保护。

回归实测完整启动 101.3 秒，从 `DefaultInstall` 入口到调用 `cryptdlg.dll` 的 `DllRegisterServer` 用了 44.584 秒。其间生成 701 个文件的循环占 31.652 秒。

同一镜像在三轮无跟踪的 `./vmia run --platform linux/amd64` 中，每轮从空前缀执行 `wine64 cmd.exe /c ver`，均返回 `Microsoft Windows 10.0.19043`，耗时分别为 61.14、40.25 和 46.28 秒。

同一提交的 EventLog 回归在整批运行中触发了 150 秒的外层保护。单独用空前缀复跑在 39.4 秒内通过，EventLog 在 0.427 秒内应答并达到 `RUNNING`。基线采用复跑结果。

## 共享 Go 回归

`app.go-preempt` 检查默认异步抢占和 GC 回溯。`app.go-stress` 直接构建应用矩阵里的 `tests/apps/guest/stress.go`，保留对线程、定时器、GC 和 1,600 次 HTTP 回环请求的验证。两个用例共用静态 PIE 构建、`GOMAXPROCS=2` 和预期输出。结果记录 ELF 的 SHA-256，方便用同一份产物做 Linux 对照。

```sh
# Linux 跑同架构的原生 ELF，Apple Silicon 跑 macOS ARM64 worker。
sh runtime/tools/check_build.sh --only U work/go-regression

# 配置 CrossOver 后，Mac 再用 Windows x64 engine-test 跑共享用例。
VMIA_CROSSOVER_BOTTLE="$bottle" sh runtime/tools/check_build.sh --only U work/go-regression
```

需要 Go、Zig 和 Python 3。`ZIG` 和 `VMIA_CROSSOVER_WINE` 可指定工具路径。每个后端在输出目录的 `U/` 下生成 JSON。需要在另一台机器重放完全相同的 ELF 时，复制 `U/fixtures`，然后传入 `suite.py --go-fixtures DIR --case app.go-preempt --case app.go-stress` 和相应的 `--backend` 参数。

`runtime` 工作流自动跑 Linux 和 Apple Silicon macOS。配置了仓库变量 `VMIA_CROSSOVER_BOTTLE` 和带 `vmia-crossover` 标签的自托管 Apple Silicon runner 后，手动触发同一工作流会增加 CrossOver 的 Windows 验证。

## 从 gVisor 和 LiteBox 借什么

- **gVisor 的 Linux ABI 对照。** 同一个用例先在同架构的原生 Linux 上运行，再在各宿主的运行时上执行。比较退出码、输出字节、返回值和 `errno`，也检查失败调用有没有改变状态。页大小和内核版本跟测试结果一起记录。优先借鉴 `mmap`、`execve`、信号和 `futex` 的用例语义，再选取项目当前能跑的小用例。 [gVisor syscall suite](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/test/syscalls/README.md) · [gVisor mmap 用例](https://github.com/google/gvisor/blob/5b3efba64e90f2845228f40020347220c527f9e8/test/syscalls/linux/mmap.cc)
- **LiteBox 的小 ELF 和真实 rootfs。** 用小程序精确覆盖 loader、动态链接、线程和 `execve`。另外跑 rootfs 里的现成二进制，抓住实际 libc 和工具链才有的行为。改写器可以用反汇编或结构断言检查跳转和重定位，但最终仍要执行，用测试值和输出判正确。 [LiteBox Linux runner 用例](https://github.com/microsoft/litebox/tree/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd/litebox_runner_linux_userland/tests) · [LiteBox 改写器测试](https://github.com/microsoft/litebox/blob/c6be2d66b53ea89e12b596cff4f09a1cdd5633bd/litebox_syscall_rewriter/tests/snapshot_tests.rs)

macOS ARM64 的宿主隔离有两组对照。原生探针能打开测试刚建的宿主文件，以 worker 的同一组 entitlement 签名后，打开同一文件必须得到 App Sandbox 的权限错误。来宾 ELF 执行同一条 Darwin 指令时，必须收到 ARM64 翻译器拒绝指令的明确诊断和 `SIGILL`。FD 对照先确认宿主可读，再由运行时的 `worker_spawn` 启动同一个原生探针，确认未列入继承清单的 FD 在子进程中返回 `EBADF`。正常运行的来宾也必须通过 Linux `read` 得到 `EBADF`。两组结果归入基线的「宿主隔离」。

## 运行 gVisor 上游测试

`gvisor.common` 直接编译清单指定的上游测试文件，链接 GoogleTest、GoogleMock 和 musl，生成 ARM64 与 x86-64 Linux 静态 PIE。适配头提供这批用例用到的 syscall 返回值和 `errno` 匹配器。测试入口检查清单里的每个名称都通过，并把上游提交和 ELF 摘要写入报告。目前覆盖未知 syscall、`brk` 失败语义、`clock_getres`、`getrandom`、`sched_yield` 和 `sigaction` 参数检查。 [用例清单](gvisor/common.json) · [上游测试源码](https://github.com/google/gvisor/tree/5b3efba64e90f2845228f40020347220c527f9e8/test/syscalls/linux)

```sh
python3 tests/elf-runtime/gvisor/build.py work/gvisor-common \
  --gvisor-dir "$gvisor" --googletest-dir "$googletest" --zig "$zig"

python3 tests/elf-runtime/suite.py --backend macos-runtime --case gvisor.common \
  --gvisor-elf work/gvisor-common/gvisor-common-aarch64.elf

python3 tests/windows/fixtures.py work/gvisor-common/windows --zig "$zig" --engine-test
python3 tests/elf-runtime/suite.py --backend windows-runtime --case gvisor.common \
  --windows-dir work/gvisor-common/windows --gvisor-elf work/gvisor-common/gvisor-common-x86_64.elf \
  --crossover-wine "$wine" --crossover-bottle "$bottle"
```

Windows 构建命令需要 Zig 和 `ld.lld`。在同架构 Linux 上用 `--backend linux-native --case gvisor.common --gvisor-elf …` 执行同一个 ELF。`loader.vdso`、`fd.epoll-eventfd-*`、线程和生成代码的用例同时覆盖现有后端里的路径。

## 官方安装脚本端到端回归

`net.udp-arm64` 在 IPv4 和 IPv6 回环上检查连接和无连接 UDP、来源地址、截断、窥视、零长度报文和非阻塞返回。 `app.claude-install-arm64` 另走真实公网。它让客机解析下载域名，用带 CA 校验的原版 Alpine curl 获取官方脚本，再让原版 Bash 执行安装。在宿主侧核对已安装 ELF 的大小和 SHA-256，最后重启实例并通过客机启动器运行 `--version`。测试使用临时的可写 `$HOME`。

准备 Alpine 3.21.3 ARM64 rootfs，加入 Bash、curl 和 CA 证书。可安装 zstd 以覆盖官方脚本的压缩下载分支。这些工具仍在客机中执行。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --rootfs "$rootfs" \
  --case net.udp-arm64 --case app.claude-install-arm64 \
  --json install-results.json
```

安装用例默认从 macOS 的 `/etc/resolv.conf` 配置客机解析器，也接受 `--dns-config`。版本随着官方发布通道变化，报告记录实际版本、脚本哈希和已安装 ELF 的哈希。

## 桌面 DNS 缓存回归

`net.dns-cache` 通过桌面 VMIA 的 Alpine shell 发出 UDP 和 TCP DNS 查询，使用本机的 SOCKS5 和带临时 CA 的 DoH 服务记录请求次数。用例验证实例隔离、TTL 递减与过期、`SERVFAIL` 后重试，以及断开代理后未过期的缓存仍可用、未命中时返回 `SERVFAIL`。DoH 夹具只监听回环地址，运行需要 Python 3 和 `openssl`。

使用带 DoH 支持的桌面构建。macOS 需要 ARM64 Alpine tar，Linux 与 Windows 使用内嵌了对应架构 Alpine rootfs 的单文件构建。构建参数见 [桌面 SOCKS5 出口](../../README.md#instance-socks5-egress)。

```sh
# macOS ARM64
python3 tests/elf-runtime/suite.py --backend desktop-runtime --case net.dns-cache \
  --desktop-vmia "$vmia_mac" --desktop-rootfs "$alpine_arm64_tar" --json dns-macos.json

# Linux ARM64 VMIA worker
python3 tests/elf-runtime/suite.py --backend desktop-runtime --case net.dns-cache \
  --desktop-vmia "$vmia_linux" --json dns-linux.json

# Windows x64 via CrossOver, on Apple Silicon macOS
python3 tests/elf-runtime/suite.py --backend desktop-runtime --case net.dns-cache \
  --desktop-vmia "$vmia_exe" --crossover-wine "$wine" --crossover-bottle "$bottle" \
  --json dns-windows-crossover.json
```

用 `baseline.py --record` 导入报告。上述三份报告分别归入 `macos-arm64`、`linux-worker-aarch64` 和 `windows-crossover`。Windows 报告的 `windows_runner` 为 `CrossOver desktop`。

## Mac 桌面快照回归

在有图形登录会话的 Apple Silicon Mac 上，使用包含共享 Darwin worker、Qt Wayland 和 eudev 的签名 `VMIA.app`，以及 [在 Alpine ARM64 编译的 Qt 探针](../gui/e2e/README.md#eudev-camera-hotplug)。回归入口会编译 macOS 窗口检查工具，读取窗口标题需要给启动终端授予屏幕录制权限。

```sh
python3 tests/elf-runtime/suite.py --backend desktop-runtime \
  --case desktop.checkpoint --case desktop.checkpoint-rollback \
  --desktop-checkpoint-bundle "$vmia_app" --desktop-checkpoint-fixture "$camera_probe" \
  --json work/regression-reports/macos-desktop-checkpoint.json
```

两项可独立运行，报告都归入 `macos-arm64`，使用上面的基线合并流程。用例用模拟 USB 摄像头和实际的 Cocoa 窗口检查 Wayland 恢复，通过客机 Qt 事件循环触发按钮并验证内存中的计数。每次启动都检查 worker 和 rootfs 使用签名包内路径，且本地运行时缓存为空。实物摄像头和宿主鼠标输入另测。

## Claude Code 交互启动基准

`claude_startup.py` 为每次启动创建同等大小的空项目、独立配置和同尺寸 PTY。计时从启动进程开始，分别记首个输出、提示符和界面回显未提交的测试文字。测试凭据只指向回环端点。对照两份同版本的原版二进制，客机一侧用 macOS worker。

```sh
python3 tests/elf-runtime/claude_startup.py --mode native --mode dbt \
  --native "$claude_darwin" --guest "$claude_linux" --rootfs "$rootfs" \
  --launcher "$build/vmia" --json startup.json
```

`dbt` 模式在 macOS worker 里运行客机程序（固定地址的 Claude Code 走影子引擎）。

加上 `--cpu-time` 可以在首次输入回显后记录 Claude 主进程或客机主 worker 的累计 CPU 时间。子进程单独消耗的 CPU 时间不计入该字段。

## 固定地址 ELF 与原版 Claude Code

`loader.fixed-arm64` 检查 `ET_EXEC` 的绝对指针、`AT_ENTRY`、低地址 syscall 缓冲区以及 `mprotect` 后的写入故障。macOS 用例同时验证宿主 SVC 指令被拦截，并检查 worker 的 App Sandbox 签名。 `app.claude-version-arm64` 校验官方 Linux ARM64 musl ELF 的 SHA-256，运行 `--version`，要求 stdout 精确匹配版本、stderr 为空且退出状态为 0。 [固定 ELF 源码](fixtures/fixed_exec_aarch64.S)

固定地址 ELF 在 macOS worker 里走影子引擎。 `$claude` 指向官方 Claude Code 2.1.334 的 Linux ARM64 musl 可执行文件。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --rootfs "$rootfs" \
  --claude-elf "$claude" \
  --case loader.fixed-arm64 --case app.claude-version-arm64
```

原生 ARM64 Linux 用 `--backend linux-native --linux-chroot` 运行同样的版本用例。两个后端可用 `--fixed-elf` 指定同一份固定地址测试 ELF，报告记录每个 ELF 的摘要。

## 可写挂载与安装回归

`vfs.install` 用同一个 ARM64 musl PIE 跑安装进程和观察进程。用例验证目录改名后旧 FD 和 cwd 仍可用、`/proc/self/fd/N` 返回客机路径、旧打开文件在原子替换后保持可读，以及新实例重新执行持久化安装。每个实例的 `/tmp` 单独验证。 [测试 ELF 源码](fixtures/vfs_install.c)

在 Alpine 3.21.3 ARM64 中安装 `gcc` 和 `musl-dev`，然后编译测试 ELF。

```sh
gcc -std=c11 -O2 -Wall -Wextra -Werror -fPIE -pie -ffixed-x18 \
  -Wl,-z,max-page-size=16384 tests/elf-runtime/fixtures/vfs_install.c -o vfs_install.elf
```

在 macOS 上用匹配的 Alpine rootfs 运行。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --rootfs "$rootfs" \
  --vfs-elf vfs_install.elf --case vfs.install
```

## 已接入测试入口的用例

| ID | 通过条件 | 运行环境 |
| --- | --- | --- |
| `loader.static-entry`、`loader.static-pie` | 无解释器的静态 ELF 直接进入 `_start`。检查初始栈、`AT_ENTRY`、`AT_PAGESZ`、BSS、`EFAULT` 和 `ENOSYS`。参数 `ok` 时检查输出和退出码 23，错误参数返回 71 | ARM64 Linux 原生对照。PIE 同时接入新版 macOS worker |
| `loader.vdso` | 从 `AT_SYSINFO_EHDR` 定位 ELF，按 Linux 符号版本解析 vDSO，校验时钟、分辨率、非法 clock ID，以及与原始 syscall 的时间范围一致性。x86-64 额外检查 `__vdso_time` | macOS ARM64 worker、macOS Rosetta smoke、Windows x86-64 worker（含 CrossOver）和 Linux 原生对照 |
| `net.tcp-http` | 在 IPv4 和 IPv6 回环上交换 HTTP，检查阻塞与非阻塞连接、拒绝连接、`SO_ERROR` 读取后清除、FD 标志、`epoll` 和双向半关闭 | macOS、CrossOver Windows 执行引擎和 Linux 原生对照 |
| `net.dns-cache` | 同一实例的 UDP 和 TCP 查询只触发一次 DoH。不同实例独立查询，TTL 到期重查，`SERVFAIL` 不入缓存。断代理后未命中返回 `SERVFAIL` | macOS ARM64、Linux ARM64 worker（容器）、Windows x64 · CrossOver，均通过 |
| `desktop.checkpoint` | 拔下模拟摄像头后保存 core 快照，原进程树完全退出。冷恢复后原 Qt 应用重连 Wayland，Cocoa 窗口可见，内存计数接续。重插后原 libudev 订阅收到事件，新 V4L2 设备出帧，旧 FD 仍返回 `ENODEV` | macOS ARM64 ✅ |
| `desktop.checkpoint-rollback` | 模拟摄像头拔下后，故意占用快照目标。保存失败保留目标文件和原桌面，eudevd 恢复，Qt 内存计数继续递增，释放目标后重试保存成功 | macOS ARM64 ✅ |
| `node.http-aarch64`、`node.http-x86-64` | 原版 Alpine Node 监听回环地址的临时端口，使用自身 HTTP 客户端校验状态码、头和正文 `42`，再关闭服务器并以状态 0 退出 | ARM64 macOS 与 Linux，x86-64 CrossOver Windows 执行引擎 |
| `python.eval`、`python.script`、`python.stdlib` | 原版 Alpine CPython 求值、按文件路径执行、从 stdin 执行并检查标准库、原生扩展和线程 | macOS、CrossOver Windows 执行引擎和 Linux 对照 |
| `cli.rg` | 两线程递归搜索、glob、行号、PCRE2 与文件映射、无匹配退出码 | macOS、CrossOver Windows 执行引擎和 Linux 对照 |
| `cli.vim`、`cli.tmux-version` | Vim 在 Ex 模式下读取文件、替换缓冲区内容并打印。tmux 打印版本并正常退出 | 同上 |
| `cli.tmux-session` | 创建后台会话、分屏、列出两个窗格、截取各自的输出并关闭服务端 | macOS 实例和 Linux 原生对照 |
| `instance.unix` | 实例隔离、Unix peer 凭据、文件描述符传递、PTY 和 `ppoll`、会话与前台组、退出后的资源寿命 | macOS 实例和 Linux 原生对照 |
| `vfs.install` | musl ELF 用目录 FD 创建和发布可执行文件。并发 worker 保留旧文件引用并执行新版本，重启后可从同一个 home 再执行。覆盖长路径、只读挂载和跨挂载 `EXDEV` | macOS 实例，Alpine ARM64 Linux 原生对照 |
| `loader.static-pie-x86-64` | 检查初始栈、数据和 BSS、页大小、指令内立即数、Linux errno 与 x86-64 syscall 寄存器。覆盖 FD 复制、关闭和 close-on-exec 标记，以及空字符串和 UTF-8 参数 | Windows worker 与 x86-64 原生 Linux 对照 |
| `process.exec-x86-64` | 新 ELF 收到 argv 和 envp，PID 不变，保留普通 FD 并关闭 `FD_CLOEXEC`。缺路径、坏参数指针、无效 ELF 时，原映像和 FD 继续可用 | Windows worker 与 x86-64 原生 Linux 对照 |
| `process.fork-x86-64` | 子进程解引用 fork 前保存在栈上的绝对指针，改写私有页和共享页。父进程等待子进程后检查私有页、共享页和连续的文件读取偏移 | x86-64 Linux 对照，Windows `fork` 待接 |
| `memory.red-zone-x86-64` | 在 `RSP-128` 到 `RSP-8` 的 16 个槽写入哨兵，分别在 `getpid` 和 `fs:` 读取后检查每个槽。失败会报告陷出类型和最早损坏的偏移 | x86-64 Linux 对照和 Windows worker |
| `rewrite.generated-code-x86-64` | 匿名页从 RW 切为 RX，执行得到 41。改写并重新发布得到 42。相邻页撤销权限后丢弃，恢复读写时读到零，并保留原有的执行页 | x86-64 Linux 和 Windows worker |
| `fd.epoll-eventfd-x86-64` | 跨线程唤醒、超时、管道可读和关闭、FD 复用，以及 eventfd 的计数和阻塞语义 | x86-64 Linux 和 Windows worker |
| `node.version-x86-64`、`node.eval-x86-64`、`node.v8-jit-x86-64` | 原版 Alpine Node 版本号、默认模式求值退出、TurboFan 优化日志、Wasm 返回 42，以及 JIT 和 jitless 热循环计时 | 带 `--nodejs` 配置和 x86-64 rootfs 的 Windows worker |
| `rewrite.elf-jit-alias-aarch64` | AArch64 Linux ELF 用 `memfd_create`、`dup` 和 `mmap` 建立 RW/RX 别名。检查 1、2 和跨 4 KiB 边界的 8 字节存储、经 RX 别名看到的代码更新及 RX 写保护 | macOS worker（影子引擎），ARM64 Linux 对照 |
| `rewrite.elf-jit-inflight-aarch64` | ELF 的 `clone` 子线程卡在版本 41，父线程先改写并执行 42，子线程随后仍返回 41。继续交替改写 600 个版本 | macOS worker（影子引擎） |
| `thread.tls-x86-64` | 通过 `ARCH_SET_FS` 切换 TLS 块，检查 `ARCH_GET_FS`、正负偏移和 `fs:` 读写 | Windows worker 和 Linux x86-64 对照 |
| `thread.clone-tls-x86-64` | 两个线程分别保存 TLS，检查 `CLONE_SETTLS` 和父子 TID 写入。私有 futex 只接受对应模式的唤醒，线程退出清 TID 后唤醒非私有等待 | Windows worker 和 Linux x86-64 对照 |
| `core.fd-table` | 验证同一打开文件描述的多个 FD、独立的 `CLOEXEC`、保留引用时复用 FD 编号，以及最后一份引用释放后关闭资源 | macOS ARM64、Linux ARM64 原生对照（容器），均通过 |
| `loader.musl` | 原版 Alpine PIE BusyBox 经过 musl 启动，`uname -m` 输出客机架构 | Linux 对照、macOS App Sandbox、Windows worker |
| `loader.interpreter-handle-x86-64` | 缺解释器句柄、客机路径不匹配、错误的已知 ELF 当作解释器，均在执行客机代码前拒绝 | Windows worker |
| `io.wc` | 从标准输入读取两行，输出字节精确为 `2\n` | 同上 |
| `io.sha256` | 对 `abc` 的摘要与独立实现一致 | 同上 |
| `io.sha256-large` | 对固定的 16 MiB 输入，退出码为零且摘要逐字节匹配。覆盖进程静默算错的回归 | 同上 |
| `isolation.raw-open` | 原生探针能打开宿主文件，App Sandbox 对照返回 `EPERM` 或 `EACCES`，ARM64 翻译器拦截来宾中的宿主调用 | macOS ARM64 worker |
| `isolation.inherited-fd` | 原生进程能读取传入的 FD 9，经 `worker_spawn` 启动的原生对照和执行 Linux `read` 的来宾均返回 `EBADF` | macOS ARM64 worker |
| `isolation.windows-appcontainer` | 同一个 Win32 文件打开调用在普通进程成功，在 AppContainer worker 返回拒绝。直接启动 worker 时检查 AppContainer 令牌 | Windows worker |
| `rootfs.release`、`rootfs.shell`、`rootfs.pipe` | 使用原版 Alpine BusyBox 读取发行号、从 shell 的 stdin 运行脚本和外部命令，验证管道的输出 | 新版 macOS worker 和 Linux chroot 对照 |
| `rootfs.fd-exec` | shell 打开 FD 3，两次启动原版 `cat` 并从同一个 FD 重定向。第一个子进程读到发行号，第二个读到 EOF | 同上 |
| `rootfs.directory`、`rootfs.exit-status` | 在子目录读取相对路径，两次列根目录结果一致，子进程和嵌套 shell 的退出码正确 | 同上 |
| `rootfs.broker-boundary`、`rootfs.missing-interpreter` | 根内绝对软链能解析，越界软链和 `..` 读不到宿主标记，写入失败且原文件未变。BusyBox 能启动，移除 `PT_INTERP` 指定的解释器文件后启动失败 | macOS ARM64 worker |
| `rootfs.mounts` | 只读根上加 `--upper`、两个 `-v`（一个 `:ro`）和 `-w`：工作目录是 `-v` 的目录，改根的文件和删除都落在上层而下层不变，`:ro` 的卷写不进，`/tmp` 可写，第二次运行仍看到上层的改动 | macOS ARM64 worker |
| `loader.dlopen`、`memory.shared-alias` | 晚加载的 `.so` 返回 `41`、`42`，共享映射互相可见、私有写入彼此隔离 | Linux 原生对照 |
| `memory.subpage-protection` | 同一条写指令能写普通页和 16 KiB 范围内可写的 4 KiB 子页，写相邻只读子页时得到 `SIGSEGV`、`SEGV_ACCERR` 和准确的 `si_addr` | Linux 原生对照，要求 4 KiB 客机页 |
| `memory.revoke-across-threads`、`memory.remap-across-threads` | 写线程继续执行客机代码，另一线程撤销写权限或在原地址换一份映射。写线程随后观测到新权限或新内存内容 | Linux 原生对照 |
| `thread.pthread-tls-join` | 四个 pthread 各自保持 TLS 和虚拟 `x18`，共享计数正确，四个线程均可 `join` | Linux 对照和 macOS App Sandbox |
| `thread.clone-set-clear-tid` | 校验父子双方的 TID 写入，确认非私有 futex 等待者已进入 TID 字的队列，再验证子线程退出会清零并唤醒等待者 | 同上。ARM64 两条基线路径还会运行同一份静态 ELF |
| `thread.futex-value-mismatch`、`thread.futex-timeout` | 值不匹配时得到 `EAGAIN`，无唤醒的等待得到 `ETIMEDOUT` | 同上 |
| `thread.futex-wake-blocked`、`thread.futex-wait-wake-race` | 观测到一次 `WAKE` 返回 1，再以 128 轮竞争检查等待和唤醒是否丢事件 | 同上 |
| `signal.targeted-pending` | 只在目标 TID 排队。同一普通信号合并，`sigtimedwait` 返回正确的发送者信息。不存在的 TID 或错误线程组返回 `ESRCH` | 同上 |
| `signal.targeted-handler` | 定向信号打断纯计算循环。ARM64 校验 `x18` 恢复，x86-64 用备用信号栈校验原栈下方的哨兵 | Linux 对照、Windows x86-64 |
| `app.go-preempt`、`app.go-stress` | Go 异步抢占、协程栈回溯和完整的并发 HTTP 回环负载 | Linux 对照、macOS ARM64、Windows x86-64（CrossOver） |
| `signal.futex-eintr` | 普通定向处理器中断私有 futex 等待，并向客机返回 `EINTR` | 同上 |

### 运行

Windows 入口需要预先构建。原生 Linux 可通过 `--static-x86-elf` 传入同一个 ELF，测试结果记录 SHA-256。

```powershell
python tests/windows/fixtures.py work/windows-runtime
python tests/elf-runtime/suite.py --backend windows-runtime --windows-dir work/windows-runtime
```

在 macOS 上给测试入口传入 `--crossover-wine` 和 `--crossover-bottle`，即可运行同一批 Windows 执行引擎用例。构建时加 `--engine-test`，bottle 保留映射到宿主根目录的 `Z:` 盘。AppContainer 隔离用例由普通 launcher 在 Windows 上执行。

现有的 Windows `--go-preempt` 构建选项和 `app.go-preempt-x86-64` 用例名仍可用于运行同一个抢占用例。

`--case loader.vdso` 可以单独跑 vDSO。`--vdso-elf` 可将同一个预编译的 ELF 用于 macOS worker 和 Linux 对照，报告会记录其 SHA-256。

用 `--case net.tcp-http` 跑原始 socket ABI。Mac 和 Linux 可以用 `--tcp-elf` 复用同一个预编译 ELF。加上各架构的 `node.http-*` 用例可跑原版 Node，需要装有 Node 的对应 Alpine rootfs，Windows 构建需要 `--nodejs`。各平台默认直接出网，不用另加参数。

新版框架的测试入口会在 `/private/tmp` 构建并签名 worker。Mac 需要 Xcode Command Line Tools 和提供 `rust-lld` 的 Rust 工具链来编译测试 ELF。用 `--static-elf` 在 Linux 和 Mac 传入同一个 PIE，结果记录 ELF 的 SHA-256。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --control-dir work
```

加入 `--rootfs` 会用 Alpine 3.21.3 AArch64 的原版 BusyBox 和 musl 跑 shell、管道和根目录用例。原生 Linux 可以在有 `chroot` 权限的测试环境里加 `--linux-chroot`，使用同一份解包目录对照。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --control-dir work \
  --rootfs work/mac-linux-smoke/arm64-rootfs
python3 tests/elf-runtime/suite.py --backend linux-native --linux-chroot \
  --rootfs /path/to/alpine-rootfs --thread-fixtures /path/to/matching-musl-fixtures
```

Python 3.9 或更新。早先的 `macos-poc` 适配器和它使用的原型已归档到 [archive/macos-native-poc](../../archive/macos-native-poc/README.md)。

在 Linux 上用原生 C 编译器构建并跑独立夹具。加入同架构 Alpine rootfs 后，还会跑 BusyBox 对照。

```sh
python3 suite.py --backend linux-native --repeat 3
python3 suite.py --backend linux-native --rootfs /path/to/alpine-rootfs
```

Linux 对照以 rootfs 中指定的 `ld.so` 直接启动 BusyBox。当前对照用例只使用标准输入和输出。扩展到路径、`execve` 和多进程语义时，Linux 对照应在和客机一致的文件布局里运行。

用 `--list` 查看后端覆盖。用 `--case CASE_ID` 选单项，可以重复指定。每次运行的退出状态分别为 `0`（全部通过）、`1`（用例失败）、`2`（配置或前置条件错误）。JSON 保留每轮用例结果、宿主系统、页大小和客机架构。

macOS 26.0.1 ARM64 的 15 项用例各跑 10 轮，共通过 150/150。三项定向信号用例额外各跑 50 轮，同样通过 150/150。ARM64 Linux 使用相同的 ELF 和 musl 跑过线程和信号对照。`dlopen` 和共享文件映射仍只接入 Linux 对照。定向信号的覆盖和限制见 [多线程实现与验收](THREADING.md)。

## 先补用例，再扩实现

| 顺序 | 用例 | 要断言的行为 | 当前进度 |
| --- | --- | --- | --- |
| 1 | `loader.static-entry`、`loader.static-pie` | 无 `PT_INTERP` 的 ELF 从自己的入口启动。输入 `ok` 时输出 `static entry ok` 并返回 `23`。错误参数、非零 `BSS` 和写失败使用不同退出码 | 静态 PIE 已接入新版 macOS worker。固定地址变体目前由 ARM64 Linux 提供对照 |
| 2 | `loader.musl`、`rootfs.missing-interpreter` | 从客机 rootfs 解析 BusyBox 的 `PT_INTERP`。解释器齐全时进入 musl，缺失时报告装载失败 | 已接 Alpine 的原版解释器，通用动态映像待接入 |
| 3 | `loader.dlopen` | 启动后首次装载独立 `.so`，`dlsym` 找到函数，调用两次读写 `.data` 得到 `41` 和 `42`。另做带 `x18` 的 ARM64 变体，确认晚加载也走改写 | 已接 Linux 对照，待接 ELF runner |
| 4 | `memory.shared-alias` | 同一文件两个 `MAP_SHARED` 映射互相可见，`MAP_PRIVATE` 私写后独立，关闭 FD 后映射仍可用 | 已接 Linux 对照，待接 ELF runner |
| 5 | `memory.pages-and-permissions` | 先测同一指令访问不同子页和跨线程映射变更。随后补跨页访问、`MAP_FIXED_NOREPLACE` 的 `EEXIST` 和失败后内容不变 | 前三项已接 Linux 对照，待接 ELF runner |
| 6 | `process.fork-x86-64`、`process.exec-x86-64` | 父子返回值、私有页和共享页、共享文件偏移、退出码和 `FD_CLOEXEC` 规则 | x86-64 已有独立用例，Windows 接入静态 ELF 的 `execve` |
| 7 | `rewrite.generated-code-x86-64` | 运行时生成的代码在可执行前走对应处理路径。验证生成、改写和重复发布 | Linux 对照通过，Windows 能定位到首次发布失败 |

多线程实现顺序和后续 `clone`、TID、信号用例见 [多线程实现与验收](THREADING.md)。

### epoll 和 eventfd 跨平台对照

`fd.epoll-eventfd-aarch64` 是无 libc 的 Linux ELF。它检查另一客机线程能推进阻塞的 `epoll_pwait`、`eventfd` 读取和管道读取，也覆盖空队列超时、管道 HUP、计数器饱和和信号量读。它关闭已注册的 FD，保留一个 `dup` 引用，在相同 FD 号上注册新计数器，再验证最后一个旧引用关闭后没有旧事件。用 `--fd-events-elf` 在两个后端传入同一文件，JSON 记录 ELF 的 SHA-256。

### 运行时实例

`instance.unix` 使用一个无 libc 的 Linux ELF。测试检查同名 Unix socket 的实例隔离、peer UID/GID、跨 worker 的 `SCM_RIGHTS` 文件偏移和 `FD_CLOEXEC`、PTY slave 描述符传递、终端模式、`readv` 以及 `ppoll` 超时与唤醒。进程部分覆盖继承控制终端、新会话、切换前台组、跨会话拒绝、主端关闭后解绑和实例退出时清理后代。ARM64 用例还通过 `SA_SIGINFO` 校验自发信号的发送者、阻塞后解封、`rt_sigreturn` 恢复寄存器和信号掩码，以及 `wait4` 的信号退出状态。Linux 对照使用 `chroot`、原生 PTY 和相同的 ELF。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --case instance.unix
sudo python3 tests/elf-runtime/suite.py --backend linux-native --case instance.unix
```

用 `--instance-elf` 在两个 ARM64 后端传入同一个编译产物，JSON 报告记录其 SHA-256。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime \
  --case fd.epoll-eventfd-aarch64 --fd-events-elf "$elf" --repeat 30 --json /tmp/elf-fd-macos.json
python3 tests/elf-runtime/suite.py --backend linux-native \
  --case fd.epoll-eventfd-aarch64 --fd-events-elf "$elf" --repeat 30 --json /tmp/elf-fd-linux.json
```

省略 `--fd-events-elf` 时，测试会从共享源码构建 ELF。当前用例在签名的 macOS worker 和原生 ARM64 Linux 各通过 30 轮。 [夹具源码](fixtures/fd_events.c)

### 原版 Node/V8

Node 用例需要原版 Alpine 3.21.3 AArch64 rootfs，再装入 `nodejs-22.23.5-r0` 及依赖。两端使用相同的 `/usr/bin/node`，报告记录其 SHA-256。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --rootfs "$rootfs" \
  --case node.version-aarch64 --case node.eval-aarch64 \
  --case node.v8-jitless-aarch64 --case node.v8-jit-aarch64 --json /tmp/elf-node-macos.json
sudo python3 tests/elf-runtime/suite.py --backend linux-native --linux-chroot --rootfs "$rootfs" \
  --case node.version-aarch64 --case node.eval-aarch64 \
  --case node.v8-jitless-aarch64 --case node.v8-jit-aarch64 --repeat 3 --json /tmp/elf-node-linux.json
```

`node.version-aarch64` 检查 Node 版本。两个求值用例分别检查默认模式和 `--jitless` 的 `40+2` 输出与退出码。JIT 用例要求 TurboFan 完成优化编译、JavaScript 三个校验值一致、编译后的 Wasm 函数返回 `42`，并记录 `--jitless` 对照的耗时。四项用例通过显式的 `--case` 启用。

### Alpine Python3

在对应架构的 Alpine 3.21.3 rootfs 安装原版 `python3`。回归使用 Alpine CPython 3.12，报告记录实际运行的 ELF SHA-256。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --rootfs "$arm64_rootfs" \
  --case python.eval --case python.script --case python.stdlib
python3 tests/windows/fixtures.py "$windows_dir" --alpine-rootfs "$x86_rootfs" --python3 --engine-test
python3 tests/elf-runtime/suite.py --backend windows-runtime --windows-dir "$windows_dir" \
  --rootfs "$x86_rootfs" --crossover-wine "$wine" --crossover-bottle "$bottle" \
  --case python.eval --case python.script --case python.stdlib
sudo python3 tests/elf-runtime/suite.py --backend linux-native --linux-chroot --rootfs "$rootfs" \
  --case python.eval --case python.script --case python.stdlib
```

`python.script` 用文件路径启动标准库自带的 JSON 工具。`python.stdlib` 通过 stdin 运行跨平台回归脚本，验证目录枚举、文件读取、随机数、哈希、SSL、内存 SQLite 和线程，并在线程内首次导入 C 扩展。

### Alpine CLI 工具

在对应架构的 Alpine 3.21.3 rootfs 安装 `ripgrep`、`vim` 和 `tmux`。Windows 先用 `--cli-tools` 构建，CrossOver 还需要 `--engine-test`。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --rootfs "$arm64_rootfs" \
  --case cli.rg --case cli.vim --case cli.tmux-version
python3 tests/windows/fixtures.py "$windows_dir" --alpine-rootfs "$x86_rootfs" --cli-tools --engine-test
python3 tests/elf-runtime/suite.py --backend windows-runtime --windows-dir "$windows_dir" \
  --rootfs "$x86_rootfs" --crossover-wine "$wine" --crossover-bottle "$bottle" \
  --case cli.rg --case cli.vim --case cli.tmux-version
```

Linux 对照使用 `--backend linux-native --linux-chroot --rootfs "$rootfs"`。加上 `--case cli.tmux-session` 会启动真实 tmux 服务端，Linux 环境需可用的 `/dev/ptmx` 和 `/dev/pts`。可以在安装了相同软件包和 Python 的 Alpine 容器中用 `--rootfs /` 直接运行。macOS 用例为整组 tmux 命令共用一个实例。用例在 `kill-server` 后再次查询会话，确认服务端已退出。

### 优先验证会改变架构的行为

| 优先级 | 最小复现 | 失败后调整哪里 |
| --- | --- | --- |
| P0 宿主进程边界 | 在原生 Windows 跑 `isolation.windows-appcontainer`，与 macOS 的宿主文件拒绝和未授权描述符测试对照 | 优先修正 worker 启动、继承句柄和 broker 能力模型。客机隔离依靠宿主进程边界 |
| P0 寄存器和异常 | 先在原生 Windows 跑 red zone 探针。再覆盖持有 XMM/YMM 数据的客机遇到异步信号，以及 `sigaltstack` 上的跨页故障、`si_addr` 和恢复执行 | 同步陷出损坏上下文时，把 syscall 和 TLS 热路径移到 AOT 入口桩，由运行时先切栈。异步事件和客机故障要求能恢复精确客机 PC 与寄存器的后端 |
| P0 地址空间 | 复用子页权限和跨线程撤销用例，补一条跨 4 KiB 页的非对齐访存，以及同一后备页的两个地址上的共享 futex | 让地址空间记录客机页权限和后备对象。宿主页粒度或别名语义不匹配时，这部分改走软件 MMU |
| P0 多线程 `fork` | 复用 x86-64 `fork` 的绝对指针、共享页和 FD 偏移断言，再加另一个存活线程，验证子 worker 只继承调用线程 | 子 worker 从客机地址空间和进程状态创建。固定地址难以恢复时，由软件 MMU 保持客机虚址 |
| P0 跨架构内存序 | 用同一份 x86-64 ELF 在原生 x86-64 和 ARM64 翻译后端跑消息发布、fence 和带 `lock` 的原子读改写用例。断言客机模型禁止的结果始终不出现 | 让翻译后端负责客机内存序和原子性。可以依据宿主能力选择屏障或相应的硬件模式 |
| P1 动态链接 | 先启动带独立 `DT_NEEDED` 的程序，再从已经运行的四个线程中 `dlopen` 一个带 TLS 的 DSO | 将可执行页的装载、改写和 TLS 模块注册作为同一条路径，也给 glibc 的 IFUNC 和 CPU 特性协商留出测试入口 |
| P1 JIT | 跑 `rewrite.generated-code-x86-64` 的两次发布。下一例覆盖已经生成的代码跨越需要适配的 TLS 指令 | 让 `mprotect` 触发代码发布和缓存失效，必要时由按需翻译后端执行。客机写入与可执行映射由统一的内存策略协调 |
| P1 图形 | 先让 SDL/EGL 小程序创建窗口、呈现一帧、处理尺寸变化和退出事件。记录画面校验和以及每帧的跨边界次数 | 用客机图形协议和宿主图形后端连接，单独验证缓冲区所有权、同步和复制开销 |

当前 red zone 探针在 Linux 对照和 CrossOver 通过。原生 Windows 与异步恢复是下一阶段的判定条件。JIT 探针在 Linux 对照通过，CrossOver 在第一次 `mprotect(RX)` 返回错误。

### 真实 Linux ELF 的 JIT 失效和执行租约

`rewrite.elf-jit-shadow-aarch64` 覆盖原版 Node 用到的匿名页 `mprotect(RWX)` 路径。ELF 验证了逻辑 PC、`BL` 的返回地址、字面量加载、跨页跳转，以及撤销权限后拒绝执行。它还让一个线程在旧代码里等待，另一个线程改写旧线程尚未执行的指令。macOS 断言后续调用使用新影子，在途调用仍返回旧值。另两个分支验证 `MAP_FIXED` 把已执行过的匿名页替换为保护页，以及该页重新填入代码后的跨页执行。原生 ARM64 Linux 运行同一 ELF 对照这些行为。

同一用例还对照匿名 `RX` 和 `RWX` 调用。确定性随机序列在两个页上的 512 个入口之间切换，覆盖 ELF 调用和生成代码的尾调用。测试核对 131,072 次调用的返回值和寄存器状态，交替用 `mprotect` 和 `MAP_FIXED` 重新发布。对抗分支覆盖查表碰撞、不可写栈、正在执行时重写、`munmap` 和 `MADV_DONTNEED`。报告分别记录慢路径准入次数和墙钟时间。

`fixtures/bun_jsc_jit.js` 为 Bun 的独立对照。它验证带不同对象形状的优化编译、32 位结果和 Wasm 加法。可用 Linux ARM64 的 Bun 对同一份脚本运行默认模式及 `BUN_JSC_useJIT=false`，对照各自输出的 checksum。

原版 Bun 1.3.10 ARM64 musl ELF 在 macOS worker 中经影子引擎执行。musl 在客机内完成共享库映射和动态链接，Bun 从 broker 读取 `/dev/urandom`，并通过 `timerfd` 集成到 epoll。回归校验发行版 ELF 的 SHA-256，检查 `--version`、三组 JS 校验值、DFG 编译和 Wasm 返回值。每轮记录进程启动到退出的墙钟时间。

在 Alpine ARM64 rootfs 中准备原版 `/usr/bin/bun`、musl、`libstdc++.so.6` 和 `libgcc_s.so.1`。用 `runtime/build.sh` 构建 worker，使用下列命令执行 macOS worker 回归和原生 ARM64 Linux 对照。

```sh
python3 tests/elf-runtime/bun_jsc.py --rootfs "$bun_rootfs" \
  --worker "$build/vmia" --repeat 2 --json "$mac_report"
python3 tests/elf-runtime/bun_jsc.py --bun "$bun" --repeat 2 --json "$linux_report"
```

两条命令都支持 `--phases`。这个模式从宿主启动命令计时到收到首条 JS 输出，再从客机内部计时 DFG 预热、混合对象形状的校验和 Wasm。稳态部分使用相同的整数运算和固定对象形状，先训练两轮，然后测三轮，每轮 262,144 次调用。基准保留函数调用，验证每轮的结果，并要求被测循环在计时前已完成 DFG 编译、计时结束后 DFG 计数一致。

`loader.fixed-arm64` 用同一个固定地址 ELF 覆盖写入快路径的权限和缓存边界。它复用同一条写指令，检查跨页写入、页改为只读后的同页和跨页故障、RW 页提升为 RWX 后首次执行和改写，以及通过 `MAP_FIXED` 替换代码后继续写入普通数据。

同一个 ELF 的 `thread-budget` 用例让两个线程靠原子读写握手。父线程在跨过数个调度片后校验含前向分支的循环计数，两个线程也分别校验自己的 `x18`。支持折叠统计的 worker 必须实际折叠前向分支。`protection` 先执行含前向分支的写入，再撤销数据页的写权限，检查客机故障恢复到目标块中那条写指令的真实地址。

同一个 ELF 还预热一条跨页直接分支，并单独修改目标页。目标页改为 RW 时，重走该分支应触发取指故障。改写后恢复 RX 时，同一条分支必须执行新代码。

寄存器对用例覆盖同页的 8 字节对齐访问、前后索引写回、非对齐访问、目的寄存器与地址重叠及零寄存器写入。跨页用例先以原权限访问成功，再让第二个地址触发读或写故障。macOS worker 必须报告该地址和对应的 `LDP/STP` 指令 PC。RWX 用例在同一条 `STP` 上改写两段已经执行过的代码，并验证两个入口都返回新值。

跳转回归复用同一条 `BR` 在两个可执行页之间来回跳转，再改写其中一个页内的前向分支目标。它检查 RWX 改写后执行新代码，`MAP_FIXED` 替换成 RW 后触发取指故障，以及同一地址重新发布后执行新映射里的代码。

macOS worker 默认对私有匿名 RWX 源页启用写监控。客机保留逻辑写权限，准入代码缓存时宿主页设为只读。写入权限故障先撤销快入口，再开放源页，最后重试原来的机器指令。下一次调用在源页重新只读后取快照并发布新版本。检测覆盖原生标量、SIMD 和原子写指令，覆盖生成代码自身的写入，也覆盖省略 cache flush 的改写。

实际宿主访问客机内存时暂停布防并撤销受监控入口。阻塞 I/O 使用宿主缓冲区，释放进程锁时暂停这段宿主访问，重新取锁后在写回客机前恢复。futex 等待只读取客机字，返回后的信号投递仍进入宿主访问保护范围。这样后台等待线程允许其他线程继续使用写监控。`vmia run --debug shadow-unchecked` 可运行逐次检查源字节的性能对照。

`rewrite.elf-jit-readback-aarch64` 在 macOS worker 与原生 Linux ARM64 上验证 `read`、`readv`、`epoll_pwait` 和 `ppoll` 的回填。短读不会触碰尚未落入返回范围的向量。回填改写 RWX 或同一对象的共享代码别名后，下一次调用须执行新指令，macOS 还检查普通缓冲区和无关代码页保持缓存。

`rewrite.elf-jit-batch-aarch64` 的 `adversarial` 分支覆盖字节、半字、64 位、独占原子写、跨宿主页的 STP 和 SIMD 写、pipe/read 写入代码页、生成代码改写代码页、同一宿主页上两个写入者竞争。macOS 另测无权限切换、无 cache flush 的改写，以及已监控页撤销逻辑写权限后返回 `SIGSEGV`。正常调用与修改后调用都检查返回值。

2026-12-02 的 16 KiB macOS worker 中，同一 ELF 持续保持 RWX，16 轮改写、131,072 次热调用产生 36 次慢路径和 31 次写入故障，关闭监控后为 131,106 次慢路径。802 个版本的扩容分支产生 804 次慢路径和 799 次写入故障。发布的旧影子保留至 exec，页监控按宿主页粒度撤销入口，旧版本回收仍待实现。

原版 Alpine ARM64 Node.js 22.23.5 在同一 worker 中完成两轮 `40+2` 求值和 TurboFan、Wasm、jitless 对照。ELF SHA-256 为 `27fb13fc61aba64ea73df9f34afbcf0b3a0682ddef3a8dc0aaaf1e596afad454`。两轮 JIT 都记录 3 个受监控页、2 次写入故障、5 处入口链接、2 次 TurboFan 完成，Wasm 返回 42。`node.v8-jit-aarch64` 现在断言原版 Node 实际触发了写监控，同时保存运行时计数。复跑命令如下。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime --rootfs "$node_rootfs" \
  --case node.eval-aarch64 --case node.v8-jit-aarch64 --repeat 2 --json "$report"
```

`rewrite.elf-jit-batch-aarch64` 模拟 JSC 的页写入者计数。主线程打开两页，另一个线程打开第二页。主线程结束后第一页可重新封成 RX，第二页保持 RWX，直到最后一个写入者退出。同一个 ELF 主动交错这 16 次写入，并通过同一处调用点执行 131,072 次。另一个分支直接写已封页的代码，要求返回 Linux `SIGSEGV`。

macOS 同时构建带 144 MiB BSS 的版本，验证 ELF 文本到执行影子超过 ARM64 直接分支范围时，靠近 ELF 的入口仍能让热调用走快路径。

单进程容量回归还编译 `-DBATCH_EPOCHS=400 -DBATCH_CALLS=64`，验证 802 个版本和 25,600 次热调用。worker 预留 1 GiB 虚拟地址，每 64 个版本按需追加一块描述符和执行页。每块持有附近的入口桩，支持跨越 ARM64 直接分支范围。已发布版本保留到 exec，供在途线程继续执行。当前实现仍有虚拟预留上限，长期运行所需的旧版本回收还需实现。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime \
  --case rewrite.elf-jit-batch-aarch64 --repeat 2
```

真实 JSC shell 可以用同一份 JS 负载对照页权限。对 Bun WebKit 提交 `260715a0e77977c474982a6ab55253d77a6bd466` 应用 [实验补丁](jsc-seal-pages.patch)，用 `PORT=JSCOnly`、`ENABLE_STATIC_JSC=ON`、`USE_BUN_JSC_ADDITIONS=ON` 和 C++ 编译定义 `ENABLE_MPROTECT_RX_TO_RWX=1`、`ENABLE_AOT=0` 构建 `jsc` 目标。`ELFRUN_JSC_SEAL_PAGES=1` 启用 `ExecutableAllocator` 的批量写入协议。脚本在串行和并发 JIT 编译设置下各比较三组种子、优化编译结果和 Wasm，并用 `strace` 核实 RWX 与 RX 的切换。常规 Bun 和实验 JSC shell 共享 `fixtures/jsc_jit_workload.mjs`。

```sh
python3 tests/elf-runtime/jsc_publish.py --jsc "$jsc" --json "$report"
```

构建使用 Clang、CMake、Ninja、Python、Ruby、Perl、Node、ICU 和 libunwind 开发包。应用补丁后可按以下配置构建同一个实验 shell。

```sh
cmake -S "$webkit" -B "$build" -G Ninja -DPORT=JSCOnly \
  -DENABLE_STATIC_JSC=ON -DUSE_BUN_JSC_ADDITIONS=ON \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE='-O1 -DNDEBUG' \
  '-DCMAKE_CXX_FLAGS=-DENABLE_MPROTECT_RX_TO_RWX=1 -DENABLE_AOT=0'
ninja -C "$build" -j 8 jsc
python3 tests/elf-runtime/jsc_publish.py --jsc "$build/bin/jsc" --repeat 3 --json "$report"
```

2026-12-02 的 ARM64 原生 Linux 对照通过 36 次计时运行和 4 次跟踪运行。宿主页为 4 KiB，所有种子的 checksum 一致，DFG 编译次数为 1，Wasm 返回 42。以下中位数包含进程启动和整份负载。

| 编译设置 | 持续 RWX | 批量封页 RX | RX 开页 / 封页次数 |
| --- | --- | --- | --- |
| 串行 | 25.186 ms | 25.953 ms | 468 / 468 |
| 并发 | 20.456 ms | 23.637 ms | 428 / 428 |

持续 RWX 的额外开页、封页次数均为 0。初次对照的并发耗时中位数为 RWX 20.147 ms、RX 19.688 ms，短负载存在测量波动。这里验证了真实 JSC 的页写入协议和正确性，macOS worker 内的真实 JSC 性能仍需单独测量。

实验补丁修复了三处启动问题。环境变量改用 `ELFRUN_JSC_SEAL_PAGES`，避开 JSC 自身的配置变量解析。持续 RWX 模式的初始代码池同时开启写权限。ARM64 `LinkBuffer` 的普通堆临时缓冲区跳过封页，实际 JIT 写入范围要求完整落在代码池内。报告保存 shell 和 JS 摘要、每次输出和耗时、权限切换计数及原始 `strace` 目录。

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime \
  --case rewrite.elf-jit-shadow-aarch64 --repeat 30
python3 tests/elf-runtime/suite.py --backend linux-native \
  --case rewrite.elf-jit-shadow-aarch64 --repeat 30
```

```sh
python3 tests/elf-runtime/suite.py --backend macos-runtime \
  --case rewrite.elf-jit-alias-aarch64 --case rewrite.elf-jit-inflight-aarch64 --repeat 10
```

[ELF 夹具](fixtures/jit_alias_aarch64.S) 走常规的 `vmia run`。Linux `memfd_create` 在沙箱内获得一个立即解除目录链接的临时文件，`dup` 后两次 `MAP_SHARED` 得到 RW 和 RX 两个 guest 地址。影子引擎从共享的可执行映射翻译代码时，把所有可写的共享映射在宿主上设成只读；对 RW 别名的第一次写入故障，引擎放开保护并丢弃全部共享代码，下一次经 RX 别名执行时重新翻译（[01-engines.md](../../runtime/refactor/01-engines.md)"退役的进度"）。用例只断言 guest 看到的结果：经 RX 调用得到最新写入的代码，跨边界的 8 字节写入两边都生效，写 RX 别名得到 `SIGSEGV`；线程用例里在途的旧版本照常返回，之后的调用看到新版本。x86-64 上同样的情形由 `tests/linux/smoke.c` 的 `code-dual-mapped` 检查。

这些用例在删除原地执行之后还没有在 Apple Silicon 上运行过（[90-known-defects.md](../../runtime/refactor/90-known-defects.md)"原地执行退役之后"）。

### 同一个 ELF 验收不同访存后端

1. 原生 Linux 记录 4 KiB 页的结果，优先用同一个 ELF 在其他后端复跑。
2. 硬件映射和软件 MMU 共用客机映射的权限、后备对象和生命周期。切换执行后端时继续使用同一个客机 PC、寄存器和地址空间。
3. 纯软件模式和混合模式都要通过语义用例。混合模式再通过后端诊断确认普通页走直接映射，混合权限的子页走软件检查。相同的输出只验证语义，路径选择由后端诊断验证。
4. 变更权限或重映射时，运行时要让其他线程放弃旧的翻译和后备地址。跨线程用例让写线程在变更期间持续执行客机指令，变更完成后立即通过原来的指令地址再次访问。

在 ARM64 Linux 的 4 KiB 页环境里，从本目录构建可在不同后端复用的静态 ELF：

```sh
cc -O2 -Wall -Wextra -Werror -static -pthread \
  fixtures/memory_permissions.c -o "$build_dir/memory_permissions"
"$build_dir/memory_permissions" subpage
"$build_dir/memory_permissions" revoke
"$build_dir/memory_permissions" remap
```

同一个静态 ELF 已在 ARM64 原生 Linux 和 Unkernel 的 Node/Wasm 后端通过这三个入口。macOS 原型的混合访存路径待实现。

在 Linux 上可单独编译下一阶段的两个 fixture，先记录对照结果。下面的相对路径从本目录出发，`build_dir` 指向独立工作目录：

```sh
cc -O2 -fPIC -shared fixtures/dlopen_library.c -o "$build_dir/libfixture.so"
cc -O2 fixtures/dlopen_main.c -ldl -o "$build_dir/dlopen_main"
cc -O2 fixtures/mmap_alias.c -o "$build_dir/mmap_alias"
"$build_dir/dlopen_main" "$build_dir/libfixture.so"
(cd "$build_dir" && ./mmap_alias)
```

两行期望输出分别为 `dlopen: 41 42` 和 `mmap: shared=42 private=99`。应同时断言退出码为零。

在 ARM64 Linux 上可单跑静态入口对照，或编译同一个静态 ELF 交给其他后端：

```sh
python3 suite.py --backend linux-native --case loader.static-entry
cc -O2 -nostdlib -static -no-pie -Wl,-z,max-page-size=16384 \
  fixtures/static_entry_aarch64.S -o "$build_dir/static_entry"
"$build_dir/static_entry" ok
```

这个用例故意以 `23` 表示成功，参数错误时返回 `71`。入口测试需要检查两个退出码。

### 平台验收

- **Linux 原生**提供相同 ISA 下的语义对照。原生结果和运行时结果使用同一份 fixture 源码，尽量使用同一份产物和 rootfs。
- **macOS ARM64**在普通签名的 App Sandbox 进程里运行，环境保持生产配置，无 `Hypervisor.framework`。单独测试寄存器、16 KiB 宿主页和 raw syscall 隔离。
- **Windows x86-64**采用相同 Linux 语义用例，换成 x86-64 产物。Windows 后端接入后，在关闭硬件虚拟化的机器上验证 AppContainer 拒绝未经授权的宿主访问。
- **性能**独立采样并保存原始数据。启动和 `dlopen` 耗时、计算、访存、系统调用、密集 `x18` 的改写开销分开测。先校验结果，然后比较多轮中位数。功能套件不按性能波动判失败。

## Rosetta 的 Wine WoW64 回归

`memory.mmap-noreplace` 验证匿名固定地址映射冲突返回 `EEXIST` 并保留原数据，
参数错误仍返回 `EINVAL`，空出的地址可以重新映射。Linux x86-64 和 macOS Rosetta
使用同一份用例。

在干净的 Alpine x64 镜像上用 `runtime/tools/wine_alpine_x64.sh ROOTFS CACHE --wow64`
安装 Wine 11.8 的 WoW64 包。该包包含 i386 Windows DLL 和 x86-64 Unix 组件。

WoW64 worker 使用应用了 `runtime/host/darwin/unicorn-2.1.4-shared-x86.patch` 的
Unicorn 2.1.4。补丁让多个 32 位引擎和 64 位 Rosetta worker 对同一份 guest 内存
执行原子操作，并把宿主的 JIT 缓冲区放到 4 GiB 以上。首次取指时才建立映射的代码块
需要等到能按页失效后才进入译码缓存，`rewrite.x86-compat-mutable-code` 覆盖 64 位代码修改后
32 位执行结果的验证。64 位 ELF 继续由 VMIA 的 Rosetta worker 执行。

以仓库根目录为当前目录，将 `uc_source` 指向干净的 Unicorn 2.1.4 源码。

```sh
uc_source=/path/to/unicorn-2.1.4
uc_build="$PWD/work/unicorn-x86_64"
mkdir -p "$uc_build"
git -C "$uc_source" apply "$PWD/runtime/host/darwin/unicorn-2.1.4-shared-x86.patch"
cat > "$uc_build/clang-x86_64" <<'EOF'
#!/bin/sh
exec xcrun clang -arch x86_64 "$@"
EOF
chmod +x "$uc_build/clang-x86_64"
ARCHFLAGS='-arch x86_64' cmake -S "$uc_source" -B "$uc_build" \
  -DUNICORN_ARCH=x86 -DUNICORN_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$uc_build/clang-x86_64" -DCMAKE_INSTALL_PREFIX="$uc_build/install"
cmake --build "$uc_build"
cmake --install "$uc_build"
VMIA_X86_COMPAT_UNICORN="$uc_build/install" sh runtime/build_rosetta_macos.sh work/vmia-wow64
python3 tests/elf-runtime/macos_x64_wine.py work/vmia-wow64 /path/to/alpine-x64-wow64 --check wow64
```

用例用 Zig 构建 i386 PE32，检查 PE 头、程序退出码和 Win32 `WriteFile` 的 stdout 输出。
加入 `--wine-home PATH` 可从完成 64 位和 32 位初始化的 Wine 前缀副本运行。
窗口用例（原 `--check wow64-gui`：激活 Wine 的 Multi Language Support COM 类，再经 Wayland
提交一帧）需要显示，共享的 `vmia` 在 macOS 上还没有 `--gui`，暂时移除。
`baseline_probe.py` 可用 `--case wine.wow64` 单独收集这个用例。

`rosetta_smoke.sh` 在启用 WoW64 时验证两个 i386 线程，以及 i386 和 x86-64 混跑时的
原子递增与交换。用例也覆盖首次由原子指令访问的页、非对齐跨页操作和
`LOCK CMPXCHG8B`。原生 Linux x86-64 使用同一份 ELF 作为语义对照。使用
`baseline_probe.py run --case thread.x86-compat-atomics` 可单独收集结果。

`proc.thread-times` 在 Linux 原生与 macOS Rosetta 路径读取同进程工作线程的
`/proc/<pid>/task/<tid>/stat`，验证 CPU 时间随运行递增，并在线程回收后返回
`ENOENT`。Wine 用这条路径实现 `GetThreadTimes`。

`--check wow64-unicode --wine-locale PATH` 通过 PE32 的 `CreateFileW` 创建含中文的
文件名。把配套 glibc 的 `C.utf8` 数据放在 `PATH/C.utf8`，测试从临时 Wine home
提供 `LOCPATH` 并设置 `LC_ALL=C.UTF-8`。用 `baseline_probe.py run --case wine.wow64-unicode`
收集该结果时，传入相同的 `--wine-locale`。
