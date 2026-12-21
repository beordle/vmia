# 虚拟时间：按选定速率报告 guest 的 TSC

翻译执行比原生慢若干倍。大多数程序不在意，但一类程序会：它们在两次 `RDTSC` 之间测自己某段代码的
周期数，用来判断"是不是被调试器单步/被虚拟机拖慢了"（反篡改壳、反调试、某些 DRM）。在翻译引擎下，
这两次 `RDTSC` 之间真实流逝的纳秒数被放大，换算出的周期数远超它们预期的阈值，于是它们认定环境异常。

`--debug tsc-hz=HZ` 让 guest 看到的 TSC 以 `HZ` 次/秒的恒定速率走。把 `HZ` 设得足够低，两次 `RDTSC`
之间的周期差就落回可信区间，而**不需要**在热路径上插桩去数真实周期。这是所有者的决定：时间是 guest
可观测状态的一部分，应当作为引擎配置的一等公民来建模，而不是为某个程序打补丁。

## 0. 结论

- **一个速率，贯穿所有时钟。** `RDTSC`/`RDTSCP` 和 vDSO 的快速时钟（`clock_gettime` 等）读的是同一个
  计数器 `guest_clock_counter`，该计数器把 guest 单调纳秒乘以 `HZ/1e9`；vDSO 的 `.hz` 也设成同一个
  `HZ`。因此裸 `RDTSC` 的计数值被缩放（反篡改读的正是它），而 `clock_gettime` 把同一计数器按同一
  `HZ` 换回去，**仍返回正确的真实纳秒**——墙上时间不被扭曲，各时钟互相一致。
- **默认 1 GHz，完全透明。** 不给 `--debug tsc-hz` 时速率是 10⁹，即 guest 单调纳秒本身，普通运行与其
  快照与改动前逐位相同。只有显式设了 `tsc-hz` 才进入缩放路径。
- **只对模拟的 `RDTSC` 生效。** 原生 `RDTSC` 无法重定速率（它直接读主机 TSC）。设了 `tsc-hz` 时
  `x86_shadow_configure` 把 `RDTSC`/`RDTSCP` 的策略强制成 `X86_INSN_EMULATE`，模拟路径才应用速率。

## 1. 机理

```
真实流逝 Δns ──┐
               ├─ guest_clock_counter() = Δns · HZ/1e9   ← RDTSC/RDTSCP 读这个（裸计数，被缩放）
HZ ────────────┘                                          ← vDSO 的 .read 也读这个
                 vDSO 时间 = counter / HZ = Δns/1e9 秒     ← clock_gettime 读这个（HZ 抵消，真实纳秒）
```

反篡改在 `t0=RDTSC(); work(); t1=RDTSC()` 里拿到的 `t1-t0 = work 的真实纳秒 · HZ/1e9`。令 `HZ` 低到
例如 1e8（100 MHz），翻译带来的几倍放大被这个低频吸收，周期数回到可信阈值内；与此同时 `work()` 里任何
`clock_gettime` 仍读到真实纳秒，程序的超时、动画、调度都不受影响。

`guest_clock_counter` 在默认 `HZ=1e9` 时直接返回纳秒（无乘除，零成本）；非默认时用 128 位中间量做
`ns · HZ / 1e9`，避免溢出。速率由 `shadow_tsc_hz()` 从 `--debug tsc-hz` 解析一次并缓存
（`tsc_hz_cached`，host 作用域，见 `tools/globals.txt`）；整个进程一个不可变的值，每条线程解析到同一结果。

## 2. 忠实性与快照

- **快照跨速率无损。** 计数器仍是"guest 单调纳秒经 `HZ` 缩放"的纯函数，不引入新的可写进程状态（除了那个
  只读缓存），所以快照/恢复不受影响：恢复后 guest 的单调时钟接着走，`RDTSC` 继续按 `HZ` 报告。恢复时
  若换了 `tsc-hz`，新速率即时生效（计数器是无状态换算，不保存旧速率）。
- **native Linux 是 oracle。** 默认路径与改动前逐位一致，由下述 check 的 `tsc-hz-default` 守护；缩放路径
  的正确性由 `tsc-hz-100M` 对照真实流逝纳秒守护。

## 3. check

`tests/linux/tsc_hz.c`（L）：guest 在一段 `clock_nanosleep` 两侧读 `RDTSC`，并用**系统调用**
`clock_gettime(CLOCK_MONOTONIC)`（绕过 vDSO）量真实流逝纳秒，算出 `RDTSC` 的实测频率，与期望 `HZ`
比。`run.sh` 跑两种：

- `tsc-hz-100M`：`--debug tsc-hz=100000000`，实测频率应≈100 MHz。
- `tsc-hz-default-emulate`：`--insn-policy rdtsc=emulate,rdtscp=emulate`（不设 tsc-hz），实测频率应≈1 GHz。

程序同时断言 vDSO 的 `clock_gettime(MONOTONIC)` 与系统调用读数一致（缩放不得扭曲墙上时间）。

## 4. 未做 / 待看

- **只覆盖 x86-64 shadow 引擎。** AArch64 的 `CNTVCT` 虚拟计数器尚未提供同类开关；需要时在
  `engine/shadow/aarch64.c` 的虚拟计数器路径上照此补 `shadow_tsc_hz` 的对应物。
- **恒定速率，非"冻结/步进"。** 本开关只改速率，不实现"调试器单步时暂停 guest 时钟"之类更强的虚拟时间
  语义；那是更大的题目，留待有真实需求时再设计。
- **WebAssembly / 其它引擎**：IR 解释器走的是同一 `x86_shadow_vdso_counter` 配置路径，默认透明；非默认
  速率下的表现尚未在 Node（V）里专门验证。
