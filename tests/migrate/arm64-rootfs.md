# Linux ARM64 目录 rootfs 的 SIGBUS 排查交接

2026-12-13 在 `ea1eabc0` 复现。尚未定位故障指令，未修复。请先在最新 main
重建 Linux 版并确认是否仍复现。无需 Mac、模型或快照就能检查进程启动。

## 最小复现

原环境是 Apple Silicon 上的 QEMU HVF，Linux AArch64 6.12.115-0-virt，
Alpine 3.21.3 AArch64 minirootfs 加 CPython 3.12.16。Linux 版用
`sh runtime/tools/build_linux.sh dist/linux --arch aarch64` 构建。
在 Linux 中以普通用户执行以下命令。假设二进制位于 /vmia，展开的目录为
/guest，/root.pack 由同一棵目录树通过 runtime/tools/pack_rootfs.py 生成。
仅测 BusyBox 即可开始排查。

```sh
export VMIA_HOME="$(mktemp -d)"
/vmia run --engine shadow --root /guest:ro /bin/busybox echo OK
echo "directory $?"
/vmia run --engine shadow --debug aarch64-4k --root /guest:ro /bin/busybox echo OK
echo "directory-4k $?"
/vmia run --engine shadow --root /root.pack:ro /bin/busybox echo OK
echo "pack $?"
```

原生对照由虚拟机内的管理员执行 `chroot /guest /bin/busybox echo OK`。
逐条替换程序及参数，记录各自退出码。外层虚拟机关机成功也可能掩盖内部失败。

| 测试 | 原生 chroot | 目录默认页 | 目录 4K | 打包默认页 |
| --- | ---: | ---: | ---: | ---: |
| /bin/busybox echo OK | 0 | 135 | 0 | 0 |
| /bin/sh -c true | 0 | 135 | 0 | 0 |
| /usr/bin/python3 -V | 0 | 135 | 0 | 0 |

三次 135 都打印了 Bus error。4K 开关仅用于对照，恢复 Mac 的 16K 页快照时
应保持页大小一致。当前可用的迁移配置为 Mac 使用只读目录，Linux 使用同内容的
只读包，恢复时传入 `--lazy --remap /work --remap / --root /root.pack:ro -v /work:/work:rw`。

## 下一步与验收

1. 记录宿主页大小、收到 SIGBUS 的进程、故障地址和对应的文件映射及偏移。
   从 runtime/host/linux/window_memory.c 的 map_piece 入手，对照宿主文件
   mmap 与镜像内容复制路径。检查末尾不足一个 guest 页时是否访问了超出
   宿主文件映射有效范围的页。这是待验证的假设，保留整页越过 EOF 的正常信号语义。
2. 先补能在原生 Linux 通过、旧 worker 失败的回归测试。验证默认页下目录启动
   三条命令均返回 0，保留 4K 和打包对照，并验证 Python 能启动子进程。
3. 用目录作为 Linux 恢复端的根，重跑 Mac 到 Linux 的迁移。核对会话连续、
   补丁只应用一次，最后在 VMIA 外再运行同一套测试。

## 已通过的迁移对照

同机 Mac 和 Linux 虚拟机之间运行 mini-SWE-agent 1.17.5 的 DefaultAgent，
接本机 Ollama 的 Qwen2.5-Coder 7B，使用受限工具适配器和
[运费任务](../../examples/coding-agent/task/)。两端预置相同任务文件。
打包目标下通过一次等待审批交接、四次候选函数计算中交接。计算轮在 Mac
记录第 1 批后请求 snapshot --exit，源进程退出后 Linux 继续到第 100、200 批，
最终累计 599000000 分，模型调用由第 3 次接到第 4、5 次。推理服务留在 Mac。
尚未验证跨物理机或迁移在途推理请求。模型、实验环境和原始日志留在本地。
