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
- 内联探测命中（单元格命中、查找表命中）不计数：计数要在翻译代码里加内存写，会改变被测对象。这台虚拟机不暴露硬件 PMU（`perf` 只有 `cpu-clock` 采样，`bench.py run --perf-record` 用它），分支预测失败率无法直接读到，下文的结论来自对照实验。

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
- RSS 大头不是银行：每个 worker 进程约 1.7 MB 的 `.bss`（查找表 1 MiB、块哈希桶 512 KiB 等，`clear_table` 写满整张表；后来查找表和哈希桶移到宿主给的内存里，空表是零页，不再写，见 05-engine.md"execve 复位"）和 worker 自身的映射。fork 之后这些页是共享的写时复制页，所以 PSS 只有 RSS 的十分之一。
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

## 对外部分析中各项"已知开销"的核对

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

分析：被调用代码在两次 `call`/`ret` 之间改写了宿主栈上 guest 返回地址所在的槽（设计 B），或在 RSP 切换后栈帧不再与 RSB 的假设一致（设计 A），微基准 `rsb.c`/`rsb2.c` 证实这台机器（KVM 虚拟机上的 Xeon）在这种模式下宿主 `ret` 的预测失败率很高，而同一目标的 `jmp [mem]` 预测良好。现有的单元格加查找表路径每对 call/ret 只多约 0.5 ns，已经接近原生；能省的上限（fib 上约 14 ms/3000 万对）不抵所加的指令和失配成本。所以第 2 步不改翻译器，翻译器版本仍是 7。若将来要再试，前提是在真实硬件上先用 `perf stat -e branch-misses` 量化失配率。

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

现在 macOS（`host/darwin/fixed_native.c`）和 Windows ARM64（`worker/win32_aarch64.c`）共用一个引擎 `engine/shadow/aarch64.c`，翻译单位是 1 KiB 的区域（`FN_CODE_SHIFT` = 10，256 条 guest 指令；页保护仍按宿主页，macOS 上是 16 KiB）。每个翻译区域（`AArch64ShadowPage`）除代码外有：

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

## 第 7 步：aarch64 的调用、返回和间接分支

对应外部分析报告《动态二进制翻译性能优化》（不在仓库里）的第 1、4 项和第 8 项的 aarch64 部分。**只验证了正确性（编译检查和 qemu-aarch64 下的单元测试），还没有在真实 ARM 硬件（Apple Silicon、Windows ARM64）上计时**；下面的"预期"都是推断。

之前：guest 的 BR、BLR、RET 都把目标放进 x26，跳到所在 bank 头部共用的查找（`FN_BANK_INDIRECT`），以同一条 `br x16` 结束，所有间接分支共用一个预测项；BL 和 BLR 先用 `movz/movk` 把 guest 返回地址写进 x30 再跳转，RET 也走那条 `br`，宿主的返回地址栈完全用不上。

寄存器沿用现有约定（`shadow_abi.h` 开头有完整说明）：x18 是平台寄存器，从不碰，guest 的 x18 在线程状态里（虚拟）；x26 是引擎的临时寄存器；x27 是 `fixed_bias`；x28 指向 `AArch64ThreadState`；guest 的 x26–x28 也是虚拟的。查找借用 x16、x17，先存进 `FN_SCRATCH0/1`。宿主不能为线程打开 Arm 的影子栈（GCS），因为翻译代码的 `ret` 不回到它自己的 `bl`。

**每个分支自己的查找（第 1 项）**。BR、BLR、RET 在页代码里只是一条分支，跳到页代码之后它自己的桩（`shadow_emit.c` 的 `emit_site_stubs`）。桩内联查找（`emit_lookup`，约 24 条指令，注释里有完整序列）：按 `FN_TABLE_BASE` 取区域指针（地址依赖保证看到发布前写入的页内容，不需要 `ldar`）、比较 guest 区域、比较页的 `lookup_gen` 和线程的 `seen_gen`、从嵌在页开头的紧凑偏移表算出目标、加上 `shadow_base`，最后以它自己的 `br x26`（RET 是 `ret x26`）结束。少见情况仍交给 bank 头：`FN_BANK_HIT`（线程还没和这页同步过，要先 `isb`；或页的偏移表不紧凑，此时 `lookup_gen` 是 `FN_LOOKUP_GEN_NEVER`，永远走这里），`FN_BANK_MISS`（表里没有，交给引擎）。

**调用变成宿主调用（第 1 项）**。guest 的 BL 和 BLR 在页代码里是一条宿主 `bl`，跳到自己的桩，于是宿主 x30 和硬件返回地址栈里是 `bl` 的下一条，也就是 guest 下一条指令翻译的开头。桩把 x30 改成 guest 返回地址（guest 在 x30 里看到的永远是它自己的返回地址：宿主地址只在 `bl` 和桩的头几条指令之间存在，那里不是安全点，异步信号不会在那里停下），然后 BL 直接跳到目标（不可写页的页内目标是页内分支，否则经交叉桩，可链接），BLR 做上面的内联查找。`BLR x30` 的目标在 `bl` 之前存进 `FN_BRANCH_TARGET`。guest 的 RET 以宿主 `ret` 结束，返回到 guest 返回地址的翻译，正好是硬件返回地址栈预测的地址。

**返回栈（第 4 项，参照 Box64 和 FEX）**。每个线程在 `AArch64ThreadState` 里有 64 项的环（`FN_RET_STACK`，每项 16 字节：guest 返回地址、它的翻译的宿主地址；`FN_RET_TOP` 是最新一项的字节偏移，所以线程状态不需要特别对齐）。调用的桩在改 x30 之前把这一对压进环（8 条指令加 `movz/movk`）。`RET xN` 的桩先比较环顶的 guest 地址和 xN（`orr x26, x26, xN, lsl #63` 让奇数的 xN 永远不匹配，奇数 guest 地址因此可作"作废"标记）：相同就弹出并 `ret` 到环里的宿主地址（15 条指令，两次依赖加载）；不同就把环顶标为作废（不弹出，作废项不会被任何返回弹过，所以更早的项也一并失效，等于 O(1) 清空），再做内联查找。经虚拟寄存器或 xzr 的 RET 只查找。正确性不依赖环与 guest 栈同步：每一项都是"guest 地址 → 它的翻译"，只要这个翻译还在就是对的。所以失配（被调用者返回到别处、经别的寄存器返回、longjmp 越过多层栈帧）只是走查找，递归深于 64 层时环回绕，留下的项仍然是对的。

环里的宿主地址在引擎丢弃或替换翻译、退役 bank 时过期：这些地方设置 `returns_stale`，在本次操作释放引擎锁之前 `drop_return_stacks` 把所有正在翻译代码里运行（pinned）的线程的环全部标为作废，并把 `return_gen` 加一；其他线程下次进入翻译代码时（`pin_entry`）比较自己的 `ret_gen` 后清空。这和页表项的失效同在一次加锁操作里完成，所以与 guest 通过内存同步的线程不会再返回进旧代码；bank 只在所有线程重新进入之后才释放，那时它们的环已经清空。fork 的子进程同样重来。另外，恢复的上下文如果不是从上次保存处继续（信号处理函数、sigreturn、重启的系统调用、新线程、新程序，见 `aarch64_shadow_load_context`），环也清空：这时 guest 的栈或调用关系变了。

**出口移出热代码，分支可达性（第 8 项的 aarch64 部分）**。系统调用（`SVC #0`）和各种陷入（BRK、非 Linux 的 SVC、翻译器不支持或 guest CPU 没有的指令）原来在页代码里展开成最多七个字，现在也只是一条 `b` 到自己的桩。翻译代码到 bank 头的每条 `b` 都检查 ±128 MiB，超出则翻译失败而不是跳错；引擎在编译期断言 bank（不可写代码 64 MiB、可写代码 1 MiB）在 `b` 的范围内、一次翻译的预留（`FN_MAX_TRANSLATION_WORDS`，每条 guest 指令 64 个字，RET 的桩最长，47 个字）在 CBZ/B.cond 的 ±1 MiB 内，所以不需要跳板（veneer）。链接直接分支本来就检查 `b` 的范围。

**翻译器版本**。aarch64 的翻译从不持久化（没有 AOT 缓存，快照也不保存引擎的翻译，见 `core/snapshot/snapshot.h`），所以没有翻译器版本或构建标识需要递增；改变的只是同一次运行里的代码格式。

测试（check X，`tests/arch/run.sh aarch64`，guest 程序在 qemu-aarch64 的 cortex-a57、neoverse-n1、max 三种 CPU 上运行）：

- `tests/arch/aarch64/guest_call_return.c`：测试自带一个最小引擎，按需翻译用汇编写的 guest 程序，分三种页（不可写、可写、非紧凑偏移表）各跑一遍：匹配的调用和返回、3000 层的递归（跨两个区域互相调用）、被调用者返回到别处和经别的寄存器返回、setjmp 之后 50 层深的 longjmp 再继续调用、在调用链最深处丢弃全部翻译（旧代码覆盖成 UDF，环若没清空就会执行 UDF 而崩溃；去掉清空确实崩溃）、经 x9、x16、x17、x18、x26、x30 的 BLR 跳到 256 个目标、经 x16、x17、x26、x30 的 BR 跳表；检查结果、x30 里的 guest 返回地址（BL 和 BLR x30 之后）、x15–x17、NZCV、sp，以及热身后不再调用引擎；清空页表后，60 层和 1000 层的递归只有一次引擎调用（返回到没有对应调用的 `guest_exit`），即返回全部由环完成。
- `tests/arch/aarch64/test_page_metadata.c`：调用点在页代码里是一条宿主 `bl`、其余是一条 `b`，桩的开头（压环、弹环、虚拟寄存器的读取）和结尾（`ret x26`/`br x26`），桩能映射回 guest 指令；系统调用和陷入是一条 `b`；bank 头超出 ±128 MiB 时翻译失败。
- 原有的 `guest_branch_dispatch.c`（bank 头的直接分支路径，含 `uint32_t` 偏移表）、`guest_isa.c`（陷入在自己的 pc 停下）、`guest_safe_point.c` 照常通过。

在真实硬件上计时（尚未做）。在第 7 步之前的提交（`f0ce8a3`）和之后各构建一次 worker，用 `zig cc -target aarch64-linux-musl -O2 -static tests/perf/calls.c -o calls` 构建 guest 程序：

- Apple Silicon：`sh runtime/build.sh OUT`，然后 `hyperfine --warmup 3 -N 'OUT/elfrun run calls fib' 'OUT/elfrun run calls dispatch' 'OUT/elfrun run calls interp' 'OUT/elfrun run calls unwind'`（`calls` 自己也打印各负载的耗时）；`ELFRUN_SYSCALL_STATS=1` 打出 `indirect_misses`，应与之前相同。分支失配用 Instruments 的 CPU Counters 对比 `BRANCH_INDIR_MISPRED_NONSPEC`、`BRANCH_RET_INDIR_MISPRED_NONSPEC`。
- Windows ARM64：`sh runtime/tools/build_windows.sh OUT --arch aarch64 --zig ZIG`，在 Windows ARM64 上 `hyperfine --warmup 3 -N 'OUT\elfrun-arm64.exe run calls fib'`（其余负载同上），失配用 WPR 的 PMU 源（`wpr -pmcsources` 列出的 `BranchMispredictions`）。
- 预期（未验证）：`fib`、`unwind`（大量 call/ret）和 `dispatch`、`interp`（间接调用、跳表）获益；`unwind` 的 longjmp 会让环失配，退回查找，不应比之前慢。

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

x86-64 的调用和返回路径（第 2 步）经实测不是瓶颈，没有改动；aarch64 的调用、返回和间接分支见第 7 步，尚待真实硬件计时。

## 第 8 步：JIT 和自修改代码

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
5. **aarch64 的 `IC IVAU`**：架构要求修改代码后对改过的行执行 `IC IVAU`（本运行时报告的 `CTR_EL0` 中 DIC=0），翻译器把它变成对引擎的调用，精确丢掉那一行的翻译。页保护仍是后备：释放时不丢翻译，只标"未核对"；页再次受保护时，引擎用快照比对保留的翻译单元，丢掉字节变了的（`ShadowWatchOps.verify`）。
