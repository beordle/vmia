# WebAssembly 宿主：一个 `vmia.wasm`，在浏览器和任何 wasm 运行时里运行

本文是评估加设计，不是执行记录，还没有任何代码。问题是：能不能把 vmia 做成一个 `vmia.wasm`，在任何能跑 WebAssembly 的地方运行不加修改的 Linux 程序，包括浏览器和 iOS 上的 WKWebView。下面的事实，凡是来自本仓库的都给了文件和行号；来自外部的给了出处；没有测量的数字都标为估计。

行号对应提交 `b52149a`。

## 0. 结论

- **能做。**真正做不到的只有两件：没有中继服务器时的任何网络，以及超过 wasm32 4 GiB 的单进程内存（要等 Safari 正式支持 Memory64）。第 2 节逐项列出。
- **已经定下的选择：**
  - **guest 是 x86-64**，为了 Windows 生态：在 guest 里运行 Wine。代价是 x87、标志位和以后的 32 位兼容模式，见第 5 节。
  - **执行上下文是 M:1**：一个实例的全部 guest 线程和进程跑在一个 wasm 线程上，抢占靠翻译代码里的检查。**不要求 COOP/COEP**（没有 SharedArrayBuffer 也能跑）。M:N 以后再说，见第 6 节。
  - **地址空间是第四个提供者**：每个 guest 进程一块 wasm 内存，默认**恒等映射**（guest 地址就是 wasm 偏移），需要时**升档**为分块窗口。两档是同一个模型，见第 4 节。
  - **执行分两层**：解释器（冷代码，也是不能生成代码时的全部），加上运行时的 **x86-64 → wasm 翻译器**（热代码）。普通编译器做不了这件事，见第 5 节。
- **地基是阻塞模型**：`core/` 里所有会睡的系统调用改成"停下、之后重做"。没有它，单线程的浏览器就跑不起来。这件事在 Linux 上就能做、能测，对每个宿主都有用，所以排在最前面，见第 7 节。
- **几乎所有工作都能先在 Linux 上做、用现有测试验证**；Safari 和 iOS 的行为在这里验证不了，只能写"未验证"。

## 1. 目标和范围

| 目标 | 本文的回答 |
| --- | --- |
| 产物是一个 `vmia.wasm` 加一份很小的导入接口 | 是。各嵌入方（浏览器、wasmtime、Node、iOS 的 WKWebView）按自己有的能力实现接口，第 8 节 |
| 任何地方都能跑，包括浏览器 | 是。浏览器是限制最多的嵌入方，按它设计 |
| 不要求 COOP | 是。没有跨源隔离时是单核；有时以后可以扩成多核 |
| 运行不加修改的 Linux ELF（x86-64） | 是，在一个命名的 CPU 基线内（第 5.4 节）；32 位代码暂不支持 |
| iOS | 走 WKWebView，跑同一个 `vmia.wasm`。iOS 原生（不经 wasm、不用 JIT）是另一个产物：同一份 C 代码编译成 arm64，用同一个解释器，地址空间用 22 的窗口 |
| 外网、外部连进来、本机文件 | 都能做，前两者需要中继服务器，第 8 节 |
| 性能 | 目标是有翻译器时稳态计算为原生的 1.5–3 倍，第 10 节。**估计，未测** |

不做的：32 位 guest 代码（WoW64 以后再做）；Memory64 之外的大内存；图形和 Wine 的显示（第 11 节）。

## 2. 平台约束

| 约束 | 能做到 | 依据和对策 |
| --- | --- | --- |
| 没有 TCP/UDP | 经中继能做 | 浏览器只有 fetch（受 CORS 限制）和 WebSocket。出网经 WebSocket 连中继；外部连进来由中继做反向代理，经同一条 WebSocket 送进来（第 8.3 节） |
| 本机文件 | 部分 | Chrome、Edge 桌面版的 File System Access API 能完整读写用户选的文件夹；Safari、Firefox 只能只读导入；iOS App 经原生桥能完整读写。这些 API 都是异步的（第 8.2 节） |
| 内存 | wasm32 每块内存 4 GiB | Memory64 在 Safari 正式版里还没有（[caniuse](https://caniuse.com/wf-wasm-memory64)；[STP 251](https://webkit.org/?p=18194) 的说明说加了支持，像是只在 Technology Preview 里）。iOS 单个页面能用的内存远小于 4 GiB，具体多少未核实。wasm 内存只能增长，不能还给系统 |
| 生成代码 | 能 | `WebAssembly.compile` 不需要跨源隔离。每编译一个模块有固定开销，所以要攒大再编 |
| 没有页保护、没有信号 | 软件做 | 第 4.4 节 |
| 跨源隔离（COOP/COEP） | 看部署 | 没有它就没有 SharedArrayBuffer：没有 wasm 多线程，也没有任何能阻塞等待的原语。自己的服务器和 WKWebView 能设响应头；GitHub Pages 这类可以用 Service Worker 补头（未在 Safari 上验证）；嵌在别人页面里的 iframe 基本拿不到。**所以设计按"没有"来做** |
| 栈切换（JSPI） | 不能指望 | Chrome 有 [Intent to Ship](https://groups.google.com/a/chromium.org/g/blink-dev/c/w_jCD4gf7Bc)；Safari 只在 [STP 238](https://developer.apple.com/documentation/safari-technology-preview-release-notes/stp-release-238.md) 里；Firefox 部分。核心的[栈切换提案](https://github.com/WebAssembly/stack-switching)还没进标准。所以 C 栈不能挂起，见第 7 节 |
| multi-memory（一个模块访问多块内存） | 不能指望 | Chrome、Firefox 已有；WebKit 的 [bug 277743](https://bugs.webkit.org/show_bug.cgi?id=277743) 已标为修复，但 [caniuse](https://caniuse.com/wf-wasm-multi-memory) 显示 iOS Safari 到 26.5 都不支持。第 4.3 节给了不依赖它的做法 |
| 后台冻结 | 用快照补 | iOS 尤其严重。第 9 节 |

## 3. 已有的项目

2025–2026 年这个方向很活跃。下表来自各项目的 README 和介绍页，没有实际运行过。

| 项目 | guest | 执行 | 内核 | 内存 | 线程 | 状态 |
| --- | --- | --- | --- | --- | --- | --- |
| [gex](https://github.com/HeyPuter/gex)（Puter，AGPL-3.0） | x86-64、i386、AArch64 | 三层：基本块→wasm 函数；经 SSA 中间表示（GIR）的整函数翻译；GIR→C→clang 提前编译 | Rust 写的 Linux ABI，编译成 wasm | **guest 地址就是线性内存偏移**，每进程一个地址空间 | Web Worker；COOP 未说明 | 5,324 次提交。Wine、Mesa（画在 WebGPU 上）、Xwayland **直接编译成 wasm**，只翻译 Windows 程序自己的代码。推荐 Chrome/Edge；未公布性能 |
| [InkSoC](https://github.com/InkDOSHub/InkSoC) | x86-64 加 WoW64 | 解释器；块执行 40 次后翻成 wasm 模块 | Rust 引擎当内核，部分 Win32 API 用 Rust 实现 | wasm32 加 64 位 guest 页表 | 每 20 万条指令或等待时切换 | iPhone/iPad 的 WebKit 优先；Chromium/CEF 程序跑不了 |
| [Execute](https://github.com/disjukr/execute) | x86、x86-64 | kwemu：热块翻成 wasm，编译一次后分发给进程的所有 Worker | 没有 Linux 内核，Wine 的 NTDLL 和 wineserver 编进 wasm | — | 每线程一个 Worker | 早期，20 次提交 |
| [Boxedwine64](https://github.com/andrewnakas/Boxedwine64) | x86-64 | 只有解释器，自报 CPU 密集代码慢 10 倍以上 | 模拟的 Linux 内核，跑原版 wine64 | Memory64 | 要求 COOP | 记事本、DOOM 能跑；首次加载约 196 MB |
| [v86](https://github.com/copy/v86) | 32 位 x86 整机 | x86→wasm JIT | 真的 OS 内核 | — | 单核 | 成熟；Windows 95–2000 能跑 |

它们证明了路是通的。InkSoC 的设计（wasm32 加软件页表、解释器加热块 JIT、按指令数切时间片、iOS WebKit 优先）和本文几乎相同；Execute 的"编译一次、分发给各 Worker"解决了模块要逐个实例化的问题；gex 的恒等映射和"把大组件直接编译成 wasm"是性能上最大的两个杠杆（第 4.6 节）。

vmia 和它们的差别：

- **同一个 `core/` 跑在原生 Linux、macOS、Windows 和 wasm 上。**它们只有浏览器。
- **快照能在原生和浏览器之间迁移**（第 9 节）。
- **通用的 Linux，不为 Wine 做特例**：Wine 只是 guest 里的一个普通 Linux 程序（AGENTS.md："No workarounds for one program"）。
- **不要求 COOP**，iOS 是目标之一。
- **严格档**能跑需要大预留的程序（Chromium、Electron），只做恒等映射的方案跑不了（第 4.5 节）。
- 以原生运行为对照的测试。

## 4. 地址空间：第四个提供者

### 4.1 每个进程一块 wasm 内存，默认恒等映射

22 第 2.1 节的地址空间提供者有三种：(a) 每进程一个宿主进程；(b) 共用宿主进程的窗口；(c) hypervisor 页表。本文加第四种：

| | (d) 每进程一块 wasm 内存 |
| --- | --- |
| guest 地址到宿主地址 | 默认档相同（guest 地址就是 wasm 偏移）；严格档经分块表 |
| 隔离 | 进程之间完全隔离（不同的内存）；进程之内靠软件检查，第 4.4 节 |
| fork | 新建一块内存，把内容拷过去。地址不变，不用重新安排位置 |
| execve | 换一块新内存 |
| 每次访存的代价 | 默认档：读 0，写一次位图检查；严格档：查表加读写检查 |
| 大小 | **每个进程** 4 GiB（wasm32）。不是所有进程加起来 4 GiB |

恒等映射本来就是 vmia 在原生宿主上的规则："Guest addresses are host addresses on every host"（`core/mm/mm.h:69`）。分块窗口是单进程的例外。所以 (d) 的默认档是回到 core 的原则，不是另起一套。

单线程（第 6 节）跑多块内存是可以的：不同的内存是不同的 ArrayBuffer，翻译代码的模块按进程实例化，绑定那个进程的内存；编译好的模块可以复用，只是实例化多次。

### 4.2 两档是一个模型

分块窗口的契约（`arch/window.h`）是：宿主地址 = guest 地址 + delta(guest 所在的块)。恒等映射就是 delta 全为 0 的分块窗口。所以：

- **一个模型，两种翻译策略**：默认档的翻译假定 delta 为 0，直接访存；严格档的翻译每次查表。
- **升档不搬数据**：已有的映射在表里登记为 delta 0，原地不动；只有放不进 4 GiB 的新映射才分到别处，delta 非 0。然后作废这个进程的翻译，所有线程在安全点切过去，之后按分块重新翻译。
- **升档的时机由 core 决定**：默认档下，core 把非固定的映射一律放在 4 GiB 以内；guest 要求放不下的地址（高位的 `MAP_FIXED`、超大的预留）时，`core/mm` 通知地址空间提供者升档。
- 22 第 14 节"下一步 1"本来就计划这样做（"按进程分两档，在翻译时决定"），当时针对的是原生单进程。

这套东西在所有宿主上通用：

| 宿主 | 默认档 | 严格档 |
| --- | --- | --- |
| 原生 Linux、macOS、Windows（提供者 a） | 恒等，就是今天 | 不需要，MMU 给出完整语义 |
| iOS 原生、Windows 单进程（提供者 b） | 线性窗口 | 分块窗口 |
| 浏览器、wasmtime（提供者 d） | 恒等加写检查 | 分块窗口加完整的软件页保护 |

### 4.3 要改的地方

| 层 | 现在 | 要补 | 改动 |
| --- | --- | --- | --- |
| 契约 `arch/window.h` | 线性和分块，所有翻译器共用 | ① 写明恒等是 delta 全 0 的分块；② 分块表今天是 2^32 项的平表，靠缺页懒建（`guest_window_table_fault`），wasm 没有缺页，加一种两级表的布局；③ "没有块的地址"今天靠硬件出错（`GUEST_WINDOW_NO_CHUNK` 是不规范地址），改成"怎么停由翻译器决定"，wasm 翻译器显式比较 | 小，契约改动 |
| 表管理 `core/mm/guest_window.c` | 与宿主无关，宿主经 `GuestWindowHost` 给原语 | 两级表；wasm 宿主实现原语；**块变成可访问时才分配位置**（今天是映射时就分配：`guest_window_give_slots`），否则 V8 的 4 GiB 笼子这类不可访问的预留会撑满 wasm 内存 | 小到中 |
| 布局 `core/mm` | 原生布局把 guest 内存放在 16–80 TiB（`MM_ARENA`，`core/mm/mm.h:105`）；已有在窗口里布局的变体（`MmSpace.use_window_arena`） | 布局命名，记进快照（第 9 节）；默认档放在 4 GiB 内 | 小 |
| 引擎 | 模式在进程启动时定（`window_mode`，`engine/shadow/x86_64.c:1004`），运行中不变 | 运行中升档：作废全部翻译，在安全点切换。快照的冻结（`kernel_signal_stop_others`）和翻译作废都已有 | 中，最大的一块 |
| core 访问 guest 内存 | `guest_memory_data()` 直接拿指针 **78 处、17 个文件**（futex、epoll、socket、文件 I/O、mm、快照等）；`guest_copy_in/out` 126 处 | 内核和 guest 不在同一块内存时，指针不能跨内存用：78 处收口到访问函数。跨内存拷贝有 multi-memory 时用 `memory.copy`，没有时经 JS 在两个 ArrayBuffer 之间拷。单线程下 futex 的比较直接读 | 中。收口本身也是分块窗口需要的（一段 guest 地址在宿主上可能分几段，`guest_window_each_piece`） |

不算 wasm 翻译器，两档总共几百到一千行量级。现有约 1,300 行窗口代码（`arch/window.h`、`core/mm/guest_window.*`、`arch/x86_64/window.*`、`host/linux/window_memory.c`）基本都保留。

### 4.4 软件页保护

wasm 没有 `mprotect`。恒等映射还带来两个额外的问题：地址 0 是普通内存，空指针读写不会出错；大于 4 GiB 的 64 位 guest 地址截成 32 位会绕回来，访问到别的数据。另外 guest 的 JIT 写完代码就执行，x86 上没有"刷新指令缓存"这类指令可以拦，我们得知道哪些页上有翻译过的代码。

- **默认档：读不检查，写查一张按页的位图**（一次加载、一次测试、一个分支）。换来只读页和代码页的写保护、空指针写的检测、写到翻译过的代码时作废翻译。做不到的：读 `PROT_NONE` 页、读空指针、读超过 4 GiB 的野指针都不会出错。
- **严格档：读写都检查**，分块表的每项带权限位，块内权限不一致时再查页级权限。给需要完整语义的进程。
- 权限表由 `mm_protect` 维护，数据结构放在 `core/mm`，与宿主无关；只有 wasm 翻译器读它。
- 软件检查出错时，翻译器知道是哪条 guest 指令，能给出精确的 SIGSEGV（第 5.2 节）。

### 4.5 V8 和其他需要严格档的程序

| 程序 | 默认档 | 原因 |
| --- | --- | --- |
| Node.js 官方构建 | 能跑 | 官方构建据我所知默认不开指针压缩，也没有 1 TB 的 V8 沙箱（未核实）。V8 自己生成的代码要不断作废重翻，慢多少要测。`--jitless` 对我们最友好：V8 只解释，没有作废抖动 |
| Chromium、Electron、CEF | **不能**，严格档能 | 指针压缩的 4 GiB 笼子加约 1 TB 的沙箱预留，都是不可访问的预留；恒等映射放不下，分块窗口在"块可访问时才分配"之后放得下。V8 执行 wasm 时还用 guard 区加 SIGSEGV 做越界检查，要严格档的读检查 |
| Java、Go | 看情况 | 大的堆预留；用 SIGSEGV 做空指针检查 |

V8 用 `mprotect` 在可写和可执行之间切换代码页，这给了作废翻译的明确时机。原生 vmia 已经在跑 Bun（JavaScriptCore，`perf-jsc.md`）和 Electron（26-shared-images 开头）。

### 4.6 编译成 wasm 的 guest 库（不在本期）

gex 把 Wine、Mesa、Xwayland 直接编译成 wasm，只翻译 Windows 程序自己的代码。这是性能上最大的杠杆，前提有两个：

1. **地址相同**：翻译出的代码和 wasm 代码互传指针，所以只能用恒等映射。升了档的进程不能和这种库混在一起：这类进程遇到需要升档的映射时，只能返回 `ENOMEM`。
2. **指针宽度相同**：x86-64 的指针是 64 位、结构体按 LP64（Windows 程序是 LLP64）；wasm32 的 C 代码指针是 32 位。否则每次跨边界都要逐个结构体转换。这实际上要求 Memory64，而 Safari 正式版还没有。

这相当于多一种 guest ABI："编译成 wasm 的 Linux 程序"，和 x86-64 并列，由同一个 `core/` 承载。它和"运行不改动的程序"的原则不冲突，但要单独设计，本期不做。

## 5. 执行：解释器加 x86-64 → wasm 翻译器

### 5.1 为什么必须自己写一个运行时翻译器

| 替代方案 | 不行的原因 |
| --- | --- |
| 只用解释器 | 能跑，但估计慢 15–50 倍（第 10 节）。它是冷代码层和兜底，替代不了翻译器 |
| 提前静态编译（remill、rev.ng 一类） | 处理不了运行时才出现的代码：`dlopen`、guest 的 JIT、刚下载的程序 |
| 整机模拟（v86 的路线） | 放弃 `core/`，还要多模拟一层 MMU |
| 借 QEMU TCG 的 wasm 后端 | 生成 wasm 的后端到 [v4](https://patchew.org/QEMU/cover.1769407033.git.ktokunaga.mail@gmail.com) 还是补丁，没查到合并；它依赖 wasm64（排除 Safari）；要接我们的检查点、窗口和精确状态，得改它的核心；GPL，而且 AGENTS.md 要求新依赖先写设计说明 |
| 用普通编译器（clang）编译 | guest 没有源码，只有机器码；抢占检查和精确状态要插在翻译器决定的位置；控制流是任意的；guest 会改自己的代码 |

所以执行层是两层：

```
guest x86-64 机器码
  ├─ 冷代码：解释器（C，编译进 vmia.wasm；iOS 原生不用 JIT 时也是它）
  └─ 热代码：翻译器 → wasm 字节 → WebAssembly.compile → 装进函数表
             调度循环按 guest PC 查表，用 call_indirect 调过去
```

翻译器只负责语义正确、插入检查点和状态还原的信息；寄存器分配和指令选择交给浏览器的 wasm JIT。它在 `arch/x86_64/` 下，和今天的同 ISA 改写器并列，遵守同一份窗口契约，不认识宿主。

### 5.2 翻译出的代码长什么样

- **guest 状态**：寄存器在线性内存里，一个区域内缓存在 wasm 局部变量中，离开区域时写回。
- **抢占**：每个块入口和每条回边，计数器减一，到零或者看到"请停下"的标志就退回调度器。今天原生的 kick 加安全点（`HostThread.interrupt`）在这里换成计数器和标志。
- **控制流**：直接跳转在区域内用 wasm 的结构化控制流；间接跳转和 `ret` 按 guest PC 查表，加缓存单元格预测（今天的引擎已有类似做法，`perf-jsc.md`）。
- **访存**：按档位二选一（第 4.2 节），加写检查或读写检查。
- **标志位**：惰性计算，加区域内的活跃性分析，只算会被读到的。这一项决定了 x86 翻译的性能。
- **精确状态**：每个可能出错的点（访存检查、除法），翻译器都知道 guest 的 PC 和各寄存器在哪里，出错时写回再交给 core 投递信号或"停下、之后重做"。
- **代码缓存和分发**：模块编译一次，按进程实例化；翻译结果持久化（30 的机制，浏览器里存进 IndexedDB 或 OPFS）。

### 5.3 x86 的额外工作

| 项 | 原因 | 处理 |
| --- | --- | --- |
| x87 | 老的 Windows 程序，尤其 32 位的，大量用 x87 | 80 位软浮点 |
| 标志位 | 几乎每条指令都写，还有 PF、AF | 惰性加活跃性分析 |
| 8/16 位寄存器的部分写 | 要和原值合并 | 翻译器直接处理 |
| `rep` 串指令 | 一条指令可以跑很久 | 按架构语义分段执行，RCX 记进度，中途可以被抢占 |
| 32 位代码（WoW64） | 很多 Windows 程序是 32 位，新版 Wine 在 64 位进程里直接执行（CS 0x23） | 以后做。`arch/x86_64/decode.c` 已有 `x86_decode_compat` |
| AVX/AVX2 | 一些新的 Windows 程序和游戏要求 | 先 `x86-64-v2`，以后 `x86-64-v3`，256 位拆成两个 128 位 |

### 5.4 CPU 基线

解释器和翻译器只实现一个命名基线：**`x86-64-v2`**（到 SSE4.2，不含 AVX），加 x87。基线机制已有（`abi/cpu_model.h`），翻译器已经按基线拒绝之外的指令（`arch/x86_64/insn_isa.c`）。原生端要拍给 wasm 恢复的快照，启动时用 `--cpu x86-64-v2`。

### 5.5 正确性的对照

- 这台机器就是 x86-64，原生执行就是对照答案（AGENTS.md："The native Linux run is the oracle"）。
- `tests/arch` 已有随机指令的差分测试（`test_window` 每种模式跑 12 万条随机指令，22 第 14 节），改成比较"原生执行"和"解释器、wasm 翻译执行"。
- 解释器和翻译器互相对照：同一段代码两种方式执行，结果逐条比较。

## 6. 执行上下文：M:1

### 6.1 一个 wasm 线程跑一个实例的全部 guest 线程

不要求 COOP，就没有共享内存、没有能阻塞的原语，所以：

- **guest 代码**按时间片跑，跑完一段就从 wasm 返回，让浏览器处理事件（I/O 完成、输入）。
- **要等待的系统调用**登记等待条件后停下，这个线程转去跑别的 guest 线程（第 7 节）。
- **I/O**都是发出请求、等完成消息、再重做系统调用。

### 6.2 它是抢占式的，不是协作式的

让出点是翻译器（或解释器）插进去的，guest 程序不配合、也绕不过：任何循环都有回边，不含回边的一段代码长度有限。guest 看到的是一台抢占式的单核机器；SIGALRM、定时器和调度的公平性照常成立。QEMU 的 TCG 也是在每个翻译块入口检查退出请求。

真正不可抢占的地方和处理：

| 位置 | 处理 |
| --- | --- |
| 内核里（一个系统调用在执行） | 短的没关系，Linux 内核大多数配置下本来也不在内核代码里抢占。长的（一次拷几百 MB）拆成段，段之间返回部分结果或"停下、之后重做" |
| 长的 guest 指令（`rep movsb`） | 按架构语义分段，第 5.3 节 |
| 浏览器的事件循环 | 用同一个计数器，每隔几毫秒返回一次 |

### 6.3 以后的 M:N 和 TSO

有跨源隔离时，可以用多个 Worker 跑多个 M:1 调度器。x86 的 TSO 内存模型在 wasm 里没有便宜的保证：wasm 共享内存上的普通访存在数据竞争时几乎没有顺序保证，硬件（ARM 宿主）和浏览器的 wasm 编译器都会重排。正确的做法是把访存变成原子操作，代价很大（FEX-Emu、QEMU 都是这样付的；Rosetta 2 靠 Apple 芯片的硬件 TSO 开关，wasm 里没有）。

规则：**同一个 guest 进程的线程总在同一个 Worker 上**，只在进程之间并行。一个进程内不会真正并行，TSO 自动成立；只有跨进程的共享内存（shm、`MAP_SHARED`）才用原子操作。需要单进程多核的计算型程序以后可以按进程升档，换成原子访存的翻译（和第 4.2 节同一套机制）。

## 7. 内核的阻塞：停下、之后重做

### 7.1 为什么是地基

一个 guest 线程在 `core/` 的 C 代码里睡着时，它的 C 栈压在 wasm 栈上；wasm 不能切栈（第 2 节），这个线程就不能去跑别的 guest 线程。没有跨源隔离时连睡都不能睡。所以 `core/` 里任何要等的地方都不能睡，而要退回调度器，条件满足后再继续。Linux 自己处理信号打断就是这样做的（`-ERESTARTSYS`、restart_block）；`core/syscall.c` 已经有整条系统调用重新执行的机制（`KERNEL_RESTART_EXCLUSIVE`）。

### 7.2 阻塞点分四类

长时间的睡眠几乎都经过两个入口：`KernelThreadBlocker`（`core/event/waiter.h`）和 `HostThread.wait_signal`（`core/host.h`）。

| 类别 | 调用点 | 改法 |
| --- | --- | --- |
| **1. 试一次，不行就睡，醒了再试** | 管道和 FIFO（`core/event/pipe.c:548`、`:592`、`:631`）、`shared_pipe.c:801`、socket（`core/net/socket.c:1455`、`:1682`、`:2745`）、Unix socket（`unix_socket.c:191`）、epoll/poll/select（`core/event/epoll.c:1574`、`:2107`、`:2121`、`:2316`、`:2330`）、文件锁（`core/fd/file_lock.c:238`、`:348`）、`core/instance/lease.c:278`、`wait4`（经进程表的 `host->wait`，`core/instance/process_table.c:1903`）、`pause` | 结构本来就是"登记、试一次、睡、注销"，睡前没有副作用。把等待记录从 C 栈（`KernelThreadBlocker blocker;`）搬进 task；睡改成"保持登记、返回停下"，醒来后整条系统调用重做 |
| **2. 唤醒本身就是结果** | futex（`core/event/futex.c:117`）、SysV IPC（`core/ipc/sysvipc.c:285`） | **不能重做**：futex 被唤醒时值可能没变，重做会看到值仍相等而再睡，唤醒就丢了；`FUTEX_CMP_REQUEUE` 还会把等待者挪到别的 futex 上。等待记录带上结果，唤醒时填结果，恢复后直接以它结束 |
| **3. 睡前有副作用或相对时间** | `nanosleep`（`core/task/clock.c:79`）、相对超时的 futex 和 `sigtimedwait`（`core/task/sys_signal.c:1014`）、`sigsuspend`（`sys_signal.c:961`）、`ppoll`、`epoll_pwait` | 截止时间第一次进入时算好存进 task（相当于 restart_block）；换过的信号掩码不再保存第二次（已有 `task->has_saved_mask`） |
| **4. 内核等别的线程** | `kernel_signal_stop_others`（`sys_signal.c:850`，execve 结束其他线程、快照冻结）、`kernel_signal_park`（`sys_signal.c:891`、`:896`，被停住的线程）、vfork 父进程的等待 | 变成调度器里的状态。被停住的线程就是"不可运行"。**`execve` 要拆阶段**：它执行到一半要等别人停下，而别人要由同一个线程去跑。这是设计量最大的一块 |

另外：

- **定时器线程**（`core/task/timer.c:237`，经 `HostThread.start` 开一个宿主线程）：M:1 下没有额外线程，改由调度器的时间队列驱动。
- **锁**（`KernelMutex`）：单线程下没有竞争，前提是没有线程拿着锁停下。"停下、之后重做"天然满足：停下时调用栈已经全部退回去了。

### 7.3 公共部分

只做一次：task 里的等待记录（重做型、带结果型）；系统调用分发器认识"停下"这个返回值；调度器（运行队列、时间队列、空闲时等宿主 I/O）。

### 7.4 在 Linux 上做、在 Linux 上测

1. **先在今天的 1:1 模型里实现"停下、之后重做"**：停下就是在宿主线程上睡，醒了回分发器重做。线程模型不变，只是阻塞的写法变了；`tests/linux`、`tests/core`、ASan 都能直接检查语义。
2. **再在 Linux 上做一个 M:1 的执行上下文提供者**（22 第 2.2 节 (b) M:N 的 N=1 特例）：所有 guest 线程在一个宿主线程上，用翻译代码里的计数器抢占，跑同一套测试。

做到第 2 步，浏览器上的 M:1 就只是换一个宿主。

## 8. 宿主：`host/wasm` 和嵌入方

### 8.1 导入接口

`vmia.wasm` 导入一份很小的接口，各嵌入方按能力实现，能力用声明的方式说明（像今天 fork 的能力，22 第 2.3 节）：

| 原语 | 必需 | 说明 |
| --- | --- | --- |
| 时间、随机数 | 是 | `performance.now`、`crypto.getRandomValues` |
| 异步 I/O 的提交和完成 | 是 | 文件、网络、原生桥都走这一条 |
| 跨内存拷贝 | 是 | 有 multi-memory 用 `memory.copy`，否则经 JS |
| 编译一个模块 | 否 | 没有就只用解释器 |
| 线程、等待和唤醒 | 否 | 有跨源隔离时用于以后的 M:N |

| 嵌入方 | 能力 | 用途 |
| --- | --- | --- |
| wasmtime、Node | 同步 I/O、真网络 | 开发和 CI，能在 Linux 容器里跑 |
| 浏览器 | 能编译模块，I/O 异步 | 主要形态 |
| iOS 的 WKWebView | 同浏览器，加原生桥（网络、文件），桥也是异步的 | iOS 上唯一合规用到 JIT 的路径；WKWebView 的响应头由 App 的 scheme handler 决定，能拿到跨源隔离 |

### 8.2 文件

- **第一版：rootfs 整个预载进内存。**`core/fs/imagefs` 读的就是内存里的 ELFROOT 包（"imagefs reads them in place, never copies or changes them and does no I/O of its own"，`core/fs/imagefs.h`）；Alpine 的 minirootfs 压缩后约 3 MB。可写的部分用 core 已有的 tmpfs 加 overlayfs。这样文件路径全部同步，不用"停下、之后重做"。
- **第二版：异步文件。**rootfs 按块流式读取（WebVM 按 128 KB 一块从网上取，缓存进 IndexedDB，[WebVM 2.0](https://labs.leaningtech.com/blog/webvm-20)），和挂载本机文件夹（第 2 节）一起做，用的是同一个机制：文件路径上的"停下、之后重做"，以及 `indexfs` 填目录、打开文件时的异步来源。
- 本机文件夹是 `core/fs/hostfs` 下层的又一个"目录文件系统"实现，和 `host/posix/dir_fs.h`、`host/win32/dir_fs.h` 并列；属主、权限、FIFO 和 socket 的标记文件都由 hostfs 补，不用重写。
- 持久化：tmpfs 和 overlay 的内容定期存进 OPFS，或者整个实例拍快照（第 9 节）。

### 8.3 网络

- **出网**：`core/net` 已有 SOCKS5 和 HTTP CONNECT 的握手状态机（`core/net/tunnel.h`，"Pure: no host calls"），今天由 broker 经宿主 socket 连代理（`core/net/dialer.h`）。浏览器里把这条连接换成连中继的 WebSocket，中继再转成 SOCKS5。中继是任何人都能部署的小服务。
- **外部连进来**：中继代表实例开一个公网端口或子域名，外部连接作为子流经同一条 WebSocket 送进来，在 guest 看来就是 `accept` 到一个连接。相当于把 `-p` 端口发布（`KERNEL_LOOPBACK_PUBLISH`）的目标从宿主端口换成中继。页面自己访问 guest 里的服务，也可以由 Service Worker 拦截请求转进去（未验证）。
- **回环要放进 core**：今天 guest 的 127.0.0.1 连接是宿主回环上的 socket（`core/net/loopback.h`："A guest socket on these addresses is still a host socket"）。浏览器里没有宿主 socket，guest 进程之间的 TCP/UDP 要完全在 `core/` 里实现。Unix socket 已经是这样做的（14-unix-sockets）。

## 9. 快照

- **原生拍、浏览器恢复**：在原生环境把程序启动、预热好，拍快照，浏览器直接接着跑。冷启动、动态链接、首次翻译这些在浏览器里最贵的步骤都能跳过（Boxedwine64 首次加载要一分钟左右）。iOS 后台被杀之后也靠它恢复。今天 Windows worker 已经能恢复 Linux 拍的快照（11-snapshot，"跨主机迁移"）。
- **快照要记两个名字**：CPU 基线（已有，`abi/cpu_model.h`），以及新加的**布局名**。原生布局在 16–80 TiB（`MM_ARENA`），wasm 默认档要求全部映射在 4 GiB 以内，所以原生端拍给 wasm 用的快照，启动时要选"低 4 GiB"布局（`MmSpace.use_window_arena` 的变体）。
- 今天实例里有别的进程时快照会被拒绝（AGENTS.md，"Known sharp edges"）。M:1 下整个实例在一个 wasm 线程里，概念上更容易拍；格式上依赖快照格式 1 的多进程支持（23 第 1.5 节）。

## 10. 性能估计（未测）

| 负载 | 只有解释器 | 有翻译器（目标） | 今天的原生引擎 |
| --- | --- | --- | --- |
| 整数计算 | 15–40 倍 | 1.5–3 倍 | 约 1.0–1.2 倍 |
| 访存密集 | 20–50 倍 | 2–4 倍 | 约 1.0 倍 |
| 解释器类（Python、JS 解释器） | 30–60 倍 | 4–8 倍 | 1.2–1.5 倍（`cpu.interp`，22 第 14 节） |
| SIMD | 30 倍以上 | 2–4 倍 | 约 1.0 倍 |
| 系统调用、内存里的文件 | 可能比原生快：系统调用就是函数调用，不切换到内核 | 同左 | 约 1–2 倍 |
| 进程创建 | 可能比今天快：不新建宿主进程 | 同左 | fork+exec 约 20 倍 |

依据：wasm 本身对原生约慢 1.45–1.55 倍（[Not So Fast](https://www.usenix.org/conference/atc19/presentation/jangda)，USENIX ATC 2019，SPEC），之后各引擎有改进，按 1.2–1.5 倍估；翻译至少再乘 1.3 倍。短命进程多的负载（shell、构建）主要取决于翻译缓存和快照，不取决于稳态速度：今天原生引擎的 `gcc -O2 -c` 是原生 83 ms 对 658 ms（22 第 14 节），主要花在翻译上，浏览器里还要多一道编译。没有跨源隔离时只有一个核。

**要先验证**：写一个最小的 x86-64 → wasm 翻译器原型，只覆盖几个基准用到的指令，按第 5.2 节的样子生成代码（寄存器在内存里、按档位访存、写检查、回边检查、间接跳转查表、惰性标志），在 Node 和 Chromium 里和原生、普通 wasm 交替运行比较。用 clang 编 C 模型来估是不行的：clang 看得到源码，会做我们的翻译器做不到的优化，数字会偏乐观。

## 11. 风险和没有验证的

- **Safari 和 iOS 的行为在 Linux 容器里验证不了**：Memory64、multi-memory、JSPI 的实际状态，WKWebView 的跨源隔离，iOS 的内存上限和后台行为，都只能写"未验证"。这台机器上有 Chromium（Playwright 自带），浏览器路径的其余部分可以实测。
- **图形**：Wine 能运行，不等于 Windows 程序能显示出来。浏览器里要有 X11 或 Wayland 服务端画到 canvas 上（`display/` 是 macOS 的 Wayland 合成器，思路可参考）；3D 要从 OpenGL/Vulkan 变到 WebGL/WebGPU，是一个独立的大项目。先走 guest 里的 Mesa 软件渲染（llvmpipe）：不需要宿主 GPU，但慢，而且 llvmpipe 自己会 JIT。图形是单独的一条线，在命令行程序能跑之后。
- **竞争**：gex 在时间上领先，定位最接近。vmia 的差异化在第 3 节。
- **App Store 规则**：iOS 上运行下载的代码受审核规则限制，这不是技术问题，本文不讨论。
- **许可**：gex 是 AGPL-3.0，QEMU 是 GPL，都不能直接取代码。本仓库没有许可证文件。

## 12. 可移植性的实测

用 zig 0.15.2 把 `core`、`abi`、`abi-aarch64` 三节的 109 个文件逐个按 `wasm32-wasi`（`-pthread -matomics -mbulk-memory`）编译：23 个通过，86 个失败。失败几乎全是一个原因：`core/errno_map.h` 引用了 7 个 WASI 没有的宿主 errno 名（`EUSERS`、`ETOOMANYREFS`、`ESOCKTNOSUPPORT`、`ESHUTDOWN`、`EPFNOSUPPORT`、`ENOTBLK`、`EHOSTDOWN`），每个包含它的文件都停在这里。此外第一轮只看到两处：

- `core/net/socket.c` 直接包含宿主的 socket 头文件（`sys/socket.h`、`poll.h`、`winsock2.h`）。这本来就违反"`core/` 不包含宿主头文件"的规则（AGENTS.md），应该移到宿主层。
- `core/util/sha256.c` 用了 `cpuid.h` 和 `immintrin.h`，要按目标挑实现。

errno 这一层挡住了后面所有的错误，所以"`core/` 能编译成 wasm"还没有验证。

## 13. 顺序

每一步都在 Linux 上做、用现有测试验证，而且做完之后各个宿主都受益。

1. **性能原型**（第 10 节）：最小的 x86-64 → wasm 翻译器，得到真实的数字。不进仓库，结论写回本文。
2. **阻塞改成"停下、之后重做"**，先在 1:1 模型里（第 7.4 节第 1 步）。
3. **core 访问 guest 内存收口**：78 处 `guest_memory_data()` 改成访问函数（第 4.3 节）。
4. **一个宿主进程里跑多个 guest 进程**（22 第 13 节下一步 2、3）：进程级全局变量收进进程对象，进程内的 fork 和 exec。
5. **M:1 执行上下文提供者**，在 Linux 上（第 7.4 节第 2 步）；定时器线程和 broker 并进事件循环。
6. **两档地址空间**：契约改动、两级表、块可访问时才分配、运行中升档、布局名进快照（第 4.3 节）；回环网络进 core（第 8.3 节）。
7. **解释器**：`x86-64-v2` 加 x87，用随机指令差分测试和原生逐条对拍（第 5.5 节）。
8. **`host/wasm`**、可移植性修补（第 12 节）、预载的 rootfs：第一个能跑 busybox 的 `vmia.wasm`，先在 wasmtime 或 Node 里，再进 Chromium。
9. **wasm 翻译器**作为热代码层，翻译结果持久化。
10. 以后：异步文件（流式 rootfs、本机文件夹）、中继（出网和反向代理）、32 位兼容模式、`x86-64-v3`、Wine 和图形、M:N。
