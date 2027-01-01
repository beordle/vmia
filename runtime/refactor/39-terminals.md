# 终端：core 的伪终端、行规程，和给嵌入方的控制台

本文是设计加执行记录。代码在 `core/tty/`；guest 测试是 `tests/linux/pty.c`（原生和 Linux worker
都输出 `PASSED`），单元测试是 `tests/core/test_tty.c`。

## 1. 为什么在 core 里

原来 guest 打开 `/dev/ptmx` 拿到的是宿主的伪终端（devfs 找不到就退回宿主的 `/dev`），行规程是
宿主内核的。这有三个问题：

- wasm 没有宿主终端，Windows 没有 `posix_openpt`：guest 的 `script`、`expect`、`ssh -t`、带
  作业控制的 shell 在这两个宿主上都跑不了。
- 宿主内核不知道 guest 的进程组，所以 ^C 是 worker 看着 master 的写自己发的
  （`kernel_terminal_typed`），`TIOCSWINSZ` 不发 SIGWINCH，master 最后关闭时也不挂断 guest 的会话
  （90 号文档里"What terminal job control still leaves out"）。
- 等待在宿主的 `read` 里：M:1 下会停住整个实例。

Linux 的语义写一份，放在 core：每个宿主都一样，宿主什么也不用提供。

## 2. 结构

| 部分 | 文件 | 是什么 |
| --- | --- | --- |
| 行规程 | `core/tty/line.{h,c}` | Linux `n_tty` 里程序看得见的部分：termios，输入模式（`ICRNL`、`INLCR`、`IGNCR`、`ISTRIP`、`IUCLC`），规范模式的编辑（`VERASE`、`VWERASE`、`VKILL`、`VLNEXT`、`VEOF`、`VEOL`、`VEOL2`，按列退格，制表符退它占的列数），`ISIG` 的三个字符，`IXON` 流控，回显（`ECHO`、`ECHOE`、`ECHOK`、`ECHONL`、`ECHOCTL`），输出模式（`OPOST`、`ONLCR`、`OCRNL`、`ONOCR`、`ONLRET`、`XTABS`、`OLCUC`），读什么时候返回（一行，或 `VMIN`/`VTIME`）。纯函数：不加锁、不等待、不发信号，输入要求的信号和唤醒作为 `KernelTtyEffects` 返回给调用方。状态是一个不含指针的记录。 |
| 伪终端 | `core/tty/pty.{h,c}` | 实例的伪终端，`KernelInstanceShared.ptys`（`KernelPtyArea`）：最多 64 个，每个一个 `KernelTtyLine` 和一个唤醒点。打开的文件描述是实例对象（`KERNEL_OBJECT_PTY_END`），和管道一样跨 fork、execve、`SCM_RIGHTS` 和 worker 进程共享（`KERNEL_REMADE_BY_PTY`）。 |
| 设备文件 | `core/fs/devfs.c` | `/dev/ptmx`（5:2）、`/dev/pts/ptmx`、`/dev/pts/`（`LINUX_DEVPTS_MAGIC`，列出存在的编号）、`/dev/pts/N`（136:N，属主是打开 ptmx 的人，组 5，0620）、`/dev/tty`（调用者的控制终端是 core 的伪终端时打开它的 replica）。worker 用 `KERNEL_BUILTIN_PTS` 打开这一组。 |

作业控制不在这里：前台进程组、会话和控制终端、SIGTTIN/SIGTTOU、孤儿进程组都在进程表里
（`core/task/sys_process.h` 的 "Terminals"），按终端 id 找，id 就是 `/dev/pts/N` 的设备号。伪终端
通过 `KernelFileOps.terminal` 把 id 交出去，所以现有的 `TIOCSCTTY`、`TIOCSPGRP`、`TIOCNOTTY`、
`setsid` 不用改就适用于它。它自己发的只有：

- 输入里的 `VINTR`、`VQUIT`、`VSUSP`：发给前台进程组（`kernel_ptable_signal_foreground`），
  `NOFLSH` 没有时清空输入和输出（Linux 一样：master 读到的只有 `^C`）。
- `TIOCSWINSZ` 尺寸真的变了时，前台进程组收到 SIGWINCH。
- master 的最后一个描述没了（关闭，或持有它的进程结束，`kernel_pty_reap`）：replica 挂断。
  被控制的会话首进程收到 SIGHUP 和 SIGCONT（`kernel_ptable_hangup_session`，会话失去终端）；
  replica 的读返回 0，写和 ioctl 返回 `EIO`，poll 是 `POLLIN|POLLOUT|POLLERR|POLLHUP`。
- replica 全部关闭后，master 读完剩下的输出再读是 `EIO`，poll 有 `POLLHUP`。

### 2.1 等待

读没有东西、写没有空间、`VTIME` 都是停下（`core/event/park.h`），等在终端的唤醒点上：
`wait_queue` 和 `poll_mask` 让 poll、select、epoll 和别的内核文件一样处理它；`VTIME` 用
`kernel_park_timeout` 定下截止时间（重做不会拉长），`next_deadline_ns` 交给调度器。所以 M:1
（wasm）下也能用。阻塞的写是整块的（和 FIFO 一样，`core/fd/sys_file.c`）：200000 字节写到 replica，
master 那边边读边收，写一次返回 200000（`pty.c` 的 `bulk-output`）。

### 2.2 ioctl

`TCGETS`、`TCSETS`/`TCSETSW`/`TCSETSF`、`TIOCGWINSZ`/`TIOCSWINSZ`、`FIONREAD`、`TIOCOUTQ`、
`TCFLSH`、`TCXONC`、`TCSBRK`/`TCSBRKP`/`TIOCSBRK`/`TIOCCBRK`（无事可做）、`TIOCEXCL`/`TIOCNXCL`
（接受，不排他）、`TIOCGETD`/`TIOCSETD`（只有 `N_TTY`）、master 上的 `TIOCGPTN`、`TIOCSPTLCK`、
`TIOCGPTLCK`、`TIOCGPTPEER`（`core/fd/sys_file.c` 调 `kernel_pty_open_peer`，会话首进程不带
`O_NOCTTY` 时取得它作控制终端）。`TCGETS2`、`TCSETS2`/`TCSETSW2`/`TCSETSF2` 是 `struct termios2`
（`KernelTermios2`）：线路像 Linux 的 `ktermios` 一样存着输入、输出速度（`KernelTtyLine.ispeed`、`ospeed`），
设置时按 Linux 的 `set_termios` 算（`kernel_tty_set_termios2`）：输出取 `CBAUD` 代码的速度，代码是 `BOTHER`
时取 `TCSETS2` 给的；输入取 `CIBAUD` 的，为 `B0` 时同输出，为 `BOTHER` 时取给的。旧的 `TCSETS` 用线路已有的
速度走同一条路，所以保留 `BOTHER` 代码时速度不变（`tests/linux/pty.c` 的 `speeds-*`，本机与 worker 一致；
`tests/core/test_tty.c` 的 `test_speeds`）。速度随线路进快照（伪终端记录的版本 1；版本 0 的记录按代码算出速度）。
其余是 `ENOTTY`。

信号驱动 I/O（`F_SETOWN`、`F_SETSIG`、`O_ASYNC`，`core/fd/fasync.h`）记在共享的端点里（`KernelPtyEnd.async`）：对端写来可读的东西（replica 的输出、键入成行的输入、回显）时发 `POLL_IN`，读走后有了空间时发 `POLL_OUT`；关闭和挂断不发，和 Linux 的 `pty_close`、`tty_vhangup` 一样（smoke 的 `async-terminal`）。

## 3. 哪个宿主用它

| 宿主 | guest 自己建的伪终端 | 说明 |
| --- | --- | --- |
| Linux x86-64 | core（`KERNEL_BUILTIN_PTS`） | `tests/linux/pty.c`、`tty.c`（作业控制、busybox sh 的交互模式）都通过。`tty.c` 的前台作业检查等作业结束、停下和另一个进程的字节都不设时限（卡住由 harness 的 `EXPECT_HUNG` 结束）：原来 10 秒的时限在 CI 上把一次慢的 `^\` 作业死亡变成了四个检查失败（慢的原因推测是 worker 死于 SIGQUIT 时宿主的 systemd-coredump，见 `90-known-defects.md` 的 Core dumps；没有在 runner 上证实）。宿主的终端名只剩实例启动时拿到的：标准流里宿主的伪终端（`-t` 时的 stdin），worker 交给 devfs（`kernel_devfs_give_terminal`），这几个编号 core 没有时退回到宿主；`/dev/pts/` 下别的名字 core 没有就是 `ENOENT`，不再退到宿主（`KernelFsOps.hides`）。 |
| wasm | core | 唯一的终端来源。 |
| Windows x64、ARM64 | core | 挂载表由 core 建（`core/fs/mount_plan.h`），`KERNEL_BUILTIN_PTS` 在每个宿主上都开着。只编译过：本机没有 wine，S、N、M 没跑。 |
| macOS | core | 同上；core 没有的名字仍退回 `darwin_devices_ops`（根的 `dev/` 和实例的终端）。只编译过。 |

原生 worker 用 core 的伪终端，而不是宿主的，理由是第 1 节的三条：同一份语义，guest 的进程组
看得见，等待能停下。代价：core 的 `/dev/pts/N` 遮住宿主同编号的 `/dev/pts/N`（`-t` 下 guest 的
`ttyname(0)` 若恰好是宿主的 `/dev/pts/0`，打开它得到的是 core 的 0 号，如果 core 有 0 号）。
guest 一般不按名字重新打开宿主终端，这个代价先接受；以后可以把 core 的编号从宿主用不到的
范围开始。

宿主上别的程序的伪终端 guest 看不见（2026-12-14 起）。以前 `/dev/pts/N` 中 core 没有的编号一律
退到宿主的 `/dev/pts/N`，于是 guest 关掉一个伪终端以后，它的名字还在不在，要看宿主上这时有没有
别人用着同一个编号：CI 上并行跑的原生测试（`tty_host`、`pty_host`、`pty_expect.py`、`script`）
常常占着 `/dev/pts/0`，`pty.c` 的 `gone`（主设备关掉后名字随之消失）在 K 和 L 里三次都失败，
本机加一个占着宿主伪终端的进程就能复现。Linux 上容器自己的 devpts 只有自己的编号。现在 devfs
的 `hides` 告诉挂载的退路（`KernelMount.fallback`，`core/fd/sys_file.c` 的 `fallback_path`）：
`pts/` 下除了实例拿到的宿主终端，一律不往下问。实例拿到的是 worker 装标准流时看到的宿主伪终端
（`worker/linux_x86_64.c` 的 `install_standard_streams`），至多三个；`vmia restore` 不装标准流，
恢复出来的实例不认宿主的任何 `pts/N`。`/dev/pts` 的列表仍只有 core 的编号，拿到的宿主终端不在里面。

## 4. 给嵌入方的控制台

没有宿主终端可给 guest 的宿主（wasm），`-t` 的终端由 core 造：`kernel_pty_console`
（`core/tty/pty.h`）开一个伪终端，大小是 `RunSpec.tty_cols`×`tty_rows`（命令行 `--tty-size
COLSxROWS`，每个宿主都这样解析，默认 80x24），replica 作第一个进程的 0、1、2，并经
`kernel_terminal_inherit` 成为它会话的控制终端（前台组是它的组）；master 是非阻塞的，留给宿主。

| 嵌入方 | 模块 | core |
| --- | --- | --- |
| `vmia.run(args, {terminal: {cols, rows}})` | `vmia run -t --tty-size CxR ...` | `kernel_pty_console` |
| `vmia.input(bytes)`（按键、粘贴） | `vmia_stdin` | 写 master：行规程回显、编辑、^C 发 SIGINT |
| `output.stdout(bytes)` | `wasm_stdio_flush` 每步读 master，写 WASI fd 1 | replica 的输出经输出模式（`\n` 成 `\r\n`） |
| `vmia.resize(cols, rows)` | `vmia_resize` | `TIOCSWINSZ`，变了才给前台组 SIGWINCH |

终端没有"输入结束"：`stdinEnd` 什么也不做，文件尾是键入的 ^D。宿主放掉 master 时会话挂断。
写 master 时满了返回已收下的字节数，嵌入方下一步再给其余的（和标准输入的管道一样）。
Node 的 `node.mjs` 遇到 `-t` 时：自己的标准输入是终端就进 raw 模式、把大小和变化交过去；不是就
把读到的当作键入。检查 V 的 `terminal` 一项：`stty size`、`tty`、`[ -t 1 ]`、`read` 和原生
Linux 伪终端给的一样（`\r\n` 结尾，键入的回显）。

原生宿主的 `-t` 不变：guest 用调用者自己的终端（宿主的行规程，`core/task/sys_process.h`
"Terminals"），`--tty-size` 被忽略。

## 6. 浏览器页面

一个静态页面在浏览器里开一个登录 shell（`/bin/sh -l`，在 `/root`）。文件：

| 文件 | 是什么 |
| --- | --- |
| `runtime/embed/web/index.html`、`page.mjs` | 主线程：顶上一条横幅，给第一次来的人（一行："Linux in your browser tab. Save it, share a link, or open it again on your laptop."，然后 GitHub 和 How it works 两个链接：`site.json` 的 `repo` 和它的 `#readme`，`build_web.sh --repo` 写的，默认 `https://github.com/beordle/vmia`，即安装脚本下载的仓库，`--repo ''` 不要链接；细节不放在屏幕上：按钮的 title、Run locally 后面的 #hint、README；状态栏用平常的话，"Ready: an Alpine Linux shell, running in this tab, …"，隔离与否、`?aot=off` 只写到控制台；手机宽度（640 px 以下）状态单占一行可以折行，按钮折行，不显示 Download & stop；横幅一开始就显示，例子的按钮接在它后面，链接等读到 `site.json` 再插到提示之后，不让横幅等 `site.json`，否则例子先到时横幅还藏着，按钮就丢了，check H 的 examples 会报），终端（xterm.js）、一行状态；把按键、粘贴（xterm.js 的 `onData`，guest 要了就加括号粘贴）、窗口大小（`FitAddon` 加 `ResizeObserver`）发给 worker，把 guest 的字节写进终端 |
| `runtime/embed/web/worker.mjs` | 专用 Web Worker：取 `vmia.wasm` 和根文件系统（压缩的 `rootfs.gzpack`，6.3 节；显示进度），经 `vmia.mjs` 运行 `vmia run -t -w /root rootfs /bin/sh -l`。vmia 不在主线程上跑，guest 再忙页面也不卡。开始前交上预先翻译的代码的索引，模块在 shell 跑起来之后装（发布的映像和页面以前做的），运行中把解释器跑过的块交给翻译器（[39-aot.md](39-aot.md) 第 10 节）；`?aot=off` 全部解释 |
| `runtime/embed/web/downloads.mjs`、`downloads_worker.mjs` | 又一个 Web Worker，只下载和编译提前翻译好的模块；它从不睡，`worker.mjs` 会（39-aot 第 10.2 节） |
| `runtime/embed/web/translator.mjs` | 嵌套的 Web Worker，自己一个 `vmia.wasm` 实例，用里面的翻译器把解释器跑过的块翻译成模块，存下、发回（39-aot 第 10.2 节） |
| `runtime/embed/web/store.mjs` | IndexedDB 里的存放：页面自己做的映像和它们的模块（发布的模块由浏览器的缓存保存，39-aot 第 10.26 节），按翻译器的摘要和内容的摘要（39-aot 第 10.3 节） |
| `runtime/embed/js/vmia.mjs` | 和 Node 共用的嵌入方，没有页面专用的代码 |
| `runtime/embed/web/serve.mjs` | 开发用的服务器，只用 Node：`application/wasm` 等类型，默认带 COOP/COEP（跨源隔离，`SharedArrayBuffer` 以后要用），`--no-isolation` 不带 |
| `runtime/tools/build_web.sh ROOTFS OUT` | 把上面几样、xterm.js、`vmia.wasm`（去掉 DWARF 的 `.debug_*` 段，留下函数名，`tools/wasm_strip_debug.py`：8.4 MiB → 1.3 MiB，浏览器不用为调试信息留内存）、ROOTFS 打成的 `rootfs.pack`，和它的预先翻译的代码（`rootfs.aot`、`rootfs.aot.d/*.wasm`、清单 `rootfs.aot.json`，`tools/aot_wasm_image.sh`，要 Node）放进一个静态目录，任何 web 服务器都能直接服务 |
| `tests/web/` | 检查 H：headless Chromium（Playwright，机器上有才跑） |
| `runtime/embed/web/cloudflare/` | 放到 Cloudflare 上（6.3）：`deploy.sh WEB_DIR [DOMAIN]`，Worker `site.mjs` 从 R2 桶 `vmia-web` 服务这个静态目录 |

vmia 自己的消息（stderr，不经 guest 的终端）在 worker 里给每个换行补上回车（`worker.mjs` 的 `crlf`），否则下一行（提示符）从上一行的末尾那一列开始。Push Back（只在 `?push=URL` 时有这个按钮；`index.html` 里它一开始就是 `hidden`，以前要等 `site.json` 取回来才藏起来，加载时会闪一下）和 Save 被拒绝后按钮重新可用，按键回到终端。保存和载入见 6.5。

页面现在不需要跨源隔离：模块是单线程的 M:1，不用 `SharedArrayBuffer`。两种都测（检查 H）。

### 6.1 为什么用 xterm.js，放在哪里

终端仿真器要处理 VT100/xterm 的控制序列、Unicode 宽度、选择和复制、粘贴、IME、可访问性，自己写
一个是几千行的事，和 vmia 的核心价值无关。xterm.js 是浏览器里事实上的标准（VS Code 等用它），
MIT 许可，ES 模块，不依赖别的包。

- **版本**：`@xterm/xterm` 6.0.0、`@xterm/addon-fit` 0.11.0，固定在 `runtime/third_party/xterm/UPSTREAM.txt`，
  里面有 npm 压缩包和每个文件的 SHA-256。
- **许可证**：MIT，原文在 `LICENSE`（xterm）和 `LICENSE-addon-fit`，随页面一起发布（`vendor/xterm/`）。
- **大小**：`xterm.mjs` 337 KiB（压缩前；gzip 后约 85 KiB），`xterm.css` 7 KiB，`addon-fit.mjs` 2 KiB。
  相比 `vmia.wasm`（发布的 1.3 MiB）和 Alpine 的 `rootfs.pack`（7.7 MiB）不算小，但只占页面内存的一小部分。
- **不用 CDN**：页面离线、在内网、在任何静态服务器上都一样；版本不会在背后变；
  不向第三方泄露谁打开了页面。
- **新依赖**：只是页面的，不进任何 worker，不进 C 代码。Playwright 只是测试用的机器工具，不进仓库。

### 6.2 检查 H

`tests/web/run.sh` 构建静态目录，用 `serve.mjs` 服务两次（跨源隔离和不隔离），Playwright 依次驱动 headless Chromium、Firefox 和 WebKit（`ENGINES=chromium,firefox,webkit` 可选其中几个；视口 1000x620，`deviceScaleFactor` 1），每一行以引擎名开头，shell 的行再写隔离或不隔离。没装的引擎说 "ENGINE: skipped: ENGINE not installed"（检查 H 的结论里也列出），三个都没有时整个 H 跳过。每个引擎：等提示符；`ls / | wc -l` 是 17；`printf '%.3f\n' 3.14159` 是 3.142；`tty` 是 `/dev/pts/0`；`sleep 10` 后 ^C 立刻回到提示符；粘贴一行（在一个临时的输入框里 Ctrl+C 复制，到终端里 Shift+Insert：浏览器自己的粘贴事件。脚本造的 `ClipboardEvent` 在 Firefox 里 `clipboardData` 是空的，所以不再用它）；缩小窗口后 `stty size` 是终端的新大小；截图 `OUT/page.png`（其他引擎 `OUT/ENGINE-page.png`）；Push Back（`?push=`，只在隔离的那页）；然后 6.5 的保存和载入，隔离和不隔离各一次。然后 Wisp、预先翻译的代码（两次访问，39-aot 第 10.4、10.5 节）、桌面的三种画法和丢失后的退路。
没有 Node、`VMIA_TEST_ROOTFS`、Playwright 或任何一个浏览器时跳过。

**各引擎的结果**（2026-12-14，本容器，Playwright 1.63：Chromium 158、Firefox 155、WebKit 26.6；后两个用同一个 Playwright 装的，在 `/opt/pw-extra`，链接进 `PLAYWRIGHT_BROWSERS_PATH`，没有动原来的 Chromium）：

| | Chromium | Firefox | WebKit |
| --- | --- | --- | --- |
| 终端、^C、粘贴、改大小，隔离和不隔离 | 过 | 过（粘贴见上） | 过 |
| Push Back，保存和载入（6.5），隔离和不隔离 | 过 | 过 | 修后过（6.5 节，"WebKit 里载入卡在 Loading…"） |
| 页面里的 GPU（`/usr/lib/vmia`） | 有（SwiftShader 上的 WebGPU/WebGL2） | 没有：headless Firefox 没有 WebGL2，驱动的拒绝那一步不做 | 没有：worker 里没有 WebGL2 |
| Wisp | 过 | 过 | 过 |
| 预先翻译的代码，两次访问 | 过 | 过 | 修后过（下面） |
| 桌面：WebGPU → WebGL2 → 2D | 三种都画；WebGPU 丢了退到 WebGL2，WebGL2 丢了退到 2D | 没有 WebGPU、WebGL2：退到 2D，画、点、键都过；丢失的两项没有可丢的 | 同 Firefox |

WebKit 上找到并修了的（都是我们的）：WebKit 在 IndexedDB 里存不下 `WebAssembly.Module`，它不报 `DataCloneError`，而是让事务以空错误（`null`）中止；`store.mjs` 只认 `DataCloneError`，于是页面里翻译出的东西一个也没留下，翻译器还在 `error.message` 上再抛一次（`null is not an object`），三个区域都算失败。它在临时会话里（Playwright 的上下文、无痕窗口）也存不下 `Blob`。现在任何失败都退到只存字节，再退到存 `Uint8Array`；第二次访问 6 个模块、3 个页面做的映像都来自存储。

没验证：真正的 Safari（macOS、iOS）、别的操作系统上的 Firefox、有 GPU 的 Firefox 和 WebKit（WebGL2、WebGPU 的画法在它们上面没跑过）、手机和平板（触屏键盘、iOS 的 WKWebView），真正的 GPU 下的渲染，以及在公网上的加载时间（`rootfs.pack` 未压缩，靠服务器的 gzip；本机和 Chromium 模拟限速下的数字在 39-aot 第 10.5 节）。

### 6.3 部署到 Cloudflare

`sh runtime/embed/web/cloudflare/deploy.sh WEB_DIR [DOMAIN]`：`sync_r2.py` 让 R2 桶 `vmia-web`
正好装着 `build_web.sh` 目录里的文件（路径里有以点开头的部分的不传，例如 `.build`；对象的 ETag
已是文件的 MD5 就不再传；构建不再产生的对象删掉），再部署 Worker `site.mjs`（`wrangler.jsonc`），
有 DOMAIN 时挂在这个自定义域名上（域名的 zone 要在同一个账户里），没有时在 workers.dev 上。
凭据是 `CLOUDFLARE_API_TOKEN` 和 `CLOUDFLARE_ACCOUNT_ID`（R2 用 REST 接口，Worker 用 wrangler）。

- **为什么是 R2 而不是 Workers 静态资源**：静态资源一个文件最大 25 MiB，`vmia.wasm` 加上以后的 AOT
  映像会超过；静态资源的上传要用一次上传会话发的 JWT，而 R2 的对象接口只用账户的 API token，
  在凭据由代理注入的环境里（云端会话）也能用。
- **Worker 只做静态服务**，`/s`（分享的会话，6.7 节，另一个桶）和 `/ticket`（下面）除外：按扩展名给
  类型（`application/wasm` 是 `compileStreaming` 要的），ETag 和条件请求交给 R2（`onlyIf`），区间请求
  也交给 R2（206），拒绝 `..` 和以点开头的路径（404），百分号编码不对的路径（`/%E0%A4%A`）是 400，
  以前 `decodeURIComponent` 抛出成了 500。不加 COOP/COEP：页面不需要（6 节开头）。
- **缓存**（`site.mjs`，`tests/web/site_unit.mjs` 用 R2、Cache API 的替身查）：
  - 名字就是内容摘要的文件（`rootfs-SHA256.pack`、`rootfs.aot.d/SHA256.wasm`）给
    `public, max-age=31536000, immutable`：浏览器一年不再问。
  - 别的文件（`index.html`、`page.mjs`、`worker.mjs`、`vmia.wasm`、`vendor/xterm/*`、`rootfs.pack`、
    `rootfs.aot`、`*.json`……）仍是 `no-cache`：它们的名字不随内容变，长缓存会让一个页面拿到新的
    `page.mjs` 和旧的 `worker.mjs`。没有把它们改成带版本的路径：那要改页面按什么相对路径找文件
    （`page.mjs`、`worker.mjs`、测试），而另一项工作正在改这两个文件怎样启动 vmia。
  - 两类都经 Cloudflare 数据中心的缓存（Workers 的 Cache API，`caches.default`）：键带站点的版本
    `SITE_VERSION`（`deploy.sh` 用 `sync_r2.py` 打印的整站摘要部署 Worker；不可变的文件的键不带版本），
    命中、`If-None-Match` 的 304、区间都由缓存回答，不读 R2；部署改变了站点就改变了所有的键，不会
    有旧的内容从缓存出来。整份的 200 回答时 `tee` 一份放进缓存（`waitUntil`）。没有 `SITE_VERSION`
    （或在 workers.dev 上，那里没有缓存）时只缓存不可变的文件。
  - Worker 本身每个请求都运行：在自定义域名上 Worker 在缓存前面，Cloudflare 不允许缓存规则绕过它。
    想让不可变的包连 Worker 都不经过，可以把它们放到一个开了公开访问的 R2 桶的自定义域名上（Cloudflare
    的缓存在前面，要给那个桶配 CORS），`site.json` 的 `pack` 写成那个 URL；没有做。Workers 免费计划
    一天 10 万个请求，一次访问页面大约 25 个请求（页面、模块、wasm、包、AOT 模块），上线前应在付费计划上。
- **安全头**（`headers.mjs`，Worker 和 `serve.mjs` 都发，所以检查 H 在同一个策略下跑页面）：
  `content-security-policy`：`default-src 'self'`，`script-src 'self' 'wasm-unsafe-eval'`（vmia.wasm 和
  AOT 模块从字节编译），`worker-src 'self' blob:`，`connect-src 'self' https: wss: blob: data:`（`?restore=`
  可以取任何 https 的快照，`?wisp=` 任何 wss 中继；`serve.mjs` 再加 `http: ws:`，本机的中继和服务器），
  `img-src`/`media-src` 加 `blob: data:`，`style-src 'self' 'unsafe-inline'`（`index.html` 和 xterm.js
  的内联样式），`object-src 'none'`，`base-uri 'none'`，`form-action 'none'`，`frame-ancestors 'self'`；
  另有 `x-frame-options: SAMEORIGIN`、`x-content-type-options: nosniff`、
  `referrer-policy: strict-origin-when-cross-origin`。有内联模块的两页（`mini_desktop.html`、
  `probe/index.html`）的 `script-src` 加 `'unsafe-inline'`。检查 H：页面带着这个策略；每个引擎的所有
  页面（shell、Wisp、AOT、保存载入、分享、桌面的三种画法）结束时控制台上没有策略拒绝的报告，文档上
  没有 `securitypolicyviolation`。`'wasm-unsafe-eval'` 要 Chrome 97、Firefox 102、Safari 16 以后的浏览器；
  更老的 Safari 上页面编译不了 wasm。
- **中继的票据**（40-wisp.md 7.2 节）：`GET /ticket` 给站点默认的 Wisp 中继签一张 120 秒的票据
  （`handleTicket`，`serve.mjs` 用同一个函数，`--ticket-secret-file`），密钥是 Worker 的 secret
  `WISP_TICKET_SECRET`，和中继的同值（`runtime/embed/wisp/cloudflare/set_ticket_secret.sh` 一次放进两个
  Worker），每个客户端每分钟 30 张（限流绑定 `TICKETS`）。页面构建时 `build_web.sh --wisp
  wss://proxy.wisp.me/ --wisp-ticket /ticket` 把两者写进 `site.json`。检查 H：Node 中继只收票据，
  `serve.mjs --site-json` 让页面默认用它，shell 里 `wget` 经它取到本机 HTTP 服务器的回答；同一个中继
  用 `?wisp=` 给（没有票据）时 `wget` 失败、中继记下拒绝（只在 Chromium 里）。
- **压缩的根**：`build_web.sh` 把 `rootfs.pack` 再放一份 gzip 的 `rootfs.gzpack`（Alpine 的 minirootfs：8.0 MB 到 3.5 MB），
  `site.json` 的 `packed` 给它的名字和解开后的大小（`{url, size}`）；worker 取它，浏览器的 `DecompressionStream`
  边下边解，直接写进实例。由页面解而不是用 `Content-Encoding`：不要服务器配合，任何静态服务器都一样，而且
  解开后的大小事先知道（压缩传输时 `Content-Length` 是压缩后的，没法先在实例里留好位置）。用 gzip 而不是更小的
  brotli（2.9 MB）或 zstd（3.0 MB）：只有 gzip 是各浏览器都能在脚本里流式解的。名字不以 `.gz` 结尾：有的服务器
  会把 `.gz` 当成编码发，到页面时已经解开了。浏览器没有 `DecompressionStream`、站点没有这个文件，或取不到时，取
  `rootfs.pack`。`rootfs.pack` 和 `rootfs-SHA256.pack` 留着：按区间读的根（`?lazyRoot=`、`?restore=`）和快照的
  `--root-source` 要原样的字节。解开的内容由 gzip 的 CRC-32 和大小核对。
- **按内容命名的根**：`build_web.sh` 把 `rootfs.pack` 再放一份 `rootfs-SHA256.pack`（硬链接，名字是
  内容的 SHA-256），写进 `site.json` 的 `pack`。页面把它的绝对 URL 作为快照的 `--root-source`（6.5 节）；
  worker 取不带版本的 `rootfs.gzpack` 或 `rootfs.pack`（同一次构建里是同一份内容，部署一起上传）。让 worker 也按这个 URL 取包时，
  WebKit 里跨源隔离（`vmia-mt.wasm`）打开分享链接的恢复偶尔停在 "Loading…"（`tests/web` 的复现：
  8 次里 2 次；取 `rootfs.pack` 时 10 次里 0 次，基线也是 0 次）：所有请求都已完成，卡在多线程的恢复里，
  原因没有查明（`TODO.md`）。页面开着时站点重新部署，之后的快照可能记旧包的 URL 而用的是新包，
  `vmia restore` 取到的包 SHA 对不上就拒绝并说明，不会恢复错。以前记的是不带版本的 `https://play.wisp.me/rootfs.pack`，而 `vmia restore`
  只接受 SHA-256 和快照里记的一样的包（`cli/restore_root.c`），所以每次重新部署 `rootfs.pack`，
  之前保存或分享的会话在本机都恢复不了。`rootfs.pack` 仍在（测试、单文件 HTML、旧的链接用它）。
  `sync_r2.py` 不删构建不再产生的 `rootfs-*.pack`，从第一次发现它不再构建起留 8 天（分享 7 天，加
  一天余量），记在桶里的 `.sync/retired.json`（以点开头的键 Worker 不服务、同步不删）；过了才删。
  `tests/web/sync_r2_unit.py`（检查 H 先跑）查发什么、删什么、留什么。浏览器里打开分享链接时页面用
  的是当前的包，SHA 不同时照旧 `--remap /`（6.5 节），没有改成取快照记的那个包。
  **AOT 文件**：快照不依赖它们（`core/snapshot` 里没有 AOT 的东西；恢复的页面不取发布的映像，
  模块按 guest 代码的摘要找，找不到就解释执行），所以不需要保留旧的；`rootfs.aot.d/` 下的模块名本来
  就是内容的 SHA-256。
- **同步，不是追加**：第一版逐个文件 `wrangler r2 object put`，每个文件 3 秒多，而且旧文件留在桶里；
  一次把构建目录下一个子目录的 `.build`（编译产物）也传了上去，公开可读。现在桶里只有这次构建的文件，
  没变的不传（AOT 模块的名字是内容哈希，换翻译器才会重传）。

现在的构建：`build_web.sh --wisp wss://proxy.wisp.me/ --wisp-ticket /ticket --repo https://github.com/OWNER/REPO ROOTFS OUT`
（仓库是 `https://github.com/beordle/vmia`；`site.yml` 给的是工作流所在的仓库），部署：`deploy.sh OUT play.wisp.me snap.wisp.me`。这两步现在由
`.github/workflows/site.yml` 对每个版本标签做（51-release.md 第 4.3 节）：公开站点和它给出的安装脚本跟着
Release 走，不从 main、也不从某个人的检出部署；手动部署只用于别的 Cloudflare 账户或本地试验。检查 H：横幅是一行，默认构建的站点链接到 `https://github.com/beordle/vmia`，
`site.json` 有别的 `repo` 的页面上链接到它；#hint 一开始藏着，点 Run locally 才出来，里面有 curl 和 PowerShell 两行；没有 `?push=` 时 Push Back 藏着。

2026-12-08 部署在 `https://wisp.me/`：headless Chromium（经本容器的代理）3.1 秒出提示符
（含下载约 17 MiB），`cat /etc/alpine-release` 是 3.21.3，`ls / | wc -l` 是 17，`crossOriginIsolated`
是 false。这时页面还是解释器（AOT 进页面是另一步，39-aot.md）。

同一天带上 AOT（39-aot.md 第 10 节）和 Wisp（40-wisp.md）重新部署，中继在 `wss://proxy.wisp.me/`：
`https://wisp.me/?wisp=wss://proxy.wisp.me/` 在 headless Chromium（经本容器的代理）4.4 秒出提示符，
`apk add tree` 经中继取两份 APKINDEX、装上 tree 并返回 0，`tree -L 1 /` 列出 18 个目录。

### 6.4 页面上次停在哪一步

iPhone 的 Safari 打开带 AOT 的页面会自己刷新（“此网页已刷新”），`?aot=off` 不会；桌面 Safari 和
Chromium 都正常，2026-12-08 之前的版本也一样刷新。手机上没有控制台，所以页面自己记：`page.mjs`
把每一步（页面载入和 userAgent，`vmia.wasm` 编译和实例化，根文件系统，每个 AOT 模块取到或从
IndexedDB 来、编译完，shell 启动，翻译器启动和每次构建，运行中块的计数）连同时间写进
`localStorage` 的 `vmia.trail`（最多 40 条），`pagehide` 时记下这次访问正常结束。下次打开时，
上次没结束的，终端上用黄字写 “The last visit stopped unfinished after: …” 和最后 8 步（控制台
也写，`globalThis.vmiaLastVisit` 是整条记录）。WebContent 进程被杀不会有 `pagehide`，所以最后一步
就是崩之前做到的地方。

第一次在 iPhone 上（同一天）：每次都停在 “code made ahead of time taken: 6 modules, 0 failed” 之后，
没到 “shell started”，也就是 shell 的第一个时间片里：模块的实例化（`vmia.mjs` 的 `#aotLoad`，
同步的 `new WebAssembly.Instance`），或者第一次跑映像里的块。所以 `vmia.mjs` 的 `load` 第二个参数
可以带 `aotModule(name, functions, state)`，每个模块实例化之前和之后各说一次，记进 trail；
`vmia.run` 之前记 “starting the shell”。

结果和改法见 39-aot.md 10.7 节：JavaScriptCore 在 iOS 上死在实例之间的 `return_call_indirect`。

再加两个开关把可疑的部分一个个拿掉：`?preload=off` 不在 shell 开始前取、编译全部发布的模块
（块第一次要跑时再按模块取，`vmia.mjs` 本来就会），`?translate=off` 不开翻译器（第二个
`vmia.wasm` 实例）。本地 Chromium 三种都 0.5 秒到提示符。iPhone 上的结果还没有。

### 6.5 保存和载入

页面的栏上：**Share link**（6.7 节）、**Download**（下面说的 Save：拍下正在跑的会话，下载成 `session.vmia-snap`，会话接着跑）、**Download & stop**（下面的 Save & stop：拍完不再跑，同 `vmia snapshot --exit`）、**Open file…**（下面说的 Load：选一个文件，或把文件拖到页面上）、**Run locally**（展开栏下的 #hint，一开始藏着）。#hint 写着怎样在本机接着跑：Linux 和 macOS `curl -fsSL https://HOST/install.sh | sh`，Windows（PowerShell）`irm https://HOST/install.ps1 | iex`，然后 `vmia restore session.vmia-snap`。

- **Save** 和原生的 `vmia snapshot` 写同一种快照（`snapshotAsync`，`vmia.wasm` 的 `vmia_snapshot_take`）。拍不了时状态栏写 core 的原因（"vmia: no snapshot: …"），会话接着跑，按键回到终端。快照在模块的内存里做成，再一段一段（4 MiB）交给一个 `Blob`（`Vmia.snapshotBlob`；线程版的共享内存先逐段复制），JavaScript 里没有整份的副本；页面用 `blob:` 链接下载它。页面给 vmia `--root-source` 自己的 `rootfs.pack` 的绝对 URL，所以原生的 `vmia restore` 不给 `--root` 也找得到根（11-snapshot.md "根从哪里来"）。
- **Load** 先问一句（有会话在跑时），然后起一个新的 worker：`vmia restore --root rootfs`，快照从文件里按恢复要读的地方读（worker 里的 `FileReaderSync`，不先把整个文件读进 JavaScript），恢复是 eager 的，之后不再读它。快照是页面的，或者原生 vmia 拍的，只要 CPU 基线允许：页面的翻译器没有 AVX 和 PCLMULQDQ，所以 `--cpu x86-64-v2` 的能载入，默认基线（`x86-64-v3-crypto`）的不能，页面写 core 的原因（"the guest cannot run on this CPU: … pclmulqdq"）。根是另一种（宿主目录）时再试一次 `--remap /`，用页面的 `rootfs.pack` 按路径找文件，状态栏说明。载入失败时原因写在终端上（红字）和状态栏里，不会留下空白的终端；不是快照的文件说 "… is not a vmia snapshot"。用管道而不是终端拍下的程序载入后，页面自己回显、换行（和 `?restore=` 一样）。
- **大小**：一个 shell 的快照 1.1 MiB（隔离和不隔离都一样），Chromium 里拍 17 到 28 ms，从点击到文件 170 ms 左右；WebKit 拍 42 到 244 ms。载入它 400 到 650 ms（其中恢复 110 到 230 ms）。原生的 `vmia restore` 第一次要取 7.7 MiB 的 `rootfs.pack`，本机 300 到 450 ms。
- **桌面**：`?gui=` 的会话也能 Save（GPU 的状态见 63-gpu-snapshot.md）；Share link 对它还关着。
- **上限**：Save 在 wasm32 的 4 GiB 地址空间里做快照，guest 的内存也在里面；快照的内存池写好一块（256 KiB）就移到 JavaScript 一边（11-snapshot.md "恢复之后再存"），一个进程的快照也是，其余的节在里面；`Blob` 由浏览器存放。Load 不受文件大小限制（按段读），但恢复出来的 guest 内存同样在那 4 GiB 里。
- **跨源隔离**：两种都行，都测：隔离时用线程版的 `vmia-mt.wasm`，不隔离时用 `vmia.wasm`。
- **检查 H**（`tests/web/page.mjs` 的 `saveAndLoad`，每个引擎、隔离和不隔离各一次）：打开着驱动文件时拒绝并给出 core 的原因（有 GPU 时）；Save，页面里的 shell 接着跑；原生 vmia 在空的 `VMIA_HOME` 里不给 `--root` 恢复它（从页面的服务器取 `rootfs.pack`），shell 的变量、目录、umask、`/dev/pts/0` 都在；载入一个不是快照的文件；把 `session.vmia-snap` 载回页面，shell 接着跑；计数程序（`tests/matrix/counter.c`，和 `tests/migrate/across.py` 的一样）在页面里第 2 拍时 Save & stop，原生恢复从第 3 拍数到 DONE，没有缺也没有重复；原生 vmia（`--cpu x86-64-v2`）第 2 拍时拍下的计数程序在页面里从第 3 拍数到 DONE；默认基线的那个被拒绝，页面给出原因。只有 x86-64：页面的 `vmia.wasm` 有 AArch64 的 worker（`wasm_aarch64.c` 也记 `--root-source`），但页面还没有 AArch64 的根，这里也没有 AArch64 的原生 vmia 可以对照，没有测。
- **WebKit 里载入卡在 "Loading…"**（2026-12-14 查清）：检查 H 在 WebKit 里时常（大约三次里一次）在 "save" 那组超时（`page.waitForFunction: Timeout 120000ms`），Chromium 和 Firefox 不会。超时的是 Load 或分享链接的另一个访客等 `vmiaLoaded`：新 worker 取完 `rootfs.pack`，进了 `Vmia.load`，停在 `await WebAssembly.instantiate(AOT_TRAMPOLINE, …)`，那个 promise 既不兑现也不拒绝，worker 的事件循环照常转（之后在同一个 worker 里再做同样的异步 instantiate、`WebAssembly.compile` 都在毫秒内回来）。七次卡住都在这一处，从没卡在后面对已编译模块的 `WebAssembly.instantiate(compiled, imports)`。单独的页面里反复起 worker、做同样的 instantiate（几千次，加上内存压力、在编译中途终止上一个 worker）没有复现，所以是 JSC 里异步实例化字节的那条路（先 `validateAsync`，再在延迟任务里实例化，两张 `DeferredWorkTimer` 的票）在某种时机下丢了完成，具体哪里没有查到。修法：跳板只有 71 字节，`Vmia.load` 和线程版的帮手（`mt_worker.mjs`）都改成同步的 `new WebAssembly.Module` / `new WebAssembly.Instance`（哪个浏览器都不限制这么小的同步编译，主线程也不限）。WebKit 只跑 Save 和 Load 那组（隔离和不隔离，`page.mjs` 的其余步骤跳过）：修之前 23 次里 7 次卡住；修之后 18 次都过（其中 8 次带着日志）。卡住的里面有隔离（线程版 `vmia-mt.wasm`）时另一个访客打开分享链接，状态栏停在 "Loading …"：另一个分支给 TODO.md 记的"WebKit 里线程版恢复分享链接有时停在 Loading…"多半就是它。没验证：真正的 Safari；预先翻译的代码的模块（`worker.mjs` 的 `WebAssembly.compile(bytes)`）和翻译器（`translator.mjs`）也走异步编译字节，WebKit 在 AOT 那一步开头不动的情形可能同源，这里没有复现过，没改。

### 6.6 拖进来的 Linux 程序和示例

拖到页面上（或用 Load… 选）的文件以 `\x7fELF` 开头时不当快照载入，而是在页面的 shell 里运行：`page.mjs` 先读 ELF 头，只收 64 位小端的 x86-64（`e_machine` 62）和 AArch64（183）；`PT_INTERP` 指向 glibc 的加载器（`ld-linux…`）时不运行，在终端和状态栏里说明：它要 glibc，页面的根是 Alpine，只有 musl，请静态链接或用 musl 构建。别的机器、32 位、大端的文件同样说明原因。能运行的写进 guest 的 `/tmp/NAME`（权限 0755，`worker.mjs` 的 `drop_file`，`Vmia.writeTmpFile`），然后在提示符处输入 `/tmp/NAME` 回车，和人敲的一样：输出在终端里，^C 照常。同一个 `vmia.wasm` 按 ELF 头选 x86-64 或 AArch64 的翻译（`wasm_x86_64.c` 的 `GUEST_AARCH64`），所以 AArch64 的静态程序在 x86-64 的 Alpine 根上也能跑。没有 shell 时（载入的是用管道拍下的程序、Save & stop 之后、桌面）不运行，说明原因。

示例：`runtime/guest/examples/`（`sources.txt` 的 `guest-examples`，现在一个 `hello.c`：打印 `uname` 的机器名和 pid）由 `tools/build_web.sh` 用 zig 静态编译成 x86-64 和 AArch64 两份（`examples/hello-x86_64`、`hello-aarch64`，各 20 KiB 左右）和清单 `examples/examples.json`；横幅上的按钮取来运行它们，同上面的路径。仓库里不放二进制文件。没有 zig 时 build_web 说没有示例，页面不显示按钮。

检查 H（`tests/web/page.mjs` 的 `elfCases`，每个引擎，隔离的那页）：横幅的 x86-64 按钮，Load 选上 AArch64 的示例，各自输出 `Hello from a static x86_64/aarch64 Linux program` 并回到提示符；宿主自己的 glibc `/bin/true` 被拒绝并说明 glibc 和 musl。

### 6.7 分享链接

**Share link** 先问一句（一行：快照里有这个会话里程序的全部内存，包括敲进去的东西和里面的秘密，拿到链接的人在过期前都能打开它，要上传吗？），然后和 Download file 一样拍一个活的快照（会话接着跑），`POST` 到网站的 `/s`，栏下出现一行：链接（`https://play.wisp.me/?restore=https://play.wisp.me/s/ID`）、Copy、Delete now、过期时间，以及标明"给你自己的会话"的原生一行命令：Linux 和 macOS `curl -fsSL https://HOST/install.sh | sh -s -- --restore URL`，Windows `& ([scriptblock]::Create((irm https://HOST/install.ps1))) -Restore URL`，装好以后 `vmia restore URL`（安装脚本不在这里写，另有人做）。

**信任模型**：打开分享链接默认在浏览器里恢复，页面就是沙箱：别人的快照在访客的标签页里跑，碰不到访客的文件，网络只有页面的 Wisp 中继给的那些。原生的 `vmia restore URL` 以本人的身份、带着本人的文件跑程序（Linux worker 不是安全边界，AGENTS.md），所以页面把那几行命令标成给自己的会话的，旁边写着只打开自己做的链接。

**`?restore=URL`**：页面取整个快照（`fetch`，任何 http 或 https 的 URL，跨源的要有 CORS，`/s` 给 `access-control-allow-origin: *`），然后和 Load 一样恢复（6.5 节：eager，按段读，根按 SHA-256 配，不配时 `--remap /`）。取不到（404：过期、删了、写错）或者恢复不了时，原因写在终端上和状态栏里，不会是空白的终端。原来按区间懒读的恢复还在，`?restore=URL&lazy=1`。

**恢复后的屏幕**（2026-12-14 修）：以前打开分享链接（或 Open file… 载入会话）后终端一片空白，按一个键才出提示符。页面的终端是新的（`terminal.reset()`），快照里没有屏幕的内容（屏幕是 xterm.js 的，不是 guest 的），shell 停在读键上，什么也不写。真的终端接上一个跑着的会话时（dtach、abduco 接上时发 SIGWINCH；Linux 上终端仿真器可以对 master 用 `TIOCSIG`）告诉前台进程组窗口变了，shell 重画提示符和正在编辑的行，全屏程序重画屏幕。原来缺两样：(1) `TIOCSWINSZ` 只在大小变了时发 SIGWINCH（同 Linux），同样大小的窗口打开链接就没有信号；现在恢复出的控制台接上页面的终端时调 `kernel_pty_console_attached`（`core/tty/pty.h`）：设大小，不管变没变都给前台组发 SIGWINCH，`wasm_x86_64.c`、`wasm_aarch64.c` 经 `wasm_stdio_attached` 调它；(2) 就算发了也到不了 shell：恢复的进程表里每个进程的宿主都清成 0（`snapshot_process_table.c` 的 `take_record`），WebAssembly 的 worker（还有 `esp32_x86_64.c`）只给非首进程重新 `kernel_ptable_set_host`，首进程（shell，pid 1）的宿主一直是 0，`signal_group` 跳过宿主为 0 的进程，所以恢复后发给 shell 所在进程组的信号（SIGWINCH、终端的 SIGINT、`kill(0, …)`）都丢了；改法是首进程也 set_host。检查 H 的 `shareCase`：另一个访客打开链接后，不按键，屏幕上就有提示符。原生 `vmia restore` 接到调用者的终端上时同样空白、要按键（大小变了的话 pty_bridge 发的 SIGWINCH 能让它重画）：根因是 `linux_x86_64.c` 的 `run_on_dispatch_stack` 仅在 `program != NULL` 时才检查 `kernel_signal_deliverable`，且 `shadow_x86_64.c` / `shadow_aarch64.c` 的 `shadow_resume` 未消费 `thread->interrupted`，导致恢复主线程启动前 `kernel_pty_console_attached` 排入的 `SIGWINCH` 在进入首条 guest 指令前未被投递；现已统一在 `run_on_dispatch_stack` 与 `shadow_resume` 入口检查并投递待决信号。

**有程序在跑的会话也能分享**：shell 前台有程序（`top`、`vi`、一个循环里的 `sleep`）时快照是多进程的会话，第一节是 `SNAPSHOT_SESSION`（14），不是 `SNAPSHOT_HEADER`；`/s` 的检查（`snapshots.mjs` 的 `sectionWalker`）以前只认后者，上传得到 400 "its first section is not its header"。现在两者都认，后面照样要正好铺满到结束节；`snapshots_unit.mjs` 加了一例，原生 `vmia snapshot` 拍的一个两进程会话（`tests/web/snapshots_unit.mjs FILE`）也过。

**分享通知里的随机数**：通知还说，打开链接的每个人都从同一个状态接着跑，程序的随机数生成器也一样，接下来给每个人同样的数（90-known-defects.md：恢复时不清零 `MADV_WIPEONFORK` 的内存，用户态的生成器不会重新播种）。没有在 core 里修。

**端点**（`runtime/embed/web/cloudflare/snapshots.mjs`，Worker `site.mjs` 和开发服务器 `serve.mjs` 用的是同一份代码，后面是一个有 R2 方法的存储：Worker 里是 R2 桶 `vmia-snapshots`，`serve.mjs` 里是一个目录，`--shared DIR`）：

- `POST /s`，正文是快照，要有 `Content-Length`：`201 {id, url, link, token, size, expires}`。正文边流边查：开头必须是快照头（`VMIASNAP`、今天的恢复认的格式 3、0），之后是一节一节（u32 类型、u32 标志、u64 长度、内容）正好铺满正文：第一节是快照的头一节（`SNAPSHOT_HEADER`），最后一节是空的结束节（`SNAPSHOT_END`），正好在末尾（`sectionWalker`，按任意分块查；`core/snapshot/snapshot.h` 的格式，原生和页面拍的都是这样）；长度和说的一样，否则不存（400）；没有长度 411，超过上限 413。各节的内容不查：快照可以装任何内存，所以这挡不住把任意字节包成一个合法的框架上传，只让上传的东西不能直接当别的文件用（还有 `content-disposition: attachment`、`nosniff`）。别的网站的页面（`Origin` 不是网站自己的或 `PAGE_ORIGIN`）上传：403。
- `GET`/`HEAD /s/ID`：`Range: bytes=A-B` 或 `A-` 给 206 和 `Content-Range`（原生的 `vmia restore URL` 就这样按需读），区间不对 416，`If-Match` 不符 412，没有或过期 404。`cache-control: private, no-store`，`x-vmia-expires` 是过期时间。
- `DELETE /s/ID`，`Authorization: Bearer TOKEN`：204；令牌不对 403。令牌只在上传的回答里给一次，存的是它的 SHA-256。
- 没有列表：`GET /s` 是 404。ID 是 128 位随机数（base64url 的 22 个字符）。

**限制**：

- 大小上限 16 MiB（以前 64 MiB）。量的：页面里一个 shell 的快照 1.14 到 1.18 MiB（检查 H），原生 busybox sh 的 1.13 MiB；横幅上的示例程序（`examples/hello-*`，各 20 KiB）跑过以后只多它的大小；guest 写的文件按压缩后的大小进快照（1 MiB 随机字节多 1 MiB，4 MiB 的零几乎不多）。16 MiB 是这些，加上 `apk update` 的两个索引（约 3 MiB）和几个小包；装了大东西（python3 连依赖约 50 MiB）的会话用 Download file，不用链接。
- 7 天过期：每次读都看上传时存下的时间，过期就删掉并回答 404；没人读的由桶的生命周期规则删（`deploy.sh` 加一条 `s/` 前缀 7 天的规则）。
- 每个客户端每分钟 10 次上传：客户端是 IPv4 地址或 IPv6 的 /64（`ticket.mjs` 的 `clientKey`：一个用户的 IPv6 地址在 /64 里随便换，按整个地址计数等于不限）。有 Workers 的限流绑定（`wrangler.jsonc` 的 `ratelimits`，`UPLOADS`）时用它，没有时（`serve.mjs`）用 isolate 内存里的计数，只是尽力而为（一个 isolate 只是许多个里的一个，活几分钟）。限流绑定本身也是按位置近似计数的。
- 每天的字节预算：全站 4 GiB（`SHARE_DAILY_BYTES`），一个客户端 128 MiB（`SHARE_CLIENT_DAILY_BYTES`），按 UTC 日计。上传先按 `Content-Length` 预留，不存（格式不对、断了）就还回去；超了是 503，说明今天不收了或这个地址今天到了上限。计数在一个 Durable Object（`ShareBudget`，按名字 `global` 只有一个实例；它的调用一个接一个地跑，存储是强一致的，两个上传不会同时拿到最后的字节），SQLite 后端（免费计划只有这种）。为什么不用 KV：KV 是最终一致的，同一个键每秒最多写一次，计数会丢。4 GiB 一天约 3500 个 shell 会话，7 天最多存 28 GiB（R2 每月约 0.4 美元）；一个地址 128 MiB 让一个人用不完一天的预算，`serve.mjs` 和测试用内存里的同一份逻辑（`MemoryBudget`）。
- **分享自己的主机**：`SHARE_ORIGIN`（例如 `https://snap.wisp.me`，同一个 Worker 的第二个自定义域名，`deploy.sh WEB_DIR play.wisp.me snap.wisp.me`）设了时，快照的 URL 在那个主机上，那个主机只回答 `/s`（别的都是 404：不是页面，不签票据）；页面主机上的 `GET`/`HEAD /s/ID` 308 到那里（旧链接还能用，`fetch` 和原生的 `core/fetch` 都跟重定向）。页面照旧 `POST` 到自己的 `/s`（同源，不用 CORS），回答里的 `url` 在分享的主机上、`link` 在 `PAGE_ORIGIN` 上；Delete now 是到分享主机的跨源 `DELETE`（`OPTIONS` 允许 `DELETE` 和 `authorization`）。为什么：谁都能上传的东西不在页面的源上，页面的源（cookie、存储、被安全浏览之类列入黑名单的风险）和它们分开。

**检查 H**（`tests/web/page.mjs` 的 `shareCase`，每个引擎、隔离和不隔离各一次，在 6.5 的 Save 之后，shell 里有 `V=saved-42`）：点 Share link（对话框自动答是），得到链接，栏下有原生命令，页面里的 shell 接着跑；在另一个浏览器上下文（另一个访客）里打开链接，shell 在那里接着跑（变量、目录、umask、`/dev/pts/0`）；原生 vmia 在空的 `VMIA_HOME` 里 `vmia restore URL`，不给 `--root`，按区间读快照、取 `rootfs.pack`，接着跑；Delete now 以后 URL 是 404，再打开链接终端上写着 404。2026-12-14，Chromium 158、Firefox 155、WebKit 26.6，隔离和不隔离都过：快照 1.14 到 1.18 MiB，上传 11 到 45 ms，从点击到出现链接 96 到 251 ms；另一个上下文打开链接到 shell 接着跑 0.5 到 1.1 秒（其中恢复 105 到 221 ms）。端点自己的单元测试 `tests/web/snapshots_unit.mjs`（`tests/web/run.sh` 先跑它）查上传、区间、条件请求、过期、删除、令牌、大小、格式、限流。

**没做的、没跑过的**：没有部署（桶、生命周期规则、限流绑定的 `namespace_id`、Durable Object 的迁移、第二个自定义域名都没在 Cloudflare 上建过，`deploy.sh` 的那几行没跑过）；Workers 的 `FixedLengthStream`、R2 的流式写入、Durable Object 只在 Node 里用替身测过；限流绑定的真实行为没测；没有防滥用的内容检查（快照可以装任何内存），只靠大小、框架、预算、过期和限流；安装脚本的 `--restore`/`-Restore` 不在这里，没有测。


## 5. 没做的

- 包模式（`TIOCPKT`）、`TIOCSTI`、`TIOCCONS`、`TIOCMGET` 这类 modem 线、`VDISCARD`、`VREPRINT`、
  `ECHOPRT`、`IMAXBEL`、`IXANY`、`IXOFF`、`IUTF8` 的按字符退格（`IUTF8` 保存，退格按字节）；
  `O_NONBLOCK` 之外的 `TIOCEXCL` 排他。
- 经 `sendfile`、`splice` 写到 master 的字节照样进行规程（它们走 `write`），但 `copy_between`
  在满时仍然就地等（34 第 13.1 节）。
- master 写入时行规程的输入满了就是 `EAGAIN`（或等）：Linux 先放进端口的 flip 缓冲区（几十 KiB），行规程
  有空时再取，所以一次写 4100 字节能成功（gVisor `NoncanonBigWrite`、`SwitchNoncanonToCanon*Big`、`CanonDiscard`）。
  要做就在 `KernelPty` 里加这一级队列，快照格式随之加一项。
- 快照：描述符是 core 伪终端的进程不能快照（`vmia snapshot` 说 `descriptor N (/dev/pts/M) cannot be saved`），行规程的状态还没有存的格式。
- `stat` 的时间是 0。

## 7. 单文件 HTML 分发（`VMIAHTML1`）

`runtime/tools/build_html.py`（也可经由 `sh runtime/tools/build_web.sh --single-file OUT.html` 调用）把 `vmia.wasm`、`vmia.mjs`、`WispNetwork`、`xterm.js` 与可选的 `rootfs.pack` / `VMIASNAP` 快照打成一个零外部依赖、固定 4 KiB 对齐偏移的单文件 HTML5，供离线 `file://` 双击（无 COOP/COEP、零 HTTP 服务器）或 HTTPS 静态托管复用：

| 槽位 | 固定偏移 | 对齐/大小 | 内容 |
| --- | --- | --- | --- |
| `shell` | `0x00000000` | 固定 512 KiB | HTML5 + CSS + `xterm.js` + `vmia.mjs` + `WispNetwork` + Blob Worker 引导（带主线程降级、Load/拖拽 `.snap`、Snapshot 导出与 Wisp 开关） |
| `wasm` | `0x00080000` | 固定 1.5 MiB | `<script id="vmia-wasm">` gzip+base64 的 stripped `vmia.wasm` |
| `rootfs` | `0x00200000` | 4 KiB 对齐（可选） | `<script id="vmia-rootfs">` gzip+base64 的 `ELFROOT3` `rootfs.pack`；省略并传 `--rootfs-url` 时产出 ~2.0 MiB 轻壳（经 CORS HTTP 拉取远程镜像与 `--snap-url` 懒快照） |
| `snap` | `rootfs` 后 4 KiB 对齐 | 4 KiB 对齐（可选） | `<script id="vmia-snap">` gzip+base64 的内嵌 `VMIASNAP` 内存快照 |
| `footer` | `EOF - 256` | 固定 256 B | `<!-- VMIAHTML1 {"v":1,...} -->` JSON 偏移与 SHA-256 目录 |

- 槽位之间用合法 HTML 注释（`<!-- ... -->`）占位填充；`--patch-rootfs FILE.html NEW.pack` 在 `0x00200000` 原地替换 `rootfs`，前 2 MiB（`shell` + `wasm`）字节级不变。
- `file://` 下浏览器发出的 WebSocket `Origin` 为 `null`，也没有网站可以签发中继的票据（40-wisp.md 7.2 节）。2026-12-14 起公开的中继 `wss://proxy.wisp.me/` 只收票据和运营者的 token，`ALLOWED_ORIGINS` 里也不再有 `null`：离线双击的 HTML **没有默认的中继**，guest 没有网络，除非 `--wisp` 给它一个自己的中继（例如带 `?token=` 的 Node 中继）。
- 回归测试：`tests/web/test_single_html.sh`（H1 固定偏移与 `--patch-rootfs`、H2 离线厚包 Chrome `file://` 启动、H3 2.0 MiB 轻壳 `file://` + 远程 CORS `--rootfs-url`、H4 页面内 Snapshot → Load `.snap` 闭环）。未验项：iOS 文件 App 无法以 Safari 打开本地 `.html`（需走 HTTPS 链接或 iOS App `WKWebView`）；桌面 Safari 实机已手动确认可打开，自动化测试目前跑在 headless Chrome。
