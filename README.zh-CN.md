<h1 align="center">VMIA</h1>

<p align="center"><b>浏览器里存档，笔记本上读档：给正在运行的 Linux 程序加上存档和读档。</b><br>
不用虚拟机，不用 root，不用改程序。</p>

<p align="center">
  <a href="https://play.wisp.me"><b>▶ 在浏览器里试一试</b></a> ·
  <a href="#安装">安装</a> ·
  <a href="docs/guide.md">指南（英文）</a> ·
  <a href="README.md">English</a>
</p>

## 这里存档，那里读档

1. 打开 [play.wisp.me](https://play.wisp.me)，一个真正的 Alpine Linux shell 大约一秒就出现。
2. 随便跑点什么，然后点 **Save**（存档），得到文件 `session.vmia-snap`。
3. 在自己的电脑上：

   ```sh
   curl -fsSL https://play.wisp.me/install.sh | sh
   vmia restore session.vmia-snap        # 从停下的地方接着跑
   ```

同一个存档文件在 Linux、macOS、Windows 上都能读，也能再读回浏览器。

## 安装

| 在哪里 | 命令 |
| --- | --- |
| Linux、macOS | `curl -fsSL https://play.wisp.me/install.sh \| sh` |
| Windows（PowerShell） | `irm https://play.wisp.me/install.ps1 \| iex` |
| JavaScript：Node.js、浏览器 | `npm install @vmia/runtime` |

安装脚本从 GitHub Releases 下载对应系统的发布包，校验 SHA-256，装进你自己的用户目录，不需要管理员权限。
想从源码构建，见英文 README 的 [Build from source](README.md#build-from-source)。

## 和别的方案有什么不同

- **任何程序都行，不用改。** 保存的是整个进程：内存、线程、打开的文件、管道、终端。读档后从停下的那条指令接着执行。
- **不用启动内核。** 在 Node.js 的 WebAssembly 里，程序大约 0.2 秒就开始运行（[性能数据](docs/benchmarks.md)），
  浏览器页面大约一秒出现 shell 提示符。页面不需要 COOP/COEP 响应头，任何静态网站都能放、能嵌入；
  同一个 `vmia.wasm` 既能跑 x86-64 程序，也能跑 ARM64 程序。
- **能在操作系统之间搬。** 每次推送到 `main`，CI 都会把一个正在运行的进程在 Linux x86-64、Windows x64 真机、
  WebAssembly 之间按全部 6 个方向搬一遍，并检查它不丢一步、不重复一步地接着跑
  （[`tests/migrate/across.py`](tests/migrate/across.py)）。

## 它不是什么

- **不是安全沙箱。** 程序以你的账户权限运行。不受信任的代码（包括 AI 生成的代码）请把 VMIA 整个放进系统沙箱或虚拟机里跑。
  存档里有程序的内存，可能包含密码等凭据。见 [SECURITY.md](SECURITY.md)。
- **是检查点，不是“可持久执行”引擎。** 进程从最近一次存档恢复：存档之后、机器出事之前的工作会丢；对外部世界的影响
  （发出的请求、写到沙箱外的文件）不会撤销，也不会重放。到其他机器的网络连接不跨读档保留：程序会看到连接被重置，需要自己重连。
- **不是完整的 Linux 内核。** VMIA 实现的是程序实际用到的接口，有的还缺、有的不对（[已知缺陷](runtime/refactor/90-known-defects.md)）。
  有些状态存不下来，例如挂着 FUSE 文件系统时；这时 `vmia snapshot` 会说明原因，进程照常运行。
  用 `--cpu host` 启动的程序只能在同一种 CPU 上恢复。
- **浏览器里联网要经过中继**（WebSocket 上的 TCP 和 DNS，不支持 UDP）。
- **还是 alpha 版。**

## 原理

VMIA 把未修改的 Linux ELF 程序当作普通用户进程，运行在 Linux、macOS、Windows 和 WebAssembly（Node.js、浏览器）上。
它翻译程序的机器码，并在用户态自己实现 Linux 系统调用；不启动内核，不需要容器运行时，也不需要管理员权限。
所有宿主共用同一份进程、文件、socket 和快照的实现，所以在一个宿主上存的档，能在另一个宿主上读出来。

**适用场景：会停下来等待的程序。** AI agent 提出一个补丁、等人审批：VMIA 把 agent 进程存成文件，机器可以释放；
批准后在任何地方读档，补丁还在内存里。[coding-agent 示例](examples/coding-agent/README.md)不需要模型 API key，可以离线运行。

更多内容（平台支持、性能、从源码构建、对比）见[英文 README](README.md)。设计文档在
[runtime/refactor/](runtime/refactor/ARCHITECTURE.md)，大部分是中文。

## 许可证

[MIT](LICENSE)。随附的第三方代码见[第三方声明](THIRD_PARTY_NOTICES.md)。安全问题请[私下报告](SECURITY.md#reporting-a-vulnerability)。
