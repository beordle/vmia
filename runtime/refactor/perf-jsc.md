# JavaScriptCore 在影子引擎上的开销（Linux x86-64 worker）

目标：JavaScriptCore（WebKit 的 JS 引擎，Ubuntu 包 `libjavascriptcoregtk-bin` 的 `jsc`）在 vmia 里比原生慢 4.3–5.8 倍，而同一台机器上 `Mt.java` 已经降到约 2.1 倍。先把 jsc 的开销拆开，再按数据修。vmia 的最终负载是多线程 JIT 桌面程序（WebKit、Electron），jsc 是其中最核心的一个。背景见 `perf-shadow.md`（"JIT 和自修改代码"、第 15 步）和 `perf-locks.md`。

## 怎么量的

只在本容器上量：4 核、共享、Firecracker 客户机，没有硬件计数器。

- 负载：`tests/perf/jsc_mt.js`（每轮起 4 个 test262 agent，每个 agent 一个新 VM，跑同一份 Octane 风格的混合计算；稳态是第 3 轮以后的中位数）；单线程对照是同一个 `work()` 在主线程里跑 12 轮（不提交，脚本见下）；剖析时把轮数改成 30，让稳态占大头。
- 宿主侧：`perf record -e cpu-clock`（`--call-graph dwarf` 看调用者）、`strace -c -f`、`perf probe` 在 worker 的 `handle_syscall` 上数 guest 系统调用。
- 翻译代码的归属：`ELFRUN_SHADOW_PERFMAP=1` 写出的 `/tmp/perf-PID.map` 把每段代码命名为 `shadow.KIND.RIP`。翻译代码在 memfd 映射里，perf 不读这个 map，所以用脚本把样本 IP 对到 map 里，按 body、lookup、stub 分类；块尾的源字节校验算在 stub 里（JIT 区的大 stub 几乎全是校验）。热点指令用 gdb 附加到运行中的 worker 反汇编确认。
- 引擎侧：`ELFRUN_SHADOW_STATS` 和计数构建（`-DX86_SHADOW_COUNTERS=1`）。取 6 轮和 30 轮两次运行的差，除以 24，就是每轮稳态的增量。

时间只跑 1–2 轮看方向，结论以计数和剖析为准。

## 开销拆解（起点 `11e54d3`）

`jsc_mt.js` 30 轮，同一次运行。原生整次约 2.0 CPU 秒（`time` 的 user），vmia 约 12.4 CPU 秒（4 kHz 采样 49568 个）。

| 块 | CPU 秒 | 占比 | 依据 |
| --- | --- | --- | --- |
| 查找里读单元格指向的块头（多线程争用同一缓存行） | 约 3.1 | 25% | 热点集中在两个 lookup 桩的同一条 `mov rcx,[rdx]`：JSC 的 VM 入口 `call *%rdi`（进各 agent 自己的 JIT 代码）和它返回后的 `ret`。单线程运行里同一条指令只占 1%。表命中每次都把块写进单元格，4 个线程去往不同目标，单元格所在的行在核间来回 |
| 其余查找（单元格、表、未命中的分派） | 约 1.4 | 11% | 每轮稳态约 2.35 万次 `ret` 落空进分派器，约 120 万次表命中；内联比较命中 0 次（见第 2 项） |
| 翻译出的 guest 代码本身 | 约 3.4 | 28% | libJavaScriptCore 的 body 2.97 s，JIT 代码的 body 0.46 s |
| JIT 页的源字节校验 | 约 1.3 | 10.5% | JIT 区的块尾校验段，是 JIT 代码 body 的近三倍。30 轮里 140 个校验页、7597 次"进块发现过期"：JSC 进程级的可执行内存被每轮的新 VM 反复复用，页每轮都在变 |
| 内核 | 约 1.7 | 14% | 宿主 futex 约 9.2 万次（guest 只有 2088 次），按调用者几乎全是引擎锁（翻译开始和结束的 `x86_shadow_lock`）的睡眠和唤醒；mprotect 6071 次（guest 46 次，其余是写监视的 4686 次改保护）及其 TLB 击落 IPI |
| worker 的 C 代码 | 约 1.4 | 11% | `invalidate_range` 0.36 s：guest 的 madvise 每次在引擎锁下线性扫描全部约 13.5 万个块和 8 万个直接链接；其余是分派、翻译、解码 |

逐一排除的方向：

- **信号**：原生 `strace` 里 jsc 一次 `rt_sigreturn` 也没有，这个负载不用信号挂起线程（GC 和 VM traps 都不靠信号）。vmia 里宿主的 1696 次 `rt_sigreturn` 就是写监视的故障。
- **被陷出的指令**（CPUID、RDTSC 等）：6 轮运行 `traps` 共 266 次，其中 200 次是校验页的过期陷出，其余可以忽略。
- **系统调用本身**：guest 只有 sched_yield 4655、futex 2088、madvise 726、mmap 161、mprotect 46 次。宿主多出的 futex、mprotect、sched_yield 都来自引擎，算在上表的内核一行里。
- **代码空间回收**：`recycles=0`，默认 bank 足够大。
- **重译**：单线程（12 轮）翻译 8.97 万块，多线程（6 轮，25 个 VM）9.16 万块，绝大部分是 libJavaScriptCore 本身；每轮稳态新增约 1900 块、作废约 1650 块、写故障约 190 次。

单线程的稳态对原生只有 1.6–2.7 倍（固定在一个 CPU 上 8.4 ms 对 5.4 ms）。多线程比单线程多出的，主要就是上表前两行和校验。

另一个发现：**内联比较（第 9 步）在高地址代码上从来没用上**。`learn_site` 要求 `-(目标)` 能放进 `lea` 的 32 位位移，而 guest 的库、PIE 和 JIT 都映射在 `0x4fff_xxxx_xxxx`，于是所有位点一出生就被跳过：jsc、python 的库和任何 PIE 的 `inline_links` 都是 0。`cpu.*` 基准用的是静态非 PIE 程序（低地址），所以一直没被发现。第 9 步记录里 `py-calls` "持平"也是这个原因。

## 修复

每项单独提交，都已合入 main。

### 第 1 项：多线程时，表命中只填空单元格（`5bf1541`）

单元格是每个间接分支位点的"上次目标"。之前表命中一律把块写进单元格。现在每个 bank 头里有一个字 `X86_BANK_SHARED_CELLS`，引擎在线程登记和注销时维护：只有一个线程时为 0，表命中照旧写单元格（单线程解释器里目标时而切换的位点仍然受益）；多个线程时为 1，只在单元格没有块时才写，也就是从未设置、bank 重用时被清空、或者它指向的块已被遗忘（块头 key 为空）这几种情况。翻译代码用一次 rip 相对读取这个字，不碰线程状态。miss 移到最后，用 `jmp rel32` 跳过去，保证所有 `jrcxz` 都在射程内。

先试过一律只写空单元格：python 慢了 8%（`py-dicts` 的单元格命中从 600 万次降到 200 万次），所以改成按线程数切换。

| | 之前 | 之后 |
| --- | --- | --- |
| `jsc_mt.js` 稳态 (ms) | 118–124 | 83–87 |
| python3 pyloop（py-calls / py-dicts） | 10.2 / 67–75 | 10.4 / 72–74 |
| jsc 单线程稳态 | 8.4 | 8.4–8.8 |

`calls.c` 的微基准有涨有跌（静态 interp +8%，ret-poly +6%，ind-rotate −5%）。

### 第 2 项：2 GiB 以上的代码也能内联比较（`14e162b`）

比较有两种形式，按位点所在块的地址选：块在 2 GiB 以下（链接到固定低地址的程序，比如 Go 的默认构建，目标几乎都是自己的代码），沿用 `lea` 里的 32 位 D；其余的块，D 是块尾一个 8 字节对齐的字面量，引擎用一次 8 字节存储写入，比较时经 rax 读出（rax 先暂存到它的槽里）。发射器提供 `x86_64_inline_compare`，告诉引擎和跳过逻辑这个位点的比较从哪里开始、D 在哪里、是哪种形式，引擎不再硬编码布局。字面量现在可以被多处引用（命中桩也要读 D）。`test_staging` 的每个用例都分别用窄形式和宽形式各跑一遍。

计数（`jsc_mt.js` 30 轮）：`inline_links` 0 → 10012（共 10101 个位点），`ret` 内联命中 0 → 3341 万次，`jmp` 0 → 1799 万次。

| `calls.c` 构建为 PIE | 之前 | 之后 |
| --- | --- | --- |
| fib | 35.5 | 24.3 |
| ret-mono | 61–67 | 52.5 |
| ind-fixed | 105–170 | 79–84 |
| unwind | 101 | 91.5 |
| dispatch | 238–246 | 226 |
| interp | 179–191 | 197–199 |

静态构建、python、jsc 都持平。jsc 的时间不在这些位点上，所以没有变快；但这是第 9 步本来就该有的效果。只用宽形式时，静态构建的 ret-mono、ind-fixed 慢了约 22%（多了两次栈访问），所以保留了窄形式。

### 第 3 项：只含可变代码的内存变化按页作废（`5add90b`）

只有"可执行、不可写、非共享"的代码才产生不可变块，而直接链接只会指向不可变块。所以 `holds_code` 在同一次区域扫描里还会报告区间是否含这种固定代码。不含时，区间里只能有可变块，而可变块本来就按页登记了，于是走按页丢弃（`drop_code_locked`，写监视已经在用这条路径）。按页丢弃的大区间路径（页数超过桶数时）也改成遍历各页的记录，不再遍历全部块。

`jsc_mt.js`：`invalidate_range` 约 2.9% 的样本降到 `drop_page_locked` 的 0.23%，作废的块数不变。

### 第 4 项：校验每次比较 8 字节，溢出区移到红区之下（`b0f405a`）

校验页的块每次进入都要比较源字节。之前 4 字节一次，每次 3 条指令、18 字节代码。现在 8 字节一次：一次读进 RCX，从校验段后面的表里把取负的期望值读进 RDX，再一条 `lea`。每 8 字节执行的指令从 6 条降到 4 条，代码从 36 字节降到 22 字节。不足 8 字节的部分仍然 4 字节或 1 字节一次。

顺带修了一个既有缺陷。之前校验把 guest 的 RCX、RAX 暂存在 RSP−136 和 RSP−128，后者落在红区最低的 8 字节里，每次进块都会覆盖它。现在 `X86_CHECK_SPILL` 是 152，三个寄存器都放在红区之下；校验中途故障时，RDX 也一并恢复。

新测试 `tests/arch/x86_64/test_check.c` 覆盖校验读取的每种方式（1、4、8 字节步长，尾部重叠，超出 disp8 范围）：字节没变时块照常执行，红区不变；改动首、中、尾任何一个字节时，块以过期陷出离开，寄存器和红区都完好。

`jsc_mt.js`：校验从 15.6% 的样本降到 9.1%，稳态 73–77 → 68–69 ms。

### 第 5 项：重放先丢代码再写；被遗忘的块保留自己的字节（`d70b7ff`）

不是性能项，是在验证第 1 项时发现的既有正确性缺陷：`Mt.java` 约 2–5% 的运行里 worker 以 SIGSEGV 结束（基线 1/30，另一组 4/57）。

诊断经过：故障 PC 落在一个已被遗忘的块里（HotSpot 的隐式空指针检查）。`find_instruction` 按 guest 当前的字节重译这个块，找指令边界，可是重译出的块只有 37 个 guest 字节、496 字节代码，原来的块是 182 字节、1968 字节代码。再比较翻译时和遗忘时的字节：偏移 32–36 从 `89 84 24 00 c0`（入口的栈探测）变成了 `e9 ...`，这是 HotSpot 把方法改成 not entrant 时写在入口的 `jmp`。原因是 watch.c 的重放先写后丢，所以遗忘时块的字节已经是新的了。

- watch.c（两个引擎共用）：重放先丢掉被写字节的代码，再写；与释放路径"先丢代码，再让页可写"一致。`ShadowWatchOps.drop_code` 的约定写明：丢代码时，guest 的字节仍是翻译所依据的那些。写失败时转释放路径，整页的代码照样会被丢掉。
- x86：`forget_block` 把块的字节留在记录里（`X86Block.source`）；校验页的块保留它翻译时用的那份副本。`find_instruction` 和暂停线程的 divert 都从这份字节重译；即使 guest 之后取消映射了这段代码，也照样能找到被遗忘块里的指令。

`Mt.java`：只保留字节、仍然先写后丢时 3/60 失败；两项都改之后 0/60。

### 第 6 项：引擎锁先短暂自旋再睡（`d338be6`）

两个引擎拿锁都直接用宿主的互斥锁（x86 是 pthread 互斥锁，aarch64 是宿主钩子），别人持有时立刻睡眠。锁只在查找、翻译开始和结束时持有几微秒，睡下去的线程要由持有者唤醒，每个方向都是两次系统调用加一次上下文切换。公共层 `translation.h` 新增 `shadow_lock_briefly`：先 trylock 最多 `SHADOW_LOCK_TRIES`（12）次，每次之后 `shadow_cpu_relax` 的次数翻倍（最多 64），之后才阻塞。x86 引擎只经由它拿锁，aarch64 的 `lock_engine` 也一样。宿主的锁实现没有改。

| | 之前 | 之后 |
| --- | --- | --- |
| `jsc_mt.js` 预热 (ms) | 211–223 | 125–129 |
| `jsc_mt.js` 上下文切换 / CPU 时间 | 5.0 万 / 1.72–1.75 s | 1.6–2.0 万 / 1.57 s |
| `Mt.java` 预热 / 稳态 (ms) | 647–735 / 65–80 | 587–629 / 50–65 |
| `node_mt.js` 预热 / 稳态 (ms) | 281–314 / 161–170 | 223–251 / 141–159 |
| `mt.cold` / `mt.cold-first` (ns) | 7835 / 12962 | 4732 / 9137 |
| `mt.poly-warmup` (ns) | 4340 | 2860 |

python3 和 jsc 单线程持平，`mt.recycle` 持平。

### 附带的修复：tracefs 可以存进快照（`b55e6fb`）

guest perf 的工作把 `/sys/kernel/tracing` 做成了内建挂载，但没有给它 snapshot 操作，于是 Linux worker 上所有快照都失败："the file system mounted at /sys/kernel/tracing cannot be saved"，check L 里约 15 个用例因此失败。tracefs 和 sysfs 一样没有自己的状态（每个文件打开时由系统调用表生成），现在它记下自己的 kind，恢复时核对同一位置挂的是同一种。

### 附带的修复：arch 测试的 include 路径（`67d2b1d`）

另一项工作让 `core/fd/fd_table.h` 包含了 `core/host_sync.h`，而 arch 测试目标没有宿主的 include 路径，结果 main 上的检查 X 全部编译失败。现在 `[test-support]` 像 `[engine-test-support]` 一样声明 `include host/posix`，`tests/arch/run.sh` 加上目标的 include 路径（`runtime_target_cflags`），与其他构建一致。

## 结果

起点 `11e54d3` 的 worker 与最终（`d338be6`）的 worker 交替各跑 2 次，ms：

| 负载 | 原生 | 起点 | 最终 | 对原生（起点 → 最终） |
| --- | --- | --- | --- | --- |
| `jsc_mt.js` 稳态 | 20.4–21.2 | 115–130 | 65–74 | 5.4–6.4× → 3.1–3.6× |
| `jsc_mt.js` 预热 | 26–31 | 227–269 | 149–151 | 8.7–8.9× → 4.9–5.7× |
| jsc 单线程稳态 | 5.3–5.5 | 14.7–17.0 | 14.0–19.4 | 持平（不固定 CPU 时噪声大） |
| `Mt.java` 稳态 | 20–38 | 63–68 | 72–79 | 噪声大（原生自己就差一倍） |
| `Mt.java` 预热 | 139–212 | 753–846 | 601–618 | |
| `node_mt.js` 稳态 | 40–43 | 172–191 | 134–138 | 4.3–4.4× → 3.2–3.3× |
| `node_mt.js` 预热 | 39–42 | 284–308 | 215–235 | |

前五项完成时（`d70b7ff`），`jsc_mt.js` 30 轮的剖析（CPU 秒）：

| 块 | 起点 | `d70b7ff` |
| --- | --- | --- |
| 查找 | 4.46 | 1.50 |
| guest 代码本身 | 3.42 | 3.06 |
| 内核 | 1.70 | 1.48 |
| 源字节校验 | 1.30 | 0.69 |
| worker 的 C 代码 | 1.40 | 0.91 |
| 合计 | 12.4 | 7.7 |

第 6 项又去掉了内核那一行里的大部分锁睡眠（CPU 时间再降约 9%）。

## 测试

- 构建：Linux worker、计数构建；Windows x64、Windows ARM64 worker 都能编译（`build_windows.sh`，`--arch aarch64`）。macOS 在本容器里本来就编不过，没有试。
- `tests/arch/run.sh x86_64`：10 项通过（新增 test_check）；`test_staging` 的单步用例覆盖窄、宽两种比较。aarch64 的 guest 测试因为没有 qemu-aarch64 被跳过，翻译器测试 2 项通过。
- Go：app.go-preempt 3 次，app.go-stress 在 GOMAXPROCS 2 和 4 下各 1 次，每项改动后都跑，全部通过。
- `Mt.java`：每项改动后 8 次，最终 60 次，0 失败。`node_mt.js`、`jit.c` 的四个用例、`jsc_mt.js`：每项改动后冒烟，结果检查值都正确。
- check L 和 `tests/linux/run.sh`（最终 worker 又跑了 3 轮）：失败的只有基线就失败的 shadow-proc-fdinfo、shadow-escape，快照用例（tracefs 修好之前），以及下面所说的 smoke 偶发挂起。shadow-spawn 在负载下失败过两次，单独跑 20 次、在负载下跑 10 次，起点和最终 worker 都全部通过，原因未明。

## 没做的，和建议

- **多线程下的表查找。** 第 1 项让多态位点在多线程时走表：`jsc_mt.js` 的 `ret` 表命中约 5400 万次，单元格命中约 4000 万次。表是 512 KiB，不在 L1 里。可以考虑每线程的小型"上次目标"缓存（放在线程状态里），或者在位点上做两路比较。
- **预热（7–8×）主要是翻译。** libJavaScriptCore 约 9 万块，其中一部分是引擎锁的串行化（`translation_waits` 约 5000–10000 次）。持久化翻译或更大粒度的翻译单元才是根本办法。
- **校验页还可以更便宜。** 校验段入口内联而不是跳到块尾，可以省两次跳转；按读取过的字节而不是按块长度校验，也能少读一些。
- **aarch64（已核对代码，没有真机计时）。** 第 5、6 项在公共层，对它同样有效。第 1 项的单元格争用在它那里不存在：它的查找只写线程自己的暂存区（x28），返回用每线程的返回栈，没有共享的位点单元格。第 2 项的问题也不存在：它的内联比较本来就是 8 字节字面量。
- **发现但不属于本项、没有改的问题：**
  - `smoke` / `smoke_pie` 在 worker 下偶发挂起，约 15–20%：起点 worker 2/15，最终 worker 3/15，频率相同，是既有问题。用伪终端（`script -qec`）让 guest 的 stdout 行缓冲之后，定位到 `check_concurrent_vfork_exec`（多个线程同时 vfork 加 execve）。挂起时 guest 已经没有任何子进程：两个"卡在 recv 和 poll 上"的宿主进程其实是 worker 的 zygote 和 keeper，都在正常空闲。父进程的一个线程却还在 `wait4` 里（`kernel_ptable_wait` → `wait_children`，睡在进程表事件字的 futex 上），主线程在 `pthread_join` 的 futex 上。也就是说，某个子进程的退出没有记进进程表，或者没有唤醒等待者。这在 core 的进程表和 SIGCHLD 交付里，另一项工作正在改那里，所以这次没有动。复现：`SMOKE_ENV=yes ELFRUN_TEST_HOOKS=1 timeout 40 script -qec "elfrun-linux smoke" /dev/null`，循环 20 次左右。
  - smoke 在宿主内核上原生运行（`smoke_pie-host`）也失败过一次，是测试自己的偶发问题。
