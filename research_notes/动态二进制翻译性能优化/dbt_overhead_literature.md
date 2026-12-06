# DBT 开销来源与优化收益：跨系统文献与测量综述

（面向 vmia 影子引擎：x86-64→x86-64、x86/arm64→arm64，与 guest 同地址空间。当前症状：fib 递归与随机间接调用 1.65x，setjmp/longjmp 2x，Python 解释器约 2x；开销集中在间接跳转与 `ret`，`ret` 路径为“按点缓存格 → 哈希表 → `jmp [mem]`”。）

说明：所有数字都附来源链接。标为“推断”的内容是笔者根据引用结果推出的，不是原文结论。主要一手来源已全文阅读：Bruening 博士论文（MIT 2004）、Kim & Smith MICRO 2003、Gorgovan/d'Antras/Luján ICPE 2018（MAMBO）、HDTrans（Sridhar 等）、Sullivan 等 IVME 2003。Hiser 等 CGO 2007 和 d'Antras 等 TACO 2016 的全文没有取到，只能用摘要或二手描述（见各节 Gaps）。

---

## 1. 开销分解：间接跳转、返回、块边界簿记、flags、code cache 缺失、i-cache/iTLB

### Takeaway
在已发表的 SPEC 类分解里，进入稳态后几乎所有直接开销都来自间接跳转和返回的目标查找（DynamoRIO：SPECINT 上 IBL 加 trace 内比较约占 5–20% 执行时间），其中返回是数量最多的间接跳转类型。另一部分开销不显示在翻译器自身代码里：查找表带来的 D-cache 压力，以及 `ret` 改成 `jmp` 后失去 RSB 预测导致的分支误预测。块边界簿记和翻译本身在稳态下可以忽略。

### Cited Findings
**DynamoRIO（Bruening 论文，Pentium 4，SPEC2000，PC 采样）**
- 平均时间分布：应用代码 93.66%（trace）加 0.11%（基本块），trace 内间接跳转比较 1.73%，内联的 IBL 3.89%，IBL 其余部分 0.40%，DynamoRIO 其余全部（建块、建 trace、上下文切换等）0.21%。— [Bruening 2004, Table 7.8 / Fig 7.7](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 间接跳转密集的程序开销集中得多：perlbmk 的内联 IBL 占 13.83%、trace 内比较 5.28%、IBL 其余 1.18%；gcc 分别为 13.22%、3.15%、1.80%；crafty 为 13.17%、3.07%、2.01%；gap 为 11.79%、6.92%、1.02%；vortex 为 11.76%、2.83%、1.40%。— [Bruening 2004, Table 7.8](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 作者指出，这些 DynamoRIO 新增代码的时间加起来解释不了全部墙钟减速，说明应用代码在 code cache 里本身也跑得更慢。性能计数器显示根因是 DynamoRIO 自身数据结构（主要是间接跳转查找表）带来的额外 D-cache 压力；cache 越大的机器上相对减速越小。— [Bruening 2004, §7.2.1](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 在 DynamoRIO 自身的少量时间里，建块占 37.5%，建 trace 占 45.5%，dispatch 占 8.4%，上下文切换占 8.6%。— [Bruening 2004, Table 7.9](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 分支密度：SPECINT 平均 17.25% 的动态指令是分支，其中间接跳转占 1.35%。间接跳转中 ret 占 84.4%、indirect jmp 占 9.2%、indirect call 占 6.5%。perlbmk 是 51.6% ret、40.1% jmp、8.4% call；服务器负载的 indirect call 占比高达 28.1%。作者原话是 “return instructions are the most common type across all benchmark groups”。— [Bruening 2004, Table 7.4](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 各组件的贡献（相对前一配置的调和平均时间变化，SPECFP / SPECINT / Desktop）：
  - 只有基本块 cache 时分别是原生的 3.5x、17.2x、11.3x（最差 37.8x）。
  - 链接直接跳转后再降 81.8%、94.7%、91.5%。
  - 链接间接跳转后再降 40.7%、70.1%、65.6%。
  - trace 带来 −3.2%、−13.6%、−17.1%（单个程序最多 −33.9%）。
  - 内联哈希查找带来 −0.8%、−3.2%、−1.0%（最多 −13.9%）。
  - 开放寻址哈希表在 SPECINT 上 −5.6%。
  - lea/jecxz 加 lahf/seto 相对 pushf 带来 −10.1%、−25.1%、−15.5%（最多 −79.4%）。

  — [Bruening 2004, Table 7.10](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 把原生程序里的 `ret` 换成语义等价的 “add esp 加 jmp [ret addr]”，SPEC2000 上最多慢约 20%，调和平均接近 5%；微基准里间接 jmp 可比 ret 慢一倍。作者称返回和间接跳转在预测上的差距是 “the single largest obstacle toward achieving comparable-to-native performance on IA-32”。— [Bruening 2004, §4.2, Fig 4.5](https://www.burningcutlery.com/derek/docs/phd.pdf)

**Kim & Smith（MICRO 2003，模拟 4 路超标量，SPEC2000 整数）**
- 采用常规 software jump-target prediction（compare-and-branch，失败再进共享 dispatch）的 code cache，IPC 比原二进制低 14.6%。作者认定无法使用常规返回地址栈是 code cache 系统最主要的性能限制。— [Kim & Smith MICRO'03](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)
- 没有间接跳转链接时动态指令数多 35%。软件预测把它降到约 16%。双地址 RAS 再减少总指令的 10.6%，因为返回几乎不再进入 dispatch。— [Kim & Smith MICRO'03](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)
- 常规链接方式的误预测比原程序多 46%，多出来的主要是共享 dispatch 代码里那条间接 jmp。把 dispatch 代码复制到每个间接跳转后面（“threaded”，与线程化解释器同理）能把这类误预测减少 44%，但仍比原程序多 23%。— [Kim & Smith MICRO'03](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)

**MAMBO（ARM，ICPE 2018）**
- 作者认为把间接跳转的 SPC 查成 TPC 是 DBM 系统 “the major source of overhead”。最优配置在 SPEC CPU2006 上的几何平均开销按微架构从 12%（APM X-C1）到 21%（Jetson TK1）不等。— [Gorgovan et al. ICPE'18](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- SPECint 的开销高于 SPECfp，原因是前者偏控制流受限。— [ICPE'18](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)

**其他**
- Borin 等的 IISWC 2009 论文把 DBT 开销分成五大类并逐类量化，但只拿到了摘要，具体数字没有取到。— [IEEE 记录](https://unpaywall.org/10.1109%2FIISWC.2009.5306785)
- Hiser 等（CGO 2007，Strata，SPEC CPU2000）的结论是：间接跳转目标翻译是 SDT 的主要开销，正确选择和配置 IB 机制能显著降低开销。二手描述称其实验发现带内联查找代码的大型共享 IBTC 降幅最大，sieve 的表现随机器而变。— [DBLP/书目](https://dblp.org/rec/conf/cgo/HiserWHDMC07)、[bibtex](https://bibtex.github.io/CGO-2007-HiserWHDMC.html)（二手）

### Inferences
- 推断：vmia 在 fib 和随机间接调用上的 1.65x 远高于 DynamoRIO 在 SPECINT 上约 5–20% 的 IBL 份额。这与 Bruening 和 Kim & Smith 的结论一致：在 call/ret 密集的微基准里，几乎全部差距来自 ret 失去 RSB 预测，加上查找指令和查找表的 D-cache 占用。fib 每几条指令就有一对 call/ret，所以这种 1.6x 级别的倍数符合预期（Bruening 的微基准里 jmp 替代 ret 就达到 2x）。
- 推断：块边界簿记和翻译开销在稳态下不足 1%，优化方向应集中在 ret 和 indirect call/jmp 的路径上。

### Gaps
- Hiser CGO'07 和 TACO'11 的具体数字（如各配置的平均开销、IBTC 大小曲线）没有取到全文。DTIC 副本返回 403，作者主页没有找到。
- Borin 等 IISWC'09 的五类开销百分比没有取到。
- 没有找到把 flags 开销和 code cache 缺失放在同一张表里拆分的现代（Skylake 及以后、Apple M 系列）研究。

---

## 2. 解释器类负载（Python/Lua/JS 的 switch dispatch）

### Takeaway
解释器正是普通 DBT 表现最差的一类：dispatch 那条 `jmp [table]` 高度多态，NET 式 trace 的静态内联猜测几乎总是失败。文献里收益最大的做法有两类。一是让每个间接跳转点有自己的预测路径（per-site 内联缓存加“最近一次目标”自适应更新，或复制 dispatch 代码），这样硬件 BTB 能按点区分。二是把返回交给 RSB。专门面向解释器的“逻辑 PC”trace 能带来大幅加速，但需要解释器配合加注解。

### Cited Findings
- SPEC2000 中的两个解释器（perlbmk 是 Perl 解释器，gap 是代数系统解释器）在 DynamoRIO 下的 IBL 份额是全套里最高的：perlbmk 内联 IBL 13.83%、trace 内比较 5.28%；gap 分别为 11.79% 和 6.92%。gap 关掉 eflags 恢复后能快近 20%（见第 3 节）。— [Bruening 2004, Table 7.8, §4.4](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 解释器里普遍使用的间接跳转会挫败 DynamoRIO 的 trace 策略。DynamoRIO-with-LogPC 用 (native PC, logical PC) 二元组标识 trace，以突破这一点。— [Sullivan et al. IVME'03](https://groups.csail.mit.edu/cag/rio/IVME03.pdf)
- 在 fib-recurse 基准上，逻辑 PC tracing 反而比普通 DynamoRIO 慢，原因是大量返回都要去查逻辑基本块表。在各项优化里，单项收益最大的是 call-return matching，常量传播本身贡献很小。— [Sullivan et al. IVME'03](https://groups.csail.mit.edu/cag/rio/IVME03.pdf)
- Baron 的 M.S. 论文报告，在 Kaffe 和 TinyVM 解释器上，DynamoRIO-with-LogPC 比原生快 50–90%。这是二手的搜索摘要，没有核对原文。— [Baron SM thesis](https://commit.csail.mit.edu/papers/2003/iris-SMthesis.pdf)
- Kim & Smith 的 “threaded” 软件预测把 dispatch 代码复制到每个间接跳转之后，使 BTB 能按点预测。这比共享 dispatch 快 3.2%，间接 jmp 误预测减少 44%。作者明确把它类比为线程化解释器。— [Kim & Smith MICRO'03](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)
- MAMBO 的自适应间接跳转内联（AIBI）为每个点保留一对 (预测 SPC, TPC) 数据字。命中时只做一次 PC 相对 load、SUB 和 CBNZ；未命中时退回内联哈希查找，并无条件覆写这对预测值，相当于“最近一次目标”预测器。在 SPEC CPU2006 中间接跳转多的程序上，AIBI 的命中率与事后选“最常见目标”的静态 IBI 上界相当甚至略高，明显高于“首个目标”IBI。— [ICPE'18 §4.2, Fig 5](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- 预测值放在数据字里而不是立即数里，是因为 ARM 改代码要付出昂贵的 cache flush。未命中路径多两条无依赖的 store，在多数实现上影响很小。— [ICPE'18](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- 在 MAMBO 里实现 Pin 式 compare-and-branch 链（IBI）时，动态指令数明显下降，但开销反而上升，原因是 IBI 链带来的硬件误预测。在 xalancbmk 上，AIBI 让退休指令减少约 9%，hw_ras 让其增加约 3%，但 hw_ras 在两个平台上更快。— [ICPE'18 §4.2, §5.3.2](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- MAMBO trace 构建在间接跳转处终止，以避免 NET 的静态间接目标预测，因为间接跳转普遍多态，静态预测效果差。— [ICPE'18 §3](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- HDTrans 的 sieve 先哈希再链式比较（每条链是一串 compare-and-jump 代码块）。实测链长平均 1–2，从不超过 4。— [HDTrans (Sridhar et al.)](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)

### Inferences
- 推断：vmia 现在的“per-site cell → 哈希表 → `jmp [mem]`”在结构上接近 AIBI 或 IBTC。对 Python 的 switch dispatch（CPython 3.x 用 computed goto 时有多个 dispatch 点，否则是单一 switch）来说，命中率取决于“最近一次目标”能否命中。单一 switch 点上的命中率会很低。这时真正的成本是那条共享的 `jmp [mem]` 的 BTB 误预测，而不是查找指令数。
- 推断：可以借鉴 Kim & Smith 的 threaded 思路和 Pin 的 per-site 表，让哈希查找之后的最终跳转在每个间接跳转点各有一份（内联整个查找尾部，不跳到共享 IBL）。这样硬件间接预测器能用“点加历史”区分目标，现代 TAGE/ITTAGE 类预测器在原生解释器上正是靠这一点获得高准确率。不要用多项 compare 链，MAMBO 在 ARM 上的数据显示 compare 链误预测更多。
- 推断：Python 负载约 2x 中有相当一部分可能来自解释器 C 代码里的 call/ret（PyObject 方法、引用计数辅助函数），而不只是 dispatch。所以第 4 节的返回优化很可能同样关键。

### Gaps
- 没有找到在现代 CPython、Lua 或 JS 解释器上测 DBT（DynamoRIO、Pin、QEMU 用户态、Rosetta、FEX 等）开销的公开数据。
- “multiple-entry inline cache”（每点多项 MRU）对比单项 AIBI 的量化结果只有 MAMBO 的定性描述（IBI 链更差），缺少 x86 上的数字。

---

## 3. 寄存器保留与窃取；间接跳转点的 spill/restore 和 eflags 技巧

### Takeaway
在 x86 上，保存和恢复 flags 是间接跳转点最大的单项可避免开销：pushf/popf 对比 lea/jecxz 加 lahf/seto 在 SPECINT 上相差约 25%。DynamoRIO 的做法是：trace 内比较用不改 flags 的 `lea` 加 `jecxz`；只在 IBL 里用 lahf/seto 保存 flags；再把恢复挪到目标片段的 prefix，并对“先写 flags”的目标省略恢复（只有约 7% 的片段需要）。ARM 上的对应做法是 SUB 加 CBNZ。

### Cited Findings
- pushf/popf 用于 trace 内比较和 IBL 时，相比 lea/jecxz 的减速是 SPECFP 10.1%、SPECINT 25.1%、Desktop 15.5%，单程序最高 79.4%。sahf 方案为 6.5%、7.2%、3.7%（最高 25.4%）。lahf 加 seto 平均减速小于 10%。— [Bruening 2004, Table 7.10, §4.4, Fig 4.17](https://www.burningcutlery.com/derek/docs/phd.pdf)
- lahf 之后读 eax 会触发部分寄存器停顿（最多约 10 个周期）。消除停顿的常用模式（xor 或 sub 清零）都会改 flags，因此 DynamoRIO 把 flags 一直留在 eax 里直到恢复点，代价是多占一个 scratch 寄存器。— [Bruening 2004, §4.4](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 把 eflags 恢复从 IBL 挪到目标片段的 prefix 后，平均只有 7% 的片段需要恢复。gap 因此快近 20%。— [Bruening 2004, Table 4.23, Fig 4.24](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 违反透明性、完全不在间接跳转处保存 eflags，在若干整数程序上能超过 5% 收益，SPECINT 平均 −3.1%。理由是 gcc 从不生成跨间接跳转依赖 eflags 的代码，但 MSVC 生成的代码会。DynamoRIO 没有采用。另一个完全不碰 flags 的 IBL 方案（用 lea 加 movzx 代替 and 做哈希掩码）收益在噪声内，因此被放弃。— [Bruening 2004, Table 7.10, §4.4](https://www.burningcutlery.com/derek/docs/phd.pdf)
- `jecxz` 只有 8 位偏移，超过 128 字节的目标需要 landing pad。— [Bruening 2004, §4.4](https://www.burningcutlery.com/derek/docs/phd.pdf)
- MAMBO 的内联哈希查找按间接跳转类型最多 push 3 个寄存器作为 scratch。按点生成查找代码的好处之一是能利用该点的死寄存器，缩短关键路径。AIBI 的比较用 SUB 加 CBNZ，以保住 ARM PSR 中的 flags。— [ICPE'18 §4](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- HDTrans 认为 IA-32 这样寄存器紧张的架构上，FX!32 式影子栈比 return cache 有更高的寄存器压力。— [HDTrans](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- 一份二进制翻译专利同样称，x86 上影子栈因为要 spill 和 fill 影子栈指针而代价高。这是设计描述，不是实测。— [US9477453](https://patentimages.storage.googleapis.com/3d/77/f6/e25c297b31df43/US9477453.pdf)

### Inferences
- 推断：vmia 的 ret 路径若在比较 per-site cell 时用了 `cmp`，并为此保存和恢复 flags，就是最大的可削减项。可以改用 `lea`/`jrcxz`（x86-64 的 `jrcxz` 同样不改 flags）或 `sub` 加 `jrcxz` 的变体。在 arm64 上用 `cmp` 之外的 `sub` 加 `cbnz`，不需要 NZCV。
- 推断：x86-64 有 16 个 GPR。对同地址空间 DBT，可以用活性分析在 ret 点找死寄存器（调用约定下 ret 时 rcx、rdx、r8–r11 之类的 caller-saved 寄存器通常已死，但不能假设，必须分析或保守保存），从而免去 spill。arm64 上 x16、x17（IP0、IP1）在 ABI 上就是过程间 scratch，可作为天然候选（推断，需按 guest 代码验证）。

### Gaps
- 没有找到“永久窃取一个寄存器”（如 DynamoRIO AArch64 的 stolen register，或 Pin 的寄存器重分配）在 SPEC 上的量化开销数据。

---

## 4. 返回机制比较：影子栈、return cache、翻译后返回地址

### Takeaway
在 x86 上，把翻译后地址压栈、用原生 `ret` 是最快的（DynamoRIO 测得 SPECINT 平均 −7.1%，最多 −17.6%），但它破坏透明性（PIC 取基址、PLT 解析、手工读写返回地址、异常展开），通用程序上不可行。完全透明的软件影子栈在 DynamoRIO 上反而比哈希查找更慢（SPECINT +22.3%）：每次 call/ret 多出的内存操作超过了 RSB 带来的收益。ARM 上有一种既透明又能用 RAS 的方法：用真实的 BL 和 return-type 跳转。MAMBO 的 hw_ras 把 xalancbmk 开销从 96% 降到 66%。HDTrans 的 return cache 有 15–22% 的返回落回 sieve。

### Cited Findings
**翻译后返回地址（code cache return address）**
- 收益：SPECFP −1.3%，SPECINT −7.1%，最多 −17.6%。被拒绝的原因是透明性。— [Bruening 2004, Table 7.10](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 遇到的透明性问题：call 没有匹配 ret（`call next; pop` 取 PC）；ret 没有匹配 call（Linux PLT 的 `xchg (%esp),%eax; ret $8`）；PIC 从返回地址取基址；在后续基本块、甚至跨间接跳转读写返回地址。DynamoRIO 用模式匹配跑通了 SPEC，但大型桌面程序访问返回地址的情况太多，只能放弃。通用解要监视每条读栈的内存指令，不可行。— [Bruening 2004, §4.2.1, Fig 4.7](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 其他附带问题：中途接管时会遇到没见过 call 的 ret，需要调用深度计数；ret 目标可能已从 cache 删除；ret 也必须能被 unlink。— [Bruening 2004, §4.2.1](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Strata 使用非透明的 code cache 返回地址。— [Bruening 2004, 相关工作](https://www.burningcutlery.com/derek/docs/phd.pdf)
- fastBT 保持应用栈只存未翻译地址，因为某些程序依赖返回地址（例如异常管理）。— [fastBT SYSTOR'10 (Payer & Gross)](https://www.nebelwelt.net/files/10SYSTOR.pdf)（经搜索摘要，未取到全文）

**软件影子栈（透明，存 (应用返回地址, cache 返回地址) 对）**
- 与最优内联哈希查找相比，影子栈让 SPECFP 慢 8.9%、SPECINT 慢 22.3%，最多慢 46.9%。与非内联查找相比平均仍慢约 13%。原因是每次 call/ret 多出的内存操作和 D-cache 压力，压过了分支预测上的收益。— [Bruening 2004, §4.2.2, Fig 4.11, Table 7.10](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 单元素返回栈（针对叶调用）比完整影子栈好得多，但相对哈希查找的改进小于噪声。— [Bruening 2004, §4.2.2](https://www.burningcutlery.com/derek/docs/phd.pdf)
- longjmp 等情况会让影子栈失配，DynamoRIO 的处理是回退到哈希查找。另一种启发式是失配时持续弹栈直到命中或见底（Prasad & Chiueh 2003），这样能正确展开到祖先帧。— [Bruening 2004, §4.2.2](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 二手材料称，Payer 的幻灯片估计影子栈返回序列约 18 条指令；“return prediction”（在内联缓存里放上次目标，仅在未命中时查表）约 12 条，并且更快。— [fastBT AMAS-BT'09 slides](https://www.nebelwelt.net/files/09AMAS-BT-presentation.pdf)（经搜索摘要，未取到原文）

**Return cache（HDTrans）**
- call 处压未翻译返回地址，并把翻译后返回地址写入以“支配该 ret 的过程入口”为索引的 return cache 项。ret 不改栈，直接跳过该项。每个 call 的 postamble 会检查是否到达预期目的地，失败则进 sieve。— [HDTrans](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- 15%–22% 的返回落回 sieve，多数是因为返回支配关系跟踪失败。递归会造成 return cache 冲突。— [HDTrans](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- 与 FX!32 的影子栈（(guest PC, guest SP, 翻译返回地址) 三元组）相比，影子栈是精确的，对某些递归模式更有吸引力，但需要特殊处理 longjmp 和异常。return cache 更易实现，寄存器压力更小。— [HDTrans](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)

**Pin**
- Pin 用函数克隆（polyinstantiation）特化多个调用点调用的函数，使 ret 能直接返回，代价是在翻译 cache 中重复生成 trace。— [HDTrans 的相关工作描述](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)

**透明又能用硬件 RAS 的方法（ARM，MAMBO hw_ras）**
- 做法有三步。call 翻译成以真实 call-type 指令（BL）结尾的序列，让硬件压 RAS。紧接着放置“预测返回点”的翻译。ret 翻译成 return-type 指令（BX LR），让硬件从 RAS 弹出预测。要保证每条 call 指令在 code cache 中只有一份翻译。— [ICPE'18 §4.1, Fig 4](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- xalancbmk 在 APM X-C1 上开销从 96% 降到 66%，几何平均从 17% 降到 12%。gobmk 在同一平台上从基线 2.65x 降到 1.68x（加 trace），再降到 1.39x（加 hw_ras），IPCr 从 0.59 升到 0.78，再到 0.87。hw_ras 在 ODROID-X2 上无效。— [ICPE'18 §5](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- 相比 AIBI，hw_ras 更能减少分支误预测、L1 I-cache 缺失和 L2 load。— [ICPE'18 §5.3.2](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- MAMBO-X64（PLDI 2017）用 trace 利用硬件返回地址预测，在 Cortex-A53 上几何平均开销低于 7.5%，在 X-Gene 上比原生快 1%（摘要）。— [PLDI'17 页面](https://pldi17.sigplan.org/details/pldi-2017-papers/28/Low-Overhead-Dynamic-Binary-Translation-on-ARM)

**硬件视角（Kim & Smith）**
- 只加双地址 RAS（sw_pred.ras）就让 IPC 比原程序高 2.1%，比最好的纯软件方法高 15.4%，比常规方法高 19.6%。只有加了双地址 RAS 之后，分支预测性能才接近原程序。— [Kim & Smith MICRO'03](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)

**原生影子栈（CFI 场景，供对照）**
- 传统影子栈在 SPEC CPU2006 上平均开销 9.69%，并行影子栈 3.51%，最差分别为 52.5% 和 19.6%。另一研究报告“只用影子返回地址、不比较”为 3.65%。— [Dang et al. AsiaCCS'15](https://people.eecs.berkeley.edu/%7Edaw/papers/shadow-asiaccs15.pdf)、[Burow et al. "Shining Light on Shadow Stacks"](https://arxiv.org/pdf/1811.03165)（经搜索摘要）

### Inferences
- 推断：x86-64 上也可以照搬 MAMBO hw_ras 的思路做透明 RAS 利用。call 翻译成真实 `call` 到一个小桩，桩把栈顶的 cache 地址改写成 guest 返回地址，或者先 `push guest_ret` 再 `call`，后者能保持 guest 栈正确。ret 路径先查 per-site cell，命中后不 `jmp [mem]`，而是把目标放进栈中位置，用一条真正的 `ret`。这样硬件 RAS 中保存的正是 cache 返回点，可以正确预测。主要难点是 guest 栈上必须只出现 guest 地址。在 x86 上，call 压的是 cache 地址，需要在同一序列里改写，RAS 照样记录“真实 call 的下一条指令”。这一设计是推断，要用微基准验证 RAS 在“call 后改栈再 ret”时是否仍命中。RAS 按 call 的下一条地址工作，与栈内容无关，所以理论上可行。
- 推断：对于 setjmp/longjmp 的 2x，影子栈或 RAS 方案在 longjmp 后会失配。软件影子栈应采用“失配时弹栈到命中”的策略。若用 RAS 方案，失配只是一次误预测，再回退到哈希，正确性不受影响。
- 推断：Bruening 的影子栈在 Pentium 4 上更慢，与 D-cache 压力和当时的内存操作代价有关。在现代核心上，“只存 cache 返回地址、ret 时比较 guest 地址”的影子栈可能更有利，但没有找到现代 DBT 上的复测，需要自测。

### Gaps
- 没有找到虚拟化硬件（嵌套分页、VM 内）上测返回机制的公开数据。
- 没有找到 x86-64 上的透明 RAS 利用方案（类似 hw_ras）的公开测量。
- fastBT 返回预测与影子栈的 SPEC 对比数字只见于幻灯片摘要，未核实。

---

## 5. Code cache 内的代码布局（冷热分离、trace 布局、对齐）

### Takeaway
trace 和超块（把热路径上的块顺序放在一起）是布局优化里收益最一致的一项：DynamoRIO 在 SPECINT 上 −13.6%，MAMBO 在所有 ARM 微架构上都是最大单项收益，并显著减少 I-cache 和 iTLB 缺失。代价是代码复制和 exit stub 占用的空间：exit stub 最多占 code cache 的 2/3。

### Cited Findings
- DynamoRIO 的 trace 带来 SPECFP −3.2%、SPECINT −13.6%、Desktop −17.1%，单程序最多 −33.9%。消除无条件跳转（elision）带来 Desktop −5.4%（最多 −13.5%）。把直接跳转 stub 单独存放（hot/cold 分离）只带来 −0.4% 到 −2.6%（最多 −8.6%）。— [Bruening 2004, Table 7.10](https://www.burningcutlery.com/derek/docs/phd.pdf)
- MAMBO 中 trace 优化的整体效果 “by far the largest”，因为它改善了 code cache 局部性并减少了执行的跳转数，对多数程序、所有微架构都有效。各平台最优配置比基线减少开销 27%（ODROID-XU3）、41%（Jetson TK1）、45%（Tronsmart R28）、50%（ODROID-X2）、54%（APM X-C1）。— [ICPE'18 §5](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- 性能计数器显示，MAMBO 的各项优化在受影响程序上带来的变化范围约为：I-cache 缺失 −10% 到 −26%，iTLB 缺失 −7% 到 −41%，分支误预测 −8% 到 −48%。也有配置让某些事件增加，例如分支误预测 +25%、iTLB +14%（Table 6，原表按平台和优化列出）。— [ICPE'18 Table 6](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- 超块 code cache 总体上减少 I-cache 缺失，复制 dispatch 代码的 threaded 变体除外。使用 JTLT 的方法 I-cache 缺失减少 6.3%（排除 gzip）或 24.3%（含 gzip）。7.7% 的 IPC 增益里有 1.5% 来自 I-cache 效果。— [Kim & Smith MICRO'03](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)
- Apala（UVA 博士论文，Hazelwood 与 Soffa 指导）对比了各种 trace 选择和链接策略。多块 trace 加 lazy linking 有更好的 code cache 局部性和更少的上下文切换，最佳方案在中等长度负载上提速 5%，在长时间运行负载上提速 20%，内存效率提升 20%。在 Pin 中，翻译代码、辅助代码和数据结构分别占总内存需求的 23%、41%、36%。— [Apala dissertation](https://www.cs.virginia.edu/~soffa/research/dissertations/apala-dissertation.pdf)
- Exit stub 最多占 code cache 的 66.7%。四项技术能节省 43.5% 空间并提速 1.5%（Guha、Hazelwood、Soffa，HiPEAC 2007，嵌入式环境），这是二手摘要。Apala 论文中各方案组合节省 43.6% 内存。— [Apala dissertation](https://www.cs.virginia.edu/~soffa/research/dissertations/apala-dissertation.pdf)
- 分代 code cache 比统一 cache 平均降低 18% 的缺失率（Hazelwood & Smith）。— [Hazelwood & Smith, generational cache](https://www.cecs.uci.edu/~papers/micro03/pdf/hazelwood-GenerationalCache.pdf)（经搜索摘要）

### Inferences
- 推断：vmia 的问题集中在间接跳转，trace 对 fib 和随机间接调用帮助有限，因为 trace 会在间接跳转处终止。但对 Python 解释器中 dispatch 之间的直线 handler 代码，把 handler 内的块顺序布局（elide 无条件跳转，冷 stub 外置）预计有个位数百分比的收益。
- 推断：没有找到专门量化“片段对齐”（例如 16 或 32 字节对齐）在 code cache 中收益的研究。

### Gaps
- 没有找到 code cache 内对齐效应的公开测量。
- 没有找到 hot/cold splitting 作为独立变量在现代 x86 DBT 中的测量（DynamoRIO 的 “separate direct stubs” 是最接近的数据）。

---

## 6. 大二进制：跨远距离 code cache 的链式直接跳转与 trampoline 成本

### Takeaway
公开数据很少。可确认的是 exit stub 和 trampoline 一类辅助代码会占据大量 cache 空间（Pin 中辅助代码占 41% 的内存需求，exit stub 最多占 cache 的 66.7%），并因 I-cache 和 iTLB 压力间接降低性能。

### Cited Findings
- Exit stub 是在翻译代码和翻译器之间充当 trampoline 的辅助代码。在 Pin 中，翻译代码、辅助代码、数据结构分别占 23%、41%、36% 的内存。— [Apala dissertation](https://www.cs.virginia.edu/~soffa/research/dissertations/apala-dissertation.pdf)
- DynamoRIO 指出，链接目标可能落在 code cache 中距离更远的位置。jecxz 一类 8 位偏移的指令需要 landing pad。— [Bruening 2004, §3/§4.4](https://www.burningcutlery.com/derek/docs/phd.pdf)
- MAMBO 把 call 指令拆出的基本块紧接放在前一块之后，从而省掉一条直接跳转，说明作者认为相邻布局值得专门处理。— [ICPE'18 §4.1](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- Lazy linking 的影响为 +0.9%、+0.5%、+0.6%（最多 5.2%），说明链接本身的成本小。直接跳转链接（−81.8% 到 −94.7%）是最基础的收益。— [Bruening 2004, Table 7.10](https://www.burningcutlery.com/derek/docs/phd.pdf)

### Inferences
- 推断：在同地址空间设计中，arm64 的 B/BL 只有 ±128MB 可达。当 code cache 与 guest 镜像或其他 cache 分区相距超过这个范围时，必须经 ADRP 加 BR 或 LDR 加 BR 的 veneer，这会把一条直接跳转变成一次间接跳转，进入 BTB/间接预测器。x86-64 的 rel32 是 ±2GB。建议把 code cache 分配在 guest 代码附近（±2GB 或 ±128MB），并让热 trace 之间的链接保持在近跳范围内。这些是推断，没有找到量化研究。
- 推断：经 trampoline 的直接跳转如果用 `jmp [rip+x]`，在现代 x86 上可被 BTB 正确预测（单一目标），代价主要是多一条指令、多一个 I-cache 行和多一项 BTB 条目。

### Gaps
- 没有找到量化“跨远距离 code cache 链接”或 arm64 veneer 开销的公开论文或博客。

---

## 7. 测量方法：VM 无硬件 PMU 时

### Takeaway
DBT 文献中最常用、最可靠的手段是：PC 采样，把时间归到“应用代码 / 内联 IBL / trace 内比较 / 翻译器其余”；墙钟时间取多次运行的中位数；逐项开关的消融实验（Bruening Table 7.10 的做法）；有 PMU 时用 perf 计数 I-cache、iTLB 和误预测；没有硬件时用周期级模拟（Kim & Smith）。PC 采样本身很便宜（SPECINT 约 1%），在 code cache 里插计数器则很贵（39%）。

### Cited Findings
- DynamoRIO 用 PC 采样分解开销，代价为 SPECFP 0.2%、SPECINT 1.0%、最多 9.7%。exit count 插桩计数则贵得多：SPECFP 8.8%、SPECINT 39.2%、Desktop 18.2%、最多 94.4%。原因之一是计数要保存 eflags。— [Bruening 2004, Table 7.10, §7.3](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 方法学细节：每次取 3 到 7 次（奇数次）运行的中位数。1%–2% 的差异不能视为统计显著。墙钟时间在空载机器上最好。时间比率的平均使用调和平均。— [Bruening 2004, §7.1.1](https://www.burningcutlery.com/derek/docs/phd.pdf)
- 即使采样分解很完整，相加后仍解释不了全部墙钟减速，需要借助性能计数器找出 D-cache 压力这类“隐形”开销。code cache 对 VTune 来说是黑盒。— [Bruening 2004, §7.2.1, §7.3.2](https://www.burningcutlery.com/derek/docs/phd.pdf)
- MAMBO 用 Linux perf 计数 cycles、退休指令、L1D/L1I/L2 访问与缺失、L1 I/D-TLB 缺失、已执行分支、误预测分支，并用相对 IPC（IPCr）预测哪些程序能从微架构优化中获益。例如 gobmk 的 IPCr 从 0.59 升到 0.87 时，开销从 2.65x 降到 1.39x。— [ICPE'18 §5.3](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- 在 ARM 上，硬件分支预测率等微架构事件的影响常常大于指令数的小幅变化。— [ICPE'18 §4.2](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)
- Kim & Smith 用周期级模拟比较各种链接方式和硬件扩展的 IPC、误预测和 I-cache 缺失。他们也指出，先前在 PA-8000 上的结论（软件预测提速 6%）因为该处理器不预测间接跳转而不可迁移，说明结论对微架构敏感。— [Kim & Smith MICRO'03](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)
- 在 MAMBO 中，各优化的效果在不同微架构之间差异很大，需要两种不同的最优配置。— [ICPE'18 §5](https://research.spec.org/icpe_proceedings/2018/proceedings/p28.pdf)

### Inferences
以下均为推断，未找到直接文献：
- 在无 PMU 的 VM 中，`perf record -e cpu-clock`（软件 hrtimer 采样）仍能完成 Bruening 式的 PC 采样分解。前提是把 code cache 区间按“片段类型”导出成 perf map（`/tmp/perf-<pid>.map`），这样就能把样本归到“翻译后应用代码 / ret 查找 / 哈希 / 翻译器”。
- 微基准消融比全量负载更能定位问题：每项机制单独开关；各写一个 call/ret 深度循环、单目标与多目标的间接调用、setjmp/longjmp、switch 解释器循环；用 `rdtsc` 或 `clock_gettime` 计时。可以复刻 Bruening 的 “ret 换 jmp” 原生实验，得到当前硬件上 RSB 失效的上限代价。
- 误预测可以间接推断：同一段代码分别做成“目标固定”和“目标轮换”两个版本，时间差即误预测代价。
- 如有可能，在裸机或允许 PMU 透传的宿主上做一次对照测量（Intel PT/LBR、perf stat）。也可以用 gem5 一类模拟器，或用 Valgrind 的 cachegrind/callgrind 估计 I-cache 和分支行为。但这类工具本身就是 DBT，与 vmia 同时运行不现实，只适合对生成代码做离线分析。

### Gaps
- 没有找到专门讨论“VM 内无 PMU 时测 DBT 开销”的文献或博客。
- 没有找到 Intel PT 在 code cache 上做 DBT 开销归因的公开案例。
