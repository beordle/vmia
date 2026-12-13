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
`O_NOCTTY` 时取得它作控制终端）。其余是 `ENOTTY`。

信号驱动 I/O（`F_SETOWN`、`F_SETSIG`、`O_ASYNC`，`core/fd/fasync.h`）记在共享的端点里（`KernelPtyEnd.async`）：对端写来可读的东西（replica 的输出、键入成行的输入、回显）时发 `POLL_IN`，读走后有了空间时发 `POLL_OUT`；关闭和挂断不发，和 Linux 的 `pty_close`、`tty_vhangup` 一样（smoke 的 `async-terminal`）。

## 3. 哪个宿主用它

| 宿主 | guest 自己建的伪终端 | 说明 |
| --- | --- | --- |
| Linux x86-64 | core（`KERNEL_BUILTIN_PTS`） | `tests/linux/pty.c`、`tty.c`（作业控制、busybox sh 的交互模式）都通过。宿主的终端名（`-t` 时的 stdin、`/dev/pts/N` 中 core 没有的编号）仍经 devfs 的退回到宿主。 |
| wasm | core | 唯一的终端来源。 |
| Windows x64、ARM64 | core | 挂载表由 core 建（`core/fs/mount_plan.h`），`KERNEL_BUILTIN_PTS` 在每个宿主上都开着。x64 用原生 ConPTY 测试 run 和 exec，ARM64 仅交叉编译。 |
| macOS | core | 同上；core 没有的名字仍退回 `darwin_devices_ops`（根的 `dev/` 和实例的终端）。只编译过。 |

原生 worker 用 core 的伪终端，而不是宿主的，理由是第 1 节的三条：同一份语义，guest 的进程组
看得见，等待能停下。代价：core 的 `/dev/pts/N` 遮住宿主同编号的 `/dev/pts/N`（`-t` 下 guest 的
`ttyname(0)` 若恰好是宿主的 `/dev/pts/0`，打开它得到的是 core 的 0 号，如果 core 有 0 号）。
guest 一般不按名字重新打开宿主终端，这个代价先接受；以后可以把 core 的编号从宿主用不到的
范围开始。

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
| `runtime/embed/web/index.html`、`page.mjs` | 主线程：终端（xterm.js）、一行状态；把按键、粘贴（xterm.js 的 `onData`，guest 要了就加括号粘贴）、窗口大小（`FitAddon` 加 `ResizeObserver`）发给 worker，把 guest 的字节写进终端 |
| `runtime/embed/web/worker.mjs` | 专用 Web Worker：取 `vmia.wasm` 和 `rootfs.pack`（显示进度），经 `vmia.mjs` 运行 `vmia run -t -w /root rootfs /bin/sh -l`。vmia 不在主线程上跑，guest 再忙页面也不卡。开始前装上预先翻译的代码（发布的映像和页面以前做的），运行中把解释器跑过的块交给翻译器（[39-aot.md](39-aot.md) 第 10 节）；`?aot=off` 全部解释 |
| `runtime/embed/web/translator.mjs` | 嵌套的 Web Worker，自己一个 `vmia.wasm` 实例，用里面的翻译器把解释器跑过的块翻译成模块，存下、发回（39-aot 第 10.2 节） |
| `runtime/embed/web/store.mjs` | IndexedDB 里的存放：模块和页面做的映像，按翻译器的摘要和内容的摘要（39-aot 第 10.3 节） |
| `runtime/embed/js/vmia.mjs` | 和 Node 共用的嵌入方，没有页面专用的代码 |
| `runtime/embed/web/serve.mjs` | 开发用的服务器，只用 Node：`application/wasm` 等类型，默认带 COOP/COEP（跨源隔离，`SharedArrayBuffer` 以后要用），`--no-isolation` 不带 |
| `runtime/tools/build_web.sh ROOTFS OUT` | 把上面几样、xterm.js、`vmia.wasm`（去掉 DWARF 的 `.debug_*` 段，留下函数名，`tools/wasm_strip_debug.py`：8.4 MiB → 1.3 MiB，浏览器不用为调试信息留内存）、ROOTFS 打成的 `rootfs.pack`，和它的预先翻译的代码（`rootfs.aot`、`rootfs.aot.d/*.wasm`、清单 `rootfs.aot.json`，`tools/aot_wasm_image.sh`，要 Node）放进一个静态目录，任何 web 服务器都能直接服务 |
| `tests/web/` | 检查 H：headless Chromium（Playwright，机器上有才跑） |
| `runtime/embed/web/cloudflare/` | 放到 Cloudflare 上（6.3）：`deploy.sh WEB_DIR [DOMAIN]`，Worker `site.mjs` 从 R2 桶 `vmia-web` 服务这个静态目录 |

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

`tests/web/run.sh` 构建静态目录，用 `serve.mjs` 服务两次（跨源隔离和不隔离），Playwright 驱动
headless Chromium（视口 1000x620，`deviceScaleFactor` 1）：等提示符；`ls / | wc -l` 是 17；
`printf '%.3f\n' 3.14159` 是 3.142；`tty` 是 `/dev/pts/0`；`sleep 10` 后 ^C 立刻回到提示符；
经剪贴板事件粘贴一行；缩小窗口后 `stty size` 是终端的新大小；最后截图 `OUT/page.png`。然后（不隔离）预先翻译的代码：同一个浏览器上下文访问两次，第一次取发布的模块、在页面里翻译、绝大多数块在映像里跑，第二次全部来自 IndexedDB、不取也不再翻译，再和 `?aot=off` 比一组 busybox 计算的时间（39-aot 第 10.4、10.5 节：约 12 到 14 倍）。
没有 Node、`VMIA_TEST_ROOTFS`、Playwright 或它的 Chromium 时跳过。

没验证：Safari、Firefox、手机和平板（触屏键盘、iOS 的 WKWebView），真正的 GPU 下的渲染，以及
在公网上的加载时间（`rootfs.pack` 未压缩，靠服务器的 gzip；本机和 Chromium 模拟限速下的数字在 39-aot 第 10.5 节）。

### 6.3 部署到 Cloudflare

`sh runtime/embed/web/cloudflare/deploy.sh WEB_DIR [DOMAIN]`：`sync_r2.py` 让 R2 桶 `vmia-web`
正好装着 `build_web.sh` 目录里的文件（路径里有以点开头的部分的不传，例如 `.build`；对象的 ETag
已是文件的 MD5 就不再传；构建不再产生的对象删掉），再部署 Worker `site.mjs`（`wrangler.jsonc`），
有 DOMAIN 时挂在这个自定义域名上（域名的 zone 要在同一个账户里），没有时在 workers.dev 上。
凭据是 `CLOUDFLARE_API_TOKEN` 和 `CLOUDFLARE_ACCOUNT_ID`（R2 用 REST 接口，Worker 用 wrangler）。

- **为什么是 R2 而不是 Workers 静态资源**：静态资源一个文件最大 25 MiB，`vmia.wasm` 加上以后的 AOT
  映像会超过；静态资源的上传要用一次上传会话发的 JWT，而 R2 的对象接口只用账户的 API token，
  在凭据由代理注入的环境里（云端会话）也能用。
- **Worker 只做静态服务**：按扩展名给类型（`application/wasm` 是 `compileStreaming` 要的），
  ETag 和条件请求交给 R2（`onlyIf`），`cache-control: no-cache`（文件名不带内容哈希，每次重新验证，
  没变就是 304），拒绝 `..` 和以点开头的路径。不加 COOP/COEP：页面不需要（6 节开头）。
- **同步，不是追加**：第一版逐个文件 `wrangler r2 object put`，每个文件 3 秒多，而且旧文件留在桶里；
  一次把构建目录下一个子目录的 `.build`（编译产物）也传了上去，公开可读。现在桶里只有这次构建的文件，
  没变的不传（AOT 模块的名字是内容哈希，换翻译器才会重传）。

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

## 5. 没做的

- 包模式（`TIOCPKT`）、`TIOCSTI`、`TIOCCONS`、`TIOCMGET` 这类 modem 线、`VDISCARD`、`VREPRINT`、
  `ECHOPRT`、`IMAXBEL`、`IXANY`、`IXOFF`、`IUTF8` 的按字符退格（`IUTF8` 保存，退格按字节）；
  `O_NONBLOCK` 之外的 `TIOCEXCL` 排他。
- 经 `sendfile`、`splice` 写到 master 的字节照样进行规程（它们走 `write`），但 `copy_between`
  在满时仍然就地等（34 第 13.1 节）。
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
- `file://` 下浏览器发出的 WebSocket `Origin` 为 `null`；`runtime/embed/wisp/cloudflare/wrangler.jsonc` 默认 `ALLOWED_ORIGINS` 为 `https://wisp.me,null`，离线双击的 HTML 可直连 `wss://proxy.wisp.me/` 出网。
- 回归测试：`tests/web/test_single_html.sh`（H1 固定偏移与 `--patch-rootfs`、H2 离线厚包 Chrome `file://` 启动、H3 2.0 MiB 轻壳 `file://` + 远程 CORS `--rootfs-url`、H4 页面内 Snapshot → Load `.snap` 闭环）。未验项：iOS 文件 App 无法以 Safari 打开本地 `.html`（需走 HTTPS 链接或 iOS App `WKWebView`）；桌面 Safari 实机已手动确认可打开，自动化测试目前跑在 headless Chrome。

### Windows 控制台和 guest 终端

在 Windows 上，首个进程加入实例并取得进程表和对象池后，才能创建 core 的伪终端。
启动器在 run 和 exec 共用一套控制台设置。交互式输入交给 guest 行规程做回显、
编辑和信号处理，真实控制台使用 UTF-8 与 VT，命令结束后恢复原来的模式与代码页。
重定向的句柄不修改控制台设置。worker 退出时先取消阻塞的输入，再由唯一的输出线程
排空剩余字节。输出仍然阻塞时取消写入，两个线程都结束才释放 master。

tests/release/windows_terminal.c 在服务会话里创建两个独立的 ConPTY，分别运行
run -it 和 exec -it。tests/release/terminal_guest.c 检查三个标准流、按键、UTF-8、
SIGINT、窗口大小及 SIGWINCH。测试不依赖交互式桌面。

无参数启动复用 `vmia shell`。只有三个标准句柄都指向控制台且控制台中只有启动器
一个进程时，启动器才显示用法提示，并在状态码 125 时等回车，避免错误随窗口消失。
显式命令、已有命令行会话和重定向不等回车。此判断依据控制台的归属，无法辨别
资源管理器与其他分配独立控制台的宿主，也无法区别客体主动返回的 125。
下载、校验和安装期间，启动器使用 UTF-8 解释命令行路径。控制台代码页只影响显示
和输入，不能代替文件路径的字符集设置。

检查 C 交叉编译 Windows x64 启动器与 ConPTY 驱动，D 交叉编译 ARM64。
手动 release preflight 在 x64 上从解压后的文件直接无参数启动，分别覆盖状态目录
不可写与首次安装、Ctrl+D、持久化。Alpine 交互测试检查历史、清行、行内修改和中断
前台命令。等前台子进程输出就绪标记后才发 Ctrl+C，等新提示符出现后再输入下一行。
ConPTY 不覆盖资源管理器的界面、输入法或鼠标选择。

分配 PTY 的 Windows 启动器为缺少 `TERM` 的调用环境补充 `xterm-256color`。
run、shell 和 exec 复用这一规则。现有 `TERM` 和显式 `-e TERM=...` 优先，非 PTY 命令不补。
手动预检在无 `TERM` 的环境下用真实登录 shell 运行 Vim、Nano 和 BusyBox top。
检查 Vim 状态栏从 91×27 变成 104×32、两个编辑器保存的内容、top 调整尺寸后重绘，
以及每个程序退出后的 `stty -g`。另用 Python 分配并写入 48 MiB、运行忙循环，检查 procfs、sysinfo 和批处理 top。

Windows 的 exec 客户端可以来自另一个控制台。terminal.c 将控制台留在客户端，
只交给 worker 可复制的管道。exec -t 的输入管道按顺序传递按键和窗口大小：
三个 16 位字段分别为字节数、列数、行数。字节数为零表示调整大小，否则随后是
最多 1024 字节的输入。输出管道是字节流。普通 exec 和 run 不用这层封装。

当进程已经进入 kernel_ptable_begin_exit，信号入队仍报告成功，但不再投递。
这样在退出清理时关闭 PTY master 不会让 SIGHUP 替换进程的退出状态。正常运行的
会话首进程仍接收挂断信号。test_process_table.c 同时检查两条路径，原生 Windows
预检检查 run 和 exec 返回 0、Alpine 交互式 shell 执行 exit 37 后返回 37。

### Windows 实例的资源汇总

同一实例的 shell、exec 和子进程共享进程表中的最新样本。broker 在恢复首个 worker 前发布初值，
随后由现有的作业完成端口线程每秒采集一次 CPU 时间。采样拿不到进程表锁时保留上次结果，不阻塞退出通知。
样本不写入快照，迁移后新 broker 从头累计。

- `/proc/stat` 汇总 Windows Job 的用户态和内核态 CPU 时间，包含翻译开销和已退出 worker。
  空闲时间由可用逻辑处理器数乘以经过时间，再扣除实例消耗的时间估算。没有逐核拆分。
- `/proc/meminfo` 统计实例内的 guest 驻留页，`Shmem` 包含去重后的共享驻留页。没有 guest 提交量统计，省略 `Committed_AS`。
  实例没有内存配额，`MemTotal` 取宿主物理内存作参照。`MemFree` 和 `MemAvailable`
  都取参照值减去实例驻留量，下限为零。这个差额不反映宿主内存压力，也不保证能分配到。
- `/proc/loadavg` 每五秒按进程表中的可运行线程数更新一次 1、5、15 分钟指数平均。
  停止、睡眠和已退出的线程不计入负载，未单独统计 Linux 不可中断的 I/O 等待。
  当前任务数在读取时统计。反复读取不影响平均值。`sysinfo` 共用负载、内存与任务统计。

### Windows 进程行

默认每个 guest 进程有独立的 Windows worker。worker 进入程序时发布首份读数。
broker 每秒查询一次 GetProcessTimes，包含已退出线程的 CPU 时间。
它持有进程句柄，按 host ID 查找仍存活的独占 worker，命中缓存也核对记录。
等待回收的僵尸、正在退出的进程、共享父进程的 vfork 子进程都不接收采样。
实验性的多进程共用 worker 模式没有拆分 CPU 时间。这里也没有逐线程 CPU 拆分。

BusyBox top 默认列出 VSZ 和 %VSZ，来自 guest 映射总大小（含独立的初始栈）。
在地址空间写锁内发布，映射或解除映射后重新计算。没有大小变化的权限调整沿用已有值。
`/proc/PID/stat`、`status`、`statm` 分别按字节和页、KiB、页输出。

### Windows 按需统计驻留内存

进程目录中的 stat、status、statm 在打开文件生成内容时请求 RSS。枚举目录和查询文件属性不触发采样。
三者共用进程表中的样本，最长缓存一秒。映射变化（包括同样大小的替换）与更换宿主进程会清空缓存。
CPU 定时采样不读写 RSS。缓存不进入快照。

本进程直接采样，跨进程请求由目标的现有 relay 经 KERNEL_REMOTE_RESIDENT 处理。
请求携带 PID 的分配标识，目标核对后在地址空间读锁下采样，一起返回 VSZ 和 RSS。
同一进程的并发采样由独立互斥锁串行化。扫描期间不持有共享进程表锁。

只查询 guest 映射和初始栈对应的宿主页，不读取页内容。通常每批最多向 QueryWorkingSetEx
查询 4096 个地址。映射达到 256 MiB 且 worker 工作集小于映射一半时，优先用 QueryWorkingSet
枚举驻留页并与翻译后的地址范围匹配。临时缓冲区限制为 16 MiB。地址不连续、别名、工作集
增长导致缓冲区不足等情况退回分批查询。共享页按映射计入每个进程，不能直接相加当作实例驻留量。
statm 的共享页等其他分类尚未拆分。

### 实例内存的按需去重

读取 meminfo 或调用 sysinfo 时，core/task/memory_usage.c 复用一秒内的汇总样本。
缓存过期后只枚举有地址空间的存活进程，持有进程表锁时只取成员标识。目标进程通过已有 relay
回答请求。查询按进程依次完成，不冻结实例。各进程的读数可能有时间差，退出或映射变化
可在下一次采样反映。没有查询时，broker 不检查工作集和私有提交量。

普通映射和初始栈按驻留字节累加。只对带有效 KernelObjectId 的 GUEST_SHARED 映射
传递页位图。按对象编号、代次和对象内页偏移合并，不同虚拟地址的别名和部分重叠都按页计一次。
映射超过传输块时分批处理。查询方只为驻留页所在的区间分配临时位图，结束后释放。
私有镜像页、写时复制和没有对象标识的映射按各自地址空间计量，不尝试推断 Windows 的物理共享。
测试覆盖缓存命中、别名、高偏移、跨传输块和父子进程共享匿名映射。

`tests/release/process_usage.py` 在原生 Linux 和 Windows 上的 guest 中检查父子进程的 CPU 差异，
以及触碰和释放 48 MiB 映射时的 VSZ、RSS 变化。另用 384 MiB 映射检查只写入 24 MiB 时的驻留量。Windows 预检还用 busybox yes 检查
top 连续刷新时的进程行。核心测试覆盖只读线程视图、进程退出和宿主 PID 复用。
