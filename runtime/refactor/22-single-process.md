# 单进程实例：地址空间提供者和执行上下文提供者

本文是评估加设计，不是执行记录。问题是：把一个实例的全部 guest 进程放进**一个**宿主进程，每个 guest 进程占一个地址窗口，翻译器改写内存操作数让它加上窗口基址（最好还把访问限制在窗口里），要付出多少代价。用户的假设是"慢一些，但不多"。下面的数字回答"多少"。

行号和函数名对应提交 `5cc73cc`。原型在本地分支 `single-process-proto`（提交 `96d365a`，相对 `5cc73cc` 改 10 个文件、加约 700 行），只在 Linux x86-64 上，默认关闭，**没有合并的打算**：它跳过了几类隐式内存操作数，见第 5.3 节。

## 0. 结论

- **把单进程拆成两条互相独立的提供者轴**，core 只经接口看到它们：
  - 地址空间提供者：(a) 每个 guest 进程一个宿主进程（今天）；(b) 共用宿主进程里的一个窗口；(c) hypervisor 的 guest 页表（KVM、WHP、HVF）。
  - 执行上下文提供者：(a) 宿主线程 1:1（今天）；(b) 自带的 M:N 调度器（以后，数字证明值得时）；(c) vCPU。
  
  今天的代码已经有一半接口：`LinuxEngine`（attach/enter/clone/resume/kick/interrupted）、`HostThread`（wait_signal/interrupt/host_call）、`MmHost`、`GuestMemory.fixed_backing`。缺的是"地址空间"作为一个对象：engine 的状态是每个宿主进程一份全局变量，`HostProc.default_action` 和信号路由假定"一个宿主进程就是一个 guest 进程"。第 2 节列出要改的接口。
- **窗口 (b) 的代价取决于有没有空闲的段寄存器**，测量见第 6 节（窗口基址是 0，但多出的指令真的发出了）：
  - **段前缀**（`prefix`，只有 Linux x86-64 能用）：cpu 类 −10% 到 +8%，在噪声范围内。加上 `0x67`（`prefix32`）还能把访问限制在 4 GiB 窗口里，代价同一量级：−2% 到 +6%。基址为 0 时测不到段基址本身的代价；微基准测得非零段基址让每次相互依赖的加载多约 0.5 ns（约 1 个周期，指针追逐从 1.27 ns 变成 1.77 ns）。所以这些数字是下限。
  - **保留基址寄存器**（`reg`，所有宿主都能用）：解释器类负载 +20% 到 +41%（`cpu.interp` +41%，`cpu.py-calls` +20%），其余 +1% 到 +9%。
  - **寄存器加掩码，限制在窗口内**（`regmask`）：`cpu.py-calls` +60%，`cpu.interp` +41%，`cpu.py-dicts` +15%。
  - 系统调用和文件系统 case（`sys.getpid`、`io.walk`）不受影响（±5% 以内）。
  - 翻译后的代码多 5% 到 11%。
- **Windows x64 正好没有空闲的段寄存器**（GS 是 TEB，也没有设置 FS 基址的 API）。它只能用 `reg` 或 `regmask`，也就是 Python 这类解释器慢 20% 到 60%。这里"慢一些，但不多"不成立。Linux 的段前缀便宜，但 Linux 有真正的写时复制 fork，窗口在那里没有要解决的问题。
- **hypervisor (c) 是单进程的"硬件版本"**：一个宿主进程里每个 guest 进程有真正的页表，fork 由我们自己的页表做写时复制，guest 代码不改写（同 ISA 时甚至不翻译）。代价从每条指令搬到了每次宿主调用：一次 VM exit 估计 1–3 µs，而今天 `sys.getpid` 是 115 ns。这台机器没有 `/dev/kvm`，VM exit 的数字是估计，不是测量。
- **建议：**
  - **Linux x86-64**：保持 (a)+(a)。不做窗口。`prefix32` 式的限制可以单独拿来补 16-isolation 第 6 节的缺口，这是另一个决定。
  - **Windows（x64 和 ARM64）**：先做 20-speculative-fork 加 worker 池。它针对的是同一笔代价（一次 fork 在 wine 下 26–70 ms，几乎全是建宿主进程），而且不给每条指令加税。窗口 (b) 现在不做；以后真要做，先做 ARM64（`[Xbase, Wn, UXTW]` 每次访问 0–1 条额外指令），x64 留到最后。WHP (c) 作为可选的提供者，在启用了 Windows Hypervisor Platform 的机器上做实验。
  - **macOS aarch64**：保持 (a)+(a)（有写时复制 fork）。HVF (c) 以后作为实验。
  - **顺序**：(1) 修掉线程创建里我们自己的开销（第 11.1 节，`proc.thread` 能快约 10 倍，和单进程无关）；(2) 把"地址空间"做成接口，engine 状态改成每个地址空间一份（第 2.3 节），只改到 (c) 和 (b) 能插进来为止；(3) Windows 的推测式 fork 和 worker 池；(4) KVM 提供者的原型，先测 VM exit；(5) 其余按测量决定。
  - **M:N 现在不做**。今天 `proc.thread` 的 358 µs 里约 220 µs 是我们自己的栈探测和缺页，不是线程本身。M:N 修不了这一点（第 11 节）。

## 1. 今天的模型

一个 guest 进程对应一个 worker 宿主进程；guest 线程对应 worker 里的宿主线程。fork 在 Linux 和 macOS 上是宿主 fork（写时复制）；在 Windows 上是 `spawn_child`：把内存拷进一个 section，`CreateProcessW` 启动新 worker，新 worker 从 section 恢复（20-speculative-fork 第 1 节）。vfork 子进程在父进程的线程上运行（`core/task/vfork.c`）。

翻译后的代码用 guest 自己的地址访问 guest 内存，地址空间就是 worker 的地址空间。16-isolation 第 6 节记下了结果：guest 能读写 worker 的数据。今天这个缺口的影响范围是一个 guest 进程和它自己的 worker。到了单进程模型，范围就成了整个实例。

## 2. 两条提供者轴

### 2.1 地址空间提供者

| | (a) 每进程一个宿主进程 | (b) 共用进程里的窗口 | (c) hypervisor 页表 |
| --- | --- | --- | --- |
| guest 地址到宿主地址 | 相同（`fixed_backing` 段除外） | 加窗口基址 | guest 物理页由宿主内存支持，页表由我们维护 |
| 隔离 | 宿主 MMU，进程之间完全隔离 | 只有限制型变体（`prefix32`、`regmask`）在进程之间有隔离，而且只到 4 GiB | 硬件 MMU，完全隔离 |
| fork | Linux/macOS：宿主写时复制；Windows：拷贝或推测 | 新窗口加拷贝，没有写时复制（Linux 上同一进程内也没有通用的写时复制） | 自己的页表做写时复制，代价是页表操作 |
| execve | 换掉宿主进程里的程序 | 换掉窗口里的程序，不建宿主进程 | 换页表 |
| 每条指令的代价 | 0 | 0% 到 +60%，见第 6 节 | 0（另有二维页表遍历的 TLB 代价） |
| 每次宿主调用的代价 | 0 | 0 | 一次 VM exit，估计 1–3 µs |
| 可用性 | 所有宿主 | 所有宿主；便宜的变体只在 Linux x86-64 上 | 需要 `/dev/kvm`、Windows Hypervisor Platform 可选功能、或 macOS 的 `com.apple.security.hypervisor` 权限 |

### 2.2 执行上下文提供者

| | (a) 宿主线程 1:1 | (b) M:N | (c) vCPU |
| --- | --- | --- | --- |
| 建线程 | 宿主线程（native 12 µs，修正后的 worker 24 µs，第 11.1 节） | 用户态栈加上下文，约 µs 级 | 建 vCPU，或在 vCPU 上 M:N |
| 切换 | 宿主调度器；futex 来回一次 643–653 ns（同一 CPU） | 9.5 ns（只换通用寄存器）到 62 ns（加 xsaveopt/xrstor） | 一次 VM exit 再进入 |
| 阻塞的宿主调用 | 直接阻塞 | 必须交给 io_uring、IOCP、kqueue 或线程池 | VM exit 到 VMM 线程 |
| 打断（kick） | `tgkill` 加安全点 | 调度器自己的标志加安全点 | `immediate_exit`、`WHvCancelRunVirtualProcessor`、`hv_vcpus_exit` |

两条轴大体独立：(b) 地址空间可以配 (a) 线程（一个宿主进程，每个 guest 线程一个宿主线程，每个线程知道自己属于哪个窗口）；(c) 地址空间一般配 (c) 执行上下文，但 vCPU 上再跑 M:N 也是常见做法。

### 2.3 今天的代码在这两条轴上的位置

| 代码 | 轴 | 今天的假设 | 让 (b)/(c) 插进来要改什么 |
| --- | --- | --- | --- |
| `LinuxEngine`（`host/linux/engine.h`）：`attach`、`enter`、`clone`、`resume`、`kick`、`interrupted`、`restore` | 执行上下文 | 调用者就是那个宿主线程 | 基本就是执行上下文接口。缺一个参数：线程属于哪个地址空间（今天是隐含的"本进程"） |
| `HostThread`（`core/host.h`）：`wait_signal`、`signal_posted`、`interrupt`、`host_call` | 执行上下文 | 睡眠就是宿主线程睡眠 | `host_call` 和 `wait_signal` 正好是 M:N 的让出点、vCPU 的 exit 点；接口不用改，只是实现换掉 |
| `HostProc`：`route_signal`、`default_action`、`job_stopped` | 地址空间（进程） | 一个宿主进程就是一个 guest 进程：`default_action` "结束本进程"，`route_signal` 改的是宿主进程的信号处理方式 | `default_action` 要能只结束一个 guest 进程（停它的线程、释放它的窗口）；`route_signal` 要按地址空间分开记录。进程间信号已经按 guest pid 在进程表里排队、由宿主进程的 relay 分发（`kernel_signal_receive`），同一宿主进程里的另一个地址空间只是 relay 多走一个进程 |
| fork 和推测的能力（20-speculative-fork：宿主在 `HostProc` 里声明） | 地址空间 | fork 由 worker 决定怎么做 | 变成地址空间提供者的能力：`cow_fork`（宿主 fork，或 (c) 的页表）、`copy_fork`、`spec_fork`、`in_process_exec`、`confined`、`max_window` |
| `MmHost`、`MmSpace`（`core/mm/mm.h`） | 地址空间 | 一个宿主进程一个 `MmSpace`；`MM_ARENA` 布局是全局常量 | `MmSpace` 带上基址和上限；`MmHost` 的 map/protect 加上窗口基址（(b)），或改写我们自己的页表（(c)） |
| `GuestMemory.fixed_backing`、`guest_memory_data()`（`core/guest.h`） | 地址空间 | 只有固定地址的 ELF 段经偏移访问 | 已经是一个偏移翻译点。推广成"每个地址空间一个基址"，worker 的 C 代码访问 guest 内存就全部经过它了 |
| engine 的全局状态（`engine/shadow/x86_64.c` 里的 `static struct {...} engine`：查找表、bank、监视的页） | 两者之间 | 每个宿主进程一份 | 改成每个地址空间一份，线程状态里放指向它的指针。这是 (b) 的主要工作量；(c) 同 ISA 时不需要翻译，自然没有这个问题 |
| `X86ShadowHost`、线程块（Linux 上 `ARCH_SET_GS`，Windows 上 TEB） | 执行上下文 | GS 基址是线程块 | (b) 的 `prefix` 要把 GS 让出来，线程块改经 FS TLS 找（原型已做，第 5 节） |
| `KernelTask`、`KernelProcess`（`core/task/task.h`） | 都不是 | 系统调用逻辑只经 `Host` 表和 `GuestMemory` 碰宿主 | **不用改**。这正是要守住的边界 |

原则：系统调用逻辑（`core/sys_*.c`）只看见 `KernelProcess.host` 和 `GuestMemory`，不知道 guest 进程是不是独占一个宿主进程。宿主适配层保持薄，不复制逻辑：同一个窗口提供者的 C 代码在 Linux 和 Windows 上共用，宿主各自只提供"预留一大片地址""在其中映射"这两个原语（`MmHost` 已经有）。

## 3. 翻译器今天怎样访问内存（x86-64）

- guest 指令基本原样拷贝（`emit_plain`），ModRM/SIB 不改。所以 guest 内存是用 guest 地址访问的。
- GS 基址是 engine 的线程块：Linux 上是 `LinuxGuestThread`，用 `ARCH_SET_GS` 设置；Windows 上是 TEB。自指针在 `gs:[0x30]`，状态在 `gs:[0x28]`。
- guest 的 FS（TLS）是模拟的：带 `fs:` 的操作数改写成 `state->fs_base` 加一个临时寄存器（`emit_fs_rewritten`）。guest 的 `gs:` 前缀直接去掉（guest 的 GS 基址是 0）。宿主的 FS 是 glibc 的 TLS。
- 临时寄存器在红区下面暂存；`frames_on_stack` 只在 Windows 上用。
- RIP 相对的操作数由 `emit_far_rip_rel` 处理（目标太远时经临时寄存器）。

所以"给每个内存操作数加上基址"必须动三类地方：显式的 ModRM 操作数，隐式的操作数（push/pop/call/ret 经 RSP，串操作经 RSI/RDI，`moffs`，`xlat`，`enter`/`leave`，`pushf`），以及 worker 自己访问 guest 内存的 C 代码（这部分已经都经过 `guest_memory_data()` 或 `guest_copy_*`）。

## 4. 三种变体和每个宿主的可行性

### 4.1 段前缀（`prefix`、`prefix32`）

给每个显式内存操作数加一个段前缀（`65`），段基址设成窗口基址。加 `67`（地址大小前缀），有效地址就截成 32 位，访问被限制在 `[基址, 基址+4 GiB)` 里，不多一条指令。

| 宿主 | 可行吗 | 依据 |
| --- | --- | --- |
| Linux x86-64 | 可以 | GS 今天是线程块，但线程块可以改经 FS 的 initial-exec `__thread` 找（原型就是这样做的，`movsxd r11,[rip+offset]; mov r11, fs:[r11]`）。然后 GS 基址空出来，用 `ARCH_SET_GS` 或 `wrgsbase`（这台 CPU 有 FSGSBASE）设成窗口基址 |
| Windows x64 | 不行 | GS 是 TEB，Windows 的整个 x64 ABI 和系统（异常分发、`NtCurrentTeb`）都依赖它。FS 在 x64 用户态不用，但没有设置 FS 基址的文档化 API；就我们所知，用户态的 `wrfsbase` 也不可用，即使可用，也不能指望切换线程时保存它 |
| macOS x86-64 | 不适用 | 没有 macOS x86-64 worker（worker 只有 `darwin_aarch64`、`linux_x86_64`、`win32_aarch64`、`win32_x86_64`）。而且 macOS x86-64 的 GS 已经被 libSystem 的 TLS 占用 |

限制：push/pop/call/ret 用 SS，不能被覆盖，所以 RSP 必须是 guest 形式，这些指令要显式改写成经段前缀的 mov 加 RSP 调整（原型统计到 Python 里有 14,891 处）。CPU 对非零段基址的加载多算约 1 个周期（下面第 6.4 节测到 0.5 ns）。

### 4.2 保留基址寄存器（`reg`、`regmask`）

- `reg`：r15 存窗口基址，guest 的 r15 放在线程块的一个槽里（`gs:[0x38]`）。用到 r15 的 guest 指令把 r15 换成 r11、r10、r9、r8、r14 中当时没用到的一个，先从槽里取出、用完写回。这需要一张"ModRM 的 reg、rm、VEX.vvvv 字段以及操作码里嵌的寄存器哪些是通用寄存器"的表。
  - `[base+disp]` 变成 `[r15+base*1+disp]`，不多指令，只是重新编码（Python 里 40,132 个内存操作数有 38,062 个这样）。
  - `[base+index*s+disp]` 要一个临时寄存器先算地址：读指令用目的寄存器本身作临时寄存器（1,227 处），其余要暂存一个寄存器（843 处）。
- `regmask`：每个操作数先 `lea t32,[操作数]`，再 `[r15+t]`。32 位的 LEA 免费把地址截到 4 GiB。RSP 按 NaCl 的做法保持宿主形式，读 RSP 之后 `mov r32,r32`，写 RSP 之后 `mov esp,esp; lea rsp,[rsp+r15]`。
- 两种都不能改标志位，所以只能用 lea、mov 和不写标志的 BMI2 指令（`shlx`、`shrx`、`rorx`）。窗口大于 4 GiB 又要限制时，`shlx`/`shrx` 一对能掩到 2^k，但计数要放在寄存器里，又要保留一个寄存器。这一种没有测。
- 帧指针的影响：Ubuntu 24.04 的 Python 带帧指针编译，`[rbp-x]` 占了大多数访问。`regmask` 里 RSP 是宿主形式所以 `[rsp+x]` 便宜，但 `[rbp-x]` 每次都要走临时寄存器（Python 里 21,623 处用目的寄存器，18,472 处要暂存），这就是 `cpu.py-calls` +60% 的来源。

在 Linux 和 Windows x64 上都可行（只要一个通用寄存器），Windows 上的代价见第 6 节。

### 4.3 aarch64：`[Xbase, Wn, UXTW]`（只分析）

- aarch64 engine 已经虚拟化了 x18、x26、x27、x28（`AArch64ThreadState.virt_x`）：x26 是临时寄存器，x28 是状态指针。窗口基址可以放在 x27，不用再拿 guest 的寄存器。
- 已经有 `fixed_bias`，但今天只用在 PC 相对的字面量上。
- 4 GiB 的窗口：`ldr x0, [x27, w1, uxtw]` 这种寄存器偏移的形式本身就带 32 位截断。`[Xn, #imm]` 要先 `add w26, wN, #imm`（1 条），`[Xn, Xm]` 要 `add w26, wN, wM`（1 条），之后一律 `[x27, w26, uxtw]`。所以每次访问 0–1 条额外指令，并且自带限制。成对加载（`ldp`/`stp`）和前/后变址要拆或者多一条。
- 大于 4 GiB 又要限制：需要 `and` 加 `add`，2 条额外指令。
- 结论：如果真要在 Windows 上做窗口，ARM64 比 x64 便宜得多。

## 5. 原型

### 5.1 开关

- `ELFRUN_EXPERIMENT_WINDOW=off|prefix|prefix32|reg|regmask`：在 `host/linux/shadow_x86_64.c` 的 `window_setup()` 里解析。
- `ELFRUN_EXPERIMENT_LOWARENA=1`：把布局改成 `MM_ARENA` 0x10000000、程序区 0x40000000、上限 0x80000000（`core/mm/mm.c`），使 guest 地址全在 4 GiB 以下。32 位截断的变体（`prefix32`、`regmask`）在标准布局下会崩溃，这是预期的。
- `ELFRUN_EXPERIMENT_COUNT=1`：打印下面第 6.3 节的静态改写计数。

### 5.2 实现

- `arch/x86_64/shadow_emit.c`：主体。窗口段（`emit_window_mem`、`emit_reencoded`、`emit_operand_lea`、`rename_r15`、`emit_window_stack`、`emit_rsp_fixups`、`emit_window_push_ret` 等）；`emit_plain` 处理 r15 改名和 `mov r,r15`/`mov r15,r`；`emit_indirect_rm` 和 `emit_fs_rewritten` 的内存加载走窗口路径；`emit_insn_with_base` 换成 `_w` 版。
- `arch/x86_64/shadow_entry.S`：进出翻译代码时保存和恢复 r15 的槽；`prefix` 模式经 FS TLS 找线程块；新的系统调用入口 `x86_64_shadow_syscall_trampoline_tls`。
- `host/linux/engine.h`：`LinuxGuestThread` 加 `window_r15`、`window_base`、`window_u`、`window_t`（0x38–0x50）。
- `host/linux/shadow_x86_64.c`：`prefix` 模式下 `ARCH_SET_GS 0`，线程块放进 initial-exec 的 `__thread`。

### 5.3 和真实实现的差别

- **窗口基址是 0。** 多出的指令和前缀都真的发出了，但段基址非零的延迟（第 6.4 节）和窗口真的分开后的 TLB 效果都测不到。
- **隐式内存操作数没有加窗口**：串操作、`moffs`、`push/pop [mem]`、`pushf`、`enter`、`xlat`，以及 `shadow_entry.S` 恢复路径里的暂存。基址为 0 时它们仍然正确。它们在 Python 和测试程序里出现得很少，补上后数字不会有大变化，但真实实现必须补。
- **改写序列中间的异常不精确**：一条 guest 指令变成几条后，中途缺页时 guest 看到的寄存器可能是半途的。真实实现要么在异常处理里回退到序列开头，要么在序列里只有最后一条访问内存。
- 只有 Linux x86-64。
- 正确性：所有变体对 `calls`（fib、dispatch、interp、unwind）、`micro`（getpid、io.walk）和宿主的 python3 `pyloop`（glibc、动态链接、PIE）的校验和都一致。

## 6. 测量

机器：Intel Xeon @ 2.30 GHz（family 6 model 173，有 AVX-512），4 核的虚拟机，和其他任务共用。每次运行都持有 `flock /tmp/claude-0/check.lock`。perf 在这个内核上不可用。

基线用低地址布局（`LOWARENA=1`，代码相同）。低地址布局本身让 `cpu.fib`、`cpu.interp`、`cpu.unwind` 比标准布局慢 6–11%（布局或对齐效应，见下表的 `base-std` 列），所以各变体都和同样布局的基线比。

### 6.1 `bench.py`（顺序运行）

`tests/perf/bench.py run --cases cpu sys.getpid io.walk start.static --matrix main --repeat 7`（qemu 和 runsc 关掉）。7 次运行依次进行：base-low、base-std、prefix、prefix32、reg、regmask、base-low2，共 17 分钟，1 分钟负载 1.7–5.2。基线是两次 base-low 全部样本的中位数。cpu 类单位 ms，`io.walk` 是每个目录项 ns，`sys.getpid` ns，`start.static` ms。

| case | native | 基线 | base-std | prefix | prefix32 | reg | regmask |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| cpu.dispatch | 129.1 | 208.9 | −1.9% | +2.6% | +2.2% | +11.5% | +6.1% |
| cpu.fib | 21.3 | 41.35 | −9.1% | +7.9% | +9.1% | +4.2% | +3.5% |
| cpu.interp | 135.2 | 164.2 | −9.0% | −6.9% | +2.7% | +38.2% | +44.2% |
| cpu.py-calls | 6.5 | 12.3 | +2.4% | +4.1% | +4.1% | +22.0% | +60.2% |
| cpu.py-dicts | 49.2 | 93.3 | +21.7% | +7.2% | +21.8% | +30.3% | +31.3% |
| cpu.unwind | 50.8 | 108.2 | −2.1% | +2.1% | +7.3% | +13.8% | +0.7% |
| io.walk | 638 | 1552 | +4.0% | −11.1% | −2.6% | +4.9% | −5.9% |
| sys.getpid | 68.7 | 114.8 | −0.3% | −1.3% | +3.1% | +0.9% | +5.0% |
| start.static | 1.73 | 6.15 | −11% | −1% | −31% | −29% | −16% |

噪声：`base-std` 和基线的代码完全一样（只差布局），却差了 −9% 到 +22%（`cpu.py-dicts` +21.7%）；两次 base-low 之间 `io.walk` 差 12%；`start.static` 的变异系数到 0.57。顺序运行时负载在变（`reg` 和 `regmask` 赶上了负载 4–5 的时段），所以这一轮只能看大的差别。

### 6.2 交错的 A/B（主要结论用这一轮）

为了去掉负载漂移：同一个 worker 构建，同一组程序直接运行（不经 bench.py），每轮把 6 个配置各跑一次，配置的顺序每轮轮换，固定在 CPU 2 上（`taskset -c 2`），每次运行都持有锁。10 轮，1 分钟负载 3.2–5.0（中位数 4.0）。表里是中位数相对基线（低地址布局，`off`）的变化。

| case | 基线 | base-std | prefix | prefix32 | reg | regmask |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| cpu.dispatch (ms) | 210.2 | +0.8% | +1.6% | +2.4% | +6.4% | +5.3% |
| cpu.fib (ms) | 41.65 | −10.7% | +8.0% | +6.4% | +0.8% | −1.9% |
| cpu.interp (ms) | 165.4 | −7.4% | −9.5% | −1.5%（cv 0.16） | **+40.7%** | **+41.4%** |
| cpu.py-calls (ms) | 12.3 | −0.8% | +4.1% | +6.1% | **+19.5%** | **+60.2%** |
| cpu.py-dicts (ms) | 106.6 | −2.3% | +6.3% | +1.1% | +8.5% | +14.7% |
| cpu.unwind (ms) | 113.2 | −6.1% | −4.3% | +6.5% | +4.8% | −2.6% |
| io.walk（宿主根目录，每项 ns） | 4710 | +0.8% | +0.5% | +0.7% | −0.4% | +4.0% |
| sys.getpid (ns) | 117.5 | +1.3% | −0.2% | −0.6% | −0.5% | +2.5% |

各单元格的变异系数大多在 0.02–0.09。这里 `io.walk` 走的是宿主的根目录（每项约 4.7 µs，而 bench.py 里约 1.5 µs），所以只说明窗口不影响系统调用路径。

怎么读：
- `prefix`/`prefix32`：除 `cpu.fib` 的 +6–8% 外都在 ±6% 之内，正负都有，等于噪声。`cpu.fib` 在两轮里都是 +6–9%，可能是真的：fib 几乎全是 push/pop/call/ret，而这些在 `prefix` 下都被改写成了 mov 加 RSP 调整。
- `reg`：`cpu.interp` +41%（两轮一致）、`cpu.py-calls` +20–22%（两轮一致）。
- `regmask`：`cpu.py-calls` +60%（两轮一致）、`cpu.interp` +41–44%。
- 都是基址 0 的数字。真实基址会给 `prefix` 系列加上第 6.4 节的段基址延迟；`reg` 系列的 `[r15+...]` 加载微基准里和直接加载一样快。

### 6.3 代码大小和改写计数

翻译后的代码大小（`shadow_bytes`）：

| 变体 | python `pyloop` | `calls interp` |
| --- | ---: | ---: |
| off | 6,047,648 B | 81,088 B |
| prefix | +6.4% | +5.2% |
| prefix32 | +10.2% | +8.2% |
| reg | +7.5% | +8.8% |
| regmask | +10.5% | +7.3% |

Python `pyloop` 的静态改写计数（12 万条普通指令，40,132 个显式内存操作数）：

| 种类 | prefix | reg | regmask |
| --- | ---: | ---: | ---: |
| 只加前缀或重新编码，不多指令 | 40,132 | 38,062 | — |
| 用目的寄存器作临时寄存器 | — | 1,227 | 21,623 |
| 要暂存一个寄存器 | — | 843 | 18,472 |
| RSP 是宿主形式，直接加基址 | — | — | 38 |
| 涉及 r15：改名 | — | 5,296（指令的 4.4%） | 4,015 |
| 涉及 r15：`mov r,r15`/`mov r15,r` 经槽 | — | 990 | — |
| 涉及 r15：`push/pop r15` | — | — | 1,281 |
| push/pop/call/ret 改写 | 14,891 | 14,891 | — |
| RSP 修正 | — | — | 3,682 |

`reg` 的代价主要来自 r15：改名要从槽里取、用完写回，每次两次内存访问。`cpu.interp` 的热循环正好用了 r15。`regmask` 的代价来自帧指针，几乎每个 `[rbp-x]` 都要走临时寄存器。

### 6.4 宿主微基准

同一台机器，`taskset` 固定 CPU，各跑多次取范围：

| 测量 | 结果 |
| --- | --- |
| 指针追逐，普通加载 | 1.27–1.35 ns |
| 指针追逐，`gs:` 前缀，GS 基址 0 | 1.25 ns |
| 指针追逐，`gs:` 前缀，GS 基址 4096 | **1.74–1.80 ns**（+0.5 ns，约 1 个周期） |
| 指针追逐，`[r15+p]` | 1.24–1.29 ns |
| 指针追逐，`lea` 加 `[r15+t]` | 1.24–1.30 ns |
| futex 来回（单程），同一 CPU | 643–653 ns |
| futex 来回（单程），不同 CPU | 约 12 µs（虚拟机里的 IPI） |
| 用户态上下文切换，只换通用寄存器 | 9.5–9.7 ns |
| 用户态上下文切换，加 `xsaveopt`/`xrstor` | 61–63 ns |
| `pthread_create` 加 `join` | 7.6–9.2 µs |

所以非零段基址对相互依赖的加载链大约多 40%。真实程序里加载很少全在关键路径上，端到端的影响估计是几个百分点，但这里没有测出来。

## 7. 窗口模型的其他影响

### 7.1 fork、vfork、execve

- **fork**：在一个宿主进程里没有通用的写时复制。Windows 的 section 写时复制（`FILE_MAP_COPY`）是单向的：父进程之后的写会被还没写过那页的子进程看见，而且只管一代，再 fork 就要先把脏页物化。Linux 上用 memfd 加 `MAP_PRIVATE` 能凑出类似的东西，但匿名私有页不在 memfd 里。所以窗口 fork 是"新窗口加拷贝"（每 100 MB 约 10 ms 的 memcpy）或者推测。窗口省下的是建宿主进程和启动 worker（wine 下 26–70 ms），不是拷贝本身。
- **vfork**：今天就在父进程的线程上运行，窗口下不变。
- **execve**：在同一个宿主进程里换窗口里的程序，不建新进程，也不需要 worker 池。这是窗口在 Windows 上最大的好处，20-speculative-fork 第 8 节的 worker 池在这里就用不着了。
- **在 Linux 和 macOS 上，窗口会把真正的写时复制 fork 换成拷贝**，严格变差。

### 7.2 信号和宿主线程

- 宿主的信号处理方式是每个宿主进程一张表。今天 `HostProc.route_signal` 按 guest 的处理方式改宿主的；窗口下所有 guest 进程共用一张，只能"全部捕获，在 core 里分发"。
- 同步异常（SIGSEGV、SIGILL）按线程交付，可以靠线程状态找到它属于哪个窗口，没问题。
- `kill` 一个 guest 进程的默认动作是结束它：要停下它的线程（kick 加安全点），释放窗口，再把退出状态交给父进程。今天的 `default_action` 是结束宿主进程。
- 宿主进程级的状态要么全部虚拟化，要么只用 `*at` 形式：当前目录、umask、资源限制（`RLIMIT_NOFILE` 对所有 guest 进程合计）、凭据（glibc 的 `setuid` 会同步到所有线程）、seccomp 过滤器、`getrusage(RUSAGE_SELF)`、`/proc/self`、宿主描述符编号空间。
- 宿主线程：每个 guest 线程仍是一个宿主线程（执行上下文 (a)），宿主线程的上限是整个实例合计。

### 7.3 故障域

一个宿主进程里，worker 的一个 bug（engine 崩溃、堆损坏）、OOM killer、调试器附加都作用于整个实例的所有 guest 进程，而不是一个。不限制的变体（`prefix`、`reg`）下，一个 guest 进程能读写其他 guest 进程和共享的内核状态。

### 7.4 地址空间的限制

- x86-64 的用户地址空间是 128 TiB（47 位）。不限制的窗口可以很大（128 TiB / 进程数），但不隔离。
- 便宜的限制只有 4 GiB（`prefix32`、`regmask`、aarch64 的 UXTW）：
  - Go：堆按需映射 64 MB 的 arena，地址提示 `0xc000000000` 失败后会退回内核挑的地址，能在 4 GiB 里运行，但堆不能超过约 3 GiB。
  - JVM：默认按物理内存的 1/4 预留堆，另外预留 1 GiB 的压缩类空间和约 240 MiB 的代码缓存。在 16 GiB 的机器上默认预留就超过 4 GiB，必须显式给 `-Xmx`。
  - ASAN：影子内存固定在 `0x7fff8000`，要预留 16 TiB 以上，在任何能限制的窗口里都不可能。
  - 共享内存（`MAP_SHARED`，tmpfs 对象）要在两个窗口里各映射一次。
- 限制在 2^k（k>32）的窗口在 x86-64 上至少要 3 条额外指令（第 4.2 节），在 aarch64 上 2 条。

### 7.5 隔离

- 不限制的窗口让 16-isolation 第 6 节的缺口从"guest 能碰到自己的 worker"变成"guest 能碰到整个实例"。这在多租户的实例里不可接受。
- 限制的窗口（`prefix32`、`regmask`）反过来也补上了第 6 节的缺口：只要 worker 的数据、线程块和线程状态都在窗口外，guest 就碰不到它们。**这一点和单进程无关**：在模型 (a) 里，Linux x86-64 用 `prefix32` 式的限制，代价约为 +1–6%（加段基址延迟），比第 6 节提议的 PKU 方案简单。但前提是把隐式内存操作数（第 5.3 节）全部覆盖，而且 RSP 要按 guest 形式检查。这值得单独评估。
- (c) 的隔离由硬件提供，不需要改写。

### 7.6 快照

11-snapshot 按进程记录内存、线程和描述符。窗口下，整个实例的快照是一个宿主进程的状态，一致性更容易（所有进程在同一处停下），但按进程恢复不变。(c) 下快照就是 guest 物理内存加页表加 vCPU 状态，最直接。

## 8. 和 20-speculative-fork 的关系

20 解决的是同一个问题：Windows 没有写时复制的 fork，fork 每次要建宿主进程（wine 下 26–70 ms，Linux worker 297 µs，native 26 µs）。

| | 20：推测式 fork 加 worker 池 | 窗口 (b) |
| --- | --- | --- |
| fork 后 exec（构建、shell 最常见的形式） | 子进程在父进程线程上推测到 `execve`，程序交给池里的 worker：不拷贝内存，不在关键路径上建进程 | 新窗口里 exec：不拷贝内存，不建进程 |
| fork 后长时间运行（服务器 worker 进程） | 物化：拷贝加一个池里的 worker | 新窗口加拷贝 |
| 每条指令的代价 | 0 | x64：`reg` +20–41%，`regmask` 到 +60%（解释器）；ARM64：估计更小 |
| 新的失败方式 | 回滚的正确性 | 第 7.2–7.5 节全部 |

20 拿到了窗口在 Windows 上的大部分好处（不建进程的 fork+exec），却不给每条指令加税。所以 Windows 上先做 20 加 worker 池，窗口不替代它。只有在 20 做完后，进程创建仍然主导（比如大量长寿命的 fork 子进程），而且负载不是解释器为主时，才值得重新考虑窗口。

## 9. 和 21-object-scope 的关系

21-object-scope 还在进行中，在分支 `object-scope`（提交 `4412172`），不在 `5cc73cc` 里。它列出的缺口 G1–G4 是：Windows 和 macOS 上的跨进程 futex，Windows fork 丢掉 socket 和 eventfd，tmpfs 的 OFD 锁，tmpfs 的锁；设计是 `KernelObjectId`，让内核对象能在 worker 之间被识别和共享。

单进程会让 G1–G4 大部分自然消失：所有 guest 进程在一个宿主进程里，futex 就是进程内的，socket 和 eventfd 不用跨进程传。但这只是在 Windows 上换个方法达成同一件事，而 Linux 和 macOS 仍需要 21 的方案。所以 21 照常做，它的 `KernelObjectId` 在单进程下退化成指针比较，接口保持不变。21 不应该等单进程。

## 10. hypervisor：单进程的"硬件版本"

(c) 给每个 guest 进程一套页表，全部在一个宿主进程里，由 vCPU 执行：

- **每条指令**：没有改写。guest 和宿主同 ISA（x86-64 上 KVM 或 WHP，aarch64 上 HVF 或 KVM）时，guest 代码直接在 vCPU 上运行，连今天的影子翻译都不需要。今天的翻译相对 native 慢 1.2–2.1 倍（第 6.1 节：`cpu.fib` 41.35 对 21.3，`cpu.interp` 164 对 135），这一部分也会消失。剩下的是二维页表遍历带来的 TLB 未命中代价（常见估计是 TLB 密集负载慢几个到十几个百分点，用大页可以减轻）。
- **fork**：我们自己的页表做写时复制，所有宿主上都一样，Windows 也有了真正的 fork。
- **每次宿主调用**：一次 VM exit 加返回。KVM 在新硬件上的往返通常约 1 µs，WHP 和 HVF 公开的数字一般更高，估计 1–3 µs。今天 `sys.getpid` 是 115 ns，`io.walk` 每项 1.5 µs。所以系统调用密集的负载会慢 2–20 倍，CPU 密集的负载反而比今天快。这是和窗口完全相反的代价形状。**这台机器没有 `/dev/kvm`，以上 VM exit 数字都是估计**，第一步要测。
- **可用性**：KVM 在很多容器和 CI 里没有；WHP 要用户启用 Windows Hypervisor Platform 可选功能；HVF 要 `com.apple.security.hypervisor` 权限，而且 Apple Silicon 上只能跑 aarch64 guest。所以 (c) 只能是可选的提供者，(a) 永远保留。
- **和窗口的对比**：

| | 窗口 `prefix32`（Linux） | 窗口 `reg`/`regmask`（Windows x64） | hypervisor |
| --- | --- | --- | --- |
| CPU 密集（cpu.*） | −2% 到 +6%，外加段基址 | +1% 到 +60% | 比今天快（不翻译），比 native 慢一点 |
| 系统调用（getpid 115 ns） | 不变 | 不变 | 约 1–3 µs（估计） |
| fork | 拷贝 | 拷贝 | 写时复制 |
| 隔离 | 4 GiB 内 | `regmask` 4 GiB 内，`reg` 没有 | 完全 |
| 地址空间 | 4 GiB | 4 GiB（`regmask`） | 完整的 47/48 位 |

所以如果单进程要做，hypervisor 才是没有"每条指令的税"和"4 GiB 上限"的版本。窗口只在没有 hypervisor 的 Windows 机器上有意义，而那里的代价正是测出来最大的。

### 10.1 定位：加速器，不是第二个内核

- **core 是唯一的 Linux 语义实现。** 影子引擎和 hypervisor 都只是执行底座：决定 guest 代码怎么跑、syscall 怎么进 core，不碰语义。hypervisor 可用时用它，不可用时自动退回影子引擎，guest 看到的行为一样，只是快慢不同。
- **一致性靠测试保证。** LTP、gVisor 的 syscall 测试和 rootfs 测试在两种底座上都跑，失败名单必须相同；不同就是底座漏了语义，按缺陷处理。
- **VM 里新写的只有"裸机运行时"**：启动、页表、陷入和中断、退出到宿主的调用约定和批量化，规模相当于一个小内核的 arch 层，每种架构几千行。它和影子引擎的翻译器处在同一位置，不实现任何 Linux 语义。
- **不用"VM 里跑真 Linux 内核"（microVM）。** 那样语义有两份（没有 hypervisor 时仍要 core），行为会分叉，也失去按进程的粒度和宿主文件、socket 的直接集成。

### 10.2 结构：core 进 VM，宿主调用批量化

上面"每次宿主调用一次 VM exit"的估算假设 core 留在 VM 外。按 gVisor KVM 平台的做法，core 应在 VM 里：

- **guest 在 ring 3（EL0），core 在 ring 0（EL1）。** syscall 由硬件在 VM 内从 ring 3 切到 ring 0（x86 的 `LSTAR`，aarch64 的异常向量），缺页也由 core 管的 guest 页表在 VM 内处理，都不产生 VM exit。guest 页不带 supervisor 权限位，碰不到 core 的内存。
- **同址映射，同一份 core 代码。** 把 worker 自己的映像和数据按原地址映射进 VM（KVM 的 user memory region、HVF 的 `hv_vm_map`、WHP 的 `WHvMapGpaRange` 都能映射宿主进程内存），core 在 VM 内外看到同一份内存，不需要为 VM 另编一个版本。宿主收到退出后在同一块内存上执行请求，不拷贝。这是 gVisor bluepill 的简化版，不依赖 KVM 特有的"信号处理函数里切入 VM"。
- **只有宿主原语才退出。** 退出点就是 core 和宿主之间已有的薄接口（`HostThread`、宿主文件、socket、`KernelBlockHooks`）；`getpid`、futex 快路径、内存管理、tmpfs、管道留在 VM 内。
- **批量化，按普通虚拟机的 virtio 方式。** 宿主请求经共享内存环形队列提交，一次退出处理一批，不是一次调用一次退出；前提是阻塞的宿主调用能异步提交（io_uring、IOCP、kqueue 或线程池，即第 11.2 节 `HostThread.host_call` 的改造）。guest 内存大块、预先映射；宿主文件的 `MAP_SHARED` 是唯一需要按需改 EPT/stage-2 的地方，要粗粒度。嵌套虚拟化下单次退出贵约一个数量级，改 EPT 更贵（外层要影子一份）；gVisor 因此建议 KVM 平台只在物理机上用。批量和粗粒度映射正是让嵌套下也不至于崩的手段。
- **线程 1:1。** 一个 guest 线程一个 vCPU 一个宿主线程，今天的 kick 变成给 vCPU 打中断。HVF 的 vCPU 绑定创建它的线程、数量有上限，WHP 要用户启用可选功能，各自要验证。

### 10.3 约束：CPU 模型和时间与影子引擎一致

快照要在两种底座之间、Linux 和 Windows 之间（同一架构）互相还原，所以 guest 看到的硬件由引擎强制，不透传宿主：

- **CPUID** 由 VMM 按 `abi/cpu_model.h`、`abi/isa_policy.h` 给出；**XCR0** 掩掉基线以外的状态（AVX、AVX-512 等），guest 不问 CPUID 直接用也会 #UD；**TSC** 用硬件偏移和缩放，与影子引擎 `insn_policy` 的 `rdtsc=emulate` 同一语义；`rdrand`/`rdseed` 按策略可设成退出。
- 影子引擎已由翻译器管住这些指令（`arch/x86_64/insn_policy.c` 的 run、emulate、forbid），两种底座由同一份配置驱动。

### 10.4 不做：原生执行加截获 syscall

Linux 上可以让 guest 原生运行、用 Syscall User Dispatch 或 seccomp 截获 syscall（gVisor systrap 的做法），零翻译开销。**不做**，因为它管不住 guest 看到的硬件：ifunc、JIT 按宿主 CPU 选了 AVX-512 之类的代码路径，写进了内存，快照换到没有这些特性的机器上就 SIGILL；`rdtsc` 读宿主 TSC，还原后时间跳变。gVisor 用同一机制，靠"同一个二进制、同构机群、还原时检查 CPU 特性集"规避，不满足跨宿主、跨异构 CPU 的还原。macOS 和 Windows ARM64 上这条路本来也不通：没有 seccomp 一类机制，guest 的 `svc` 直接进宿主内核，宿主还保留 x18（Darwin 随时改写，Windows 放 TEB），Linux 代码把它当普通寄存器用。所以那两个宿主上接近原生速度只有 HVF、WHP，加速器在那里的价值反而更大。

| 宿主 | 底座 |
| --- | --- |
| 所有宿主（默认） | 影子引擎 |
| 有 KVM、HVF 或 WHP | hypervisor 加速器：core 在 VM 里，CPU 模型同影子引擎 |
| ~~Linux 原生截获 syscall~~ | 不做：破坏跨宿主快照 |

第一步仍是第 12 节第 4 项：在有 `/dev/kvm` 的物理机上测 VM exit 往返和 ring 切换，再测 `sys.getpid`、`io.walk`、`cpu.*`。

## 11. 执行上下文：先 1:1，M:N 以后

### 11.1 线程创建：先修我们自己的开销

20 里的数字是 `proc.thread` native 41.7 µs，Linux worker 358 µs。本次在这台机器上：native 1 个 CPU 12 µs、2 个 CPU 38 µs；worker 1 个 CPU 约 248 µs、2 个 CPU 324–387 µs。

strace 显示每个新线程在 `gettid` 和 `sigaltstack` 之间有约 221 µs 的用户态时间。原因是 `run_on_dispatch_stack`（`worker/linux_x86_64.c:1002`）在栈上声明了 `unsigned char dispatch[DISPATCH_STACK_BYTES]`（1 MiB）。gcc 默认开 `-fstack-clash-protection`，函数入口逐页探测（`orq $0x0,(%rsp)` 循环），1 MiB 就是 256 页。glibc 在线程退出时对缓存的线程栈做 `madvise(MADV_DONTNEED)`，所以每个新线程都要重新缺页 256 次（约 5,800 个线程约 100 万次缺页，大部分是系统时间）。

用 `-fno-stack-clash-protection` 构建同一个 worker：`proc.thread` 1 个 CPU 23.7 µs、2 个 CPU 50.7 µs（带探测时 257/324 µs），慢于 native 的部分从 20 倍降到 2 倍。修法不必关掉整个保护：把调度栈从 `pthread` 栈里单独分出来（`mmap` 一次，线程退出时留给下一个线程复用），或者只对这个函数关掉探测，再确认栈的保护页仍在。**这是独立的修正，和单进程、M:N 都无关，应该先做。**

### 11.2 M:N（以后，数字证明值得时）

- 切换：futex 来回单程 643–653 ns（同一 CPU）对用户态切换 10–62 ns，差 10–60 倍；跨 CPU 的 futex 在这台虚拟机上约 12 µs。
- 建线程：修正后 24 µs 对用户态上下文的 µs 级。
- 代价：阻塞的宿主调用要全部交给 io_uring、IOCP、kqueue 或线程池（`HostThread.host_call` 正好是这个点）；抢占靠安全点和 kick（今天就有）；guest 的 futex 和信号要在调度器里实现；公平性、优先级、`sched_setaffinity`、每线程的 `getrusage` 都要自己做。Go 的 goroutine 和 Java 的虚拟线程是在运行时里做 M:N 的例子，它们都要求阻塞调用可替换，Java 还有 pinning 的问题。我们在系统调用层下面做，没有这些语言层的配合。
- 什么数字会证明值得：修正后的 `proc.thread` 仍比 native 慢很多；或者有实际负载线程数上千、而且同步切换（futex 唤醒）占了时间的明显部分；或者 (c) 的 vCPU 数受限（这时在 vCPU 上做 M:N 是自然的）。在那之前不做。

## 12. 建议和顺序

| 宿主 | 地址空间 | 执行上下文 | 说明 |
| --- | --- | --- | --- |
| Linux x86-64 | (a)；(c) KVM 作为可选，先测 | (a) | 有写时复制 fork，窗口没有要解决的问题。`prefix32` 式的限制可以单独评估，用来补 16-isolation 第 6 节 |
| macOS aarch64 | (a)；(c) HVF 以后实验 | (a) | 有写时复制 fork |
| Windows x64 | (a) 加 20 的推测和 worker 池；(c) WHP 可选；(b) 实验性：线性窗口（`X86_WINDOW_SLOT`，`ELFRUN_WINDOW=linear`），没有分块窗口 | (a) | 没有空闲的段寄存器：`reg` +20–41%，`regmask` 到 +60%（解释器，第 6 节）；已实现的 TEB 槽变体 `cpu.py-calls` +156%（第 15 节） |
| Windows ARM64 | (a) 加 20；(b) 实验性：线性、4 GiB、分块窗口都接上了（`ELFRUN_WINDOW`），只编译链接过 | (a) | `[x27, w26, uxtw]` 每次访问 0–1 条额外指令，x26–x28 已经保留 |

顺序：

1. **修线程创建**（第 11.1 节）：`proc.thread` 从约 250–390 µs 降到约 24–51 µs。
2. **地址空间作为接口**（第 2.3 节）：engine 状态每个地址空间一份；`HostProc` 里"结束进程"和信号路由按地址空间；fork 和推测的能力挂在地址空间提供者上；`GuestMemory` 的偏移翻译推广成每个地址空间一个基址。只改到 (c) 能插进来为止，系统调用逻辑不动。
3. **Windows 的推测式 fork 加 worker 池**（20-speculative-fork）。
4. **KVM 提供者的原型**（Linux，有 `/dev/kvm` 的机器）：先测 VM exit 往返和 `sys.getpid`、`io.walk`、`cpu.*`，再决定 WHP 和 HVF。
5. **窗口 (b)**：只有在 3 做完后 Windows 的进程创建仍然主导、而且 (c) 不可用时才考虑，先 ARM64。
6. **M:N**：第 11.2 节的数字出现时再做。

决定性的数字：Windows x64 只能用寄存器变体，`cpu.interp` +41%、`cpu.py-calls` +20%（`reg`）到 +60%（`regmask`），两轮测量一致；能用段前缀的 Linux 不需要窗口；Windows 上要省的 26–70 ms 每次 fork，20 加 worker 池能在不加每条指令代价的情况下拿到大部分。

## 13. 实现现状：Linux x86-64 上的窗口实验（`ELFRUN_WINDOW=1`）

目标变了：单进程最终是为 iOS arm64（不能 fork、不能建进程）准备的。先在 Linux x86-64 上把窗口这条路走通，验证的东西（契约、内存提供者、引擎边界、worker 的指针换算）大部分和架构无关，arm64 只换翻译器那一层。实现是实验性的、默认关闭，普通模式的翻译输出逐字节不变（`tests/arch/x86_64/test_digest.c`）。

两个架构共用的部分：

- **契约**（`arch/window.h`）：guest 地址 g 在宿主 `base + g`，`base` 按 4 GiB 对齐。guest 能看见的指针都是 guest 地址，唯一的例外是翻译代码运行时的栈指针寄存器，它放宿主地址。引擎在 `GuestContext` 边界换算（x86-64：`X86ThreadState.rsp_bias`，`x86_guest_rsp`/`x86_set_guest_rsp`；aarch64：`AArch64ThreadState.window`，`aarch64_guest_sp`/`aarch64_set_guest_sp`，`aarch64_shadow_save_context`/`aarch64_shadow_load_context` 经它们）。
- **内存提供者**（`host/linux/window_memory.c`；macOS 是 `host/darwin/window_memory.c`，预留用 `mach_vm_map`，表页换入用带 `VM_FLAGS_OVERWRITE` 的 `mach_vm_remap`）：一次预留整个窗口（`PROT_NONE`、`MAP_NORESERVE`），guest 的映射用 `MAP_FIXED` 放进去，解除映射时重新预留。建表和落点是两边共用的 `core/mm/guest_window.{h,c}`，宿主只给 `GuestWindowHost` 的几个原语。`GuestMemory` 的固定区间覆盖整个窗口，`guest_memory_data` 就是 `base + g`。
- **worker**：交给宿主内核的 guest 指针（futex、nanosleep、getrandom 等直通调用）在一处换成宿主地址；线程的 `clear_child_tid` 等记录一律存 guest 地址，用的时候才换算。

x86-64 的翻译器（`arch/x86_64/window.c`）：GS 基址是窗口基址，guest 的内存操作数加 `gs:`；RIP 相对的变成绝对 disp32，超出 disp32 的经寄存器（`X86_WINDOW_FAR`）。RSP 当值读写时用 `rdgsbase`、`not`、`lea` 换算，不动标志位。线程状态改经 FS 的 initial-exec TLS 找（`x86_window_state_offset`）。32 位代码、带 `67` 的串指令和 16 位 `ENTER` 仍然是 SIGILL。

现在能在窗口里跑的：静态和动态链接的程序（glibc 的 stdio、ld.so 的惰性绑定）、bash（管道、子 shell、后台任务）、python3。`tests/linux` 的 shadow 部分整体在 `ELFRUN_WINDOW=1` 下跑，失败的只剩窗口的固有限制。fork 和 execve 目前还是宿主 fork，窗口随进程复制，所以还不是"多个 guest 进程在一个宿主进程里"。

窗口的固有限制（`tests/linux` 在窗口模式下仍失败的就是这些）：

- 地址空间只有窗口那么大（64 GiB）。要 47 位地址空间高处的程序（smoke 的 `mmap-high-*`，即 Wine 的布局）放不下：提示地址被忽略，`MAP_FIXED_NOREPLACE` 返回 ENOMEM。
- 32 位代码（compat、step 的 32 位部分、escape 的 `far_jmp_compat`）是 SIGILL。
- 访问超出窗口的地址不受限制：落在宿主的其他内存上，或因非规范地址变成 `#GP`（guest 看到 SIGSEGV、SI_KERNEL、地址 0，而不是 MAPERR 和地址）。要真正把访问关在窗口里，得付第 4 节 `prefix32`/掩码的代价，这是隔离的决定，和"能跑"分开做。

下一步，按顺序：

1. `tests/linux` 的 shadow 部分整体在窗口模式下跑，补齐缺口。
2. 进程级的全局变量收进进程对象（`tools/globals.txt` 里标 `process` 的那些）。已做：现在一个也没有。epoll 睡眠中持有的引用归进程的 epoll registry，租约从打开文件描述找到设它的进程，`/dev/fuse` 的打开和 perf 钩子读的闸门归实例视图（`Instance.fuse_devices`、`KernelPerf`），worker 的 `self` 变成 main 建的 `WorkerProcess`（连同它的 vfork 子进程、当前程序、控制线程和恢复中的线程），宿主信号的 watch 线程归每个 guest 进程（`LinuxSignals`）。真正属于宿主进程的改标 `host`：core 自己记的 flock/OFD 锁表（同一宿主进程里的 guest 进程共享打开文件描述，也就该共享锁）、keeper（实例按宿主 pid 认它）、信号处理函数找到 guest 的入口（处理函数不带上下文）。
3. 进程内的 fork（新窗口加拷贝）和 execve（换掉窗口里的程序），一个宿主进程里同时跑多个 guest 进程。
4. arm64 的窗口翻译器（`[x27, wN, uxtw]`），共用上面的契约、提供者和 worker 改动，在 qemu-aarch64 下测。

   现状（第 4 步，线性窗口）：翻译器部分已做（`AArch64TranslateRequest.window`，`arch/aarch64/shadow_emit.c` 的 "Guest windows" 一节），engine 和 macOS worker 的接线见下面的"接进 engine 和 worker"。x27 放窗口基址（沿用 `FN_FIXED_BIAS`，trampoline 本来就装载它）。两种模式：`AARCH64_WINDOW_LINEAR` 加完整的 64 位 guest 地址（任意大小的窗口，和 x86-64 一样），`AARCH64_WINDOW_LINEAR_4G` 只加低 32 位（`[x27, wN, uxtw]`，4 GiB 的窗口自带限制）。单寄存器的 LDR/STR 一律改成寄存器偏移形式：`[Xn]` 不多指令，`[Xn,#imm]`、`[Xn,Xm,ext]`、后变址多 1 条，前变址多 2 条；成对、独占、acquire/release、LSE（原生和 LL/SC 模拟）、LDAPUR、SIMD 结构、DC ZVA 先在 x26 算出宿主地址，多 1–2 条；LDR literal 经 x27 读 guest 地址。写回放在访问之后，访问出错时基址寄存器不变。SP 是宿主地址（契约），基于 SP 的访问和 SP 自己的算术照旧；读 SP 的值减 x27，用 guest 值设 SP 时一条 `add sp, x26, x27`。32 位写 WSP、MTE（STGP 等）、SVE/SME 是 `FN_TRAP_UNSUPPORTED`。不开窗口时输出逐字节不变（`test_digest`）。测试：`tests/arch/aarch64/test_window.c` 查每种形式的指令字；`guest_window.c` 在 qemu-aarch64 的 cortex-a57、neoverse-n1、max 上，每种模式 2000 个随机用例和普通模式逐一比较寄存器、内存和故障，全部一致（qemu 8.2 的 LDAPUR 负偏移有错，用例只取非负偏移）。

   分块窗口的 arm64 形式也已做（`AARCH64_WINDOW_CHUNKED`，`window_shift`）：x27 放 delta 表，访问前 `ubfx` 取块号、从表里读 delta、`add` 到基址上，访问保留自己的偏移；`[Xn]` 多 2 条，带偏移或寄存器偏移多 4 条。读 SP 的值从 delta 表下方的 reverse 表换算（多 5 条）；用 guest 值设 SP、LDR literal、DC ZVA 借一个寄存器（`FN_SCRATCH3`）。查表的地方遇到没有块的地址就出错：设 SP 为这样的值、或在这样的地址上做 store-exclusive，普通模式不出错（后者只是失败），分块窗口当场出错。`guest_window.c` 自己建表，把两段 guest 内存放在各自的宿主落点，和线性窗口一样逐一比较，全部一致。`test_digest` 固定了三种模式的输出。

   接进 engine 和 worker（已做）：
   - **engine**（`engine/shadow/aarch64.{h,c}`）：`AArch64ShadowHost.window` 选窗口，NULL 是普通模式。模式由窗口决定（`aarch64_shadow_window_mode`）：分块窗口是 `AARCH64_WINDOW_CHUNKED`；线性窗口正好 4 GiB 时是 `AARCH64_WINDOW_LINEAR_4G`（访问自带限制在窗口里），其他大小是 `AARCH64_WINDOW_LINEAR`。有窗口时 `fixed_bias`/低 4 GiB 重定向不用（窗口本身就容纳固定地址的程序）。`aarch64_shadow_thread_attach` 给线程设 `window` 和 x27（`fixed_bias`：线性窗口的基址，分块窗口的 delta 表），trampoline 照旧从 `FN_FIXED_BIAS` 装载。SP 在翻译代码里是宿主地址，`aarch64_shadow_save_context`/`load_context`（系统调用、安全点、信号帧、快照恢复都经过它们）换算成 guest 的；worker 设线程 SP 一律用 `aarch64_set_guest_sp`，所以必须先 attach 再设 SP。
   - **故障地址**：worker 的故障处理不再当场发信号，而是 `aarch64_shadow_defer_fault` 记下来，把线程引到异步 trampoline；engine 在安全点（`aarch64_shadow_handle_async_signal`，这时 state 里是这条 guest 指令之前的寄存器）用 `aarch64_shadow_fault_address` 算出 guest 地址，再交给 `AArch64ShadowHost.fault` 发信号，和 x86-64 在安全点重算一样。规则：宿主地址在窗口里（线性窗口的预留、分块窗口某块的落点）就直接换算，得到出错的那个字节；否则（分块窗口没有落点的块，宿主报告的是 `GUEST_WINDOW_NO_CHUNK` 那样的地址或表的保护区）按 guest 指令和 guest 寄存器算出它访问的地址（`arch/aarch64/access_decode.{h,c}`：单寄存器和成对的各种寻址、LDR literal、独占、acquire/release、LSE、LDAPUR、SIMD 结构、DC ZVA）；4 GiB 窗口取出错字节的低 32 位、guest 地址的高 32 位。只有窗口模式走这条路，普通模式的故障路径不变。
   - **没有落点的块的表项从 2^63 改成 2^55**（`GUEST_WINDOW_NO_CHUNK`）：aarch64 的 Linux 用户态开着 TBI（忽略地址最高字节），2^63 + g 的最高字节被忽略后就是宿主地址 g，宿主在那里有内存时访问会成功，读到宿主自己的数据。`engine_window` 在 qemu-aarch64 下实测到了这一点。2^55 在 aarch64 上落在内核的那一半（开不开 TBI 都出错），在 x86-64 上也不规范，所以两种宿主上都必然出错。x86-64 的测试不受影响。
   - **测试**：`tests/arch/aarch64/engine_window.c` 用整个 engine（不是只用翻译器）在 qemu-aarch64 的 cortex-a57、neoverse-n1、max 上跑同一组 guest 程序，guest 地址相同：普通模式（guest 内存就在宿主的同一地址），以及 `core/mm/guest_window.c` 建的三种窗口（64 GiB 线性、4 GiB 线性、16 MiB 块和 2 GiB arena 的分块，高处的一段在 arena 之外、映射时才分配落点），然后逐一比较寄存器（SP 经 `save_context` 和直接换算两条路都比）、guest 内存和故障（信号、guest 地址、出错时的寄存器）。程序有：后变址的循环、在栈上建帧的递归调用、经 guest 内存里的函数表做的间接调用（另一页上的函数读 SP 的值、用栈做 SIMD 成对和结构访问）、用值设 SP 和读 SP、LDR literal、独占/acquire/release/LSE/成对独占、guest 改自己可写的代码（有 IC IVAU 和没有两种，走 engine 的写监视，protect 经窗口换算），以及故障：空洞上的 load、带写回的 pair、SIMD 结构、独占，对代码的 store，和（线性窗口除外）远在窗口之外、分块窗口里没有块的地址。普通模式先拆掉自己的映射，所以窗口模式漏掉换算时访问不会碰巧落到同一地址上。全部一致。
   - **macOS worker**（`worker/darwin_aarch64.c`、`host/darwin/fixed_native.c`，只编译过）：和 Linux x86-64 worker 一样是实验性的、默认关闭的 `ELFRUN_WINDOW`：`linear`（`ELFRUN_WINDOW_SIZE` GiB，默认 64；4 就是 4 GiB 模式），`1` 或 `chunked`（`ELFRUN_WINDOW_ARENA` GiB，默认 64；块 `2^ELFRUN_WINDOW_SHIFT`，默认 30）。不能和 checkpoint 同时开。开了以后 guest 内存由 `core/mm/mm.c` 管（`darwin_guest_memory_managed`，和 checkpoint 预留同一条路，`darwin_checkpoint_memory_space` 返回窗口的 `MmSpace`），loader 的 `darwin_guest_map` 以 guest 地址工作，宿主地址用 `darwin_guest_memory_at` 取；固定地址的程序直接放在它自己的 guest 地址上（不再用低 4 GiB 的 `fixed_bias` 窗口）。分块窗口的表页缺页在信号处理里补（`darwin_window_table_fault`）；故障按上面的延迟路径到安全点，`raise_window_fault` 用 guest 地址按 VMA 归类（macOS 对保护错误报 SIGBUS）后发信号。`msync` 按块分段（`mm_sync`）。`madvise`、`mincore` 在 core/mm 管内存时（窗口和 checkpoint 预留）都走 `mm_advise`/`mm_mincore`：Linux 的规则在 core（`mm_advise_discarding`：哪些 advice 只是建议、`MADV_FREE` 只收私有匿名内存、`MADV_REMOVE` 对私有映射的 EINVAL/EACCES，拒绝在丢弃任何东西之前），两种 darwin `MmHost` 共用一个 `advise`（`host/darwin/guest_advice.c`），按 `guest_window_each_piece` 逐段丢弃：私有匿名内存重新映射成零页，私有文件映射从文件重新映射（宿主为它建的每个私有文件映射留着那个文件，`darwin_advice_mapped`；core 的区域表不记私有映射的文件），共享映射保持内容。macOS 自己的 `MADV_DONTNEED`/`MADV_FREE` 只是建议，不能直接用。没有留下文件的私有文件映射（快照恢复的、core 的 mremap 拷贝过去的）丢弃时保持内容。fork 照旧是宿主 fork，窗口随进程复制。`check_build` 的 B、G 能编译链接，没有在 Mac 上跑过。

## 14. 分块窗口（原型）：guest 看到完整的 47 位地址空间

线性窗口要求宿主为每个 guest 进程预留与其地址空间一样大的一段，在 iOS 上不现实（第 13 节的数字：不加 entitlement 时可用地址空间只有几 GiB）。分块窗口把 guest 地址空间切成 2^k 字节的块，每块有自己的 delta（宿主地址 = guest 地址 + delta），只有 guest 用到的块才占宿主地址空间。线性窗口是所有 delta 相同的特例，契约、core、引擎、worker 共用一套（`arch/window.h`）。

- **表**：GS 指向 delta 表；它下方是 reverse 表（宿主块 → guest - 宿主），guest 的 RSP 从这里换算。没有宿主落点的块都指向一个会出错的 slot，所以越界访问一定出错，不会落到宿主别的内存上，这也补上了线性窗口的隔离缺口。
- **翻译**（x86-64）：`lea` 算出 guest 地址，`rorx` 和 32 位 `mov` 取块号，查表取 delta，再把 delta 加进原指令（没有 index 的操作数把 delta 当 index，只借一个寄存器）。这些指令都不改标志位。
- **宿主提供者**：arena（内核自动放置的区域，默认 64 GiB）一开始就整段放好，各块 delta 相同。arena 之外的块在 guest 第一次映射时才分配落点，尽量与前一块用同一 delta，让一个映射在宿主上保持连续；一段落点之后的那一块也用同一 delta，这样映射末尾（栈顶）的换算和最后一个字节一致。core 的拷贝按“宿主上连续的段”分段进行。
- **故障**：宿主报告的地址可能在故障 slot 或表的保护区里，引擎在安全点按 guest 指令和寄存器重算出 guest 地址。

结果：smoke 全部通过，包括线性窗口放不下的 47 位高地址映射。用 128 MiB 块、1 GiB arena 的非恒等布局也全部通过。`tests/linux` 的 shadow 部分只剩 32 位代码相关的失败。`test_window` 在两种模式下各跑 12 万条随机指令，都与普通模式一致。

性能（x86-64，4 核虚拟机，每项取 3 轮最小值，ms）：

| 用例 | 原生 | 普通 | 线性窗口 | 分块窗口 | 线性/普通 | 分块/普通 |
| --- | --- | --- | --- | --- | --- | --- |
| qsort | 268.5 | 325.1 | 301.7 | 476.2 | −7% | +46% |
| 链表追逐 | 1388.6 | 1351.9 | 1219.8 | 1359.4 | −10% | +1% |
| 哈希表 | 100.5 | 100.8 | 92.2 | 102.7 | −9% | +2% |
| memcpy | 59.7 | 63.3 | 60.5 | 59.1 | −4% | −7% |
| 字节读写 | 194.6 | 172.2 | 166.9 | 227.5 | −3% | +32% |
| cpu.dispatch | 140.5 | 274.4 | 220.4 | 332.2 | −20% | +21% |
| cpu.interp | 149.6 | 228.1 | 183.9 | 247.3 | −19% | +8% |
| cpu.py-calls | 7.9 | 12.3 | 13.8 | 35.7 | +12% | +190% |
| cpu.py-dicts | 86.0 | 92.6 | 126.0 | 202.5 | +36% | +119% |
| gcc -O2 -c | 83.1 | 658.0 | 611.7 | 811.1 | −7% | +23% |

线性窗口与普通模式持平，差异在噪声内。分块窗口的代价集中在访存密集的代码上，CPython 最重：它约四分之一的指令访问内存。x86 上的主要开销是没有空闲寄存器，每次访问都要把借用的寄存器存下来再恢复，查表的加载又压在地址的依赖链上。arm64 没有这个问题（x26–x28 已经虚拟化）：每次访问只多一条 `ubfx`、一次表加载和一条 `add`。

下一步：

1. **按进程分两档，在翻译时决定**：进程只用 arena 时 delta 全部相同，翻译成线性窗口的 `gs:` 代码，与普通模式一样快；进程第一次映射到 arena 之外时，丢掉它的翻译、在安全点把各线程的 GS 换成 delta 表，之后按分块翻译。两档的 RSP 都是宿主地址，而且相同，不需要换算。
2. **x86 的借用寄存器**：在块内做活跃性分析，借用之后会被整体写掉的寄存器，就不必保存和恢复；或者像第 4.2 节的 `reg` 变体那样保留一个寄存器。
3. **小块的表成本（已做）**：建表和分配落点是与宿主无关的通用模块（`core/mm/guest_window.{h,c}`），宿主只提供几个原语（`GuestWindowHost`）。没有落点的块，表项是 2^55（宿主地址在 x86-64 上不规范，在 aarch64 上落在内核那一半，开着 TBI 也一样，访问必然出错；原来的 2^63 在开 TBI 的 aarch64 宿主上会访问到宿主自己的内存，见第 13 节）。表按页懒建：翻译出的代码读到还没建的页会出错，宿主就把整页在别处建好、原子换入，再重试。16 MiB 块的表原来要 128 MiB，现在比 1 GiB 块只多约 64 KiB；2 MiB 块也能用。落点按组预留（Linux 每次 64 GiB），这样 arena 外相邻的映射在宿主上也连续。
4. **arm64 翻译器（已做，engine 也已接上）**：同一张表、同一个提供者，翻译成 `ubfx`/`ldr`/`add`（第 13 节）。engine 在 qemu-aarch64 下测过（`engine_window`）；macOS worker 只编译过，还没有在 Mac 上跑，也还没有性能数字。

## 15. Windows 上的窗口（实验性，`ELFRUN_WINDOW`）

两个 Windows worker 都能把进程的内存放进窗口，开关和语义与 Linux、macOS 一样，默认关闭。launcher 给 worker 的环境是空的，所以由 launcher 读 `ELFRUN_WINDOW`（以及 `_SIZE`、`_ARENA`、`_SHIFT`），作为 `WindowsWorkerOptions.window`（`linear:SIZE`、`chunked:ARENA:SHIFT`）交给 worker；fork 子进程从 `ForkProcess.window` 照样开窗口。命令行没有新选项。

### 15.1 内存提供者（`host/win32/window_memory.{h,c}`，两个 worker 共用）

- `GuestWindowHost` 的原语都在占位符上：整个窗口（线性窗口的大小，分块窗口的 arena 和每次 64 GiB 的落点组）一次用 `VirtualAlloc2(MEM_RESERVE | MEM_RESERVE_PLACEHOLDER)` 预留，对齐靠先多预留、再拆掉头尾。分块窗口的表页按视图的粒度（64 KiB）懒建：一个 section 先在别处映射、填满 `GUEST_WINDOW_NO_CHUNK`，再用 `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` 一次换掉表里那一页的占位符，别的线程看到的要么是会出错的占位符，要么是整页。
- guest 的映射仍由 `host/win32/memory.c` 管，没有再写一份：窗口模式下它的函数一律用 guest 地址，Win32 调用前换算成宿主地址（`host_of`），`next_run` 在窗口片段的边界处截断（块至少 2 MiB，一个粒度不会跨片段）。没有窗口时，“空闲地址空间”在窗口里就是窗口的占位符：私有映射的粒度用 `MEM_REPLACE_PLACEHOLDER` 换成 guest 的预留，共享映射的粒度合并成一个占位符再由视图替换；guest 交还的变回占位符（`MEM_PRESERVE_PLACEHOLDER`，大小必须写明，0 不行），能合并的和相邻占位符合并（同一次预留里的才能合并，跨预留的 wine 拒绝，不影响正确性）。`VirtualQuery` 分不出占位符和预留，所以由映像和 loader 的两张表说哪些是 guest 的。
- loader 的内存（栈、vDSO，`windows_guest_alloc`）放在窗口的 arena 里，位置由 core 的 `mm_place_in` 按窗口布局算；fork 子进程在父进程的 guest 地址上重新预留并填内容（`windows_reserve_at`、`windows_copy_to_guest`）。execve 在旧映像旁边建新映像时，loader 不复用自己已有的预留（新 vDSO 曾落进旧 vDSO 的预留，跟着旧映像一起被释放）。
- 测试：`tests/windows/test_window_{linear,chunked}.c` 在 wine 9.0 下通过（arena 内放置、mprotect、打洞、固定地址、共享视图、mremap、arena 外的块、loader 内存，以及 guest 交还的地址空间始终不是空闲的）。

### 15.2 Windows ARM64（`worker/win32_aarch64.c`，只编译链接过）

和 macOS AArch64 worker 一样：`AArch64ShadowHost.window` 决定翻译模式，x27 放窗口基址或 delta 表，线程 attach 之后才用 `aarch64_set_guest_sp` 设 SP；向量化异常处理补表页、把写监视的宿主地址换成 guest 地址，翻译代码的其他访问错误用 `aarch64_shadow_defer_fault` 留到安全点（x28 是线程状态），由 `raise_window_fault` 按 guest 地址归类为 `SEGV_MAPERR`/`SEGV_ACCERR`。这台机器上没有 Windows ARM64，check D 只能编译链接。

### 15.3 Windows x64：TEB 槽变体（`X86_WINDOW_SLOT`）

GS 是 TEB，没有设置 FS 基址的 API，所以 Linux 的 `gs:` 前缀用不了。第 4.2 节测过的 `reg`（保留 r15）的原型分支已经不在了；这次实现并测量的是 TEB 槽变体：窗口基址放在 TEB 的一个 TLS 槽里（`TlsAlloc` 的前 64 个槽在 `gs:[0x1480 + 8 * index]`），每个跑 guest 代码的线程先 `TlsSetValue`。翻译代码照旧经 GS 找线程状态（普通的 trampoline），内存操作数走分块窗口的那条路：借一个寄存器，delta 是一次 `mov r, gs:[slot]`（不查表，块号是空操作，reverse 是 `-base`）。由 `X86TranslateRequest.window_slot`/`X86ShadowHost.window_slot` 按宿主选择；Linux 的 GS 变体和普通模式的输出逐字节不变（`test_digest`）；`test_window` 的全部用例和 5000 条随机指令在槽模式下都与普通模式一致。共享翻译的指纹带上 `window_slot`，所以不同变体的翻译不会互相复用。分块窗口在 x64 Windows 上还没有：查表需要表基址和块号两个寄存器，现在拒绝（“a chunked guest window has no x86-64 variant on Windows yet”）。

wine 9.0 下 `ELFRUN_WINDOW=linear`：smoke 279 项通过，失败的是已知的 5 项加上线性窗口固有的 `mmap-high-hint`、`mmap-high-noreplace`；dlopen、statwalk、isa、timers、xstate、fuse、unix、shm、spawn、cred、scope、两种 overlay 都通过；escape 除 `far_jmp_compat`（窗口里 32 位代码是 SIGILL）外都通过。fork、vfork+exec、execve、管道都能用（fork 仍是新宿主进程，窗口随子进程重建）。

### 15.4 测量（交错，`taskset -c 2`，7 轮中位数）

机器：Intel Xeon @ 2.10 GHz，4 核虚拟机，和其他任务共用；wine 9.0。程序：`membench`（qsort、链表追逐、哈希表、memcpy、字节读写，静态 musl），`tests/perf/calls.c`（静态 musl），宿主的 python3.12 跑 `tests/perf/pyloop.py`（glibc，动态链接），`gcc -O2 -c tests/perf/calls.c`。单位 ms。

Windows x64 worker（wine 下），普通模式对 TEB 槽线性窗口：

| 用例 | 普通 | 槽窗口 | 槽/普通 |
| --- | ---: | ---: | ---: |
| qsort | 252.4 | 478.3 | +90% |
| 链表追逐 | 989.4 | 1025.3 | +4% |
| 哈希表 | 119.0 | 122.7 | +3% |
| memcpy | 64.3 | 96.3 | +50% |
| 字节读写 | 196.0 | 278.3 | +42% |
| cpu.fib | 32.1 | 30.9 | −4% |
| cpu.dispatch | 264.0 | 275.3 | +4% |
| cpu.interp | 210.9 | 285.1 | +35% |
| cpu.unwind | 78.4 | 100.8 | +29% |
| cpu.py-calls | 11.7 | 30.0 | +156% |
| cpu.py-dicts | 109.2 | 245.9 | +125% |

`gcc -O2 -c` 在 Windows worker 下两种模式都是 cc1 段错误（普通模式也一样，和窗口无关），没有数字。变异系数 0.08–0.32。

同一台机器上 Linux x86-64 worker 的参照（原生运行，普通模式对 GS 线性窗口）：

| 用例 | 原生 | 普通 | GS 窗口 | GS/普通 |
| --- | ---: | ---: | ---: | ---: |
| qsort | 209.0 | 236.4 | 332.1 | +41% |
| 链表追逐 | 846.6 | 804.3 | 889.6 | +11% |
| 哈希表 | 106.2 | 110.1 | 112.0 | +2% |
| memcpy | 58.3 | 61.0 | 67.2 | +10% |
| 字节读写 | 181.8 | 187.6 | 197.0 | +5% |
| cpu.fib | 25.6 | 36.0 | 64.5 | +79% |
| cpu.dispatch | 156.7 | 239.6 | 302.3 | +26% |
| cpu.interp | 161.7 | 198.9 | 186.7 | −6% |
| cpu.unwind | 62.6 | 87.9 | 168.3 | +92% |
| cpu.py-calls | 6.6 | 9.1 | 13.9 | +53% |
| cpu.py-dicts | 66.0 | 96.5 | 136.3 | +41% |
| gcc -O2 -c | 78.0 | 347.5 | 372.8 | +7% |

变异系数 0.05–0.37（gcc 最大）。这一轮里 GS 变体比第 14 节（另一台机器，取最小值）贵：fib、unwind 几乎全是 push/pop/call/ret，第 6.2 节已经看到它们在 `prefix` 下 +6–9%，这里非零的 GS 基址把每次 push/pop 的加载链拉长（第 6.4 节的约 1 个周期）。

### 15.5 结论

- TEB 槽变体在访存密集的代码上贵：CPython +125–156%，qsort +90%，和 Linux 上的分块窗口同一量级（第 14 节，`cpu.py-calls` +190%）。原因相同：每次访问借一个寄存器，要存、取、再取 TEB 槽，三次额外的内存访问压在依赖链上。
- 第 4.2 节的 `reg`（保留 r15）在 CPython 上是 +20–22%、`cpu.interp` +41%，`[base+disp]` 不多指令。即使考虑到测量条件不同（另一台机器、基址为 0），差距也远大于噪声。**所以 x64 Windows 上更便宜的是 `reg`，TEB 槽不是赢家。** 槽变体留下来作为能跑的实现（正确性、迁移、内存提供者都由它验证过），不是性能上的选择。
- 下一步，按顺序：(1) 在 x64 上实现 `reg` 变体（r15 保留，改名表，`X86_WINDOW_REG`），与槽变体在 wine 下交错对比，再决定默认；(2) 槽变体的便宜改进：块内活跃性分析，借用的寄存器在后面被整体写掉时不存不取（第 14 节第 2 项），对槽和分块窗口都有用；(3) x64 Windows 的分块窗口（槽里放表基址，需要第二个借用寄存器）。
- 第 12 节的建议不变：Windows 的进程创建先靠 20 的推测和 worker 池；窗口在 Windows x64 上的每条指令税目前高于第 0 节的估计。

### 15.6 快照跨模式、跨宿主

快照只记 guest 状态（寄存器经 `GuestContext` 换成 guest 形式，内存按 guest 地址），所以窗口变体不进快照。`tests/migrate/run.sh`（check M）加了矩阵：Linux worker 的普通、线性（GS）、分块三种模式拍的快照在 Windows x64 worker 的普通、线性（槽）两种模式里恢复，Windows 的两种模式拍的在 Linux 的三种模式和 Windows 的另一种模式里恢复，计数从停下的地方接着走。不带窗口拍的快照，映射在 arena 的地址上（16–80 TiB），放不进 64 GiB 的线性窗口：恢复被拒绝，消息是 “a mapping of the snapshot lies outside the guest's window”，矩阵检查这条消息。wine 9.0 下 13 个格子全部通过：

| 拍快照 → 恢复 | 结果 |
| --- | --- |
| Linux 普通 → Windows 普通 / Windows 线性 | 接着走 / 拒绝（窗口外） |
| Linux 线性（GS）→ Windows 普通 / Windows 线性（槽） | 接着走 / 接着走 |
| Linux 分块 → Windows 普通 / Windows 线性 | 接着走 / 接着走 |
| Windows 普通 → Linux 普通 / 线性 / 分块 | 接着走 / 拒绝 / 接着走 |
| Windows 普通 → Windows 线性 | 拒绝 |
| Windows 线性（槽）→ Linux 普通 / 线性 / 分块 | 接着走 / 接着走 / 接着走 |
| Windows 线性 → Windows 普通 | 接着走 |

Linux 内部三种模式之间的矩阵在 `tests/linux/run.sh`（`shadow-snapshot-window-*`）。Windows x64 没有分块窗口，所以没有“恢复进 Windows 分块”这一列。
