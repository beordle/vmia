# 影子引擎的内存和 CPU 开销

目的：量化影子（翻译）引擎相对原生执行多花的内存和时间，按测量结果逐项削减。每一步改动之后重新测量，数字记在本文。

> AOT 引擎和它的翻译缓存已退役（05-engine.md"AOT 退役"），只剩按需翻译的影子引擎。下文关于 AOT 的步骤和数字是当时的记录。

## 测量手段

- **基准程序**：`tests/perf/bench.py`（基准套件，设计和用法见 `tests/perf/README.md`），只在 x86-64 Linux 宿主上运行（与 `check L` 相同的条件）。本文用到的几组用例：

  ```sh
  ZIG=... python3 tests/perf/bench.py run --matrix main --cases cpu mem --out OUT
  python3 tests/perf/bench.py report OUT/results.json
  ```

  `cpu.*`（`calls.c` 和 `pyloop.py`）、`mem.forks-static`、`mem.forks-dynamic`（`forks.c`）、`mem.python-instances`，每项预热 1 次后重复 10 次，报告中位数和 p95，与 native 的比值，以及每个 vmia 配置一次不计时运行的 `ELFRUN_SHADOW_STATS`。它取代了原来的 `tests/perf/run.sh`；下文第 1–4 步的数字是用 `run.sh` 测得的（每项取 3 次中最快值），口径如下：
  - `calls.c`（静态 musl，非 PIE）：`fib`（递归，每个节点一次 call 和一次 ret）、`dispatch`（函数指针表上的间接调用，随机目标）、`interp`（字节码解释器：每条指令一个 switch，即经跳转表的间接跳转，外加算术函数调用）、`unwind`（setjmp/longjmp 跳出嵌套调用：一批永不发生的返回）。
  - `pyloop.py`：宿主自带的 `python3`（动态链接、非 PIE、6.7 MB 代码）经 worker 运行，`py-calls` 是递归函数调用，`py-dicts` 是字典和排序。代表大型、真实的调用密集程序。
  - （`run.sh`）每项跑 3 次取最快值。AOT 先跑一遍填缓存（不计时），之后的运行从缓存加载。
  - `forks.c`：父进程 fork N 个（默认 16）子进程，每个跑一点 C 库代码后挂起；全部就绪后对整个进程树求和（`tests/perf/memory.py`）：`rss`、`pss`、`private`（私有页）和 `commit`（私有可写映射的大小，即 Linux 计入 `Committed_AS` 的部分）。`committed_delta` 是启动前后系统 `Committed_AS` 的差，受机器上其他进程干扰，只作旁证。
- **引擎统计**：`X86ShadowStats` 新增 `bank_bytes_reserved`、`bank_bytes_committed`、`metadata_bytes`（块、链接、写监视页记录占用的堆内存；查找表另有固定 1 MiB）、`lookups`（引擎 C 代码里的查找次数）和 `indirect_misses`（翻译代码的内联探测落空、进入 `x86_64_shadow_dispatch_indirect` 的次数）。`x86_shadow_print_stats` 打印一行；Linux worker 在 `ELFRUN_SHADOW_STATS` 设置时于 guest 调用 `exit_group` 前打印，Windows worker 的 `--stats` 改为调用同一函数。
- 正常构建不数内联探测的命中（单元格命中、查找表命中）：计数要在翻译代码里加内存写，会改变被测对象。单独的计数版构建数它们，只用来读命中率（第 8 步）。这台虚拟机不暴露硬件 PMU（`perf` 只有 `cpu-clock` 采样，`bench.py run --perf-record` 用它，第 8 步起它按 perf map 把样本分到块体、查找和桩），分支预测失败率无法直接读到，下文的结论来自对照实验。

测量机器：4 核 Intel Xeon 2.3 GHz 虚拟机，16 GiB 内存。同一机器上还有其他任务在跑，时间有约 ±10% 的噪声；下面每组数字都是同一时段内连续测得的。

## 基线（提交 `3f5c574`）

时间（毫秒）：

| 负载 | native | shadow | aot |
| --- | --- | --- | --- |
| fib | 21.4 | 35.4 | 37.8 |
| dispatch | 134.9 | 223.2 | 229.0 |
| interp | 136.7 | 162.2 | 178.8 |
| unwind | 51.0 | 106.2 | 105.6 |
| py-calls | 6.2 | 12.2 | **169.2** |
| py-dicts | 57.9 | 111.3 | **442.6** |

内存（16 个子进程加父进程，KiB）：

| 程序 | 引擎 | rss | pss | private | commit |
| --- | --- | --- | --- | --- | --- |
| forks（静态） | native | 2156 | 494 | 416 | 2888 |
| | shadow | 84312 | 8485 | 4284 | **1327188** |
| | aot | 89060 | 7909 | 3380 | **1331064** |
| forks_dynamic | native | 20632 | 935 | 572 | 4448 |
| | shadow | 93396 | 9451 | 5152 | **1319856** |
| | aot | 106928 | 9854 | 4736 | **2439868** |

读法：

- **提交量是最大的内存问题**：每个进程 64 MiB 代码银行整块 RWX 提交，17 个进程 1.3 GB；动态链接程序在 AOT 下有程序和解释器两个镜像银行，2.4 GB。实际用到的银行内容只有 100–300 KB（`shadow_bytes`）。
- RSS 大头不是银行：每个 worker 进程约 1.7 MB 的 `.bss`（查找表 1 MiB、块哈希桶 512 KiB 等，`clear_table` 写满整张表；后来查找表和哈希桶移到宿主给的内存里，空表是零页，不再写，见 05-engine.md"execve 复位"；但几千个块就会把固定 2 MiB 的哈希桶每页都写到，后来桶改为按块数增长，同一节）和 worker 自身的映射。fork 之后这些页是共享的写时复制页，所以 PSS 只有 RSS 的十分之一。
- **AOT 在 python 上比 shadow 慢 5–14 倍**，见下文"跨银行的直接分支"。

## 第 1 步：代码银行按需提交

`X86ShadowHost.allocate_code` 改为只保留地址空间（Linux：`PROT_NONE` 加 `MAP_NORESERVE`；Windows：`MEM_RESERVE`、`PAGE_NOACCESS`），新增宿主原语 `commit_code(address, size)`（Linux：`mprotect` 成 RWX；Windows：`VirtualAlloc(MEM_COMMIT, PAGE_EXECUTE_READWRITE)`）。引擎按 `X86_CODE_COMMIT_STEP`（64 KiB）分别提交银行头部向上增长的代码区和尾部向下增长的单元格区，中间的间隔一直只是保留。没有 `commit_code` 的宿主仍须给出整块可用内存，行为与以前相同。（后来：代码区只读执行，引擎经第二个视图写入，`commit_code` 区分代码和单元格，见 16-isolation.md 第 4 节。）

- `x86_shadow_adopt_bank` 负责提交并写银行头部。AOT 缓存的安装顺序相应改成"保留、采用（提交并写头部）、再复制头部之后的代码"：头部本来就由采用时重写，缓存里的那份从不使用。
- 翻译一个块时，在拷入代码之前提交它和它的单元格所需的范围；提交失败与银行写满一样当作翻译失败。
- fork：Linux 的 fork 是宿主 fork，银行的提交状态原样继承。Windows 的 fork 快照（`windows/fork.c`）只包含 guest 内存区域，不含代码银行，子进程的引擎重新翻译，所以不受影响。
- `x86_shadow_reset_all`（Windows 的 execve）保留已提交的部分以便复用，不归还。（后来：execve 时银行整块归还，两个宿主都是，见 05-engine.md"execve 复位"。）

结果（同上的测量，KiB）：

| 程序 | 引擎 | commit 之前 | commit 之后 | bank_committed（单进程） |
| --- | --- | --- | --- | --- |
| forks | shadow | 1327188 | 216272 | 192 KiB（以前 64 MiB） |
| forks | aot | 1331064 | 222324 | 256 KiB |
| forks_dynamic | shadow | 1319856 | 215604 | |
| forks_dynamic | aot | 2439868 | 230204 | |

每进程提交量从约 78 MiB 降到约 12.7 MiB，剩下的主要是 guest 的 8 MiB 主线程栈、worker 的 `.bss`（1.7 MiB）、调度栈和 malloc 区，与银行无关。时间不受影响（fib 36.4、dispatch 223.3、interp 155.3、unwind 102.3、py-calls 12.7、py-dicts 111.5，在噪声以内）。

## 已知开销逐项核对

- **代码银行 64 MiB 预先 RWX 提交**：属实，Windows worker（`VirtualAlloc(MEM_RESERVE|MEM_COMMIT)`）和 Linux worker（`mmap` 匿名 RWX）都是如此；第 1 步已改。
- **fork 快照**：`windows/fork.c` 只快照 guest 区域，不含银行（见上）。
- **"每个 RET 和间接分支都走一个共享的查找分发器，宿主返回地址预测永远不命中"**：与现在的代码不符。RET 和间接跳转先探测本站点的内联单元格（银行尾部，每个站点一个），落空再以无标志位的 `lea`/`jrcxz` 探测 64K 项的无锁查找表，二者都在翻译代码里内联，最后以 `jmp [rsp-160]` 跳到目标块；只有两者都落空才进 `x86_64_shadow_dispatch_indirect`。`indirect_misses` 在 `calls` 全部四个负载上只有 98 次（共约 5000 万次返回和间接调用）。`jmp [mem]` 走的是间接分支预测器（BTB），不是返回栈，但对单态或少态站点预测得很好。实测 fib（每个节点一次 call/ret）的额外开销约 0.5 ns 每对 call/ret。
- **aarch64 每页 16 KiB 的 `offset_map`**、**AOT 缓存读回私有内存**：当时属实，见第 3、4 步（aarch64 现在按 1 KiB 区域翻译，偏移表通常是 288 字节的紧凑布局）。
- 上面那条"共享的查找分发器"对 x86-64 不成立，对 aarch64 当时成立：BR、BLR、RET 都经 bank 头里共用的一条 `br`。第 7 步已改。

## 第 2 步：返回预测（实验，未采纳）

目标是让 guest 的 `ret` 变成宿主 `ret`，命中宿主返回栈缓冲（RSB）。做了两种设计，都保持 guest 栈内容与 Linux 完全相同（guest 返回地址照常压栈，宿主侧只是附加的预测），失配时回落到原有查找：

- **设计 A：环形影子返回栈**。线程状态里一个 64 项的环，`call` 翻译为压入 (guest 返回地址, 翻译后续地址) 并 `call` 到目标；`ret` 比较栈顶 guest 地址，相同则切到环上的宿主栈位置执行宿主 `ret`。需要在 guest RSP 和宿主栈之间切换（guest 代码直接使用宿主 RSP 作为 guest RSP）。
- **设计 B：在后续块上方 `call`**。`call` 翻译为宿主 `call` 到一个小桩，桩把宿主压的返回地址（即翻译后续）换成 guest 返回地址；后续块头部记下它对应的 guest 地址，`ret` 读 `[rsp]`、查后续块并比较，相同则宿主 `ret`。

结果（毫秒，基线 fib 35.4、unwind 106.2）：

| 变体 | fib | unwind |
| --- | --- | --- |
| 设计 A | 70–80 | ~180 |
| 设计 B（宿主 `ret`） | ~125 | ~300 |
| 设计 B，`ret` 换成 `jmp [rsp-8]` | ~43 | |
| 设计 B，去掉预测路径 | ~41 | |
| 基线，去掉单元格只查表 | 无差别 | |

分析：被调用代码在两次 `call`/`ret` 之间改写了宿主栈上 guest 返回地址所在的槽（设计 B），或在 RSP 切换后栈帧不再与 RSB 的假设一致（设计 A），微基准 `rsb.c`/`rsb2.c` 证实这台机器（KVM 虚拟机上的 Xeon）在这种模式下宿主 `ret` 的预测失败率很高，而同一目标的 `jmp [mem]` 预测良好。现有的单元格加查找表路径每对 call/ret 只多约 0.5 ns，已经接近原生；能省的上限（fib 上约 14 ms/3000 万对）不抵所加的指令和失配成本。所以第 2 步不改翻译器，翻译器版本仍是 7。若将来要再试，前提是在真实硬件上先用 `perf stat -e branch-misses` 量化失配率。第 17 步按 `rsb.c` 的形状重新实现了设计 B，真实负载仍然更慢，也没有采纳。

**复测用的微基准（2026-12 补）。** 当时的 `rsb.c`/`rsb2.c` 和设计 A、B 的原型没有提交。`tests/perf/rsb.c` 重新写了一个不依赖翻译器的版本：同一个叶函数从 1 个（mono）或 8 个（poly）调用点调用，比较原生 `call`/`ret`、现在的形状（压 guest 返回地址、跳转，叶函数弹出、查表、共用一条 `jmp *`）、设计 B（宿主 `call` 到桩，桩把槽改成 guest 地址；叶函数查表、把宿主后续写回槽、宿主 `ret`）和设计 A（guest 返回地址在 guest 栈上，宿主 `call`/`ret` 在 `xchg rsp` 换上的另一个栈上）。`cc -O2 -o rsb tests/perf/rsb.c && ./rsb`，有 PMU 时 `perf stat -e branches,branch-misses ./rsb b-poly`。本机（KVM 虚拟机上的 Xeon @ 2.30GHz，绑核，5 次取最好，纳秒每对调用和返回）：

| 形状 | mono | poly |
| --- | --- | --- |
| 原生 | 0.53 | 1.00 |
| 现在（`jmp *`） | 0.52 | 1.11 |
| 设计 B | 0.52 | 1.41 |
| 设计 A | 1.69 | 1.68 |

这里 8 个调用点固定轮转，间接分支预测器靠路径历史就能学会，所以现在的形状只比原生慢 11%；真实程序在调用和返回之间有被调函数自己的大量分支，返回目标也取决于数据，awk 和 python 的差距（第 16 步）比这大得多。后来加了 rand：每一步由一个 xorshift 生成器经跳转表随机挑 8 个调用点之一，返回目标随数据变，挑选本身的预测失败在每种形状里相同，所以只在 rand 之间比较。本机 3 轮（纳秒每对）：原生 11.2、10.9、11.4；`jmp *` 12.7、12.7、12.4；设计 B 12.1、11.4、11.3；设计 A 11.4、13.1、11.7。返回目标不可预测时，`jmp *` 比原生多约 1.4 ns，设计 B 只多约 0.3 ns：宿主 `ret` 在这台虚拟机上照样被返回栈预测对，第 2 步原型的退步应当来自实现本身（桩、额外的跳转或查表），而不是返回栈失效。这个微基准回答的是更窄的问题：宿主 `ret` 在设计 A、B 的形状下是否仍被返回栈正确预测。本机上设计 B 的 mono 与原生相同（返回栈没有被槽的改写破坏），poly 反而比 `jmp *` 慢；设计 A 的 `xchg rsp` 本身就贵。待办（90-known-defects.md"引擎待办"）：在暴露 PMU 的 x86 机器上（物理机或带 vPMU 的虚拟机；虚拟机里的分支预测器就是硬件的，b-mono 与原生相同也说明返回栈在这里照常工作，缺的只是计数器）跑 `rsb` 和 `perf stat`，看 `b-poly` 的失配数；若接近原生，再按上面的描述重新实现设计 B，用 calls.c 的 ret-poly、awk 和 python 做 A/B。

## 跨银行的直接分支（AOT 在大程序上变慢的原因）

`ELFRUN_SHADOW_STATS` 下 AOT 运行 python：`blocks=114301 image_blocks=102342 bank_reserved=128 MiB bank_committed=17.4 MiB metadata_bytes=12.4 MB`，而 shadow 只有 `blocks=35842 bank_committed=5.9 MiB metadata_bytes=3.3 MB`。gdb 对 RIP 采样，绝大多数样本落在 `x86_64_shadow_direct_trampoline` 和 `L_x86_restore_and_go`。

原因有两个，叠加起来：

1. Linux worker 的 guest 窗口是 `[0x10000, guest_limit)`，银行必须在窗口外。非 PIE 程序（python 的代码在 0x400000）的镜像银行无法放在 rel32 可达处，只能分配在随机地址；而缓存里的代码按银行地址生成（绝对地址、rel32 偏移），地址不同就无法使用，每次运行都"提前翻译"整个镜像（10 万块），缓存永不命中。
2. 运行时翻译的新块进当前（最后）银行，即最后安装的镜像银行（ld.so 的），与 python 镜像银行相距超过 2 GiB。`x86_shadow_link` 在距离超出 rel32 时拒绝链接，这些直接出口每次执行都经过直接跳转蹦床。

后续（见第 3 步）：镜像代码与位置无关之后，第 1 点自然解决；第 2 点需要"新块优先放进覆盖其 guest 地址的镜像银行"，或者为远目标生成经内存的远跳转桩。

## 第 3 步：可重定位的 AOT 镜像、银行就近选择和共享映射

先核对代码对银行地址的依赖：翻译代码里到桩、查找表槽和单元格的引用都相对银行（桩在银行头部，单元格在银行尾部），guest 返回地址和远 RIP 相对操作数是绝对地址；唯一依赖"银行相对 guest 的位置"的，是近距离时保留为 RIP 相对、只改 disp32 的 guest 操作数（`shadow_emit.c` 第 9 类）。所以不需要改生成的代码（翻译器版本仍是 7），只要知道一个银行里有没有这种操作数：

- `X86TranslateResult.guest_relative` 报告块里是否有这种操作数；引擎按银行累计（`X86BankUse.guest_relative`）。没有的银行在任何地址都有效。银行离 guest 代码超过 ±2 GiB 时必然如此，Linux worker 上非 PIE 程序（guest 窗口从 0x10000 开始，银行只能放在窗口外）总是这种情况。
- 缓存格式升到 3：头部记录 `relocatable`；记录在前，代码在后，代码从 `X86_CODE_COMMIT_STEP`（64 KiB）对齐的偏移开始，一直到文件末尾。可重定位的条目在原地址拿不到时装到任意地址。以前这类程序的缓存永远不命中，每次运行都重新"提前翻译"整个镜像。
- 宿主原语改为：`cache_load` 返回条目的只读视图和句柄（`cache_release` 结束），新增可选的 `cache_map(handle, offset, address, size)`，把条目里的代码以可读写执行、写时复制的方式映射到银行。Linux：`posix_content_cache_open` 打开条目，`mmap(PROT_READ, MAP_SHARED)` 做视图（摘要校验读它，不复制），`mmap(MAP_PRIVATE|MAP_FIXED, PROT_RWX)` 映射代码。没有写过的页一直是页缓存的页，所有运行同一镜像的进程共享。每个进程在第一页写自己的银行头部（桩指向本进程的引擎），运行时建立的链接也只复制它改写的那一页。条目只替换不改写（`rename`），视图和映射在打开期间不会变。（后来：映射改为只读执行，引擎第一次写某页时把它换成银行 memfd 的页，见 16-isolation.md 第 4 节。）
- **银行就近选择**：每个银行有一个"家"（为之打开的 guest 地址；镜像银行是镜像起点）。新块进家离它的 guest 地址最近的银行；那个银行满了，就在它旁边（紧挨着的 64 MiB）开一个同家的新银行，保持 `jmp rel32` 可达。以前新块总进最后一个银行，即最后安装的镜像（ld.so）的银行，与 python 镜像银行相距超过 2 GiB，这些直接出口无法链接，每次执行都经过蹦床。镜像的提前翻译用 `x86_shadow_translate_in` 指定银行，只链接同一银行里的目标，所以保存下来的条目总是自洽的。

结果（`/usr/local/bin/python3`，即 python 3.13，代码 28 MB；提前翻译 41 万块，67 MB，填满一个银行）：

| 负载 | shadow | aot 之前 | aot 之后 |
| --- | --- | --- | --- |
| py-calls | 12.9 | 169.2 | 13.5 |
| py-dicts | 121.9 | 442.6 | 198.1（单独测 112–168） |

4 个独立的 python3 进程同时运行（当时 `run.sh` 的"python3 instances"一节，现在是 `mem.python-instances`；KiB，含 4 个 shell 子进程）：

| 引擎 | 版本 | rss | pss | private | commit |
| --- | --- | --- | --- | --- | --- |
| native | | 43084 | 14311 | 9740 | 19744 |
| shadow | 基线 | 314256 | 294768 | 294032 | 466048 |
| shadow | 第 1、3 步后 | 314260 | 294856 | 294068 | 227712 |
| aot | 基线 | 1054800 | 1035320 | 1034580 | 1317668 |
| aot | 第 1、3 步后 | 603260 | 502888 | 475100 | 672056 |

- 映射后，每个进程 26 MB 驻留的镜像代码由 4 个进程共享（rss 与 private 之差约 128 MB）。`ELFRUN_SHADOW_STATS` 里 `image_hits=2 image_mapped=67203024`。
- 静态 `calls` 的镜像现在每次都命中缓存并映射（`image_hits=1 image_mapped=168432`），时间在噪声以内与 shadow 相同。

剩下的问题（按大小排序）：

1. ~~**AOT 的元数据**：python 3.13 的 41 万个 `X86Block` 和 57 万个链接记录逐个 malloc，每进程约 46 MB 私有堆（`metadata_bytes`），比翻译代码本身还大。~~ 已按计划做完（第 5 步）：镜像块不再预先建 `X86Block`，引擎从映射的条目里二分查找（`X86ImageBlock`），只给实际执行的块建记录；链接的撤销信息（`X86ImagePatch`）留在映射里，只在镜像失效时遍历。
2. **大镜像的布局**：py-dicts 在 AOT 下仍比 shadow 慢 30–60%（噪声大）。提前翻译按深度优先的发现顺序排块，热代码散布在 67 MB 里，而 shadow 只翻译实际执行的 7 MB；对照实验显示与"映射还是复制"无关。改进方向：只提前翻译上次运行实际执行过的块（缓存里记一份执行过的入口），或按 guest 地址顺序排块。
3. **映射页的提交量**：可写的私有文件映射计入 commit（上表 aot 的 commit 仍有 672 MB，其中 4 × 64 MB 是映射的代码）。若映射成只读执行、在链接和失效改写代码前临时 `mprotect` 那一页，就不计入；这需要引擎在所有写代码的地方（`x86_shadow_link`、撤销链接、失效时改块头）调用一个新的宿主原语。
4. **guest 镜像本身**：Linux worker 把 ELF 段读进私有匿名内存（python 3.13 每进程 26 MB），与引擎无关，但比翻译代码还大；用文件映射加载只读段可以同样共享。
5. **Windows**：Windows worker 已有缓存（`windows/content_cache.c`：启动器打开目录，worker 经句柄相对读写，条目以只读视图装入，见 05-engine.md"进度（Windows x64 的 AOT 引擎）"），但没有 `map`，每个进程复制代码。要共享页时：启动器（在 AppContainer 之外）以 `GENERIC_READ|GENERIC_EXECUTE` 打开缓存文件，`CreateFileMapping(PAGE_EXECUTE_WRITECOPY)`，把只有 `SECTION_MAP_READ|SECTION_MAP_EXECUTE` 权限的句柄复制给 worker（写时复制视图 `FILE_MAP_COPY` 只需要节的读权限，worker 无法改写文件本身）；worker 的 `ContentCache.load` 用 `MapViewOfFile(FILE_MAP_READ)` 做视图，`ContentCache.map` 用 `MapViewOfFile3(FILE_MAP_COPY|FILE_MAP_EXECUTE)` 映射到银行。视图不能放进已有的保留区里，所以 `allocate_code` 要用 `VirtualAlloc2(MEM_RESERVE|MEM_RESERVE_PLACEHOLDER)` 保留银行，`map` 先 `VirtualFree(MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)` 把代码部分拆成单独的占位区，再 `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`；代码在条目里的偏移已经按 64 KiB（Windows 的分配粒度）对齐。

## 第 4 步：aarch64 页元数据

（本节按现在的代码重写；最初的版本写于两套 aarch64 引擎还各自独立、按 16 KiB 页翻译的时候，那里的数字和"offset_map 没有缩小"的结论都已过时。）

现在 macOS（`host/darwin/fixed_native.c`）和 Windows ARM64（`host/win32/shadow_aarch64.c`）共用一个引擎 `engine/shadow/aarch64.c`，翻译单位是 1 KiB 的区域（`FN_CODE_SHIFT` = 10，256 条 guest 指令；页保护仍按宿主页，macOS 上是 16 KiB）。每个翻译区域（`AArch64ShadowPage`）除代码外有：

- **偏移表**（guest 字 → 翻译里的字偏移，`AArch64OffsetMap`）：三种布局只取一种。紧凑布局 `AArch64CompactOffsets` 每 16 个 guest 字一个 `uint16_t` 基址加每字一个 `uint8_t` 组内增量，共 288 字节，只要每组 16 条指令的翻译不超过 255 个字（几乎总是）；否则整表 `uint16_t`（512 字节），翻译超过 65535 个字时 `uint32_t`（1 KiB）。紧凑表直接嵌在 `AArch64ShadowPage` 开头（`aarch64_page_take_offsets`，见第 7 步），翻译代码里的查找按页地址读它，不再多一次指针加载；另两种布局单独分配，由 bank 头里的查找（`shadow_entry.S` 的 `fn_bank_offset`）读取。`aarch64_shadow_guest_pc` 和 `aarch64_shadow_guest_pc_exact` 对三种布局都按 `aarch64_offset_bytes` 二分。
- **冷桩表** `stub_pcs`：每个冷桩 8 字节（起始偏移、guest 字），故障和信号时把桩里的宿主 pc 映射回 guest 指令。第 7 步之后调用、返回、间接分支、系统调用和陷入的桩也登记在这里。
- **来源**：guest 不能写的区域（`immutable`：整区可执行、不可写，也不是可被别处写的共享映射）直接从 guest 内存翻译，只保留 32 字节 SHA-256 摘要，用于以后判断能否复用旧翻译；可写区域保留 1 KiB 副本，从副本翻译（guest 可能同时改写）。判断在 `aarch64_page_same_source`。

内存（按 1 KiB 区域计算，未能在 aarch64 硬件上实测）：

| 每个翻译区域 | 元数据 |
| --- | --- |
| 不可写，紧凑偏移表（常见情况） | 结构体约 450 字节（含嵌入的 288 字节偏移表和 32 字节摘要）+ stub_pcs |
| 可写，紧凑偏移表 | 同上 + 1 KiB 副本 |
| 非紧凑偏移表 | 再加 512 字节或 1 KiB 的偏移表 |

`tests/arch/aarch64/test_page_metadata.c`（check X）固定了这些不变量：偏移严格递增、以 0 开始、都在主代码区内，`aarch64_shadow_guest_pc` 能把每个偏移和每个桩映射回原 guest 字，展开过大的区域退回 `uint16_t` 布局。

## 第 5 步：映射的每个镜像都提前翻译

设计见 05-engine.md"进度（AOT）"：core 的 `mm_map` 发现可执行的 ELF 文件映射（`ExecHooks.image_mapped`），引擎在线程离开内核时在副本上翻译或载入，安装时只短暂取锁。测量用 `ELFRUN_SHADOW_STATS` 和墙钟时间（中位数，毫秒；4 核机器负载约 15，单次波动可达 ±30%）。

| 程序 | 引擎 | 冷 | 热 | 热启动的运行时翻译块数 |
| --- | --- | --- | --- | --- |
| 动态 glibc hello | shadow | | 6 | 2497 |
| | aot 之前 | 21 | 12 | 1926 |
| | aot 之后 | 76 | 12 | 115 |
| 动态 musl hello（Alpine） | shadow | | 5 | 639 |
| | aot 之前 | 57 | 25 | 48 |
| | aot 之后 | 41 | 6 | 48 |
| python3 `-c pass`（Alpine，3.12） | shadow | | 64（之前 104） | 28550 |
| | aot 之前 | 167 | 178 | 26741 |
| | aot 之后 | 242 | 49 | 1821 |

一路上找到并去掉的开销（python 热启动，当时的数字）：

- **SHA-256**：缓存键要哈希镜像全部代码，软件实现 117 MB/s；改用 SHA-NI（`core/util/sha256.c` 按 CPUID 选择）后 16 MB 从 136 ms 降到 11 ms。
- **条目摘要**：原来每次载入都哈希整个条目（记录加代码）。改为只哈希记录（镜像格式第 4 版），代码由条目只整体写入、按新名替换保证。
- **失效扫描**：每次 `munmap` 都遍历全部块找要失效的。`invalidate_range_locked` 先看范围里有没有可执行区域（`holds_code`），没有就跳过。python 热启动 425 → 136 ms，shadow 也受益（131 → 90 ms）。
- **安装开销**：逐块建 `X86Block` 和链接记录，libpython 15.5 万块约 25 ms。改为镜像表按需登记（上文第 3 步剩下的问题 1），安装与镜像大小无关，`metadata_bytes` 4.8 MB → 0.6 MB。
- **入口点**：只用符号时 glibc hello 还有 1316 个块在运行时翻译（ld.so 没有符号表，IFUNC 变体是 static）。加上 `.eh_frame_hdr` 的 FDE 起点后降到 115。

稳态（`tests/perf/calls.c`、1M 项 qsort 回调，动态 glibc 和 musl）在噪声之内没有差别。冷启动更慢：整库翻译（glibc 的 libc 8.8 万块、libpython 15.5 万块），每个库的每个版本只付一次。

## 第 6 步：AOT 冷启动和位置无关的条目

设计见 05-engine.md"进度（AOT 冷启动和位置无关的条目）"：缓存未命中的镜像交给引擎线程在后台翻译，guest 不等；进程先结束时由脱离实例的副本做完；条目与位置无关（翻译器第 11 版、镜像格式第 5 版），键不含加载地址；键和条目头还含翻译器的构建标识（`X86_TRANSLATOR_BUILD`）。

启动时间（毫秒，中位数和最小–最大，各 7 次；4 核机器与其他任务共用，噪声大）：

| 程序 | shadow | aot 冷 之前 → 之后 | aot 热 之前 → 之后 |
| --- | --- | --- | --- |
| 动态 glibc hello | 9.7 | 87.3 → 21.2 | 13.7 → 14.3（交错复测；锁下那组 24.5 是噪声） |
| 动态 musl hello（Alpine） | 8.8 | 23.4 → 7.8 | 8.7 → 8.1 |
| python3 `-c pass`（Alpine） | 76.5 | 209.1 → 未测 | 54.4 → 未测 |

缓存跨地址命中：hello 填缓存后跑多链接 libm、libresolv 的程序（libc 换了地址），共有的 3 个镜像之前命中 2 个（libc 的 79707 块重新翻译），之后 3 个；`dlopen` 的库换地址（`tests/linux/dlopen.c` 的 `shift`）之前 5 个镜像命中 4 个，之后 5 个。

剩下的：python 的之后两行；冷启动仍比 shadow 多约一倍（glibc 21 对 10 ms），多出的是为后台作业复制和哈希镜像代码、与 guest 争 CPU 的后台线程和退出时 fork 副本；Windows 没有 `run_apart`，退出时等后台翻译做完。

## 第 7–13 步的候选项

第 7–13 步按下面这张表逐项做 A/B（每项的结果在对应的步里）。"第 N 项"指这张表的行。

| 项 | 引擎 | 做法 | 主要受益的负载 | 代价 / 风险 |
| --- | --- | --- | --- | --- |
| 0 | 两者 | perf map、计数版构建、机制微基准 | 全部（诊断用） | 很低 / 无 |
| 1 | aarch64 | 每个站点内联查找；RET 翻成 `ret x26`，BL 翻成宿主 `bl` 加每站点的桩，与硬件返回栈配对 | arm64 上的 fib、unwind、py-* | 中 / 中（代次和 `isb` 的不变式） |
| 2 | x86-64 | 首个目标内联比较，加可打补丁的 `jmp rel32` | fib、unwind、py-calls | 中 / 中（复用 `link_block` 的补丁协议） |
| 3 | x86-64 | 跨 Jcc 和无条件 jmp 构造超块，删掉 Jcc 的双跳转 | interp、py-dicts、py-calls、fib | 中 / 低到中 |
| 4 | aarch64 | 在第 1 项之上加 (guest 返回地址, 宿主返回 PC) 的返回栈 | arm64 上的 py-*（多态返回） | 中高 / 中 |
| 5 | x86-64 | 缩短命中路径：经寄存器跳到目标块的恢复前缀，去掉目标的暂存和 `jmp [mem]` | dispatch、interp、py-* | 低到中 / 中（转向要认得新形状） |
| 6 | x86-64 Windows、macOS | 去掉块入口的轮询（移植单步引导，或只在回边轮询） | wine 下的全部 cpu 负载 | 低到中 / 中 |
| 7 | x86-64 | 只读跳转表的"翻译跳转表"；ret 的二路单元格 | interp、py-*（看计数） | 中 / 中 |
| 8 | 两者 | 出口桩移到冷区，按 32 字节规则摆分支；可写（JIT）代码也链接并登记解链 | py-*；JIT 类应用 | 低到中 / 低到中 |

表外还记下的，都要先有数据再决定：

- **查找表占数据缓存。** 把翻译器各部分的耗时加起来解释不了全部减速：查找表挤占数据缓存，应用自己的代码也因此变慢，缓存越大的机器越小。间接目标表约 8K 项就拿到几乎全部命中，再大没有好处；小表加未命中时再探一次，与大表接近。x86-64 的表是 64K 下标 × 2 路 × 8 字节 = 1 MiB，python 的热代码约 7 MB，两者在 L2 里竞争。有 PMU 时数 L1D、L2 的缺失（90-known-defects.md"引擎待办"的 PMU 一项顺带测）。缩表受"不改标志位"限制：下标只能取 8 位或 16 位，可选的只有"单路 64K"或现状。
- **排序随微架构变。** 比较后直接跳转、每个站点内联查找、与硬件返回栈配对，三者的相对收益都由 CPU 的间接分支预测器决定：返回栈配对在一种老的 ARM 核上完全无效；对前两个目标内联比较，在预测器弱的核上平均约 5%，强的核上不到 1%。所以第 7、14 步的真机计时至少要两种微架构（Apple M 系列和一台 Windows ARM64），返回环、内联目标点和 `SHADOW_INLINE_MISSES` 的阈值都要能经 `--debug` 单独关掉，同一个二进制做 A/B。
- **返回环失配时有界地往下找。** 不立刻作废整个环，往下查最多 4 项，找到就弹到那一层：正是 longjmp 和异常展开跳回祖先帧的情形，之后的返回仍然命中（硬件返回栈此后仍错位，省的是查找，不是误预测）。受益的是 unwind 和 C++ 异常。
- **失效时只封住旧的返回落点。** 在被丢弃的翻译的返回落点写一条陷入指令，有线程返回到那里时由故障处理送回引擎，环里其余的项照旧。今天任何一次失效都作废所有线程的环，JIT 类负载会反复清掉返回预测。代价是每个落点要登记、bank 回收前这些字不能复用；先用计数版数一数失效之后 `ret_lookup` 多了多少。

评估过、不做的：

- **调用时写入、按被调函数索引的返回槽**：能让多态返回命中，但最后一跳仍是间接跳转，递归会冲突（15–22% 的返回退回查找）；收益上界与第 7 项的二路单元格相同，python 上不到 5%。
- **把翻译后的地址放到 guest 栈上、`ret` 不翻译**：最快的返回方案，但破坏 C++ 异常、setjmp/longjmp 和读 PC 的位置无关代码，违反"guest 看到原样的 Linux 语义"。
- **假定调用约定**（`ret` 时调用者保存的寄存器已死、借来当暂存，或跨间接跳转不保存标志位）：手写汇编上不成立。
- **要解释器加注解的"逻辑 PC" trace**：是为一个程序做的变通。

## 第 7 步：aarch64 的调用、返回和间接分支

对应候选项的第 1、4 项和第 8 项的 aarch64 部分。**只验证了正确性（编译检查和 qemu-aarch64 下的单元测试），还没有在真实 ARM 硬件（Apple Silicon、Windows ARM64）上计时**；下面的"预期"都是推断。

之前：guest 的 BR、BLR、RET 都把目标放进 x26，跳到所在 bank 头部共用的查找（`FN_BANK_INDIRECT`），以同一条 `br x16` 结束，所有间接分支共用一个预测项；BL 和 BLR 先用 `movz/movk` 把 guest 返回地址写进 x30 再跳转，RET 也走那条 `br`，宿主的返回地址栈完全用不上。

寄存器沿用现有约定（`shadow_abi.h` 开头有完整说明）：x18 是平台寄存器，从不碰，guest 的 x18 在线程状态里（虚拟）；x26 是引擎的临时寄存器；x27 是 `fixed_bias`；x28 指向 `AArch64ThreadState`；guest 的 x26–x28 也是虚拟的。查找借用 x16、x17，先存进 `FN_SCRATCH0/1`。宿主不能为线程打开 Arm 的影子栈（GCS），因为翻译代码的 `ret` 不回到它自己的 `bl`。

**每个分支自己的查找（第 1 项）**。BR、BLR、RET 在页代码里只是一条分支，跳到页代码之后它自己的桩（`shadow_emit.c` 的 `emit_site_stubs`）。桩内联查找（`emit_lookup`，约 24 条指令，注释里有完整序列）：按 `FN_TABLE_BASE` 取区域指针（地址依赖保证看到发布前写入的页内容，不需要 `ldar`）、比较 guest 区域、比较页的 `lookup_gen` 和线程的 `seen_gen`、从嵌在页开头的紧凑偏移表算出目标、加上 `shadow_base`，最后以它自己的 `br x26`（RET 是 `ret x26`）结束。少见情况仍交给 bank 头：`FN_BANK_HIT`（线程还没和这页同步过，要先 `isb`；或页的偏移表不紧凑，此时 `lookup_gen` 是 `FN_LOOKUP_GEN_NEVER`，永远走这里），`FN_BANK_MISS`（表里没有，交给引擎）。

**调用变成宿主调用（第 1 项）**。guest 的 BL 和 BLR 在页代码里是一条宿主 `bl`，跳到自己的桩，于是宿主 x30 和硬件返回地址栈里是 `bl` 的下一条，也就是 guest 下一条指令翻译的开头。桩把 x30 改成 guest 返回地址（guest 在 x30 里看到的永远是它自己的返回地址：宿主地址只在 `bl` 和桩的头几条指令之间存在，那里不是安全点，异步信号不会在那里停下），然后 BL 直接跳到目标（不可写页的页内目标是页内分支，否则经交叉桩，可链接），BLR 做上面的内联查找。`BLR x30` 的目标在 `bl` 之前存进 `FN_BRANCH_TARGET`。guest 的 RET 以宿主 `ret` 结束，返回到 guest 返回地址的翻译，正好是硬件返回地址栈预测的地址。

**返回栈（第 4 项）**。每个线程在 `AArch64ThreadState` 里有 64 项的环（`FN_RET_STACK`，每项 16 字节：guest 返回地址、它的翻译的宿主地址；`FN_RET_TOP` 是最新一项的字节偏移，所以线程状态不需要特别对齐）。调用的桩在改 x30 之前把这一对压进环（8 条指令加 `movz/movk`）。`RET xN` 的桩先比较环顶的 guest 地址和 xN（`orr x26, x26, xN, lsl #63` 让奇数的 xN 永远不匹配，奇数 guest 地址因此可作"作废"标记）：相同就弹出并 `ret` 到环里的宿主地址（15 条指令，两次依赖加载）；不同就把环顶标为作废（不弹出，作废项不会被任何返回弹过，所以更早的项也一并失效，等于 O(1) 清空），再做内联查找。经虚拟寄存器或 xzr 的 RET 只查找。正确性不依赖环与 guest 栈同步：每一项都是"guest 地址 → 它的翻译"，只要这个翻译还在就是对的。所以失配（被调用者返回到别处、经别的寄存器返回、longjmp 越过多层栈帧）只是走查找，递归深于 64 层时环回绕，留下的项仍然是对的。

环里的宿主地址在引擎丢弃或替换翻译、退役 bank 时过期：这些地方设置 `returns_stale`，在本次操作释放引擎锁之前 `drop_return_stacks` 把所有正在翻译代码里运行（pinned）的线程的环全部标为作废，并把 `return_gen` 加一；其他线程下次进入翻译代码时（`pin_entry`）比较自己的 `ret_gen` 后清空。这和页表项的失效同在一次加锁操作里完成，所以与 guest 通过内存同步的线程不会再返回进旧代码；bank 只在所有线程重新进入之后才释放，那时它们的环已经清空。fork 的子进程同样重来。另外，恢复的上下文如果不是从上次保存处继续（信号处理函数、sigreturn、重启的系统调用、新线程、新程序，见 `aarch64_shadow_load_context`），环也清空：这时 guest 的栈或调用关系变了。

**出口移出热代码，分支可达性（第 8 项的 aarch64 部分）**。系统调用（`SVC #0`）和各种陷入（BRK、非 Linux 的 SVC、翻译器不支持或 guest CPU 没有的指令）原来在页代码里展开成最多七个字，现在也只是一条 `b` 到自己的桩。翻译代码到 bank 头的每条 `b` 都检查 ±128 MiB，超出则翻译失败而不是跳错；引擎在编译期断言 bank（不可写代码 64 MiB、可写代码 1 MiB）在 `b` 的范围内、一次翻译的预留（`FN_MAX_TRANSLATION_WORDS`，每条 guest 指令 64 个字，RET 的桩最长，47 个字）在 CBZ/B.cond 的 ±1 MiB 内，所以不需要跳板（veneer）。链接直接分支本来就检查 `b` 的范围。

**翻译器版本**。aarch64 的翻译从不持久化（没有 AOT 缓存，快照也不保存引擎的翻译，见 `core/snapshot/snapshot.h`），所以没有翻译器版本或构建标识需要递增；改变的只是同一次运行里的代码格式。

测试（check X，`tests/arch/run.sh aarch64`，guest 程序在 qemu-aarch64 的 cortex-a57、neoverse-n1、max 三种 CPU 上运行）：

- `tests/arch/aarch64/guest_call_return.c`：测试自带一个最小引擎，按需翻译用汇编写的 guest 程序，分三种页（不可写、可写、非紧凑偏移表）各跑一遍：匹配的调用和返回、3000 层的递归（跨两个区域互相调用）、被调用者返回到别处和经别的寄存器返回、setjmp 之后 50 层深的 longjmp 再继续调用、在调用链最深处丢弃全部翻译（旧代码覆盖成 UDF，环若没清空就会执行 UDF 而崩溃；去掉清空确实崩溃）、经 x9、x16、x17、x18、x26、x30 的 BLR 跳到 256 个目标、经 x16、x17、x26、x30 的 BR 跳表；检查结果、x30 里的 guest 返回地址（BL 和 BLR x30 之后）、x15–x17、NZCV、sp，以及热身后不再调用引擎；清空页表后，60 层和 1000 层的递归只有一次引擎调用（返回到没有对应调用的 `guest_exit`），即返回全部由环完成。
- `tests/arch/aarch64/test_page_metadata.c`：调用点在页代码里是一条宿主 `bl`、其余是一条 `b`，桩的开头（压环、弹环、虚拟寄存器的读取）和结尾（`ret x26`/`br x26`），桩能映射回 guest 指令；系统调用和陷入是一条 `b`；bank 头超出 ±128 MiB 时翻译失败。
- 原有的 `guest_branch_dispatch.c`（bank 头的直接分支路径，含 `uint32_t` 偏移表）、`guest_isa.c`（陷入在自己的 pc 停下）、`guest_safe_point.c` 照常通过。

在真实硬件上计时（尚未做）。在第 7 步之前的提交（`f0ce8a3`）和之后各构建一次 worker，用 `zig cc -target aarch64-linux-musl -O2 -static tests/perf/calls.c -o calls` 构建 guest 程序：

- Apple Silicon：`sh runtime/build.sh OUT`，然后 `hyperfine --warmup 3 -N 'OUT/elfrun run calls fib' 'OUT/elfrun run calls dispatch' 'OUT/elfrun run calls interp' 'OUT/elfrun run calls unwind'`（`calls` 自己也打印各负载的耗时）；`--debug shadow-stats` 打出 `indirect_misses`，应与之前相同。分支失配用 Instruments 的 CPU Counters 对比 `BRANCH_INDIR_MISPRED_NONSPEC`、`BRANCH_RET_INDIR_MISPRED_NONSPEC`。
- Windows ARM64：`sh runtime/tools/build_windows.sh OUT --arch aarch64 --zig ZIG`，在 Windows ARM64 上 `hyperfine --warmup 3 -N 'OUT\elfrun-arm64.exe run calls fib'`（其余负载同上），失配用 WPR 的 PMU 源（`wpr -pmcsources` 列出的 `BranchMispredictions`）。
- 预期（未验证）：`fib`、`unwind`（大量 call/ret）和 `dispatch`、`interp`（间接调用、跳表）获益；`unwind` 的 longjmp 会让环失配，退回查找，不应比之前慢。

## 第 8 步：分支的测量工具、基线和命中率

先做候选项的第 0 项，补测量手段，再按 x86-64 的各项逐项 A/B（aarch64 部分见第 7 步）。

- **perf map**：`--debug shadow-perfmap`（原 `ELFRUN_SHADOW_PERFMAP=1`）时 Linux worker 写 `/tmp/perf-PID.map`（worker 进入笼子之前就打开，笼子里不开路径：没有 Landlock 的笼子在第一个 `open` 就以 `SIGSYS` 杀掉进程，以前单用这个开关时就是这样死的；有 Landlock 时 `/tmp` 不归 worker 写。于是实例里各进程都写第一个 worker 的那份，共享银行里的代码在各进程地址相同，要按子进程的 PID 给 perf 用就把它链接成 `/tmp/perf-CHILD.map`；`--debug no-seccomp` 或 `--unsafe` 时每个进程仍各写各的），把每个块的块体、内联查找、出口桩和银行桩分别命名为 `shadow.KIND.RIP`（`X86ShadowHost.name_code`）。银行是 memfd 映射，perf 不会对它套用 map，所以 `bench.py run --perf-record` 自己按 map 归类样本，报告各类所占比例。
- **计数版**：`EXTRA_CFLAGS=-DX86_SHADOW_COUNTERS=1` 构建的引擎在翻译代码里数每个 ret、间接 call、间接 jmp 和可变块出口是怎么找到目标的（内联比较、单元格、查找表、调度器），`ELFRUN_SHADOW_STATS` 打印一行 `counts`。只用来读命中率，它的时间没有意义；正常构建生成的代码不变。
- **机制微基准**（`calls.c`）：`ret-mono`（一个叶函数只从一处调用）、`ret-poly`（同一个叶函数轮流从 8 处调用）、`ind-fixed`（目标不变的间接调用）、`ind-rotate`（8 个目标固定轮转的间接调用）、`jcc`（只有可预测条件分支、没有调用的循环）。两两之差隔离一种机制。
- **A/B**：`bench.py run --worker LABEL=PATH`、`--wine-worker LABEL=PATH` 把别的构建加成配置 `vmia-LABEL`、`vmia-wine-LABEL`，`--configs` 只留指定的配置；各配置的重复交错进行。每一轮是一次 `bench.py run --matrix main --cases cpu`，所有被比较的构建同在一轮里，至少 3 轮；整个运行持有检查用的 `flock` 锁，与同一机器上其他任务的检查错开。采纳的标准：在目标负载上每一轮都赢，且差超过两倍噪声（CV）；**以真实程序（python 等应用负载）的数据为准**，机制微基准只用来定位原因。真实负载变快时，个别微基准的退步记录在案、作为后续优化的方向，不构成回退的理由；真实负载变慢才回退（第 11 步起按此执行）。

**基线**（`f0ce8a3` 加上测量工具，毫秒，3 轮中位数的中位数；wine 一列是 Windows worker 的 engine-test 构建在 wine 下运行）：

| 负载 | native | Linux | wine |
| --- | --- | --- | --- |
| fib | 18.4 | 34.6 | 59.2 |
| dispatch | 130.2 | 210.8 | 239.6 |
| interp | 132.6 | 150.7 | 250.7 |
| unwind | 44.8 | 103.2 | 172.9 |
| ret-mono | 43.8 | 58.2 | 114.6 |
| ret-poly | 56.6 | 115.0 | 122.6 |
| ind-fixed | 50.2 | 93.8 | 148.8 |
| ind-rotate | 62.8 | 131.6 | 201.4 |
| jcc | 136.3 | 229.6 | 519.2 |

**命中率**（计数版，基线；每项是次数）：

| 负载 | ret 单元格 | ret 查表 | call 单元格 | call 查表 | jmp 单元格 | jmp 查表 | 进调度器 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| fib | 14.93M | 0 | | | | | 69 |
| dispatch | 20.00M | 0 | 4.38M | 15.62M | | | 74 |
| interp | 8.00M | 0 | | | 0 | 68.00M | 80 |
| unwind | 33.00M | 2.00M | | | 1.00M | 0 | 74 |
| ret-poly | 0 | 50.00M | | | | | 80 |
| python（pyloop） | 6.94M | 1.93M | 2.81M | 0.32M | 4.99M | 1.93M | 9709 |

读法：

- 查找几乎从不落空（进调度器的次数可以忽略），开销在命中路径本身：每次 ret 和间接分支都要经单元格或查表，最后以 `jmp [rsp-160]` 间接跳转。单态站点（fib、ret-mono、ind-fixed）的单元格命中率是 100%，这正是第 9 步要变成直接跳转的部分。
- python 的 ret 有 22% 落到查表（多态返回），jmp 有 28%（解释器的分派）。候选项第 7 项的"ret 二路单元格"最多能把这 1.93M 次查表变成单元格命中，按每次约 2 ns 算省 4 ms，不到 py-dicts 的 5%。
- **代码摆放的敏感度**：第 12 步的第一版给每个有内联目标站点的块多发了一个从不执行的桩（几十字节，只改变后面块的位置）。Linux 上这一改动在两轮里都让 `jcc` 慢 30–33%、`ind-rotate` 慢 24%，`unwind` 快 6–7%，每轮 CV 都在 5% 以内；而代码完全相同的两个构建（第 12 步改成只在需要它的宿主上发这个桩之后，Linux 上的第 11、12 步）实测在 ±1% 以内。也就是说，这台机器上同一段热代码换个位置，单个微基准就能差出 ±30%，与这里要测的效应同一量级。所以下文只把多轮一致、且有机制解释（计数版或指令序列能说明）的变化当作改动的效果；单个负载上 10% 以内的变化，若方向随无关的布局改动翻转，就当作布局噪声。

## 第 9 步：首个目标内联比较（候选项第 2 项，采纳）

不可变块里的每个 `ret`、间接 `call` 和间接 `jmp`，在单元格探测之前先把目标与该站点第一次去过的目标比较（`shadow_emit.c` 的 `emit_inline_compare`）：

```
      lea rcx, [rcx + D]    D：首个目标取负，学到之前是 X86_INLINE_UNLEARNED
      jrcxz hit
      nop
  A:  jmp learn             站点的学习桩
  hit:
      mov rcx, [stage]      恢复 guest rcx（和 RSP）
  B:  jmp <首个目标的块>     未链接时指向命中桩（Linux：查找）
  lookup:                   原来的单元格和查表
```

命中时是一条引擎打补丁的直接 `jmp rel32`，没有间接跳转。D 和 A、B 的 rel32 都在 4 字节边界上，各由一次 4 字节存储改写；D 只在学到时写一次，且先于 B，所以任何线程看到的新旧组合都不会跳错（引擎 `learn_site`）。B 的链接与直接出口一样登记 `DirectPatch`，失效时撤回到翻译时的去处：RSP 下移的宿主（Windows）是命中桩，它带着首个目标进引擎，引擎再链接一次；Linux 是查找。一路改了三版，第三版没有采纳。

**第一版**：学到之后 A 改指向查找。两轮（毫秒，括号里是每轮相对之前的变化）：

Linux：

| 负载 | 之前 | 第一版 |
| --- | --- | --- |
| fib | 35.1 | 36.6 (+6/+3%) |
| dispatch | 210.6 | 189.1 (-10/-10%) |
| interp | 152.3 | 181.8 (+21/+18%) |
| unwind | 103.7 | 87.5 (-15/-16%) |
| ret-mono | 58.1 | 44.9 (-23/-23%) |
| ret-poly | 117.2 | 95.7 (-18/-19%) |
| ind-fixed | 96.6 | 67.8 (-27/-32%) |
| ind-rotate | 133.7 | 118.5 (-12/-11%) |
| jcc | 231.4 | 218.5 (-5/-6%) |
| py-calls | 12.4 | 12.4 (-0/+0%) |
| py-dicts | 108.2 | 112.2 (+3/+4%) |

wine：

| 负载 | 之前 | 第一版 |
| --- | --- | --- |
| fib | 60.2 | 57.6 (-4/-4%) |
| dispatch | 239.1 | 221.1 (-7/-8%) |
| interp | 248.8 | 266.9 (+8/+7%) |
| unwind | 176.1 | 157.3 (-11/-10%) |
| ret-mono | 115.2 | 101.7 (-11/-12%) |
| ret-poly | 122.6 | 149.5 (+21/+22%) |
| ind-fixed | 149.3 | 122.6 (-18/-18%) |
| ind-rotate | 205.7 | 184.9 (-9/-11%) |
| jcc | 520.9 | 472.2 (-9/-10%) |

单态的 ret 和间接调用快了 10–30%，但 interp 在 Linux 上慢 18–21%，ret-poly 在 wine 上慢 22%。interp 的分派 `jmp` 和 ret-poly 的 `ret` 是多态站点：每次都多做一次比较、一个难预测的 `jrcxz` 和一次跳转。

**第二版，多态站点跳过比较**：A 一直指向学习桩，引擎在桩前的一个字里数"不是首个目标"的次数，到 `SHADOW_INLINE_MISSES`（4，`arch/inline_site.h`）次，或首个目标无法链接时，把比较的前两个字节一次写成 `jmp rel8`，直接跳到查找（`x86_64_inline_skip`；这两个字节与前一字节同在一个对齐的 4 字节字里，仍是一次 4 字节存储）。3 轮：

Linux：

| 负载 | 之前 | 第二版 |
| --- | --- | --- |
| fib | 34.6 | 32.2 (-8/-7/-8%) |
| dispatch | 210.8 | 201.2 (-4/-5/-5%) |
| interp | 150.7 | 171.1 (+14/+14/+12%) |
| unwind | 103.2 | 114.1 (+10/+10/+11%) |
| ret-mono | 58.2 | 45.3 (-22/-24/-22%) |
| ret-poly | 115.0 | 87.0 (-25/-24/-25%) |
| ind-fixed | 93.8 | 67.2 (-28/-29/-28%) |
| ind-rotate | 131.6 | 111.3 (-15/-16/-15%) |
| jcc | 229.6 | 237.6 (+2/+3/+4%) |
| py-calls | 12.1 | 12.4 (+2/+5/+4%) |
| py-dicts | 97.3 | 103.1 (+0/+7/+6%) |

wine：

| 负载 | 之前 | 第二版 |
| --- | --- | --- |
| fib | 59.2 | 55.5 (-6/-6/-7%) |
| dispatch | 239.6 | 233.8 (-2/-2/-3%) |
| interp | 250.7 | 239.8 (-2/-5/-4%) |
| unwind | 172.9 | 161.2 (-7/-6/-7%) |
| ret-mono | 114.6 | 102.2 (-11/-11/-11%) |
| ret-poly | 122.6 | 137.4 (+13/+12/+12%) |
| ind-fixed | 148.8 | 124.3 (-16/-16/-17%) |
| ind-rotate | 201.4 | 183.7 (-10/-9/-8%) |
| jcc | 519.2 | 510.4 (-1/-2/-1%) |

interp 的分派站点被跳过了（计数版 `jmp_inline=1`），interp 仍慢 12–14%，unwind 慢 10%，wine 的 ret-poly 慢 12%。跳过路径上，查找从暂存槽（或 guest 栈）重新读目标，这次读夹在目标和单元格比较之间，正好在多态站点会预测失败的那条分支的依赖链上。

**第三版，目标留在 rcx（未采纳）**：跳过路径直接 `mov rax, rcx`，不再从暂存槽重新读目标；同时所有宿主都发命中桩，B 未链接时一律指向它。相对第二版（与第 11、12 步叠在一起测，3 轮）：

Linux：

| 负载 | 第二版 | 第三版 |
| --- | --- | --- |
| fib | 23.0 | 23.3 (+2/+2/+1%) |
| dispatch | 198.6 | 199.9 (+1/+1/+0%) |
| interp | 149.9 | 150.6 (+0/+0/+0%) |
| unwind | 73.7 | 62.6 (-15/-15/-15%) |
| ret-mono | 44.3 | 44.3 (-0/+0/+0%) |
| ret-poly | 93.8 | 96.7 (+3/+3/+3%) |
| ind-fixed | 67.1 | 67.4 (+0/+1/+0%) |
| ind-rotate | 116.6 | 134.1 (+14/+15/+15%) |
| jcc | 146.2 | 148.1 (+1/+2/+2%) |
| py-calls | 9.4 | 9.5 (+0/+0/+1%) |
| py-dicts | 68.6 | 70.3 (-0/-1/+3%) |

wine：

| 负载 | 第二版 | 第三版 |
| --- | --- | --- |
| fib | 21.7 | 24.6 (+14/+13/+13%) |
| dispatch | 197.6 | 197.6 (+0/+1/+1%) |
| interp | 159.9 | 161.6 (+1/+0/+0%) |
| unwind | 73.8 | 79.5 (+8/+8/+8%) |
| ret-mono | 46.1 | 46.0 (-0/+0/-0%) |
| ret-poly | 93.6 | 107.1 (+15/+14/+14%) |
| ind-fixed | 67.7 | 67.4 (+0/+0/-0%) |
| ind-rotate | 123.7 | 131.2 (+7/+6/+6%) |
| jcc | 127.0 | 113.6 (-12/-10/-11%) |

它要改的那条路径（ret-poly 的站点都被跳过）没有变快：Linux 慢 3%，wine 慢 14–15%。其余的变化落在不经过改动指令的负载上：wine 的 fib（单态，比较命中）慢 13%、jcc（热循环里没有内联站点）快 11%，Linux 的 unwind 快 15%、ind-rotate 慢 15%，都是第 8 步说的布局效应。第二版叠上第 11 步之后，interp 已与基线持平（149.9 对 149.6 ms），第三版要追回的退步不复存在。不采纳。

**一个潜伏错误（修正，采纳）**：第二版的 B 撤链后回到查找，但查找假设 RSP 已下移，并按 RSP 重新读目标，而到 B 时 RSP 已恢复。Linux 的 `stage_lowering` 是 0，这样没有问题；Windows（160）上会读错槽，跳到错误的地址。现在 RSP 下移的宿主和做解链的宿主都发命中桩，B 未链接时指向它；引擎撤链时回到它，从它重新链接，不能链接就跳过比较。Linux 上生成的代码与第二版逐字节相同，Windows 上只有 B 的初值不同（命中桩本来就有），所以性能沿用第二版的数字。翻译器测试新增"学到首个目标、B 未链接"的情形；去掉命中桩，它在栈上有宿主帧的情形下失败。

python（pyloop）里 4450 个站点学到首个目标，3112 个链接，2431 个后来被跳过；计数版的内联命中率：ret 12%、call 30%、jmp 6%。

## 第 10 步：缩短命中路径（候选项第 5 项，未采纳）

原型：每个块前加 8 字节前缀 `mov rdx, [rsp+stageRDX]`，命中后 `lea rdx, [rdx+16]` 再 `jmp rdx` 跳到前缀，省掉目标存储和 `jmp [rsp-160]` 前的那次加载。两轮（相对第 9 步第一版，毫秒）：

| 负载 | 第 9 步第一版 | 原型 |
| --- | --- | --- |
| fib | 36.6 | 37.2 (+2/+1%) |
| dispatch | 189.1 | 188.1 (-1/-0%) |
| interp | 181.8 | 182.4 (+0/+0%) |
| unwind | 87.5 | 95.4 (+9/+9%) |
| ret-mono | 44.9 | 45.4 (+1/+1%) |
| ret-poly | 95.7 | 96.2 (+0/+1%) |
| ind-fixed | 67.8 | 68.1 (-0/+1%) |
| ind-rotate | 118.5 | 107.6 (-11/-8%) |
| jcc | 218.5 | 252.0 (+15/+15%) |
| py-calls | 12.4 | 12.8 (+4/+2%) |
| py-dicts | 112.2 | 116.4 (+4/+4%) |

只有 ind-rotate 稳定快约 9%，jcc 慢 15%、unwind 慢 9%，其余在噪声内。原型还不完整：Linux 的单步引导（`x86_64_staging_jump`）不认识新序列；Windows 上 `frames_on_stack` 的暂存槽在 RSP 下方 160 字节，前缀读它之前宿主可能已经在那里建了异常帧，要另找位置。收益不一致，风险不小，不采纳。

## 第 11 步：跨 Jcc 的超块（候选项第 3 项，采纳）

块在条件分支处不再结束：只要块里还有出口的余地（`X86_MAX_BLOCK_EXITS` 从 4 放宽到 8），Jcc 翻成一条 4 字节对齐的 `jcc rel32` 指向被跳转出口的桩，然后继续翻译落空路径（`shadow_emit.c` 的 `emit_exit_jcc`）。引擎像链接出口的 `jmp` 一样链接它：`DirectPatch` 的位置改为 rel32 字段的地址（`0f 8x` 和 `e9` 都对齐在 4 字节边界上），链接和撤销仍是一次 4 字节存储。以前每个 Jcc 都是"反转的短 Jcc 跳过一条 `jmp rel32`，加另一条 `jmp rel32`"，落空方向要多走一次跳转。

Linux（毫秒，括号里是每轮的变化）：

| 负载 | 第 9 步 | 超块 |
| --- | --- | --- |
| fib | 32.2 | 23.3 (-27/-28/-28%) |
| dispatch | 201.2 | 203.0 (+1/+1/+1%) |
| interp | 171.1 | 150.6 (-12/-12/-12%) |
| unwind | 114.1 | 75.2 (-34/-34/-34%) |
| ret-mono | 45.3 | 44.1 (-3/-2/-2%) |
| ret-poly | 87.0 | 93.3 (+8/+8/+7%) |
| ind-fixed | 67.2 | 67.2 (+1/-0/-0%) |
| ind-rotate | 111.3 | 118.7 (+7/+6/+7%) |
| jcc | 237.6 | 146.6 (-38/-38/-38%) |
| py-calls | 12.4 | 9.4 (-23/-26/-25%) |
| py-dicts | 103.1 | 70.3 (-30/-33/-32%) |

wine：

| 负载 | 第 9 步 | 超块 |
| --- | --- | --- |
| fib | 55.5 | 44.5 (-20/-20/-19%) |
| dispatch | 233.8 | 233.8 (-0/-1/+0%) |
| interp | 239.8 | 192.1 (-21/-20/-20%) |
| unwind | 161.2 | 128.9 (-20/-20/-20%) |
| ret-mono | 102.2 | 102.4 (+0/+0/+0%) |
| ret-poly | 137.4 | 159.6 (+17/+16/+15%) |
| ind-fixed | 124.3 | 121.2 (-3/-3/-2%) |
| ind-rotate | 183.7 | 189.8 (+4/+3/+2%) |
| jcc | 510.4 | 277.4 (-46/-45/-46%) |

ret-poly 和 ind-rotate 三轮都变慢：Linux 上 7–8% 和 6–7%，wine 上 15–17% 和 2–4%。这两个微基准的目标轮转，靠分支历史预测；超块去掉了落空方向上的那条 `jmp`，间接分支预测器看到的历史随之改变（推断：没有 PMU，无法证实）。按原来"其他负载不退步"的标准，这一步不该采纳。它在目标负载上快 12–46%，真实的多态程序（python）快 24–32%，所以保留：采纳标准由此改为以真实负载为准（见第 8 步"A/B"），这两项微基准的退步记在这里，留给多目标分支的后续工作。

python 的块数从 38652 降到 19548，翻译代码 7.08 MB → 6.68 MB，块元数据 3.9 MB → 2.1 MB。无条件 `jmp` 的"追进去"没有做：它要求目标的翻译与块共存亡（目标被改写时要失效整个块），收益已被 Jcc 的部分拿到大半。

## 第 12 步：Windows 用解链代替块入口轮询（候选项第 6 项，采纳）

Windows 上翻译代码不能单步到安全点（单步异常的帧建在 guest RSP 下方），所以每个块入口都轮询一个标志。**上界**：把轮询编译掉（只能跑单线程基准）：

| 负载 | 轮询 | 不轮询（上界） |
| --- | --- | --- |
| fib | 59.2 | 41.2 (-30/-31/-31%) |
| dispatch | 239.6 | 214.8 (-10/-10/-11%) |
| interp | 250.7 | 164.1 (-34/-35/-34%) |
| unwind | 172.9 | 107.4 (-38/-38/-38%) |
| ret-mono | 114.6 | 63.7 (-44/-44/-45%) |
| ret-poly | 122.6 | 84.0 (-31/-32/-31%) |
| ind-fixed | 148.8 | 96.2 (-35/-35/-35%) |
| ind-rotate | 201.4 | 130.4 (-35/-35/-35%) |
| jcc | 519.2 | 262.2 (-49/-50/-50%) |

轮询本身占 wine 下 30–48%，远超噪声，所以做了。做法是解链：宿主提供 `pause_thread`/`resume_thread`（Windows：`SuspendThread` 加 `GetThreadContext` 取 RIP），每次 kick 唤醒一个 diverter 线程，它在引擎锁下暂停每个被要求停下、正在翻译代码里的线程，找到它所在的块，按重新翻译的结果把块的每个出口 `jmp`/`jcc` 改回指向桩，内联站点的 B 改回命中桩，被跳过的比较恢复成比较，然后让它继续。线程离开这个块的每条路都进引擎，在那里停到安全点。被分流的线程到达之前（`engine.diverting`），引擎不链接任何东西，免得别的线程把出口又链回去。线程正在查找序列里（B 之后，已经过了块的出口）、在两个块之间、或在可变块里时，稍后再暂停一次；可变块仍然轮询。不可变代码的块在这样的宿主上不再轮询。

wine（3 轮，相对第 11 步）：

| 负载 | 第 11 步 | 解链 |
| --- | --- | --- |
| fib | 44.5 | 22.4 (-49/-49/-50%) |
| dispatch | 233.8 | 204.8 (-12/-12/-13%) |
| interp | 192.1 | 166.4 (-13/-14/-13%) |
| unwind | 128.9 | 76.8 (-40/-41/-40%) |
| ret-mono | 102.4 | 47.2 (-54/-54/-54%) |
| ret-poly | 159.6 | 96.8 (-40/-39/-39%) |
| ind-fixed | 121.2 | 69.2 (-43/-43/-43%) |
| ind-rotate | 189.8 | 127.0 (-32/-33/-33%) |
| jcc | 277.4 | 130.2 (-53/-54/-53%) |

Linux 上这一步的代码与第 11 步相同（`pause_thread` 只有 Windows worker 提供），实测差在 ±1.5% 以内。

kick 相关的 wine 冒烟用例（`kick-pthread-kill`、`kick-process-signal`、`kick-blocked-reader`、jit churn）都通过。

**macOS 不适用**：macOS 的 x86-64 worker 由 Rosetta 运行，引擎在那里用 `refresh_code`，所有块都按可变块翻译、不做在位链接（对 Rosetta 来说改写已执行的代码就是自修改代码），没有可解的链，块入口轮询只在首次 clone 之后打开（`x86_shadow_reset_with_polling`）。要去掉它得换一种机制（例如只在回边和查找未命中处轮询），这里没有做，也无法在这台机器上测。

## 第 13 步：候选项第 7、8 项（未做）

- **第 7 项，翻译跳转表和 ret 二路单元格**：第 11 步之后 interp 是原生的 1.1 倍，最多可省约 15 ms；翻译跳转表把单元格和查表换成"越界检查、取表项、比较键"，指令数与现在的查表相当，省的是一次单元格探测，按计数版（第 11 步之后 interp 每轮 56M 次查表）估计在 5% 以内。ret 二路单元格见第 8 步：python 上最多省约 4 ms（不到 5%）。两者都在第 8 步发现的布局噪声之内，测不出来，不做。
- **第 8 项，冷桩外置和 32 字节分支规则**：x86-64 的出口桩已经在块体之后（块体里只有对齐的 `jmp`/`jcc`），链接后不执行。第 8 步的布局敏感度说明摆放确实重要，但正因为如此，在这台没有 PMU 的虚拟机上无法区分"规则起效"和"恰好换了个位置"：同一改动在不同负载上可以是 ±30%。应当在能读前端计数（DSB、分支重定向）的裸机上做。**可写（JIT）代码的链接**要在写监视失效时撤链，涉及可变块的整个失效路径，属于下面"JIT 和自修改代码"一节的范围，这里不做。

翻译器没有版本号要升：AOT 引擎和它的缓存退役后，翻译结果不再落盘，也就没有需要随格式变化的构建标识。

## 第 8–13 步合计

采纳的是第 9 步（第二版加上面的修正）、第 11 步和第 12 步。相对第 8 步的基线（3 轮，与第 9 步第三版的对照同一批测得，毫秒）：

Linux：

| 负载 | native | 之前 | 之后 |
| --- | --- | --- | --- |
| fib | 18.0 | 33.9 | 23.0 (-32/-32/-32%) |
| dispatch | 126.5 | 205.8 | 198.6 (-3/-3/-3%) |
| interp | 132.3 | 149.6 | 149.9 (+0/+1/-1%) |
| unwind | 43.7 | 101.0 | 73.7 (-27/-27/-27%) |
| ret-mono | 43.7 | 58.2 | 44.3 (-24/-24/-24%) |
| ret-poly | 56.5 | 115.0 | 93.8 (-19/-18/-18%) |
| ind-fixed | 50.0 | 93.5 | 67.1 (-28/-28/-30%) |
| ind-rotate | 61.8 | 129.0 | 116.6 (-8/-10/-10%) |
| jcc | 136.8 | 229.4 | 146.2 (-36/-36/-37%) |
| py-calls | 6.2 | 11.9 | 9.4 (-22/-21/-21%) |
| py-dicts | 51.5 | 95.6 | 68.6 (-29/-27/-28%) |

wine：

| 负载 | native | 之前 | 之后 |
| --- | --- | --- | --- |
| fib | 18.0 | 57.4 | 21.7 (-62/-62/-62%) |
| dispatch | 126.5 | 229.1 | 197.6 (-14/-15/-15%) |
| interp | 132.3 | 242.4 | 159.9 (-34/-32/-33%) |
| unwind | 43.7 | 165.7 | 73.8 (-56/-55/-56%) |
| ret-mono | 43.7 | 112.7 | 46.1 (-59/-59/-59%) |
| ret-poly | 56.5 | 118.7 | 93.6 (-21/-22/-21%) |
| ind-fixed | 50.0 | 144.4 | 67.7 (-54/-53/-53%) |
| ind-rotate | 61.8 | 192.3 | 123.7 (-36/-36/-36%) |
| jcc | 136.8 | 502.5 | 127.0 (-75/-75/-75%) |

Linux 上除 interp 持平外都变快，单态的 ret 和间接调用快 24–32%，python 快 21–29%；wine 上全部变快，块入口不再轮询，fib、ret-mono、jcc 快 59–75%，fib 和 jcc 已接近原生。剩下的差距主要在多态站点（ret-poly、ind-rotate、dispatch），它们仍走单元格和查表的间接跳转。

## 第 14 步：第 8–13 步移到 aarch64

x86-64 引擎在第 8–13 步（提交 `d6f06d9..1f755ef`）做了五件事，收益见"第 8–13 步合计"：超块贡献了 jcc 和 fib 的大头；首个目标比较单独做会让个别负载变慢，要和超块一起才划算；多目标的 dispatch、ind-rotate 收益很小；Windows 上去掉轮询收益最大。本步逐项判断它们在 aarch64 上是否适用。与第 7 步一样，**只验证了正确性（qemu-aarch64 下的单元测试）和结构性计数，没有在 ARM 硬件上计时**。qemu 下的计时不能当作性能结论，下面也没有用。

| x86-64 的做法 | aarch64 原来的情况 | 结论 |
| --- | --- | --- |
| 超级块：块穿过条件分支，`jcc rel32` 出口（`cadb7c2`） | 翻译单位是整个 1 KiB 区域，条件分支从不结束翻译。页内的 B.cond、CBZ、CBNZ 直接跳到目标的翻译；页外的是反转条件跳过一条 B，这条 B 到冷桩，引擎把它链接到目标的翻译。无论走哪边，行内都只有一条分支 | **已覆盖**。唯一缺口是页内的 TBZ、TBNZ：它们只有 ±32 KiB 的范围，以前一律写成"反转的 TBZ 跳过一条 B"，向目标走时要经过两条分支。**已改**：能够到目标时（实际上总能）写 TBZ 本身加一条 NOP，够不到时仍用反转形式（`patch_intra_branches`），不需要 veneer |
| 返回和间接分支先与第一个目标比较，命中走链接好的直接跳转（`2604fe4`） | 每个 BR、BLR、RET 都有自己的内联查找，以自己的 `br`/`ret` 结束，所以每个点在预测器里有自己的项（第 7 步）。但是查找本身约 24 条指令，有一串相依的 load：`table_base` → 表项 → 页的 guest 地址和 `lookup_gen`（加上线程的 `seen_gen`）→ 紧凑偏移表的基址和增量 → `shadow_base`。x86 原来是每点一个 cell，只有一次 load，所以这一项在 ARM 上省得更多 | per-site 查找只覆盖了"每点有自己的预测项"，没有覆盖"命中时省掉查找"。**BR、BLR 已做**（见下文"内联目标点"）。**RET 不做**：返回环已经让单一目标的返回走宿主 `ret`，由硬件返回栈预测，x86 的 ret-mono 收益在 ARM 上已经由第 7 步得到 |
| 连续 4 次 miss 后跳过比较（`X86_INLINE_MISSES`） | 没有比较可跳 | **已做**，阈值放在两个翻译器共用的 `arch/inline_site.h`（`SHADOW_INLINE_MISSES` = 4）。跳过后的点只比原来多一条 NOP（x86 多一条 `jmp`） |
| 被跳过的目标经 rcx 交出，加命中桩（`1f755ef`） | 目标本来就在 guest 的 xN 里 | rcx 交接在 ARM 上不需要：查找直接 `mov x26, xN`。命中桩**已采用**：未链接的 B 走点自己的命中桩，经 `FN_BANK_DIRECT` 由引擎重新链接，链接和撤销与直接分支是同一套（`DirectPatch`） |
| Windows 线程用 `pause_thread` 加转移线程解链，不再轮询（`1e736ee`） | aarch64 的翻译代码从不轮询。Windows 上 `kick_thread` 用 SuspendThread 和 GetThreadContext，macOS 上用宿主信号；线程停在某条 guest 指令翻译的起点（`aarch64_shadow_guest_pc_exact`）时，直接把 PC 改到 async 蹦床，否则过一会儿重试 | **已覆盖**，不改。x86 需要轮询，是因为在 Windows 上不能在任意点转向：异常帧会落到 guest RSP 之下。ARM64 上 SetThreadContext 只改 PC，不碰 guest 栈，主代码里几乎每个字都是 guest 指令的起点。这种解链在 ARM 上没有用处，所以也没有和 x86 共用、需要抽到 engine 的部分（x86 的转移线程只解决 x86 Windows 的问题） |
| perf map（`d6f06d9`） | aarch64 引擎只在 macOS 和 Windows ARM64 上运行 | **跳过**：perf map 只给 Linux `perf` 用，Instruments 和 WPR 不读它 |
| 计数构建（`X86_SHADOW_COUNTERS`，`d6f06d9`） | 没有 | **已做** `AARCH64_SHADOW_COUNTERS`，形式与 x86 相同，见下文 |
| `calls.c` 的机制用例，`build_windows.sh` 的 `EXTRA_CFLAGS`（`d6f06d9`） | | **复用**：`d6f06d9` 以原提交合并进来（merge，不是 cherry-pick），以后合并 x86 分支时它是共同祖先，不会出现两份实现。macOS 的 `runtime/build.sh` 也加了 `EXTRA_CFLAGS` |

合并 x86 分支时，x86 的 `X86_INLINE_MISSES` 改成了 `arch/inline_site.h` 的 `SHADOW_INLINE_MISSES`，阈值只在一处定义。

**内联目标点**（`shadow_emit.c` 的"Inline target sites"有完整序列）。只对不可写页里、经 guest 自己的寄存器（不是虚拟寄存器 x18、x26–x28，也不是 BLR x30 的 `FN_BRANCH_TARGET`）的 BR 和 BLR 生效。在 BLR 压环之后，点的桩依次是：

- 入口：一条 B 跳到比较段。跳过之后改成 NOP，直接落进下一部分。
- 原来的内联查找：`mov x26, xN`，然后是查找序列。
- 比较段：`ldr x26, first`（PC 相对的 8 字节字面量）、`eor x26, x26, xN`、`cbnz x26, learn`、`link: b hit`。`hit` 经 `FN_BANK_DIRECT` 让引擎链接 `link`。`learn` 经新的 bank 头入口 `FN_BANK_LEARN`，交给 `aarch64_shadow_resolve_learn`。

命中时的路径是：B、load、EOR、CBNZ、B 到目标的翻译，其中只有一次 load，而且不依赖 x28。

- **形状**：单项比较（PC 相对 load、SUB、CBNZ），比较不改 NZCV；不做多项比较链，ARM 上比较链的误预测更多。第一个目标由引擎学习，学一次之后不再改，不做"每次 miss 就地覆写目标对、得到最近一次目标"的预测器：macOS 的 MAP_JIT 代码页按线程 W^X，翻译代码不能写代码库；翻译又是线程共享的，两个字的无锁更新会被别的线程看到撕裂的组合。命中时到目标是一条链接好的直接 B，不是 `ldr` 加 `br` 的间接分支。
- **阈值的取舍**：只用一项，加上 miss 计数，理由是 x86 实测多目标收益很小，比较链在 ARM 上更差。
- **并发**：引擎在锁内工作，`first` 只写一次（两次 4 字节存储，先写），然后才链接 `link`。别的线程可能看到这些字的任意组合，包括 `first` 的半新半旧：取指和这次 load 之间没有顺序保证。除了学到的目标之外，`first` 可能显示的每个值都是奇数，或者落在用户地址空间之外（初值 `AARCH64_INLINE_UNLEARNED` 是全 1），没有 BR 能在那里执行。代码运行期间被改写的指令只在 B 和 NOP 之间变化，符合架构对"并发修改和执行"的限制；其余被改写的都是数据字。
- **失效**：目标的翻译失效或 bank 退役时，`link` 恢复成 `b hit`，`first` 不变。下一次命中经命中桩，由引擎链接到新的翻译。
- **跳过**：学不到（目标页可写、超出 B 的范围、源 bank 已退役）时立即跳过；否则累计 `SHADOW_INLINE_MISSES` 次别的目标后跳过。已经越过入口的线程仍会走到 `learn`，引擎发现该点已跳过，什么也不做。

**计数构建**（`EXTRA_CFLAGS=-DAARCH64_SHADOW_COUNTERS=1`，Windows 用 `build_windows.sh --arch aarch64`，macOS 用 `runtime/build.sh`）。翻译代码在线程自己的 `AArch64ThreadState.counts`（`FN_COUNTS`）里计数，每次 3 条指令，用一个在该处空闲的寄存器，不改标志。计数项：RET 经返回环、经内联查找、经 bank 头的少见路径；BR/BLR 命中第一目标、经内联查找、经 bank 头。线程离开翻译代码时，引擎把它的计数加进 `aarch64_shadow_stats`。不论是否计数构建，统计都由引擎格式化成一行（`aarch64_shadow_format_stats`）：macOS 在 `--debug shadow-stats` 时打印 `vmia fixed_native ...` 等几行，原有的三行保留，因为测试会解析它们；Windows 在 `--stats` 时打印 `elfrun-win-arm64 stats: ...`。两种构建都计入 `inline_sites`、`inline_misses`、`inline_skips`。

**结构性指标**（qemu-aarch64，计数构建，`guest_call_return` 的小规模 `calls.c` 负载，不可写页，第二遍运行）：

| 负载 | 学到 / 跳过的点 | ret_stack | ret_lookup | jump_inline | jump_lookup |
| --- | --- | --- | --- | --- | --- |
| fib 18 | 0 / 0 | 4180 | 1 | 0 | 0 |
| dispatch 20000 | 1 / 1 | 20000 | 1 | 0 | 20000 |
| interp 3000 | 0 / 0 | 6000 | 1 | 0 | 0 |
| unwind 500 | 1 / 0 | 17500 | 1 | 500 | 0 |
| ret-mono、ret-poly 20000 | 0 / 0 | 20000 | 1 | 0 | 0 |
| ind-fixed 20000 | 1 / 0 | 20000 | 1 | 20000 | 0 |
| ind-rotate 20000 | 1 / 1 | 20000 | 1 | 0 | 20000 |
| jcc 40000 | 0 / 0 | 0 | 1 | 0 | 0 |

表里没列的 `ret_bank`、`jump_bank` 都是 0；第二遍运行进引擎的次数也都是 0。每行唯一的 `ret_lookup` 是回到测试框架出口的那次返回，没有调用压过它。`ind-fixed` 和 `unwind`（`longjmp` 的 BR）每次都命中第一目标；`dispatch`、`ind-rotate` 的点在热身时跳过，第二遍每次只多走一条 NOP 进查找；zig 把 `interp` 的 switch 编成了比较分支，没有 BR。可写页上没有内联点，同样的负载全部是 `jump_lookup`；宽偏移模式下查找走 bank 头（`jump_bank`），学到和跳过的点与上表相同。这些是 qemu 下的结构性计数，不是性能结论。

**测试**（check X，`tests/arch/run.sh aarch64`，cortex-a57、neoverse-n1、max）：

- `test_page_metadata.c`：内联目标点的布局（入口、紧跟的查找、8 字节对齐的 `first`、指向命中桩的 `link`）；学习、命中不变、计数、到阈值跳过（入口变成 NOP）、学不到时立即跳过；可写页和虚拟寄存器的点没有比较。页内 TBZ、TBNZ 是本身加一条 NOP，页外的是反转条件跳过一条到桩的 B。
- `guest_call_return.c`：原有程序之外，新增：
  - 单一目标的 BLR x9 和 BR x17（类似 PLT）：学到并链接；热身后不再进引擎。
  - 只丢弃目标区域的翻译（代码覆盖成 UDF，链接恢复）：再次运行结果正确，B 经命中桩重新链接。
  - 256 个目标的点：3 次 miss 后跳过。
  - 页内和页外的 TBZ、TBNZ（经虚拟寄存器 x26）、B.EQ、CBZ、CBNZ。
  - `calls.c` 的九个负载作为编译出的 guest 代码，在三种页上运行，结果必须与原生相同。

真机计时（尚未做）。用 `zig cc -target aarch64-linux-musl -O2 -static tests/perf/calls.c -o calls` 构建 guest，在第 14 步之前的提交（`25abd7e`）和之后各构建一次 worker：

- Apple Silicon：`sh runtime/build.sh OUT`，然后 `hyperfine --warmup 3 -N 'OUT/elfrun run calls ind-fixed' 'OUT/elfrun run calls dispatch' 'OUT/elfrun run calls interp' 'OUT/elfrun run calls jcc' 'OUT/elfrun run calls fib' 'OUT/elfrun run calls unwind'`。计数用 `EXTRA_CFLAGS=-DAARCH64_SHADOW_COUNTERS=1 sh runtime/build.sh OUT-count`，再运行 `OUT-count/elfrun run --debug shadow-stats calls ind-fixed`。
- Windows ARM64：`sh runtime/tools/build_windows.sh OUT --arch aarch64 --zig ZIG`，`hyperfine --warmup 3 -N 'OUT\elfrun-arm64.exe run calls ind-fixed'`（其余负载同上）。计数构建是 `EXTRA_CFLAGS=-DAARCH64_SHADOW_COUNTERS=1 sh runtime/tools/build_windows.sh OUT-count --arch aarch64 --zig ZIG`，再运行 `OUT-count\elfrun-arm64.exe run --stats calls ind-fixed`。
- 预期（未验证）：`ind-fixed` 和经 PLT 的库调用（单一目标的 BR x17）获益最多；`dispatch`、`ind-rotate`、`interp` 的点在 4 次 miss 后跳过，只比原来多一条 NOP，应当持平；`jcc` 只受 TBZ 改动的影响（编译器生成的 TBZ 不多），应当持平；`fib`、`unwind` 不受影响（返回走返回环）。若 `dispatch`、`interp` 变慢，先看 `inline_skips` 是否等于点数。

## 小结

| 项 | 之前 | 之后 |
| --- | --- | --- |
| 17 个 fork 进程的提交量（shadow） | 1.33 GB | 216 MB |
| 同上（aot，动态链接） | 2.44 GB | 231 MB |
| 4 个独立 python3 进程的私有内存（aot） | 1035 MB | 475 MB |
| python3 py-calls（aot） | 169 ms | 13.5 ms |
| python3 py-dicts（aot） | 443 ms | 约 110–200 ms |
| 非 PIE 程序的 AOT 缓存命中 | 从不 | 每次 |
| aarch64 只读代码页的元数据 | 约 32 KiB | 约 16 KiB |
| python3 启动（aot，热缓存） | 178 ms | 49 ms |
| python3 启动的 AOT 私有元数据 | 4.8 MB | 0.6 MB |
| glibc hello 冷启动（aot） | 87 ms | 21 ms |
| 库换了加载地址后的缓存命中 | 不命中 | 命中 |
| x86-64 单态 ret、间接调用（Linux，ret-mono、ind-fixed） | 58.2、93.5 ms | 44.3、67.1 ms |
| x86-64 python3 py-calls、py-dicts（Linux，shadow） | 11.9、95.6 ms | 9.4、68.6 ms |
| wine 下 fib、jcc（Windows worker，块入口不再轮询） | 57.4、502.5 ms | 21.7、127.0 ms |

x86-64 的调用和返回路径（第 2 步）经实测不是瓶颈，没有改动；第 8–13 步按候选项逐项 A/B，采纳了首个目标内联比较、跨 Jcc 的超块和 Windows 的解链。aarch64 的调用、返回和间接分支见第 7 步，第 8–13 步在 aarch64 上的对应见第 14 步，都尚待真实硬件计时。

## JIT 和自修改代码

背景见 01-engines.md"JIT 改写代码的代价"和 05-engine.md 5.5 节的后续项。之前两个引擎各自实现写监视：被翻译的代码页在宿主上只读，guest 对它的写引发故障，引擎把整页设回可写、丢掉整页（x86 扫描全部块和补丁）的翻译，下次从这页翻译时再设只读。代价随写的模式变化：

- 零星打补丁（内联缓存、重链接）：每次补丁两次 `mprotect`（每次在多线程进程里都是一次 TLB 击落）、一次信号、整页翻译作废后重译；aarch64 的 16 KiB 页上，补丁旁边三个 4 KiB 的不相干代码也一起重译。
- 成批生成（JIT 一次写几 KB 新函数）：写到已翻译的页上时同上，之后的写在页可写期间不再故障。
- 双映射（同一对象一处可写、一处可执行）：任何共享映射的写都丢掉全部共享代码；任何内存变化（`mmap`、`mprotect`、`munmap`）也都丢掉全部共享代码。

### 基准

`tests/perf/jit.c`（`jit.*` 用例，见 `tests/perf/README.md`）：

- `jit.patch`：4 个 16 KiB 页，每页前 4 KiB 有 8 个桩（`mov eax, imm; ret`），后 12 KiB 各有一个不变的函数；一次操作改一个桩、调用它、再调用三个不变函数。度量补丁的直接代价和"无关代码陪葬"的代价。
- `jit.patch-mt`：同上，另一线程一直调用不变函数（`mprotect` 的 TLB 击落落在它身上）。
- `jit.emit`：1 MiB RWX 区，每次逐字节写 4 KiB（64 个函数）再各调用一次，轮转覆盖。
- `jit.dual`：两个 memfd 各映射一处可写、一处可执行；桩在 A，不变函数在 B。
- `jit.node`（`node_jit.js`，`new Function` 和多形调用点）、`jit.java`（隐藏类和 `MethodHandle`）：真实 JIT。

每项分开报告预热（前 256 次操作，或第一轮）和稳态；`bench.py` 对标了 `host_counts` 的用例另在 `perf stat` 下跑一次，记 `mprotect` 次数、信号数和缺页数，与 `ELFRUN_SHADOW_STATS` 的 `watch_faults`、`invalidations` 一起列在报告的"Host counts"表里。

### 设计

1. **公共写监视模块** `engine/shadow/watch.{h,c}`：页记录（受保护/已释放）、突发计数、共享代码按对象页的记录、无对象内存的旧方案、宿主写作用域，两个引擎共用。引擎只提供操作表 `ShadowWatchOps`：`protect`（宿主改保护）、`write_through`（经第二个可写视图写）、`drop_code`（丢掉一个字节范围的翻译）、可选的 `verify`、时钟。宿主原语只剩这几个薄函数。
2. **重放写**：故障的存储指令由各架构的小解码器解出地址、宽度和数据（`arch/guest_store.h`，`arch/x86_64/store_decode.c`、`arch/aarch64/store_decode.c`），经第二视图写入，页保持只读，只丢掉被写字节的翻译，跳过该指令（aarch64 还要写回基址）。不认识的存储、跨页的存储、没有第二视图的宿主走原来的释放路径。自适应：同一页连续超过 `SHADOW_WATCH_BURST`（8）次故障、相邻两次间隔不超过 200 µs、其间没有从该页翻译，就算突发（在生成代码），该页 100 ms 内的写都走释放路径。常数定义在公共层。重放在引擎锁下进行，与翻译互斥；释放后仍有记录，期间故障的写重试。
3. **按子范围作废**：重放只丢掉与写入字节重叠的翻译；aarch64 的翻译单元是 1 KiB，16 KiB 页上的补丁不再波及其余 15 KiB。
4. **双映射按对象作废**：共享映射里的代码按（对象，页偏移）记录，同一对象页的可写共享视图作为别名受保护；写别名只丢掉该对象页（重放时只丢被写字节）的翻译。内存变化只丢掉它碰到的对象的共享代码；新映射（变化前的区域表里是空洞）对象未知，丢掉全部。没有对象的内存保留旧方案。
5. **aarch64 的 `IC IVAU`（信任页）**：引擎给 guest 看的 `CTR_EL0`（`FN_CTR_EL0`）里 DIC=0、IDC=0，守规矩的软件改完代码必然执行 `DC CVAU`、`IC IVAU` 并用 DSB 完成。翻译器把 `IC IVAU` 变成线程状态里一段范围的扩大（`FN_SYNC_FLO`/`FN_SYNC_HI`，行内、不碰标志位、不进引擎），DSB 或 ISB 时范围非空才进一次引擎（`FN_TRAP_SYNC`），线程下次离开翻译代码时也会交出范围；一整个 `IC IVAU` 循环只进一次引擎。引擎把范围交给公共层的 `shadow_watch_synced`：丢掉范围内的翻译，并推进每页的状态机（全部在 `watch.c`）：
   - 默认是写监视。监视页上每次被看到（故障、重放）的写按 64 字节行记为"待说明"；某次 `IC IVAU` 让这一页的待说明行全部清空，算一次确认。确认满 `SHADOW_WATCH_TRUST`（4）次，这一页就被信任：撤掉写保护，之后它的写不再故障，翻译只靠 `IC IVAU` 精确失效。
   - 从不发 `IC IVAU` 的程序，它写过的行永远待说明，页永远不会被信任，照旧靠写监视兜底。
   - 信任页的后备：每次 guest 说明了这一页的代码（最多每 `SHADOW_WATCH_AUDIT_NS` 10 ms 一次），引擎把它还保留的、这一页上的翻译与快照比对（`ShadowWatchOps.verify`）。发现没说就改了的代码，信任结束：这一页的翻译全部丢掉，页回到写监视，并且在它的记录存在期间不再信任。内存变化（`mmap`/`mprotect`/`munmap`）结束记录，也就结束信任；宿主写作用域会连信任页的翻译一起丢掉。审计只看得到引擎还保留的翻译：稀疏的代码库被退役时（`retire_sparse_banks`，任何一次查找或离开翻译代码都可能发生），其中的单元连快照一起被忘掉；之后没说就改的字节在下次执行时被重新翻译，跑的就是新代码，这次修改没有证据可找，页保持信任，直到以后某次审计发现保留的翻译与字节不符。`engine_sync` 的"撤销信任"一段因此先执行一次 F（让它的翻译被保留），再无声修改，必要时重试（最多 8 次，每次说明后 F 都必须是新值）；曾经在 qemu 的三种 CPU 上都偶发失败，原因就是 F 在前面多线程的阶段里随稀疏库被退役，与 CPU 型号无关。
   - 多线程下，被丢掉的旧翻译还可能被别的线程执行着：子页版本化（按 1 KiB 单元从表里摘掉，旧代码留在银行里直到所有线程离开，由银行的纪元回收）保证这一点，与写监视时相同。

### 结果（x86-64 Linux worker，A/B）

一轮 `bench.py run --cases jit`，各配置的重复交错进行，每次运行都持共享的检查锁（`bench.py run --lock`）。配置如下，每一个都在前一个的基础上多做一项：

- base：`1b4ec07`。
- v1：只有公共模块，包括 x86 按页索引的可变块和"先丢代码再开页"。
- v2p：重放，但仍丢整页。
- v2：重放，只丢写到的字节。
- shadow：再加双映射按对象作废，即 `82afdde` 时的 main。

单位：真实负载是每轮毫秒，微基准是每次操作纳秒。每格写"预热 / 稳态"。

| 负载 | native | base | v1 | v2p | v2 | shadow |
| --- | --- | --- | --- | --- | --- | --- |
| jit.node（V8） | 42.2 / 35.8 | 208.4 / 159.5 | 161.0 / 97.5 | 162.7 / 98.3 | 162.7 / 98.8 | 163.0 / 100.0 |
| jit.java（HotSpot） | 72.1 / 27.7 | 1350 / 395.7 | 337.1 / 115.2 | 332.0 / 114.0 | 337.6 / 115.2 | 317.0 / 115.4 |
| jit.wasm（V8 Liftoff/TurboFan） | 12.6 / 9.2 | 104.8 / 153.0 | 44.8 / 15.3 | 45.0 / 15.4 | 45.4 / 15.3 | 45.8 / 15.2 |
| jit.php（OPcache tracing JIT） | 8.8 / 11.6 | 2548 / 1625 | 2524 / 1649 | 2537 / 1654 | 2540 / 1626 | 169.9 / 72.6 |
| jit.patch | 181 / 221 | 7430 / 7521 | 4971 / 4406 | 3132 / 2569 | 3187 / 2650 | 3259 / 2654 |
| jit.patch-mt | 237 / 170 | 39290 / 39080 | 36470 / 35860 | 4069 / 2834 | 4117 / 2969 | 4342 / 2929 |
| jit.emit | 2904 / 1870 | 98070 / 162800 | 100600 / 101600 | 100800 / 105200 | 101500 / 107200 | 102800 / 107400 |
| jit.dual | 306 / 166 | 45440 / 43510 | 43730 / 41150 | 43150 / 41140 | 43210 / 41210 | 6380 / 5016 |

宿主计数（稳态那次运行，整个进程树，`perf stat`）：

- jit.patch 的 `mprotect` 从 57,946 降到 290。重放以后页一直只读，只剩信号。
- jit.patch-mt 的 `mprotect` 从 16,921 降到 268；同样时间里完成的补丁多了 8 倍，所以信号反而多了。
- jit.dual 的 `mprotect` 从 539,924 降到 82,567，`shared_drops` 从 8,431 降到 0。
- jit.php 的 `mprotect` 从 152,705,865 降到 5,513：PHP 的 JIT 缓冲区是共享内存，旧方案每改一次就把所有共享映射整体保护、丢掉全部共享代码。现在 `object_drops` 是 2,331，`shared_drops` 是 0。
- jit.node、jit.java、jit.wasm 的写故障里有七成以上被重放（例如 java 15,006 次故障中 11,641 次重放），突发判定把 274–715 页送去释放路径；`mprotect` 少了 20–30%。

逐项结论。按第 8 步"A/B"的规则，以真实负载为准：

1. **公共模块（v1 对 base）：采纳。** 四个真实负载都大幅变快：node 稳态 159.5→97.5，java 稳态 395.7→115.2，wasm 稳态 153.0→15.3，java 预热 1350→337。主要来自 x86 按页索引可变块：一次写不再扫描全部块和补丁。php 不变，它的瓶颈在第 4 项。
2. **重放（v2p 对 v1）：采纳。** 真实负载持平，差别在噪声以内：node 98.3 对 97.5，java 114.0 对 115.2，wasm 15.4 对 15.3。微基准上 patch 4406→2569，patch-mt 35860→2834：不改保护，就没有落在其他线程身上的 TLB 击落。真实负载既然没有变慢，按规则不回退。
3. **只丢写到的字节（v2 对 v2p）：采纳。** 真实负载和微基准都在噪声以内。x86 上这一项的价值是正确地缩小作废范围，不靠它提速。aarch64 上它就是 16 KiB 页里按 1 KiB 单元作废，也是第 5 项的前提。
4. **双映射按对象作废（shadow 对 v2）：采纳。** php 稳态 1626→72.6（22 倍），预热 2540→170；dual 41210→5016。其余真实负载持平。
5. **aarch64 的 `IC IVAU`（信任页）：采纳，只验证了正确性和结构性指标，没有计时。** 这台机器上没有 aarch64 宿主能运行 aarch64 worker，用户已决定不做真机计时。`tests/arch/aarch64/engine_sync.c` 在 qemu-aarch64 上跑真实引擎，结构性指标见下表。

jit.emit 的预热四个配置一样（约 10 万 ns）。稳态从 base 的 16.3 万降到 v1 的 10.2 万，之后各项持平：每 4 KiB 新代码的开销主要是 64 个函数的首次翻译（`blocks` 约 14.7 万），写监视已经不是主要部分。

**wine 下的 Windows x64 worker**（engine-test 构建 `elfrun-engine-test.exe`；base 是 `1b4ec07`，new 是 `8a72b9d`；只作参考）：

| 负载 | base | new |
| --- | --- | --- |
| jit.patch | 10200 / 9928 | 7725 / 6640 |
| jit.patch-mt | 45370 / 44050 | 43350 / 40740 |
| jit.emit | 135100 / 209800 | 135900 / 117100 |
| jit.dual | 269500 / 270600 | 15700 / 14340 |

Windows 宿主没有第二视图（`write_guest` 是 NULL），没有重放，所以 patch-mt 基本不变。按对象作废（dual 19 倍）和按页索引的块（emit）在 Windows 上同样有效。

**aarch64 结构性指标**（`engine_sync`，qemu-aarch64，各 64 次补丁）：

| 阶段 | 写故障 | 改保护 | 重译单元 | IC 同步 |
| --- | --- | --- | --- | --- |
| 说明了的补丁，信任之前（5 次） | 4 | 3 | 6 | 5 |
| 说明了的补丁，已信任 | 0 | 0 | 64 | 64 |
| 已信任，另一线程同时调用 | 0 | 0 | 65 | 65 |
| 从不说明的补丁（写监视、重放） | 63 | 1 | 64 | 0 |
| 从不说明，另一线程同时调用 | 65 | 0 | 65 | 0 |
| 撤销信任以后，从不说明 | 64 | 0 | 64 | 0 |

**未验证的部分**：

- aarch64 的重放：Linux 以外的 aarch64 宿主（macOS、Windows ARM64）还没有 `write_guest`。macOS 可以用 `mach_vm_remap` 建第二视图，留作后续。在那之前，aarch64 的写监视页只走释放路径；信任页不受影响。
- macOS 和 Windows ARM64 worker 都只验证了能编译（检查 B 与基线相同，`build_windows.sh --arch aarch64` 通过），没有在真机上跑过。
- Linux 的重放经 `/proc/self/mem` 写入，靠的是内核 FOLL_FORCE 路径对 1、2、4、8 字节对齐写的单次访问。实测 200 万次对齐 8 字节写没有撕裂，但这不是内核的文档承诺。

## 第 15 步：多线程下的翻译

几个线程同时需要翻译器时的代价。之前 x86 引擎在一把全局锁（`x86_shadow_lock`：先 `mm` 读锁，再引擎互斥锁）里完成查找、解码、发射、链接和回收，几个线程同时遇到新代码就排成一队；已有块的直接分支和内联目标点每次学习也要进这把锁。另见 `perf-locks.md`：Mt.java 的宿主 futex 约 92% 来自这把锁。

### 基准

`tests/perf/README.md` 的 "Threads (`mt.*`)"：

- `mt.c`：`mt.cold`（每轮 1024 个新函数，4 个线程同时调用）、`mt.poly`（131072 个小目标，函数指针随机调用，内联查找全部落空）、`mt.recycle`（4 个 1 MiB 的 bank，一个线程不停生成新代码，三个线程跑热代码），各有单线程对照 `-1t`。
- 真实负载：`Mt.java`（4 线程线程池）、`node_mt.js`（每轮 4 个 `worker_threads`）、`jsc_mt.js`（JavaScriptCore 的命令行 `jsc`，Ubuntu 包 `libjavascriptcoregtk-bin`；它没有 Worker，用 test262 的 `$262.agent` 起 4 个各自一个 VM 的线程，跑 Octane 风格的混合计算）。各取第一轮（预热）和后几轮的中位数（稳态），单次运行约 1 秒。

验证按"大概齐"的标准做：每一项只跑一次 `jsc_mt.js` 作冒烟检查，并记下确定性计数（`ELFRUN_SHADOW_STATS`）；时间主要花在正确性上（构建、`check_build.sh` 的 X、L，Go 的抢占和压测，小 bank 下的 `mt.*` 回收压力，HotSpot 多线程反复运行）。

基线（174ee1e 的 worker，对原生的倍数，repeat 2）：`mt.cold` 54×、`mt.cold-1t` 117×，`mt.poly` 139–221×、`mt.poly-1t` 22×：4 个线程比 1 个线程还慢，锁把它们串行化了。`mt.java` 2.6–5×，`mt.node` 2.2–3.8×，`mt.jsc` 4.5–6.4×。

### 第 1 项：锁外翻译（采纳）

**设计**（`engine/shadow/x86_64.c` 的 "Translating outside the lock"）：

- **查找不拿锁。** `continue_unlocked` 先查查找表，没有再查块哈希（`find_block_unlocked`：桶链只用单个指针的 release 存储修改，读用 acquire），命中且块头的 key 还在就发布到查找表。线程先声明自己在跑当前纪元的代码（`running`、`epoch`）再 fence，回收者在清表、置 `recycling` 之后 fence 再看线程，两者之一必然看到对方。直接分支和内联目标点（patch、learn 路径）也先走这条路；找到的块只在引擎锁空闲时（trylock）链接，锁忙就照常跑，分支下次再来链接。这样命中已有块时既不拿 `mm` 也不拿引擎锁。
- **翻译在锁外。** 真要翻译时才拿锁，顺序是先 `mm` 读锁、后引擎锁：开始时登记（`engine.translating`），武装写监视，取线程自己的代码空间；然后只放开引擎锁（`mm` 读锁保持，映射不会变）解码、发射到私有缓冲；最后重新拿锁，把代码拷进代码空间、登记块。
- **"正在翻译"去重。** 同一 rip 已有线程在翻，后来者先自旋约 256 次 `pause` 等翻译完成计数变化，再在条件变量上睡（只有有人睡时才 broadcast，wake 是一次系统调用）；醒来直接在锁内取那个块。
- **作废与重来。** 翻译期间若有写或内存变化丢掉了它读的范围（`stale_translations_locked`），或它的 bank 被回收（bank 的 `serial` 变了），这次翻译作废重来（`translation_retries`）。为"可能跨页"而临时武装的下一页，只有没有别的块或在翻的翻译用到它时才释放。
- **代码空间。** 每个线程从 bank 切一段自己的空间（64 KiB 代码、8 KiB 单元格，`X86ThreadState.space`），用完或换 bank 时还回去：后面没切过就并回 bank 的空闲区，否则放进备用池给这个 bank 的下一个空间。发射器接受可用空间的上限（`max_code_bytes`，至少 8 KiB）。单线程时与原来一样逐块填满 bank。
- **被遗忘的块的记录** 保留到它的 bank 被重用（之前是立即释放）：无锁查找可能正读着它；线程跑在刚被丢掉的块里出了故障，`find_instruction` 仍能把它对到 guest 指令。之前这种故障（HotSpot 刚改过的代码里的隐式空指针检查）报告为"不在 guest 指令上"，进程直接被 SIGSEGV 结束：在 `Mt.java` 上基线约 2%（1/50）、锁外翻译后一度约 5%（翻得更并行，撞上的机会更多），修好后 0/90。
- 回收（`recycle_locked`）在第一次等待之后再清一次查找表：无锁查找可能在退役之前从桶里找到退役的块，又把它放回表里。

**冒烟与计数**（`jsc_mt.js` 单次，基线 → 新）：

| | 基线 | 新 |
| --- | --- | --- |
| 预热 / 稳态 (ms) | 225 / 135 | 260–273 / 117–138 |
| 引擎加锁查找 `lookups` | 242520 | 95362–103432 |
| 翻译的块 `blocks` | 90301 | 90693–91050 |
| 等别的线程翻同一块 `translation_waits` | – | 5198–10922 |
| 作废重翻 `translation_retries` | – | 20–23 |
| 写监视故障 / 改保护 | 2294 / 4392 | 2262 / 4555 |
| 回收 | 0 | 0 |

`Mt.java` 的宿主 futex（`perf stat -e syscalls:sys_enter_futex`，整个进程树）：147508 → 99720。

早先的 A/B（repeat 2，含本节第 1 项的前几个版本，对原生倍数）：`mt.poly` 155–221× → 25–30×，`mt.poly-warmup` 降一半以上；`mt.java` 3.5–5× → 2.1×、`mt.java-warmup` 6.3–7.0× → 4.2–5.2×；`mt.node` 3.2–3.8× → 2.7–3.4×；`mt.jsc` 稳态 4.5–6.4× → 4.3–5.8×。退步：`mt.jsc-warmup` 8.2–8.6× → 8.6–9.7×（4 个 agent 同时按同一顺序需要同一批代码，几乎没有可并行的翻译，多出的是两次加锁和等待），`mt.recycle` 9.5–12× → 12–14×。`mt.cold` 持平：4 个线程以不同起点走同一批函数，剩下的时间在引擎互斥锁的护航上（直接分支链接时的加锁）。

**ISA 无关、可搬到公共层的部分**（aarch64 移植时抽成 `engine/shadow` 的公共组件，像 `watch.c` 那样）：

- 无锁查找的协议：`running`/`epoch` 声明、fence、`recycling` 检查，桶链的 release/acquire，被遗忘记录活到 bank 重用。
- "正在翻译"的登记、去重、自旋后睡眠（`Translation`、`wait_for_translation_locked`、`stale_translations_locked`、`translating_locked`）：只依赖 rip 区间和引擎锁。
- 代码空间：从 bank 切段、归还、备用池、`serial` 判有效（`X86CodeSpace` 只有地址、bank 下标和序号）。
- 回收的纪元推进（退役、两轮等待、kick、重用）。

x86 专有的只有块记录、单元格与查找表的格式和发射器。

**未做**：aarch64 的同样改造（它按页翻译，`translate_page_locked` 仍在锁内），留到 x86 做完以后连同公共组件一起移植。

### 第 2 项：按先进先出回收 bank（采纳）

**设计**：bank 满了以后，之前一次退役全部 bank，所有线程的代码都要重译。现在只退役最旧的一个（按 bank 的 `serial`：打开或上次重用最早的，`oldest_bank`），沿用原来的退役、两轮纪元等待、kick、重用：它的块被遗忘，指向它的链接撤销，查找表里指向它的表项和其他 bank 里指向它的单元格清空（表项和单元格都在第一轮等待之后再清一次），然后重用。最近翻译的代码，也就是线程最可能正在跑的代码，留着。

每个 bank 记下自己上次退役的纪元（`code_alive`）：线程在退役之前跑过的代码只有在被退役的那个 bank 里才算没了，别的 bank 里的直接分支照常链接、故障照常对到 guest 指令。`reset_all_locked` 的纪元另记。

**冒烟与计数**（第 1 项的 worker → 第 2 项的 worker）：

| | 第 1 项 | 第 2 项 |
| --- | --- | --- |
| `jsc_mt.js`（默认 bank）预热 / 稳态 (ms) | 273 / 138 | 261 / 114 |
| `mt.recycle`（4 × 1 MiB）回收次数 / 翻译的块 | 37 / 327159 | 72 / 163825 |
| `mt.recycle` 热线程每次调用 (ns) / 发射线程每个函数 (ns) | 33.2 / 3179 | 20.0 / 6323 |
| `jsc_mt.js`（4 × 4 MiB）回收次数 / 翻译的块 | 8–9 / 443–457 K | 26–27 / 369–388 K |
| `jsc_mt.js`（4 × 4 MiB）等同一块的翻译 | 40 K | 73–74 K |
| `Mt.java`（4 × 4 MiB）回收次数 / 翻译的块 | – | 38 / 474709（10/10 通过） |

每次回收只腾出四分之一，回收次数约为原来的 2–3 倍，重译的块少 15–50%，热线程不再因为整体清空而停顿（`mt.recycle` 热线程快 40%）。代价落在不停生成新代码的线程上：每次回收都要两轮纪元等待（每轮至少睡 1 ms），它等得更频繁（`mt.recycle-emit` 慢一倍）。默认 bank 很大，真实负载里几乎不回收，`jsc_mt.js` 没有变化。

**ISA 无关**：`oldest_bank`（只依赖 serial 和 retired 两个数组）、每 bank 的退役纪元与 `code_alive` 的判定，与第 1 项的纪元推进一起可以搬到公共层。aarch64 的回收是另一套（按页单元的子页版本化），留作后续。

### 第 3 项：热页改为校验源字节（采纳）

**问题**：JIT 把代码和它频繁改写的东西（计数器、常量池、要打补丁的调用点、入口屏障的立即数）放在同一页。这种混住页一直在触发写故障：要么重放（每次写一个故障），要么释放（两次改保护，并且丢掉整页代码重译）。

**设计**（`engine/shadow/watch.h` 的 "Checked pages"，`arch/x86_64/shadow_emit.c` 的 `emit_source_check`）：

- 一页被释放满 `SHADOW_WATCH_HOT`（10）次后转成**校验页**：永久可写，不再保护，以后它的写也不再触发故障。这个状态由 `watch.c` 管，引擎通过 `ShadowWatchOps.check` 声明自己支持校验。共享映射及其别名页不转（它们按对象页、经所有视图监视）。设置了 `ShadowWatchOps.verify` 的架构也不转：aarch64 靠 IC IVAU 的信任机制摆脱故障，信任页的语义不变。
- 计的是**释放次数**，不是故障次数。最初按"10 次写故障"转，HotSpot 上有 230–270 页被转成校验页，而这些页的写几乎都发生在 JIT 填页的预热期，之后很少再写。结果每次进块都要付校验的代价，`Mt.java` 稳态慢了 30–80%。只按"写数据、不写已翻译代码"的故障计数也没用：JIT 往空白处写新代码，看起来和写数据一样。改成按释放计数以后，只有反复丢掉整页代码的页才转，`Mt.java` 上约 18 页。
- 来自校验页（块的任一页）的块按**快照**翻译：`shadow_watch_arm` 返回 `SHADOW_WATCH_CHECK`，引擎先把 guest 字节拷到私有缓冲（最多 `X86_CHECK_MAX_GUEST_BYTES` = 256 字节），再从缓冲翻译。块入口是一条 `jmp`，跳到块尾的校验段。校验段每 4 字节做一次 `mov ecx,[rax+off]; lea ecx,[rcx-expected]; jrcxz`，不改 RFLAGS，也不碰红区（RSP 先下移 `X86_CHECK_SPILL`）。全部一致就跳回入口之后；不一致就以 `X86_TRAP_STALE` 离开，此时 guest 寄存器完好。`x86_64_shadow_handle_trap` 丢掉这个块后，从同一 rip 按当前字节重译。快照之后任何时刻的写，都会在下一次进块时被看到，与写监视"写完之后的进入看到新代码"的保证相同。
- 校验覆盖翻译所依赖的全部字节。首条指令解码失败（发射 ud2）时，解码器看过的最多 15 个字节都要校验：HotSpot 写到一半时被拍了快照，前 1 个字节相同并不代表那条指令已经写完。
- 校验读 guest 代码时，代码可能已被另一个线程 unmap。这时的故障算作首条指令的故障：`find_instruction` 按块记录里的校验区间（`check_offset`、`check_end`）认出它，从栈上取回 RCX、RAX，并恢复 RSP。
- 顺带修了一个解码器 bug：C4、C5、62 后面的字节被 `max_len` 截断时，解码器把它当成一字节的旧式操作码，返回长度 1；在 64 位模式下它们只能是 VEX 或 EVEX 前缀，现在一律拒绝（`test_decode_fuzz.c` 加了截断用例）。之前块的字节上限是 1024，很少碰到这种截断；校验块限制在 256 字节后，HotSpot 上约一半的运行会因此 SIGILL。

**冒烟与计数**（第 2 项的 worker → 第 3 项的 worker，交替运行；机器同时有别的负载，时间只看有没有明显变慢）：

| | 第 2 项 | 第 3 项 |
| --- | --- | --- |
| `jsc_mt.js` 预热 / 稳态 (ms) | 241 / 147 | 204–207 / 146 |
| `jsc_mt.js` 写监视故障 / 改保护 | 2084 / 4024 | 1902–1941 / 3744–4006 |
| `jsc_mt.js` 校验页 / 进块时发现过期 | – | 23–24 / 134–145 |
| `Mt.java` 预热 / 稳态 (ms) | 890 / 99 | 961–995 / 100–109 |
| `Mt.java` 写监视故障 / 改保护 / 代码作废 | 5512 / 4179 / 8816 | 4567–4777 / 3138–3313 / 6400–6794 |
| `Mt.java` 校验页 / 进块时发现过期 | – | 18–19 / 59–84 |

效果是适度的：`Mt.java` 改保护少约 22%、代码作废少约 25%，`jsc_mt.js` 少 3–7%，时间持平。这两个负载的混住页不多，大部分写故障发生在预热期 JIT 填页的时候。

**ISA 无关**：热页的判定和状态（`watch.c`，aarch64 不启用，但同一份代码）。快照翻译和入口校验依赖发射器，是 x86 专有的；aarch64 的对应物是信任机制。

**未做**：更便宜的校验（每次比较 8 字节、入口内联而不是跳到块尾）；校验页在长期不再变化后转回写监视。

## 第 15 步的 aarch64 移植

把上面第 1 项（锁外翻译）搬到 aarch64 引擎。ISA 无关的两部分抽成 `engine/shadow` 的公共组件（与 `watch.c` 同列，`sources.txt` 的 `[shadow-common]` 节），aarch64 先用上；x86 暂未切换（见文末清单），所以目前没有第二份实现，只有 x86 里尚未迁移的原版。

### 公共组件

**`engine/shadow/translation.{h,c}`：正在进行的翻译。** 只认 guest 区间和注入的锁原语，不认任何架构结构。

- `ShadowLockOps { lock, unlock, wait, wake }`：引擎的锁和条件变量（`wait` 在锁内睡、醒来仍持锁；`wake` 唤醒全部）。
- `shadow_translations_init(t, ops, engine)`。
- `shadow_translation_wait_for(t, key)`：同 key（aarch64 是 1 KiB 单元地址，x86 将是 rip）已有线程在翻时，先放锁自旋 `SHADOW_TRANSLATION_SPINS`（256）次 `shadow_cpu_relax()`（`yield`/`pause`），看 `finished` 变化，再在条件变量上睡；等过返回 1（调用者重新查表），否则 0。
- `shadow_translation_begin(t, self, key, start, end)` / `shadow_translation_end(t, self, current)`：登记 / 注销翻译读的 guest 区间。`end` 增加 `finished`，只在有睡眠者时 `wake`，返回 `stale || !current`，即需要重翻（计入 `retries`）。
- `shadow_translations_stale(t, start, end)`：写、作废、丢弃与区间相交的在翻翻译被标作过时；`shadow_translations_reading(t, start, end)`：是否有在翻翻译读这段（x86 释放临时武装的下一页时用）；`shadow_translations_forked(t)`：fork 子进程里别的线程的翻译不复存在。
- 统计：`waits`、`retries`。

**`engine/shadow/code_space.{h,c}` 与 `arch/code_space.h`：每线程的代码空间。** `ShadowCodeSpace`（代码向上、单元格向下、bank 下标、序号）放在 `arch/code_space.h`，因为它要进翻译器的线程状态，而 `arch/` 只能包含 `arch/` 与 abi。

- 配置 `ShadowCodeSpaceConfig { commit, space_code, space_cells, gap, code_limit, align }`：`commit` 可选（按用量提交内存的宿主），x86 有单元格与间隔，aarch64 只有代码（`space_code = 64 KiB`、`align = 16`）。
- bank 记录：`shadow_code_bank_add(s, base, size, header, owner)` 返回下标（复用空记录）；`_retire`、`_empty(s, i, header)`、`_remove` 都改变 bank 的 `serial`，收回它所有的空间；`shadow_code_spaces_reset`（新程序、fork 子进程）；`shadow_code_bank_fits`。
- 空间：`shadow_code_space_take(s, space, i, code, cells)`（先用备用池里这个 bank 的，否则从未分配处切；0 / 1 无空间 / -1 提交失败），`shadow_code_space_give_back(s, space, code, cells)`（后面没切过就并回 bank，否则留够大的放进 `SHADOW_SPARE_SPACES`（32）个备用），`shadow_code_space_good`（序号未变）、`shadow_code_space_fits`、内联 `shadow_code_space_fill`。
- 全部在引擎锁内调用；哪个 bank 出空间由引擎决定。

### aarch64 的改动

**锁的顺序。** aarch64 宿主（macOS、Windows ARM64）当时都是 KERNEL_LOCKS_HOST：宿主锁同时是 `mm` 和引擎锁，"先 `mm` 后引擎锁"天然成立。（后来两者都是 core 的锁，宿主锁是 `mm` 的读侧加引擎锁，顺序仍是先 `mm` 后引擎锁，06-hosts.md "Darwin 的锁"。）因为放开引擎锁也就放开了 `mm`，翻译在锁内把 1 KiB 单元拷到私有缓冲，解码时不持任何锁；之后内存的变化通过 invalidate / drop / verify 标记在翻的翻译过时（`shadow_translations_stale`），由 `end` 判重翻。

**`translate_unit_locked`**（`engine/shadow/aarch64.c` 的 "Translating outside the lock"）：武装写监视；按内容复用（未变的单元）；拷贝单元；从线程的空间预留（`reserve_locked`，不可变 bank 与 JIT bank 各一个空间：`AArch64ThreadState.spaces[2]`）；`begin`；`unlock_engine`；需要时算 sha256；`aarch64_translate_page`（新参数 `max_code_bytes`，超出空间返回 1，此时以 64 KiB 重新预留并重翻）；重新拿锁；`end(..., made <= 0 && space_good)`；成功则 `fill`、写代码、登记页记录、桶和查找表。`aarch64_shadow_enter_locked` 循环：可执行检查 → 已发布的查找 → `shadow_translation_wait_for` → 翻译。同一单元的翻译去重，单元被写、被作废、bank 被退役都使翻译作废重来。线程退出调用新的 `aarch64_shadow_thread_exit` 归还两个空间。

**C 侧无锁查找、学习与链接。** `lookup_unlocked(state, pc, advance, &found)` 不拿锁读查找表：

- `advance`（只有间接分支）：先原子存 `shadow_epoch = engine.epoch`，seq_cst fence，再读表；与 `collect_banks` 新增的 seq_cst fence 配对，二者必有一方看到另一方。
- 不 advance（直接分支、学习内联目标点）：保留旧的 pin，使源 bank 在链接前不会被回收后在同一地址换成别的（审查时发现的问题：先推进纪元再 trylock 链接，源 bank 可能被释放并重用）。
- 命中置 `seen_gen = next_gen`，`isb` 在 `restore_and_go` 里。直接链接和学习只在 trylock 成功时做（`link_found_locked`、`learn_locked`），否则照常跑；非不可变的直接目标完全不需要锁。`indirect_misses`、`inline_misses` 改为原子计数，新增 `unlocked_hits`。

**保持的不变量。** 每次放锁都经过 `unlock_engine` / `wait_engine`，先 `drop_return_stacks`，`returns_stale` 照旧；内联目标点仍是先 site 后 link；IC IVAU 信任页（`watch.c`）与 1 KiB 单元版本不变；回收纪元的推进未动，只把 `shadow_epoch` 的读写改为原子（退役时 release 存储）。

**bank 记录。** `CodeBank.used` 拆成 `slot`（`ShadowCodeSpaces` 中的下标）与 `filled`（实际填入的字节，`bank_is_sparse` 用它）；分配 / 释放 / 退役对应 `shadow_code_bank_add` / `_remove` / `_retire`。reset 把所有在翻翻译标作过时，fork 子进程调用 `shadow_translations_forked`、`shadow_code_spaces_reset` 并清空本线程的空间。

**宿主接口（`AArch64ShadowHost`）新增**，均为必需：`trylock`、`wait`、`wake`（引擎锁上的条件变量）。macOS `host/darwin/fixed_native.c`：`pthread_mutex_trylock` 与 `pthread_cond_t translated`（fork 子进程重新初始化）；Windows `host/win32/shadow_aarch64.c`：`TryAcquireSRWLockExclusive`、`SleepConditionVariableSRW`、`WakeAllConditionVariable`。两者在线程退出时调用 `aarch64_shadow_thread_exit`。

### 测试

- 新的 `tests/arch/aarch64/engine_threads.c`：4 个线程同时跑新代码（每线程不同起点，经 BLR 调用 192 个函数、跑 32 个单元的直接分支链），一个线程改 RWX 区的 64 个函数（一页 IC IVAU、一页不说），主线程每 3 ms 作废不可变区的全部翻译。检查每轮的和与每次改动后的返回值。测试宿主抽成 `engine_host.h`，与 `engine_sync.c` 共用。
- qemu 下 `tests/arch/run.sh aarch64`：cortex-a57、neoverse-n1、max 全部通过（24 项，基线 21 项）。`engine_threads` 与 `engine_sync` 在三种 CPU 上各循环 6 次，0 失败。
- `engine_threads` 一次运行的计数（三种 CPU）：`pages` 15049–16102，`translation_waits` 3382–4609，`translation_retries` 2311–2893，`unlocked_hits` 1255–1592，`direct_patches` 4003–4412，`reclaimed_banks` 2–3。重翻多是测试每 3 ms 作废全区所致，正常程序远少。
- 构建：Windows ARM64（`build_windows.sh --arch aarch64`）、Windows x64、Linux x86-64 worker 通过；x86 翻译器测试 9 项通过。macOS 构建在本容器里本来就失败（`host/darwin/checkpoint_memory.c` 的 `mach_vm_*`、`host/posix/host_file.c` 的 `sys/syscall.h`），本次改动的 `fixed_native.c`、`aarch64.c`、`translation.c`、`code_space.c` 对 aarch64-macos 编译通过。
- 只在 qemu 上验证正确性，未在真机上测性能。

### 返回栈与 bank 回收（2026-12 修正）

`engine_threads` 在检查 X 里偶发 `fault at 0x4000…`（2026-12-13 cortex-a57 一次，2026-12-17 PR #136 的 max 一次，单独重跑都过）：fault 落在宿主地址上，不在 guest 内存里。原因是上面"保持的不变量"里返回栈那一条不成立：

1. 线程 T 钉在纪元 e，正在跑 bank B 里的翻译。另一个线程作废 B 的全部页，B 退役于纪元 r > e，放锁前 `drop_return_stacks` 清空所有钉住线程的返回栈，并把它们的 `ret_gen` 记成最新。
2. T 的纪元 e 让 B 留着，T 照规定可以继续跑 B 的旧翻译；这时它的 BL/BLR 把 B 里的宿主返回地址压进自己的返回栈——在清空之后，没有人再清它（`ret_gen` 已是最新，`pin_entry` 也不清）。
3. T 的间接分支落空，`lookup_unlocked` 以 `advance` 把纪元推进到 r（或经锁的路 `pin_entry`）；T 不再挡着 B，`collect_banks` 释放 B（`release_code`，munmap）。
4. 被调函数 `ret`，弹出第 2 步那一项，guest 返回地址对得上，于是 `ret` 到已经 munmap 的 B：宿主 SIGSEGV，测试宿主报 `fault at`。

在 `engine_threads` 里加诊断（线程推进纪元时，扫自己返回栈里落在"退役于旧纪元之后、新纪元之前"的 bank 的项）跑 8 次，2 次出现这样的项，都在 64 MiB 的不可变 bank 里（区 A 的调用者；测试每 3 ms 作废全区，不可变 bank 写满换新后旧的就退役）；真要崩，还得在弹出之前其他线程也都越过 r、bank 被释放，所以只是偶发。原 CI 二进制在本机 qemu 8.2.2 `-cpu max` 下 6 路并行跑了约 15 分钟没有复现。

修正（`advance_epoch`，`pin_entry` 与 `lookup_unlocked` 的 `advance` 共用）：线程自己把纪元换成更新的一个时，先清空自己的返回栈。之后它只跑从查找表、直接链接拿到的代码，退役的 bank 早已不在表里、链接也已拆掉，所以再压进去的项都不在要回收的 bank 里；回收者只在看到线程的纪元 ≥ r 之后才释放 B，而那时 T 已经清过了。纪元只在 bank 退役时前进，清空很少发生（一次是 64 个存储）。别的线程的清空（`drop_return_stacks`）照旧，它让钉住的线程尽早不再回到被丢掉的翻译里；但它不能保证内存安全，保证的是线程自己的这一步。x86-64 引擎没有这个返回栈，它的查找单元格用两个纪元的等待处理同一类问题（`engine/shadow/x86_64.c` 里 `oldest_bank` 前的注释）。

确定的复现：`tests/arch/aarch64/engine_return_stack.c` 按上面 1–4 的顺序走（T 在可写代码的 bank 里自旋，主线程翻译 2048 个单元把那个 bank 挤成非当前，再作废全部，然后放行 T），修正之前三种 CPU 每次都 `fault at` 被释放的 bank（加打印核对过地址在 `free_bank` 释放的范围里），修正之后都通过，并检查确实有 bank 在 T 运行期间被回收。

### x86 切换到公共组件的清单（`engine/shadow/x86_64.c`，已在下一节完成）

1. `Translation`、`translating`、`translated`、`translation_waiters`、`translations_finished` 与相应统计换成 `ShadowTranslations`；`ShadowLockOps` 包装 `engine.lock` 上的 `kernel_mutex` 与 `engine.translated` 上的 `kernel_cond`。
2. `translate_locked` 的等待循环改为 `while (shadow_translation_wait_for(&t, rip)) { b = find_block(...); if (b) return b; }`；登记用 `begin(rip, rip, rip + avail)`，结束用 `end(..., shadow_code_space_good(...))`。
3. `stale_translations_locked` → `shadow_translations_stale`，`translating_locked` → `shadow_translations_reading`，`thread_alone` 中的清理 → `shadow_translations_forked`。
4. `X86CodeSpace` 改为 `ShadowCodeSpace` 的别名（字段一致）。
5. `bank_used`、`bank_cells`、`bank_serial`、`serial`、`spare` 换成 `ShadowCodeSpaces`，配置 `{commit = bank_commit 的包装, X86_SPACE_CODE, X86_SPACE_CELLS, X86_BANK_CELL_GAP, bank_code_limit, align 16}`；`adopt_bank` → `shadow_code_bank_add`，`drop_retired` → `_retire`，`reuse_retired` → `_empty(i, X86_BANK_HEADER_BYTES)`，`bank_fits` → `shadow_code_bank_fits`。
6. `space_good`、`space_has_room`、`spare_of`、`spare_space`、`give_back`、`take_space` 由组件取代（最小值 `X86_MIN_CODE_BYTES`、`X86_SPACE_MIN_CELLS`）；读 `bank_cells` 的地方（`block_request` 的 cell_top、`empty_retired_cells`）改读 `engine.spaces.banks[i].cells`。
7. 第 2 项的 `oldest_bank` 改读 `engine.spaces.banks[i].serial`：组件的 serial 与 x86 现在的 `bank_serial` 一样在添加、退役、清空（重用）时取新值，只比较未退役 bank 时次序不变。
8. 仍归 x86 自己：`nearest_bank`、`bank_for`、`bank_filled`，块记录、单元格、查找表格式和发射器。

无锁查找协议和回收纪元目前仍各自留在两个引擎里（两者的纪元与 pin 方式不同），等分代回收的工作落地后再一起抽出。

## 第 15 步：x86 切换到公共组件

按上面的清单，x86 引擎改用 `engine/shadow/translation.{h,c}` 和 `code_space.{h,c}`，`x86_64.c` 里对应的私有实现删掉了（净减约 110 行）。现在两个引擎的"正在翻译"和代码空间只有一份代码。

- `Translation`、`translating`、`translation_waiters`、`translations_finished`、`wait_for_translation_locked` 换成 `engine.translations`（`ShadowTranslations`，key 是块的 guest RIP，区间是 `[rip, rip + avail)`）。`ShadowLockOps` 只包装引擎的 `kernel_mutex` 和 `engine.translated` 条件变量；`mm` 读锁在等待和翻译期间都一直持有，这一点与原来相同。`thread_alone` 调用 `shadow_translations_forked`，并重新初始化条件变量。统计里的 `translation_waits`、`translation_retries` 改从组件读取。
- `X86CodeSpace` 改成 `ShadowCodeSpace` 的 typedef（`arch/x86_64/shadow_emit.h` 包含 `arch/code_space.h`）。`bank_used`、`bank_cells`、`bank_serial`、`serial`、`spare` 换成 `engine.spaces`，配置为 `{commit = bank_commit, 64 KiB, 8 KiB, X86_BANK_CELL_GAP, bank_code_limit, align 16}`。bank 只增加、只在 `reset_all_locked` 时一起清空，所以组件里的下标就是 `engine.banks` 的下标（`adopt_bank` 会核对）。`engine.banks` 和 `engine.bank_count` 仍归 x86 自己，因为信号处理和 `in_bank` 不拿锁读它们，而组件的数组会 realloc。
- `reserve_locked`：先从最近的 bank 取（它的备用空间，或从未分配处切），取不到再用 `bank_for` 选 bank 或开新 bank。`oldest_bank` 改为读 `engine.spaces.banks[i].serial`。`drop_retired` → `shadow_code_bank_retire`，`reuse_retired` → `shadow_code_bank_empty`，`reset_all` → `shadow_code_spaces_reset`。`block_request` 的 cell_top、`empty_retired_cells` 和 `decode_store` 改读 `banks[i].cells` 和 `.used`。

**无锁查找协议和回收纪元没有合并**，原因：

- 两边的回收模型不同。x86 是同步回收：bank 满了以后退役最旧的一个，退役线程放锁等两轮纪元（踢醒还在跑旧代码的线程），然后原地重用这个 bank；第二轮等待是因为无锁查找和单元格可能把退役块重新放回查找表和单元格。aarch64 是惰性回收：退役按稀疏度和存活字节数触发，bank 被摘下后等最老的纪元过去才释放（不重用），信号处理不拿锁遍历 bank 链表，因此还要计读者数；它不等待，只是定期请求线程重入。
- 线程的声明也不同。x86 用 `running` 加 `epoch`：线程回到引擎时 `running` 清零，不算持有任何纪元。aarch64 用 `shadow_epoch` 加 pin：线程常驻 active 链表，还有返回栈代数（`seen_gen`、`ret_gen`）。两边的 fence 配对点也不同：x86 是 `continue_unlocked` 对 `wait_for_threads_locked`，aarch64 是 `lookup_unlocked` 对 `collect_banks`。
- 真正共有的只是"线程声明纪元，fence，然后读表"和"求最老纪元"这几行。现在把它们抽出来，要么让组件迁就两种模型（多出回调和标志），要么先统一回收模型。后者就是清单末尾说的分代回收，应当在那时一起抽出。所以这次两边都保持原样，aarch64 也没有改。

**验证**（单次，同一台机器）：构建；`check_build.sh --only X,L`；Go 抢占和压测；小 bank 下的 `mt.*` 3 次；`Mt.java` 20 次；`jsc_mt.js` 冒烟；`tests/arch/run.sh aarch64`（qemu）。

- 构建通过；check X 通过；check L 只剩容器环境导致的已知失败（mqueue、sysv、pidfd、inotify-other-process 等；`signal-sigchld` 已由 main 上的修复解决）；Go 两项通过；`mt.*` 3/3 通过；`Mt.java` 0/20 失败；Windows x64、ARM64 都能链接（check C、D）；`tests/arch/run.sh aarch64` 24 项全部通过。
- `jsc_mt.js` 冒烟：预热 229 ms、稳态 116 ms，`blocks` 90368，`lookups` 99151，`translation_waits` 7184，`translation_retries` 14，回收 0。这些计数与切换前处于同一范围。


## 第 16 步：跟进直接调用（未采纳）

想法：块翻到 `call rel32` 时不结束，把被调函数接着翻进同一个块，被调函数的 `ret` 只和这个调用点的续点比较（trace/超块内联）。第 8 步的计数里 ret 的多态站点（ret-poly、python 的解释器循环）都走单元格和查表；跟进以后，被调函数的每份副本只有一个续点，比较必然单态。原型在分支 `follow-calls-prototype`（提交 `b669a3c8`），没有合入。

### 设计（原型）

- **何时跟进**（`shadow_emit.c`，`follow_scan`）：只跟进不可变代码（区域不可写、不共享，`follow_code`），而且只在本进程自己的翻译里：共享翻译和提前翻译、compat、Windows 的 divert、`frames_on_stack`、`poll_safe_points`、校验源字节的页、单步都不跟进。被调函数沿落空路径解码到第一条 `ret`（`C3`）：最多 32 条指令；不能有系统调用、要模拟的指令、`ret imm16`、`loop`/`jrcxz`、`xbegin`、间接 `call`/`jmp`；途中的 Jcc 要占块的出口（`X86_MAX_BLOCK_EXITS`）；`jmp rel8/32` 最多跟 4 次；嵌套的 `call rel32` 在深度 2 以内递归检查。每块最多 4 次调用，块里还要留出字节和字面量的余地。
- **翻译**：`call` 照常把 guest 返回地址压栈（与原来 `push` 字面量同一序列），然后在被调函数的地址开一个新段接着翻。被调函数的 `ret` 翻成：存 RCX，`mov rcx,[rsp]`，与续点相减（续点超出 32 位时借 RAX 和字面量），`jrcxz` 命中则恢复 RCX、`lea rsp,[rsp+8]`，在续点开新段接着翻；不等则跳到块尾的缺失桩，走普通的 ret（单元格、查表）。被修改的返回地址、longjmp 跳出被调函数、被调函数从 Jcc 出口离开，都只是不走这条比较，语义不变。
- **精确状态**：块记录它的段（guest RIP、块内偏移、字节数，`X86BlockSegment`，最多 13 段）。`find_instruction`、`x86_shadow_guest_fip`、`stop_in_shared` 把块内偏移换成 guest RIP 时按段查（`x86_64_segment_rip`），故障、信号、安全点都落在被调函数里正确的指令上。重翻译（`translate_again_locked`、`block_at_locked`）按记录的段再跟一次，字节取自 `forget_block` 留下的源副本或仍然有效的 guest 内存，所以重翻出的边界与原翻译一致。
- **失效**：不可变块原来只按自己的范围失效。跟进的块在 `invalidate_range_locked` 里按任一段与范围重叠就被忘掉，链向它的 `DirectPatch` 也撤掉；`min_block_rip`、`max_block_end` 扩到段的范围，快速过滤仍然成立。munmap、mprotect、页的丢弃都经过这条路径。
- **共享与持久化**：共享索引项只有 24 字节，放不下段；共享块又按区域 + 偏移 + 指纹认领，被调函数在另一个区域时指纹管不到它。原型的做法是**共享翻译不跟进**（`translate_locked` 只在 `immutable && !shared` 时设 `req.follow`），持久化的翻译也就不含跟进的块。要在共享模式下跟进，段和被调区域的身份得随共享代码一起保存，索引格式要变。由于 Linux 的 `vmia run` 默认共享，原型在默认配置下几乎不生效，下面的测量都加了 `--debug shadow-no-share`。
- **Windows**：divert 和 `poll_safe_points` 的块不跟进，Windows x64 worker 的行为不变（原型未在 wine 下运行 S、N、M）。

### 正确性测试

`tests/linux/follow.c`（随 `tests/linux/run.sh` 先在宿主上跑，再在 worker 里跑，带与不带共享各一次）：匹配的调用和返回；被调函数改返回地址（每次、隔次）；longjmp 跳出被调函数；被调函数里的访存故障（ucontext 的 RIP 是那条 load、栈顶是续点，处理程序把 RIP 改到 load 之后继续）；定时器信号打断调用循环（RIP 和寄存器必须属于同一个指令边界，在被调函数里时栈顶是续点）；调用者和被调函数各在只读可执行页里，被调函数页（以及它 `jmp` 进的第三页）改可写、重写、再改回可执行；被调函数页 munmap、只读、重新映射；10 万层递归。原型下这些测试都通过，整套 `tests/linux/run.sh` 在 `LINUX_TEST_NO_SHARE=1`（每个 guest 都跟进）下 shadow 部分 550 项全部通过，shared 部分只有已知的 `shell-import-run` 失败。测试留在主线上，守着现在的引擎，也守着以后再做这件事的引擎。

### 结果（x86-64 Linux worker，Intel Xeon 2.3 GHz 4 vCPU 的虚拟机，`taskset` 固定一个 CPU，交错 A/B，毫秒中位数）

5 轮，calls.c 全部、python（pyloop.py）、awk（busybox，3M 次循环）；base 是第 15 步之后的引擎，off/on 是原型关闭/打开跟进：

| 负载 | native | base | off | on |
| --- | --- | --- | --- | --- |
| fib | 19.1 | 24.2 | 24.2 | 26.4 |
| dispatch | 136.0 | 217.6 | 216.0 | 219.8 |
| interp | 139.5 | 162.7 | 161.0 | 163.5 |
| unwind | 46.2 | 84.7 | 84.2 | 77.3 |
| ret-mono | 45.8 | 46.6 | 46.0 | 45.4 |
| ret-poly | 61.0 | 119.8 | 119.4 | 34.0 |
| ind-fixed | 52.6 | 70.7 | 70.8 | 70.5 |
| ind-rotate | 65.3 | 166.3 | 168.9 | 130.6 |
| jcc | 144.3 | 131.6 | 130.5 | 154.2 |
| py-calls | 6.5 | 10.1 | 10.2 | 10.1 |
| py-dicts | 53.3 | 81.6 | 78.0 | 73.9 |
| awk | 1088 | 1810 | 1813 | 1874 |

on 对 off 的每轮差：ret-poly -70…-80%，ind-rotate -19…-34%，unwind -5…-12%，fib -8…+17%，jcc +13…+41%，awk -7…+8%。只测真实负载再跑 10 轮（off / on）：py-calls 10.1 / 10.3，py-dicts 80.1 / 78.8，awk 1815 / 1786（CPU 时间 1795 / 1764），awk 每轮 -4 -7 -3 +3 +3 +2 -3 -7 -4 -1%，都在噪声之内。机器更忙时又跑了 7 轮（native 本身慢了约 40%）：ret-poly 每轮仍是 -53…-79%，其余各项每轮在 ±10–50% 之间来回，awk +18 +18 -3 -21 +16 +2 +1%，py-dicts +4 +13 -19 +2 +55 +24 -33%。

计数版（`--debug shadow-no-share`）：

| | awk（3M） off | on | python off | on |
| --- | --- | --- | --- | --- |
| ret 内联命中 | 168.0M | 168.0M | 1.03M | 1.03M |
| ret 单元格 | 195.0M | 180.0M | 5.91M | 5.85M |
| ret 查表 | 105.0M | 75.0M | 1.75M | 1.79M |
| ret 跟进命中 | — | 45.0M | — | 24.7K |
| 跟进的块 / 调用 | — | 43 / 50 | — | 1186 / 1436 |
| 块 | 1116 | 1085 | 17946 | 17173 |
| 代码字节 | 282 KB | 305 KB (+8%) | 4.94 MB | 5.65 MB (+14%) |

翻译开销：`python3 -S -c pass`（全是翻译）15 轮交错，58.4 → 68.0 ms（+16%），来自被调函数的预扫描和更大的块。

### 为什么没有收益

- awk 的 4.7 亿次 ret 里只有 4500 万次（10%）被跟进，换掉的是单元格和查表中较便宜的一部分，而 busybox 用 `-fno-plt` 编译，调 libc 是 `call *GOT(%rip)`，是间接调用，跟不进去；musl 的 `malloc`、`free` 太大，`get_meta` 落空路径上有 `hlt`。
- python 的 870 万次 ret 里只有 2.5 万次被跟进：热的多态返回来自经函数指针调用的函数（例如解释器的操作分派，0x583250 没有任何直接调用点）。python 的 8043 个静态调用点里 1385 个能跟进，其余失败在指令预算（2744）、嵌套调用（2168）、间接结尾（1941）、出口不够（1109）、`jmp` 结尾（467，加上 `jmp` 跟进后不变）、系统调用（63）。
- 能跟进的地方 ret-poly 确实快到原生以下（被调函数和调用者一起排布），但 jcc、fib 这类已经接近原生的负载会因为更大的块、更多的出口而变慢，启动时的翻译也贵了 16%。
- 默认的共享模式下原型不生效；要生效还得改共享索引的格式。

用 GOT 去虚化（记录数据页依赖）或在被调函数里优先走被跳转的分支，可以把覆盖面扩大一些，但上面的数字说明现在被跟进的 ret 在 python 上不到千分之三、在 awk 上约 10%，即使覆盖面翻几倍，收益也难以抵过翻译开销和对共享索引的改动。**不采纳。** `tests/linux/follow.c` 合入主线。

## 第 17 步：guest 的 call/ret 翻成宿主的 call/ret（设计 B，未采纳）

第 2 步的设计 B 当时比现在的形状慢 3 倍；`rsb.c` 后来测得 b-mono 与原生相同、rand 下设计 B 只比原生多约 0.3 ns（`jmp *` 多 1.4 ns），说明宿主 `ret` 在这台虚拟机上照样被返回栈预测对，第 2 步的退步来自实现。这一步按 `rsb.c` 的形状重新实现了设计 B，原型在分支 `host-calls-prototype`（提交 `502b2077`），没有合入。

### 设计（原型）

- **call**（`shadow_emit.c`，`emit_host_call`）：照常压入 guest 返回地址 G，再宿主 `call S`。直接调用时续点 H 就在 `call` 之后接着翻（续点的翻译和调用在同一块里），S 放在块代码之后：`lea rsp,[rsp+8]`，然后是到被调函数的直接出口（照常链接）。间接调用时目标先暂存，H 是一个到续点的直接出口，S 紧跟其后，`lea` 之后接原来的间接查找。H 只留在 RSP 下面、被调函数的红区里，被调函数自己的压栈会盖掉它；guest 栈上只有 Linux 会放的东西。
- **ret**（`emit_host_ret`）：读 `[rsp]` 得 G，按 G 的低 16 位（`movzx`，不动标志）读每进程的返回表（`X86_RETURN_ENTRIES`，紧接在查找表的条目之后，65536 项，每项是到返回记录的距离，0 指向空头）。返回记录 16 字节，放在调用所在块代码的最后：G 的键（与块头的键一样是 −G）、H 相对记录的 4 字节距离、魔数 `RETR`。键对上就把 H 写进 `[rsp]`，恢复 rax/rcx/rdx，宿主 `ret`。约 19 条指令。没对上时照常走单元格和查表，命中后把块入口写到 `[rsp-8]`，`lea rsp,[rsp-8]` 再 `ret`（`ret_tail`），让宿主返回栈的深度始终跟 guest 的调用深度一致。
- **每个调用一份翻译**：第一版原型 fib 慢 6 倍，原因是 gcc 的循环形状让两个块以同一个 `call` 结尾，返回表只能记其中一个 H，另一个的返回全部预测失败。现在 `call` 若不是块的第一条指令，块就在它之前结束，每个调用点只有一份翻译、一个 H。代价是更多的块（python 17945 → 18463）。
- **记录与表**：引擎在 `record_block` 里认出块末的记录（`x86_64_return_record` 校验魔数、G 在块的 guest 范围之内、距离落在代码之内）并登记到返回表；`forget_block` 撤掉；回收的条目和共享的空路（`empty_returns_in`）连同返回表一起清。被释放、被重写的代码与查找表一样处理：表项指向的记录在 16 字节里自带键，读到的若是别的块的记录，键对不上就落到查找。
- **故障与精确状态**：`push` 的故障是 guest `call` 的（RSP 不变，间接调用把暂存的目标寄存器恢复），宿主 `call` 多写的 8 字节在栈页边界上也可能故障，同样记为 guest 的 `call`；`ret` 读 `[rsp]` 和写 `[rsp]` 的故障都是 guest `ret` 的，寄存器先恢复。信号、kick 照常通过单步引到块入口，H（块中间）和 S 都只是路过。
- **返回栈的溢出、下溢、longjmp**：宿主 `ret` 的目标总是刚写进 `[rsp]` 的 H 或查到的块入口，返回栈只管预测：递归超过返回栈的深度、longjmp 跳过若干帧、guest 改返回地址，都只是预测失败，语义不变。
- **不用的地方**：compat、`frames_on_stack`、提前翻译、窗口、Windows 的 divert 和 `poll_safe_points` 的块不翻成宿主调用（Windows x64 worker 的行为不变，未在 wine 下运行）。调试开关 `--debug shadow-host-calls=on|off`；共享指纹记录这个开关，`X86_SHARE_VERSION` 升到 3。
- **共享与持久化的缺口**：共享模式下，经链接到达的持久化块不经过本进程的 `record_block`，它们的返回记录进不了本进程的返回表，这些块的 `ret` 全部落到查找，而且多一次 `ret` 的失配。要补就得在认领共享区域时扫一遍它的记录，原型没有做。

### 结果（x86-64 Linux worker，Intel Xeon 2.3 GHz 的 KVM 虚拟机，有其他负载，`taskset` 固定一个 CPU，交错 A/B，7 轮，毫秒中位数，`--debug shadow-no-share`）

| 负载 | native | off | on |
| --- | --- | --- | --- |
| fib | 18.7 | 24.1 | 36.9 |
| dispatch | 136.3 | 215.6 | 223.9 |
| interp | 139.8 | 161.1 | 170.3 |
| unwind | 46.6 | 84.4 | 107.1 |
| ret-mono | 45.2 | 46.3 | 86.5 |
| ret-poly | 60.4 | 119.5 | 115.2 |
| ind-fixed | 51.4 | 70.3 | 105.2 |
| ind-rotate | 65.4 | 165.3 | 179.4 |
| jcc | 141.0 | 128.5 | 146.9 |
| py-calls | 6.5 | 10.1 | 10.4 |
| py-dicts | 60.1 | 82.3 | 80.3 |
| awk（3M） | 1092 | 1761 | 1929 |
| awk CPU 时间 | 1081 | 1760 | 1923 |

on 对 off 的每轮差：fib +43…+59%（一轮 −7%），ret-mono +77…+99%，ind-fixed +32…+106%，unwind +19…+51%，jcc 0…+20%，ret-poly +21 −10 −6 −3 −16 −8 −1%，py-calls 0…+8%，py-dicts −8…+22%，awk +5…+19%（CPU 时间 +5…+15%），每一轮都更慢。

计数版（`--debug shadow-no-share`）：awk off 时 ret 内联命中 168M、单元格 195M、查表 105M，on 时返回表命中 468M（100%）；块 1116 → 1161，代码 282 KB → 268 KB（−5%，`ret` 不再有内联比较和单元格）。python off 时内联 1.03M、单元格 5.86M、查表 1.80M，on 时返回表命中 8.69M（99.9%），单元格 8100；块 17945 → 18463，代码 4.94 → 5.06 MB（+2.4%）。返回表的命中率不是问题。

启动（`python3 -S -c pass`，全是翻译，15 轮交错）：43.7 / 43.9 ms，没有差别。

共享模式（默认配置，7 轮）：第 1 轮两边相同；之后各轮用上持久化的翻译，on 比 off 慢 py-calls +71…+82%、py-dicts +84…+149%、awk +231…+277%。单独复现（同一个 `VMIA_HOME`，awk 依次跑 off on on off on off）：2004、2007、6816、2188、6607、1897 ms；慢的两次 on 本进程只翻了 171 块、认领了 253 块，其余共享块都经链接到达，从没登记过返回记录。多出的 4.8 s 摊到 4.68 亿次 ret 上约 10 ns 一次，正是一次宿主 `ret` 的预测失败（返回栈给的是 H，实际去的是查表找到的块入口）加上完整的查找，所以这是登记缺口，不是另一种效应。计数版在同样的序列里一块也没有认领（`shared_adopted=0`），两边都是 2.1–2.3 s，返回表命中 100%，所以它测不出这个差别。

返回目标随数据变的情形（`ret-rand`：一个叶函数从 8 个调用点之一调用，调用点每步由 xorshift 随机挑，`-O0`，2000 万步，3 轮）：native 250 ms，off 382 / 372 / 372，on 336 / 334 / 378。只有这种返回 BTB 猜不到的情形，设计 B 才赢约 10%。

同一形状的手写汇编（fib(32)，ms）：native 7.8–8.6，现在的 `jmp *` 形状 10.4–10.8，设计 B（S 在 H 之后）12.3–13.4，`rsb.c` 的设计 B 形状 12.4–13.5，push 再 `pop [rsp]` 17.9–21，S 放在块外、续点接在 `call` 之后（原型采用的形状）10.6。理想的设计 B 在可预测的返回上也只是追平 `jmp *`。

### 生成的代码

用 `--debug shadow-perfmap` 记下翻译的地址，从 `/proc/PID/mem` 读出来用 `objdump -b binary` 反汇编，ret-mono 每次循环走的是：循环块（`xor`、`mov`、`jmp` 到调用块）；调用块 `push 0x10028bb; call S`，H 紧接其后（`add r15,1; cmp; jne` 回到循环块）；块尾的 S `lea rsp,[rsp+8]; jmp` 叶函数；叶函数的 5 条指令；ret 的返回表路径（上面的 19 条）以宿主 `ret` 回到 H。每次 guest 调用恰好一次宿主 `call`、一次宿主 `ret`，`ret` 时 RSP 就是 `call` 压 H 的那个槽，中间没有别的 call/ret，没有绕过 `ret` 跳回调用者的路径；出口桩里的 `call` 只在第一次链接时走。ret-mono 多出的 40 ms 摊到 5000 万次循环上是 0.8 ns，约 2 个周期；返回若每次都预测失败要多 15–20 个周期（约 +350 ms）。所以单态站点的退步是指令数，不是返回栈失效。`rsb.c` 的设计 B 叶函数只有 4 条指令：表基址常驻 r13，rcx、rdx 随便用，索引就是小整数，不比较键。翻译出来的代码没有这些条件：guest 占着全部 16 个寄存器，`ret` 不能改标志，表项要校验键，所以每次 `ret` 都要暂存、恢复寄存器，从内存取表基址，再经两层间接找到 H。awk 不共享时返回表命中 100%，每次 ret 多出约 0.36 ns（约 1 个周期），同样是指令数。

### 为什么没有收益

- 现在的 `ret` 在单态站点上是内联比较加一次直接 `jmp`；设计 B 的 `ret` 要暂存三个寄存器、取表基址、算索引、读表项、比较记录的键、读距离、写 `[rsp]`、恢复，约 19 条指令，单态站点上（ret-mono、fib、ind-fixed）这就是全部的退步。
- `call` 一侧多了宿主 `call`、`lea` 和一次跳转，而且每个调用都要另起一块，块之间多了链接的跳转。
- awk 和 python 的多态返回在这台机器上已经被 BTB 按路径历史预测得很好（ret-poly、py-dicts 只赢在个别轮次）；宿主返回栈能省的只是预测失败，而这里没有多少失败可省。只有 `ret-rand` 这种返回目标真正随数据变的情形赢约 10%。
- 默认的共享模式下还要补上共享区域的返回记录登记（认领共享区域时登记它的全部记录，或者在返回表项为空时进引擎，在 G 之前几个字节处找调用所在的共享块），否则大幅变慢。不共享时返回表已经命中 100%，那里的数字就是补上以后的上限，所以补上也改变不了结论。

**不采纳。** 原型保留在 `host-calls-prototype`；要再试，先在暴露 PMU 的机器上确认真实负载的 `ret` 预测失败率（第 2 步的待办），而且 `ret` 一侧要短到与内联比较相当（例如把 H 直接放进 guest 栈槽旁、不经返回表），否则单态站点的退步抵掉一切。### 检查

原型下：单元测试通过；Windows x64 worker 能编译（没有在 wine 下运行）；check L 里 `shadow-follow`、`shadow-follow-no-share`（第 16 步的 `tests/linux/follow.c`）都通过，失败的只有已知的 `shell-import-run` 和下面两项：

- `shadow-share-adopt`：第二个进程比第三个多翻译约 100 块（关闭时 1468 对 1471，打开时 1609 对 1509）。还是登记缺口：返回到认领来的调用块时返回表没有记录，查找 G 也找不到从 G 开始的块（G 在共享的调用块中间），于是在 G 处另翻一块。
- `park` 挂住：`sendmmsg` 在第 8 条消息上得到 EINVAL，只返回 7，排空线程一直等第 8 条。原因在测试本身：musl 的 `struct cmsghdr` 是 4 字节的 `cmsg_len` 加 4 字节填充，musl 的 `sendmsg` 会在副本里清掉填充，`tests/linux/park.c` 却直接 `syscall(SYS_sendmmsg)`，填充是栈上没初始化的字节，而 Linux（和 core）按 8 字节读长度。原生运行和关闭宿主调用时，那里残留的是非 PIE 程序的 guest 返回地址，高 32 位是 0，碰巧通过；打开宿主调用时，那里残留的是 H（代码银行里的宿主地址），长度变成 0x500000000014。测试已改为先清零 `controls`（本步的提交），改后原生和原型（开、关）输出一致。这也说明设计 B 的一个可见后果：guest 栈上已经死掉的部分会留下宿主地址，读未初始化栈的程序会看到与原生不同的值（语义上允许，信号帧本来也会写那里）。

## JavaScriptCore

jsc 在多线程下的开销拆解、随后的修复和后续 TODO（返回预测、预热、校验页的根本方案等）另见 `perf-jsc.md`。
