# VMIA 性能排查与并行工作

基线为 `78f8ad1` 的 macOS ARM64 固定地址 worker，包含 64 位整数 `LDP/STP` 同页快路径。以下记录区分已测结果、采样线索和待验证的因果关系。前三节记录的是已归档的 Unicorn worker（见 [archive/exec-legacy](../archive/exec-legacy/README.md)，热区设计也在那里），留作路线 B 的对照基线；仍在维护的是"路线 B"一节。

## 已测结果

| 指标 | 同页配对前 | 同页配对后 | 原生参考 |
| --- | ---: | ---: | ---: |
| Bun 首条 JS 输出 | 523.4 ms | 549.0 ms | 10.8 ms |
| Bun DFG 预热阶段 | 434.2 ms | 419.2 ms | 4.35 ms |
| Bun 预热后热循环 | 99.9 ns/轮 | 91.2 ns/轮 | 11.83 ns/轮 |
| Claude Code 首个字节 | 3.86 s | 4.48 s | |
| Claude Code 首次输入回显 | 11.33 s | 10.65 s | |
| Claude Code 到首次输入回显的 worker CPU 时间 | 10.43 s | 9.78 s | |

Bun 使用同一份官方 1.3.10 ARM64 musl ELF。在 macOS 上交错执行，每个 worker 18 次。ARM64 Linux 参考来自另一次运行，用同一 ELF 和 musl 加载器执行 9 次。Bun 阶段和热循环用单调墙钟计时，热循环开始前验证 DFG 已编译，计时区间内编译次数保持不变。两端首条输出的启动链路有差异。

Claude Code 每个 worker 3 次，使用同一份 Linux ELF。PTY 的首个字节包含诊断输出，所以定时回归应关闭逐 syscall 跟踪。实例 supervisor 在计时前启动，计时区间仍包含 worker 启动、加载、翻译、客机执行和输出。当前数据没有控制宿主文件缓存状态，也没有将各阶段的耗时拆开。

## 配对后的热路径采样

在诊断构建中延长同一 Bun 负载，预热后跑 1,000 批，每批 262,144 轮。校验值、Wasm 结果和预热后的 DFG 编译次数均通过检查。一次 2 秒采样取得 1,680 个主线程样本，其中 1,171 个落在生成代码地址。将样本匹配到生成块机器码后得到以下分布。

| 生成代码中的位置 | 样本 |
| --- | ---: |
| 软件 TLB 探测 | 397（34%） |
| 块入口 | 196（17%） |
| 其他引擎状态访存 | 180（15%） |
| 未匹配到块的生成代码地址 | 242（21%） |
| 其他块内指令 | 156（13%） |

TLB 探测仍是这次采样中最大的已归类项。主线程还有 178 个样本落在 `helper_vfp_cmpd_a64`，整数转双精度及其舍入也出现在样本里。这里的占比分母仅为生成代码样本。诊断构建输出了块地址与机器码，适合归因。性能验收用常规构建和独立的交错计时。

重取采样时，在块发布后记录宿主代码范围和客机 PC，等 JS 输出热循环标记后再采样。计时夹具可延长循环批次，确保采样器有时间完成附加。将共享分发器和未知地址分别记账，空调用栈不纳入汇总。

## 待回答的问题

- **首条输出慢在哪里？** Bun 首次 JS 和 DFG 预热的差距都很大。现有数字无法区分 ELF 快照与装载、首次 TCG 翻译、JSC 自身编译和解释执行。Claude Code 的首字节与首次输入回显是不同的终点，应该分别观察。
- **热路径查了多少次软件 TLB？** 采样指出下一步值得追踪的指令，无法给出动态访问数。现有配对统计的分母分别是静态生成点数与动态慢路径次数。还需要区分可合并的栈访问、堆访问和必须回退的访问。
- **合并热块能省多少寄存器回写？** 分支命中、取消块入口和减少状态回写是三项不同收益。以实际跨边的寄存器活跃集合、状态访存数和侧退出次数来判断合并价值。
- **AOT 包能复用哪部分启动工作？** 当前包复用 VMIA 选中的静态区域。启用 AOT 的 worker 也改变了普通 DBT 的配置，现有 AOT 开关比较会同时改变前向区域合并、访存退出检查和整数配对。需要拆开控制变量才能归因。

## 并行验证

| 工作 | 最小实验 | 验收 |
| --- | --- | --- |
| 冷启动分段 | 在 `worker.c` 的 ELF 快照与准备、`fixed_elf_install`、首轮客机执行，以及 Unicorn 的 `tb_gen_code` / `tcg_gen_code` 加阶段时间与块计数。嵌套计时单列，测量记录在首条业务输出后汇总。 | 用同一 ELF 和 rootfs 重复交错测量，区分进程启动、首条 JS、DFG 和已预热热循环，找出首次输出前最大的阶段。 |
| 块入口 | 只把 `tcg_out_elfrun_exit_check` 的入口慢路径移到主代码区之外。用同一紧循环对照单线程和有休眠同伴的情形。 | 对照生成的热入口长度和 Bun 计时。保留块数预算、线程公平性和停止时的首条客机 PC。通过 `loader.fixed-arm64` 中的线程握手和精确故障用例。 |
| 普通数据访存 | 在单个块内选两条共享基址和常量偏移的普通读取，验证一次 TLB 查询能否覆盖完整地址范围。 | 统计实际探测次数和慢路径次数。覆盖内部页边界、地址环绕、权限变更和有钩子的访问。退回时按原始顺序并报告精确的故障地址及 PC。 |
| 热边寄存器保留 | 先在同一客机代码页的一条直接热边上定义目标块接受的寄存器布局。普通入口从引擎状态填充寄存器，热边按源端和目标端的活跃映射传递。 | 测动态状态访存和真实 Bun 吞吐量。在 syscall、故障、调度和冷边上验证完整状态。加入目标页改写、失效和另一线程 TLS 的回归。 |
| 标量浮点 | 先确认热块的具体客机指令与操作数分布，再试宿主原生执行的等价子集，例如 32 位整数精确转双精度。 | 对照 NZCV、FPSR 和结果位。覆盖符号零、NaN、次正规数和舍入配置，特殊输入保留现有辅助函数。分别测辅助函数样本数和 Bun 吞吐量。 |
| AOT 扫描与包 | 对同一 ELF 和解释器生成 AOT 包，交错跑 DBT、AOT 和包模式。将包命中、扫描计数和实际进入 AOT 区域的次数另行收集。 | 单独比较 AOT 与包以测量扫描收益。比较 DBT 与 AOT 前，先增加配置一致的对照，确保两边开启相同的 DBT 快路径。 |

## 路线 B：同架构 AArch64 原生影子翻译引擎（无 Unicorn）

在确认 Unicorn/TCG 路径受制于 1 KiB 软件 TLB、块边界寄存器回写与 `softfloat` helper 后，新增了不依赖 Unicorn 的同架构 AArch64→AArch64 变长影子页引擎，并已将 OS 无关的指令翻译与汇编分发层抽离到公共目录：

- `runtime/arch/aarch64/`：`shadow_abi.h`、`shadow_emit.h`、`shadow_emit.c`、`shadow_entry.S`（与宿主 OS 无关，支持 macOS 16 KiB 与 Windows/Linux 4 KiB 页粒度，支持可选低 4 GiB 访存重定向、虚拟化 `x18/x26/x27/x28`、1 指令 `TPIDR_EL0` TLS、直接函数调用 syscall 跳板、Bank 内联无锁间接分发、跨页直接分支就地回填与冷路径低地址访存桩）。
- `runtime/host/darwin/fixed_native.c`：Darwin 宿主适配（4 GiB+128 KiB `PROT_NONE` 保留窗、`MAP_JIT` 出版、RWX 写监控、真正并发的 `pthread` 线程与零拷贝 `mmap` ELF 装载）。固定地址 `ET_EXEC`、无 profile 的动态 PIE，以及从影子引擎里 `execve` 的程序都走它。
- `runtime/host/win32/shadow_aarch64.c` + `runtime/tools/build_windows.sh --arch aarch64`：复用同一套 `runtime/arch/aarch64/` 与 `runtime/core/` 的 Windows ARM64 worker（Zig 0.15.2 交叉编译生成 `PE32+ Aarch64` `elfrun-arm64.exe`，由 `runtime/tools/check_build.sh` 的检查 D 持续验证；早先记录的"已交叉编译通过"在补上 `aarch64_shadow_handle_async_signal` 之前并不成立；注：本机 CrossOver 仅包含 `i386-windows`/`x86_64-windows` 加载器，不支持运行 `Aarch64` PE，需在原生 Windows ARM64 或 Windows 11 ARM64 虚拟机中实机运行）。

### 严格交错 A/B 实测（Unicorn 基线 vs 路线 B，同机交错）

| 指标 | Unicorn 基线（交错） | 路线 B（交错） | 路线 B（轻载单测） | 交错提升 |
| --- | ---: | ---: | ---: | ---: |
| Bun 整条命令墙钟（各 18 轮） | 3,744.65 ms | **736.44 ms** | 221.37 ms | **5.08×** |
| Bun 首条 JS 输出（各 18 轮） | 1,493.42 ms | **220.17 ms** | 104.90 ms | **6.78×** |
| Bun DFG 预热（各 18 轮） | 732.39 ms | **112.31 ms** | 32.81 ms | **6.52×** |
| Bun 混合对象形状校验（各 18 轮） | 629.39 ms | **63.86 ms** | 22.53 ms | **9.86×** |
| Bun 预热后热循环（各 18 轮） | 147.85 ns/轮 | **18.01 ns/轮** | **15.85 ns/轮** | **8.21×** |
| Claude Code 首个字节（各 5 轮） | 4.159 s | **0.974 s** | 0.611 s | **4.27×** |
| Claude Code 提示符就绪（各 5 轮） | 8.137 s | **1.343 s** | 1.003 s | **6.06×** |
| Claude Code 首次输入回显（各 5 轮） | 11.783 s | **1.628 s** | 1.248 s | **7.24×** |
| Claude Code Worker CPU（各 5 轮） | 10.35 s | **1.44 s** | 1.35 s | **7.19×** |

## 重跑命令

```sh
python3 tests/elf-runtime/bun_jsc.py --rootfs "$bun_rootfs" \
  --worker "$launcher" --phases --repeat 6 --json "$result"
python3 tests/elf-runtime/claude_startup.py --mode dbt --launcher "$launcher" \
  --rootfs "$claude_rootfs" --guest "$claude_elf" --cpu-time --repeat 5 --json "$result"
python3 tests/elf-runtime/suite.py --backend macos-runtime \
  --case loader.fixed-arm64 \
  --case rewrite.elf-jit-shadow-aarch64 --case rewrite.elf-jit-batch-aarch64 --repeat 3
```

Bun 和 Claude Code 的夹具准备见 [应用回归](../tests/elf-runtime/README.md)。同一固定地址 ELF 可通过 `--fixed-elf` 在 macOS worker 和原生 ARM64 Linux 之间对照。
