# 影子引擎的内存和 CPU 开销

目的：量化影子（翻译）引擎相对原生执行多花的内存和时间，按测量结果逐项削减。每一步改动之后重新测量，数字记在本文。

## 测量手段

- **基准程序**：`tests/perf/run.sh [OUT_DIR]`，只在 x86-64 Linux 宿主上运行（与 `check L` 相同的条件）。它构建 Linux worker，然后：
  - `calls.c`（静态 musl，非 PIE）：`fib`（递归，每个节点一次 call 和一次 ret）、`dispatch`（函数指针表上的间接调用，随机目标）、`interp`（字节码解释器：每条指令一个 switch，即经跳转表的间接跳转，外加算术函数调用）、`unwind`（setjmp/longjmp 跳出嵌套调用：一批永不发生的返回）。
  - `pyloop.py`：宿主自带的 `python3`（动态链接、非 PIE、6.7 MB 代码）经 worker 运行，`py-calls` 是递归函数调用，`py-dicts` 是字典和排序。代表大型、真实的调用密集程序。
  - 每项跑 `PERF_REPEAT`（默认 3）次取最快值。AOT 先跑一遍填缓存（不计时），之后的运行从缓存加载。
  - `forks.c`：父进程 fork N 个（默认 16）子进程，每个跑一点 C 库代码后挂起；全部就绪后对整个进程树求和（`tests/perf/memory.py`）：`rss`、`pss`、`private`（私有页）和 `commit`（私有可写映射的大小，即 Linux 计入 `Committed_AS` 的部分）。`committed_delta` 是启动前后系统 `Committed_AS` 的差，受机器上其他进程干扰，只作旁证。
- **引擎统计**：`X86ShadowStats` 新增 `bank_bytes_reserved`、`bank_bytes_committed`、`metadata_bytes`（块、链接、写监视页记录占用的堆内存；查找表另有固定 1 MiB）、`lookups`（引擎 C 代码里的查找次数）和 `indirect_misses`（翻译代码的内联探测落空、进入 `x86_64_shadow_dispatch_indirect` 的次数）。`x86_shadow_print_stats` 打印一行；Linux worker 在 `ELFRUN_SHADOW_STATS` 设置时于 guest 调用 `exit_group` 前打印，Windows worker 的 `--stats` 改为调用同一函数。
- 内联探测命中（单元格命中、查找表命中）不计数：计数要在翻译代码里加内存写，会改变被测对象。宿主上没有 `perf`，分支预测失败率无法直接读到，下文的结论来自对照实验。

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
- RSS 大头不是银行：每个 worker 进程约 1.7 MB 的 `.bss`（查找表 1 MiB、块哈希桶 512 KiB 等，`clear_table` 写满整张表）和 worker 自身的映射。fork 之后这些页是共享的写时复制页，所以 PSS 只有 RSS 的十分之一。
- **AOT 在 python 上比 shadow 慢 5–14 倍**，见下文"跨银行的直接分支"。

## 第 1 步：代码银行按需提交

`X86ShadowHost.allocate_code` 改为只保留地址空间（Linux：`PROT_NONE` 加 `MAP_NORESERVE`；Windows：`MEM_RESERVE`、`PAGE_NOACCESS`），新增宿主原语 `commit_code(address, size)`（Linux：`mprotect` 成 RWX；Windows：`VirtualAlloc(MEM_COMMIT, PAGE_EXECUTE_READWRITE)`）。引擎按 `X86_CODE_COMMIT_STEP`（64 KiB）分别提交银行头部向上增长的代码区和尾部向下增长的单元格区，中间的间隔一直只是保留。没有 `commit_code` 的宿主仍须给出整块可用内存，行为与以前相同。

- `x86_shadow_adopt_bank` 负责提交并写银行头部。AOT 缓存的安装顺序相应改成"保留、采用（提交并写头部）、再复制头部之后的代码"：头部本来就由采用时重写，缓存里的那份从不使用。
- 翻译一个块时，在拷入代码之前提交它和它的单元格所需的范围；提交失败与银行写满一样当作翻译失败。
- fork：Linux 的 fork 是宿主 fork，银行的提交状态原样继承。Windows 的 fork 快照（`windows/fork.c`）只包含 guest 内存区域，不含代码银行，子进程的引擎重新翻译，所以不受影响。
- `x86_shadow_reset_all`（Windows 的 execve）保留已提交的部分以便复用，不归还。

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
- **aarch64 每页 16 KiB 的 `offset_map`**、**AOT 缓存读回私有内存**：属实，见第 3、4 步。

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
