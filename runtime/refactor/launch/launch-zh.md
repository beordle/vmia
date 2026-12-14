# 中文发布稿（V2EX / 知乎 / 掘金）

标题候选：

- 浏览器里存档，笔记本上读档：给正在运行的 Linux 进程加上存档和读档
- VMIA：在浏览器、Linux、Windows 里直接跑 Linux 程序，还能把运行中的进程存下来换个系统恢复

V2EX 选「分享创造」节点；知乎可以发文章或回答「有哪些在浏览器里跑 Linux 的方案」一类的问题；掘金选「开源」标签。

---

大家好，介绍一下我们做的开源项目 VMIA（MIT 协议）。

**先试一下：** 打开 https://play.wisp.me ，几秒钟后是一个 Alpine Linux shell，跑在页面里的 WebAssembly 上。
跑点什么，点 **Share link** 得到一个 7 天内能在别人浏览器里接着跑的链接；点 **Download file** 存成
`session.vmia-snap`，在 Linux x86-64 上 `curl -fsSL https://play.wisp.me/install.sh | sh` 之后
`~/.local/bin/vmia restore ~/Downloads/session.vmia-snap`，同一个 shell 原生地接着跑。把一个 x86-64 或 AArch64
的 Linux 程序拖到页面上，它就在 shell 里运行：同一个 `vmia.wasm` 两种都能跑，页面也不需要 COOP/COEP 响应头。

**一句话：** VMIA 把没改过的 Linux ELF 程序当成普通的用户进程来跑。宿主可以是 Linux、Windows 或 WebAssembly（Node.js、Chromium）；macOS 是早期版本（在 Linux 上交叉构建，只在 GitHub 的 macOS runner 上测试过，还没在用户自己的 Mac 上运行过）。它不启动内核，不需要 Docker 之类的容器运行时，也不需要管理员权限。

**它是怎么做的：** VMIA 翻译 guest 的 x86-64 或 AArch64 机器码，Linux 系统调用由它自己在用户态实现。进程、文件、socket、终端这些 Linux 语义只有一份代码，每个宿主编译同一份，所以快照格式在各个宿主上都一样。这就带来了一个别的项目很少同时具备的能力：在一个系统上给运行中的进程拍快照，再到另一个系统上恢复，接着跑。

**亲手试过的例子**（写这篇稿子时在 Linux x86-64 容器里跑的）：

```sh
vmia run --name counter --cpu x86-64-v2 --root alpine.pack /bin/sh -c 'i=0; while :; do ...; echo tick $i; done' &
vmia snapshot --exit counter counter.snap     # 原进程最后一行：tick 900000
node runtime/embed/js/node.mjs --wasm vmia.wasm --image alpine=alpine.pack \
  --snapshot counter.snap restore --lazy --root alpine mem://snap
                                              # 恢复后第一行：tick 1000000
```

一个原生 Linux 进程里的 shell 循环，变量还在内存里，就被搬进了 WebAssembly 接着数。每次推送到 main，CI 都把一个运行中的计数程序在 Linux x86-64、Windows x64 真机和 WebAssembly 之间按 6 个方向搬一遍（tests/migrate/across.py），检查计数紧接着上一个数继续，不丢也不重复。Windows 那台是以服务运行的 runner：worker 在那里不带默认的 AppContainer 沙箱（和 `--sandbox none` 一样），用户默认走的那条路 CI 没有跑到。Linux 和 macOS、WebAssembly 和 Rosetta 之间的迁移是在 M1 Max 上手工跑的开发测试。

**为什么要做这个：** 我们最想解决的场景是 AI agent 等人审批。agent 提出一个补丁后要停下来等人点头，这时可以把整个 agent 进程存成快照，释放机器。审批通过后再恢复，补丁还在它的内存里，直接接着干。仓库里有一个离线示例（examples/coding-agent），不需要模型，也不需要 API key。

**先把丑话说在前面：**

- **它不是安全沙箱。** guest 以你的用户权限运行。不可信的代码，包括 agent 生成的代码，请把整个 VMIA 放进另一层沙箱或虚拟机里跑。快照里是进程内存，可能有密钥，请按机密数据对待。详见 SECURITY.md。
- **它不是完整的 Linux 内核。** VMIA 只实现程序用到的接口，有缺的，也有做错的。已知问题列在 runtime/refactor/90-known-defects.md。
- **它还是 alpha。** 发布检查覆盖 Linux x86-64 上的运行、同机快照和恢复，以及 Windows x64 上（服务会话，`--sandbox none`）跑一个计数程序和安装脚本。macOS 是早期版本：一个通用 `vmia`，只在 GitHub 的 macOS runner（虚拟机）上测试过；在 Apple Silicon 上它的 x86-64 部分经 Rosetta 读回页面存的会话，这一步在 `macos-15` 上已经通过，Intel Mac 和其中几步还在修。浏览器页面存的会话在 Windows 上恢复还没跑过。Windows ARM64 只编译通过。iOS 只在模拟器里跑过，没上真机。
- **它比原生慢。** 在 Linux x86-64 上，计算密集的代码耗时约为原生的 1.1 到 2.0 倍，SQLite、Python、git 一类负载约为 2.2 到 2.8 倍。最慢的是创建进程：fork 约为原生的 10 倍，fork+exec 约 20 倍，大量调用 shell 的任务会明显变慢。这是在一台与别的任务共用的 4 核虚拟机上的一次测量，原始报告是 tests/perf/results/f457797-linux-x86_64.md，里面说了哪些数可信。

**和其他项目的关系：** WebVM/CheerpX、v86、container2wasm 能在浏览器里跑 Linux；Blink、QEMU user mode、box64、FEX 也是在用户态翻译 Linux 程序；gVisor 在用户态实现 Linux 内核，但它的目标是隔离；CRIU 做 Linux 上原生进程的检查点和恢复。各家的对比和出处都写在 docs/comparison.md 里，每一条都附了来源链接，欢迎指正。

**五分钟上手**（Linux x86-64，需要 Zig 0.15.2）：

```sh
sh runtime/tools/build_linux.sh dist/native
dist/native/vmia shell cat /etc/alpine-release   # 第一次运行会下载并校验 Alpine minirootfs
```

最欢迎的反馈是「某某程序跑不起来」。程序失败往往是因为某个系统调用没实现好，那就是我们下一步要修的地方。加上 `--trace` 参数就能看到系统调用记录。

仓库地址：https://github.com/beordle/vmia

---

发帖注意：

- 别写成英文稿的直译。上面的数字和措辞都能在 README、能力矩阵或 benchmarks.md 里找到出处，不要加出处以外的说法。
- 评论区有人问安全问题时，先答「不是沙箱」，再贴 SECURITY.md。
- 知乎读者常问「和 WSL、Docker Desktop 有什么区别」：那些方案是在虚拟机里跑真正的 Linux 内核，VMIA 不跑内核。所以 VMIA 不需要虚拟化，也不需要管理员权限，但兼容性不如真内核。
