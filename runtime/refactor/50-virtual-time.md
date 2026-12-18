# 虚拟时间：每实例一条自然、连贯、可伪装的时间线

状态：设计，代码未改。行号对应 `claude/virtual-tsc` 从 `40579aa4` 分出时的树。

本文给 vmia 建一个**每实例共享的虚拟时钟**：guest 看到的所有时间源（RDTSC/RDTSCP、vdso 的
`clock_gettime`/`gettimeofday`、`CLOCK_MONOTONIC`/`REALTIME` 系统调用、以及将来 Windows
personality 下的 `KUSER_SHARED_DATA`）都从同一个基准推导，彼此自洽、单调、跨线程/进程一致、
快照后连续。

## 0. 为什么要做

两个独立但同源的理由。

1. **保真 / 反检测。** 反篡改壳（VMProtect 3.6+、Enigma、Themida）广泛用 **RDTSC 夹时**判断自己是否
   被调试或模拟：两次 `rdtsc` 夹住一段已知操作（常是一次故意异常的派发、一次 `cpuid`、一次轻量
   syscall），delta 超阈值就判为虚拟环境并静默退出。al-khaser 的实测阈值：`cpuid` 强制 VM-exit 夹时
   平均 ≥ ~1000 周期判 VM；`GetProcessHeap`/`CloseHandle` 夹时比值 ≥ 10 判 VM。

   vmia 现在的 RDTSC 远超这些阈值。本机实测（Alpine+Wine 9.17 下一段 Windows 探针，宿主是云上
   KVM）：

   | 指标 | 裸机宿主 | native Wine | **vmia** |
   | --- | --- | --- | --- |
   | `rdtsc` 背靠背 | 38 | 32 | **4962** |
   | 异常派发往返（RDTSC 夹 `RaiseException`） | — | 640 | **9362** |
   | 1000 次加法循环 | — | 4176 | 38524 |

   背靠背 4962 周期的根因不是"值"算错，而是**含 `rdtsc` 的页被踢出原生 hybrid 执行、整页走慢速
   翻译**：`engine/shadow/x86_64.c:1256-1262` 的 hybrid 扫描对 `policed == X86_INSN_RDTSC ||
   X86_INSN_RDTSCP` 直接 `return 0`（记 `hybrid_sys_rejects`），于是这些页每条指令都走解释/翻译慢
   路径；RDTSC 本身又经 helper（`arch/x86_64/lift.c:767 rdtsc_fn` → `env->tsc`），`host_tsc()`
   里还有一条 `lfence`（`engine/shadow/x86_64.c:515`）序列化。任何时序敏感、反篡改、benchmark 类
   Windows 或 Linux 程序在 vmia 下都会因此露馅或行为失真——这是一个独立于本次 Bambu 任务的真实
   保真缺陷。

2. **自然、连贯的时间线。** 目标程序是多线程/多进程的。时间必须是**一条**所有线程和进程共享的、
   自然推进的时间线，而不是每线程各算各的。现在 guest 的各时间源分别落到宿主时钟
   （`guest_clock_counter` = `kernel_clock_monotonic_ns()`，`engine/shadow/x86_64.c:513`；vdso
   计数器 `x86_shadow_vdso_counter`，`:521`；`core/task/clock.c` 的 `clock_gettime` 等），彼此
   没有一个统一的、可被一致伪装的基准。壳还会**交叉校验** RDTSC 速率与 QPC、wall-clock 是否自洽，
   任何不一致同样露馅。

## 1. 现状：guest 可见的时间源

| 来源 | 入口 | 现在落到哪 |
| --- | --- | --- |
| `RDTSC`/`RDTSCP` 指令 | `arch/x86_64/lift.c:1289/1464`、`arch/x86_64/insn_policy.c:307`、shadow 翻译 | `env->tsc` → 默认 `guest_clock_counter`（`x86_64.c:615`）；RUN+invariant+trusted 时 vdso 用原生 `host_tsc` |
| vdso `clock_gettime`/`gettimeofday` | `x86_shadow_vdso_counter`（`x86_64.c:521`），worker 在 `linux_x86_64.c:3013` 用 `host_keeps_time_on_tsc()` 传 trusted | RUN→`host_tsc`；EMULATE→`read_tsc` 或 `guest_clock_counter`@1 GHz |
| `clock_gettime`/`gettimeofday` 系统调用 | `core/task/clock.c:407`（syscall 228/96/169/113） | 宿主 `kernel_clock_monotonic_ns`/`kernel_clock_realtime_ns` |
| `nanosleep`/`clock_nanosleep`、`timer_*`、epoll/futex 超时 | `core/task/clock.c:165/169`、`core/task/timer.c`、`core/event/*` | 同上宿主时钟 |
| `KUSER_SHARED_DATA`（0x7FFE0000 的 InterruptTime/SystemTime/TickCount） | Windows personality（尚无） | 将来：须挂同一基准 |

要点：这些**今天不共享一个基准**。虚拟时钟就是把它们全部挂到一个对象上。

## 2. 设计

### 2.1 VirtualClock 对象

每实例一个 `VirtualClock`（放在实例共享区，所有线程/进程只读推导，不是全局变量；若需进程级锚点，
在 `runtime/tools/globals.txt` 给它 instance 作用域）。字段：

```
model        // VT_MODEL_WALL（A）| VT_MODEL_PROGRESS（B，预留）
nominal_hz   // 标称不变 TSC 频率，例如 3.0e9；对 guest 恒定
tsc_base     // 实例起点的虚拟 TSC 值（起步给一个真实感的非零值）
ns_base      // 建基准时的宿主单调纳秒（VT_MODEL_WALL 用）
// B 预留：per-thread 退役周期预算的累加源（本版不填）
```

读函数（唯一出口，策略在对象里，B 日后替换而不动调用方）：

```
uint64_t virtual_tsc(const VirtualClock *c);
// A: return c->tsc_base + muldiv(host_mono_ns_now - c->ns_base, c->nominal_hz, 1e9);
```

- **A（本版）真实速率重基**：按宿主单调时间走，只是起点归零到一个真实值，并以 `nominal_hz` 报成
  不变 TSC。sleep/IO/超时/定时器全部自然正确（它们本就按真实时间）；跨线程/进程天然一致（同一
  `ns_base`、同一宿主单调时钟）；单调（宿主单调时钟单调，`muldiv` 保序）。**遮不住纯 CPU 工作
  被放慢**——这一类检测（RDTSC 夹一段纯计算循环）留给 B。
- **B（预留）执行进度驱动**：按退役指令数×标称 CPI 推进，能遮住变慢。代价：多线程一致性难、阻塞期
  间时间不走（sleep/网络不自然）。本版只把接口留成策略，不实现；见第 5 节。

### 2.2 廉价读取（关键性能点）

把 back-to-back 从 ~4962 降到 ~裸机，必须让 `rdtsc` 不再整页踢出 hybrid。目标实现：在
`engine/shadow/x86_64.c` 的 hybrid 扫描里**不再无条件拒绝** `RDTSC`/`RDTSCP`，而是允许其所在页原生
执行，并把该指令**内联改写**为"读实例基准 + 一次原生 `rdtsc` + 一个 `muldiv`（编译期定下的
mul/shift）"的短序列（基准指针放在引擎可达、对 guest 只读的页）。过渡期 v1 可先保留 helper 路径，
但去掉 `lfence`、让 helper 只做一次加减乘移位（不再调宿主时钟 syscall），先把值做对、把 helper 开销
压到几百周期，再做内联。vdso 与 `env->tsc` 都改指向 `virtual_tsc`，RUN 分支不再直接用 `host_tsc`。

### 2.3 所有来源统一

- `env->tsc`（RDTSC/RDTSCP、vdso）→ `virtual_tsc`。
- `x86_shadow_vdso_counter`：不论 RUN/EMULATE 都用虚拟时钟的 `read` 和 `nominal_hz`，保证 vdso 与
  指令 RDTSC 一致。
- `core/task/clock.c` 的 `CLOCK_MONOTONIC` 从虚拟时钟推导（`REALTIME` = 虚拟单调 + 一个实例固定的
  realtime 偏移，保持与 wall-clock 的关系）。`nanosleep`/`timer`/epoll/futex 的超时换算走同一频率，
  这样"睡 10ms"在 guest 的 RDTSC 上也正好是 10ms×nominal_hz，交叉校验自洽。
- CPUID 0x15/0x16（TSC/总线频率、标称频率）与 QPC 频率都报 `nominal_hz` 一致的值。
- Windows personality 的 `KUSER_SHARED_DATA` 时间字段将来挂同一基准（本版不做，留注记）。

### 2.4 快照连续

契合 vmia 迁移哲学：虚拟时间**跨快照连续**，不跳变。冻结时记录 `virt_freeze = virtual_tsc()`；
恢复时 `ns_base = 宿主单调now`、`tsc_base = virt_freeze`，于是 guest 的时间从停下处接着走。快照按节
存 `{model, nominal_hz, virt_freeze}`，加一个版本位；旧快照无此节时按"恢复宿主当下、nominal_hz 取
恢复方默认"处理并在 HEADER 记下。`REALTIME` 偏移同样入快照。

### 2.5 开关与归属

- 本版用 `--debug virtual-tsc`（在读取它的层——`arch/x86_64` 的 insn policy / engine——用
  `debug_options.h` 的表声明，由带引擎的 worker 列入 `instance_debug_options`）。缺省先**关**，确认
  不回归后再议默认开。日后并入正式的 `--cpu` / personality 呈现，不长期停留在 `--debug`。
- `nominal_hz` 的来源：优先取 `--cpu` 基线模型的标称频率；没有就定一个可信值（3.0 GHz）。
- 状态归属：`VirtualClock` 是实例对象的字段，不是全局；`globals.txt` 只在确需进程级锚点时登记。

## 3. 检查（新字母）

guest 测试（原生 Linux 为 oracle）：
1. `rdtsc` 背靠背 delta 小（与原生同量级），不再是数千周期；
2. 连续 `rdtsc` 单调不回退（多线程并发读也单调、且跨线程读数可比）；
3. 真实睡 N 毫秒后，RDTSC 增量 ≈ `nominal_hz × N/1000`（±容差），即速率可信；
4. `rdtsc` 与 `clock_gettime(CLOCK_MONOTONIC)` 与（有的话）QPC 三者自洽；
5. fork 出的子进程、新线程读到的时钟与父一致（同一条线）。
另配 Wine 下的时序探针（本仓 `tests/` 外的手动脚本）复测 back-to-back 与异常往返落到阈值下。
快照：冻结→恢复后时钟不跳、仍单调（并入迁移矩阵的 CPU 报告旁，见 `11-snapshot.md`）。

## 4. 风险

- 假设宿主 TSC 不变（invariant）。`host_keeps_time_on_tsc()` 为假的宿主上，A 仍可用宿主单调时钟
  （只是读取略贵），但不能内联原生 `rdtsc`，需回退 helper。
- `--cpu host` 的语义：host 模式本就"照搬宿主"，虚拟时钟与之冲突时以 `--cpu host` 优先（不虚拟）。
- 快照格式 +1 版；跨版本恢复按第 2.4 节降级。
- 内联改写 RDTSC 触及 hybrid 原生执行与自改代码监视（`engine/shadow/watch.h`），需确保改写的是
  只读代码页的翻译产物、基准页不被 guest 写。

## 5. 没有做 / 留给 B

- **VT_MODEL_PROGRESS（B）**：按退役指令推进以遮住 CPU 变慢。需：每线程周期预算、阻塞/syscall 期间
  的推进策略、多线程对同一条时间线的合并策略。本版只留 `model` 字段和单一 `read` 出口，不实现。
- Windows personality 的 `KUSER_SHARED_DATA`、CPUID 0x15/0x16 的完整填充：随 Windows 呈现工作一起做。
- 没有在 macOS / Windows / WASM worker 上验证（本版先 Linux 原生 worker）。

## 6. 实验与修正（2026-12-18，推翻了"模型 A 能防时序检测"的假设）

做了一个度量实验：加 `--debug virtual-tsc`，仅放行 `RUN` 策略的 RDTSC/RDTSCP 页进入原生 hybrid
执行（第 2.2 节设想的"根因是含 RDTSC 的页被踢出 hybrid"）。结果 **back-to-back 没有下降**
（~4892 vs 基线 ~3976，同量级噪声内）。

修正后的认知：

1. **慢的根因不是 RDTSC 页被踢出 hybrid，而是整个翻译执行本身慢。** 同一次测量里 1000 次加法循环
   = 44108 周期（≈ 44×原生）。短命进程来不及 hybrid 热 promotion，一切走翻译路径；RDTSC 并不特殊。
2. **模型 A（真实速率）防不住 RDTSC 夹时检测。** 它如实报告真实流逝时间，而翻译执行真实就比原生慢
   ~100×，所以 guest 测任何区间都偏大。A 只能给"连贯、自洽、跨进程一致的自然时间线"（保真价值），
   **不能遮住变慢**。
3. **能骗过夹时的只有模型 B（按退役指令进度推进、计数廉价读取）**：两次读之间只退役了几条指令 →
   delta 几十 → 过 al-khaser 的 cpuid/back-to-back 阈值（~1000 周期）。但遮不住"指令数真的多"的区间
   （如 Wine 的 SEH 派发指令数远多于真 Windows，异常夹时仍可能超阈值——那要么靠让异常路径变快，要么
   靠对被夹区间定向伪造，均属更难的后续）。
4. **B 与"多线程一条同步时间线"有本质冲突。** 真硬件不变 TSC 跨核同步；按每线程指令数推进会让各线程
   TSC 不同步，多线程跨线程比对 TSC 会乱/可被识别。要同时"遮变慢"+"跨线程同步"，需一个按**总**指令
   进度推进的全局原子计数（每基本块原子更新，有代价），且阻塞/sleep 期间不推进（不自然）。这是模拟器
   界公认难题，QEMU 的 `icount` 走的就是这条（靠串行化换确定性）。

**结论与待决**：本设计拆成两件事。(甲) 一个每实例共享、连贯、快照连续的虚拟时钟（模型 A 的值语义），
解决"自然时间线/跨源自洽/迁移连续"的保真问题——值得独立做。(乙) 反时序检测需要模型 B 的
指令进度驱动，且要正面处理多线程同步与阻塞期推进的取舍——是独立、更重的一块，且仍不足以单独让
Bambu 这类 Enigma 壳过关（还有异常 CONTEXT 指纹、KUSER build 号等并列特征，见
本次调研）。方向待仓库所有者定夺：先做 (甲) 的保真价值，还是直接啃 (乙)。

## 7. 修正与定稿（2026-12-18）：模型 A + 可调恒定标称频率

第 6 节"只有模型 B 能防时序检测"的结论**有一个隐含错误**：它把标称 TSC 频率钉死在 ~1 GHz
（rdtsc 当 ns 读）。放开这个假设，结论反转——模型 A 配一个**可调的恒定低标称频率**就够，且不牺牲
性能。本节为准。

### 7.1 频率是我们的自由度

guest 的时序检测分两类，都不需要模型 B：

- **周期阈值**（al-khaser 的 `cpuid` 夹时 < ~1000 周期之类）：检测的是**周期数**
  `delta = 真实ns × F / 1e9`。F 由我们呈现（CPUID 0x15/0x16、QPC 频率）。**把 F 调低**就把同一段
  真实时间压成更少的周期。
- **交叉校验 / 比值**（rdtsc 速率 vs QPC vs `clock_gettime`）：只要所有时钟都从**同一个真实单调
  基准**按各自声明的频率线性推导，比值永远自洽——与 F 大小无关，靠的是一致性。

本机实测代入（F = 0.1 GHz = 100 MHz）：

| 区间 | vmia 真实(ns) | 原生周期 | vmia@100MHz 报出 | 评 |
| --- | --- | --- | --- | --- |
| 1000 次加法 | 44108 | 4176 | 4410 | 与原生几乎重合（4.4 vs 4.2 周期/加法） |
| 异常派发往返 | 9362 | 640(Wine) | 936 | 落在真实 Windows 可信区间 |
| rdtsc 背靠背 | 4962 | 32 | 496 | 偏高但在常见阈值(~750-1000)之下 |

F≈100 MHz 这点上，**计算密集区间的"每指令周期数"几乎与原生重合**（vmia 对计算的相对开销才约
10×，100MHz 正好吸收），而廉价单指令的相对开销（约 155×）被压到阈值线下。

### 7.2 为什么比模型 B 好——且满足"保证性能"

- **零热路径成本**：就是模型 A——读真实单调时钟 × 一个编译期定好的 mul/shift。**不插桩、不数指令、
  不做 idle-warp、不改热路径。** 性能不掉。模型 B 的 icount 要每基本块原子计数，正好违背
  "保证性能"，属过度设计，本任务不需要。
- **中立、不作弊**：恒定频率，速率不变——不是"先慢后猛跳"（那才显得专为过壳）。老实地以一个固定的
  "等效低主频"匀速运行，对所有程序一视同仁。
- **线性一致**：rdtsc 报周期（真实ns×F），`clock_gettime`/QPC 报真实 ns（不缩放），两者用 F 换算
  永远相等；sleep/超时天然正确（走真实时钟）；跨线程/进程同一基准；快照 rebase 后连续。

### 7.3 接受的唯一牺牲（仓库所有者已确认）

呈现成一台**不寻常（偏低）主频**的机器。代价：

- 单个恒定 F **无法**让所有操作类型的周期数同时与原生吻合（vmia 开销不是恒定倍数：计算约 10×、
  廉价单指令约 155×）。这是**近似**，不追求精确——按 al-khaser 类阈值"尽量落在带内"即可。
- 若存在**带外真实参考时钟**（网络 NTP / HTTPS `Date:` / 许可证服务器时间戳），把 rdtsc 除以我们
  声明的 F 能反推出"这机器才 ~100MHz"——但这需要一个我们不中介的外部时钟，离线启动自检路径里
  没有；且网络本身也经 vmia，必要时可再治理（更大工程，通常不需要）。

方向更正：有用的是**调低** F（吸收变慢）；调高会让周期阈值更难过。选低。

### 7.4 定稿设计

- `virtual_tsc(c) = c->tsc_base + muldiv(host_mono_ns - c->ns_base, F, 1e9)`，F = 可配置的恒定
  标称频率（默认选一个吸收本机 slowdown 的值，如 100–300 MHz；可被 `--cpu` / `--debug` 覆盖）。
- rdtsc/rdtscp、vdso 的计数器都指向它；CPUID 0x15/0x16、QPC 频率都报 F。
- `clock_gettime`/`gettimeofday`/KUSER 的**时间**字段保持真实 ns（不缩放）——它们是"时间"不是
  "周期"，与 rdtsc 用 F 换算自洽。
- 快照存 `{F, tsc_base@freeze}`，恢复时 rebase `ns_base`，时钟不跳。
- 第 6 节"只有 B 能防时序"的结论**以本节为准**：模型 A + 低恒定频率已足够防周期阈值与交叉校验，
  且不牺牲性能；模型 B（icount）仅在需要逐操作精确周期保真时才需要，本任务不需要。

（仍需注意：时序闸门关掉后，Bambu 的 Enigma 壳还有异常 CONTEXT 指纹、KUSER build 号等**并列**特征
要分别处理；那些不属时间子系统，是另外的工作项。）
