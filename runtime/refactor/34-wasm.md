# WebAssembly 宿主：一个 `vmia.wasm`，在浏览器和任何 wasm 运行时里运行

本文是评估加设计，不是执行记录。代码只有第 12 节说的可移植性修补。问题是：能不能把 vmia 做成一个 `vmia.wasm`，在任何能跑 WebAssembly 的地方运行不加修改的 Linux 程序，包括浏览器和 iOS 上的 WKWebView。下面的事实，凡是来自本仓库的都给了文件和行号；来自外部的给了出处；没有测量的数字都标为估计。

行号对应提交 `b52149a`。

## 0. 结论

- **能做。**真正做不到的只有两件：没有中继服务器时的任何网络，以及超过 wasm32 4 GiB 的单进程内存（要等 Safari 正式支持 Memory64）。第 2 节逐项列出。
- **定位：wasm 是 vmia 的又一个宿主，不是一个新产品。**它的特点（第 3 节）是：**同一份 `core/` 跑原生宿主和浏览器**，因而**快照能在原生和浏览器之间迁移**；原生宿主上已经接近原生速度。浏览器端不依赖跨源隔离和 JSPI 是设计原则（最低要求）。
- **已经定下的选择：**
  - **guest 先做 x86-64 Linux 程序**，32 位兼容模式（Wine 的 WoW64）已加（37-ir 第 6.1 节）。理由：现有的 Linux、Windows 宿主本来就跑 x86-64，快照能迁移，Windows 程序经 Wine 能跑，这台机器的原生执行就是对照答案。代价是 x87、标志位和变长指令，第 5.3 节。AArch64 以后作为第二个前端。
  - **翻译器是"前端 → 不带任何指令集特点的 IR → 多个后端"**：解释器、运行时 wasm 生成器（第 1 层），以后加离线的"IR 转 C 再交给 clang"。三者共用一个块 ABI、一张函数表、一种按内容做键的翻译单元，第 5 节。
  - **执行上下文是 M:1**：一个实例的全部 guest 线程和进程跑在一个 wasm 线程上，抢占靠翻译代码里的检查。**不要求 COOP/COEP**。页面跨源隔离时以后可以扩成 M:N，作为增强，第 6 节。
  - **地址空间是第四个提供者**：每个 guest 进程一块 wasm 内存，默认**恒等映射**（guest 地址就是 wasm 偏移），需要时**升档**为分块窗口。两档是同一个模型，第 4 节。
- **先打通，再求快。**最大的风险在 `core/`（能不能编译成 wasm32、阻塞改成"停下、之后重做"），不在翻译器。所以顺序是 `core/` 先编译通过，再用解释器打通 `vmia.wasm`，最后上翻译器，第 13 节。
- **几乎所有工作都能先在 Linux 上做、用现有测试验证**；Safari、iOS 和微信内置浏览器的行为在这里验证不了，只能写"未验证"。

## 1. 目标和范围

| 目标 | 本文的回答 |
| --- | --- |
| 产物是一个 `vmia.wasm` 加一份很小的导入接口 | 是。各嵌入方（浏览器、wasmtime、Node、iOS 的 WKWebView）按自己有的能力实现接口，第 8 节 |
| 任何地方都能跑，包括浏览器 | 是。浏览器是限制最多的嵌入方，按它设计 |
| 不要求 COOP | 是。没有跨源隔离时是单核；有时以后可以扩成多核 |
| 运行不加修改的 Linux ELF（x86-64） | 是，在一个命名的 CPU 基线内（第 5.4 节），包括 64 位进程里的 32 位代码（Wine 的 WoW64，37-ir 第 6.1 节）；纯 32 位的 Linux 程序（ELF32）不支持 |
| iOS | 走 WKWebView，跑同一个 `vmia.wasm`。iOS 原生（不经 wasm、不用 JIT）是另一个产物：同一份 C 代码编译成 arm64，用同一个解释器，地址空间用 22 的窗口 |
| 外网、外部连进来、本机文件 | 都能做，前两者需要中继服务器，第 8 节 |
| 性能 | 目标是有翻译器时稳态计算为原生的 1.5–3 倍，第 10 节。**估计，未测** |

不做的：Memory64 之外的大内存；图形和 Wine 的显示（第 11 节）；Darwin 人格（运行 macOS 程序）。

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

## 3. 定位

- **同一个 `core/` 跑在原生 Linux、macOS、Windows 和 wasm 上。**
- **快照能在原生和浏览器之间迁移**（第 9 节）。
- **通用的 Linux，不为 Wine 做特例**：Wine 只是 guest 里的一个普通 Linux 程序（AGENTS.md："No workarounds for one program"）。
- **不要求 COOP，也不要求 JSPI**。这是最低要求：安卓微信的 XWeb 已经是 Chromium 150 前后（[掘金](https://juejin.cn/post/7708252569436897331)，数字前后不一致），很可能有 JSPI。真正可能的差别在 iOS 上基于 WKWebView 的 App 内浏览器（微信等）：没有 JSPI，能不能跨源隔离没人实测过（[唯一的说法](https://github.com/brianhliou/mistboard/issues/462)未经核实）。
- **严格档**能跑需要大预留的程序（Chromium、Electron），只有恒等映射跑不了（第 4.5 节）。
- 以原生运行为对照的测试。

## 4. 地址空间：第四个提供者

### 4.0 现在：分页窗口（已做）

一块 wasm 内存，所有进程共用；每个进程的地址空间是一个**分页窗口**（`arch/window.h` 的第三种窗口，线性、分块之外），
guest 地址空间 4 GiB（`WASM_SPACE_BYTES`），按 64 KiB 的块（一个 wasm 页，`WASM_CHUNK_SHIFT`）放在模块内存里任意
位置。第 4.1 到 4.4 节是走到这里之前的设计，与这里不同处以这里为准（不是每进程一块内存，也没有"两档"：只有一档，
读写都检查）。

**表**（`core/mm/guest_paged.{h,c}`，与宿主无关；宿主只管块本身：复制、引用计数、清零，`GuestPagedHost`）：

| 表 | 每项 | 谁读 |
| --- | --- | --- |
| `slot[c]` | 块 c 在宿主上的地址（没写过的匿名内存是公共的零块），没有映射时 0 | core（`guest_window_host`，经 `guest_memory_*`） |
| `load[c]` | 块里每页都可读时等于 `slot[c]`，否则 0 | 解释器、翻译出的代码的读 |
| `store[c]` | 块里每页都可读写、且块是这个进程独有时等于 `slot[c]`，否则 0 | 写，以及原子的读改写 |
| `pages[g >> 12]` | 每 4 KiB 页的 `MAPPED`、`READ`、`WRITE`，块不是独有时加 `COPY` | 中路（`guest_window_paged_access`） |

所以**权限不花快路径的钱**：一次访问读哪张表就是它要的权限。快路径是"查表、项非 0、不出块"；否则到中路，按页查
（块里各页权限不同，比如 glibc 线程栈的 guard 页、只读页旁边的可写页）；中路也不行就到宿主的回调，由区域表决定是
`MAPERR`（没有映射）还是 `ACCERR`（有映射、不许这样访问），给出精确的 SIGSEGV。块里一页都没有映射时块还给宿主；
`PROT_NONE` 的页留着块和字节（Linux 也留着）。所有表在什么都没映射时全是 0，所以结束的进程的表原样给下一个进程
（每个进程 1.75 MiB：三张 65536 项的指针表加 1 MiB 的页表）。

**按需分配和写时复制**（同一个机制，像 Linux 的页表）：
- 映射匿名内存不拿块：`slot` 指向整个模块共用的一块**零块**（`GuestPagedHost.zero`，从来不写），`load` 也指向它，
  `store` 为 0，页带 `COPY`。只读不写的内存不占内存。
- 第一次写落到慢路径：解释器的回调、AOT 的导入 `vmia.access`（worker 在这里直接复制，再返回地址，不离开 AOT 的
  代码）、core 自己的写（`guest_memory_prefix` 带 `GUEST_WRITE` 时、`guest_memory_write`/`_fill`、`guest_memory_own`）
  都先 `guest_paged_own`：块不是独有就复制一块（零块的"复制"是拿一块干净的），再填表。
- fork 不复制内容（`MmHost.copy`，`guest_paged_fork`）：子进程的 `slot` 指父进程的块，块的引用计数加一，两边的
  `store` 都置 0；谁先写谁复制。剩下最后一个持有者时不再复制，下次写只是把 `store` 填回来。子进程在同一块里还有
  别的映射（比如 `MADV_WIPEONFORK` 的页）时，那一块退回到复制那一段。线程手里的翻译（解释器的 TLB、AOT 上下文）
  在 fork 之后都作废：fork 结束前进程的代数加一；vmia-mt.wasm 里父进程别的线程在 fork 复制期间不跑 guest 代码
  （`HostTask.fork_quiesce`，4.0.1 节）。
- `MADV_DONTNEED` 盖住整块就换回零块、还掉原来的块；只盖一部分就清那几页。映射零页也一样。
- 文件映射：镜像里的文件（`kernel_imagefs_contents`，字节在实例的整个生命期里不动也不变，`MmSource.lasting`）
  映射时，映射整块盖住、又整块在文件里的块直接**借**文件的字节（`guest_paged_borrow`：`slot` 就是文件字节的地址，
  `load` 指向它，带 `COPY`），第一次写才复制成自己的块；头尾不满一块的部分、文件末尾那块、以及不是镜像里的文件
  （上层的文件，读进一份临时副本）照旧映射时拷。宿主借出去的字节不是块：`is_chunk` 位图区分，`shared` 对它为真，
  `hold`/`give` 不碰它，`copy` 整块复制。fork 照样共享借来的 `slot`。
- 程序装载也走这条路（`core/task/image.c` 的 `fill_in_place`，宿主声明 `MmHost.reads_in_place`）：镜像里的程序按段
  逐页映射（`map_segments`），没写过的页是文件本身，所有跑同一个程序的进程共用一份；以前每次 exec 都把 busybox 和
  ld-musl 拷一遍。其他宿主不声明，照旧。
- 共享匿名内存（`MAP_SHARED | MAP_ANONYMOUS`）：页带 `guest_paged` 自己的 `SHARED` 位（读的一方看不到），这样的块
  映射时就拿（不是零块），不写时复制，`store` 直接给出；fork 时子进程持有同一批块（`MmHost.share`，
  `guest_paged_share`），谁写对方都看得到。以前当私有内存，fork 时 `share` 为空，fork 直接失败（`ENOSYS`）。
- mremap（`MmHost.move`，`guest_paged_move`）：一块里只有这个映射、搬到块里同一位置时，整块挪 `slot`，不拷字节；
  否则拷那一段。以前一律映射新地址、整段拷贝、再取消旧的。共享内存也能搬了（以前 `ENOMEM`）。
- 块的粒度是 64 KiB、Linux 是一页：一块里既有共享内存又有别的映射时（只有 `MAP_FIXED`、`MREMAP_FIXED` 会这样放，
  布局本来给共享内存整 64 KiB），按页做，和 Linux 一样（`core/mm/guest_paged_apart.[ch]`，"分出去的页"）。规则是
  **一块的 `slot` 只放一种内存**：放了别的内存的块里，共享内存的页带 `GUEST_WINDOW_PAGE_APART`，字节在它自己的共享块
  里（每页 `hold` 一次那个块），地址记在窗口自己的一张按页号排好的表里，读的一方经 `GuestWindow.apart` 拿到；这种块的
  `load`/`store` 是 0，所以解释器和 AOT 代码对这一块的每次访存都走页（`guest_window_paged_host`；跨两页、其中有分出去
  的页时走 core 的逐段读写）。几个入口：在别的进程也持有的共享内存上映射一部分私有内存（其余共享页分出去，
  `guest_paged_apart_out`）、往有私有页的块里映射共享内存（新的共享块，分出去，`guest_paged_apart_new`）、fork 时把共享
  内存 share 进还有别的映射的块（`guest_paged_apart_take`）、把共享内存搬到块里另一个位置（新位置的页分出去，指向原来
  的字节；旧位置变成普通私有内存，随后取消映射）。代价只落在这种块上：每次访存多一次查页（AOT 代码退回解释器那条
  路），这种页另占一个整块；没有分出去的页时表不存在、不占内存。以前这些情况一律拒绝（`ENOMEM`），而且 fork 时在
  同一个 `slot` 里有私有页和共享页的块会把私有页也当成共享（`settle` 看到 `SHARED` 就不再写时复制），现在私有页照样
  写时复制。`tests/linux/mixed_chunks.c`（检查 V，解释器和 AOT 两种方式）：共享内存 `MAP_FIXED` 进私有块再 fork、fork
  后在子进程持有的共享内存上 `MAP_FIXED` 一页私有、别的进程持有的共享内存 `MREMAP_FIXED` 到私有块中间、跨私有页和
  共享页边界的 8 字节写和 `memcpy`、两层 fork 加周围的 munmap 和 mprotect，与原生逐行相同；以前第 1 行就不同，第 2 个
  用例挂住。
- **块搬了家，记着旧地址的都要重读。** 第一次写让进程换到自己的块，别处可能还拿着旧块的宿主地址：解释器的
  TLB、AOT 上下文里按页的连续内存段和它留着的内存范围（[61-regions.md](61-regions.md) 10.7）、模块的全局量和局部变量。`GuestPaged.moves` 在搬块（`own`）和映射改变（`guest_paged_changed`）时加，这些地方把它和
  映射的代际一起比（`wasm_space_moves`、`proc_ctx_gen`），变了就全丢掉。翻译出的代码自己碰到要先复制的写时，
  不在模块里换块，而是当成出错离开，由解释器写，再进来时一切重读：模块的局部变量里可能还有同一块的读地址，
  换了块没有办法告诉它。以前由几个写的地方各自加代际，内核替 guest 写内存（`wait4` 的状态、`read`）时漏了，
  fork 之后的进程会读到写之前的字节；`apk` 的触发脚本以信号 11 结束就是它。`tests/linux/fork_copy_out.c`
  （检查 V）和 `tests/core/test_guest_paged.c` 守着它。vmia-mt.wasm 里同一进程的另一个线程正在
  模块里跑时，段不含别的线程第一次写会搬走的块，代码用段之前先比较 `GuestPaged.moves`（`arch/ir/wasm.h`，
  "Memory"）；没有覆盖的是循环留着地址的那几圈，和解释器正在跑的那条链（90-known-defects.md）。
- 没有内存给复制时：系统调用的写返回 `EFAULT`，guest 指令得到 `SIGBUS`（Linux 在这里是 OOM killer）；只有
  core 不检查就写的地方（装载程序的段等）会结束整个模块，并在 stderr 说明。

**内存对象的字节**（`host/nommu/memory_object.h`：memfd、tmpfs 文件、GPU 缓冲、只读映射共用的映像文件）在块的整倍数处，
由各宿主给（`wasm_object_bytes`）：窗口的一块要能直接是对象的一块，否则 `guest_paged_map_bytes` 只能把每一页都分出去，
那段映射的每次访存都查页。这里它们是整块的段：从 `wasm_linear_fresh` 来的（本来就是零，不再清），
还回来的按地址排好、相邻的并成一段（`host/nommu/chunk_runs.[ch]`，检查 A 的 `test_chunk_runs`），下一个对象取够用的最小
一段；块池没有空闲块时也先从这里取，再长内存。对齐不花任何字节。2026-12-22 到 12-29 之间字节来自 `malloc`（为了不浪费
对齐的那 64 KiB），于是几乎没有一段共享映射是直接访问的：冒险岛客户端登录画面里，一个在 512 KiB 的 GPU 缓冲
里读写的拷贝循环占了采样里繁忙时间的近一半，每 16 字节都要查页；改后查页从执行的指令的 8% 降到 0.6%。`host_memory_create` 现在断言
对齐。

**块池**（`host/wasm/memory.c`）：块从 `memory.grow` 一次长 16 块（1 MiB，浏览器里长内存慢），还回来的进空闲链（被相同的块
顶替下来的先等一等，4.0.2 节），下次复制直接用。每块 16 位的"脏"位（哪几页可能不是零：独有的块里 guest 可写的页、宿主写过的页）：拿一块干净的只清脏页，
复制只拷对方的脏页，所以浏览器算的跟着 guest 真正写过的页走。每块一个持有者计数。
池是整个模块一份，vmia-mt.wasm 里几个 worker 同时用它（各跑别的 guest 进程，fork 后两个进程持有同一批块）：
空闲链和回收的页表归一把锁（`pool_lock`）；持有者计数和"是不是池里的块"的位用原子操作（一块的计数是两个进程的，
八块共用一个字节的位）；脏位不用，一块只在一个进程独有时才写（共有的先复制）。原来全没有保护：两个 worker 同时
往空闲栈里还块会对同一个指针 `realloc` 两次，同一块会被两边各拿一次。没验证的：并发的错误在本地没有复现过
（CI 上 aarch64 的 mt 冒烟测试一次 `calloc` 越界，原因未定，这是查它时找到的；见 90-known-defects.md）。

**core 的访问收口**：一段 guest 地址在宿主上可能分几段，所以 core 不再拿一个指针当整段用。`guest_memory_prefix`
只管权限；拷贝按段走（`guest_memory_read`、`_write`、`_fill`、`guest_copy_in/out/string`）；只在整段在宿主上连续时
`guest_memory_span` 才给指针（futex、epoll 等就地读写一个字的地方）。原来的"截到第一段"的语义留给宿主和引擎用，
名字说清楚（`guest_memory_piece_prefix`），它们的窗口只有线性和分块，与原来逐字节相同。socket 的 sendmsg/recvmsg、
ifreq、mremap、ELF 装载（`ImageSink`）、初始栈（`guest_initial_stack_in`，在宿主上建好再分段写）都按段改了。

**翻译出的代码**（`arch/ir/wasm.c`）：每次访问先在上下文（`IrWasmContext`）里查按页的连续内存段（39-aot.md 10.24 节；
最早的做法是直接查 `load`、`store` 两张表）；没有就调导入的 `vmia.access`（`ir_wasm_run`，即中路），0 就以 `IR_EXIT_FAULT` 离开，worker 把出错的那一片交给解释器
重做（`AOT_INTERPRET`），由解释器的回调决定是哪种错。解释器（`IrMemory.paged`）走同样的三层。

**验证**：`tests/linux/page_protection.c`（检查 V 在解释器和 AOT 两种方式下跑，与原生对比）：读写空指针、只读页、
`PROT_NONE`、改回后内容还在、从中间 munmap 一页、guard 页、fork 的副本、300 KiB 的管道读写和 `getrandom`（跨好几个
不连续的块）。旧的线性窗口在其中 6 行与原生不同（空指针读写不出错、只读页可写、`PROT_NONE` 可读、取消映射的页可读、
guard 页可写），现在全部一致。`tests/core/test_guest_paged.c`（表、混合块、跨块拷贝、还块、ENOMEM、分出去的页、清空后全零）；
`test_ir_diff` 加了分页窗口一种模式（块 8 KiB，随机的权限），`tests/wasm/ir_diff.sh` 的两边都用分页窗口，0 个不同。

**实测**（Node 22，x86-64 Linux 容器，旧新交替 3 轮取中位数；"线性"是模块内存的长度，"非零"是其中不是零的 MiB，
即浏览器实际算的）：

负载：`loop` 是 shell 数到 20000，`md5` 是三次 `md5sum /bin/busybox`，`par` 是 8 个并发子 shell 各数到 2000，`ls` 是
`ls -la /bin /lib /etc | wc -l`。

| 负载 | 方式 | 时间，旧 → 新（比值） | 线性 MiB | 非零 MiB |
| --- | --- | --- | --- | --- |
| loop | 解释器 | 7.17 → 7.00 s（0.98） | 261 → 144 | 24.3 → 24.3 |
| loop | AOT | 3.40 → 4.21 s（1.24） | 253 → 137 | 16.5 → 16.5 |
| md5 | 解释器 | 0.48 → 0.45 s（0.94） | 263 → 147 | 24.4 → 24.5 |
| md5 | AOT | 0.29 → 0.26 s（0.91） | 256 → 140 | 14.8 → 15.0 |
| par | 解释器 | 7.17 → 6.78 s（0.94） | 1287 → 238 | 37.7 → 37.8 |
| par | AOT | 3.53 → 3.95 s（1.12） | 1279 → 230 | 29.6 → 29.6 |
| ls | 解释器 | 0.46 → 0.34 s（0.74） | 521 → 171 | 31.6 → 31.7 |
| ls | AOT | 0.52 → 0.31 s（0.61） | 512 → 162 | 20.3 → 20.5 |

AOT 的计算密集负载慢了：每次访存多一次查表（原来是比较一次界再加基址）。之后去掉了单字节访问的越块比较，再交替
跑两轮，`loop` 的 AOT 是 3.52 → 4.16 s（1.18）。`ls`、`md5` 快了，主要因为 exec 和映射不再整块清零 128 MiB 窗口里
碰过的页。省下 AOT 这部分的办法是块内按基址寄存器缓存查表的结果（同一块里经 `rsp` 的访问只查一次），没有做。

线性内存不再按"每个进程一个 128 MiB 的窗口"长：8 个并发子 shell 从 1.28 GiB 降到 238 MiB，同时活着的进程数不再受
4 GiB / 128 MiB 限制。非零页几乎不变：这一步块在映射时就拿（下面的按需分配和写时复制改了这一点）。

**按需分配和写时复制之后的实测**（同一台机器，三个版本交替 3 轮取中位数：线性窗口 / 映射时拿块的分页窗口 /
按需加写时复制；"线性/非零" MiB）：

| 负载 | 方式 | 线性窗口 | 映射时拿块 | 按需 + 写时复制 |
| --- | --- | --- | --- | --- |
| 8 个并发子 shell | 解释器 | 7.39 s，1287/37.7 | 6.63 s，238/37.8 | 6.77 s，156/**28.2** |
| 8 个并发子 shell | AOT | 3.68 s，1279/29.6 | 3.98 s，230/29.6 | 3.88 s，148/**20.1** |
| 40 次 `ls /`（fork+exec） | 解释器 | 0.80 s，397/30.0 | 0.64 s，165/30.2 | **0.53 s**，149/30.0 |
| 40 次 `ls /` | AOT | 0.62 s，386/18.2 | 0.52 s，153/18.3 | **0.43 s**，139/18.3 |
| shell 数到 20000 | AOT | 3.55 s，253/16.5 | 3.98 s，137/16.5 | 4.28 s，129/16.5 |
| `tests/linux/lazy_memory`（映射 1 GiB、预留 2 GiB） | 解释器 | | 3.75 s，2180/19.3 | 1.65 s，**130/10.9** |

并发进程的非零内存少了约三分之一（子 shell 不再各有一份父进程内存的副本）；fork 多的负载快了 17%（不再复制）；
大映射、大预留不再撑大模块内存。单个进程的非零页基本不变：它主要是模块自己的堆（块缓存、镜像），不是 guest 内存。
shell 循环的 AOT 在三轮里 3.6 到 4.7 s 之间跳，按需分配不改快路径，这里的差别没有超出这个范围。

**文件借用、共享内存和 mremap 之后的实测**（Node 22，同一台 x86-64 Linux 容器，新旧交替 3 轮，三轮的内存数字完全
相同；"线性/非零" MiB，非零是结束时模块内存里不是零的部分，块池里还回来的块的内容也算在内，所以接近峰值）：

| 负载 | 之前 | 之后 | 时间 |
| --- | --- | --- | --- |
| 12 个后台 `sleep 1` 加 7 个进程的管道（`cat /bin/busybox \| cat ... \| md5sum`） | 208/55.1 | 185/**31.4** | 1.31 → 1.33 s |
| `apk info \| wc -l`（apk 映射 libcrypto 等库） | 159/42.1 | 152/**35.1** | 0.53 → 0.53 s |
| 40 次 `ls /` | 149/30.0 | 146/27.7 | 0.48 → 0.48 s |

省下的主要是每个同时活着的进程不再各有一份 busybox 和 ld-musl 的代码（装载借用），以及库的只读部分。线性内存里
剩下的大头是从来没碰过的页（浏览器不为它付物理内存）。`tests/linux/lazy_memory.c` 加了：`MREMAP_FIXED` 到块里另一个
位置、`MREMAP_DONTUNMAP`、共享匿名内存跨两层 fork、`MADV_DONTNEED` 后内容还在、搬走后仍共享、一个 1 MiB 多的镜像
文件私有映射（文件的字节、写了是自己的、fork 里是父进程的、从一页处映射）；之前在 wasm 上共享内存那几行与原生不同
（后一行搬家时直接崩溃），现在逐行相同。

**4 GiB 以上：段，和不占东西的不可访问预留**（`core/mm/guest_paged_bands.{h,c}`、`host/nommu/paged_space.c`；
ESP32 共用）。47 位的 core 布局（`wasm_space_enable_64bit`，默认开）里，低 4 GiB 是上面的平表，往上每个对齐的
64 MiB 是一个**段**：自己一套上面的表（每段 28 KiB），有东西的段才有。
- **不可访问的私有匿名映射不进表**（`map_anonymous`）：`mmap(PROT_NONE)` 只在 core 的区域表里有，表里这些页
  是没映射（页字节 0），所在的段不存在就不建；那里原来有的东西照样没了（`MAP_FIXED` 盖上去是新内存）。所以规则是：
  **区域表说有映射、表里没映射的页，就是没碰过的不可访问预留，内容是零**。出错时区域表说有映射，照样是
  `SEGV_ACCERR`。V8 的 1 TiB 沙箱、4 GiB 指针压缩笼子、Go 和 Java 的堆预留都是这种。
- **变成可访问时才进表**：`MmHost.protect` 给出任何权限时，先把区域里表没有的页按 `PROT_NONE` 映射进来
  （`guest_paged_map_unmapped`：全部或者一页都不，出错时已映射的那几段取消），再改权限；改成 `PROT_NONE` 不碰没进表
  的页。读写过再改成 `PROT_NONE` 的页留着块和字节（与 Linux 相同），不会退回"没进表"。
- **fork**：core 的 `fork_region` 对有 `MmHost.copy` 的宿主按区域自己的权限映射子进程（以前一律先映射成可读写、
  拷完再改权限，1 TiB 的预留在子进程里要建 16384 个段）；`paged_fork` 只看父进程表里有的页：父进程那一段没有，
  子进程也不建；有，子进程把自己没进表的那些页先按 `PROT_NONE` 映射进来，再像别的内存一样共享块、写时复制。
- **mremap**（`host_move`）：不可访问的私有映射只搬表里有的页：新位置先整段取消，旧位置表里有的那几段在新位置按
  `PROT_NONE` 映射进来、拷字节，其余在新位置照样不进表（4 TiB 的预留碰过 1 MiB，搬它只建 1 个段）；原地增长什么都不做，
  `MREMAP_DONTUNMAP` 把旧位置表里有的页清零。跨段搬可访问的映射也一样一块一块地拷（`move_bytes`，宿主堆上最多一块），
  从没写过的块（零块）不拷。以前跨段搬是 `malloc(kept)` 整段的缓冲：wasm32 的 `size_t` 把 4 GiB 以上截掉，
  6 GiB 的映射一搬 vmia 就 `abort`（这个提交之前就有）；碰过一部分的大预留要先整段进表（4 TiB 是 65536 个段），
  模块内存用完，或者截断之后字节丢了（审查时找到，见下面的测试）。
  增长私有文件映射时 `host_move` 给的新部分是零（可访问的映射新部分按匿名内存进表，`PROT_NONE` 的不进表），而
  Linux 上那里是文件接下去的字节；现在由 core 补（`core/mm/mm.c` 的 `fill_grown`，04-kernel.md 的 `mremap` 一条），
  这里不管文件。测试 `tests/linux/remap_file.c`，检查 V 的 `a file mapping grown`。
- **找段是常数时间**：按段基址的开放寻址散列（线性探查，最多半满，删除时后移、不留墓碑），另有按出现顺序的稠密
  列表给按序号遍历的人（ESP32 的换出扫描）；以前是线性扫一遍段数组，
  解释器和 AOT 的慢路径每次未命中都要扫。
- **别的线程不加锁地找段**（vmia-mt.wasm）：改段的只有拿着进程内存写锁（`MMW`）的那一个线程，别的线程在翻译出的
  代码的慢路径上找段不拿锁。所以：读者可能拿着的东西（段、散列表、列表）在 `exec`/退出（`guest_paged_bands_clear`）
  之前都不释放，表和列表长大时新的建好了再发布（release），旧的挂在 `retired` 上；删除一段时同一串里后面的段会往前
  挪，挪的时候 `changes` 是奇数（顺序锁），没找到的读者看到它变过就重找一遍，不会漏掉一直都在的段。审查时补的：原来
  删除先把位置清空再挪后面的段，另一个线程这时找同一串里别的段会落空（慢路径把它当成没映射，区域表说有映射，于是
  `SIGBUS`）；散列表长大时 `free` 旧表，正在探查旧表的线程读的是已释放的内存（以前的段数组 `realloc` 也是这样）。翻译出的
  代码不认识这些段，只留着从它们的表里取来的连续内存（39-aot.md 10.24 节）：映射一变就清空，未命中走 `vmia.access`
  再取。还拿着被换下的旧表的读者在旧表里可能找到一个已经走了的段（表全零，或者已经是备用的），这与刚找到就走了
  一样；找不到别的基址的段，因为探查比的是段的 `key`（基址 >> `band_shift`，32 位）。备用的段被另一个基址拿去时
  `key` 会变，而这时读者可能正看着它（旧表里，或刚走之前找到的），所以 `key` 原子地读写，读者要基址就用
  `guest_paged_band_base` 读一次（以前是不加原子的 `uint64_t base`：数据竞争）。`key` 是 32 位，段的地址到
  2^(32+`band_shift`) 为止（wasm 的 2^58，比 47 位大得多）；再往上 `guest_paged_bands_make` 返回 NULL。
- **段里什么都没映射时段就走**（`guest_paged_bands_settle`：所有块都还给了宿主），在取消映射、`PROT_NONE` 盖上、
  失败回退之后。走了的段连同它全零的表留在这个地址空间的备用链表里给下一个段用，`exec`/退出时才真正释放：别的
  线程（vmia-mt.wasm）的翻译出的代码在看到映射变了之前，读到的是一张全零的表（走慢路径），不是已经给了别人的内存。
  备用的段被下一个段拿去之后，还留着旧段里的连续内存（`IrWasmContext.run`）的线程访问旧段的地址会落到新段的内存上：只有
  一个线程在别的线程取消映射的同时还在用那块内存的 guest 会这样，没有处理。
- **取消一大片映射只看有的段**（`guest_paged_bands_unmap`）：范围跨的段位比现有的段多时按段的列表走，否则按地址找。
  `exec` 和退出取消的是整个 47 位地址空间（`mm_reset`），以前每 64 MiB 找一次段，两百万次，占 `busybox true` 一次
  fork+exec 的一半时间。表也只走到用过的最高那块（`GuestPaged.used`，只升不降，段重新启用时归零）：判断段空没空、
  清空，都不再走完整张表。
- **映射变了要重读什么**：会改映射的系统调用之后，worker 让从表里读来的东西失效（`mappings_changed`：翻译代码的上下文、
  解释器的 TLB，留着的块再和代码比一遍）；从某段字节推出来的东西（验证过的 musl 代码段、跳转缓存）只在 core 说那一段
  变了时丢（`exec_invalidate` 的范围、宿主的 `changed`）。以前前一种也丢掉验证过的 musl，每次 `mmap` 或 `munmap` 之后
  下一个 musl 入口都要把整个代码段再比一遍。测试：`tests/core/test_guest_paged_bands.c` 的 `unmap_ranges`（检查 E），
  `tests/wasm/libc_patched.c`（检查 V：程序在映射来来去去之间改写、改回 `strcmp` 的代码）。
  实测（Node 22，x86-64 Linux 容器，4 核，新旧交替 5 轮取中位数）：`sh` 起 60 个 `busybox true` 1592 → 642 ms；
  `awk` 5 万圈的数组循环（musl 约每 26 圈 `mmap`、`munmap` 一次）4010 → 3455 ms；不起进程也不改映射的 `sh` 循环不变。
  `vmia-mt.wasm` 里线程不停地映射和取消映射的 `tests/matrix/mm_churn.c 4 0`（各 3 轮）20.8 → 7.9 s。浏览器里没有测。
- **快照**：不可访问的区域只存表里有的页（`MmHost.held`，`host/nommu/paged_space.c` 的 `host_held`：没有段的那一片
  整段跳过，1 TiB 的预留查 16384 次段表），恢复时区域按 `PROT_NONE` 映射（不进表），存下的那几段先开成可读写、立即
  写入、再随整个区域改回 `PROT_NONE`：表里有、不可访问，与拍摄前一样（[11-snapshot.md](11-snapshot.md) 的"内存"）。
  以前保存时整个跳过不可访问的区域，用过一部分又改回 `PROT_NONE` 的预留恢复后是零（审查时找到，这个提交之前就有）。

实测（Node，x86-64 Linux 容器，`vmia.wasm` 默认方式（`node.mjs run`），旧新交替：预留和逐页写两行 3 轮，fork 和整个测试各 1 轮；RSS 是 node
进程的峰值）：

| 负载 | 之前 | 之后 | 原生 |
| --- | --- | --- | --- |
| 预留 1 TiB `PROT_NONE`（调用本身） | 2.38–2.47 s，峰值 RSS 569 MiB | 0.001 s，113 MiB（不预留时 112 MiB） | |
| 预留 1 TiB 后 20 次 fork | 587.8 s | 0.10 s（不预留时 0.10 s） | 0.003 s |
| 16 段 8 MiB、中间隔 128 MiB `PROT_NONE`，每页写 20 遍 | 0.33 s；先预留 1 TiB：0.51 s | 0.30 s；先预留 1 TiB：0.31 s | 0.077 s |
| `tests/linux/big_reservation.c`（同时 16 个 1 TiB 预留，再用、fork、mremap、64 次 4 TiB） | 141 s 后模块 `memory access out of bounds`，3.7 GiB | 0.63 s，151 MiB，与原生逐行相同 | 0.04 s |

`tests/linux/big_reservation.c` 在检查 V 里与原生逐行对比（解释器和 AOT）；审查时加了三段：4 TiB 的预留碰过 1 MiB
后整段 `MREMAP_FIXED` 搬走再长到 5 TiB（之前：28 s 后模块内存用完；单独跑这一段时 21 s、搬过去的字节是零），
`MREMAP_DONTUNMAP`，6 GiB 可访问映射跨段搬（之前 vmia `abort`，这个提交之前也是）。现在整个测试 0.65 s（vmia.wasm）、
1.3 s（vmia-mt.wasm），与原生逐行相同。

原生的那次在 Linux 6.8（项目 runner 的 Ubuntu 24.04，AMD EPYC 9754）上跑了六个小时没结束，直到 CI 的作业时限：碰过的
那 1 MiB 有了 `anon_vma`、预留的其余没有，6.8 改回 `PROT_NONE` 时不把它们并回一个映射（6.18 并），而 6.8 的 `mremap`
只搬一个映射之内的范围：`EFAULT`，而且 `MREMAP_FIXED` 的目的地已经先取消了映射。测试接着照样 `mprotect`（`ENOMEM`）、
照样读那里，`SIGSEGV` 的处理函数跳回 `read_at` 早已返回的栈帧（`siglongjmp` 到失效的 `sigjmp_buf`，未定义），之后每次跳
回去都是一次 `SI_KERNEL` 的 `SIGSEGV`，永远循环（`strace` 15 s 记到 54 万次）。`MREMAP_DONTUNMAP` 那段同样是三个映射。
现在：碰过的那块周围用 `MAP_FIXED` 再预留一次（`around`），新的映射接上那块的 `anon_vma`，6.8 和 6.18 上都是一个映射，
两边逐行相同（runner 上在 CI 的 systemd 沙箱里原生跑过，0.05 s；本机 6.18 也是）；每个调用失败都打印调用和 `errno`，
依赖它的那一步不做；`read_at` 之外的错误访问打印在哪一步并以状态 3 结束，不再跳回失效的栈帧。vmia 的区域相邻同权限就
合并（`core/mm/mm.c` 的 `coalesce`），所以 vmia 搬得动 6.8 拒绝的那种范围，像 6.18；它报告的内核版本是 6.6.0，这一点
没有照 6.8 的 `anon_vma` 规则去模仿。检查 V 的各步里，跑程序的都有时限（`tests/wasm/bounded.py`，到时连同它的进程组
结束，按名字算失败）：`tests/wasm/run.sh` 的每次原生运行（300 s）、每次 vmia.wasm 的运行（1800 s）和跑 guest 的脚本
（3600 s），`tests/wasm/ir_diff.sh` 的每次 Node 运行（1800 s），`tests/wasm/linux/build.sh` 的外部 CPU 契约（600 s），
SDK 那步的 `test_wasm_sdk.mjs`（`tests/release/wasm_sdk.sh`，1800 s）。没限时的只剩编译、打包和 `npm install --offline`。
`tests/linux/run.sh` 里 `expect` 之外的运行同样（`limited`，300 s）：原生的 oracle 和探测，以及 worker 的探测
（`--cpu x86-64-v3`/`v4` 能不能跑）和 `shadow-stop-continue` 那次放到后台的运行；只有到了时限才算挂住，之前的 124、137
（比如 OOM killer 的 `SIGKILL`）是命令自己的状态，算不算失败仍由调用处决定。

`insn_fetch` 在非 Intel 的主机上原生跳过被拒编码的长度（`Nx cs` 那些行，和 d4、0f a6、62 f1、8F 后面带字节的那几种在
页末被截断的行：长度是厂商的），vmia.wasm 给 guest 看的是 GenuineIntel，照样打印。所以在那样的主机上，V 的
"instruction fetch" 把模块输出里这些行去掉，其余逐行和原生比（项目的 AMD runner 上是 345 行里的 105 行：截断指令的
页错误、跨进可执行或不可执行的下一页、跳进去），并说明哪些没比、为什么；在 Intel 主机上整份比。

`tests/core/test_guest_paged_bands.c`（检查 E，ASan）测段的散列（3000 段、
每隔两段删一段后其余仍找得到、序号稠密、备用的表全零）、`guest_paged_map_unmapped` 的全有或全无，以及 3 个读者线程
不停地找段、同时一个线程删段又建段、表跟着长：一直在的段一次都不能落空（读者看段的 `epoch`，找的前后都在才算）。
192 个段的 `key` 挑成在 4096 格以内的任何表里都同一个起始格，排成一串，写者每次删的是串头，后面 191 个段都往前挪
一格，读者从串尾往前找，走的正是正在挪的那一串。测试把 `guest_paged_bands.c` 再编一遍（改名，
`GUEST_PAGED_BANDS_FIND_ONCE`：找不到就返回，不重找），要求那一遍读者**会**落空，证明这个用例真的碰到了这个竞争。
在 4 核 Intel Xeon 2.30GHz 的 x86-64 Linux 容器上（GCC 13，各 20000 轮）：不重找时落空 101349/1259731 次
（ASan+UBSan 下 291069/1268238，TSan 下 325991/1002623），重找时 0 次（TSan 没有报告数据竞争）。审查前的用例
（256 个散开的段，表长到 16384 格，负载约 5%，串很短）去掉重找也是 0 次落空（同一台机器跑 3 次），提交说明里写的
"去掉重找每次落空 13 万到 32 万次"在那个用例上复现不出来，不作数。没验证的：真的 Chromium/Electron/V8 没跑过；vmia-mt.wasm 下 guest 一级的并发测试当时没法用：
一个线程 `mprotect` 时别的线程在几百个区域的进程里会收到假的 `SIGSEGV`（与段无关，这个提交之前就有；
后来查实是系统调用之外不拿锁地读区域表，4.0.1 节）；ESP32 只编译了（主机编译器 `-fsyntax-only`）；gdb 的强制读（`FOLL_FORCE`，经 `mm_protect`
把那一页带进表）没跑过。

**还没做**（按顺序）：
1. **换出到 OPFS 或 IndexedDB**：块池满了时把冷块写出去，`slot` 置 0；访问时读回。这只能压住峰值，wasm 内存只增
   不减，已经长出来的不会还给浏览器。
2. **私有文件映射 `MADV_DONTNEED` 后读回文件的字节**：今天读回零（宿主不记得映射的是哪个文件）；Linux 是文件的字节。
   借用的块可以直接再借一次，需要宿主记下映射的来源。
3. **共享文件映射**（`MAP_SHARED` 一个文件，包括 System V 共享内存的 `shmat`）：今天拒绝（`ENODEV`）。tmpfs 的文件
   可以用同样的共享块实现。

### 4.0.1 系统调用之外读地址空间：拿着读端（vmia-mt.wasm，已做）

vmia-mt.wasm 里一个进程的线程分在几个 worker 上同时跑。改地址空间的系统调用（`mmap`、`munmap`、`mprotect`、
`mremap`、`madvise`、`brk`、`shmat`、`shmdt`、`execve`）在分派里拿着进程的地址空间锁（`KernelLocks.mm`）的
写端改区域表（`core/mm` 的 `GuestRegion` 数组：插入、拆分、合并时挪动、变长时换一块）和分页表。系统调用之外，
worker 自己也读这些：解释器和翻译出的代码走不了直接路径时的读写（`memory_read`、`memory_write`，AOT 的
`vmia.access` 和内建函数）、提升一个块时取指（`read_code`、`fetch_code`）和问代码可不可写（`writable`）、
在线 JIT 和 AOT 的编译（39-aot.md 10.14）、futex 的快路径拷参数、x86-64 的 `int 0x80` 认指令、只读区域的
列表（`vmia_aot_ro_regions`）、解释器的块计数。以前这些都不拿锁：一个线程 `mmap`/`munmap`/`mprotect` 的同时，
别的线程在慢路径上查区域表（`mm_find_region`、`guest_memory_prefix`）会读到挪了一半的数组，把映射着的地址
当成没映射：在自己刚映射、刚写过的页上收到 `SIGSEGV`（`SEGV_MAPERR`）或 `SIGBUS`，或在取程序正文的指令时
收到 `SIGSEGV`。`--debug aot=off` 也一样，与 JIT 无关（90-known-defects.md 里原来"一个线程反复 `mprotect`
时别的线程收到假的 `SIGSEGV`"的那一条就是它）。

现在这些读都拿读端（`wasm_memory_hold`、`wasm_memory_release`，`worker/wasm_aot_rt.c`；两个 wasm worker 共用）：

- **等，不试。** 读端拿不到时就等写的一方做完。写的一方只在自己的系统调用里拿着写端，拿着时不等别的
  worker：要睡的系统调用在 `kernel_block_begin` 里先放掉内核锁；AOT 的广播（换映像、废模块）不等辅助
  worker 应答；在线 JIT 不广播。所以等读端的 worker 等的是一段有限的工作，不会成环。
- **不重入。** 锁偏向写者（等着的写者挡住新的读者），同一个 worker 拿着读端又去拿一次，中间若有写者在等，
  就自己等自己。所以一个 worker 记着它拿着的那把（线程局部的 `held_memory`），里面再拿同一把什么都不做；
  当前任务的系统调用已经拿着 `mm`（`KERNEL_HELD_MEMORY`，读写都算）时也什么都不做。
- **拿得短。** 一次访问、一个块的提升、一批模块的读编装；一段连续跑的 guest 代码（下一条）；递信号、进系统调用之前都放掉。
  锁序是 `mm` 在前，`live.lock`（39-aot.md 10.14）、`aot_mt_lock` 在后：`run_slice_on` 在拿 `aot_mt_lock`
  之前拿读端，与提升里的次序一样。
- **跑 guest 代码的一段从头到尾拿着**（`worker/wasm_burst.h`，两个 worker 同一个）。翻译出的代码和解释器都留着宿主地址
  用上很多次，中间没有地方问"映射变了没有"，所以规则是：一个进程的映射，在它的任何一个线程正跑着一段时不变。一段从查块起，
  到回到切片的循环为止，至多 16384 块（翻译出的）或 2048 块（解释器）；进程的代数在拿到读端之后才比，改映射的在放掉写端之前
  才加。段里做的快系统调用只限不拿锁或只要读端的（`wasm_burst_syscall_ok`）。代价由改映射的线程付：它要等别的线程跑完手上的
  一段（下面"代价"）。

第二处，`guest_paged_own`（第一次写一块零块或借来的块时把它变成自己的：拷一份、改 `slot`、`load`、`store`）
只在读端下运行：写 guest 内存的系统调用拿的是读端，worker 的慢路径也是。两个线程同时第一次写同一块零块，
各拷一份、各装一次，后装的那份没有先写的那个字节：线程写的值丢了（下面的检查里 `p[SIZE-1]` 写了 2 读回 0，
过了一次系统调用还是 0）。现在 `GuestPaged.own_lock`（`core/mm/guest_paged.h`，一把互斥锁）包住
`guest_paged_own` 对低窗口逐块的查和改，后来的线程看到块已经是自己的就不再拷。其余改表的地方都拿着写端。
`guest_paged_destroy` 放掉它。

第三处，`fork`。`guest_paged_fork` 让子进程与父进程共用块：父进程的块标上 COPY、`store` 项清零，谁先写谁拷一份
（4.0 节）。父进程的别的线程这时在别的 worker 上照跑，它们手里的翻译（解释器每个线程 256 项的 TLB，
`IrInterp.tlb`，只在进入链时看进程的代数、或在自己的慢路径上才换）还留着这块的写项，没有谁让它们丢掉：线程照旧
往这块写，写进了子进程也拿着的块；等父进程拷出自己的一份装上（别的线程的 `mmap` 给新页清零，或慢路径第一次写），
这个线程再写的还是旧块，父进程看不到了。复现（审查的那个，和下面的 `mm_churn 3 3`）：一个线程的栈顶与别的线程
反复映射、取消映射的 64 KiB 在同一块里。fork 之后它 `call mprotect` 压的返回地址写进旧块，`ret` 却从新块读到
`call mmap` 那次留下的返回地址，回到 `mmap` 之后，`rax` 是 `mprotect` 的 0：看上去就是"`mmap` 返回了 0"，
`SIGSEGV` 在地址 0。插桩（记下每次拷块的线程、worker、`rip`，查完删了）看到：内核的 `mmap` 返回的不是 0，
`ret` 之后寄存器也对；出错的线程在辅助 worker 的解释器上，拷它栈顶那块的是别的线程（有一次是它自己）在
`mmap` 系统调用里。

现在 fork 不拷，照旧共用；让别的线程丢掉翻译的是 fork 自己：复制之前等别的线程都离开 guest 代码，复制期间不让
它们进来，放它们进来之前把代数加一（`HostTask.fork_quiesce`、`fork_resume`，`core/host.h`：core 的
`kernel_clone_guest` 对复制地址空间的 fork，即新进程、没有 `CLONE_VM` 的，在检查和复制的前后调用；两个 wasm
worker 实现，计数在 `worker/wasm_aot_rt.h` 的 `WasmQuiesce`）。

- **进出 guest 代码。** 线程在 `run_slice_on` 的每一轮里，查 AOT 表、提升、跑 AOT 或解释器的链之前
  `wasm_guest_enter`（进程的 `running` 加一），知道这一轮怎么结束之后、做系统调用和递信号之前 `wasm_guest_leave`。
  它的翻译只在这中间用，而且进来之后才读进程的代数：解释器比 `tlb_gen`，AOT 的 `prepare_context` 比
  `aot_ctx_gen`（换了 `page_gen`，模块里缓存栈和 TLS 那几块的全局变量也跟着作废），代数变了就丢掉。
- **fork 先等别的线程出来。** 进程有别的活线程时，`fork_quiesce` 先 `kernel_block_begin` 放掉这次系统调用拿着的锁，
  置 `stopped`（一次只有一个 fork 拿得到，另一个线程的 fork 在这里等），等 `running` 降到 0，再 `kernel_block_end`
  拿回锁；core 这之后才检查参数、复制。走到 `wasm_guest_enter` 的线程在那里等 `stopped` 清零，什么锁都不拿。
  `fork_resume`（fork 返回之后，成功、失败都调）先把进程的代数加一，再清 `stopped`：线程进来后读到新的代数，
  丢掉 fork 之前的翻译；fork 的线程自己的也一样，下一轮就丢。两边都是顺序一致的原子操作：线程先加 `running`
  再看 `stopped`，fork 先置 `stopped` 再看 `running`，总有一边看到另一边。
- **不成环。** fork 等的时候不拿锁，"等，不试"仍然成立：拿着锁的一方不等别的 worker。还在 guest 代码里的线程
  可能在等 `mm` 的读端（慢路径）、内核的锁（AOT 里就地做的快系统调用）、`aot_mt_lock`（提升、编译）：拿着它们的
  是别的线程的系统调用或提升，都是有限的工作，不等 fork。在门口等的线程什么都不拿，只占着它的 worker 直到 fork
  做完。fork 等的是别的线程跑完手上这一轮：解释器一条链，AOT 一次调用（至多这一片剩下的燃料）。
- **M:1 的 vmia.wasm** 只有一个 worker，系统调用时没有别的线程在跑，不等；`fork_resume` 照样加代数。以前 fork 之后
  加代数的只有 worker 在 `fork`、`vfork`、`clone`（57、58、56）之后调的 `invalidate`，没有 `clone3`（435）：
  `clone3` 做的 fork 之后，父进程自己的 TLB 和 AOT 上下文还留着写项，它接着写的东西写进了子进程也拿着的块，子进程
  读到的是父进程 fork 之后写的（`tests/linux/fork_after_write.c`，检查 V；改前 vmia-mt.wasm 和 vmia.wasm
  解释器和 AOT 每次都错：`clone3` 的三轮都读到父进程后写的，vmia.wasm 输出到文件时还多出重复的行，没有查是怎么来的）。glibc 的 `posix_spawn` 用 `clone3`。

上一版（`keep_written`）不这样做：进程有别的活线程时，fork 不共用父进程原地写过的块，当场全拷给子进程，别的线程手里的
写项就仍然指着父进程自己的块。它让多线程进程的 fork 把写过的内存翻倍：所有进程共用一块 4 GiB 的 wasm 内存，一个
写了 1800 MiB、另有一个线程的进程 `posix_spawn` 或 `fork`，整个实例就没有内存了（`vmia: no memory for the
interpreter's block`，125；单线程时同样大小没事）；`posix_spawn` 的子进程马上 `exec`，拷的几乎全白拷。现在
`tests/matrix/spawn_big.c` 检查这一点（下面）。

**检查。** `tests/matrix/mm_churn.c`（`prepare_rootfs.sh` 编成 `/usr/bin/mm_churn`），在
`moon run vmia:live-wasm-mt-node` 里与原生的输出逐字比较，三种：3 个线程各 2 万轮"映射 64 KiB、写首尾两个
字节、把第一页设为只读、读回、取消映射"，旁边主线程算 1 亿次（`mm_churn 3 1`）；4 个线程不 `mprotect`
（`4 0`）；3 个线程不停地读一页，主线程在 256 页里每隔一页只读的映射（几百个区域）里把另一页只读、可写
来回 2 万次（`3 2`，原来已知缺陷的复现）；3 个线程不停地映射、写、只读、取消映射，主线程 fork 600 次、
每个子进程写一块 `malloc` 来的内存就退出（`3 3`：每个线程先映射一次、等下一个线程的栈建在它下面再取消映射，
于是每个栈顶上面空着 64 KiB，和栈顶同一块，别的线程正好映射在那里）。Node 22，x86-64 Linux 容器，vmia-mt.wasm，改前（79edde8f1）与
改后交替：

| | 改前 | 改后 |
| --- | --- | --- |
| `mm_churn 3 1` | 139（`SIGSEGV`），3 次里 3 次 | 0，与原生相同，5 次；`--debug aot=off` 1 次 |
| `mm_churn 4 1` | 139，3 次里 3 次 | 0，1 次 |
| `mm_churn 3 0` | 135（`SIGBUS`）1 次，0 1 次 | 0，1 次 |
| `mm_churn 4 0` | 0 2 次，135 1 次 | 0，5 次 |
| `mm_churn 3 2` | 139，3 次里 3 次 | 0，5 次；`--debug aot=off` 1 次 |
| `mm_churn 2 1` | — | 0，3 次 |
| 只加读端、没有 `own_lock`，写首尾字节再读回 | — | 5（写的值丢了），2 个线程时每次都是 |

只加读端那一行是加 `own_lock` 之前的中间版本。`3 3` 是后来加的，改前改后是 fork 那一处的。先是 `keep_written`：
改前（dbd28985c）与改后交替，改前 40 次里 5 次以 8 结束（`mmap` "返回 0"，打出 `/proc/self/maps`），6 个线程
10 次里 2 次，2 个线程 10 次里 0 次；改后 50 次都与原生相同。审查的复现（同样 3 个线程、fork 200 次，栈不特意
摆）改前 30 次里 3 次以 42 结束，改后 20 次 0 次。换成现在的做法（fork 等别的线程出来）时又量了一遍：没有
`keep_written` 的 36746b1e6 与现在交替各 20 次，前者 8 次以 8 结束，现在 20 次都与原生相同；`3 1`、`4 0`、`3 2`
也照旧过。这个检查只是有时抓得到（改前一次大约一成到四成），过了不说明没有这个错。

`tests/matrix/spawn_big.c`（`/usr/bin/spawn_big MIB COUNT [spawn|fork] [THREADS]`）是审查时那个大内存的场景：
另有一个闲着的线程，原地写满 MIB MiB，再 `posix_spawn` `/bin/true`（或 `fork`，子进程核对几个字节）COUNT 次，
每次之后父进程改一个字节再改回去，最后逐页核对。`live-wasm-mt-node` 跑 `1800 3` 和 `1800 3 fork`，
`run_aarch64.sh --mt` 跑 `1800 3 fork`：`keep_written` 时 x86-64 的两种都以 125 结束（`no memory for the interpreter's
block`；AArch64 那时没有跑），现在都过（x86-64 的 `2048 3 fork` 也过了）。花的时间（guest 里自己量的，三轮交替，Node 22.23.5，4 个 CPU 的
x86-64 Linux 容器，15 GB 内存；取中位数）：

| `spawn_big` | 原生 | 36746b1e6（共用，没有 `keep_written`） | 3869bc64b（`keep_written`） | 现在 |
| --- | --- | --- | --- | --- |
| `512 10`（spawn） | 9 ms | 545 ms | 1559 ms（2.86 倍） | 564 ms（1.03 倍） |
| `64 50` | 40 ms | 2513 ms | 3190 ms（1.27 倍） | 2498 ms（0.99 倍） |
| `1000 3` | 3 ms | 192 ms | 976 ms（5.1 倍） | 185 ms（0.96 倍） |
| `512 10 fork` | 79 ms | 276 ms | 1273 ms（4.6 倍） | 270 ms（0.98 倍） |

倍数都是对 36746b1e6 的。没有 fork 时进出的计数不花什么：busybox `sh` 3 万次循环，36746b1e6 1.97、1.91、1.94 秒，
现在 1.98、1.94、1.83 秒；`mm_churn 3 1` 两边都在 3.4 到 5.6 秒之间摆，看不出差别。AArch64 的 `run_aarch64.sh --mt` 也跑 `3 3`，改后过了；改前没有量。

读端的代价：`vmia.wasm`（M:1，读端从不争用）跑 busybox `sh` 10 万次
循环加 `md5sum` 32 MiB，交替各 3 次：改前 5.73、6.00、6.72 秒，改后 5.77、6.07、6.82 秒；`--debug aot=off`
改前 31.2、31.8、32.1 秒，改后 31.1、32.1、32.1 秒。vmia-mt.wasm 上 39-aot.md 10.14 的 `mmhot` 没有搬页线程时
改前 0.38–0.48 秒，改后 0.38–0.60 秒（波动之内）。

AArch64 guest 的 `vmia-aarch64-mt.wasm` 同样加了读端（`worker/wasm_aarch64.c`），`tests/wasm/run_aarch64.sh --mt`
（`live-wasm-aarch64-mt-node`）跑同一个 `mm_churn` 的 `3 1`、`4 0`、`3 2`：改前 `3 1`、`4 0` 都是 139（`3 2` 过了），
改后三种都与原生相同（各 2 到 3 次）。

**别的线程换掉的内存。** 上面三处之外，别的线程手里留着的宿主地址还有两种会过时，后来补上了：

- `munmap`、`mprotect`、`madvise(MADV_DONTNEED)` 换掉的块：上面"一段从头到尾拿着读端"。以前 AArch64 的 worker 跑 guest 代码时
  不拿锁，x86-64 的拿锁之前就查了块。`mm_churn 3 4`（主线程交还一页再置标志，另一个线程看见标志就必须读到零）和 `3 5`（一个循环里
  顺着一圈槽交接）在没有这把锁的两个模块上都会错。
- 别的线程第一次写而搬走的块（`guest_paged_own` 只拿读端）：这样的块的宿主地址只用一次。判断在一处，`guest_window_paged_moves`
  （`arch/window.h`）：有 COPY 的页，并且有可写的，或还有等着懒恢复填入的（填的时候也搬块）。解释器不把它放进 TLB
  （`paged_stays`，要在查地址之前问），翻译出的代码见 39-aot.md 10.24。检查是 `mm_churn 2 6`：改前的解释器每次都错，那时翻译出的
  代码在编译之前也是解释器跑的。

代价（x86-64 的 vmia-mt.wasm，Node 22，四核虚拟机，机器上同时有别的负载）：一个线程反复 `madvise(MADV_DONTNEED)` 64 KiB，旁边两个
线程一直算：每次 184 到 194 µs（旁边只做算术）或 419 到 451 µs（旁边读写内存），去掉锁是 93 到 111 µs，没有别人在跑时 57 到 71 µs；
等得最久的一次 17 ms。只算不改映射的程序看不出差别。

一段不等于一片：在线编译的代码一片跑 65536 块，也就是四段。把一段跑完就结束这一片（合并时的第一版）让紧凑的读循环慢了四到六成，
因为每 16384 圈就要过一次调度器。

**没有验证的。** 浏览器里（检查 H 只跑 vmia.wasm 的页面）没有跑 vmia-mt.wasm，fork 的等待也就没有在浏览器里跑过。
fork 等别的线程最多等多久没有量：至多是手上的一段。
本身是 wasm 的 guest 程序不走 `run_slice_on`，不进出计数，fork 和改映射的都不等它们。弱内存序的宿主（ARM64）没有跑过，
次序只是读代码得来的。审查时 `--debug aot=off` 18 次没有出过 fork 这一处的错，为什么只在
开着 JIT/AOT 时出现没有查清（出错的线程都在辅助 worker 的解释器上）；审查在 `--trace=mem,proc` 下见过一次
worker 自己越界（`memory access out of bounds`，125），没有再出现过，没有查是不是同一个原因。本身是 wasm 的 guest 程序那条路（`vmia_native_wasm_chunk`、`native_wasm_ensure_mapped`，
由 JavaScript 嵌入层调用）没有拿读端，没有查过它在多 worker 时会不会与映射的改变赛跑。

### 4.0.2 被顶替的只读块何时能再用（vmia-mt.wasm）

一块变成只读时，池里若有一块字节相同的只读块，窗口改指那一块，原来的块还回去（`dedup_ro_chunk`）。在
vmia-mt.wasm 里，别的 worker 正在跑的时间片手里可能还有原来那块的宿主地址。以前这些块进一张"隔离"表，只在
`vmia_lazy_step` 里、而且没有一个辅助 worker 在走步时才放回池里：几个 worker 一直有活干的程序永远等不到，表只增不减。
一个 32 位 Windows 游戏（Wine，Chromium）里量到 9287 块、580 MiB，正好等于顶替过的次数，每分钟约长 26 MB。

**现在的规则：顶替那一刻正在跑的时间片都结束，块就空闲。** 与退休的映像（[39-aot.md](39-aot.md) 10.18）是同一件事，
所以是同一套代码：`host/wasm/slices.[ch]`。每个 worker 进出时间片时各加一次自己的片号（在片里是奇数）；要等的东西进
`WasmGrace` 的 `leaving`，记下各 worker 当时的片号，宽限期里又来的进 `next`，等下一轮。映像的表项和块池各有一个
`WasmGrace`、各用自己的锁。只有 0 号 worker 在两片之间收（`instance_step`）：它在片外做的事（画面、快照、嵌入方的
调用）没有片号，自己收就不会收走自己手里的。等着的块每满 64 块（4 MiB）叫醒它一次，它闲着时也收；
它正跑着 guest 时，那一片提早结束（`wasm_home_wanted`）。`vmia.wasm`
只有一个 worker，块当场空闲。空闲的和等着的块都用按块号的链（`chunk_next`），进链不要内存，不会因为没内存而丢块。

**后开始的时间片为什么不会有旧地址。** 留着宿主地址的都和 `wasm_space_moves` 一起比（4.0 节），顶替会改它。改两次：
找到相同的块时一次，窗口已经改指之后（`give_chunk`）再一次。只改前一次不够：一个线程可能在两者之间读到新的代数，
又从还没改的窗口里取到旧地址，带着它进下一片。

**别的进程也持有的块不顶替**（只在 vmia-mt.wasm）。fork 之后两个进程持有同一块；这时顶替，块不空闲，也就没有谁等：
另一个进程成了唯一的持有者，就地写它，而这边正在跑的片可能还从旧地址读。只有一个窗口放手也省不下内存。

谁会拿着一块的宿主地址（读代码得到的清单）：

| 谁 | 活多久 | 靠什么 |
| --- | --- | --- |
| 解释器的 `IrInterp.tlb` | 跨片 | 每条链之前比代数，不同就清 |
| `IrWasmContext.run`（按页的段，代码里直接查） | 跨片 | 每次进模块前比代数（`page_gen`）；一次调用期间映射不变（调用的人拿着地址空间的读端），而别的线程第一次写会搬走的块不进这里 |
| `IrWasmContext.far`（按 64 KiB 的段） | 跨片 | 同上；可以含会搬走的块（标着 `IR_WASM_RUN_MOVES`），只有模块的 `mem_slow` 查它，每次先比 `GuestPaged.moves` |
| `IrWasmContext.span`（栈的范围，代码里直接查）、`extent`（最近问到的几段，`ir_wasm_run`、`ir_wasm_extent`、`ir_wasm_span` 查） | 跨片 | 同 `run`；`extent` 每次查之前还比 `GuestPaged.moves`，变了四样全清 |
| 翻译出的代码的局部变量（块里记着的段、循环的段） | 一次调用 | 从上面几样抄来，不含会搬走的块，在片里，映射不变 |
| 系统调用拿着的指针（`guest_memory_data`、`guest_memory_span`） | 一次调用 | 在片里；停下的调用返回，重做时重新取。AF_UNIX 和本机 TCP 每次重试都重新取向量，管道和套接字的缓冲区是拷贝 |
| futex 等的字 | 一次调用 | 在片里；停下的等待按地址和队列认，不留指针 |
| 排队的 GPU 命令、声音 | 异步 | 是拷贝；GPU 缓冲是内存对象的字节，不是池里的块 |
| 惰性恢复填页（`snapshot_lazy.c`） | 一次调用 | 在片里，或在 0 号 worker 上；读端下也会顶替，别的线程手里的地址靠上面的规则 |
| 快照、画面、`vmia_*` 导出 | 一次调用 | 在 0 号 worker 上，收块的也是它 |
| 本身是 wasm 的 guest 的线程（`vmia_native_wasm_syscall_on`） | 一次调用 | 不在任何 worker 的片里，另记有几个调用在跑：块要等到看见一次没有 |

**第一次写时留下的块也等。** fork 之后共用的块，父进程的一个线程第一次写它就搬到自己的一份（`own()`）。父进程的别的线程可能刚查过
地址，正在读旧块。以前旧块当场放手，子进程成了唯一的持有者，就地写它，于是父进程的线程读到子进程写的字节，这在 Linux 上不可能。
要紧的是读得久的（系统调用的一次长拷贝、`memcpy` 的内建函数），或者查过地址之后恰好被宿主换下的线程。现在 `own()` 经
`GuestPagedHost.leave` 放手：窗口对旧块的那一份持有留到当时在跑的片都结束（`memory.c` 的 `left`，又一个 `WasmGrace`），这期间
没有谁独占它，子进程要写就也拷一份。同一块可以被几个窗口留下，只在链里一次，链里之后才来的那几份再等一轮。`vmia.wasm` 只有一个
worker，照旧当场放手。检查：块池的 `check_left`；整个模块的 `mm_churn 4 7`（一个线程写、子进程紧跟着写同一块、别的线程不停地拷），
三个一起跑，让线程比处理器多：当场放手的 5 轮里每轮都有读错的，现在 3 轮都对（两个模块都是）。

**没有覆盖的。**

- 一个 worker 的时间片一直不结束（系统调用在片里睡着），这期间的块就一直等；映像的表项一向如此。本身是 wasm 的
  guest 有线程一直睡在系统调用里时也一样。等着的有多少，`memoryStats()` 的 `waitingChunksBytes` 看得到。
- 本身是 wasm 的 guest 的 JavaScript 拿 `vmia_native_wasm_chunk` 的地址拷贝时不在调用里。只给整块可写的块，要在拿到
  地址和拷贝之间被别的线程改成只读又被顶替才会错；`munmap` 在同一处一直是当场就还。
- `munmap` 一类改映射的归还当场空闲：它拿着写端，没有线程在跑一段 guest 代码（4.0.1 节），也没有系统调用在读。

**检查。** `tests/wasm/chunk_pool.{c,sh}`（检查 V 和 `live-wasm-mt-node`）：把块池和 `slices.c` 编成带原子指令的 wasm32，
在一个线程上按次序走：片号、`next`、本身是 wasm 的 guest 的调用各自挡住什么；`mprotect` 和惰性恢复的最后一页各顶替一块，
那时开着的片结束之前这块不会再被取走、字节不变，结束之后就取得到；别的进程也持有的块不顶替，它写了，这边读到的不变；窗口改指之后代数又变了；满 64 块叫醒 0 号 worker；
反复顶替池不长；第一次写留下的块，那时开着的片结束之前，子进程写它就拷，结束之后才就地写。它检查先后，不检查几个 worker 之间的内存次序。

`tests/wasm/replaced_chunks.{c,mjs}` 检查整个模块里块确实再用：两份相同的内存，一份反复改成可写、写回原来的字节、再改成只读，每轮 32 块
被顶替，共 200 轮；同时一个线程边算边读它，一个线程用系统调用读它，一个线程拿块、写别的字节、还块。读到的必须一直是原来
的字节，池的总块数不超过顶替次数的四分之一。检查 V 跑 `vmia.wasm`，`live-wasm-mt-node` 跑 `vmia-mt.wasm`，
`run_aarch64.sh --mt` 跑 `vmia-aarch64-mt.wasm`。它挡不住"太早再用"：`mprotect` 拿着写端，x86-64 读 guest 内存的都拿着
读端，顶替的那一刻没有读在进行。读端下的顶替只有惰性恢复有，整个模块里没有办法让它正好碰上一次读，所以只在块池的检查里做。

### 4.1 每个进程一块 wasm 内存，默认恒等映射（设计，第 4.0 节是做成的样子）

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
| 表管理 `core/mm/guest_window.c` | 与宿主无关，宿主经 `GuestWindowHost` 给原语 | 两级表；wasm 宿主实现原语；**块变成可访问时才分配位置**（今天是映射时就分配：`guest_window_give_slots`），否则 V8 的 4 GiB 笼子这类不可访问的预留会撑满 wasm 内存。分页窗口已做到（第 4.0 节"4 GiB 以上"：不可访问的预留不进表，变成可访问时才进） | 小到中 |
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
| Chromium、Electron、CEF | **不能**，严格档能 | 指针压缩的 4 GiB 笼子加约 1 TB 的沙箱预留，都是不可访问的预留；恒等映射放不下，分页窗口里不可访问的预留不占东西（第 4.0 节"4 GiB 以上"），放得下，真的 V8 没跑过。V8 执行 wasm 时还用 guard 区加 SIGSEGV 做越界检查，要严格档的读检查 |
| Java、Go | 看情况 | 大的堆预留；用 SIGSEGV 做空指针检查 |

V8 用 `mprotect` 在可写和可执行之间切换代码页，这给了作废翻译的明确时机。原生 vmia 已经在跑 Bun（JavaScriptCore，`perf-jsc.md`）和 Electron（26-shared-images 开头）。

### 4.5.1 页：只增不减的内存里怎么申请和复用（已做）

wasm 内存只有 `memory.grow`，没有退还：一页被碰过，浏览器就一直算它，直到页面关掉。iOS（Safari、微信里的
WKWebView）按页面碰过的内存结束页面（"此网页已刷新，因为出现问题"）。所以在 wasm 上，**成本是同一时刻碰过的页**，
不是映射了多少、也不是线性内存有多长（V8 里长出来没碰的页不算 RSS；JSC 应当一样，没在 iOS 上验证）。

这一节写的是第 4.0 节之前的线性窗口：一块内存里每个进程一个 128 MiB 的窗口
（`host/wasm/memory.h`）。在这个模型里，申请和复用是这样的：

- **申请：不碰就不花钱。**新的页由 `wasm_linear_fresh`（`host/wasm/linear_memory.h`）给：先用创建内存时多要的
  （`vmia.mjs`，128 MiB），再 `memory.grow`。WebKit 会把共享内存每次长出来的部分写一遍零，于是全部占用；创建时就有的
  不会。两者都保证是零，不再 `calloc`（它会把整块写一遍零）。实例的共享状态（`KernelInstanceShared`）就是这样拿的："全零即为空"本来就是它的约定（`instance.h`）。
- **复用：一个逻辑页池。**结束的进程的窗口不还给 malloc，而是进窗口池，下一个进程直接拿，连同每页"是不是零"的位图
  （`WasmSpace.zero`）。映射零页时只清零不是零的页；fork 只复制不是零的页（`MmHost.untouched`，判据就是内容全零：
  孩子的映射在那里本来就是零）。浏览器算的，跟着 guest 真正写过的页走。
- **池子按宿主定大小**（`host/<os>/host_instance_limits.h`）：原生宿主的共享内存是碰到才提交，pipe、socket 数据
  的池子按 Linux 的量给；wasm 上它们是线性内存的一部分，给一个人用的 shell 的量（pipe 16 MiB 等）。满了就是 Linux
  自己的资源用尽时的行为（`ENOBUFS`、pipe 写等待）。

实测（Node 22，x86-64 Linux，进程 RSS；Node 自己空载 36 MiB）：`busybox true` 416 → 111 MiB，六次 `ls / | wc -l`
482 → 159 MiB，`md5sum /bin/busybox` 418 → 105 MiB。降下来的主要是实例共享状态不再被 `calloc` 整块写零（314 MiB，
其中 pipe 池 128 MiB、loopback/unix 数据 80 MiB、wasm 用不到的共享翻译索引 32 MiB）。

- **长住的堆也要有上限**：堆里留得最多的是解释器的块缓存（每块几 KiB：IR 和它的准备形式）。块只留它填满的数组
  （`ir_block_fit`），缓存有字节预算（按代淘汰），并且整个模块的进程共用一个（初始 16 MiB，见 37-ir.md 的“块缓存”）：原来每个进程各提升一遍同样的
  busybox，8 个并发子 shell 时块就占了 83 MiB，现在非零页 121 → 47 MiB。`sh -l -c 'ls / | wc -l'` 堆峰值时存活的
  45.1 → 29.0 MiB；apk 跑完线性内存的非零页 101 → 44 MiB。另外两处不再整块写：exec 读镜像里的程序时直接看镜像里的字节
  （imagefs 的 `KernelFileOps.view`，原来每次 exec 复制一份 busybox），内置的 tmpfs（`/tmp`、`/dev/shm`）初始化时就挂在
  实例的共享存储上（`kernel_builtin_init` 的 `instance`），不再先 `calloc` 一个私有存储再丢掉。

**解释器缓存的工作集**。x86-64 Wasm worker 主线程的缓存仍从 16 MiB 起步。第一次淘汰后，用 8192 个 32 位标记记录最近重新翻译的进程和 PC。每 2048 次新翻译中有至少 128 次重复时，预算加倍，最多 96 MiB。这里只改变按代淘汰的上限，按需分配，标记碰撞不影响执行。辅助线程保留各自的 4 MiB 预算。线性内存达到 57344 页（3.5 GiB）后，下一次主缓存未命中时把预算降回 16 MiB，后续淘汰才逐步回收。预算按块计费，单次提升可短暂越过上限。这个阈值只反映 32 位地址空间的占用，无法判断宿主空闲物理内存。工作集缩小后，预算可能一直保留到模块释放。

**没做到的是真正的退还**：碰过的页留在窗口里，只能给下一个进程用；同时活着的进程多，窗口就多（每个 128 MiB 地址，
碰过多少算多少）。真正的退还要第 4.1 节的形状：每个进程一块自己的 `WebAssembly.Memory`，进程结束整块丢掉，浏览器
回收；加上第 4.4 节的软件页保护，guest 页经表映射到池里任意一页，munmap 和 `MADV_DONTNEED` 才能把页还回池子，
fork 才能写时复制。那一步要改翻译出的代码的访存（multi-memory 或查表），是这里之后的方向。

### 4.5.2 内存有多长：模块自己数（vmia-mt.wasm，已做）

几个线程共用一块内存时，别的线程扩大了它，这个线程的 JavaScript 手里的 `memory.buffer` 可能还是旧的、短的那个。
`memory.grow(0)` 能问到现在的长度，但 V8 为此拿一把全进程的锁，并打断每个线程（54-native-wasm-guest.md 有量到的数）。
不知道要读到哪里的调用原来每次都问：时钟、交给 WebGL 的每个指针、声音、网络。

现在模块自己数。拿新页只有一处（`host/wasm/linear_memory.c` 的 `wasm_linear_fresh`，块池和 malloc 都从这里拿）：创建内存时
多要的页谁都看得到，不用数；用完了才 `memory.grow`，并在交出新页之前把总页数记进一个原子字。`vmia_memory_pages_word`
说这个字在哪。JavaScript 一侧是 `ModuleMemory`（`embed/js/shared_memory.mjs`），第一个 worker 和帮手 worker 都用它：字上的页数超过手里的 buffer 时才问引擎。
新页的地址只能在页数记下之后才传得出去，所以拿到地址的人一定看得到页数。

量到的（4 核 Xeon 2.10 GHz，Chromium，冒险岛在地图里，开始 25 秒以后）：`memory.grow` 从每秒 2741 次降到 8 次，花在它上面的
CPU 从每秒 23 毫秒降到不到 1 毫秒。首次打开到恢复正常的时间没有变（各三次，22.3 秒对 22.0 秒，在误差之内）。

检查 V 的 `module_memory.mjs`：别人扩大之后读得到新的部分，没有扩大时一次也不问。没有在 Firefox 和 Safari 里量过。

### 4.6 编译成 wasm 的 guest 库（不在本期）

把 Wine、Mesa、Xwayland 直接编译成 wasm，只翻译 Windows 程序自己的代码。这是性能上最大的杠杆，前提有两个：

1. **地址相同**：翻译出的代码和 wasm 代码互传指针，所以只能用恒等映射。升了档的进程不能和这种库混在一起：这类进程遇到需要升档的映射时，只能返回 `ENOMEM`。
2. **指针宽度相同**：x86-64 的指针是 64 位、结构体按 LP64（Windows 程序是 LLP64）；wasm32 的 C 代码指针是 32 位。否则每次跨边界都要逐个结构体转换。这实际上要求 Memory64，而 Safari 正式版还没有。

这相当于多一种 guest ABI："编译成 wasm 的 Linux 程序"，和 x86-64 并列，由同一个 `core/` 承载。它和"运行不改动的程序"的原则不冲突，但要单独设计，本期不做。

## 5. 执行：解释器加 x86-64 → wasm 翻译器

### 5.1 为什么必须自己写一个运行时翻译器

| 替代方案 | 不行的原因 |
| --- | --- |
| 只用解释器 | 能跑，但估计慢 15–50 倍（第 10 节）。它是冷代码层和兜底，替代不了翻译器 |
| 提前静态编译 | 处理不了运行时才出现的代码：`dlopen`、guest 的 JIT、刚下载的程序 |
| 整机模拟 | 放弃 `core/`，还要多模拟一层 MMU |
| 用普通编译器（clang）编译 | guest 没有源码，只有机器码；抢占检查和精确状态要插在翻译器决定的位置；控制流是任意的；guest 会改自己的代码 |

所以执行层是两层：

```
guest 机器码 ─ 前端（x86-64；以后 AArch64）─ 解码、展开标志位和 x87
       │
       ▼
   IR：块内直线代码，终结指令写 guest 地址；不带任何指令集的特点
       │
       ├─ 解释器（C，编译进 vmia.wasm；冷代码、对照、iOS 原生不用 JIT 时的全部）
       ├─ 第 1 层：IR → wasm 字节 → 按批编译成模块 → 装进共用的函数表（运行时）
       └─ 离线层：IR → C → clang → wasm（或 x86），按内容做键放进翻译缓存（以后）
```

翻译器只负责语义正确、插入检查点和状态还原的信息；寄存器分配和指令选择交给浏览器的 wasm JIT。它在 `arch/ir/wasm.{h,c}`（IR 的 wasm 后端，不认识 x86 也不认识宿主），遵守同一份窗口契约。离线做的（AOT）和运行时做的是同一个后端、同一个存储和键，只是"什么时候"不同：[39-aot.md](39-aot.md)。浏览器里第二个来源已经有了：页面用编进 `vmia.wasm` 的同一个翻译器，在另一个 Worker 里翻译解释器跑过的块，存进 IndexedDB，跑着的实例当场接上（39 第 10 节）。

### 5.2 翻译出的代码长什么样

- **guest 状态**：寄存器在线性内存里，一个区域内缓存在 wasm 局部变量中，离开区域时写回。
- **抢占**：每个块入口和每条回边，计数器减一，到零或者看到"请停下"的标志就退回调度器。今天原生的 kick 加安全点（`HostThread.interrupt`）在这里换成计数器和标志。
- **控制流**：直接跳转在区域内用 wasm 的结构化控制流；间接跳转和 `ret` 按 guest PC 查表，加缓存单元格预测（今天的引擎已有类似做法，`perf-jsc.md`）。
- **访存**：按档位二选一（第 4.2 节），加写检查或读写检查。
- **标志位**：惰性计算，加区域内的活跃性分析，只算会被读到的。这一项决定了 x86 翻译的性能。实际的 IR 选了显式的标志位加块内死 PUT 消除，区域内的活跃性留给第 1 层在 IR 上做（37 第 4 节）。
- **精确状态**：每个可能出错的点（访存检查、除法），翻译器都知道 guest 的 PC 和各寄存器在哪里，出错时写回再交给 core 投递信号或"停下、之后重做"。
- **代码缓存和分发**：模块编译一次，按进程实例化；翻译结果持久化（30 的机制，浏览器里存进 IndexedDB 或 OPFS）。

### 5.3 x86 的额外工作

| 项 | 原因 | 处理 |
| --- | --- | --- |
| x87 | 老的 Windows 程序，尤其 32 位的，大量用 x87 | 80 位软浮点 |
| 标志位 | 几乎每条指令都写，还有 PF、AF | 惰性加活跃性分析 |
| 8/16 位寄存器的部分写 | 要和原值合并 | 翻译器直接处理 |
| `rep` 串指令 | 一条指令可以跑很久 | 按架构语义分段执行，RCX 记进度，中途可以被抢占 |
| 32 位代码（WoW64） | 很多 Windows 程序是 32 位，新版 Wine 在 64 位进程里直接执行（CS 0x23） | 已做：[37-ir.md](37-ir.md) 第 6.1 节 |
| AVX/AVX2 | 一些新的 Windows 程序和游戏要求；原生 worker 的默认基线（`x86-64-v3-crypto`）的快照要能在这里恢复 | 已做（37 第 5.2 节）：256 位拆成两个 128 位，FMA 软件单次舍入 |

### 5.4 CPU 基线

**默认 `x86-64-v2` 求快，执行到 `x86-64-v3-crypto` 求可移植。**

- **执行**：前端、IR 和解释器（以及 wasm 后端、AOT）执行 `x86-64-v3-crypto` 的全部指令（v3 加 AES-NI、PCLMULQDQ，即原生 worker 的默认基线，`abi/cpu_model.c`），加 x87；做法和差分测试见 37 第 5.2 节。比它多的（AVX-512、SHA、VAES、ADX 等）是 SIGILL。
- **默认**：wasm worker 给新启动的 guest 的仍是 `x86-64-v2`：CPUID 只报 SSE4.2，程序选 SSE 的实现。原因是速度：解释器和 wasm 后端没有 256 位的运算，AVX2 的一条指令是两次 128 位通道操作，按字节查表的 AES 轮、软件 FMA 都比 SSE 路径上对应的代码慢（实测见 37 第 5.2 节的表）。原生 worker 的默认仍是宿主完整具备的最好具名基线（05 号文档的"guest 的 CPU 模型"），两者不同是有意的。
- **`--cpu`**：wasm worker 接受 `x86-64-v3-crypto` 及以下的每个具名基线（`x86-64-v1`、`v2`、`v2-crypto`、`v3`、`v3-crypto`）；`host` 和 `x86-64-v4` 拒绝并说明。
- **快照**：恢复时 guest 带着它的模型来，wasm worker 把"宿主"当作 `x86-64-v3-crypto`（`worker.executes`）检查，所以原生默认基线的快照不用 `--cpu` 就能在这里恢复，这里的快照（`v2` 或显式选的到 `v3-crypto`）也能在原生恢复。线程的向量寄存器在 832 字节的 XSAVE 区（`X86_CPU_XSAVE_BYTES`：传统区、头、AVX 的高半），模型有 AVX 时 `xsave_features` 是 7。CPUID 0xd 在每个宿主上相同：子叶 0 的 EBX、ECX 是模型的区大小和 2696 中较大的（只有带 AMX 的原生宿主会报更大的值，那是硬件 XSAVE 的需要），子叶 1 是模型的字（只有 `XSAVEOPT`）；wasm 的 CPUID 叶 0 报到 0xd 为止。
- **测试**：`tests/migrate/across.py` 的宿主有 `linux`、`windows`、`wasm`（默认基线）和 `wasm-v3`（`--cpu x86-64-v3-crypto`），每个都用自己的默认基线，不加 `--cpu`；检查 V（`tests/wasm/run.sh`）在 x86-64 Linux 上建原生 Linux worker，用计数器（`tests/matrix/counter.c`）和把状态放在 YMM 寄存器里睡眠的 `tests/migrate/vector_counter.c`（AVX2、FMA、AES-NI；`x86-64-v2` 下是 XMM）在三种宿主之间双向迁移，逐 tick 检查寄存器的每个通道；`tests/matrix/wasm_cross_migrate.mjs wasm-self` 也跑 `--cpu x86-64-v3-crypto` 的一遍；浏览器页面的检查 H 载入原生默认基线的快照（原来只记一笔"拒绝"）。

### 5.5 正确性的对照

- 这台机器就是 x86-64，原生执行就是对照答案（AGENTS.md："The native Linux run is the oracle"）。
- `tests/arch` 已有随机指令的差分测试（`test_window` 每种模式跑 12 万条随机指令，22 第 14 节），改成比较"原生执行"和"解释器、wasm 翻译执行"。
- 解释器和翻译器互相对照：同一段代码两种方式执行，结果逐条比较。

### 5.6 IR 和块 ABI

- **IR 不带任何指令集的特点**：x86 的标志位、x87、部分寄存器写入在前端里展开成普通操作，后端看不到 x86。这样以后加 AArch64 前端只是多一个前端，以后给 x86 宿主加 ARM 后端只是多一个后端。IR 也不依赖 wasm 特有的东西（结构化控制流在 wasm 后端里做）。
- **每个 IR 操作都能写成一段不依赖宿主的 C**：解释器调用它，离线层生成的 C 包含它。语义只写一次；手写的只有 wasm 生成器，它靠差分测试和解释器对照。
- **块 ABI 三层共用**：`(ctx) → ` 尾调用下一个块；guest 寄存器在局部变量里，**只在出口写回**（系统调用、离开函数、抢占检查、分发未命中、访存出错），出口处的线程上下文是精确的。以后按函数翻译时返回值表示"按预测返回"或"已写回，从 PC 继续"。
- **跳转**：wasm 代码生成后不能修改，所以后继还没翻译时只能经函数表间接跳（`return_call_indirect`），以后也一直如此，除非重新翻译。同一批模块里的块才直接 `return_call`。去掉间接跳转的办法是把热区域重新翻译成一个函数，这一步比离线层更早做。不用大函数加深 `br_table` 的形状：浏览器处理不好很深的 `br_table` 和跨整个函数的局部变量。
- **模块按批编译**：攒一批翻译再编成一个模块，控制模块数量和实例化开销。
- **在线模块不导入共用表、有上限**：在线 JIT 的模块自带表、经一个导入的函数跳到别的模块，没有跳转表再指向的模块被放掉，表段复用；总量超过 `--debug jit-budget`（默认 64 MiB）时逐出最早的（39-aot.md 10.14 节）。
- **访存出错**：默认档不依赖 wasm trap 恢复状态（trap 会丢掉整个调用栈）。地址本来就要从 i64 收窄到 i32，顺便和内存上限比较一次，越界走慢路径：写回寄存器，带着这条指令的 PC 退出，由 core 投递 SIGSEGV。超过 32 位的地址也走这条路，状态是精确的。代价是每次访存一次比较，要实测。默认档不检查读权限，读未映射的页会读到数据而不是 SIGSEGV，差分测试里列为已知差异。
- **离线层的键**：键是映像内容的哈希，翻译结果写死地址的前提是加载地址固定；地址不固定时翻译结果必须以映射基址为参数。v0 先定下前者：布局固定，PIE 的加载地址固定，布局名进快照。键里还要包含编译器版本、选项和 C 生成器的版本。
- **guest 自带 JIT 的负载**（Node 等）会很慢，这是路线固有的；建议这类程序加 `--jitless`。

## 6. 执行上下文：M:1

**调度策略在 `core/`，宿主只报能力。** 宿主给的是原语和两项能力：`can_block`（这个线程能不能阻塞等待：原生宿主能，浏览器里有跨源隔离的 Worker 用 `Atomics.wait` 能，普通页面和微信 iOS 不能）和 `shared_memory`（有没有能在线程间共享的内存）。`core/` 按这两项选：能阻塞就 1:1（或 M:N），不能就 M:1。分叉只在一处：系统调用"停下"之后怎么等（分发器 `run_call`，第 7.3 节），就地阻塞（`kernel_park_wait`），或者带着 `KERNEL_PARK` 回到 `core/` 的调度器换别的 guest 线程跑（`36-scheduler.md`）。所以浏览器只有一个 worker（`worker/wasm_x86_64.c`），页面隔离不隔离只是能力不同，不写两份。

### 6.1 一个 wasm 线程跑一个实例的全部 guest 线程

不要求 COOP，就没有共享内存、没有能阻塞的原语，所以：

- **guest 代码**按时间片跑，跑完一段就从 wasm 返回，让浏览器处理事件（I/O 完成、输入）。
- **要等待的系统调用**登记等待条件后停下，这个线程转去跑别的 guest 线程（第 7 节）。
- **I/O**都是发出请求、等完成消息、再重做系统调用。

### 6.2 它是抢占式的，不是协作式的

让出点是翻译器（或解释器）插进去的，guest 程序不配合、也绕不过：任何循环都有回边，不含回边的一段代码长度有限。guest 看到的是一台抢占式的单核机器；SIGALRM、定时器和调度的公平性照常成立。

真正不可抢占的地方和处理：

| 位置 | 处理 |
| --- | --- |
| 内核里（一个系统调用在执行） | 短的没关系，Linux 内核大多数配置下本来也不在内核代码里抢占。长的（一次拷几百 MB）拆成段，段之间返回部分结果或"停下、之后重做" |
| 长的 guest 指令（`rep movsb`） | 按架构语义分段，第 5.3 节 |
| 浏览器的事件循环 | 用同一个计数器，每隔几毫秒返回一次 |

### 6.3 以后的 M:N 和 TSO

宿主报 `shared_memory` 和 `can_block` 时（跨源隔离的页面），同一个 worker 由 `core/` 开多个 Worker，各跑一个 M:1 调度器。x86 的 TSO 内存模型在 wasm 里没有便宜的保证：wasm 共享内存上的普通访存在数据竞争时几乎没有顺序保证，硬件（ARM 宿主）和浏览器的 wasm 编译器都会重排。正确的做法是把访存变成原子操作，代价很大（Apple 芯片有硬件 TSO 开关，wasm 里没有）。

规则：**同一个 guest 进程的线程总在同一个 Worker 上**，只在进程之间并行。一个进程内不会真正并行，TSO 自动成立；只有跨进程的共享内存（shm、`MAP_SHARED`）才用原子操作。需要单进程多核的计算型程序以后可以按进程升档，换成原子访存的翻译（和第 4.2 节同一套机制）。

### 6.4 几个 worker 一起跑页面里的客体（`vmia-mt.wasm`，已做）

JavaScript 一侧的东西（GL 和 WebGPU 的上下文、中继的流、窗口、把字节变成 WebAssembly 模块）都在 0 号 worker 里，
别的 worker 够不着。原来凡是用到它们的 guest 线程一直钉在 0 号 worker 上，程序于是仍像只有一个 CPU。

- **按调用去，不按线程钉。** `call_needs_home` 看的是这次调用的描述符是什么：GPU 要回答的 ioctl、经中继的套接字、
  `execve`。是的话 `go_home` 把线程钉到 0 号 worker 上 10 毫秒（`kernel_sched_pin_until`），过后哪个 worker 有空哪个跑。
- **不需要回答的不用去。** GPU 的提交排队（[41-gpu.md](41-gpu.md) 第 3.1 节），套接字的关闭也排队（`host/wasm/home.h`）。
- **没事做的 worker 睡在 futex 里**（`embed/js/turns.mjs` 的 `WakeWord.block`），不经事件循环，最多 4 毫秒回去看一次
  消息；有消息时 0 号 worker 用 `nudge` 叫醒它们。以前用 `Atomics.waitAsync`，每次唤醒要多转一圈事件循环。
- **0 号 worker 不能睡死**，它的事件循环还要收消息，所以等在 `turns.mjs` 的 `changed` 里：`Atomics.waitAsync`，WebKit 上改为每 5 毫秒
  看一次。WebKit（Playwright 带的 26.6）的 `waitAsync` 不论被叫醒还是超时，都要等别的事把这个 worker 的事件循环转起来才兑现；
  没有别的事时一直睡着，恢复出来的 shell 第一次 `fork` 后就不再动。区块缓存的等待（`blocks.mjs`）走同一个函数。检查 H 的 WebKit 一遍会发现它；
  Safari 本身没有跑过。
- **ioctl 与同进程的其他调用并行**：文件自己说能不能（`KernelFileOps.concurrent_ioctl`，GPU 和声卡），能的话只拿
  `files` 的读端，画图的线程不再挡住别的线程开关文件。

内存模型：x86 的 TSO 在 wasm 的共享内存上没有保证（第 6.3 节），x86 宿主上由硬件给出，ARM 宿主上没有验证。

## 7. 内核的阻塞：停下、之后重做

### 7.1 为什么是地基

一个 guest 线程在 `core/` 的 C 代码里睡着时，它的 C 栈压在 wasm 栈上；wasm 不能切栈（第 2 节），这个线程就不能去跑别的 guest 线程。没有跨源隔离时连睡都不能睡。所以 `core/` 里任何要等的地方都不能睡，而要退回调度器，条件满足后再继续。Linux 自己处理信号打断就是这样做的（`-ERESTARTSYS`、restart_block）；`core/syscall.c` 已经有整条系统调用重新执行的机制（`KERNEL_RESTART_EXCLUSIVE`）。

### 7.2 阻塞点分四类

长时间的睡眠几乎都经过两个入口：`KernelThreadBlocker`（`core/event/waiter.h`）和 `HostThread.wait_signal`（`core/host.h`）。

| 类别 | 调用点 | 改法 |
| --- | --- | --- |
| **1. 试一次，不行就睡，醒了再试** | 管道和 FIFO（`core/event/pipe.c:548`、`:592`、`:631`）、`shared_pipe.c:801`、socket（`core/net/socket.c:1455`、`:1682`、`:2745`）、Unix socket（`unix_socket.c:191`）、epoll/poll/select（`core/event/epoll.c:1574`、`:2107`、`:2121`、`:2316`、`:2330`）、文件锁（`core/fd/file_lock.c:238`、`:348`）、`core/instance/lease.c:278`、`wait4`（经进程表的 `host->wait`，`core/instance/process_table.c:1903`）、`pause` | 结构本来就是"登记、试一次、睡、注销"，睡前没有副作用。把等待记录从 C 栈（`KernelThreadBlocker blocker;`）搬进 task；睡改成"保持登记、返回停下"，醒来后整条系统调用重做 |
| **2. 唤醒本身就是结果** | futex（`core/event/futex.c:117`） | **不能重做**：futex 被唤醒时值可能没变，重做会看到值仍相等而再睡，唤醒就丢了；`FUTEX_CMP_REQUEUE` 还会把等待者挪到别的 futex 上。等待记录带上结果，唤醒时填结果，恢复后直接以它结束 |
| **3. 睡前有副作用或相对时间** | `nanosleep`（`core/task/clock.c:79`）、相对超时的 futex 和 `sigtimedwait`（`core/task/sys_signal.c:1014`）、`sigsuspend`（`sys_signal.c:961`）、`ppoll`、`epoll_pwait` | 截止时间第一次进入时算好存进 task（相当于 restart_block）；换过的信号掩码不再保存第二次（已有 `task->has_saved_mask`） |
| **4. 内核等别的线程** | `kernel_signal_stop_others`（`sys_signal.c:850`，execve 结束其他线程、快照冻结）、`kernel_signal_park`（`sys_signal.c:891`、`:896`，被停住的线程）、vfork 父进程的等待 | 变成调度器里的状态。被停住的线程就是"不可运行"。**`execve` 要拆阶段**：它执行到一半要等别人停下，而别人要由同一个线程去跑。设计见 `35-exec-phases.md` |

**现状（M1）。** 第 1 至 3 类在 core 里的部分都已改成停下（窗口和每一种的做法见第 7.3.1 节）。还原地睡的有：
- 宿主的 TCP、UDP 套接字（`core/net/socket.c`）里少数几处，都在等待窗口的主路径之外（第 7.3.1 节"宿主 TCP、UDP"）：已经收到一部分还要等的流式接收（`MSG_WAITALL`、`SO_RCVLOWAT`、`MSG_PEEK` 的定时重看）、经代理连接时的握手和 broker 的拨号、UDP 关联的建立、DNS 改走 TCP 时的一问一答。
- 在宿主里阻塞的文件：宿主目录上的锁、宿主自己的 FIFO、终端。在 wasm 上改成异步 I/O。
- 执行后端要求经 `copy_out` 写 guest 内存的宿主（Windows ARM64、macOS 的 fixed native）上，AF_UNIX 的 `read` 经暂存缓冲：已经收到一部分、还在等 `SO_RCVLOWAT` 的仍原地睡（第 7.3.1 节 AF_UNIX）。
- 第 4 类：
  - execve 等其他线程结束已改成停下（`35-exec-phases.md` 第 7 节第 2 步）。
  - 被停住的线程已改成"问一次"：`kernel_signal_hold` 返回要等的字（`KernelHoldWait`，`core/event/park.h`）。原生宿主就地睡（`kernel_signal_park` 是它的循环）；M:1 下调度器记下这个字，转去跑别的线程（`36-scheduler.md`）。
  - ptrace 的信号投递停止也是"问一次"：投递拆成停前、停后两段，停的时候返回宿主，`kernel_signal_hold` 先问 `kernel_ptrace_hold`，放行后接着投递（`35-exec-phases.md` 第 4 节）。调度器经 `kernel_signal_hold` 一并处理。
  - 冻结的发起方：原生宿主上是控制线程，保持原样；M:1 下由调度器做（`kernel_sched_freeze`，`35-exec-phases.md` 第 5 节，`36-scheduler.md` 第 5 节）。
  - vfork 子进程的 execve：宿主可以回答"已开始、未完成"（`HostProc.start_exec` 返回 `-EINPROGRESS`），execve 就停下，宿主做完时调 `kernel_exec_started`。core 侧已做好，原生宿主不用。

另外：

- **定时器线程**（`core/task/timer.c`，1:1 下经 `HostThread.start` 开一个宿主线程）：M:1 下没有额外线程，由调度器的时间队列驱动（`KernelTimers.due`，`36-scheduler.md` 第 3 节）。实例的中继线程（`core/event/wake.c`）同样变成调度器的字监视。已做。
- **锁**（`KernelMutex`）：单线程下没有竞争，前提是没有线程拿着锁停下。"停下、之后重做"天然满足：停下时调用栈已经全部退回去了。

### 7.3 公共部分

只做一次：task 里的等待记录（重做型、带结果型）；系统调用分发器认识"停下"这个返回值；调度器（运行队列、时间队列、空闲时等宿主 I/O）。

三样都已做。前两样见第 7.3.1 节。调度器在 `core/sched/sched.{h,c}`，设计在 `36-scheduler.md`：core 按宿主能力（`can_block`、`shared_memory`）选 1:1 或 M:1；M:1 下分发器遇到停下就带着 `KERNEL_PARK` 返回（`KernelTask.sched`），调度器记下线程等什么，扫等待表、按时间队列叫醒，没有可跑的线程时调宿主唯一的原语 `idle`（等宿主 I/O 或下一个截止时间）；快照的冻结也由它发起。`tests/core/test_sched.c` 在一个宿主线程上跑多个线程，系统调用经真的分发器，宿主的就地等待一被调用就失败。原生宿主保持 1:1；wasm worker（`worker/wasm_x86_64.c`）是第一个用 M:1 的（第 13.1 节）。

### 7.3.1 已做：统一的等待模型，和第一批调用点

**模型。** 任何等待都由同样四样东西描述，存在线程的停下记录里（`KernelTask.park`，`core/event/park.{h,c}`），代码只写一份：

| 东西 | 字段 | 例子 |
| --- | --- | --- |
| 等哪些队列，以及什么让队列活着 | `waits`：每个一个 waiter，加一个保持的对象（打开的文件） | pipe 一个；poll 每个描述符一到两个 |
| 宿主资源，或共享内存里的一个字 | `natives` 和宿主的 `wait_native`；`word`、`word_seen` 和宿主的"在字上睡"（`kernel_park_hold_word`） | poll 里的宿主文件；`wait4` 等子进程表的事件字 |
| 什么时候无论如何结束 | `timeout_ns`：调用第一次运行时定下的超时（`kernel_park_timeout`，相当于 restart_block），重做不会拉长；`deadline_ns`：这一次等待的唤醒点（含 timerfd 的到期） | poll、select 的超时 |
| 已经做了什么 | `progress`（数量），`kept`（重做要拿回的对象，`kernel_park_keep`/`kernel_park_reclaim`），`part`（由几段组成的调用停在哪一段，`kernel_park_parts`/`kernel_park_part`） | 大块管道写的已写字节；FIFO 已打开的那一端和对端打开计数；`sendmmsg`、`recvmmsg` 已经收发完的条数 |
| 等待之外的登记 | `finish`（`kernel_park_finally`），等待结束时撤掉 | epoll 在共享实例里的等待记录；文件锁的 watch 和死锁检测用的等待记录（作为 `kept` 的释放） |

**规则。**

- **谁可以停下**：知道"这个调用还什么都没做"的地方开窗口（`kernel_park_open`）。今天开的是 `read`、`write`、`readv`、`writev`、`poll`、`ppoll`、`select`、`pselect6`、`epoll_wait`、`epoll_pwait`、`epoll_pwait2`、`open`、`flock`、`fcntl` 的 `F_SETLKW`/`F_OFD_SETLKW`、`wait4`、`waitid`、futex 的 `FUTEX_WAIT`/`FUTEX_WAIT_BITSET`（私有的和共享的），System V 的 `msgsnd`、`msgrcv`、`semop`、`semtimedop`，套接字的 `connect`、`accept`、`accept4`、`sendto`、`recvfrom`、`sendmsg`、`recvmsg`、`sendmmsg`、`recvmmsg`，`truncate`（只在等租约时），`nanosleep`、`clock_nanosleep`，`sendfile`（写进管道或终端要等空间时，带着已拷的进度），`sigsuspend`、`pause`、`rt_sigtimedwait`，以及 `execve`（只在等其他线程结束时停下，`35-exec-phases.md`）（`core/syscall.c`、`core/fd/sys_file.c`）。窗口外的等待照旧原地睡（第 7.2 节的清单）。
- **停下**：调用把 waiter 直接建在线程的记录里（`kernel_park_reserve`），挂上队列，再看一次，仍然要等就 `kernel_park_hold` 返回 `KERNEL_PARK`。这时如果有能处理的信号就不停下，直接返回 `-EINTR`。
- **分发器**（`run_call`）：放掉锁，`kernel_park_wait` 等（有宿主资源时经 `wait_native`），重新拿锁，`kernel_park_settle` 摘下 waiter、放掉它们保持的文件，**无论被什么唤醒都整条重做**。信号、超时、已做的部分都由调用自己在重做时判断，和 Linux 的 `-ERESTARTSYS` 一样。宿主能否阻塞的分叉只在这里（第 6 节）：M:1 下不调 `kernel_park_wait`，而是放掉锁、带着 `KERNEL_PARK` 返回给调度器，之后再调同一个系统调用时由 `kernel_park_resume` settle 再重做（`36-scheduler.md`）。在 `KERNEL_LOCKS_HOST` 的宿主上（macOS、Windows ARM64），宿主自己在整个调用期间拿着进程锁，分发器不跟踪它；停下的等待经 `kernel_block_call_begin` 用 `KernelLocks.host` 放开它，醒来再拿回。字等待例外：宿主的字等待（`KernelProcessTableHost.wait`）本来就自己放开宿主持有的东西。
- **futex：重做看 waiter，不看字**（`core/event/futex.c`）。唤醒可能发生在字还没变的时候（`FUTEX_WAKE` 不要求改字），所以停下的 waiter 放在堆上、留在桶里，由记录保管（`kernel_park_keep`）；唤醒方照旧把它标成 woken 并发信号给记录的 blocker。重做时取回它，看 woken、截止时间和中断，而不是再比一次字。`FUTEX_REQUEUE` 移走它也照样找得到。fork 后子进程的表重置，`epoch` 加一：子进程放掉父进程其他线程的 waiter 时不会去摘一个已经不存在的队列。共享 futex（`shared_wait`）同理：实例共享表里的记录留在桶里，进程本地的 `ParkedShared` 由 park 保管，带着记录、记录唤醒点的 watch、截止时间和认领它的进程；重做时看记录是否 woken。表满没有记录时最多停 1 ms，重做当作被唤醒（调用方再看字），与睡着的路径一样。fork 子进程放掉父进程其他线程的停下等待时，只放 watch 和堆上的块，不碰实例里的记录（记录属于父进程）。Linux worker 的 futex 交给宿主内核，不走这里；core 的两条路径由 `tests/core/test_futex.c`（唤醒而字不变、REQUEUE 后唤醒、信号、超时、宿主锁）和 `tests/core/test_shared_futex.c`（跨进程唤醒、超时、信号、表满）的停下用例覆盖。
- **System V：重做从头再看**（`core/ipc/sysvipc.c`）。`msgsnd`、`msgrcv`、`semop` 每次醒来都重新看队列和信号量，唤醒不带结果，属于第 1 类，不是第 2 类。停下时，睡眠（唤醒点的 watch）放在堆上，挂在 park 的 wait 上（`KernelParkWait.kept`），并且在第一次查看之前就加入 watch，与睡着的路径一样不会漏掉变化。`semop` 为 `GETNCNT`/`GETZCNT` 记下的计数记录随它一起保管：停着时照样计数，settle 时由建它的进程放掉，fork 子进程不碰。重做时"第一次"看的是 `kernel_park_again`：已经等过的队列被删掉，答 `EIDRM` 而不是 `EINVAL`。`semtimedop` 的截止时间是第一次进入时定下的。`tests/linux/park.c` 覆盖：被线程或另一个进程唤醒、满队列上的 `msgsnd`、信号（不论有没有 `SA_RESTART` 都是 `EINTR`）、等待中的 `GETNCNT`、超时、`IPC_RMID`。
- **AF_UNIX：重做从头再看，带着已做的部分**（`core/net/unix_socket.c`，`wait_for`）。每次尝试前，park 的 waiter 先挂到端点的 watch 上（等的是另一个端点，比如满了的接收方、监听者，就用堆上的 watch，由 park 保管）。没有进展时停下，重做时整个调用从头来，`SO_RCVTIMEO`、`SO_SNDTIMEO` 的截止时间第一次进入时定下。流式发送已经发出一部分时，用 `kernel_park_progress` 记下发出的量，重做时从那里接着发；`SCM_RIGHTS` 随最初的字节已经发出，重做时不再收集。`transfer_at_position` 的接着写只给 FIFO 用，套接字的进度由套接字自己记。接收已经收到一部分时，直接写进 guest 内存的路径（`recvmsg`、`recvfrom`，以及 `read`、`readv`：AF_UNIX 文件有 `read_guest`，和 `recvmsg` 一样不经暂存缓冲）停下，把头一段的 `KernelUnixReceived` 交给 park 保管，已收的字节已经在 guest 内存里，重做时从 `progress` 接着收；所以已经收到一部分、还在等 `SO_RCVLOWAT` 的 `read` 也停下。宿主不能直接写 guest 内存时（`guest_memory_plain_stores` 为假），或 `readv` 的向量多于一次尝试能取的 64 个时（数据报会被截断），`read` 退回暂存缓冲，那时已收到一部分还要等的仍原地睡：缓冲里的数据重做时会丢。收到描述符的流式读不会再等（Linux 也在那里结束）。宿主的 TCP、UDP 套接字见下一条。`tests/linux/park.c` 覆盖：`recv` 被唤醒、被信号打断（有无 `SA_RESTART`）、`SO_RCVTIMEO` 超时、`MSG_WAITALL` 收齐两次发送、`accept` 被 `connect` 唤醒、数据报的 `recvfrom`，以及比套接字缓冲大的阻塞发送：经 `write` 和带描述符的 `sendmsg`、被慢慢读完且内容完整、描述符只到一次、被信号截断时返回已发的部分；`read`、`readv` 收到一部分后等 `SO_RCVLOWAT`（有无信号）。
- **宿主 TCP、UDP：停在宿主的就绪上**（`core/net/socket.c`，`socket_park`）。等的是宿主 socket 的就绪：park 记一个 native 等待（`KernelHostWait`，`resource.handle` 是宿主 socket，`events` 是 `GUEST_EVENT_*`），由宿主的 `KernelHostNet.wait` 去睡（POSIX 的 `poll` 加唤醒管道，Winsock 的 `WSAPoll` 加线程自己的唤醒 socket；M:1 下交给调度器的 idle）。UDP 套接字已在实例里共享时，再加一个挂在描述的 wake point 上的 waiter（实例队列里的数据报、`shutdown`），挂好之后再看一次实例队列，有就不停。停下只在什么都还没做时：`accept`、`connect`、`send`（流式发送在 Linux 上也是发出一部分就返回）、`recv` 和 `recvfrom` 还没取到字节时；超时（`SO_RCVTIMEO`、`SO_SNDTIMEO`）在第一次运行时定下（`guest_socket_timeout_deadline` 经 `kernel_park_fixed`）。被 `SA_RESTART` 重新开始或停下后重做的 `connect`，宿主报 `EALREADY` 时阻塞的调用接着等，和 Linux 的 `__inet_stream_connect` 一样（之前返回 `EALREADY`）；非阻塞的照旧 `EALREADY`。原地睡的还有：已经收到一部分还要等的流式接收（数据在暂存缓冲里，重做会丢）和等 `SO_RCVLOWAT` 水位的接收（按 5 ms 重看队列）、`MSG_PEEK` 的定时重看、经代理的握手和 broker 拨号的等待（`handshake_wait`、`dial_wait_on`）、UDP 关联的建立（`wait_for_association`）、DNS 改走 TCP 时的一问一答（`exchange_wait`）。`tests/linux/net_park.c` 在原生和 worker 下输出逐行相同：TCP 的 `recv`、`read` 被唤醒，被信号打断（有无 `SA_RESTART`），`SO_RCVTIMEO` 按时结束，带 `SO_RCVTIMEO` 时即使有 `SA_RESTART` 也是 `EINTR`，`MSG_WAITALL` 收齐，对端 `shutdown` 后读到 0；`accept` 被唤醒、被信号打断（有无 `SA_RESTART`）、`SO_RCVTIMEO`；满了的套接字上的 `send` 被读者唤醒、被信号打断（有无 `SA_RESTART`）、`SO_SNDTIMEO`，4 MiB 阻塞发送完整到达；等满了的监听队列的 `connect`：`SO_SNDTIMEO` 给 `EINPROGRESS`，没有 `SA_RESTART` 的信号给 `EINTR`，有 `SA_RESTART` 时一直等到监听者腾出位置；UDP `recvfrom` 被唤醒、被信号打断（有无 `SA_RESTART`）、`SO_RCVTIMEO`。
- **一批消息：停在等的那一条**（`core/net/socket.c`，`batch_resumed`）。`sendmmsg`、`recvmmsg` 的每一条是调用的一段：第 k 条要等时，整个调用停下，park 记下段号（`kernel_park_parts`），前 k 条已经收发、长度已写回，不再重做；重做时从第 k 条接着来，第 k 条自己的进度（流式发送已发的字节、已收的头一段）照旧由它自己记。前一条结束、下一条开始时调 `kernel_park_part`：前一条记下的进度和它自己的超时作废，新的一条按第一次运行算。`recvmmsg` 的超时从调用第一次运行算起（`kernel_park_parts` 给出那个时刻），重做不会拉长；第一条之后的等待被信号打断时返回已收的条数，和 Linux 一样。`tests/linux/park.c` 覆盖：八条带描述符的 64 KiB 流式消息被慢慢读完（条数、长度、内容、描述符各一次）、被信号截断（返回已发的条数，计入的字节都到了、没有多的）、四个数据报一个个到来、带超时的 `recvmmsg` 在第三条后结束。
- **租约**（`core/instance/lease.c`）。`open` 打破别的进程的租约后，要等持有者放手或打破时限到期。持有者多半在别的进程里，所以按 `POLL_NS` 定期再看租约表。能停下时，每隔一次 `POLL_NS` 停下一次，`open` 放掉已经打开的文件，重做时整条再来。已经开始的打破保持原样，不会再发第二次通知（`start_breaks` 只动还没开始打破的）。信号的处理和 Linux 一样：没有 `SA_RESTART` 是 `EINTR`，有就重新开始。`truncate` 一样：打破租约之前什么都没改，只在等租约时开窗口（`sys_truncate`），停下时放掉为截断打开的文件，重做时整条再来；它也加进了 `SA_RESTART` 会重新开始的调用（`abi/*/signal_frame.c`，`restart_kind`），之前是 `EINTR`。`tests/linux/park.c` 覆盖：`open` 和 `truncate` 等持有者放手，被信号打断（有无 `SA_RESTART`）。
- **睡眠**：`nanosleep`、`clock_nanosleep` 原来每个宿主各写一份（Linux worker 交给宿主内核，Windows 用可等待定时器，macOS 用 `nanosleep`），现在只有 core 一份（`core/task/clock.c`），宿主只给时钟采样（`GuestHost.clock`，`clock_gettime` 本来就用它）。相对睡眠的终点在第一次运行时固定（`kernel_park_fixed`），重做多少次都不会拉长；`CLOCK_REALTIME` 的绝对睡眠隔一段时间看一次时钟，跟得上时钟被改。
- **等信号**：`sigsuspend`、`pause`、`rt_sigtimedwait` 等进程的 `signal_events` 这个字（被阻塞的信号不会踢线程，只会让字变），用宿主的 `HostThread.wait_signal` 做字等待；字等待因此带上截止时间（`KernelParkWordWait` 的 `deadline_ns`），`rt_sigtimedwait` 的超时在第一次运行时固定。`sigsuspend` 的临时掩码和 `ppoll` 一样只设一次（`kernel_signal_wait_mask_begin`）。
- **`KERNEL_PARK` 是调用的答案**：经过它的上层只能原样返回，不能当成失败换一条路再试。路径解析在整路径打开失败后会逐段再开一次（`resolve_again`），`KERNEL_PARK` 和等待里得到的 `-EINTR` 不在其列：再开一次会让 FIFO 的对端多看到一次 open。
- **停下前的 `-EINTR` 也放掉调用交给 park 的东西，只放一次**：`kernel_park_hold` 看到能处理的信号就不停下、直接返回 `-EINTR`，这时调用已经用 `kernel_park_keep` 交给 park 的对象要由调用自己拿回并放掉，而它的上层不能再放一次。FIFO 阻塞 open（`core/event/shared_pipe.c`）里，`park_partner` 无论返回什么都拥有那一端：0 时交给调用方，`KERNEL_PARK` 时由 park 保管，出错时已经关掉；`open_named` 不再关。2026-12 以前 `open_named` 在 `park_partner` 返回 `-EINTR` 后又关了一次，同一个 `FifoFile` 被释放两次：信号恰好落在 open 进入之后、停下之前时 worker 崩溃（musl 的 mallocng 发现重复释放，SIGSEGV；处理函数再用 `raise()` 发给自己，而 `tkill` 不在过滤器里，于是显示为 SIGSYS，"Bad system call"）。`tests/linux/park.c` 的 `fifo()` 用每 100 µs 一个的信号打断 200 次 open 来覆盖这个窗口（修好前在 Linux worker 下几乎每次都崩）。
- **等待之外的登记**：`epoll_wait` 在共享实例里登记自己在等（`shared_epoll_begin_wait`），停下时交给记录的结束回调（`kernel_park_finally`），等待结束、waiter 摘下之前撤掉。
- **临时信号掩码**（`ppoll`、`pselect6`、`epoll_pwait`）：停下期间一直生效，重做时不再保存第二次（`kernel_signal_wait_mask_begin`/`_end`）。
- **fork**：挂起线程保持的东西都在它的记录里，子进程丢弃其他线程时（`kernel_task_release`）一并放掉——只放进程自己的。实例共享内存里的记录（文件锁的 POSIX 等待记录、共享 epoll 的等待登记）仍是父进程那个线程的：释放时先看是谁登记的（`processes->self`），和对象的持有者按进程计数一样。
- **醒来后再等之前先"重算"一次（`kernel_signal_recalc`，Linux 的 `recalc_sigpending`）**：线程被打断（`HostThread.interrupt`）而重做后又要停下时，打断原本要它做的事在这里了结：宿主记住的打断先答复（`HostThread.interrupt_seen`，Linux 宿主清 `thread->interrupted`，否则下一次宿主调用一进去就以 `EINTR` 返回，线程在内核里空转），它被选中、但自己屏蔽着的进程信号转给不屏蔽的线程（和系统调用返回时 `forward` 一样）。先清后看：清之后才来的打断照常结束下一次等待。实际碰到的是安卓的 installd：`pm install` 期间它 fork 的子进程结束，默认动作的 `SIGCHLD` 按 `kernel_signal_post_child` 交给一个屏蔽它的 Binder 线程，这个线程停在 Binder 读里，从此每次等待都立刻被取消，100% CPU，安装不往下走。其他宿主的打断不留标志，只缺转交那一半。
- **Windows**：poll 和 epoll 暂不停下（它的宿主用 `WSAPoll` 加自己的唤醒 socket 睡，还不是一个 `wait_native`）。代码照样在 Windows 上编译，只是运行时不选（`may_park`）。

**和 Linux 的差别**：重做时按描述符号重新找文件。等待期间别的线程把这个描述符关掉或换成别的文件时，Linux 继续等原来的文件，这里会得到 `EBADF` 或用到新文件。这种情况本身是程序的竞争。

**测试**：`tests/linux/park.c` 在原生和 worker 下输出逐行相同：管道读写（被写者唤醒、信号打断有无 `SA_RESTART`、1 MiB 阻塞写被慢慢读完、被信号截断返回部分量）、`readv`、eventfd、timerfd；`poll`/`select` 被唤醒和超时、频繁的假唤醒不会拉长超时、`ppoll` 的临时掩码；`epoll_wait`、`epoll_pwait` 同样几种；FIFO 阻塞 open（对端打开后立刻关闭也能结束，被信号打断，被一串信号打断 200 次；guest tmpfs 和宿主目录各一次，宿主目录里的 FIFO 放在 `mkdtemp` 建的目录里：每个实例的第一个进程都是 pid 1，用 pid 起名的话，同时跑的几个测试会用到 `/tmp` 里同一个 FIFO）；`flock` 等另一个持有者、被信号打断，`F_SETLKW` 等另一个进程，等待中的进程 fork 之后死锁仍被检测到（`EDEADLK`）；`waitpid` 等慢的子进程、被信号打断（有无 `SA_RESTART`）；`nanosleep`、`clock_nanosleep` 按时结束、被信号打断（`rem` 相对时写、绝对时不写）、被阻塞的信号反复踢也不会拉长、Linux 不支持睡眠的时钟被拒绝；`sigsuspend`、`pause` 被信号结束、掩码之后复原，`rt_sigtimedwait` 取到后来发的被阻塞信号、按时超时（别的被阻塞信号不断到来也不会拉长）、被它不等的信号打断。锁的用例放在 guest 自己的 tmpfs（`/dev/shm`）上：`/tmp` 是宿主目录，那里的锁在宿主里阻塞，不经过这里；宿主目录里的 FIFO 是标记文件，打开的是实例的 FIFO（`core/event/shared_pipe.c`），也会停下。

**下一批**：宿主文件上的阻塞（宿主锁、宿主自己的 FIFO：在 wasm 上换成异步 I/O）；宿主套接字剩下的原地等待（见上面"宿主 TCP、UDP"）。

### 7.4 在 Linux 上做、在 Linux 上测

1. **先在今天的 1:1 模型里实现"停下、之后重做"**：停下就是在宿主线程上睡，醒了回分发器重做。线程模型不变，只是阻塞的写法变了；`tests/linux`、`tests/core`、ASan 都能直接检查语义。
2. **再在 Linux 上做一个 M:1 的执行上下文提供者**（22 第 2.2 节 (b) M:N 的 N=1 特例）：所有 guest 线程在一个宿主线程上，用翻译代码里的计数器抢占，跑同一套测试。core 的调度器已做（`36-scheduler.md`），用 core 单元测试验证；Linux 引擎上的 M:1 执行上下文没有做，原因和要做的事见该文第 7 节。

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
| 线程、等待和唤醒 | 否 | 即能力 `can_block`、`shared_memory`（第 6 节）：有则 `core/` 用 M:N，无则 M:1 |

第一版（M2）实际导入的比这张表少：`vmia.wasm` 是 WASI reactor，只导入 `wasi_snapshot_preview1` 的 9 个函数（`fd_write`、`fd_close`、`fd_seek`、`fd_fdstat_get`、`environ_get`、`environ_sizes_get`、`clock_time_get`、`random_get`、`proc_exit`），时间和随机数经 wasi-libc 的 `clock_gettime` 和 `getentropy` 走到嵌入方的 `performance.now`/`performance.timeOrigin` 和 `crypto.getRandomValues`；没有异步 I/O，也不编译模块。反过来，模块导出 `vmia_alloc`/`vmia_free`、`vmia_image`（登记一个 ELFROOT 包）、`vmia_main`（`vmia` 的命令行，只收 `run`，启动实例后返回，`cli/embed.c`）、`vmia_step`（跑一步，`core/instance/launch.h` 的 `instance_step`）和 `vmia_stdin`/`vmia_stdin_end`。嵌入方在 `runtime/embed/js/`：`vmia.mjs` 只用每个 JS 宿主都有的东西（页面和 Node 共用），`node.mjs` 是 Node 的命令行，Node 专有的部分都在这里。

| 嵌入方 | 能力 | 用途 |
| --- | --- | --- |
| wasmtime、Node | 同步 I/O、真网络 | 开发和 CI，能在 Linux 容器里跑 |
| 浏览器 | 能编译模块，I/O 异步 | 主要形态 |
| iOS 的 WKWebView | 同浏览器，加原生桥（网络、文件），桥也是异步的 | iOS 上唯一合规用到 JIT 的路径；WKWebView 的响应头由 App 的 scheme handler 决定，能拿到跨源隔离 |

### 8.2 文件

- **第一版：rootfs 整个预载进内存。已做。**`core/fs/imagefs` 经数据源 `KernelImageSource`（`core/fs/imagefs.h`，18-path-resolution 第 9 节）读 ELFROOT 包；第一种源就是整个包在 wasm 内存里（嵌入方用 `runtime/tools/pack_rootfs.py` 打包，加载时拷进 `vmia.wasm` 的内存，`kernel_imagefs_open`），原生宿主照旧把映射的包作源（`kernel_imagefs_init`）。头、记录表和字符串池常驻内存，文件内容和链接目标经源读。Alpine 的 minirootfs 打成包约 8 MB。可写的部分用 core 已有的 tmpfs 加 overlayfs：根是 overlay，下层 imagefs，上层一个 tmpfs，guest 的改动在实例活着的时候留在上层（`worker/wasm_x86_64.c` 的 `mount_file_systems`；上层根目录取镜像根的属主、权限和时间）。这样文件路径全部同步，不用"停下、之后重做"。
- **第二版：异步文件。**rootfs 按块流式读取（按固定大小的块从网上取，缓存进 IndexedDB），和挂载本机文件夹（第 2 节）一起做，用的是同一个机制：文件路径上的"停下、之后重做"，以及 `indexfs` 填目录、打开文件时的异步来源。对 imagefs 来说接口已经是这一版的：一个按块取的源实现 `KernelImageSource.read`，对没到的块回 `-EAGAIN` 并给等待队列；还要做的是让文件读和装载器的读在这里停下（第 7 节），以及开头部分（记录表和字符串池）先整段取到。
- 本机文件夹是 `core/fs/hostfs` 下层的又一个"目录文件系统"实现，和 `host/posix/dir_fs.h`、`host/win32/dir_fs.h` 并列；属主、权限、FIFO 和 socket 的标记文件都由 hostfs 补，不用重写。
- 持久化：tmpfs 和 overlay 的内容定期存进 OPFS，或者整个实例拍快照（第 9 节）。

### 8.3 网络

- **出网：已做，经 Wisp 中继**（40-wisp.md）。`--egress wss://RELAY/` 是 egress 的又一种代理（`KERNEL_PROXY_WISP`）：guest 的 TCP 连接是中继上的 Wisp 流，宿主原语 `KernelHostNet.connect_relay`，`host/wasm/host_net.c` 经导入 `vmia.net_*` 交给嵌入方（`embed/js/net.mjs`，`embed/wisp/client.mjs`）。DNS 默认 `remote:8.8.8.8/tcp`，经中继的 TCP。中继有 Node 的（`embed/wisp/server.mjs`）和 Cloudflare Worker 的（`embed/wisp/cloudflare/`）；页面用 `?wisp=` 打开。UDP（DNS 以外）没有，Wisp v1 没有半关闭。
- **外部连进来**：中继代表实例开一个公网端口或子域名，外部连接作为子流经同一条 WebSocket 送进来，在 guest 看来就是 `accept` 到一个连接。相当于把 `-p` 端口发布（`KERNEL_LOOPBACK_PUBLISH`）的目标从宿主端口换成中继。页面自己访问 guest 里的服务，也可以由 Service Worker 拦截请求转进去（未验证）。
- **回环已经在 core 里**（38-loopback.md）：guest 进程之间的 TCP 和 UDP 走实例自己的本地传输（`core/net/transport.h`，和 Unix socket 同一套，14-unix-sockets），名字是实例的名字表，不用宿主 socket。宿主 socket 只剩外面的流量、网关和发布端口的宿主一侧；浏览器里这三样换成中继（上两条）。`socket(AF_INET)` 今天仍会建一个宿主 socket 备用（`host/wasm/host_net.c` 是空网络，建得出来：它的套接字表是 `host/common/offline_net.c`，无网络宿主的那份，POSIX 宿主在 `--egress deny` 时也用它，10-network.md “No network on the host”），以后可以等第一次往外发时再建。wasm worker 有实例的名字表和传输（`kernel_local_instance_init`），但还没有在 `vmia.wasm` 里跑过回环的测试。

## 9. 快照

- **原生拍、浏览器恢复**：在原生环境把程序启动、预热好，拍快照，浏览器直接接着跑。冷启动、动态链接、首次翻译这些在浏览器里最贵的步骤都能跳过。iOS 后台被杀之后也靠它恢复。今天 Windows worker 已经能恢复 Linux 拍的快照（11-snapshot，"跨主机迁移"）。
- **快照要记两个名字**：CPU 基线（已有，`abi/cpu_model.h`），以及新加的**布局名**。原生布局在 16–80 TiB（`MM_ARENA`），wasm 默认档要求全部映射在 4 GiB 以内，所以原生端拍给 wasm 用的快照，启动时要选"低 4 GiB"布局（`MmSpace.use_window_arena` 的变体）。
- 今天实例里有别的进程时快照会被拒绝（AGENTS.md，"Known sharp edges"）。M:1 下整个实例在一个 wasm 线程里，概念上更容易拍；格式上依赖快照格式 1 的多进程支持（23 第 1.5 节）。

### 9.1 常驻根镜像的身份

创建或恢复快照时，imagefs 仍以已注册 ELFROOT 的完整 SHA-256 标识常驻镜像。普通启动不为快照预先计算摘要。导入函数 `vmia.image_sha256(ptr, size, out)` 成功时写入 32 字节并返回 1，返回 0 时由核心计算。自行实例化模块的宿主也要提供这个导入。按需读取的镜像仍走原来的索引或流式校验路径。

Node 通过内建 crypto 直接读取模块内存。浏览器的 Web Crypto 是异步的，页面在请求快照时调用 `await vmia.snapshotAsync(name)`，恢复时由嵌入层准备。共享内存须先复制给 Web Crypto。直接调用同步 `snapshot()` 时若宿主没有可用的加速方式，核心会自行计算摘要。摘要只在对应的只读镜像实例内复用，不从快照声明或文件名推断。检查 V 的 `tests/wasm/snapshot_digest.mjs` 比对映像摘要，并验证单字节差异会使恢复失败。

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

**由 M3 验证**（第 13 节）：第 1 层按第 5.6 节的样子生成代码（寄存器在局部变量里、出口写回、按档位访存、越界检查、回边检查、间接跳转查表），在 Node 和 Chromium 里和原生交替运行比较。原先打算先写一个不进仓库的原型，现在改为先打通再测：最大的风险在 `core/`。用 clang 编 C 模型来估是不行的：clang 看得到源码，会做我们的翻译器做不到的优化，数字会偏乐观。

## 11. 风险和没有验证的

- **Safari 和 iOS 的行为在 Linux 容器里验证不了**：Memory64、multi-memory、JSPI 的实际状态，WKWebView 的跨源隔离，iOS 的内存上限和后台行为，都只能写"未验证"。这台机器上有 Chromium（Playwright 自带），浏览器路径的其余部分可以实测。
- **图形**：Wine 能运行，不等于 Windows 程序能显示出来。浏览器里要有 X11 或 Wayland 服务端画到 canvas 上（`display/` 是 macOS 的 Wayland 合成器；无头后端的要求见 [08-periphery.md](08-periphery.md) 第 8.7 节）；3D 要从 OpenGL/Vulkan 变到 WebGL/WebGPU，是一个独立的大项目。先走 guest 里的 Mesa 软件渲染（llvmpipe）：不需要宿主 GPU，但慢，而且 llvmpipe 自己会 JIT。图形是单独的一条线，在命令行程序能跑之后。
- **App Store 规则**：iOS 上运行下载的代码受审核规则限制，这不是技术问题，本文不讨论。

## 12. 可移植性的实测

用 zig 0.15.2 把 `core`、`abi`、`abi-aarch64` 三节的 109 个文件逐个按 `wasm32-wasi`（`-pthread -matomics -mbulk-memory`）编译：23 个通过，86 个失败。失败几乎全是一个原因：`core/errno_map.h` 引用了 7 个 WASI 没有的宿主 errno 名（`EUSERS`、`ETOOMANYREFS`、`ESOCKTNOSUPPORT`、`ESHUTDOWN`、`EPFNOSUPPORT`、`ENOTBLK`、`EHOSTDOWN`），每个包含它的文件都停在这里。此外第一轮只看到两处：

- `core/net/socket.c` 直接包含宿主的 socket 头文件（`sys/socket.h`、`poll.h`、`winsock2.h`）。这本来就违反"`core/` 不包含宿主头文件"的规则（AGENTS.md），应该移到宿主层。
- `core/util/sha256.c` 用了 `cpuid.h` 和 `immintrin.h`，要按目标挑实现。

errno 这一层挡住了后面所有的错误。

第二轮（`09813e0` 之后）：`core/errno_map.h` 拆成 `core/linux_errno.h`（只有 Linux 的 errno 常量，标准 C）和宿主错误码的换算（只剩宿主代码和 `core/net/socket.c` 用；M4 拆开套接字之后换算移到了 `host/posix/errno_map.h`、`host/win32/errno_map.h`，06-hosts 6.2）。按 `wasm32-wasi` 逐个编译 `core/` 的 105 个文件，95 个失败，原因只剩两个：94 个找不到 `host_sync_host.h`（每个宿主各自提供锁，还没有 `host/wasm`），1 个用了不在标准 C 里的 `strnlen`（`core/instance/control.c`）。这两层清掉之后才看得到下一层。

第三轮（M0 开始）：有了 `host/wasm`（`host_sync_host.h` 和 `host_sync.c`：M:1 下锁不会被争用，被争用就是 bug，立即停下；条件变量上的等待在"停下、之后重做"做完之前一律停下并说明原因）和 `tools/build_wasm.sh`（目标 `wasm32-core`，与 Linux 构建同样的 `-Wall -Wextra -Werror`），按 `wasm32-wasi` 编译 111 个单元，**110 个通过**。这一轮清掉的 32 位问题：

| 位置 | 问题 | 改法 |
| --- | --- | --- |
| `arch/window.h` | 宿主地址按 47 位算，`uintptr_t` 右移 47 位在 32 位宿主上未定义 | `GUEST_WINDOW_HOST_BITS` 在 32 位宿主上是 32，移位先转成 `uint64_t` |
| `core/fs/fs.h` 的 `KernelFsNode.handle` | `uintptr_t`，tmpfs 把"代数 << 32 \| 下标"放进去，32 位宿主上丢掉代数 | 改成 `uint64_t`，各宿主一样。但 `core/fs/tmpfs.c` 的 `handle_of_node`（以及 `kernel_tmpfs_attach_bind`、`kernel_tmpfs_release_bind`）还先转成 `uintptr_t` 再放进去，代数照样丢了，见下 |
| `core/fs/procfs.c` | 为了 CPU 数包含宿主的 `<unistd.h>`；wasi-libc 的 `lseek` 是宏，撞上 `ops->lseek(` | CPU 数由宿主给（`host_online_cpus`，`core/host_sync.h`），wasm 宿主是 1；`procfs.c` 不再包含 `<unistd.h>` |

剩下的一个是 `core/net/socket.c`：它就是宿主的 socket 实现（BSD socket、`poll`、WSA），放错了地方，要按 06-hosts 第 6.1 节移到宿主层。**决定放到 M4 再拆**：那时有第三种实现（浏览器经 WebSocket 的中继），接口按三种实现来定。在那之前它在 `sources.txt` 的 `[core-host-sockets]` 一节，除 wasm 之外的目标都带它，`wasm32-core` 不带，所以 M0 按"`core/` 除 socket 外全部编译通过"收尾。M4 的第一步已经拆开（06-hosts 6.1）：宿主调用在 `core/net/host_net.h` 的原语表后面，`socket.c` 回到 `[core]`，也按 wasm32 编译；中继的实现还没有。编译通过不等于 32 位上行为正确：把指针放进 64 位整数再取回、按 64 位假设的结构体大小，要等能运行之后由测试发现。

运行之后发现的一处：tmpfs 的目录句柄（`KernelFsNode.handle`，"代数 << 32 | 下标"）在构造时经过了 `(uintptr_t)`，wasm32 上高 32 位的代数被截掉，句柄里的代数总是 0。tmpfs 的节点记录删掉后会再用（`node_alloc`，代数加一），所以在删过文件或目录的 tmpfs（vmia.wasm 的根就是镜像上的内存 tmpfs）里新建的目录，如果落在用过的记录上，它的句柄就对不上（`directory()` 比代数）：按路径 `stat` 它没问题（答案来自父目录或目录项缓存），而经过它的句柄做的一切（在里面建文件、`mkdir`、列目录、`chdir` 之后的相对路径、`openat`）都是 `ENOENT`，并且一直如此。`wine wineboot -i` 在全新前缀上因此装不上 `C:\windows\system32\drivers` 里的驱动（`drivers` 落在 wineboot 之前删过的文件用过的记录上）；起初怀疑是目录项缓存（`core/fs/dcache.h`）的负目录项或跨进程日志，实际与它们无关：同一个现象只要 `mkdir a; rmdir a; mkdir b; touch b/f` 就出现，一个进程就够。原生 Linux worker（64 位）不受影响。改法：三处去掉 `uintptr_t` 的转换，句柄按 `uint64_t` 构造。检查：`tests/linux/reused_node.c`（先删 64 个文件和目录腾出记录，再 8 轮：一个进程先找目录里的文件（`ENOENT`），另一个进程建目录和文件，第一个进程再按路径、按描述符、作为工作目录建文件、建子目录、列目录），在检查 V（`tests/wasm/run.sh`，"a directory in a reused tmpfs node"）里与原生输出比较；修之前 vmia.wasm 上 8 轮全是 `ENOENT`。检查 L（`shadow-reused-node`）在 Linux worker 的 pack 根（同样是镜像上的内存 tmpfs）上跑同一个程序，那里 64 位，修之前也通过，它守的是语义。`vmia-mt.wasm` 是同一份代码，没有单独跑这个程序。

## 13. 顺序

先打通，再求快。每一步都在 Linux 上做、用现有测试验证。M1 和 M2 互不依赖，并行推进：M2 先用不会阻塞的小程序在 Node 里跑通 `vmia.wasm`。

| 步骤 | 内容 | 完成的标准 |
| --- | --- | --- |
| **M0** | `core/` 编译成 wasm32：最小的 `host/wasm`（锁、时钟）；逐层清掉 32 位问题 | `core/` 除 `socket.c` 外全部编译通过（第 12 节）。完成 |
| **M1** | 阻塞改成"停下、之后重做"，先在 Linux 原生的 1:1 模型里（第 7.4 节第 1 步），**从 pipe 的读写（重试型）切入**打通机制，再逐类推进；core 访问 guest 内存收口到访问函数（第 4.3 节） | 原生的全部检查照样通过。这一步对单进程的 iOS 方案（22）同样有用 |
| **M2** | x86-64 前端、IR 和解释器（`x86-64-v2` 加 x87），组成 `vmia.wasm`，先在 Node 里跑；M:1 执行上下文；预载的 rootfs | 随机指令差分测试和原生逐条一致；`busybox sh -c 'ls / \| wc -l'` 的输出和原生一致。进行中：IR、前端（`x86-64-v3-crypto` 加 x87，除 MMX；默认给 guest `x86-64-v2`，第 5.4 节）和解释器已做，差分测试一致；解释器作为 Linux worker 的调试引擎（`--debug interp`）跑通了 `ls / \| wc -l`（37 第 9 节）；`vmia.wasm` 在 Node 里跑通了 `ls / \| wc -l`（17，和原生一致，检查 V）；剩下的见第 13.1 节 |
| **M3** | wasm 第 1 层（第 5.6 节），翻译结果持久化。第一部分是同一个后端的离线用法（AOT，[39-aot.md](39-aot.md)）：存储的键、构建工具、IR → wasm 后端、worker 里的采用 | 第一组性能数字：和原生交替运行比较。第一部分已做（39 第 8 节）：在 Node 里，计算为主的 busybox 命令用 AOT 映像比解释快 24 到 70 倍，是原生 vmia 的 5.5 到 19 倍（含 Node 的启动）；还没有第二部分（39 第 10 节）：页面用发布的映像（第二次访问从 IndexedDB 取，不再下载），并在浏览器里翻译自己跑过的块；headless Chromium 里一组 busybox 计算比 `?aot=off` 快 12 倍，第二次访问 100% 的块在映像里 |
| **M4** | 浏览器宿主：终端、中继网络（出网和反向代理）、两档地址空间；按 06-hosts 第 6.1 节把 `core/net/socket.c` 拆成 core 语义和宿主实现（POSIX、Winsock、中继三种） | Chrome 和 Safari 里能打开 shell |
| **M5** | 快照从 Linux 原生到浏览器 | 在原生上打的快照在浏览器里恢复，这是 vmia 独有的能力 |
| **M6** | 32 位兼容模式（一个未合并分支的解码和旧指令模拟可以复用）、Wine 命令行程序；然后图形、声音、输入 | Wine 的命令行程序能跑；游戏是展示，不是核心价值 |

已有的前提：一个宿主进程里放多个 guest 进程，也就是进程内的 fork 和 execve（22 第 15 节，`core/task/inprocess.c`），Linux 和 Windows worker 都已做好，浏览器里多个 guest 进程共用一个 `vmia.wasm` 实例就靠它；跨进程的请求（ptrace 读写寄存器等）走 `core/task/remote.h`，正好适合 M:1 下用"问一次"的方式回答。

以后：离线层（等 M3 的数字说明值得做）、热区域重新翻译、`x86-64-v3`、AArch64 前端、异步文件（流式 rootfs、本机文件夹）、页面跨源隔离时的 M:N。

### 13.1 M2 还剩什么

`vmia.wasm` 已经在 Node 里跑通验收命令：`node runtime/embed/js/node.mjs --image alpine=PACK run alpine /bin/busybox sh -c 'ls / | wc -l'` 输出 17，和原生一致；检查 V（`tests/wasm/run.sh`）每次构建模块，有 Node 和 `VMIA_TEST_ROOTFS` 时把这条命令、读文件、`md5sum`、标准输入加退出码、找不到程序这几项和原生的答案对比。逐项：

1. ~~**x87**~~：已做（37 第 11 节）。80 位扩展精度用 Berkeley SoftFloat 3e，状态在 `X86CpuState.fx`，#MF 是下一条等待型指令处的 SIGFPE；差分测试逐位一致（超越函数在 2^-60 之内），`sleep 0.2`、`printf %.3f`、awk、`dd` 在解释器下和 `vmia.wasm` 里和原生一致。
2. **wasm 的 worker**：**已做**，`worker/wasm_x86_64.c`（读 `RunSpec`，不读命令行）。一个 wasm 线程上，core 的 M:1 调度器（`kernel_sched_step`）轮转全部 guest 进程的全部线程；一片最多 4096 个块，经 IR 的 x86-64 前端和解释器；系统调用要等就停下（`KERNEL_PARK`），下一片原样重做；信号在安全点投递（`kernel_signal_hold`/`kernel_signal_deliver`）。guest 的内存是分页窗口（第 4.0 节；原来是 `base` 加界的线性窗口）。嵌入方用 `instance_step(budget)` 一步步地跑（`core/instance/launch.h` 新增的 `instance_start`/`instance_step`，原生宿主仍是 `instance_run`）：返回 0 是还有活，`INSTANCE_STEP_WAIT` 是等外部事件，正数是下一个定时器的单调时钟期限，`INSTANCE_STEP_DONE` 是结束。
3. **`host/wasm` 的其余原语**：**已做**。`memory.c`（每个进程一个分页窗口，第 4.0 节；`MmHost` 的映射是拷贝；有页保护；共享匿名内存按块共享，内存对象（memfd、tmpfs 文件）的共享映射直接映射对象的字节，第 4.0 节）、`host_memory.c`（tmpfs 的内存对象：模块内存里固定容量的一块，所有进程看到同一份字节）、`host_system.c`（`Host` 表：就地等待是 bug，直接停下；中断是"下一个安全点停下"；CPU 时间是各片之和）、`events.c`（epoll/eventfd/poll 用 core 的实现）、`guest_stdio.c`（标准输入输出是 core 的管道，worker 每步把输出管道倒到 WASI 的 fd 1/2，标准输入由嵌入方推进来）、`host_net.c`（空网络：只能绑通配和回环地址，连接一律不可达）、`wake.c`（M:1 下唤醒由调度器的字监视做，宿主的唤醒为空）。`KernelSchedHost.idle` 为空：没事可做时 `instance_step` 返回，由嵌入方的事件循环等。
4. **定时器线程**：已做。`core/task/timer.c` 在 M:1 下是调度器时间队列的条目，中继是字监视（`36-scheduler.md` 第 3 节），1:1 照旧开线程，到期和投递是同一份代码。
5. **预载的 rootfs**：**已做**，方式改了：不在 core 里展开 tar，而是嵌入方把 ELFROOT 包（`runtime/tools/pack_rootfs.py`）交给模块（`vmia_image`），imagefs 经数据源直接读它（第 8.2 节），上面叠一层 tmpfs。ELFROOT3 不记修改时间，目录的大小是 0，所以 `ls -l` 的时间（1970-01-01）和大小与原生不同；内容、权限、属主相同。
6. **一个宿主进程里的多个 guest 进程**：**已做**，用的是 `core/task/inprocess.c`：fork 把父进程的地址空间拷进新的一块（`mm_fork_copy`，没有写时复制）；`CLONE_VM`/`CLONE_VFORK` 的子进程也拿一份拷贝（POSIX 允许，正确的程序分不出来）；execve 在进程自己的那块里换程序。`/proc/self/cmdline` 原来对同一宿主进程里的每个 guest 进程都给出文件系统建立时那个进程的参数，现在只有那个进程自己这样读，别的进程读它们发布的（`core/fs/procfs.c`）。
7. **Node 里的验收**：**已做**，见本节开头和检查 V。

还没做、发现的问题：
- ~~`sendfile` 写到满了的管道或终端还在就地等，M:1 下会停下实例~~（浏览器页面里 `cat /bin/busybox`：busybox 的 `cat` 用 `sendfile`）。**已做**：`copy_between` 的写要等空间时停下（`copy_parking`，`core/fd/sys_file.c`），和阻塞的 `write` 一样：读了没写出去的退回源文件（`sendfile` 的源总有位置），已拷的记为进度，重做时从那里接着拷，等待被信号打断时返回已拷的数（Linux 的 `sendfile` 进阻塞管道也是拷完才返回）；`sendfile` 的偏移在停下前写回 guest 内存，重做时从那里读。检查 V 的 `sendfile into a full pipe`。只有进度归调用的目标（管道、终端，和 `write` 同一个判断 `resumes_with_call`）这样停；写进 AF_UNIX 套接字时套接字自己带着进度停下，两份进度不能叠在一起，`sendfile` 照旧原地等，M:1 下还会停下实例（没有做）。`copy_file_range` 只在普通文件之间，不等。`splice`、`tee` 现在也走 `copy_parking`（03-files.md，"`splice` 和 `tee`"），管道一端只在开头等一次。
- 第一个进程给自己发停止信号（`kill -STOP $$`）不会停：没有父进程来继续它，原生的 Linux worker 会一直停着。
- 一个模块只跑一个实例；`vmia exec`、快照、`-p` 都没有。终端已有：`-t` 时标准流是 core 的伪终端（39-terminals 第 4 节），浏览器页面用它（第 6 节）。
- ~~每个进程固定 128 MiB 的窗口，大约 30 个进程同时活着就满~~：已改成分页窗口（第 4.0 节），进程只占它映射的块。

2 和 4 都可以先在 Linux 上做和测：执行循环和定时器可以在 Linux worker 里用 `--debug interp` 加 M:1 调度器（`can_block` 为假）跑现有的 `tests/linux`，再搬到 wasm。worker 本身也能在 Linux 上用宿主的编译器编译（`wasm32-x86_64-worker` 的全部单元加一个小的 `main`），开发时就是这样排错的，ASan/UBSan 下跑过验收命令和几条管道。

## 14. JavaScript SDK 与浏览器页面

`runtime/embed/sdk.mjs` 是 Node.js 和浏览器共用的入口。编译好的模块由
`compileRuntime` 返回，需要单个运行实例时用 `createRuntime`。Wasm、线程 worker 和网络客户端
都按包内的相对路径加载。根文件系统由调用方提供，SDK 不包含镜像、网页或中继服务。

发布包从同一提交的 `vmia-wasm.tar.gz` 提取两个模块，移除调试段后与 JS 一起打包。
`build_web.sh --sdk DIR` 使用安装目录内的模块和绑定，跳过依赖源码版本的离线 AOT 和
单文件内联。源码构建保留这两条路径。检查 V 在 Node.js 22+ 和 npm 可用时离线安装压缩包，
用两种线程模式各运行同一个 Linux ELF。浏览器交互另由检查 H 覆盖。

npm 的 alpha 版只由新建的 `npm/vX.Y.Z-alpha.N` 标签触发。标签指向 main 历史中的提交。
`npm-publish.yml` 在自托管 Linux 上复用 Wasm SDK 构建和离线验证。内嵌的 ELF 驱动
在链接时去掉调试信息，检查 V 确认安装后的两个 Wasm 模块都不含构建目录。
只有最后一个作业在 GitHub 托管机上运行，使用 npm Trusted Publishing 授权，核对包名、
版本、仓库和提交后原样发布已验证的压缩包。npm 端需为 `@vmia/runtime` 授权
本仓库的 `npm-publish.yml` 执行 `npm publish`。发布使用 `alpha` 分发标签。
普通 main 推送、开发构建和完整平台版本的 `v*` 标签都不向 npm 发布。

## 15. OCI 镜像工具

`tools/vmia_image.py build` 从仓库或本地 tar 准备 Linux 镜像目录。镜像层按 digest 缓存，下载时流式写入临时文件并校验，然后原子发布。合并层时，文件内容暂存于私有临时目录，内存保留路径和元数据。ELFROOT3 写入沿用 `pack_rootfs.Copier`。目录写完后一次发布 `rootfs.pack` 和 `image.json`。后者的第一版记录来源、平台、仓库 manifest digest、`Entrypoint`、`Cmd`、`Env`、`WorkingDir` 和用户设置。构建阶段从镜像里的 `/etc/passwd` 与 `/etc/group` 解析数字身份。

`run` 默认通过已安装的 `@vmia/runtime` 创建实例，也可通过 `--wasm` 指定当前源码的本地构建。`export` 使用当前源码生成内联 worker，需要显式提供同版本的 `vmia.wasm`。两条路径使用同一份启动配置。命令行余下的参数替换 `Cmd`，保留 `Entrypoint`。Node 通过 `--image-file` 给 `imageSource()` 提供本地文件的按偏移读取。HTML 可内嵌镜像，也可在 Web Worker 中对外部镜像按块发出 HTTP Range 请求。外部模式可独立部署和缓存大镜像，单文件导出仍需要在浏览器中装入整个 pack。客机网络默认关闭。

验收在检查 V 的 `tests/wasm/image_tool.py`，以本地两层镜像验证替换、删除、硬链接、带空格的参数、工作目录、环境、身份、退出码和 HTML 配置。
