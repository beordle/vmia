# 不生成宿主代码的执行：签名的 AOT 翻译、线程化代码层和 JIT 合成一个引擎（设计）

目的：在不允许生成可执行代码的宿主上（今天是 App Store 上的 iOS），仍然能执行**任意** guest 代码：基础镜像里的程序、用户后来装的包（`apk add`、`pip` 的原生扩展）、guest 自己的 JIT（V8、JVM、LuaJIT）生成的代码。同时不另起一个引擎：签名的 AOT 翻译、线程化代码（threaded code）和 JIT 是**同一个引擎**的三种来源和执行方式，共用一个 core、一个引擎接口、一个翻译存储，保留今天的全部契约（guest 窗口和分块 delta 表、带 guest 地址的精确故障、安全点上的信号、自修改代码的写监视、跨引擎跨宿主恢复的快照、guest 看到的 CPU 基线、进程内的 fork 和 exec、实例共享的翻译）。

第 7 节的 M1 已做（第 4.10 节是做成的样子，第 7.1 节是它的状态和 M2 要做的），其余是设计。数字来自 `tests/proto/no-jit/` 的原型（不在 `runtime/sources.txt` 里，任何检查都不构建它）。必读的背景：[ARCHITECTURE.md](ARCHITECTURE.md)、[01-engines.md](01-engines.md)、[05-engine.md](05-engine.md)（"AOT 退役"）、[17-persistent-shadow.md](17-persistent-shadow.md)、[27-shared-translations.md](27-shared-translations.md)、[30-persistent-translations.md](30-persistent-translations.md)、[22-single-process.md](22-single-process.md) 第 13–15 节。

## 0. 结论

1. **线程化代码层是引擎的通用能力，不是 iOS 特例。** 选择它的依据是宿主原语"这个宿主能不能生成代码"（`AArch64ShadowHost.allocate_code` 为空），不是"是不是 iOS"。每个宿主都构建它；能 JIT 的宿主默认永远不选它；`--debug engine=threaded` 在 Linux 上打开它，所以它跑在 Linux 的检查里，不会烂掉。JIT 路径上没有任何新增的检查，翻译器的输出逐字节不变（`test_digest`）。
2. **一个翻译存储，三个来源，一个键。** 键是"文件身份 + 映射偏移 + 窗口变体 + CPU 基线（含指令集策略）+ 翻译器指纹"。来源是：本进程或实例里运行时 JIT 的银行、[30-persistent-translations.md](30-persistent-translations.md) 的持久缓存、随 app 签名发布的 AOT 集合（只读）。线程化层解码出来的数组是同一种按同一个键共享的数据。查找只有一条路径。
3. **线程化层的形状：按"指令实例"特化的汇编 gadget，guest 寄存器留在宿主寄存器里，NZCV 留在宿主 NZCV 里，地址计算与翻译器相同（x27 是窗口基址或 delta 表，x28 是线程状态）；长尾指令经 C 语义函数。** 原型的数字说明寄存器住在哪里是第一位的：同一个循环，寄存器在内存里的通用 gadget 每条 guest 指令约 1.6 ns，寄存器在宿主寄存器里的特化 gadget 约 0.29 ns（本机 x86-64 CPU 上，见第 3 节）。
4. **预期的速度**（第 5 节，需在真机上重测）：AOT 覆盖的代码与今天的 JIT 稳态相当（间接调用略慢，没有内联目标点的学习）；线程化层在计算密集的代码上是原生的约 3–8 倍（特化 gadget 命中时）到 15–40 倍（落到通用 gadget 和 C 语义时）；启动和系统调用密集的负载由别的开销主导，差别小得多。iSH 的 ARM64 分支（同一类做法，寄存器在内存里）公布的是 C 计算 1–66 倍、Python 3–31 倍。
5. **第一个里程碑在 Linux 上就能验收**：线程化层跑通 `tests/arch/aarch64` 的 guest 程序，并在引擎层与翻译器逐一比对寄存器、内存和故障（与 `engine_window.c` 同一种做法），qemu-aarch64 的三种 CPU 上都一致。

## 1. 问题和约束

### 1.1 iOS 的规则

| 规则 | 来源 | 对我们的含义 |
| --- | --- | --- |
| 只有代码签名覆盖的页可以执行；普通 app 拿不到 `MAP_JIT`，`com.apple.security.cs.allow-jit` 是 macOS 的 hardened runtime 权限，iOS 上的 `dynamic-codesigning` 不发给第三方 | 平台的代码签名，内核强制 | 不能有代码银行；今天的影子引擎（翻译到可执行内存）在 iOS 上不能运行 |
| 2.5.2："不得下载、安装或执行会引入或改变 app 功能的代码"；教育类 app 有限例外 | App Store Review Guidelines 2.5.2 | 可执行的东西（gadget 库、AOT 翻译）只能来自 app 包本身；后文第 9 节讨论 guest 软件本身 |
| 4.7："retro game console and PC emulator apps can offer to download games" | App Store Review Guidelines 4.7 | 模拟器下载 guest 软件有明文的位置；iSH、UTM SE 都在 App Store 上 |
| 替代浏览器引擎的权限（BrowserEngineKit）带 JIT，但只给欧盟、以浏览为主要用途的 app | developer.apple.com/support/alternative-browser-engines | 不适用于我们 |
| 附加调试器时（`CS_DEBUGGED`）可以 JIT：侧载 + StikDebug 一类工具 | 社区实践 | 不稳定：iOS 26 在有 TXM 的设备上改了规则，现在要靠调试器脚本在断点里替进程改权限，iOS 26.4 据报还会再变；只能是"可选的加速"，不能是基础 |
| 不能 fork、不能建新进程；可用地址空间有限 | 平台 | 已由 22-single-process.md 第 13–15 节的窗口、分块窗口、进程内 fork/exec 解决 |

### 1.2 纯 AOT 为什么不够

把根文件系统提前翻译、签名、随 app 发布，只覆盖发布时已知的文件。下面每一种都在发布之后才出现，而且都是常态：

- 用户装的包：`apk add`、`pip install` 带原生扩展、`cargo build` 出来的程序、`go build` 的产物；
- 包的更新：同一个路径换了内容，旧的翻译不再对应；
- guest 的 JIT：V8、JSC、HotSpot、LuaJIT、PCRE 的 JIT、`.NET`，以及任何写代码再执行的程序（这正是 01-engines.md 里"JIT 改写代码的代价"那一类）。

所以必须有一个不生成宿主代码、能执行任意 guest 代码的层。它的速度决定这些负载的体验，AOT 只是让已知的热代码更快。

### 1.3 必须保留的契约

| 契约 | 今天在哪里 | 线程化层怎样保留（详见第 4 节） |
| --- | --- | --- |
| guest 窗口，含分块的 delta 表 | `arch/window.h`，`AARCH64_WINDOW_*`，x27 | 同一套地址计算：gadget 里的访存与翻译器发出的指令序列相同 |
| 精确故障，带 guest 地址 | `aarch64_shadow_defer_fault`、`aarch64_shadow_fault_address`、`arch/aarch64/access_decode.c` | gadget 先访存、后写回；宿主 PC 落在 gadget 库里时由操作指针求出 guest PC，地址照旧由 `access_decode` 重算 |
| 信号只在安全点投递 | `aarch64_shadow_interrupt`、异步跳板 | gadget 边界就是指令边界；回跳和间接跳转的 gadget 查一个标志 |
| 自修改代码和写监视 | `engine/shadow/watch.c`，IC IVAU 的"信任页" | 同一个 watch：解码过的页设为只读，写故障时丢弃那一页的数组 |
| 快照跨引擎、跨宿主恢复 | `core/snapshot/`，翻译从不进快照 | 数组也从不进快照；线程状态经同一个 `save_context` 成为 `GuestContext` |
| guest 看到的 CPU 基线 | `abi/cpu_model.h`、`arch/aarch64/insn_isa.c` | 解码时查同一张表；基线之外的指令解码成 SIGILL 的 gadget |
| 进程内 fork 和 exec | `core/task/inprocess.c`，`aarch64_shadow_thread_fork`、`_close`、`_rebind` | 数组按区域共享，属于实例；引擎空间的回调不变 |
| 实例共享的翻译 | 27、30 号文档，`ShadowShareArea`（`engine/shadow/share.h`） | 同一个存储、同一个键（第 4.3 节） |

## 2. 调研

### 2.1 iSH 和它的 "asbestos"（github.com/ish-app/ish，GPL-3.0，只读其思路，不抄代码）

读的文件：`asbestos/asbestos.{c,h}`、`asbestos/gen.c`、`asbestos/gadgets-aarch64/{gadgets.h,entry.S,control.S,memory.S}`、`emu/tlb.{c,h}`、`kernel/memory.c`；README 的说明。

- **形状。** 每个 guest 基本块解码成一个 `fiber_block`：一个数组，元素是 gadget 的地址和紧随其后的立即数。每个 gadget 是一小段手写汇编，做完自己的事就 `ldr x8, [_ip], #8; br x8` 跳到下一个（"gret"）。README 说它比 switch 分派快 3–5 倍，"不算 JIT，因为它不生成机器码"。
- **寄存器。** x86 只有 8 个通用寄存器，iSH 把它们全部钉在宿主寄存器里（`eax` 到 `esp` 是 `w20`–`w27`），`_ip`（数组指针）在 `x28`，`_tmp`、`_addr` 是两个暂存，`_cpu`、`_tlb` 各占一个。一条 x86 指令通常拆成几个 gadget（把操作数取进 `_tmp`、对 `_tmp` 做运算、写回），按寄存器特化的 gadget 用汇编宏为每个寄存器生成一份（`.each_reg`），所以表的大小随寄存器数线性增长。
- **标志位是惰性的**：存下结果和操作数（`CPU_res`、`CPU_op1`、`CPU_op2`、`flags_res` 的位），条件跳转时才算。
- **访存经软件 TLB**：页号散列到 1024 项（ARM64 分支是 8192 项），项里是 `data_minus_addr`；读写各一个页号字段，写的那个只在页可写时有值；跨页访问走 C。未命中、跨页、缺页都调 C，失败时把出错的 guest EIP 放好再退出到 C 的循环。
- **块缓存和链接**：按 guest 地址的散列表；每个线程另有 1024 项的直接映射缓存。块结尾的直接跳转在 gadget 数组里留着 guest 地址，调度循环第一次从 A 到 B 时把那个字写成 B 的数组地址（**改的是数据**），并把链接记在 B 的 `jumps_from` 上，失效时还原。`call` 把返回地址和"调用点的数组位置"记进一个按返回地址散列的返回缓存，`ret` 在里面命中就直接接上。每跳一次链接检查一次"被戳了"（`poked`），另外每 1024 个块回调度循环一次。
- **自修改代码**：写经过 TLB 的"可写"项，第一次为某页建可写项时（`mmu_translate` 的写路径）就作废这页的块；作废的块放进 jetsam 列表，等所有线程都回到调度循环（一把读写锁，相当于 RCU 的宽限期）才释放。
- **信号**：只在块之间、调度循环里投递；guest 的故障在 gadget 里被识别（TLB 返回空），不是宿主信号。
- **速度**：iSH 自己只给了 "3–5 倍于 switch"。

**ios-linuxkit / iSH ARM64 分支**（github.com/rcarmo/ios-linuxkit，fork 自 OpenMinis/ish-arm64；读了 `docs/ARCHITECTURE.md`、`docs/NATIVE_AOT_IOS.md`、`asbestos/guest-arm64/gadgets-aarch64/gadgets.h`、`docs/reports/benchmarks/historical/BENCHMARK_PERF.md`）是与我们最接近的先例：AArch64 guest、AArch64 宿主、同样的 asbestos 做法，另有一个**录制后离线编译、链接进 app 的 AOT**，没有译文的代码回落到 gadget。几点要记下：

- 它的 guest 寄存器**放在内存里**（`ldr \host_reg, [_cpu, #(CPU_x0 + idx*8)]`），标志位每次经 `msr nzcv`/`mrs` 进出 `CPU_nzcv`。这正是第 3 节原型里"通用 gadget"那一档。
- 访存仍走软件 TLB（48 位 guest 地址，四级页表）；故障时恢复要靠保存的 guest PC，文档承认有几类"兼容性恢复"会吞掉 Linux 本应投递的故障。
- 它公布的数字（macOS 26.4 / arm64，2026-04 的旧报告，三次的中位数，毫秒级的小用例，精度有限）：C 计算 `int_arith` 6.5 倍、`func_call` 30 倍、`branch` 20 倍、`string` 66 倍、`matrix` 和顺序访存 1–1.5 倍；Python 表内各项 3.3–31 倍（启动 3.3、`fib(30)` 12.8、`sum` 18.5、`json` 31 倍）；shell 管道 3–42 倍；Go 启动 2.5–3.1 倍；Node 启动 9.4 倍（且强制 `--jitless`）。它的总表写的是"C 1–66x，Python 3.8–169x"。
- 它为了兼容在 guest 的环境里塞了 `GODEBUG=asyncpreemptoff=1`、`--jitless` 等，这正是 AGENTS.md 说的"为一个程序打补丁"，我们不这样做：线程化层要做到精确的安全点（第 4.4.6 节），guest 的 JIT 照常写代码、照常执行。

### 2.2 其他做法

| 做法 | 要点 | 对我们 |
| --- | --- | --- |
| **QEMU TCI**（`tcg/tci.c`，UTM SE 在 iOS 上用它） | 把 TCG 的中间码当字节码解释，每条 TCG 操作一次 switch 分派，寄存器在内存里 | 通用但慢：一条 guest 指令展开成多条 TCG 操作，每条都分派。UTM SE 的用户报告是原生的百分之几。说明"中间表示的解释器"一层不够快，要按 guest 指令（或更大的单位）分派 |
| **wasm3 的 M3**（github.com/wasm3/wasm3，`docs/Interpreter.md`） | 每个操作是一个 C 函数，以尾调用接下一个；操作数栈顶 `r0`、`fp0` 和 `pc`、`sp`、`mem` 作为函数参数传，于是一直在参数寄存器里；为"寄存器/栈槽/立即数"的每种组合各编一个操作 | 证明 C 加尾调用就能得到接近手写汇编的分派（原型的 `threaded` 就是这种）；"参数即寄存器"是原型 `pinned-c` 的做法。限制：参数寄存器只有 6–8 个 |
| **LuaJIT 的解释器**（`src/vm_arm64.dasc`） | 手写汇编；`BASE`、`PC`、`DISPATCH`、`KBASE` 等钉在固定的宿主寄存器里；每条字节码的处理末尾就取下一条、算出下一条的处理地址（分派与本条的工作交叠，硬件预测每个处理末尾自己的 `br`） | 这就是我们 gadget 末尾的 `ldr x26, [x25], #8; br x26`：每个 gadget 自己的间接跳转，预测器按 gadget 区分；LuaJIT 是"不生成代码时能达到的上限"的标杆 |
| **copy-and-patch**（Xu、Kjolstad，OOPSLA 2021；CPython 3.13 的 JIT） | 编译期生成带空洞的机器码模板，运行时复制并填空洞 | **不适用**：复制出来的仍是要执行的新代码，必须写进可执行内存，正是 iOS 不允许的。它省的是生成代码的时间，不是生成代码这件事 |
| **超指令、块链接**（Ertl、Gregg 等关于 threaded code 的工作；iSH 的链接） | 把常见的指令序列做成一个 gadget，省分派；块与块之间直接把指针接上，省调度循环 | 都只改数据，iOS 允许。原型量了两者（第 3 节） |
| **Apple 的 W^X** | macOS 的 `MAP_JIT` 加 `pthread_jit_write_protect_np`；iOS 第三方没有；调试器附加时内核放宽 | 宿主原语分成"能生成代码"和"不能"两类，第 4.1 节 |

## 3. 原型和数字

`tests/proto/no-jit/`：`kernels.c`（五个计算核）、`interp.c`（一个 AArch64 解释器的五种形式，共用一个解码器）、`pinned.c` 和 `pinned_aarch64.S`（寄存器钉在宿主寄存器里的上限实验）、`build.sh`。

- guest 是 `kernels.c` 由 zig 编成 aarch64 的一段 `.text`（无 SIMD、无 libc、无重定位），解释器把它装在 guest 地址 0x10000；guest 内存是**线性窗口**：guest 地址 g 在宿主 `base + g`，每次访存都加 `base`（gadget 的一个参数，即一个寄存器，同翻译器的 x27）。
- 五个核：`loop`（ALU 紧循环）、`fib`（递归调用和返回）、`hash`（FNV-1a，字节读、异或、乘）、`copy`（字的读写循环）、`sort`（填随机数、快排、校验）。
- 五种引擎：`switch` 每条指令取、解码、执行（朴素解释器）；`predecoded` 每块解码一次成 32 字节的操作数组，循环里按种类 switch；`threaded` 同样的数组，每个操作带它的 gadget（C 函数），以 `musttail` 尾调用下一个；`fused` 再把"SUBS/CMP 加 B.cond"合成一个 gadget；`nochain` 是 `threaded` 但块之间不链接，每块回调度循环。标志位惰性（存操作数，读条件时才算，同 iSH 和 QEMU）。直接跳转经数组里的指针链接，间接跳转和返回查每线程 1024 项的表；每次走链接都检查一次"要安全点"的标志。翻译时间算在计时里（每轮冷缓存）。
- `pinned`：`loop` 的内层循环（6 条指令），gadget 按这些指令的确切寄存器特化。`pinned-c` 把 guest 寄存器作为尾调用的参数（于是在参数寄存器里）；`pinned-asm` 是 AArch64 汇编，guest 的 x0、x8–x11 就在宿主的 x0、x8–x11，标志在宿主 NZCV 里（CMP 的 gadget 设、B.NE 的 gadget 读，分派不碰它），分派是 `ldr x26, [x25], #8; br x26`。

两种测法，**都只给比例或每条 guest 指令的纳秒，不是 Apple 设备上的结果**：

1. aarch64 的解释器在 qemu-aarch64 8.2 下跑，"原生"是同一段 guest 代码直接调用（同样的指令）。qemu 把每条宿主指令再翻译一遍，间接跳转在 qemu 里尤其贵（每次查 qemu 自己的表），而线程化代码每条 guest 指令都有一次间接跳转，所以 qemu 下的比例**高估**线程化代码的代价，且不同引擎被高估的程度不同。
2. 同一份 `interp.c` 编成 x86-64，在本机（Intel Xeon @ 2.10GHz，4 核虚拟机）上直接跑，解释的仍是那段 aarch64 guest 代码。这测的是真实乱序核上的分派和操作的代价；"原生"是 `kernels.c` 编成 x86-64 的代码，不是同一串指令（`loop`、`copy` 被 x86 编译器做得特别紧），所以这一组看**每条 guest 指令的纳秒**，不看对原生的倍数。

### 3.1 qemu-aarch64 下（倍数是对同一段 guest 代码原生执行；每项三轮取最好）

| 核 | guest 指令 | switch | predecoded | threaded | fused | nochain |
| --- | --- | --- | --- | --- | --- | --- |
| loop | 1800 万 | 160× | 69× | 41× | 42× | 64× |
| fib | 130 万 | 94× | 34× | 22× | 28–31× | 41× |
| hash | 393 万 | 117× | 45× | 31× | 30× | 46× |
| copy | 262 万 | 114× | 47× | 32× | 28× | 44× |
| sort | 1096 万 | 77× | 37× | 19× | 15× | 43× |

同一循环钉住寄存器（`pinned.c`，qemu 下）：`pinned-c` 16×，`pinned-asm` 16–21×；同一循环的 `threaded` 41×。

### 3.2 本机 x86-64 CPU 上（每条 guest 指令的纳秒；三轮取最好）

| 核 | switch | predecoded | threaded | fused | nochain |
| --- | --- | --- | --- | --- | --- |
| loop | 4.96 | 2.35 | 1.56 | 1.56 | 1.89 |
| fib | 6.71 | 2.49 | 1.33 | 1.73 | 2.68 |
| hash | 9.29 | 2.43 | 1.08 | 1.13 | 1.64 |
| copy | 7.50 | 2.32 | 1.69 | 1.75 | 2.62 |
| sort | 10.09 | 3.50 | 2.33 | 1.95 | 2.29 |

同一循环钉住寄存器：`pinned-c` **0.29 ns**，`threaded` 1.56 ns。

### 3.3 读法

- **先解码一次再执行**是第一个数量级：switch 到 predecoded 2–4 倍。
- **尾调用的线程化代码**再快 1.4–2.3 倍（与 iSH 的"比 switch 快 3–5 倍"一致：switch 到 threaded 是 3–9 倍）。
- **块链接**值 1.2–2.3 倍（`nochain` 对 `threaded`；本机上的 `sort` 例外，没有差别）；`fib` 最明显：返回经每线程的表直接接上。
- **超指令（CMP+B.cond）在惰性标志的通用 gadget 上收益小且不稳定**（`fib` 慢 30%，`sort` 快 16–20%，其余在噪声内）：比较和跳转各自本来就便宜，省下的分派被特化 gadget 的数量和代码布局抵消。超指令要选对：省分派之外还要省掉别的东西（标志的物化、寄存器的读写）才值得。
- **寄存器住在哪里是最大的一项**：同一循环，寄存器在内存里的通用 gadget 1.56 ns/条，钉在宿主寄存器里的特化 gadget 0.29 ns/条（约 0.6 个 2.1 GHz 标称周期，分派和工作几乎完全交叠）。所以第 4 节的设计把"guest 寄存器留在宿主寄存器里"放在第一位。
- **内存占用**：原型每个操作 32 字节，加块头，解码的数组约是 guest 代码的 10–12 倍（`sort` 564 字节的 guest 代码 5.9 KB）。第 4.4.9 节的设计降到约 3–4 倍。

**必须在真机上重测的**：全部绝对时间；Apple 核的间接跳转预测（每个 gadget 末尾自己的 `br`，Apple 的 BTB 很大，预计比本机更好）；同时取多个 taken branch 的能力（决定一条 guest 指令一个 gadget 的上限）；icache 和 iTLB 在 gadget 库有几 MB 时的行为；`pinned-asm` 与 `pinned-c` 的差别（qemu 下 asm 反而慢，是 qemu 对 `br` 的代价，不是硬件）。

## 4. 设计

### 4.1 选择依据是宿主能力，不是平台

| 宿主原语（`AArch64ShadowHost`，x86 同理） | 能生成代码的宿主 | 不能生成代码的宿主 |
| --- | --- | --- |
| `allocate_code`、`code_write_begin/end`、`flush_code`、`patch_code` | 有（今天的样子） | **为空** |
| `protect_page`（写监视） | 有 | 有（iOS 允许把数据页在读写和只读之间切换） |
| 故障上报、`interrupt`（踢线程） | 有 | 有 |
| `aot_set`（新）：只读的签名翻译集合，在 app 的代码段里 | 可选 | 可选（iOS 上通常有） |

- **选择只在一处**：引擎建空间时看 `allocate_code` 是否为空。为空：运行时不翻译，没有 AOT 条目的代码交给线程化层。不为空：今天的 JIT，线程化层不出现。没有"是不是 iOS"的判断，也没有编译期开关。
- **每个宿主都构建线程化层**（它在 `engine/` 和 `arch/` 里，与宿主无关）。能 JIT 的宿主默认永远不选它。
- **测试和调试的开关**（31-cli.md 的 `--debug`，在引擎的注册表里登记）：
  - `--debug engine=threaded`：当作不能生成代码的宿主运行：有 AOT 条目就用，没有就线程化层，运行时不 JIT。这是 iOS 的行为，在 Linux、macOS、Windows 上都能复现。
  - `--debug engine=threaded-only`：连 AOT 和共享存储里的翻译也不用，全部线程化。用于比对。
  - `--debug engine=jit`（默认，能生成代码的宿主上）。
- **JIT 路径零代价**：翻译器的输出不变（`test_digest` 固定）；快路径（翻译代码、银行头、`shadow_entry.S`）不改；引擎只在未命中路径上多一次"这个区域有没有线程化的数组"的判断，而在能 JIT 的宿主上这个分支永远不走（`allocate_code` 非空，数组从不建）。
- **不会烂掉**：它进 Linux 的检查（第 7 节的 M1、M2）：`tests/arch/aarch64` 的 guest 程序和引擎层的差分测试在 qemu-aarch64 下跑；`tests/linux` 的 shadow 部分在 aarch64 的 Linux worker 有了以后加一遍 `--debug engine=threaded`。
- **白送的用途**：
  - **翻译器的正确性预言机**：两份独立的执行（翻译器的改写对线程化层的 gadget 和 C 语义），按 `guest_window.c` 的做法逐条比对寄存器、内存和故障。窗口改写、虚拟寄存器、LSE 模拟这些翻译器最容易错的地方，线程化层是另一种写法。
  - **调试模式**：线程化层知道每个操作的 guest PC，所以单步、指令级跟踪（`--trace` 的指令版）、按 guest 地址的数据观察点（在访存 gadget 里比较，不需要页保护）、确定性的重放都便宜。
  - **禁止运行时可写可执行内存的宿主和策略**：macOS 上不带 `allow-jit` 的 hardened runtime；Windows 的 ACG（`PROCESS_MITIGATION_DYNAMIC_CODE_POLICY`）；Linux 上 SELinux 拒绝 `execmem`、PaX MPROTECT；任何要求"进程里没有可写过的可执行页"的安全策略。这些宿主上 `allocate_code` 失败，引擎就照 iOS 运行，而不是退出。

**每层的分工**：

| 层 | 负责 |
| --- | --- |
| host（`host/<os>/`） | 能否分配可执行内存（`allocate_code` 或空）；写监视的页保护；故障上报和踢线程；AOT 集合在哪里（iOS：app 包里的一个 framework 的代码段；其他宿主：没有，或测试用的文件映射成只读可执行） |
| engine 骨架（`engine/shadow/`） | 一个翻译存储（第 4.3 节）：键、三个来源、查找、采用、链接、失效、回收；层的选择；线程化数组的建立和缓存；安全点、故障的分类 |
| arch（`arch/aarch64/`） | 解码器（与翻译器共用）；翻译器后端（今天的）；线程化后端（新：解码结果到 gadget 数组）；gadget 库（汇编，由表生成）；C 语义函数（长尾） |
| core | 不变。它只看到 `GuestContext`、故障、系统调用，不知道执行它们的是哪一层 |
| worker | 不变，只多填一个 `aot_set` |

### 4.2 三层和它们之间的切换

```
guest PC ──查找（一条路径）──┬─ 存储里有翻译（AOT 签名 / 持久缓存 / 本实例 JIT）→ 跳进翻译代码
                            ├─ 能 JIT → 翻译，发布进存储 → 跳进去
                            └─ 不能 JIT → 线程化数组（存储里有就采用，没有就解码、发布）→ 进入线程化层
```

- **一个 guest PC 在一个进程里同时只有一种执行方式**，由查找决定，顺序是固定的：翻译优先于数组。区域的 AOT 条目被采用后，那一页不再建数组；反过来，没有 AOT 的页在不能 JIT 的宿主上永远是数组。
- **AOT 到线程化层**：AOT 代码里离开本页的直接跳转是查找的桩（`ahead_of_time` 的翻译本来就这样），间接跳转是内联查找。查到的目标没有翻译时走 `FN_BANK_MISS` 进引擎，引擎返回的不是翻译代码的地址，而是银行头里一个签名的**线程化入口跳板**，跳板从线程状态取引擎放好的数组位置、存好 guest 的 x25（第 4.4.2 节），开始分派。这样每次从 AOT 代码到线程化的页都要经一次引擎（保存寄存器、C 的查找）。能否省掉要另做原型：给线程化的页建一个页记录，`shadow_base` 指向一个签名的、每页共用的 thunk 数组（每个 guest 字一个 thunk，thunk 由自己的地址算出下标，再由线程状态里的数组表找到操作位置），内联查找照常算出 `shadow_base + 偏移` 就进了线程化层；页记录是数据，翻译代码不用改。先量第一种做法里切换的频率，再决定。
- **线程化层到 AOT**：分支 gadget 的目标若有翻译，链接直接指向一个"进入翻译代码"的 gadget：它从状态里恢复 guest 的 x25，`br` 到翻译代码。因为两层的寄存器约定相同（第 4.4.2 节），切换只有一个寄存器的进出。
- **层之间的切换都在 guest 指令边界上**，guest 的全部寄存器在约定的位置，所以快照、信号、故障不需要知道线程在哪一层：引擎的 `save_context` 看线程状态里的一个字段（当前层）决定 x25 在宿主寄存器还是在状态里，其余完全相同。
- **升级（能 JIT 的宿主上调试用）**：`--debug engine=threaded` 下可以打开"热块计数"：数组的回跳 gadget 计数，过阈值的块记进 profile（第 5.3 节），不在本进程里升级成 JIT（那是能 JIT 时的事，引擎直接 JIT 就好）。

### 4.3 一个翻译存储，三个来源

27 号文档的实例共享翻译、30 号文档的持久缓存、正在进行的"一个宿主进程的每个引擎空间经共享银行的视图共享翻译"（位置无关的 x86-64 翻译，提交 `4e4fb90`、`32e2b5b`）已经把存储做成了"按键采用、按索引查找、直接跳转经数据链接"的形状。AOT 和线程化数组都接进这个存储，不另建：

**键**（与来源无关，一种）：

| 部分 | 内容 |
| --- | --- |
| 文件身份 | 宿主文件：dev、ino、大小、mtime、ctime（30 号文档第 3.2 节，加 26-shared-images.md 的稳定期规则）；镜像里的文件：镜像构建时记下的内容摘要（imagefs 的快照身份派生出的每文件身份，30 号文档第 3.2 节留下的口子）。一个联合类型，两种都能持久，比较时种类不同就不等 |
| 映射偏移 | 区域的 origin（guest 起点减文件偏移）和范围，27 号文档第 9 节第 1 条 |
| 窗口变体 | 无窗口、线性、线性 4G、分块加 `window_shift`（翻译出的代码与这些有关） |
| CPU 基线 | 具名基线和指令集策略的散列（`guest_isa_policy_hash`；MRS 读 ID 寄存器的值被编进翻译） |
| 翻译器指纹 | 翻译器选项、表的布局、构建身份（30 号文档第 3.3 节）；对线程化数组是 gadget 库的身份 |

**三个来源，一条查找路径**：

| 来源 | 内容 | 可写 | 生命周期 |
| --- | --- | --- | --- |
| 运行时（JIT 银行，或线程化数组） | 本实例运行时翻译或解码的 | 是（链接、学习） | 实例 |
| 持久缓存（30 号文档） | 上次实例存下的 | 载入后同上 | 磁盘上，按程序分文件 |
| 签名的 AOT 集合 | 随 app 构建、签名、发布的翻译代码，加它的索引（数据） | **代码只读**；链接写在数据里 | app 版本 |

查找：进程加入一个区域时（`mapped_code`，或映像区域），按键在存储的索引里查；索引的项说明"代码在哪个来源的哪个位置、多长、单元格偏移"。AOT 集合的索引在 app 启动时（或第一次用到时）并进实例的索引，项带"只读来源"的标志。之后的采用、按页反查、失效、退出共享与今天一样。

**翻译器也是键的一部分**（[39-aot.md](39-aot.md) 第 2 节）：指纹的 `arch` 四个字节是翻译器的种类、guest 架构和目标架构，影子翻译器的值就是原来的引擎号，所以已有的映像和缓存不变；IR → wasm 的 AOT 集合用同一个索引格式，代码是单独的 wasm 模块（39 第 3 节）。

**线程化数组是同一种数据**：它的项也按上面的键（指纹换成 gadget 库的身份），内容是数组而不是代码。在 iOS 上实例只有一个宿主进程（进程内 fork），所以"共享"就是同一块内存；在 Linux 的测试里，多宿主进程的实例可以把数组放进共享区（同 27 号文档的共享银行），但这不是第一步要做的。

**aarch64 一侧缺什么**（今天只有 x86-64 有共享存储）：

1. `AArch64TranslateRequest.ahead_of_time` 已经有：不写内联目标点；离开本页的直接跳转走查找的桩，并报告出口（`AArch64DirectExit`），由布局的人用 `aarch64_link_direct_exit` 链接。只在同一区域内链接（27 号文档第 9 节第 1 条）在 aarch64 上的执行者是 AOT 构建工具（`aarch64_aot_build`，M5，27 号文档第 16 节）。
2. **位置无关**：窗口模式下 aarch64 的翻译只含 guest 地址（`mov` 的立即数）、到银行头的 `B`（相对）和 `ADR`（相对），宿主地址只在非窗口的低 4 GiB 重定向里出现（`redirect_low_window` 的 `gaddr + fixed_bias`）。iOS 一定用窗口，所以 AOT 的翻译是位置无关的，条件是：银行头相对代码的距离在构建时固定（AOT 集合自带一个签名的银行头），以及代码的 8 字节对齐（`shadow_emit.c` 按 `shadow_base & 7` 补 NOP）与运行时一致。已有测试（`tests/arch/aarch64/test_position_independent.c`，27 号文档第 15 节）：随机单元在三个相距很远的 bank 的同一偏移翻译，所有窗口模式和 `ahead_of_time` 都逐字节相同。
3. **页记录**：内联查找读的是 `AArch64ShadowPage`（偏移表、代次），它是数据，AOT 集合把每页的紧凑偏移表作为数据一起发布，采用时建页记录指向签名代码。
4. **共享存储本身**：已做（M4 的前两项）。x86-64 的索引、区域和资格提成了与架构无关的一层（`engine/shadow/share.{h,c}`、`share_records.c`、`share_cache.{h,c}`，27 号文档第 14 节），aarch64 引擎经它加入实例共享（第 15 节）。查找经 `shadow_share_adopt`、`shadow_share_locate`，结果带"代码在本引擎的哪里"和 `fixed`（只读来源），只读的 AOT 来源接在这两个函数里，调用者不变。

**一个包更新改了文件**：新文件是可写层上的新文件（或同一路径换了内容），身份变了（ctime、ino，或镜像的内容摘要），旧的 AOT 项对不上，永远不会被采用；新文件走 JIT 或线程化层。不需要扫描、不需要哈希文件内容。同一个文件被就地写（`write(2)`）时，已映射的区域被"污染"，退出共享（27 号文档第 5 节），与今天相同。

### 4.4 线程化层本身

#### 4.4.1 粒度：按"指令实例"特化的 gadget，加长尾的 C 语义

三种可选：

| 粒度 | 每条 guest 指令的分派 | gadget 数 | 结论 |
| --- | --- | --- | --- |
| 每条指令一个通用 gadget，寄存器号是操作数 | 1 次，但寄存器在内存里，每个操作数一次依赖的读 | 每种形式一个，几百个 | 原型的 `threaded`：约 1.1–2.3 ns/条。作为**长尾**的做法（C 语义） |
| iSH 式：拆成"取操作数、运算、写回"的微 gadget，每个按一个寄存器特化 | 2–3 次 | 线性于寄存器数 | 分派多；AArch64 有 31 个寄存器、三操作数，拆了反而亏 |
| **每条指令实例一个 gadget**：gadget 就是那条 guest 指令本身（同样的寄存器），后面接分派；立即数放不进指令的从数组里取 | 1 次，零解码 | 两个寄存器字段的形式 28² = 784 个变体；三个的 28³ ≈ 2.2 万 | 原型的 `pinned`：0.29 ns/条。**主要的做法** |

做法：

- **gadget 库由表生成**（构建期的脚本，与 `insn_isa.c` 同一种表驱动）：两个寄存器字段的形式（`MOV`、`ADD/SUB` 立即数、`CMP` 寄存器和立即数、`LDR/STR [Xn, #imm]` 各种宽度和寻址、`CBZ/CBNZ`、`TBZ/TBNZ`、`UBFM`、`SXTW` 等）**全部**枚举；三个寄存器字段的形式只枚举最常见的十几种（`ADD/SUB/AND/ORR/EOR` 寄存器、`LDR [Xn, Xm, LSL #s]`、`CSEL`、`MADD` 的 `MUL` 别名），由第 5.3 节的 profile 选；四个寄存器字段的（`MADD` 一般形式、`LDP` 的部分组合）只枚举 profile 里出现的。立即数：指令里能放下的（加减的 12 位、移位量、条件）就编进 gadget 里——这又是一个维度，所以只对少数取值特化（`#0`、`#1`、`#8`、`#16` 这类），其余从数组里读进 x26 再用寄存器形式。
- **不在库里的指令**走通用 gadget：保存全部 guest 寄存器到线程状态（与今天的陷入跳板同一段代码），调 C 的语义函数（原型 `interp.c` 的那套语义，按 `GuestContext` 操作），恢复。几十个周期，只给罕见的指令。SVE、SME 照基线禁止。
- **大小估计**：每个 gadget 是 1 条 guest 指令、0–2 条取立即数或窗口地址计算、2 条分派，16–32 字节。两寄存器形式约 150 种 × 784 ≈ 12 万个，约 3 MB；三寄存器的 15 种 × 2.2 万 ≈ 33 万个，约 8 MB；SIMD 的常用形式（`LDR/STR Q`、`LD1/ST1`、`DUP`、`CMEQ`、`EOR/ORR/AND .16b`、`UMAXV`、`ADDV`，libc 的 `memcpy`、`strlen`、`memchr` 用的）两寄存器全枚举（32² 个），三寄存器按 profile。合计在 10–20 MB 的签名代码，app 能接受。被执行的只是 profile 里那些，icache 的热集与 guest 自己的热代码同量级——要在真机上量（第 6 节）。

#### 4.4.2 寄存器：与翻译器同一个约定，多虚拟一个

翻译器的约定（`shadow_abi.h`）：guest 的寄存器在宿主的同名寄存器里，x18、x26、x27、x28 是虚拟的（在 `AArch64ThreadState` 里），x26 是暂存，x27 是窗口基址或 delta 表，x28 是线程状态，SP 是 guest 栈的宿主地址。线程化层沿用，只多一个：**x25 是数组指针**（操作流的位置），guest 的 x25 也虚拟化。

- 于是 gadget 里的 guest 指令照原样写（`add x1, x2, x3`），NZCV 就在宿主 NZCV 里（分派的 `ldr`、`br` 不碰标志），浮点和向量寄存器 v0–v31、FPCR、FPSR 也都是 guest 的。不需要惰性标志，也不需要物化：`CMP` 的 gadget 就是 `cmp`，`B.cond` 的 gadget 就是 `b.cond`。
- 读写虚拟寄存器（x18、x25–x28）的指令用另一组 gadget，像翻译器的 `emit_vreg_prologue` 那样借 x26 经状态读写；它们是两寄存器形式之外的一个维度，变体数小。
- SP：guest 的 SP 就在宿主 SP（窗口约定），gadget 不用栈；调 C 时先切到分发栈，同翻译器的跳板。
- 代价：guest 的 x25 每次用到多一次状态的读写。编译器把 x25 当被调用者保存的寄存器，只在寄存器压力大的函数里用。要在 profile 里量（第 6 节）。

#### 4.4.3 分派

- 操作流的元素：8 字节的 gadget 地址，后面跟这个 gadget 需要的立即数（0–2 个 8 字节字）。gadget 末尾 `ldr x26, [x25], #8; br x26`（有立即数时先 `ldr` 它们，用前变址跳过）。每个 gadget 有自己的 `br`，硬件按 gadget 预测，同 LuaJIT。
- **块链接**：直接跳转 gadget 后面跟目标的数组地址（或 0）；为 0 时回引擎，引擎找到目标后用一次对齐的 8 字节写把它填上（数据，不是代码；同 iSH，也同 `aarch64_link_direct_exit` 对 AOT 出口做的）。只在同一区域内链接（共享的数组也一样，27 号文档第 9 节第 1 条）。
- **返回**：`BL` 的 gadget 把（guest 返回地址，返回处在数组里的位置）压进线程状态的返回栈——就是翻译器的 `FN_RET_STACK`，同一个环、同一个"死项"规则；`RET` 的 gadget 比对栈顶，命中就接着分派，否则查每线程的跳转表（原型的 `jc`），再不中回引擎。
- **间接跳转**：查同一张每线程表，项是（guest PC，数组位置）；同翻译器的内联查找一样，表只是缓存。

#### 4.4.4 访存：与翻译器同一套地址计算

gadget 里的访存指令就是翻译器在同一窗口模式下发出的那几条：

- 线性窗口：`ldr x1, [x27, x2]`（`[Xn]` 的形式不多指令），带偏移的多一条 `add x26, x2, #imm`；4G 窗口用 `[x27, wN, uxtw]`。
- 分块窗口：`ubfx x26, xN, #shift, #bits; ldr x26, [x27, x26, lsl #3]; add x26, x26, xN` 再访问。
- 写回放在访问之后；访问出错时基址寄存器没变。
- 这些序列已经在 `shadow_emit.c` 的 "Guest windows" 一节里，而且有 `test_window.c` 逐条固定。gadget 库的生成脚本**调用翻译器自己的发射函数**来生成每个访存 gadget 的正文（构建期在宿主上运行翻译器，把输出写成 `.S`），所以两层的地址计算不是"相同的设计"，而是同一段代码的输出。故障、快照里的地址因此一致。
- 没有软件 TLB：窗口让宿主的 MMU 做 iSH 用软件做的事（权限、缺页、映射变化），这是我们比 iSH 快的一个主要原因，也是故障精确的原因。

#### 4.4.5 SIMD、浮点、原子和独占

- SIMD 和浮点：常用形式是实例 gadget（上文），寄存器原样；其余走 C 语义（保存 v0–v31，同陷入跳板）。
- LSE 原子指令（`LDADD`、`CAS`、`SWP` 等）是普通的实例 gadget（宿主都有 LSE：所有 iOS 支持的设备都是 ARMv8.1 以上）；地址按窗口计算。
- **独占（`LDXR`/`STXR`）不能拆成两个 gadget 之间夹着分派**：ARM 架构只在 `LDXR` 和 `STXR` 之间没有别的显式访存时保证前进，而分派的 `ldr x26, [x25]` 就是一次访存，可能让每次 `STXR` 都失败（活锁）。做法与 QEMU 相同：`LDXR` 的 gadget 记下地址和读到的值（线程状态里），`STXR` 的 gadget 用 `CASAL` 比较并交换，成功返回 0。ABA 的差别与 QEMU 一样被接受（guest 的锁和引用计数都不依赖它）。`LDAXR`/`STLXR`、成对的 `LDXP`/`STXP`（用 `CASPAL`）同理。翻译器在没有 LSE 的宿主上反过来把 LSE 模拟成 LL/SC，这里是同一张等价表的另一个方向，放在 `arch/aarch64/` 一处。

#### 4.4.6 精确故障和信号

- **故障**：宿主报告的 PC 在 gadget 库里（库的地址范围已知）。gadget 的访存是它的第一个有副作用的动作，所以此时 guest 的寄存器正是这条指令之前的值，都在约定的位置。x25 指向这条指令的操作之后，引擎由块的"操作位置到 guest PC"表（紧凑的字节表，同翻译器的偏移表）求出 guest PC；地址照旧：在窗口里直接换算，否则 `access_decode` 按 guest 指令和寄存器重算（`aarch64_shadow_fault_address`，一行不改）。之后走 `aarch64_shadow_defer_fault` 的延迟路径，与翻译代码完全相同。
- **信号和安全点**：别的线程踢它时，宿主的处理函数看 PC：在某个 gadget 的第一条指令上（gadget 入口集合是库的一张表），就是一个精确的指令边界，引到异步跳板（`aarch64_shadow_interrupt` 的线程化版本）；否则在线程状态里置"要安全点"，回跳的链接 gadget 和间接跳转的 gadget 检查它（一条 `ldr` 加 `cbnz`，原型的数字已经含这个检查），任何不终止的循环都至少经过一个回跳或间接跳转。没有"每 N 个块回一次调度循环"（iSH 有），因为踢是精确的。
- **guest 的 JIT 需要的精确异步信号**（Go 的抢占、JSC 和 V8 的 GC 停顿）因此照常工作，不需要 `asyncpreemptoff`。

#### 4.4.7 自修改代码

- 数组从一页 guest 代码解码出来时，那一页按今天的规则进写监视（`engine/shadow/watch.c`：可写页设只读、写故障时丢弃、或"信任页"由 guest 的 `IC IVAU` 告诉引擎）。
- 丢弃一页的数组：把指向它的链接清零（链接记录同翻译器的回填日志），把每线程跳转表和返回栈里指向它的项作废（返回栈的"死项"、跳转表的代次），数组本身放进待回收列表，等所有线程越过一个纪元（`collect_banks` 的同一个纪元机制，也是 iSH 的 jetsam）再释放。
- 正在执行旧数组的线程会把旧块执行完：AArch64 要求改代码的线程 `IC IVAU`、`DSB`，执行的线程 `ISB`，才保证看到新代码，所以"执行到块尾或下一次查找"满足架构的语义（与翻译器的代次加 `isb` 是同一个保证）。

#### 4.4.8 CPU 基线

解码时对每条指令查 `aarch64_isa_requirement`（`arch/aarch64/insn_isa.c`）和 `AArch64TranslateRequest.isa` 的同一个策略：执行、旧形式（提示空间的 PAC、BTI 当 NOP）、模拟、禁止（SIGILL 的 gadget，`ILL_ILLOPN`，PC 和寄存器是这条指令之前的）。MRS 读 ID 寄存器解码成"把模型的值放进寄存器"的 gadget。实例 gadget 里原样执行的指令都是基线允许的，所以快照搬到另一台设备（或从 Mac 搬到 iPhone）时 guest 看到的 CPU 不变。

#### 4.4.9 内存占用和缓存

- 每条 guest 指令：8 字节的 gadget 地址，加平均约 2–4 字节的立即数，加块头和 PC 表（每条约 1 字节）：约 3–4 倍于 guest 代码（原型的 32 字节操作是 10–12 倍）。翻译器的输出约是 guest 代码的 2–4 倍，同一量级。
- 数组里的 gadget 地址是绝对地址。持久化（30 号文档的文件）时存相对 gadget 库的偏移，载入时加上本次启动的 ASLR 偏移（同 dyld 的 rebase）；块内、区域内的链接存数组的相对位置。
- 数组按第 4.3 节的键进共享存储：一个实例里所有 guest 进程用同一份（iOS 上本来就是一个宿主进程）；30 号文档的持久缓存按同样的规则存它们。

### 4.5 一个前端，两个后端

`shadow_emit.c` 今天的结构是"逐条解码 guest 指令，按类别发出宿主代码"，大部分指令原样复制，只有访存（窗口）、分支、虚拟寄存器、系统指令被改写。线程化后端可以复用：

| `shadow_emit.c` 里的 | 线程化后端怎样用 |
| --- | --- |
| 指令分类（分支、访存、虚拟寄存器的用法 `RegPlan`、系统指令） | 同一个分类决定用哪个 gadget |
| `insn_isa.c` 的基线检查、MRS 的 ID 寄存器值 | 原样 |
| 窗口的访存序列（"Guest windows" 一节） | 构建期生成访存 gadget 的正文（第 4.4.4 节） |
| LSE 与 LL/SC 的等价 | 反方向用于独占（第 4.4.5 节） |
| 偏移表（`AArch64OffsetMap`）、`aarch64_shadow_guest_pc_exact` | 同一种"位置到 guest PC"的表 |
| 页内直接分支、跨页出口（`AArch64DirectExit`） | 块链接的位置 |
| 返回栈的约定（`FN_RET_STACK`） | 同一个环 |

所以拆分是：`arch/aarch64/` 里一个解码和分类的前端（从 `shadow_emit.c` 里拆出，它今天就是逐条做的），两个后端：发出宿主代码的（今天的，输出逐字节不变），发出操作流的（新）。前端的拆分是只搬不改的一步，用 `test_digest` 验证。

### 4.6 x86-64 guest 在 AArch64 宿主上（没有 Rosetta）

iOS 上没有 Rosetta；macOS 上不想依赖 Rosetta 时也一样。今天的 x86-64 翻译器只发出 x86-64 宿主代码，所以：

- **线程化层**：前端是 `arch/x86_64/decode.c`（已有，已经与发射器分开）和 `compat.c` 的降级；后端发出 AArch64 的 gadget 数组，gadget 实现 x86 的语义（iSH 的做法）。16 个 GPR 钉在宿主寄存器里（x0–x15 对 rax–r15），x86 的标志：ZF、SF、CF、OF 尽量用宿主 NZCV（减法的 CF 要取反），PF、AF 惰性；SSE 用 NEON gadget；x87 走 C（80 位浮点用软件）。实例特化的变体数更小（16 个寄存器，两操作数），但每条 x86 指令常要拆成几个 gadget（内存操作数、标志）。速度参考 iSH 的 x86：C 计算 14–208 倍（第 2.1 节的旧报告），我们的窗口代替软件 TLB 会好一些。
- **内存序**：x86 是 TSO，AArch64 不是；iOS 不给普通 app 打开 TSO 模式（Apple 只给 Rosetta）。多线程的 guest 要求每个 guest 读是 `LDAPR`/`LDAR`、每个写是 `STLR`，代价可观；单线程时用普通访存（引擎知道进程有几个线程，切换时丢掉数组重建，同 x86 引擎今天的"是否多线程"标志）。
- **AOT**：需要一个 x86-64 到 AArch64 的翻译器，不存在，是单独的大项目。本文不计划它。
- **CPU 基线**：推荐 `x86-64-v2`（AVX2 要拆成两半 NEON，贵）；基线机制不变。

### 4.7 尽可能快

按收益排：

1. **guest 寄存器和标志留在宿主里**（第 4.4.2 节）。原型：5 倍（1.56 → 0.29 ns/条）。
2. **先解码、块缓存、块链接**（原型：switch 到 threaded 3–9 倍，链接 1.2–2 倍）。
3. **AOT 覆盖热代码**：基础镜像（busybox、musl、python、node 的主体）的热路径在构建期翻译、签名。用的是录制的 profile（第 5.3 节），不是整镜像翻译（05-engine.md"AOT 退役"：整镜像翻译的块是实际执行的 10–30 倍）。
4. **按 profile 选的超指令**：只做省掉分派之外还省东西的组合：`CMP`+`B.cond` 在宿主标志下本来就各一条，不值得；值得的是 `LDR`+`CBZ`（iSH ARM64 做了）、`ADD`+`CMP`+`B.cond` 的循环尾、`LDP`+`LDP`+`RET` 的函数尾声、`STP`+`MOV x29, sp` 的序言、`ADRP`+`LDR` 的 GOT 读。每个超指令也按寄存器实例特化，所以只能从 profile 里挑出现最多的实例，不能枚举。
5. **热循环留在一串 gadget 里**：块链接加返回栈后，一个热循环从不回引擎；循环体里每条指令一个 gadget、一次预测良好的 `br`。
6. **开发者录制的 profile 进下一次 app 更新**：线程化层计数（回跳 gadget 的计数，或抽样踢线程时记下 guest PC），按键汇总成"区域里哪些块热"的数据；下一版 app 的 AOT 集合和超指令表据此扩大。profile 只来自开发者自己录制的负载（在 Mac、Linux 或开发者自己的设备上，`--debug engine=threaded` 加 profile 记录），**不从用户的设备收集、不上传任何数据**（第 8 节决定 5）。下发的仍只是 App Store 的更新。

### 4.8 打包

| 东西 | 在哪里 | 何时决定 |
| --- | --- | --- |
| worker（core、引擎、两个后端、gadget 库） | app 的可执行文件，签名 | 构建 |
| AOT 集合：基础镜像里被 profile 选中的区域的翻译代码、每页的偏移表、索引 | app 包里的一个 framework（代码段，签名；索引和偏移表在数据段） | 构建（录制的 profile 加镜像） |
| 基础镜像（rootfs） | app 包里，只读，imagefs；每文件的内容身份在镜像索引里 | 构建 |
| 线程化数组、运行时的索引项 | 进程内存；可选地按 30 号文档存进 app 的 Caches 目录（数据） | 运行时 |
| 用户装的包 | app 容器里的可写层 | 运行时（用户） |
| profile | 只在开发者录制时产生，进构建流水线；用户设备上不记录、不上传（第 8 节决定 5） | 构建 |

AOT 构建的步骤：在 Mac 或 Linux 上，用与 app 同一个构建的 worker（`--debug engine=threaded` 加 profile 记录）跑录制用的负载，得到 profile；构建工具对 profile 里的区域调用翻译器（`ahead_of_time` 和发布时选定的窗口变体、基线），按区域布局、在区域内链接出口，写成 `.s`，与 app 一起编译、签名。翻译器指纹和 gadget 库的身份是构建身份的一部分，所以 AOT 集合只与同一构建的 worker 配套（同 ios-linuxkit 的 "ABI hash"）。

### 4.9 App Store 的规则划下的边界

- **可执行的只有 app 包里签名的代码**：gadget 库和 AOT 集合。运行时没有任何页从可写变成可执行，也不请求这样的权限。这一条由平台的代码签名强制，不需要解释。
- **数组和 profile 是数据，不是代码**：数组是 gadget 地址和立即数的列表，放在不可执行的内存里，CPU 不会把它们当指令取；能执行的只是它们指向的、已签名的 gadget。它与一个 switch 解释器的区别只是"解码结果缓存了"，所以对平台规则来说它和任何解释器（Python、JavaScriptCore 的 LLInt、Lua）处在同一位置。profile 是计数，决定的是下一版 app 里放哪些签名代码，从不在设备上执行。
- **2.5.2 管的是 guest 软件本身，而不是我们怎样执行它**："不得下载、安装或执行会引入或改变 app 功能的代码"。用户经 `apk add` 装的程序是否算"改变 app 功能的代码"，是 Apple 审核的判断，与我们用解释器、线程化层还是 AOT 执行无关：一个纯 switch 解释器面对的是同一个问题。现有的事实是：4.7 明文允许"PC 模拟器 app 可以提供下载游戏"，iSH（带 `apk`）和 UTM SE 都在 App Store 上。**我们不能替 Apple 下结论**；本设计做到的是不让引擎本身增加风险：不下载任何可执行代码（AOT 集合只随 app 更新来），运行时不生成代码。
- **提交**：用项目负责人的个人开发者账号（第 8 节决定 6）；app 不从用户设备收集或上传任何数据（决定 5），隐私说明里没有数据收集。
- **不做的**：从网络下发 AOT 翻译（即使签过名也不行，那是下载代码）；在设备上把数组"编译"成代码。

### 4.10 M1 做成的样子

- **前端**：`arch/aarch64/decode.{h,c}`（`aarch64_decode`）是 `translate_insn` 原来的分类，搬出来不改：指令的种类（`AArch64DecodedKind`）、用到的寄存器（`RegPlan`）、访存的寻址形式（`WindowForm`）、分支目标、字面量地址、ID 寄存器的值。`shadow_emit.c` 对种类做 switch，发出的代码逐字节不变（`test_digest` 的摘要没动，前端拆分是单独的提交）。
- **后端**：`arch/aarch64/threaded.{h,c}`、`threaded_exec.S`、`threaded_families.h`。一个 1 KiB 单元变成一个数组：16 字节的单元头（为哪个窗口做的）、每条 guest 指令一个 16 字节的操作（gadget 指针、指令、参数）、一个通向下一单元的操作、一个 64 位值的池（ID 寄存器）。约是 guest 代码的 4 倍。gadget 是 C 函数，以 `musttail` 尾调用下一个（原型的 `threaded`）；寄存器在线程状态里（`AArch64ThreadState.threaded`，不是 `saved_x`：见下面"故障"）。
- **"C 语义"的大部分不是手写的**：翻译器原样执行的指令（整数和 SIMD&FP 的数据处理、系统寄存器、加载存储的访问本身），线程化层也原样执行——用 `threaded_exec.S` 里预先生成的库：每个"族"（同一编码、寄存器字段换成库的固定寄存器）的每个成员是 `指令; ret`，gadget 把 guest 的寄存器装进库的寄存器、guest 的 NZCV/FPCR/FPSR 装进宿主的，调用那个成员，再取回写的寄存器（`aarch64_threaded_exec`）。于是结果、标志、FPSR 的累积位、NaN 的传播都是 CPU 自己的，与翻译器逐位相同，而不是另一份可能出错的语义。库是 71 个族（含提示空间）、约 5.5 万个成员、约 0.44 MB 签名代码（在第 8 节决定 2 的 20 MB 之内），由汇编宏在构建时展开，没有生成脚本。手写的 C 只做翻译器改写的部分（分支、guest 地址、窗口里的 SP、独占）和立即数太宽、不值得做库的指令（MOVZ/MOVK、位域、ADD/SUB 和逻辑运算的立即数、AdvSIMD 的修改立即数、条件选择和条件比较）。这是 M3 的"按实例特化的 gadget"的通用版本：M3 把成员从"固定寄存器 + 装卸"换成"guest 寄存器就在宿主寄存器里"，族表不变。
- **访存**：地址的算法与翻译器相同（线性、4 GiB、分块时从 x27 的表读 delta——经库的一条 `ldr`，所以未建的表页、守卫页的故障与翻译代码一样；无窗口时固定程序的低窗口按基址寄存器判断）；访问本身是 guest 那条指令去掉偏移和回写、放在宿主地址上（`ldp`、`ld1 {..}`、`ldar`、`cas`……），所以宽度、对齐、原子性、故障地址都与翻译代码相同；回写在访问之后。
- **独占**（决定 3）：`LDXR` 读并在线程状态里开监视（宿主地址、大小、读到的值），`STXR` 是比较交换（`ldaxr/stlxr` 循环，在库里），监视不对时不访问就失败（同 QEMU）。`LDXP/STXP` 用 `ldaxp/stlxp`。宿主没有 LSE 而 guest 有时，LSE 原子指令用同样的比较交换循环模拟。
- **故障**：库的代码（`aarch64_threaded_code_begin..end`）运行时 x28 是线程状态，guest 的寄存器在 `threaded` 里且是这条指令之前的，`threaded.pc` 是它的 guest PC。宿主报故障时 worker 照旧问 `aarch64_shadow_find`：线程化的引擎对库里的 PC 回答"是，guest PC 是 `threaded.pc`"（经线程局部的当前线程），worker 照旧推迟故障、把线程引到异步跳板；跳板把库的寄存器存进 `saved_x`，引擎的 `aarch64_shadow_handle_async_signal` 先用 `threaded` 里的 guest 寄存器覆盖它们，其余（`aarch64_shadow_fault_address`、`AArch64ShadowHost.fault`）与翻译代码完全相同。所以 worker 一行不改。写监视页上的写故障（重试或重放）也照旧：库里的存储就是一条普通的存储指令。
- **引擎**：一个引擎终生只走一种方式：`allocate_code` 为空，或 `--debug engine=threaded`（`threaded-only` 同义，到有 AOT 时才不同）。数组在翻译所在的地方做（`translate_unit_locked`，同一个副本、同一种 bank，只是普通内存），由同一个页记录发布在同一张表里，同样被写监视、丢弃、回收、按源找回。`aarch64_shadow_enter_locked` 返回 `aarch64_threaded_entry`（guest PC 放在状态里），线程化层的循环经 `aarch64_shadow_threaded_lookup` 查单元（同 `resolve_indirect` 的无锁查找和纪元）。翻译代码、bank 头、`shadow_entry.S` 的快路径都没有改（`shadow_entry.S` 只多了 `aarch64_shadow_restore_and_go` 一个全局标号，`fn_save_guest` 宏挪进 `shadow_abi.h`）。线程化的引擎不加入实例共享（数组进共享存储是 M4）。
- **测试**：`tests/arch/run.sh` 把每个 `engine_*.c` 和用 `guest_runner.h`、`guest_differential.h` 的 `guest_*.c`（以及 `guest_window.c`）再编一遍 `-DENGINE_THREADED=1`（`NAME.threaded`），在三种 CPU 上跑；`engine_threaded_diff.c` 是 M1 的差分（第 7.1 节）。

### 4.11 x86-64 guest 的 IR 解释器

第 4.6 节的 x86-64 线程化层还没有做；今天 x86-64 guest 不生成代码时跑的是 IR 解释器（`arch/ir/ir_interp.c`，[37-ir.md](37-ir.md) 第 7 节）：wasm worker 里 AOT 没覆盖的代码，Linux worker 的调试引擎，将来 iOS 上的第一层。它按第 4.7 节的思路做了几样不依赖宿主的：

- **单位放大**：前端顺着直接跳转和条件分支不跳的一边把几段代码连成一个超块（37 第 2 节），块之间的出口少了一半左右（`sh` 的循环 803 万 → 457 万次）。
- **不算只在出错时才用的东西**：两次访存之间被覆盖的标志在精确状态上仍是活的，标成冷操作，解释器跳过，出错时再补算（37 第 2 节）。
- **先解码**：块准备一次成紧凑的线程化数组（处理函数按类型和常量操作数特化，computed goto 分派；wasm 里是 `br_table`），同原型的 `predecoded` 加 `threaded`（第 3 节）。
- **查找便宜**：两路组相联的块缓存，代码字节的比对在映射没变、代码不可写时省掉（37 第 9 节）。

结果是原来的 4.3–14 倍（37 第 7 节的表；Linux 上每秒 62–413 M 条 guest 指令），wasm 里（Node）3.1–6.9 倍。没做的、按第 4.7 节的排序还值得的：块链接（现在查缓存约占 5–9%）、跨块的标志活跃性或惰性标志（循环尾的 `cmp`/`jcc` 每圈算全部六个标志，是剩下最大的一块）、guest 寄存器留在宿主寄存器里（解释器里做不到，要线程化层的 gadget）。

## 5. 预期速度

### 5.1 依据

- 原型（第 3 节）：本机 x86-64 上，寄存器在内存的通用 gadget 1.1–2.3 ns/条（约 2.3–5 个 2.1 GHz 周期），钉住寄存器的特化 gadget 0.29 ns/条（约 0.6 个周期）；qemu 下的比例同向。
- Apple 的大核原生执行这类整数代码约每周期 3–5 条，即 0.2–0.3 周期/条。
- 特化 gadget 每条 guest 指令是"1 条工作 + 2 条分派（其中一条是 taken 的间接跳转）"，Apple 核每周期最多约 1–2 个 taken branch：上限约 0.5–1 周期/条，即对原生 **2–5 倍**；访存多一两条地址计算，调用和返回多返回栈的几条。
- iSH ARM64（寄存器在内存）：C 计算 1–66 倍、Python 3–31 倍、shell 3–42 倍、Go 启动 2.5–3 倍。

### 5.2 估计（相对原生；真机重测前只是估计）

| 负载 | 今天的 JIT | AOT 覆盖时 | 线程化：特化 gadget 命中 | 线程化：通用 gadget 和 C 语义为主 |
| --- | --- | --- | --- | --- |
| 整数紧循环（`loop`、`hash`） | ≈1× | ≈1× | 3–6× | 15–30× |
| 调用密集（`fib`、解释器的分派） | 1–2× | 1.2–2.5×（没有内联目标点的学习） | 5–10× | 20–40× |
| 访存密集（`copy`、`sort`），分块窗口 | 1.1–1.5× | 同 JIT | 4–8× | 15–30× |
| SIMD 的 libc 函数（`memcpy`、`strlen`） | ≈1× | ≈1× | 2–5×（常用形式在库里） | 50× 以上（落到 C） |
| Python、Perl 这类解释器（AOT 覆盖解释器本身时） | 1.5–3× | ≈ JIT | 5–10× | 20–40× |
| guest 的 JIT 产物（V8、HotSpot、LuaJIT 的生成代码） | 有写监视的代价 | 不适用（运行时才有） | 5–15× | 20–50× |
| 启动、系统调用、进程创建密集（shell 脚本、`git`、`apk`） | 由进程和系统调用的开销主导 | 少 10–30% 的冷启动 | 比 JIT 慢 1.2–2 倍（没有翻译的冷启动代价，部分抵消） | 比 JIT 慢 2–4 倍 |

最后一行值得注意：冷代码只执行几次，JIT 翻译的代价（x86-64 翻译器每条 guest 指令约 50 ns，05-engine.md 第 10 版的实测；aarch64 按页翻译，没有量过）比线程化层解码加执行几次还贵，所以对短命的程序线程化层不一定更慢。

### 5.3 profile

线程化层可以便宜地数：每个块的执行次数（回跳 gadget 加一个计数）、每个实例 gadget 的使用次数、哪些指令落到了 C 语义。按第 4.3 节的键记，在 `--debug engine=threaded` 下也能在 Linux 上产生。用途：选 AOT 集合、选三寄存器形式的特化、选超指令，以及告诉我们 gadget 库缺什么。

## 6. 风险和未知

| 风险 | 怎样消除 |
| --- | --- |
| Apple 核上间接跳转的预测和 taken branch 的吞吐是否如估计（决定特化 gadget 的上限） | M3：在 Mac（同一种核）上跑 `pinned-asm` 和完整的线程化层；iPhone 上用 TestFlight 版本跑同一组 |
| 10–20 MB 的 gadget 库对 icache、iTLB 的影响；热集是否真的小 | M3 用 `perf`（Linux aarch64 机器）和 Instruments 看；必要时按 profile 把热 gadget 排在一起（链接顺序文件） |
| guest 的 x25 虚拟化的代价 | profile 里 x25 的使用频率；不行就改为在 x16/x17 中借一个，像翻译器的查找那样暂存 |
| `LDXR`/`STXR` 换成 `CAS` 的语义差别（ABA）在某个 guest 上可见 | 与 QEMU 同；guest 测试里放一组 LL/SC 的压力测试 |
| App Store 审核对 guest 软件下载的判断 | 不是技术问题；见第 4.9 节和第 8 节的决定 |
| AOT 的翻译依赖构建身份，app 每次更新都要重新录制、重新翻译 | 构建流水线的一步；profile 按键记，跨版本可复用 |
| 调试器附加的 JIT（侧载）在 iOS 版本之间不断变化 | 只作为可选的加速：宿主原语 `allocate_code` 在那种情况下由宿主探测是否可用，不可用就是线程化层 |
| 线程化层与翻译器在边角语义上不同（例如未定义的系统寄存器读） | 第 7 节 M2 的差分测试就是为此；C 语义与 gadget 也互相比对 |
| x86-64 guest 的内存序代价 | 只在多线程时付；量了再说 |

## 7. 分阶段计划

每步一个或几个提交，按 AGENTS.md：先写 guest 测试，原生通过、线程化层失败，再修。

| 里程碑 | 内容 | 验收（可量） |
| --- | --- | --- |
| **M1：可移植的线程化层，Linux 上** | `arch/aarch64/` 拆出解码前端（只搬不改，`test_digest` 不变）；线程化后端和**通用** gadget（C、尾调用，寄存器在线程状态里，即原型的 `threaded`），C 语义覆盖翻译器支持的全部基本指令和 AdvSIMD；`engine/shadow/aarch64.c` 在 `allocate_code` 为空时用它；`--debug engine=threaded` | `tests/arch/run.sh aarch64` 的全部 `guest_*.c` 和 `engine_*.c` 在 `engine=threaded` 下通过，qemu-aarch64 的 cortex-a57、neoverse-n1、max 三种 CPU；新的 `engine_threaded_diff.c`：与 `engine_window.c` 同样的程序和随机用例，翻译器对线程化层逐一比较寄存器、guest 内存、故障（信号、guest 地址、出错时的寄存器），四种窗口模式全部一致 |
| **M1 状态** | 已做，见下面第 7.1 节 | |
| **M2：契约** | 安全点（gadget 入口表、回跳检查）、精确故障（操作位置到 guest PC）、写监视和失效、纪元回收、快照的 `save_context`、进程内 fork 的回调 | `guest_safe_point.c`、`guest_window.c`、`engine_fork.c`、`engine_sync.c`、`engine_threads.c` 在 `engine=threaded` 下通过；快照：翻译器下拍、线程化层下恢复（和反过来），接着运行，结果相同；check K 下无泄漏 |
| **M3：汇编 gadget 和寄存器约定** | gadget 库生成器（表驱动，访存正文由翻译器的发射函数产生）；x25 约定；实例 gadget 的两寄存器形式全部、三寄存器的 profile 前 15 种；独占经 CAS | 同 M1 的差分全部一致；`tests/perf` 的 `cpu.*` 在 Linux aarch64 机器（或 Mac 的 Linux 虚拟机）上，线程化层对翻译器的比例记进 `tests/perf/results/`，交错运行；目标：`cpu.*` 的中位数在 JIT 的 10 倍以内 |
| **M4：一个存储** | `engine/shadow/share.{h,c}` 从 x86-64 提出；aarch64 加入实例共享（JIT 银行）；线程化数组作为同一存储的项；键含窗口变体和基线 | `tests/linux` 的共享测试的 aarch64 版本；同一实例第二次运行的块几乎全部采用（同 30 号文档第 0.1 节的量法）。**状态**：前两项和键已做（27 号文档第 14、15 节）；验收用的是引擎级的 `tests/arch/aarch64/engine_share.c`（qemu-aarch64：两个引擎共享、fork 子引擎采用、改代码的进程退出而别的不受影响、同一地址的两个程序），第二个进程翻译 0 个单元。没有做的：线程化数组（M1 未做）、在真的 arm64 worker 里量"第二次运行几乎全部采用"（macOS 的接线只编译过，Windows ARM64 没接） |
| **M5：AOT 来源** | aarch64 位置无关的测试；AOT 构建工具（profile → 翻译 → 区域内链接 → `.s`）；只读来源接进索引；线程化入口跳板 | Linux 上：AOT 集合作为只读可执行的文件映射，`--debug engine=threaded` 下基础镜像的程序从 AOT 采用、其余线程化，差分一致；`start.*` 的比例。**状态**：AOT 来源已做（27 号文档第 16 节）：键的文件身份是构建时记下的内容摘要（`SHADOW_SHARE_CONTENT`，与 stat 身份是联合），加映射位置、窗口变体、CPU 基线、指纹（`ahead_of_time`）和映像头里的翻译器摘要；构建工具 `tools/aot_build.{c,sh}` 由 profile（引擎的 `aarch64_shadow_profile`，文本格式）和根目录做出映像文件（不是 `.s`：位置无关的代码加只读索引，同一区域内的直接出口在构建时链好，装载时不改代码）；只读来源接在 `shadow_share_adopt`、`shadow_share_locate` 里（`ShadowShareHit.fixed`），引擎不写它。验收用引擎级的 `engine_aot.c`（qemu-aarch64，三种 CPU）：映像以只读可执行的文件映射运行，覆盖的单元 JIT 翻译 0 次，结果与 JIT 相同，改过的文件不匹配，映像里没有的单元落到 JIT。没有做的：线程化层（M1）所以落到的是 JIT 不是线程化层，线程化入口跳板；iOS 的签名和 bank 头；真正 worker 的接线（macOS 只编译）；`start.*` 的比例（没有能跑 arm64 引擎的 Linux worker） |
| **M6：macOS 上的不能 JIT 模式** | hardened runtime 不带 `allow-jit` 的构建，或 `--debug engine=threaded` | 回归套件在 Mac 上通过（需要 Mac，本环境只能编译） |
| **M7：iOS** | app 外壳、imagefs 的基础镜像、AOT framework、TestFlight | 真机上的 `tests/perf` 子集和第 5.2 节的表 |
| **M8（可选）：x86-64 guest** | x86 解码前端加 AArch64 gadget | `tests/linux` 的 smoke 在 aarch64 宿主上的线程化层里通过 |

### 7.1 M1 的状态

**做了的**（提交按顺序：前端拆分；线程化后端和引擎；测试；本文）：第 4.10 节。

**验收**（qemu-aarch64 8.2，cortex-a57、neoverse-n1、max，本机 x86-64）：
- `engine_threaded_diff.c`：每种窗口模式（无、线性、线性 4 GiB、分块）各建两次同样的 guest 内存，一个翻译的引擎、一个 `allocate_code` 为空的引擎，跑 `engine_window.c` 的全部程序（含故障、写监视、告知和不告知的改代码）和 256 条随机单指令（整数、浮点、AdvSIMD、AES、各种寻址的加载存储、对、结构、独占、获取释放、LSE、DC ZVA、空洞上的故障），比较通用、SIMD&FP 寄存器、NZCV、FPSR、SP、数据和栈内存、故障的信号和 guest 地址：四种模式全部一致（每种 CPU 1103 次比较，其中约 70 次是两边同样的故障）；还检查 `--debug engine=threaded` 让能生成代码的宿主也走线程化层。故意改坏一个 gadget 时它报出差异（手工验证过一次）。
- 线程化变体全部通过：`engine_control_flow_diff`、`engine_fork`、`engine_jit_control_flow_diff`、`engine_jit_thread_diff`、`engine_share`、`engine_sync`、`engine_threads`、`engine_window`，`guest_isa`、`guest_advsimd_diff`（60480 个对原生的用例）、`guest_load_store_diff`（92930 个）、`guest_window`（每种窗口 1500 个随机用例）。测试里只看翻译器内部的检查（直接分支的链接数、共享的采用数）在线程化变体里跳过；`engine_share` 的线程化变体只比结果，因为线程化的引擎不共享（M4）。
- 不适用、没有线程化变体的：`guest_branch_dispatch`（bank 头的桩）、`guest_store_decode`（只测 store 的解码器）、`guest_call_return`（翻译器的返回栈和内联目标点；它的程序结果由引擎级的测试覆盖）；`guest_safe_point` 是 M2 的。
- JIT 路径：`test_digest` 不变；JIT 的全部 `engine_*`、`guest_*` 照旧通过。

**第一个速度数字**（只是比例，qemu-aarch64 -cpu max 下，本机 x86-64，`engine_window.c` 的两个程序，引擎级，热身后计时，三轮交错）：
| 程序 | 线程化层 / 翻译器（三轮） |
| --- | --- |
| `ew_fib`（递归 fib(22)：调用、返回、栈上的帧） | 83×、86×、82× |
| `ew_sum`（8000 个元素的读、加、写循环） | 214×、215×、215× |

同一进程里两个引擎交替跑（每轮先翻译器后线程化层，各自热身一次后计时；翻译器 300 和 3000 次、线程化层 5 和 50 次取平均）；机器同时有别的负载（load average 7–11，4 核虚拟机），各轮之间的差别在几个百分点内。去掉库对整数指令的 FPCR、FPSR 装卸（`aarch64_threaded_exec_general`）之前，fib 是约 70–100×、sum 约 120–200×（前一种测法，未交错，只作参考）。

局限：qemu 把每条宿主指令再翻译一遍，间接跳转（线程化层每条 guest 指令都有）和 `msr fpcr`、`msr nzcv`（库的每次调用都有）在 qemu 里的代价与硬件完全不同，所以这只是"M1 的通用 gadget 慢多少"的量级，不是 Apple 核上的数字；两段程序都很小。真机数字是 M3 的验收（第 7 节）。M1 的 gadget 每条指令要装卸线程状态、进出库一次，第 3 节的原型和第 4.4.1 节都预计这一档比特化 gadget 慢 5 倍以上。

**M2 要做的**（M1 没做的契约）：
- 安全点：线程化层没有"精确的指令边界"（`aarch64_shadow_find_exact` 对它总是否），线程只在系统调用、陷入、故障时进内核；所以另一个线程的信号、快照的冻结、`request_reentry` 的踢都要等它到那里。要做的：循环里（跨单元的查找和回跳）查一个标志，或者库里的分派点作为入口表；`guest_safe_point.c` 的线程化变体。
- 快照：`save_context` 在系统调用处已经对（寄存器在 `saved_x`）；在 M2 的安全点停下的线程也要先 `aarch64_threaded_save`。翻译器下拍、线程化层下恢复（和反过来）的测试。
- 纪元：线程化层在单元内的分支不经查找，一个只在单元内转圈的线程不推进自己的纪元，回收会等它（与翻译代码的块内循环相同，但翻译代码有踢）。
- 返回栈和块链接：M1 每次跨单元都查表（无锁，但带一次 `seq_cst` 栅栏），`RET` 不走返回栈；这是速度，不是契约，可以在 M2 或 M3 做。
- 已知的小差别：线程化层不支持的编码（op1 不是 3 的 MRS/MSR、SVE、MTE、非提示空间的 PAC）走 `FN_TRAP_UNSUPPORTED`（致命的 SIGILL），翻译器则原样执行、由宿主 CPU 决定；未分配的编码凡是落进某个族的，两边一样是宿主的 SIGILL。按元素运算的 Rm 是 4 位还是 5 位按规则判断（`element_register_4bits`），BF16 和 FHM 的个别形式没有被随机测试覆盖。
- worker 的接线：Windows ARM64 的 worker 列出了引擎的调试开关（`--debug engine=threaded`，只编译过）；macOS 的 worker 还没有 `--debug` 的表（31-cli.md 的那一步），在那里只有 `allocate_code` 为空才走线程化层。都没有在真的 arm64 机器上跑过。

## 8. 项目负责人的决定

1. **x25**：接受。线程化层可以把 guest 的 x25 虚拟化，作为数组指针（同翻译器虚拟化 x18 和 x26–x28）；M1 的通用 gadget 还用不到它，M3 用。
2. **gadget 库的大小上限**：暂定 20 MB 签名代码，到真机上再量。M1 的库约 0.44 MB。
3. **独占指令用 CAS 模拟**：接受（QEMU 的做法），ABA 的差别接受并记在这里和第 4.4.5 节；M1 已经这样做。
4. **AOT 的范围**：先做基础镜像的热代码；包以后经 profile 加。
5. **profile**：不从用户设备收集、不上传任何数据。AOT 集合只用开发者自己录制的 profile 构建（第 4.7 节第 6 条、第 4.8 节）。
6. **App Store 提交**：用项目负责人的个人开发者账号（不是组织账号）提交；以什么身份、怎样描述（第 4.9 节）随提交时定。
7. **x86-64 guest 在 iOS 上**：现在不计划（M8 保留为可选）。
8. **开关**：`--debug engine=threaded`（以及 `engine=threaded-only`，有 AOT 之前两者相同；`engine=jit` 是能生成代码的宿主的默认）。不能生成代码的宿主（`AArch64ShadowHost.allocate_code` 为空）自动走线程化层，不另设正式的运行选项。

## 参考

- iSH：github.com/ish-app/ish（README "interpreter" 一节；`asbestos/`、`emu/tlb.*`、`kernel/memory.c`）
- ios-linuxkit：github.com/rcarmo/ios-linuxkit（`docs/ARCHITECTURE.md`、`docs/NATIVE_AOT_IOS.md`、`docs/reports/benchmarks/historical/BENCHMARK_PERF.md`），fork 自 github.com/OpenMinis/ish-arm64；介绍文章 taoofmac.com/space/blog/2026/05/16/1130
- App Store Review Guidelines 2.5.2、2.5.6、4.7：developer.apple.com/app-store/review/guidelines/
- 替代浏览器引擎的权限：developer.apple.com/support/alternative-browser-engines/
- iOS 26 上调试器 JIT 的变化：StikDebug（github.com/StephenDev0/StikDebug）、libretro 论坛的讨论、juejin.cn 上 Flutter 热重载的两篇说明
- QEMU TCI：`tcg/tci.c`（qemu.org）；UTM SE：getutm.app
- wasm3：github.com/wasm3/wasm3，`docs/Interpreter.md`
- LuaJIT：`src/vm_arm64.dasc`（luajit.org）
- copy-and-patch：Haoran Xu、Fredrik Kjolstad，"Copy-and-Patch Compilation"，OOPSLA 2021
- 原型：`tests/proto/no-jit/`（`build.sh` 的说明）
