<h1 align="center">VMIA</h1>

<p align="center"><b>浏览器里存档，笔记本上读档：给正在运行的 Linux 程序加上存档和读档。</b><br>
支持 Linux、Windows 和 macOS（早期版本）。不用虚拟机，不用 root，不用改程序。</p>

<p align="center">
  <a href="https://play.wisp.me"><b>▶ 在浏览器里试一试</b></a> ·
  <a href="#安装">安装</a> ·
  <a href="docs/guide.md">指南（英文）</a> ·
  <a href="https://github.com/beordle/vmia">GitHub</a> ·
  <a href="README.md">English</a>
</p>

## 这里存档，那里读档

1. 打开 [play.wisp.me](https://play.wisp.me)，几秒钟后出现一个真正的 Alpine Linux shell。
2. 随便跑点什么，然后点 **Download file**（或 **Download & stop**）。浏览器把 `session.vmia-snap` 存下来，
   通常在 `~/Downloads` 里。
3. 在自己的 Linux x86-64 电脑上：

   ```sh
   curl -fsSL https://play.wisp.me/install.sh | sh
   ~/.local/bin/vmia restore ~/Downloads/session.vmia-snap   # 从停下的地方接着跑
   ```

   第一次读档会取一次页面的根文件系统（约 8 MiB）并校验 SHA-256。Windows x64 上，在 PowerShell 里：

   ```powershell
   irm https://play.wisp.me/install.ps1 | iex
   & "$env:LOCALAPPDATA\Programs\vmia\vmia.exe" restore "$HOME\Downloads\session.vmia-snap"
   ```

**Share link** 则把会话上传，给你一个链接，7 天内能在另一个浏览器里打开它。**Load…**（或者把文件拖到页面上）
把存下的会话读回来，拖进来的 x86-64 或 AArch64 Linux 程序也能直接跑。macOS 的发布版还在早期：只有一个
通用（universal）`vmia`，在 Linux 上交叉构建，在 GitHub 的 macOS runner（虚拟机）上测试过，还没在用户自己的
Mac 上运行过。它用自己的 x86-64 部分读回页面存的 x86-64 会话，在 Apple Silicon 上经 Rosetta；这一步在
GitHub 的 `macos-15` runner 上已经通过。

## 安装

| 在哪里 | 命令 |
| --- | --- |
| Linux x86-64、Linux AArch64 | `curl -fsSL https://play.wisp.me/install.sh \| sh` |
| Windows x64（PowerShell） | `irm https://play.wisp.me/install.ps1 \| iex` |
| macOS（Apple Silicon 或 Intel，macOS 15 起） | `curl -fsSL https://play.wisp.me/install.sh \| sh`（早期版本：只在 GitHub 的 macOS runner 上测试过，还没在用户自己的 Mac 上运行过） |
| JavaScript：Node.js、浏览器 | `npm install @vmia/runtime` |

安装脚本从 wisp.me 的下载镜像（或 [GitHub Releases](https://github.com/beordle/vmia/releases)）下载对应系统的发布包，校验 SHA-256，装进你自己的用户目录，
不需要管理员权限：`~/.local/bin/vmia`，或 `%LOCALAPPDATA%\Programs\vmia\vmia.exe`（加进用户 PATH）。
`~/.local/bin` 不一定在 PATH 上；这时安装脚本会打印要输入的完整路径，以及把它加进 PATH 的那一行。
想从源码构建，见英文 README 的 [Build from source](README.md#build-from-source)。
它们装最新的正式版本；`--version nightly`（Windows 上 `-Version nightly`）改装 `main` 每晚的预发布版。
每个版本改了什么见 [CHANGELOG.md](CHANGELOG.md)。

## 和别的方案有什么不同

- **任何程序都行，不用改。** 保存的是整个进程：内存、线程、打开的文件、管道、终端。读档后从停下的那条指令接着执行。
- **不用启动内核。** 浏览器页面几秒钟出现 shell 提示符（[测量记录](runtime/refactor/39-terminals.md)）。
  页面不需要 COOP/COEP 响应头，任何静态网站都能放、能嵌入；同一个 `vmia.wasm` 既能跑 x86-64 程序，也能跑
  AArch64 程序。
- **能在操作系统之间搬。** 每次推送到 `main`，CI 都会把一个正在运行的进程在 Linux x86-64、Windows x64 真机、
  WebAssembly 之间按全部 6 个方向搬一遍，并检查它不丢一步、不重复一步地接着跑
  （[`tests/migrate/across.py`](tests/migrate/across.py)）。Windows 的 runner 是一个服务：worker 在那里不带默认的
  AppContainer 沙箱运行（和 `--sandbox none` 一样），所以那条默认路径在 CI 里没有被跑到。各宿主都用默认的
  CPU 基线，不加 `--cpu`：WebAssembly 能执行原生默认的全部 `x86-64-v3-crypto`（AVX2、FMA、AES-NI），
  只是它自己启动的程序看到的是 `x86-64-v2`，那样跑得更快。

## 它不是什么

- **不是安全沙箱。** 程序以你的账户权限运行。不受信任的代码（包括 AI 生成的代码）请把 VMIA 整个放进系统沙箱或虚拟机里跑。
  存档里有程序的内存，可能包含密码等凭据。见 [SECURITY.md](SECURITY.md)。
- **是检查点，不是“可持久执行”引擎。** 进程从最近一次存档恢复：存档之后、机器出事之前的工作会丢；对外部世界的影响
  （发出的请求、写到沙箱外的文件）不会撤销，也不会重放。到其他机器的网络连接不跨读档保留：程序会看到连接被重置，需要自己重连。
- **不是完整的 Linux 内核。** VMIA 实现的是程序实际用到的接口，有的还缺、有的不对（[已知缺陷](runtime/refactor/90-known-defects.md)）。
  有些进程存不下来，例如挂着 FUSE 文件系统时，或者某个 AF_UNIX socket 里还有正在传递的描述符；这时
  `vmia snapshot` 会说明原因，进程照常运行。用 `--cpu host` 启动的程序只能在同一种 CPU 上恢复（`vmia snapshot --same-cpu`）。
- **浏览器里联网要经过中继**（WebSocket 上的 TCP 和 DNS，不支持 UDP）。
- **还是 alpha 版。**

## 原理

VMIA 把未修改的 Linux ELF 程序当作普通用户进程，运行在 Linux、Windows 和 WebAssembly（Node.js、浏览器）上，
macOS 上目前是早期的发布版。
它翻译程序的机器码，并在用户态自己实现 Linux 系统调用；不启动内核，不需要容器运行时，也不需要管理员权限。
所有宿主共用同一份进程、文件、socket 和快照的实现，所以在一个宿主上存的档，能在另一个宿主上读出来。

**适用场景：会停下来等待的程序。** AI agent 提出一个补丁、等人审批：VMIA 把 agent 进程存成文件，机器可以释放；
批准后在任何地方读档，补丁还在内存里。[coding-agent 示例](examples/coding-agent/README.md)不需要模型 API key，可以离线运行。

更多内容（平台支持、性能、从源码构建、对比）见[英文 README](README.md)。设计文档在
[runtime/refactor/](runtime/refactor/ARCHITECTURE.md)，大部分是中文。

## 许可证

[MIT](LICENSE)。随附的第三方代码见[第三方声明](THIRD_PARTY_NOTICES.md)。安全问题请[私下报告](SECURITY.md#reporting-a-vulnerability)。
