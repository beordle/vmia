# VMIA Darwin 实验交接

实验分支是 `codex/darwin-abi-experiment`，以 `origin/claude/stress-sweep` 为基线。可从运行时代码提交 `3d13ce22` 继续。验证环境是 Apple Silicon，使用 macOS 26.0.1（`25A362`）原版系统卷。

目标是给 VMIA 一个 macOS rootfs 路径，由现有 ARM64 引擎和用户态内核启动原版 Apple 用户态。最终验收是在同一实例中由原版 WindowServer 驱动显示和输入，Linux 父进程 `fork` 后 `exec` 原版 AppKit 上的测试 Mach-O，真实鼠标点击按钮后收到继承管道的回写，关窗后 `wait` 拿到退出状态。

## 内核与宿主边界

- VMIA core 管 Linux 和 Darwin ABI 共用的进程、线程、内存、VFS 和 FD。Mach 权利、消息、事件投递和 guest 设备对象同样在 core 内。Darwin ABI 的布局转换放在 `runtime/abi/darwin` 和 syscall 入口。
- rootfs 提供原版 dyld、libSystem、`launchd`、目录服务、WindowServer 和应用框架。启动器把系统卷作为只读下层，写入使用每次启动的临时上层。原版服务通过 guest Mach 和 XPC 交互。
- 宿主层提供线程、内存、文件、显示输出和输入等底层能力。Mac 是本轮验证机。普通实例可使用宿主 WindowServer 桥调试客户端协议，`boot-darwin` 创建的实例关闭该桥。 [显示桥的开关](core/task/darwin_syscall.c) · [实例启动入口](host/darwin/instance.c)

## 已验证的行为

- 原版 dyld 和 libSystem 能进入测试程序。Linux 父进程能 `fork`、`exec` Mach-O、读到继承管道的数据，再 `wait`。文件和套接字策略在跨 ABI exec 后继续生效。 [测试脚本](../tests/elf-runtime/darwin_abi_smoke.sh)
- 用安装在验证机上的真实 rootfs 冷启动时，原版 `/sbin/launchd` 作为 guest PID 1 拉起 `com.apple.xpc.smd`。一次诊断启动还用 guest `launchctl` 拉起了原版 WindowServer，进程进入目录查询。该诊断使用了临时日志配置。
- 原版 IOKit 客户端可以查询 VMIA 注册表。已有 `IOSurfaceRoot`、跨进程 IOSurface 映射、一块 `IOMobileFramebuffer`、scanout 和绝对坐标指针报告。设备测试从原版 `IOMobileFramebuffer` 客户端提交并读回了两帧 1280×720 BGRA 像素。可见窗口合成和点击投递仍需在原版 guest WindowServer 下验收。 [IOKit 设备入口](core/task/darwin_syscall.c) · [IOSurface 和 scanout](core/task/darwin_surface.c)
- 最近三次改动覆盖目录服务原版策略需要的本地 TCP/UDP 规则（`e0f74e64`）、执行者映像路径 `process-path`（`7cfc79ed`）和挂载相对路径（`3d13ce22`）。后两项分别通过 8 项和 7 项原生 macOS 与 VMIA 实例对照。挂载测试由 Linux 父进程在 guest 的 `/dev/shm` 准备文件，再 exec Mach-O，验证嵌套挂载、别名、创建和已打开 FD 的 `fchmod`。 [策略实现](abi/darwin/sandbox.c) · [VFS 检查](core/fd/sys_file.c)

## 当前启动阻塞

诊断启动时，WindowServer 查找 `com.apple.system.opendirectoryd.libinfo`。原版 `opendirectoryd` 查询内置策略成功，安装时 Sandbox 调用 1 返回 `EOPNOTSUPP`，随后进程以状态 71 退出。内置策略来自配置 rootfs 的 `System/Library/KernelCollections/BootKernelExtensions.kc`。校验器使用 `25A362` 的操作表。

在真实策略数据上，挂载相对路径节点通过校验，`file-write-create` 也通过。其余文件写入树仍缺两处语义。

1. `vnode-type DIRECTORY` 出现在现有文件写入规则里。已打开的 FD 有实际 inode 类型。路径操作需要沿 VFS 的已解析对象取类型，并留意 rename、unlink 等按名称提交时目标可能变化。
2. `file-write-unlink` 另有一条 Time Machine 路径规则，含未解码的匹配指令 `0x10`。先用原生编译器和普通临时路径确定匹配边界，再复验真实策略的整棵操作树。

策略成功安装后，沿 `opendirectoryd` 下一次实际失败推进。上一轮网络回归使用 Linux socket 入口验证共用 core 的规则，Darwin 的 `socket(2)` 仍缺入口。如目录服务走到该调用，结构和选项转换可以接到现有 socket 层。 [共享 socket 实现](core/net/socket.c) · [Darwin socket ABI 参考](https://github.com/MercuryWorkshop/gex-warp/blob/1e852e693864ee906978077522e12bef06ae28f0/crates/gex-kernel/src/darwin/sock.rs)

## 本机复现

在该分支仓库根目录运行。构建使用 Xcode 命令行工具。混合 ABI 测试用 Zig 编译 Linux AArch64 父程序，也支持通过 `LINUX_PARENT_ELF` 传入已编译夹具。

```sh
build_dir=$(mktemp -d /tmp/vmia-darwin-build.XXXXXX)
run_dir=$(mktemp -d /tmp/vmia-darwin-run.XXXXXX)
rootfs=/  # 或已经挂载的真实 rootfs 目录

sh runtime/build.sh "$build_dir"
sh tests/elf-runtime/darwin_abi_smoke.sh "$build_dir/elfrun" "$run_dir/boot" boot-darwin "$rootfs"
sh tests/elf-runtime/darwin_abi_smoke.sh "$build_dir/elfrun" "$run_dir/sandbox" sandbox-files
sh tests/elf-runtime/darwin_abi_smoke.sh "$build_dir/elfrun" "$run_dir/iokit" iokit
```

标准构建和签名验证已通过。布局检查仍报告分支已有的规则违规，本轮前后的报告一致。

`boot-darwin` 冒烟测试在观察到 `smd` 被拉起后停止实例。追踪 WindowServer 时保持实例运行，在另一个终端发起 guest `launchctl` 请求并保留两份日志。

```sh
control="$run_dir/control"
ELFRUN_TRACE=1 "$build_dir/elfrun" boot-darwin --rootfs "$rootfs" --instance "$control" \
  >"$run_dir/boot-live.log" 2>&1

# 另一个终端使用相同的 build_dir、run_dir 和 control 值
ELFRUN_TRACE=1 "$build_dir/elfrun" run --instance "$control" \
  /usr/bin/env OS_ACTIVITY_MODE=disable /bin/launchctl kickstart -k system/com.apple.WindowServer \
  >"$run_dir/kickstart.log" 2>&1
"$build_dir/vmia" display "$control"

# 退出 viewer 后停止实例，也可以从另一个终端执行
"$build_dir/elfrun" instance-stop "$control"
```

`OS_ACTIVITY_MODE=disable` 在这里仅作用于诊断客户端。既往追踪为了越过日志等待，还在临时构建中给 WindowServer 和相关服务设置过该环境。评估正常启动时使用原版服务配置。可从日志搜索 `Successfully spawned WindowServer`、`opendirectoryd.libinfo` 和 `MAC policy=Sandbox call=1` 找到对应进程和返回值。

本机保留的诊断日志包括最新启动的 `/private/tmp/vmia-mount-path-official-boot.DbXv1Syz/boot.log`、WindowServer 追踪的 `/private/tmp/vmia-od-builtin-boot.wKRqjYdu/boot.log`、`/private/tmp/vmia-mount-path-gaps.IFijXrQi/gaps.log` 和 `/private/tmp/vmia-mount-path-live.lUSBIbpq/guest.log`。

## WindowServer 的后续验收

1. 用同一份 rootfs 的原版 `launchd` 启动目录服务，让 `opendirectoryd.libinfo` 给 guest WindowServer 返回有效应答。保留 guest WindowServer 的 bootstrap check-in 和 IOKit 调用追踪。
2. 以现有 `IOMobileFramebuffer` 和 IOSurface 路径为基础，按追踪补齐设备匹配、显示模式、帧提交和通知。用原版 CoreGraphics 枚举 guest 屏幕，读取 scanout 的有效帧。宿主 viewer 只负责呈现 guest 像素。
3. 将宿主鼠标交给 guest 设备。沿实际消费者补齐 HID 事件队列和 Mach 唤醒，并观察原版 WindowServer 将事件投递到 AppKit。用真实鼠标点按钮，Linux 父进程读管道，再实际关窗并验证 `wait`。

`gex-warp` 的原版 Mojave x86-64 WindowServer 线路可对照虚拟 framebuffer、IOSurface、HID 队列和像素断言。它使用自己的 `gexlaunchd` 和登录窗口，默认跳过 `opendirectoryd`。本地因缺 Mojave rootfs 跳过了这组用例。VMIA 的验证重点是当前 ARM64 rootfs 的原版服务，以及它们发出的具体设备请求。 [Mojave 启动说明](https://github.com/MercuryWorkshop/gex-warp/blob/1e852e693864ee906978077522e12bef06ae28f0/README.md#run-a-macos-program) · [AppKit 测试](https://github.com/MercuryWorkshop/gex-warp/blob/1e852e693864ee906978077522e12bef06ae28f0/test/darwin/mojave-app.test.js) · [Apple XNU IOUserClient](https://github.com/apple-oss-distributions/xnu/blob/main/iokit/IOKit/IOUserClient.h)
