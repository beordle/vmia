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

上面是原型（已删）的做法和数字。`reg` 后来在 `arch/x86_64/window.c` 里重新实现为 `X86_WINDOW_REG`，是 Windows x64 窗口的默认变体，做法和测量见第 16.8 节。与原型的差别：guest 的 r15 和借来寄存器的暂存都在线程块的窗口字里（Windows 是 TEB 的 TLS 槽），不在栈上；`[base+index*s+disp]` 不再用目的寄存器作临时寄存器（那样故障时目的寄存器的原值已经没了，违反 `arch/window.h` 的“故障属于 guest 指令”），而是在指令不再别处用到 base 时把 base 就地换成宿主地址、事后 `not r15; lea base,[base+r15+1]; not r15` 换回，否则暂存一个寄存器；只读或只写 r15 的常见指令直接以它的窗口字为操作数（`mov rax, r15` 变成 `mov rax, gs:[字]`），不必换名。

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

上面"每次宿主调用一次 VM exit"的估算假设 core 留在 VM 外。core 应在 VM 里：

- **guest 在 ring 3（EL0），core 在 ring 0（EL1）。** syscall 由硬件在 VM 内从 ring 3 切到 ring 0（x86 的 `LSTAR`，aarch64 的异常向量），缺页也由 core 管的 guest 页表在 VM 内处理，都不产生 VM exit。guest 页不带 supervisor 权限位，碰不到 core 的内存。
- **同址映射，同一份 core 代码。** 把 worker 自己的映像和数据按原地址映射进 VM（KVM 的 user memory region、HVF 的 `hv_vm_map`、WHP 的 `WHvMapGpaRange` 都能映射宿主进程内存），core 在 VM 内外看到同一份内存，不需要为 VM 另编一个版本。宿主收到退出后在同一块内存上执行请求，不拷贝。不依赖 KVM 特有的"信号处理函数里切入 VM"。
- **只有宿主原语才退出。** 退出点就是 core 和宿主之间已有的薄接口（`HostThread`、宿主文件、socket、`KernelBlockHooks`）；`getpid`、futex 快路径、内存管理、tmpfs、管道留在 VM 内。
- **批量化，按普通虚拟机的 virtio 方式。** 宿主请求经共享内存环形队列提交，一次退出处理一批，不是一次调用一次退出；前提是阻塞的宿主调用能异步提交（io_uring、IOCP、kqueue 或线程池，即第 11.2 节 `HostThread.host_call` 的改造）。guest 内存大块、预先映射；宿主文件的 `MAP_SHARED` 是唯一需要按需改 EPT/stage-2 的地方，要粗粒度。嵌套虚拟化下单次退出贵约一个数量级，改 EPT 更贵（外层要影子一份）。批量和粗粒度映射正是让嵌套下也不至于崩的手段。
- **线程 1:1。** 一个 guest 线程一个 vCPU 一个宿主线程，今天的 kick 变成给 vCPU 打中断。HVF 的 vCPU 绑定创建它的线程、数量有上限，WHP 要用户启用可选功能，各自要验证。

### 10.3 约束：CPU 模型和时间与影子引擎一致

快照要在两种底座之间、Linux 和 Windows 之间（同一架构）互相还原，所以 guest 看到的硬件由引擎强制，不透传宿主：

- **CPUID** 由 VMM 按 `abi/cpu_model.h`、`abi/isa_policy.h` 给出；**XCR0** 掩掉基线以外的状态（AVX、AVX-512 等），guest 不问 CPUID 直接用也会 #UD；**TSC** 用硬件偏移和缩放，与影子引擎 `insn_policy` 的 `rdtsc=emulate` 同一语义；`rdrand`/`rdseed` 按策略可设成退出。
- 影子引擎已由翻译器管住这些指令（`arch/x86_64/insn_policy.c` 的 run、emulate、forbid），两种底座由同一份配置驱动。

### 10.4 不做：原生执行加截获 syscall

Linux 上可以让 guest 原生运行、用 Syscall User Dispatch 或 seccomp 截获 syscall，零翻译开销。**不做**，因为它管不住 guest 看到的硬件：ifunc、JIT 按宿主 CPU 选了 AVX-512 之类的代码路径，写进了内存，快照换到没有这些特性的机器上就 SIGILL；`rdtsc` 读宿主 TSC，还原后时间跳变。只靠"同一个二进制、同构机群、还原时检查 CPU 特性集"规避，满足不了跨宿主、跨异构 CPU 的还原。macOS 和 Windows ARM64 上这条路本来也不通：没有 seccomp 一类机制，guest 的 `svc` 直接进宿主内核，宿主还保留 x18（Darwin 随时改写，Windows 放 TEB），Linux 代码把它当普通寄存器用。所以那两个宿主上接近原生速度只有 HVF、WHP，加速器在那里的价值反而更大。

| 宿主 | 底座 |
| --- | --- |
| 所有宿主（默认） | 影子引擎 |
| 有 KVM、HVF 或 WHP | hypervisor 加速器：core 在 VM 里，CPU 模型同影子引擎 |
| ~~Linux 原生截获 syscall~~ | 不做：破坏跨宿主快照 |

第一步仍是第 12 节第 4 项：在有 `/dev/kvm` 的物理机上测 VM exit 往返和 ring 切换，再测 `sys.getpid`、`io.walk`、`cpu.*`。

### 10.5 评估过、不做：用 Darwin 内核作 guest 内核

要跑 macOS 的用户态程序，内核只能是真正的 XNU：它会顶替 `core/`，与 10.1 节"core 是唯一的语义实现"相冲突，所以不进路线图。记下评估的结果：不用虚拟化时，内核代码也由 arm64 影子引擎执行，内核的高地址经 x27 加一个固定偏移（每次访存多一条 `add`），每个进程一个窗口，"物理内存"是 memfd，按 `MAP_FIXED` 映射进窗口；估计 2–3 千行重定基加 3–5 千行宿主原语，缺页最可能是瓶颈，只适用于 arm64 宿主。内核不独占 CPU 时，锁超时、IPI 应答超时和时基（用户态写死 24 MHz）都要放宽或接管。x86 版要模拟整台 PC 加影子页表，而 Intel 版 macOS 已是最后一版。macOS 的许可只允许在 Apple 硬件上运行，真要做需要项目负责人决定。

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
| Windows x64 | (a) 加 20 的推测和 worker 池；(c) WHP 可选；(b) 实验性：线性窗口（`X86_WINDOW_SLOT`，`--debug window=linear`），没有分块窗口 | (a) | 没有空闲的段寄存器：`reg` +20–41%，`regmask` 到 +60%（解释器，第 6 节）；已实现的 TEB 槽变体 `cpu.py-calls` +156%（第 16 节） |
| Windows ARM64 | (a) 加 20；(b) 实验性：线性、4 GiB、分块窗口都接上了（`--debug window`），只编译链接过 | (a) | `[x27, w26, uxtw]` 每次访问 0–1 条额外指令，x26–x28 已经保留 |

顺序：

1. **修线程创建**（第 11.1 节）：`proc.thread` 从约 250–390 µs 降到约 24–51 µs。
2. **地址空间作为接口**（第 2.3 节）：engine 状态每个地址空间一份；`HostProc` 里"结束进程"和信号路由按地址空间；fork 和推测的能力挂在地址空间提供者上；`GuestMemory` 的偏移翻译推广成每个地址空间一个基址。只改到 (c) 能插进来为止，系统调用逻辑不动。
3. **Windows 的推测式 fork 加 worker 池**（20-speculative-fork）。
4. **KVM 提供者的原型**（Linux，有 `/dev/kvm` 的机器）：先测 VM exit 往返和 `sys.getpid`、`io.walk`、`cpu.*`，再决定 WHP 和 HVF。
5. **窗口 (b)**：只有在 3 做完后 Windows 的进程创建仍然主导、而且 (c) 不可用时才考虑，先 ARM64。
6. **M:N**：第 11.2 节的数字出现时再做。

决定性的数字：Windows x64 只能用寄存器变体，`cpu.interp` +41%、`cpu.py-calls` +20%（`reg`）到 +60%（`regmask`），两轮测量一致；能用段前缀的 Linux 不需要窗口；Windows 上要省的 26–70 ms 每次 fork，20 加 worker 池能在不加每条指令代价的情况下拿到大部分。

## 13. 实现现状：Linux x86-64 上的窗口实验（`--debug window`）

打开方式是调试开关 `vmia run --debug window=linear[:GIB]|chunked[:ARENA_GIB[:SHIFT]]` 和 `--debug window-fork=host|inprocess`（起初是 `ELFRUN_WINDOW`、`ELFRUN_WINDOW_SIZE`、`ELFRUN_WINDOW_ARENA`、`ELFRUN_WINDOW_SHIFT`、`ELFRUN_WINDOW_FORK` 几个环境变量，按 [31-cli.md](31-cli.md) 收成了开关；现在每个宿主都是这两个开关，见第 16 节开头的"开关"）。`linear` 是第 13 节的线性窗口，可以给大小（GiB，4 的倍数，默认 64；AArch64 上 4 是 4 GiB 模式）；`chunked` 是第 14 节的分块窗口，可以给 arena 的大小（GiB，默认 64）和块大小（2 的幂，21 到 40，默认 30）。两种都能跑 Alpine 的 musl busybox 和 glibc 的程序。

目标变了：单进程最终是为 iOS arm64（不能 fork、不能建进程）准备的。浏览器和其他 wasm 运行时是另一个提供者（每个进程一块 wasm 内存，默认恒等映射，需要时升档为本节的分块窗口），见 [34-wasm.md](34-wasm.md)。先在 Linux x86-64 上把窗口这条路走通，验证的东西（契约、内存提供者、引擎边界、worker 的指针换算）大部分和架构无关，arm64 只换翻译器那一层。实现是实验性的、默认关闭，普通模式的翻译输出逐字节不变（`tests/arch/x86_64/test_digest.c`）。

两个架构共用的部分：

- **契约**（`arch/window.h`）：guest 地址 g 在宿主 `base + g`，`base` 按 4 GiB 对齐。guest 能看见的指针都是 guest 地址，唯一的例外是翻译代码运行时的栈指针寄存器，它放宿主地址。引擎在 `GuestContext` 边界换算（x86-64：`X86ThreadState.rsp_bias`，`x86_guest_rsp`/`x86_set_guest_rsp`；aarch64：`AArch64ThreadState.window`，`aarch64_guest_sp`/`aarch64_set_guest_sp`，`aarch64_shadow_save_context`/`aarch64_shadow_load_context` 经它们）。
- **内存提供者**（`host/linux/window_memory.c`；macOS 是 `host/darwin/window_memory.c`，预留用 `mach_vm_map`，表页换入用带 `VM_FLAGS_OVERWRITE` 的 `mach_vm_remap`）：一次预留整个窗口（`PROT_NONE`、`MAP_NORESERVE`），guest 的映射用 `MAP_FIXED` 放进去，解除映射时重新预留。建表和落点是两边共用的 `core/mm/guest_window.{h,c}`，宿主只给 `GuestWindowHost` 的几个原语。`GuestMemory` 的固定区间覆盖整个窗口，`guest_memory_data` 就是 `base + g`。
- **worker**：交给宿主内核的 guest 指针（futex、nanosleep、getrandom 等直通调用）在一处换成宿主地址；线程的 `clear_child_tid` 等记录一律存 guest 地址，用的时候才换算。

x86-64 的翻译器（`arch/x86_64/window.c`）：GS 基址是窗口基址，guest 的内存操作数加 `gs:`；RIP 相对的变成绝对 disp32，超出 disp32 的经寄存器（`X86_WINDOW_FAR`）。RSP 当值读写时用 `rdgsbase`、`not`、`lea` 换算，不动标志位；同一条指令的内存操作数是超出 disp32 的 RIP 相对地址时（musl 的动态链接器把栈指针存进全局变量：`mov [rip+X], rsp`，库装在 64 GiB 附近），借来存放 `~base` 的寄存器先当地址用，再换回 `~base`。RSP 对自己的 64 位算术（`add/sub/and rsp`、`lea rsp,[rsp+index+disp]`）直接在宿主地址上做；更窄的形式（`add esp,8`、`lea esp,[rsp+8]`、`lea rsp,[esp+8]`）会截掉宿主地址的高位，改为在借用寄存器里对 guest 的 RSP 做，再设回 RSP。（原来 `lea rsp,[rsp+disp]` 走了"用值设 RSP"的路：借用寄存器装 guest 的 RSP，但 LEA 的基址仍是宿主的 RSP，结果是宿主地址又加了一次基址，栈指针落到窗口外，bash 直接 exec python3 时 SIGBUS。）线程状态改经 FS 的 initial-exec TLS 找（`x86_window_state_offset`）。32 位代码、带 `67` 的串指令和 16 位 `ENTER` 仍然是 SIGILL。

**故障的精确性**（契约见 `arch/window.h` 的"Faults are the guest instruction's"）。窗口里的故障要像普通模式一样是 guest 指令自己的：guest 的信号处理函数运行，看到这条指令开始时的寄存器。引擎只有一种机制，即翻译附带的故障修复记录（`X86FaultFixup`）：它说明译文中某处被借走的 guest 寄存器在哪、怎么还原，只在故障时重新翻译那个块才生成，平时不占翻译代码一个字节。两种架构各按自己的条件做到最便宜：

- **arm64（iOS 用的那一个）**：窗口翻译器和引擎接线已在 `claude/stress-sweep` 分支上做完（还没进 main；那里的本节第 4 步有详细说明）。普通访存只用引擎自己的 x26、x27，基址的写回放在访问之后，所以不用登记，运行时零开销；故障推迟到安全点，按 guest 指令和寄存器重算 guest 地址（`aarch64_shadow_fault_address`）。例外是从值设 SP、LDR literal、DC ZVA：它们查表时借一个 guest 寄存器（存进线程状态的 `FN_SCRATCH3`），没有登记；查表只在表的保护区（地址超过 47 位）出故障，那时被借的寄存器不会还原。这和下面 x86-64 的"尚缺"是同一个角落。
- **x86-64**：没有空闲寄存器，只能借 guest 的，所以在借着寄存器时的每次访存前登记一条记录（`window.c` 的 `Held`；还原方式：从栈槽读回，槽和 reg 变体从窗口字读回（第 16.8 节）；"减去另一个寄存器"，把换成宿主地址的 RDI、RSI、RBX 换回来；"从另一个寄存器复制"，`leave` 的 RSP）。不用"先探测再访存"：写操作探测不了（要写回原值，和别的线程的写有竞争），`rep` 串指令可能在中途才出故障。

x86-64 的现状：RSP 当值带内存操作数（含远 RIP 相对）、`push rsp`/`pop rsp`、串指令（`rep` 中途的进度照实保留）、`enter`、`leave`，以及 chunked 的 `xlat`、`maskmov`、`mov moffs` 都已登记；chunked 窗口里这些没有 ModRM 的指令，故障地址由引擎按还原后的寄存器反推（`engine/shadow/x86_64.c` 的 `implicit_operand_address`）。`tests/linux/window_fault.c` 在原生、普通模式和各种窗口下逐行比较 guest 处理函数看到的信号、地址和寄存器；它还按 static PIE 构建一份，worker 把它放在 2 GiB 以上，RSP 与 RIP 相对操作数的用例就走超出 disp32 的路径。`maskmovdqu` 的故障地址只比较到 16 字节：报告其中哪个字节是 CPU 自己的（这台机器上，未映射页开头 16 字节报第 9 个，与掩码无关），而 chunked 的访存以不带地址的 `#GP` 出故障，只能按寄存器给出。

唯一要多花指令的是 `leave`：它在读 `[rbp]` 之前已经改掉 RSP，旧 RSP 要留在 r11 里（多一次存、一次复制、一次读）。有窗口字的槽和 reg 变体（第 16.8 节）反过来：先在 RSP 还是 guest 的时候把 `[rbp]` 读进 r11（r11 的原值在窗口字里），再设 RSP 和 RBP，故障时只需还原 r11。代价（4 核虚拟机，每次调用都以 `leave` 返回的微基准，3 亿次，交替 5 轮）：线性窗口 1649.7/1723.0 ms 到 1712.1/1745.5 ms（最小/中位，+1–4%），分块窗口在噪声内（1938.3/1978.7 到 1896.8/1948.7），原生 189.5/210.6。只读探测至少也要一次读加一次写，不会更便宜，所以 `leave` 也用登记。

尚缺（两种架构共有）：分块窗口里查表的地址超出 47 位时（x86-64 的 `mov rsp, r`；aarch64 的设 SP、DC ZVA），表的保护区当场出故障：x86-64 结束进程，aarch64 的被借寄存器不还原；CPU 要到第一次用这个栈、或真正访存时才出故障。打算的修法：保护区不再固定出错，而是和表页一样按需建、整页填"没有块"的值（`GUEST_WINDOW_NO_CHUNK`），查表就不出故障，故障留到真正的访存，那里两种架构都已精确，借寄存器的那几处也不再需要登记。这要改 `core/mm/guest_window.c` 和各宿主的表页故障处理，`claude/stress-sweep` 正在改这一块（`GUEST_WINDOW_NO_CHUNK` 改成 2^55），等它进 main 后为两种架构一起做。

现在能在窗口里跑的：静态和动态链接的程序（glibc 的 stdio、ld.so 的惰性绑定）、bash（管道、子 shell、后台任务）、python3。`tests/linux` 的 shadow 部分整体在分块窗口（当时的 `ELFRUN_WINDOW=1`，今天的 `--debug window=chunked`）下跑，失败的只剩窗口的固有限制。fork 和 vfork 子进程的 execve 在窗口模式下留在同一个宿主进程里（第 15 节）：一个宿主进程里同时跑多个 guest 进程。`--debug window-fork=host` 还用宿主 fork，用来对比。

窗口的固有限制（`tests/linux` 在窗口模式下仍失败的就是这些）：

- 地址空间只有窗口那么大（64 GiB）。要 47 位地址空间高处的程序（smoke 的 `mmap-high-*`，即 Wine 的布局）放不下：提示地址被忽略，`MAP_FIXED_NOREPLACE` 返回 ENOMEM。
- 32 位代码（compat、step 的 32 位部分、escape 的 `far_jmp_compat`）是 SIGILL。
- 访问超出窗口的地址不受限制：落在宿主的其他内存上，或因非规范地址变成 `#GP`（guest 看到 SIGSEGV、SI_KERNEL、地址 0，而不是 MAPERR 和地址）。要真正把访问关在窗口里，得付第 4 节 `prefix32`/掩码的代价，这是隔离的决定，和"能跑"分开做。

下一步，按顺序：

1. `tests/linux` 的 shadow 部分整体在窗口模式下跑，补齐缺口。
2. 进程级的全局变量收进进程对象（`tools/globals.txt` 里标 `process` 的那些）。已做：现在一个也没有。epoll 睡眠中持有的引用归进程的 epoll registry，租约从打开文件描述找到设它的进程，`/dev/fuse` 的打开和 perf 钩子读的闸门归实例视图（`Instance.fuse_devices`、`KernelPerf`），worker 的 `self` 变成 main 建的 `WorkerProcess`（连同它的 vfork 子进程、当前程序、控制线程和恢复中的线程），宿主信号的 watch 线程归每个 guest 进程（`LinuxSignals`）。真正属于宿主进程的改标 `host`：core 自己记的 flock/OFD 锁表（同一宿主进程里的 guest 进程共享打开文件描述，也就该共享锁）、keeper（实例按宿主 pid 认它）、信号处理函数找到 guest 的入口（处理函数不带上下文）。
3. 进程内的 fork（新窗口加拷贝）和 execve（换掉窗口里的程序），一个宿主进程里同时跑多个 guest 进程。已做，见第 15 节（设计、现状和测量）。
4. arm64 的窗口翻译器（`[x27, wN, uxtw]`），共用上面的契约、提供者和 worker 改动，在 qemu-aarch64 下测。

   现状（第 4 步，线性窗口）：翻译器部分已做（`AArch64TranslateRequest.window`，`arch/aarch64/shadow_emit.c` 的 "Guest windows" 一节），engine 和 macOS worker 的接线见下面的"接进 engine 和 worker"。x27 放窗口基址（沿用 `FN_FIXED_BIAS`，trampoline 本来就装载它）。两种模式：`AARCH64_WINDOW_LINEAR` 加完整的 64 位 guest 地址（任意大小的窗口，和 x86-64 一样），`AARCH64_WINDOW_LINEAR_4G` 只加低 32 位（`[x27, wN, uxtw]`，4 GiB 的窗口自带限制）。单寄存器的 LDR/STR 一律改成寄存器偏移形式：`[Xn]` 不多指令，`[Xn,#imm]`、`[Xn,Xm,ext]`、后变址多 1 条，前变址多 2 条；成对、独占、acquire/release、LSE（原生和 LL/SC 模拟）、LDAPUR、SIMD 结构、DC ZVA 先在 x26 算出宿主地址，多 1–2 条；LDR literal 经 x27 读 guest 地址。写回放在访问之后，访问出错时基址寄存器不变。SP 是宿主地址（契约），基于 SP 的访问和 SP 自己的算术照旧；读 SP 的值减 x27，用 guest 值设 SP 时一条 `add sp, x26, x27`。32 位写 WSP、MTE（STGP 等）、SVE/SME 是 `FN_TRAP_UNSUPPORTED`。不开窗口时输出逐字节不变（`test_digest`）。测试：`tests/arch/aarch64/test_window.c` 查每种形式的指令字；`guest_window.c` 在 qemu-aarch64 的 cortex-a57、neoverse-n1、max 上，每种模式 2000 个随机用例和普通模式逐一比较寄存器、内存和故障，全部一致（qemu 8.2 的 LDAPUR 负偏移有错，用例只取非负偏移）。

   分块窗口的 arm64 形式也已做（`AARCH64_WINDOW_CHUNKED`，`window_shift`）：x27 放 delta 表，访问前 `ubfx` 取块号、从表里读 delta、`add` 到基址上，访问保留自己的偏移；`[Xn]` 多 2 条，带偏移或寄存器偏移多 4 条。读 SP 的值从 delta 表下方的 reverse 表换算（多 5 条）；用 guest 值设 SP、LDR literal、DC ZVA 借一个寄存器（`FN_SCRATCH3`）。查表的地方遇到没有块的地址就出错：设 SP 为这样的值、或在这样的地址上做 store-exclusive，普通模式不出错（后者只是失败），分块窗口当场出错。`guest_window.c` 自己建表，把两段 guest 内存放在各自的宿主落点，和线性窗口一样逐一比较，全部一致。`test_digest` 固定了三种模式的输出。

   接进 engine 和 worker（已做）：
   - **engine**（`engine/shadow/aarch64.{h,c}`）：`AArch64ShadowHost.window` 选窗口，NULL 是普通模式。模式由窗口决定（`aarch64_shadow_window_mode`）：分块窗口是 `AARCH64_WINDOW_CHUNKED`；线性窗口正好 4 GiB 时是 `AARCH64_WINDOW_LINEAR_4G`（访问自带限制在窗口里），其他大小是 `AARCH64_WINDOW_LINEAR`。有窗口时 `fixed_bias`/低 4 GiB 重定向不用（窗口本身就容纳固定地址的程序）。`aarch64_shadow_thread_attach` 给线程设 `window` 和 x27（`fixed_bias`：线性窗口的基址，分块窗口的 delta 表），trampoline 照旧从 `FN_FIXED_BIAS` 装载。SP 在翻译代码里是宿主地址，`aarch64_shadow_save_context`/`load_context`（系统调用、安全点、信号帧、快照恢复都经过它们）换算成 guest 的；worker 设线程 SP 一律用 `aarch64_set_guest_sp`，所以必须先 attach 再设 SP。
   - **故障地址**：worker 的故障处理不再当场发信号，而是 `aarch64_shadow_defer_fault` 记下来，把线程引到异步 trampoline；engine 在安全点（`aarch64_shadow_handle_async_signal`，这时 state 里是这条 guest 指令之前的寄存器）用 `aarch64_shadow_fault_address` 算出 guest 地址，再作为精确故障交给 `AArch64ShadowHost.safe_point`（core 的 `kernel_thread_safe_point` 发信号），和 x86-64 在安全点重算一样。规则：宿主地址在窗口里（线性窗口的预留、分块窗口某块的落点）就直接换算，得到出错的那个字节；否则（分块窗口没有落点的块，宿主报告的是 `GUEST_WINDOW_NO_CHUNK` 那样的地址或表的保护区）按 guest 指令和 guest 寄存器算出它访问的地址（`arch/aarch64/access_decode.{h,c}`：单寄存器和成对的各种寻址、LDR literal、独占、acquire/release、LSE、LDAPUR、SIMD 结构、DC ZVA）；4 GiB 窗口取出错字节的低 32 位、guest 地址的高 32 位。只有窗口模式走这条路，普通模式的故障路径不变。
   - **没有落点的块的表项从 2^63 改成 2^55**（`GUEST_WINDOW_NO_CHUNK`）：aarch64 的 Linux 用户态开着 TBI（忽略地址最高字节），2^63 + g 的最高字节被忽略后就是宿主地址 g，宿主在那里有内存时访问会成功，读到宿主自己的数据。`engine_window` 在 qemu-aarch64 下实测到了这一点。2^55 在 aarch64 上落在内核的那一半（开不开 TBI 都出错），在 x86-64 上也不规范，所以两种宿主上都必然出错。x86-64 的测试不受影响。
   - **测试**：`tests/arch/aarch64/engine_window.c` 用整个 engine（不是只用翻译器）在 qemu-aarch64 的 cortex-a57、neoverse-n1、max 上跑同一组 guest 程序，guest 地址相同：普通模式（guest 内存就在宿主的同一地址），以及 `core/mm/guest_window.c` 建的三种窗口（64 GiB 线性、4 GiB 线性、16 MiB 块和 2 GiB arena 的分块，高处的一段在 arena 之外、映射时才分配落点），然后逐一比较寄存器（SP 经 `save_context` 和直接换算两条路都比）、guest 内存和故障（信号、guest 地址、出错时的寄存器）。程序有：后变址的循环、在栈上建帧的递归调用、经 guest 内存里的函数表做的间接调用（另一页上的函数读 SP 的值、用栈做 SIMD 成对和结构访问）、用值设 SP 和读 SP、LDR literal、独占/acquire/release/LSE/成对独占、guest 改自己可写的代码（有 IC IVAU 和没有两种，走 engine 的写监视，protect 经窗口换算），以及故障：空洞上的 load、带写回的 pair、SIMD 结构、独占，对代码的 store，和（线性窗口除外）远在窗口之外、分块窗口里没有块的地址。普通模式先拆掉自己的映射，所以窗口模式漏掉换算时访问不会碰巧落到同一地址上。全部一致。
   - **macOS worker**（`worker/darwin_aarch64.c`、`host/darwin/fixed_native.c`，只编译过）：和 Linux x86-64 worker 一样是实验性的、默认关闭的 `ELFRUN_WINDOW`：`linear`（`ELFRUN_WINDOW_SIZE` GiB，默认 64；4 就是 4 GiB 模式），`1` 或 `chunked`（`ELFRUN_WINDOW_ARENA` GiB，默认 64；块 `2^ELFRUN_WINDOW_SHIFT`，默认 30）。启动器（`host/darwin/process.c`）把这些变量（和 `ELFRUN_WINDOW_FORK`）传给 worker，worker 的 `window_from_environment` 把它们拼成 `--debug window`、`window-fork` 的文本，交给各宿主共用的解析（`core/instance/window_setting.h`，第 16 节开头）：macOS 的命令行并进 `cli/` 之前，这是窗口开关在 macOS 上剩下的唯一一段桥。开了以后 guest 内存由 `core/mm/mm.c` 管（`darwin_space_managed`），loader 的 `darwin_space_map` 以 guest 地址工作，宿主地址用 `darwin_space_at` 取；固定地址的程序直接放在它自己的 guest 地址上（不再用低 4 GiB 的 `fixed_bias` 窗口）。分块窗口的表页缺页在信号处理里补（`darwin_space_table_fault`）；故障按上面的延迟路径到安全点，`raise_window_fault` 用 guest 地址按 VMA 归类（macOS 对保护错误报 SIGBUS）后发信号。`msync` 按块分段（`mm_sync`）。`madvise`、`mincore` 在 core/mm 管内存时（窗口和 checkpoint 预留）都走 `mm_advise`/`mm_mincore`：Linux 的规则在 core（`mm_advise_discarding`：哪些 advice 只是建议、`MADV_FREE` 只收私有匿名内存、`MADV_REMOVE` 对私有映射的 EINVAL/EACCES，拒绝在丢弃任何东西之前），darwin 的 `MmHost.advise`（`host/darwin/guest_advice.c`，窗口和预留都用它），按 `guest_window_each_piece` 逐段丢弃：私有匿名内存重新映射成零页，私有文件映射从文件重新映射（宿主为它建的每个私有文件映射留着那个文件，`darwin_advice_mapped`；core 的区域表不记私有映射的文件），共享映射保持内容。macOS 自己的 `MADV_DONTNEED`/`MADV_FREE` 只是建议，不能直接用。没有留下文件的私有文件映射（快照恢复的、core 的 mremap 拷贝过去的）丢弃时保持内容。fork 和 vfork 子进程的 execve 在窗口模式下留在宿主进程里（第 15.9 节；`ELFRUN_WINDOW_FORK=host` 还用宿主 fork，窗口随进程复制）。`check_build` 的 B、G 能编译链接，没有在 Mac 上跑过。
   - **窗口和 checkpoint 是同一个提供者**（`host/darwin/window_memory.{h,c}`，"core/mm 在 macOS 上管 guest 内存"只有这一个主人）：checkpoint 预留（0x8000000000 起 8 GiB，guest 地址等于宿主地址）是它的第三种配置，一个恒等窗口（`darwin_space_init_reserved`；视图全零，`guest_window_host` 给出 guest 地址本身，`guest_window_each_piece` 只有一段，翻译代码不换算，`darwin_space_window` 返回 NULL）。三种配置都经同一个 `MmSpace`（`darwin_space_mm`）、同一组 loader 映射（`darwin_space_map`、`darwin_space_unmap`、`darwin_space_at`、`darwin_space_reset`）、同一个读页函数（`darwin_guest_read_page`，每页在宿主上是一段）。提供者按地址空间分：每个 guest 地址空间一个 `DarwinGuestSpace`（它的 `GuestMemory`、窗口的表、loader 的落点、`guest_advice` 留着的私有文件映射），宿主进程级的只有 `GuestWindowHost` 的页大小、`guest_advice` 的文件描述符表（按 inode 共用）和"预留已被占用"的标记（预留在固定地址，一个宿主进程只能有一个）；`darwin_space_init_like` 建一个和模型同类同大小的空窗口，`darwin_space_destroy` 还回它（第 15 节）。快照的抓取（`fixed_native.c` 的 `capture_checkpoint`）和恢复（`fixed_native_restore`）都经这个 `MmSpace`，所以 `ELFRUN_WINDOW` 加 checkpoint 就是给内存在窗口里的 guest 做 checkpoint。没有窗口时，第一个进程的内存是宿主自己的还是预留，由进程和程序在安装时决定（`darwin_space_fit`：能拍的进程的位置无关程序进预留，其余进宿主内存），execve 时重新决定；原来的"进程能被 checkpoint"标记（`darwin_guest_set_checkpointable`）删掉了，见 31-cli.md 的"快照"。原来的 `checkpoint_memory.{h,c}` 删掉了。
     - 快照格式不变，记的是 guest 地址。恢复时映射必须落在这个 worker 的 guest 地址空间里：预留是 `[0x8000000000, +8 GiB)`，线性窗口是 `[64 KiB, 大小)`，分块窗口是整个 47 位。所以不开窗口拍的快照能在分块窗口里恢复，也能在至少 520 GiB 的线性窗口里恢复；窗口里拍的快照（地址在 64 GiB 以下）在预留里、或在装不下的线性窗口里恢复会被 core 拒绝，消息写出映射的地址和本 worker 的范围（"a mapping of the snapshot lies outside the guest's window: 0x… (N bytes), where this worker's guest addresses are [0x…, 0x…)"）。`tests/linux` 的 `shadow-snapshot-window` 在 Linux worker 上测了同一段 core 逻辑：不开窗口拍的快照在分块窗口里接着数，在 64 GiB 线性窗口里被拒绝。
     - 还留着的限制：只有预留要求 PIE（`fixed_native_install`："checkpoint requires a PIE guest, or a guest window"），因为预留里 guest 地址就是宿主地址，固定地址程序的低地址在 macOS 那里是 `__PAGEZERO` 和 worker 自己的映像；窗口里固定地址程序放在它自己的 guest 地址上，可以 checkpoint。8 GiB 也只是预留的大小：它占的是 worker 自己的地址空间，而且必须在每台 Mac 上都在同一个地址（快照才能在别的机器上回到原地址）；要更多就开窗口。checkpoint 时 fork 仍然是 `ENOTSUP`（快照只装得下一个进程）。
     - core 管内存时（窗口或预留），栈下面的保护页也记进区域表，core 不会在那里放东西，快照里也有它。
     - 在 Apple Silicon 上要验证的（还没跑过）：`sh runtime/build.sh /tmp/vm` 得到 `/tmp/vm/elfrun`；Alpine aarch64 minirootfs 解到 `/tmp/a64`；`zig cc -target aarch64-linux-musl -O1 -static -fPIE -pie tests/elf-runtime/fixtures/madvise_discard.c -o /tmp/a64/madvise_discard`（再用 `-no-pie` 编一个 `/tmp/a64/madvise_fixed`）。(1) `madvise_discard` 在 `ELFRUN_WINDOW` 不设、`linear`、`chunked` 下各跑一次 `elfrun run --rootfs-rw /tmp/a64 /madvise_discard`，都打印 `PASSED`，`chunked` 下是 "across chunks: done"；在 `elfrun checkpoint --rootfs-rw /tmp/a64 /tmp/x.snap -- /madvise_discard`（预留配置，不发 SIGUSR2，guest 自己退出）下也打印 `PASSED`。(2) 预留和窗口里的 checkpoint：`elfrun checkpoint --rootfs-rw /tmp/a64 /tmp/c.snap -- /bin/busybox sh -c 'i=0; while :; do i=$((i+1)); [ $((i % 200000)) = 0 ] && echo tick $i; done' &`，几秒后 `kill -USR2 $!`，然后分别用不设、`ELFRUN_WINDOW=chunked`、`ELFRUN_WINDOW=linear ELFRUN_WINDOW_SIZE=1024` 执行 `elfrun restore --rootfs-rw /tmp/a64 /tmp/c.snap`，都接着数；`ELFRUN_WINDOW=linear`（64 GiB）被拒绝，消息里有映射地址和 `[0x10000, 0x1000000000)`。再在 `ELFRUN_WINDOW=chunked` 下做同样的 checkpoint，`chunked` 恢复接着数，不设窗口恢复被拒绝，消息里有 `[0x8000000000, 0x8200000000)`。(3) 固定地址程序：`ELFRUN_WINDOW=chunked elfrun checkpoint ... -- /madvise_fixed` 能跑（`PASSED`），不设窗口时报 "checkpoint requires a PIE guest, or a guest window (ELFRUN_WINDOW)"。

## 14. 分块窗口（原型）：guest 看到完整的 47 位地址空间

线性窗口要求宿主为每个 guest 进程预留与其地址空间一样大的一段，在 iOS 上不现实（第 13 节的数字：不加 entitlement 时可用地址空间只有几 GiB）。分块窗口把 guest 地址空间切成 2^k 字节的块，每块有自己的 delta（宿主地址 = guest 地址 + delta），只有 guest 用到的块才占宿主地址空间。线性窗口是所有 delta 相同的特例，契约、core、引擎、worker 共用一套（`arch/window.h`）。

- **表**：GS 指向 delta 表；它下方是 reverse 表（宿主块 → guest - 宿主），guest 的 RSP 从这里换算。没有宿主落点的块都指向一个会出错的 slot，所以越界访问一定出错，不会落到宿主别的内存上，这也补上了线性窗口的隔离缺口。
- **翻译**（x86-64）：`lea` 算出 guest 地址，`rorx` 和 32 位 `mov` 取块号，查表取 delta，再把 delta 加进原指令（没有 index 的操作数把 delta 当 index，只借一个寄存器）。这些指令都不改标志位。
- **宿主提供者**：arena（内核自动放置的区域，默认 64 GiB）一开始就整段放好，各块 delta 相同。arena 之外的块在 guest 第一次映射时才分配落点，尽量与前一块用同一 delta，让一个映射在宿主上保持连续；一段落点之后的那一块也用同一 delta，这样映射末尾（栈顶）的换算和最后一个字节一致。core 的拷贝按“宿主上连续的段”分段进行。
- **故障**：宿主报告的地址可能在故障 slot 或表的保护区里，引擎在安全点按 guest 指令和寄存器重算出 guest 地址。故障的精确性见第 13 节。
- **两档是同一个窗口**：线性窗口是"每块 delta 都相同"的分块窗口。arena 不为 0 时，进程只用 arena 就走线性的快代码，第一次映射到 arena 之外再切到查表（下面的"下一步"1）；arena 为 0 时只有查表一档。iOS 上地址空间只有几 GiB，arena 要么很小、要么为 0；arm64 上两档的差别只是每次访存 0–1 条对 3 条额外指令，切换值不值得做，等 arm64 翻译器在真机上量过再定。`--debug window=linear|chunked` 只是分别测两种实现的实验开关，转正后不再有这个选项。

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

## 15. 一个宿主进程里的多个 guest 进程：进程内 fork 和 execve（设计）

第 13 节下一步的第 3 步。目标是所有宿主都能用的一套机制：Linux、macOS、Windows x64/ARM64，以后的 iOS（那里根本没有宿主 fork）；x86-64 和 arm64 的 guest 都走它。今天只在 Linux x86-64 的窗口模式（`--debug window`）里实现和测试，其余宿主只写到接口能实现为止。

### 15.1 分工

机制在 core，写一次；宿主只给原语；架构的差别只在引擎回调里。

| 层 | 拥有 | 不知道 |
| --- | --- | --- |
| core（`core/task/inprocess.{h,c}` 的 `kernel_inprocess_fork`/`_exec`/`_end`，`core/mm/mm.c` 的 `mm_fork_copy`，`core/task/process_set.{h,c}`，`core/task/sys_process.c`、`sys_signal.c`） | fork、vfork 子进程的 execve、单独结束的整个流程；按区域把一个地址空间拷进另一个（共享映射保持共享）；fork 子进程的进程状态（处理方式、描述符表、文件状态、凭据、信号掩码、seccomp）；一个 guest 进程单独结束（标记、踢线程、最后一个线程拆掉进程、退出状态经进程表交给父进程）；宿主进程里各 guest 进程的登记、信号的分发和 relay 的扇出 | 窗口、宿主、x86 |
| 宿主原语（`core/mm/guest_window.h` 的 `GuestWindowHost`，`core/mm/mm.h` 的 `MmHost`，`core/host.h` 的 `HostProc`、`HostThread`） | 预留、映射、解除、保护窗口里的一段；把另一个窗口里的共享映射再映射一次（`MmHost.share`）；释放预留（`GuestWindowHost.release`）；起宿主线程；踢线程 | 进程、信号的语义 |
| 引擎（`LinuxEngine` 和它在别的宿主上的对应物） | 一个地址空间的翻译：`open`、`close`（丢掉翻译、可复用）；`fork`：子线程的状态是父线程的、clone 在子进程里返回 0、跑在子进程的空间里（栈指针按子进程的窗口换算） | 进程 |
| worker | 只填 `KernelInprocessOps`，把上面三样拼起来：`WorkerProcess` 是一个 guest 进程的 `KernelProcess` 加它的空间、引擎空间、描述符表、信号部分 | fork 和 exec 的流程 |

### 15.2 宿主原语

- `MmHost.share(space, start, size, access, from, from_start)`：`space` 里 `[start, start+size)` 映射成 `from` 的 `[from_start, …)` 那段共享映射的同一份内存。Linux：`mremap(old, 0, size, MREMAP_MAYMOVE|MREMAP_FIXED, new)`（旧长度 0 对共享映射是"再映射一次"）；macOS：`mach_vm_remap(..., copy=FALSE, VM_INHERIT_SHARE)`；Windows：同一个 section 再 `MapViewOfFile3` 进占位预留（`VirtualAlloc2` 的 `MEM_RESERVE_PLACEHOLDER`，先 `VirtualFree(MEM_PRESERVE_PLACEHOLDER)` 拆出那一段）。按窗口分段（`guest_window_each_piece`）调用，两边各自的段可能不一样长，core 取两者较短的。
- `GuestWindowHost.release(at, size)`：还回一段预留（Linux `munmap`，macOS `mach_vm_deallocate`，Windows `VirtualFree(MEM_RELEASE)`）。`guest_window_destroy` 用它还回窗口：线性窗口一整段；分块窗口每个有落点的块（从 reverse 表找）、表的预留和 `ready`。
- 窗口的复用不要新原语（`guest_window_close`，第 15.8 节）：关掉的窗口由 core 留着（`core/mm/guest_window.c`），只用已有的 `release` 还回 arena 之外的落点。
- 私有内存的拷贝：`MmHost.map`（匿名、可写）、`memcpy`、`MmHost.protect`；可选的 `MmHost.untouched` 说出匿名内存里哪些页从没碰过（Linux：`/proc/self/pagemap`，快照也用它；macOS：`mincore`，它和 `mach_vm_page_query` 是 XNU 的同一个页查询，既不驻留（`MINCORE_INCORE`）也没换出（`MINCORE_PAGED_OUT`，压缩器里的页也算）的页没碰过；Windows：`QueryWorkingSetEx`），这些页在子进程里本来就是零，不拷。主线程 8 MiB 的栈大多没碰过，没有它 fork 一个静态小程序要 6 ms，有它 1.3 ms。
- 私有文件映射（可选，三个一起）：`MmHost.file_keep(host_file, &handle, identity)` 给宿主自己的一个句柄和文件的身份（Linux：`F_DUPFD_CLOEXEC` 加 `fstat` 的 dev、ino），`file_drop` 放下它；`MmHost.unwritten` 说出私有文件映射里哪些页读到的仍是文件现在的内容（Linux：pagemap 里既不在内存也不在交换区，或在内存而且是文件自己的页，第 61 位；写过的页是进程自己的拷贝，第 61 位清零或在交换区）。子进程从同一个文件再映射这些页，只拷写过的。macOS 可以用 `mach_vm_page_query`（还没写时复制的页），Windows 用 `QueryWorkingSetEx`（仍与 section 共享的驻留页，不驻留的不知道就拷）；两边都还没有，没有时（NULL）照旧全拷。
- 线程：`HostThread.interrupt`（踢）已有；起线程是 worker 的（Linux：`pthread_create`，Windows：`CreateThread`），经 `KernelInprocessOps.thread_start` 交给 core。
- `process_new` 在调用 fork 的 guest 线程的分派栈上跑（Linux worker 的 `DISPATCH_STACK_BYTES`，1 MiB）。`KernelProcess` 带着 `DarwinAbiState`，x86-64 上有 1.6 MB，所以子进程的 `KernelProcess` 只能在 calloc 出来的内存里逐个字段填，不能写成复合字面量或按值返回：那是栈上的临时对象，比分派栈还大。2026-12 在 Linux 6.18 上，`make_process` 的 `self->process = (KernelProcess){...}` 正是这样越过分派栈底，窗口模式下的每次 fork 都让 worker SIGSEGV（有系统调用过滤时退出状态是 SIGSYS 的 159），检查 L 里所有 `shadow-*-window*` 带 fork 的测试都失败（139 或 159，没有输出）。现在每个 worker（Linux、wasm 两个、esp32、Darwin、Windows）和 `kernel_unix_service_snapshot_restore` 都在原地填；`core/task/task.h` 在 `darwin` 字段旁写明了。只有 Linux 的跑过（检查 L），wasm 的跑过检查 V，Darwin 和 Windows 的只编译过。
- `KernelInprocessOps`（`core/task/inprocess.h`）是 worker 交给 core 的整张表：`process_new`（一个空的进程对象：同类的空窗口、它的引擎空间、第一个线程的存储）、`space`（`MmSpace`）、`space_forked`（程序断点这类地址空间旁的东西）、`thread_fork`（引擎的 fork，加 TLS 和 clear-tid）、`load`（在空窗口里装入程序）、`thread_start`、`process_release`（关引擎空间、还窗口、结束 watch 线程、释放对象）。core 的 `kernel_inprocess_fork`、`kernel_inprocess_exec`、`kernel_inprocess_end` 只经它碰宿主和引擎。

### 15.3 core 的部分

- **`mm_fork_copy(child, parent)`**：对父进程的每个区域和栈：`GUEST_DONTFORK` 跳过；`GUEST_SHARED` 用 `MmHost.share`；记着文件的私有文件映射（`GuestRegion.file`，下一条）在子进程里从同一个文件的同一偏移再映射（私有、可写），只拷父进程写过的页（`MmHost.unwritten`）；其余在子进程里映射匿名可写内存，按两边窗口里宿主上连续的段拷贝可读的页（`GUEST_WIPEONFORK` 留零），再保护成区域的权限；区域表照抄（对象和偏移、文件和文件里的偏移一起）。
- **区域记下私有文件映射的文件**（`GuestRegion.file`、`file_offset`；`core/mm/mm.h` 的 `MmFile`）：宿主给 `file_keep` 时，mmap 和装入程序（`kernel_image_load` 的两条路：直接映射文件、映射实例的映像拷贝）记下的私有文件映射指向一个 `MmFile`（宿主的句柄、文件的身份、引用计数）；同一内存里同一文件（身份相同）只有一个，fork 的子进程指向父进程的。区域表每次重建时新表里的每个区域持有它、旧表的放下，最后一个区域没了才 `file_drop`。拆分（mprotect、部分 munmap）保留每段在文件里的位置；相邻区域只有文件相同、文件偏移连续时才合并（和 Linux 一样，不同文件的映射不合并）；宿主移动的映射（`MmHost.move`）保留文件，宿主用拷贝移动或用新内存扩大的部分是匿名的。语义：Linux 的私有映射里没写过的页是页缓存的页，文件后来被写，父子进程都看到新内容；从文件再映射的子进程也是这样（原来拷贝的子进程看到的是 fork 时的内容，`tests/linux/fork_file.c` 的 `file_changed` 在旧构建上失败）。`MADV_DONTNEED` 过的页回到文件，pagemap 说它不在内存，子进程也从文件映射。父进程不能读的页（`PROT_NONE`）子进程得到文件的内容，写过的也是（原来是零，两者都不是 Linux 的；Linux 的子进程有父进程写的字节）。对象由宿主进程持有（`KernelProcessTable.self`），实例视图另记宿主进程里哪个内存映射着哪个对象（`kernel_objects_listed`），最后一个映射它的内存解除映射时才放下持有。这一步只读父进程的内存：调用者持有父进程的地址空间锁（fork 本来就在 `KSYS_LOCK_ALL` 里）。拷贝是 memcpy，没有写时复制：每 100 MB 约 10 ms（第 7.1 节）。
- **进程状态**（`kernel_process_fork_state`）：和 `kernel_vfork_start` 给 vfork 子进程的一样，只是子进程有自己的地址空间、自己的线程：处理方式（`CLONE_CLEAR_SIGHAND` 清空）、`ignored`、信号帧布局、vDSO 的 sigreturn、描述符表的拷贝（打开文件描述共享，引用计数）、`KernelFiles` 的拷贝（工作目录、umask、mount 表）、子线程的 `KernelTask`（掩码、凭据、seccomp、名字、altstack 来自父线程，没有待处理的信号，没有定时器）。`CLONE_PIDFD` 的描述符在子进程的表里关掉（`KERNEL_PIDFD_CLONING`，宿主 fork 由 `after_fork` 关）。
- **单独结束一个 guest 进程**：
  - `HostProc.end_alone(process, signal)`（可选）：信号的默认动作要结束进程时，core 先问它；宿主进程里有别的 guest 进程、而这个不是宿主进程的根时，它返回 1，core 不再结束宿主进程。今天的 `HostProc.default_action` 不变，根进程和普通模式照旧。
  - `kernel_process_end_request(process, status)`：记下退出状态（第一个赢），敲门铃；异步信号安全，所以信号处理函数里也能调。`kernel_process_end_apply(process)`：在进程的 SIGNAL 锁下把所有线程标成 `exiting`、给它们挂一个 SIGKILL（让阻塞的等待醒来），踢它们。relay、`exit_group`、安全点和系统调用出口都调它。
  - 线程在系统调用出口和安全点看到 `exiting` 就结束（今天 execve 用的同一条路）。最后一个线程拆掉进程：从登记里拿掉，释放地址空间（对象的持有随映射走），关描述符（管道的另一端看到 EOF），`kernel_process_exit`（进程表记下退出状态，通知父进程，SIGCHLD 经子信号信箱），关引擎空间，释放窗口。
- **登记和信号**（`KernelProcessSet`，每个宿主进程一份）：宿主进程跑的 guest 进程列表、根进程（宿主进程是为它起的：它结束时宿主进程结束，和今天一样，也就是实例的 1 号进程结束时整个实例结束）。门铃的 relay 扇出到每个进程（`kernel_process_set_relay`，代替单个 `kernel_signal_relay`）。宿主的信号处理表整个宿主进程只有一张：多进程时宿主捕获所有信号（`HostProc.route_signal` 不再设 `SIG_IGN`），core 按目标分发：线程自己引起的（SIGPIPE、SIGXFSZ）给线程所在的 guest 进程；终端的信号记在登记上，relay 交给前台进程组里的每个进程；从实例外面发给宿主进程的（broker 转来的 SIGTERM、SIGHUP）给根进程。实例里进程之间的信号本来就走进程表（`kernel_process_signal`），按 guest pid 排队，relay 把它交给对应的进程，不需要改。
- **快照**：登记里的进程一起存成会话快照（11-snapshot.md"会话快照模型"），恢复在不带窗口的新实例里接着跑；检查 L 的 `shadow-inprocess-window-snapshot-processes`（分块窗口里 shell 和它等待的子进程，2026-12-13 在 Linux 6.18 上跑过）。原来的"多于一个进程时拒绝"已不成立。`--root /` 下 glibc 程序（如 `sleep`）以 `MAP_SHARED` 映射 `gconv-modules.cache`，快照因宿主文件的共享映射被拒绝（90-known-defects.md、TODO.md），与窗口无关。

### 15.4 execve

普通进程的 execve 本来就是"在同一个宿主进程里换程序"（`exec_program`：结束别的线程、`LinuxEngine.exec` 丢掉翻译、`linux_memory_reset` 解除所有映射、装入新程序），窗口模式下就在调用者自己的窗口里，不需要改。要改的是 vfork 子进程：今天它的 execve 交给 zygote 的干净 worker 或者宿主 fork。多进程时它变成"不拷贝内存的进程内 fork 加 execve"：新的空窗口，vfork 子进程的 `KernelProcess` 状态和描述符表移进新进程，在新窗口里装入程序，起一个宿主线程从入口开始跑，调用线程回到父进程（`kernel_vfork_join` 得到的宿主标识就是本宿主进程）。vfork 子进程的 `_exit` 和被信号杀死用 `kernel_vfork_exit`，只在进程表里结束，不建宿主进程。

### 15.5 x86-64 和 arm64 只差引擎回调

core 和登记不看寄存器。架构相关的全在引擎里：

| 回调 | x86-64（`engine/shadow/x86_64.c`） | arm64（`engine/shadow/aarch64.c`） |
| --- | --- | --- |
| `fork(parent, child, child_space, stack)` | `x86_shadow_thread_fork`：拷贝 `X86ThreadState`，`saved_rax = 0`，`engine` 和 `window` 换成子空间的，`saved_rsp` 按父窗口换回 guest 地址（`x86_guest_rsp`）再按子窗口换成宿主地址（`x86_set_guest_rsp`） | `aarch64_shadow_thread_fork`：拷贝 `AArch64ThreadState` 的寄存器，x0 = 0；先 `sp = aarch64_guest_sp(parent)`，再 `aarch64_shadow_thread_attach(child_engine, child)`（换 `window`、`fixed_bias`、`table_base`），最后 `aarch64_set_guest_sp(child, sp)`：和 clone 的顺序一样，只是 attach 的是子进程的引擎 |
| 线程进入窗口 | `attach` 把 GS 设成窗口基址或 delta 表 | `attach` 把 x27 设成窗口基址或 delta 表 |
| 安全点的故障地址 | 引擎按 guest 指令重算（第 14 节） | 同 |
| `close`/`open` | `x86_shadow_close`（`reset_all` 丢掉翻译和 bank，摘下 exec hooks）、`x86_shadow_rebind`（换 `host.memory`、`host.window`、watch 的内存）：引擎空间留着给下一个进程复用 | `aarch64_shadow_close`（`aarch64_shadow_reset`）、`aarch64_shadow_rebind`（换 `AArch64ShadowHost`，即内存和窗口，和 watch 的内存）。`tests/arch/aarch64/engine_fork.c` 在 qemu-aarch64 下查这三个；macOS AArch64 worker 用它们（第 15.9 节，只编译过） |
| 共享的翻译 | 每个引擎空间都用实例共享的 bank，第一个以外的经一个视图（`X86SharedBanks.view`），共享代码按地址无关的方式翻译；fork 时 `x86_shadow_fork_space` 让子进程从父进程的共享记录开始（第 15.8 节，27-shared-translations.md 第 12 节） | 没有实例共享的翻译（arm64 引擎按页翻译，不在 27 的范围内）。要有的话：先移植共享 bank 和索引，再照 x86 加视图；地址无关只需审 arm64 发出的绝对地址：窗口里 guest 内存经 x27，bank 头的桩和分支都是 PC 相对，`fixed_bias` 只在窗口之外（只读过代码，没有做，也没有测） |

### 15.6 宿主进程级的状态

| 状态 | 处理 |
| --- | --- |
| 信号处理方式 | core 里每个进程一份（`KernelProcess.actions`）；宿主那张表多进程时全部捕获 |
| 当前目录、umask | core 里每个进程一份（`KernelFiles`）；宿主的 umask 是 0，宿主文件只经 `*at` 和根目录的描述符打开（`host/posix/dir_fs.c`），不碰宿主的 cwd |
| 资源限制 | core 回答（`get_limit`、进程表的 `RLIMIT_CORE`），不调宿主的 `setrlimit`；宿主的 `RLIMIT_NOFILE`、线程数是所有 guest 进程合计 |
| 凭据 | core 里每个线程一份（`KernelTask.cred`），从不调宿主的 `setuid` |
| seccomp | core 里每个线程一份。宿主的系统调用过滤器（`host/linux/syscall_filter.h`，`--debug no-seccomp` 去掉）是整个宿主进程的，这是对的：它是 vmia 自己的隔离（不让逃出翻译的代码用宿主内核的 32 位入口），guest 看不见它（guest 的 `seccomp`、`PR_GET_SECCOMP` 是 core 的），一个宿主进程就是一个实例，进程内的每个 guest 进程都在它之下。检查 L 的 `syscall-filter-worker` 按宿主进程数（普通模式两个：broker 和 worker；进程内窗口一个）看每个宿主进程的过滤器 |
| CPU 时间（`getrusage`、`times`、CPU 时钟） | core 按 guest 进程算：每个进程是它的线程用的（结束的和在跑的），宿主只给每个线程的（`HostThread.cpu_time`，第 15.6.1 节） |
| `/proc/self` | pid、fd、cwd、`maps`、`auxv` 经当前线程（`kernel_current`）找到自己的进程；`exe`：vfs 是为根进程建的，根进程用打开的可执行文件，别的进程用它在进程表里公布的路径（和别的宿主进程里的进程一样，路径超过 256 字节时没有） |
| 进程表里的宿主标识 | 每个 guest 进程的 `host` 都是同一个宿主 pid；`kernel_ptable_pid_of_host` 只用来翻译实例外发送者的 pid，对它们没有歧义 |
| 对象和 unix socket 的持有者（`KernelProcessTable.self`） | 宿主进程的根进程的 pid，和 vfork 子进程一样按宿主进程记：打开文件描述在宿主进程里引用计数，最后一个引用关掉时才放下持有；共享映射的持有按宿主进程里映射它的内存计（`KernelObjects.mappings`，`kernel_objects_listed`/`kernel_objects_unlisted`），最后一个内存解除映射时才放下。还没处理的：tmpfs 节点的"可写映射"标记（`mapping_writable`）按持有者记，一个进程解除可写映射会清掉它，即使另一个进程还有 |
| keeper、broker 的 watch、zygote | 宿主进程级。多进程时 broker 不是另一个宿主进程，而是这个宿主进程里的一个线程（13-broker.md 第 13 节：broker 是一个角色，core 里一份实现，进程或线程两种传输），所以没有 watch；也不起 keeper（宿主进程结束时没有别的进程要等它留下的 robust futex）和 zygote（execve 不再需要它）。一个实例就是一个宿主进程 |
| vDSO 时钟页的刷新（`core/task/vdso.c` 的 keeper） | 宿主进程级，一次只管一个进程的页（最后装入程序的那个）；它的进程结束时放开（`guest_vdso_clock_detach`）。别的进程的页不再刷新，时钟照着页里已有的参数走（已知差别：长时间运行时不再校正漂移） |

#### 15.6.1 盘点：一个 guest 进程看得到的宿主进程级资源

按 `tools/globals.txt` 里标 `host` 的全局变量，`GuestHost`、`GuestSockets`、`LinuxSignals`、`WorkerProcess` 的字段，加上经 `dup`/fork 共享的宿主描述符、定时器、资源限制、vDSO 时钟页、signalfd、inotify、`getrusage` 逐项看：今天归谁，按 Linux 该归谁。"打开文件描述"是 Linux 的 open file description：fork、`SCM_RIGHTS`、`dup` 让几个进程共享同一个，它们看到同一个队列、偏移和状态；在这个模式里它是宿主进程里的一个包装（`GuestFileDescription`，`core/fd/fd_table.h` 的 `GuestDescriptionFiles`），实例里的描述持有按宿主进程记（`KernelProcessTable.self`）。凡是 Linux 按打开文件描述共享的，宿主进程级就是对的；凡是 Linux 按进程分的，要在 core 里按 guest 进程分。探针（fork 前后各读一次，原生、普通模式、窗口模式对比）和 `tests/linux/inprocess.c`、`tests/net` 的窗口模式运行是依据。

| 资源 | 今天归谁 | 按 Linux 该归谁 | 状态 |
| --- | --- | --- | --- |
| 描述符表、cwd、根、umask、文件状态（`GuestFdTable`、`KernelFiles`） | guest 进程 | guest 进程 | 对 |
| poll、select、epoll、eventfd 的 registry（`KernelEpollRegistry`，`GuestHost.events`） | 宿主进程，绑着根进程的描述符表：子进程 `poll` 自己的描述符得到 `POLLNVAL`（或者根进程同号的那个），`eventfd`、`epoll_create` 的描述符加进根进程的表 | registry 是宿主进程的（epoll 实例是打开文件描述，一个描述没了，宿主进程里每个 epoll 都要放开它），查找按调用者的表 | 已修：`GuestFdEventOps` 和 `kernel_epoll_*`、`kernel_poll_fds` 带调用者的表（`GuestHost.files`）；macOS 子进程不再置空 `GuestHost.events`。`tests/linux/inprocess.c` 的 `events_in_child`（子进程、孙进程，两种窗口） |
| registry 的 `sleeping` 表、epoll 实例的链表 | 宿主进程，原来靠"进程的锁"保护 | 宿主进程 | 已修：几个 guest 进程各有各的锁，链表改在 registry 的自旋锁下改（`link_sleep_holds`） |
| 一个 epoll 实例的本地 watch（`KernelEpoll.watches`，只有没有实例描述的目标才有；有的在实例的共享表里，在 `event_lock` 下） | 打开文件描述 | 打开文件描述 | 语义对；锁不够：两个 guest 进程同时对继承来的同一个 epoll 做 `epoll_ctl`，各自持着自己的 files 锁改同一条链。计划：每个 `KernelEpoll` 一把锁（90-known-defects.md"Process locks"里的同一项） |
| internet socket 的打开文件描述（`SocketObject`，实例里的 `KernelSocketState`） | 宿主进程的包装加实例的状态 | 打开文件描述 | 对（`tests/net` 的 `udp-fork`、`udp-exec`、`tcp-scm*` 在窗口模式下全过）；两处已修，见下两行 |
| socket 作为打开文件等待时放锁用的 `GuestSockets`（`SocketObject.sockets`） | 创建它的 guest 进程的（`WorkerProcess.sockets` 的指针） | 不属于任何进程：只要"放开、再拿调用者的锁" | 已修：创建它的进程结束后指针悬空（插桩看到 `sendfile` 进 socket 时读的是已释放的 `WorkerProcess`），现在 socket 只留 `unlock`/`lock` 两个函数（`SocketObject.waits`），从不碰进程的内存和描述符 |
| 共享描述的宿主进程持有（`kernel_object_put` 一个布尔的持有） | 宿主进程，由正在关闭的包装放掉 | 宿主进程，最后一个包装放掉 | 已修：一个 guest 进程关掉最后一个描述符的同时，另一个 guest 进程经 `SCM_RIGHTS` 收到同一个描述（找不到正在关闭的包装，建了新的），旧包装随后放掉了宿主进程唯一的持有，描述就没了：broker 的拨号被收走，`tcp-scm` 的子进程永远等不到连上（窗口模式约四分之一次失败，`tests/net`）。现在包装在 `adopting` 锁下放持有，宿主进程已有新包装时不放（`guest_description_put`，socket、eventfd/epoll/timerfd、FIFO、netlink、宿主文件、signalfd 和设备的共享状态都用它）。tmpfs（`file_release_locked` 在 store 锁下放持有，和收描述时先 `adopting` 后 store 锁的次序相反）和 Windows 宿主文件（`host/win32/host_file.c`）还是先 forget 后 put：计划把 tmpfs 的放持有挪到 store 锁外再走 `guest_description_put`，Windows 照样换 |
| UDP association 的执行者（`KernelSocketState.association_owner = processes->self`）、broker 的拨号和 pin | 宿主进程 | 宿主进程（持有按宿主进程记） | 对 |
| 经 fork 共享的宿主描述符（一个宿主 fd） | 打开文件描述 | 打开文件描述 | 对：偏移、`O_APPEND`、`O_NONBLOCK` 共享，`FD_CLOEXEC` 按描述符（core） |
| flock、OFD 锁 | 打开文件描述（实例锁表或宿主） | 打开文件描述 | 对 |
| 宿主文件的 POSIX 记录锁（`fcntl` `F_SETLK`，`host/posix/host_file.c` 的 `file_lock` 交给宿主内核） | 宿主进程：宿主内核按宿主进程记 | guest 进程 | 错，未修。测得：父进程锁住一个字节，进程内 fork 的子进程 `F_GETLK` 看到没锁、`F_SETLK` 拿到冲突的锁（原生和普通模式：`EAGAIN`）；而且一个 guest 进程关掉该文件的任一描述符会放掉同一宿主进程里所有 guest 进程的锁。tmpfs 等实例文件的 POSIX 锁在实例锁表里按 guest pid 记，是对的。计划：多个 guest 进程时，宿主文件的 POSIX 锁也进实例锁表（`KernelFileOps.lock_description` 对宿主文件给出实例描述，`lock_in_instance` 按 guest pid 判冲突），宿主上按锁住的范围留一把 OFD 锁，让实例外的进程看得到 |
| 资源限制 | core（`get_limit`、进程表） | guest 进程 | 对；宿主的 `RLIMIT_NOFILE`、线程数是合计（上表） |
| CPU 时间：`getrusage(RUSAGE_SELF)`、`times`、`CLOCK_PROCESS_CPUTIME_ID` 和 `clock_getcpuclockid` 给的本进程、本进程线程的时钟 | guest 进程（原来是宿主进程合计） | guest 进程 | 已修。原来：fork 前父进程用了 0.3 s CPU，子进程立刻读到 0.3（原生 0）；`RUSAGE_CHILDREN`、`wait4` 的 rusage、`times` 的 `tms_cutime` 和 `SIGCHLD` 的 `si_utime` 里，进程内子进程算 0；`clock_getcpuclockid(getpid())` 在每种模式下都把 guest pid 交给宿主内核（普通模式读到别的宿主进程的时钟，窗口模式常是 `EINVAL`）。现在（`core/task/clock.h` 的"A process's CPU time"）：线程加入进程时（`kernel_task_link`、`kernel_task_alone`）记下宿主线程当时的 CPU 时间，离开时（`kernel_task_unlink`）把这期间用的加进 `KernelProcess.cpu_ended`；进程的是 `cpu_ended` 加每个活线程从加入起用的（`kernel_process_cpu`，在 `KernelProcess.cpu_lock` 下走线程表，加入、离开也在这把锁下改表）；宿主原语 `HostThread.cpu_time` 取一个线程的用户态、内核态时间：Linux 读该线程的三个 CPU 时钟（`SCHED` 总量精确，`VIRT`/`PROF` 按 tick 采样，用户态按比例缩放到总量，像内核的 `cputime_adjust`），macOS 是 Mach 的 `thread_info(THREAD_BASIC_INFO)`（只编译过），Windows 还没有（宿主线程没有可供别的线程用的句柄；没有原语时 core 照旧用宿主进程合计，计划：线程登记时 `DuplicateHandle` 自己的句柄，`GetThreadTimes`）。`kernel_process_exit` 在进程可被等待之前把总数交给进程表（`kernel_ptable_exit_usage`），进程内结束的进程和 vfork 子进程的 `_exit` 都走它；`kernel_inprocess_exec` 把 vfork 子进程用的带进新程序（`kernel_cpu_carry`）；宿主 fork 的子进程从零开始（`kernel_cpu_forked`，在 `kernel_signal_on_fork` 和 `kernel_process_forked` 里）。普通模式也用这条路：guest 进程的时间不再含 worker 自己的线程（定时器、reaper、keeper）。没做：Linux 普通模式经 zygote 的 execve 换了宿主进程，从零开始（原来也是）；别的进程的 CPU 时钟（另一个 pid）仍交给宿主。`tests/linux/process_state.c` 的 `cputime`（原生、普通模式、两种窗口） |
| `ITIMER_REAL`、`alarm`、POSIX 定时器、timerfd | core，每个进程 | guest 进程 | 对（探针：子进程的 `ITIMER_REAL` 不继承，`alarm` 只到子进程）。`ITIMER_VIRTUAL`/`ITIMER_PROF` 在普通模式下也不投递，和本模式无关 |
| vDSO 时钟页的刷新 | 宿主进程一个 keeper，只刷最后装入的进程的页 | 每个进程的页 | 已知差别（上表） |
| signalfd | 读它的进程（原来是创建它的进程，`KernelSignalfd.process`） | 读者进程 | 已修。原来：fork 继承或 `SCM_RIGHTS` 收到的 signalfd 读创建者的信号（`tests/linux/scope.c` 的 `signalfd-fork`、`signalfd-scm` 在窗口模式下失败；普通模式下宿主 fork 拷贝了整个进程，碰巧对）。现在读、poll 都按调用线程的进程（`kernel_current`），文件对每个读过、poll 过它的进程（和创建者）各有一个 watch（`KernelSignalfdWatch`，同时挂在文件和进程 `KernelProcess.signalfds` 上，宿主进程一把自旋锁），给那个进程发信号就唤醒文件的等待者；watch 随文件关闭或进程结束（`kernel_signalfd_process_end`：`kernel_process_fork_release`、`kernel_vfork_release`）而去，所以进程的内存不再因"还有 signalfd 指着它"而留着（Linux worker 的 `process_release`、vfork 子进程原来会泄漏）。`process_state.c` 的 `signalfd` |
| inotify | 桩：从不触发，wd 宿主进程内全局递增（`core/sys_misc.c` 的 `next_wd`） | 每个 inotify 实例从 1 起 | 和本模式无关（90-known-defects.md G10） |
| `setpriority`、nice | 不实现（`ENOSYS`/忽略） | guest 进程 | 和本模式无关（G9） |
| `sched_setaffinity`、凭据、seccomp | 宿主线程、core 的线程 | 线程 | 对。宿主的系统调用过滤器是整个宿主进程的，也对（第 15.6 节的表）：`syscall-filter-worker`、`-unsafe` 在窗口模式下失败只因测试找 broker 的子进程，现在按宿主进程数找 |
| 别的进程的内存（`/proc/PID/mem`、`process_vm_readv`、`PTRACE_PEEK*`）由谁应答 | 宿主进程里任何一个 guest 进程的 relay（请求按宿主 pid 认领） | 目标进程（和在它内存里跑的 vfork 子进程） | 已修。原来窗口模式下别的进程的 relay 可能认领请求，读写的是它自己的内存（`ptrace.c` 的 `mem-fork-position`：fork 出来的读者读到自己的字节）。现在 relay 只认领给自己和自己的 vfork 子进程的（`kernel_ptable_remote_take` 带 pid，`kernel_remote_serve`） |
| fork 时 guest 读不了的私有页（`PROT_NONE`） | 不拷（子进程里是零） | 拷（Linux 的 fork 拷每一页） | 已修（`mm_fork_copy` 的 `copy_hidden`）：匿名内存只拷碰过的页（`MmHost.untouched`），私有文件映射只拷写过的（`unwritten`），没有这些原语的宿主不拷匿名的；拷时把父进程那一段临时设成可读再设回，像调试器的强制读（`core/task/remote.c`）一样，期间父进程别的线程碰那几页不会出错。smoke 的 `fork-prot-none`、`ptrace.c` 的 `mem-prot-none`、`process_state.c` 的 `memory` |
| 停在 ptrace 里的 tracee 收到 SIGKILL | 一直睡着（`PTRACE_KILL` 的 tracer 等不到它，`ptrace.c` 超时） | 结束 | 已修：进程单独结束时（`kernel_process_end_apply`）唤醒停住的线程（`kernel_ptrace_end`、`kernel_ptable_ptrace_wake`），它看到 `KernelTask.exiting` 离开停止 |
| 线程的 pidfd | core（`core/task/pidfd.c`，不碰宿主） | 线程 | 对：`shadow-pidfd` 在两种窗口下各跑 5 次、并发 18 次都通过；06-hosts.md 6.4.4 记下的失败（负载下的不完整运行）不再出现。检查 L 现在在两种窗口下跑 `pidfd.c` |
| `/proc/self`、`comm` | 当前线程的进程 | guest 进程 | 对（`exe` 见上表） |
| 共享映射的持有、tmpfs 的可写映射标记 | 宿主进程 | 宿主进程（持有）；guest 进程的映射（标记） | 持有对；标记是已知差别（上表） |
| 窗口、引擎空间、`brk` | guest 进程（`WorkerProcess.space`、`engine`） | guest 进程 | 对；翻译的 bank 和留着的窗口、引擎空间是宿主进程级的缓存 |
| keeper、zygote、broker、宿主信号处理函数表 | 宿主进程 | 宿主进程 | 对（上表） |
| 缓存和编号：dcache、路径解析的备用、`owner.c`、tmpfs/overlayfs 的设备号、System V 的 `own` | 宿主进程 | 宿主进程 | 对：都是缓存或宿主进程内唯一的编号 |

#### 15.6.2 整个 `tests/linux` 在窗口模式下

`LINUX_TEST_RUN_OPTIONS="--debug window=chunked"`（`tests/linux/run.sh`）把这个选项放在每个测试自己的 `vmia run` 选项之前（同一个键测试自己给的在后、算数），整个套件于是在进程内 fork 和 execve 下跑一遍：

    VMIA_TEST_ROOTFS=/tmp/alpine LINUX_TEST_RUN_OPTIONS="--debug window=chunked" sh tests/linux/run.sh OUT

跑完（4 核虚拟机，约 25 分钟）：修之前 285 个通过；修之后 shared 部分全部通过，shadow 部分剩下的失败都在下表（共 297 个通过；本节的修复加了 `process_state`、两种窗口下的 `pidfd`、`ptrace` 这些测试）。

| 失败的测试 | 原因 | 处理 |
| --- | --- | --- |
| `shadow-smoke`、`_pie`、`_dynamic`、`shadow-confined-root`、`shadow-dynamic-on-v2`（都是 smoke.c）的 `fcntl-getlk`、`fcntl-setlkw`；`shadow-scope` 的 `fcntl-lock-fork-host` | 宿主文件的 POSIX 记录锁按宿主进程记（第 15.6.1 节） | 等 34-wasm.md 第 7 节的 park 合并：`F_SETLKW` 的等待改成 park 之后，宿主文件的记录锁也进实例的锁表，按 guest pid 判冲突、等待，宿主上留 OFD 锁给实例外的进程看 |
| `shadow-escape`、`-baseline`（`far_jmp_compat`）、`shadow-compat`、`-baseline`、`shadow-compat-fuzz*`、`shadow-step` | 窗口里的 32 位代码是 SIGILL（第 13 节） | 窗口模式的限制，不属于进程内的语义；要的话是翻译器的工作（compat 段里的访问也经窗口） |
| `shadow-snapshot-window-normal-linear`、`shadow-snapshot-fits-window-linear` | 测试要一个不带窗口拍的快照，选项把它也放进了分块窗口，快照的地址于是放得进线性窗口 | 选项的副作用，不是缺陷 |

修了的（各有 guest 测试，原生、普通模式、两种窗口都跑）：CPU 时间、signalfd、别的进程的内存由谁应答、`PROT_NONE` 页的 fork、停住的 tracee 收到 SIGKILL（第 15.6.1 节的表）；`syscall-filter-worker`、`-unsafe` 按宿主进程数找过滤器（第 15.6 节）；`snapshot-other-process` 的拒绝原因和 core 的一样写出另一个进程的 pid（`kernel_process_set_other`）；smoke 的 `sigchld-wnohang` 是 `fcntl-setlkw` 失败时没收走的子进程，那项检查现在不论成败都等它的子进程。`shadow-pidfd` 没有失败。

### 15.7 每个宿主要实现的

- Linux（今天）：`MmHost.share`（`mremap` 旧长度 0），`GuestWindowHost.release`（`munmap`），`LinuxEngine.fork`/`close`，`HostProc.end_alone`，捕获全部信号；`MmHost.file_keep`、`file_drop`（`F_DUPFD_CLOEXEC`、`fstat`、`close`）和 `unwritten`（pagemap 的第 61、62、63 位）。
- macOS AArch64（已做，只编译过，第 15.9 节）：提供者按地址空间分（`DarwinGuestSpace`，`host/darwin/window_memory.{h,c}`）；`MmHost.share` 是 `mach_vm_remap(copy=FALSE, VM_FLAGS_OVERWRITE, VM_INHERIT_SHARE)`，`MmHost.untouched` 是 `mincore`（`MINCORE_INCORE`、`MINCORE_PAGED_OUT` 都没有的页），`GuestWindowHost.release` 是 `mach_vm_deallocate`；arm64 引擎的 fork/close/rebind；`pthread_create`；宿主捕获全部信号、core 分发；worker 只填 `KernelInprocessOps`。
- iOS：同一个 Darwin 提供者，但只能用公开的 `vm_*` 调用（06 第 6.4.6 节第 5 条）。进程内 fork 的写时复制可以试 `vm_map(copy=TRUE)` 或 `vm_remap(copy=TRUE)`（推断，没有验证），不行就退回今天的整块拷贝。
- macOS x86-64（Rosetta，`worker/darwin_x86_64.c`）：没做。它没有窗口（guest 内存在宿主地址上，按 core/mm 的布局放：`host/darwin/memory_x86_64.c` 的 `DarwinX86Memory`），所以先要第 13 节那样的窗口：x86-64 翻译器的 `gs:` 窗口变体在 Rosetta 下能不能用（Rosetta 是否保留 GS 基址、`rdgsbase` 是否可用）没有查过，不行就要第 16.3 节那样的槽变体；内存提供者可以直接用 `window_memory.c`（`DarwinGuestSpace`，和 AArch64 共用）。之后要的和 AArch64 一样：x86-64 引擎的 `x86_shadow_thread_fork`/`close`/`rebind`（引擎共用，已有），`host/darwin/shadow_x86_64.c` 的宿主回调按进程找内存（今天也是静态的一个），worker 的线程对象按进程（像 `FixedProcess`），`darwin_guest.c` 那一层已经按进程分好了，直接用 `darwin_guest_process_new` 等。实例共享翻译的视图（第 15.8 节"共享翻译"）在 macOS 上也还没有宿主实现。
- Windows x64（第 16.7 节，wine 下测过）：窗口每个地址空间一份（`WindowsWindow`，`host/win32/window_memory.h`；`host/win32/memory.c` 从 `GuestMemory.window` 找到它）；`MmHost.share`（同一个 section 用 `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` 映射进子进程窗口的占位符）；`MmHost.untouched`（没提交的页，和读出来全零的页；见第 16.7 节为什么不用 `QueryWorkingSetEx`）；`GuestWindowHost.release`（先列出窗口里的每个分配，再逐个 `UnmapViewOfFile`/`VirtualFree(MEM_RELEASE)`）；线程 `_beginthreadex`；踢线程用已有的 `windows_thread_interrupt` 和 diverter；`HostProc.end_alone`（`windows_signals_set_end_alone`）。Windows ARM64 worker 只跟着改了窗口的接口（每个地址空间一份），没有填 `KernelInprocessOps`，只编译过。

### 15.8 现状（Linux x86-64，`--debug window=chunked`、`=linear`）

做了的：

- core：`kernel_inprocess_fork`、`kernel_inprocess_exec`、`kernel_inprocess_end`、`KernelInprocessOps`（`core/task/inprocess.{h,c}`）；`mm_fork_copy`、`MmHost.share`、`MmHost.untouched`、`guest_window_destroy`、`guest_window_close`（关掉的窗口留给下一个进程）、私有文件映射记下文件（`GuestRegion.file`、`MmFile`、`MmHost.file_keep`/`file_drop`/`unwritten`）（`core/mm`）；`KernelProcessSet`（`core/task/process_set.{h,c}`）；`kernel_process_fork_state`/`kernel_process_fork_release`、`kernel_process_end_request`/`kernel_process_end_apply`/`kernel_process_ending`、`HostProc.end_alone`（`core/task/sys_process.c`、`sys_signal.c`）；`kernel_objects_listed`（共享对象的持有按宿主进程里的内存计）；`/proc/self/maps`、`auxv`、`exe` 跟着调用的进程；`kernel_pidfd_cloning`；`guest_vdso_clock_detach`。`tests/core/test_mm.c` 测 `mm_fork_copy` 和区域里的文件（拆分、合并、移动、引用计数、fork 只拷写过的页），`test_guest_window.c` 测窗口的复用。
- 引擎：`x86_shadow_thread_fork`、`x86_shadow_close`、`x86_shadow_rebind`、`x86_shadow_fork_space`；每个引擎空间都用实例共享的翻译（下面"共享翻译"）；`aarch64_shadow_thread_fork`、`aarch64_shadow_close`、`aarch64_shadow_rebind`（`tests/arch/aarch64/engine_fork.c`，qemu-aarch64 的三种 CPU）；`LinuxEngine.fork`/`close`，关掉的引擎空间（连同它的代码 bank 预留）给下一个进程复用；故障处理先看出故障的线程自己的空间。
- 宿主：Linux 的窗口宿主有 `share`（`mremap` 旧长度 0）、`untouched`（`/proc/self/pagemap`）、`release`、`file_keep`/`file_drop`/`unwritten`（`F_DUPFD_CLOEXEC`，pagemap 的第 61 位）；macOS 的窗口宿主有 `share`（`mach_vm_remap` 不拷贝）、`untouched`（`mincore`）、`release`（只编译过，第 15.9 节）。信号：多进程时宿主全部捕获，终端的信号记在登记上由 relay 交给每个进程，从实例外来的给根进程。
- worker：只填 `KernelInprocessOps`（`process_new` 等七个）；vfork 子进程的 `_exit` 和被杀用 `kernel_vfork_exit`；多进程时不起 zygote；快照在登记里多于一个进程时拒绝。`--debug window-fork=host` 保留宿主 fork 作对比。普通模式（没有窗口）的路径没有变：fork 仍是宿主的写时复制 fork。
- 测试：`tests/linux/inprocess.c`（原生、宿主 fork、分块和线性窗口各跑一遍）：fork 加 wait、私有和 `MAP_SHARED` 内存、fork 加 exec 经管道、posix_spawn 和 vfork、双向信号、SIGKILL 和 SIGTERM 杀带线程的子进程、子进程的故障、带线程的 `exit_group`、48 个子进程各带一个孙进程、三进程管道；`spawn.c`、busybox sh 和 bash 的管道、命令替换、子 shell、被杀的后台任务也在窗口模式下跑（`shadow-inprocess-*`）。strace 确认这些运行里除了 broker 和第一个 worker 没有别的宿主 fork。`tests/linux/fork_file.c`（原生、普通模式、分块和线性窗口的进程内 fork、窗口加宿主 fork）：fork 前写过、`MADV_DONTNEED` 过、mprotect 过、mremap 移动过的私有文件映射，相邻的两个文件，fork 前后被写的文件（Linux 上子进程看到新内容）；相继在同一地址（arena 里和远在 arena 之外）映射、填写、跑代码的进程（fork 的和 posix_spawn 的）：后来的进程映射之前读那里会出错，映射后是零，跑的是自己的代码。之后 broker 也成了这个宿主进程里的一个线程（13-broker.md 第 13 节）：一个实例就是一个宿主进程，`shadow-inprocess-window-one-host-process` 沿 `/proc` 的父进程链数出来（之前是 2 个：broker 和 worker）。

共享翻译之前（`834c241`）的测量（`tests/perf/micro.c` 的 `proc.*`，静态 musl，`-b 1000`；4 核虚拟机，5 轮交错：原生、普通模式、分块窗口加宿主 fork（`--debug window-fork=host`，当时的 `ELFRUN_WINDOW_FORK=host`）、分块窗口加进程内 fork；中位数，µs）：

| 用例 | 原生 | 普通 | 窗口，宿主 fork | 窗口，进程内 | 进程内/宿主 fork | 进程内/普通 |
| --- | --- | --- | --- | --- | --- | --- |
| `proc.fork-exit-wait` | 99.6 | 1359 | 1496 | 1292 | 0.86 | 0.95 |
| `proc.fork-exec` | 188 | 2500 | 2534 | 2270 | 0.90 | 0.91 |
| `proc.posix-spawn` | 148 | 2421 | 2629 | 1566 | 0.60 | 0.65 |

对一个静态小程序，进程内的 fork 不比宿主的写时复制 fork 慢：要拷的只有碰过的页（`MmHost.untouched`）；没有它时 fork 要 6.1 ms（主线程 8 MiB 的栈整个拷贝）。posix_spawn（vfork 加 execve）省得最多：不拷贝内存，不建宿主进程。

shell 不一样。busybox sh（Alpine，动态链接的 musl）的循环，同一台机器、5 轮交错，每次迭代的 µs（中位数）：

| 循环 300 次 | 普通 | 窗口，宿主 fork | 窗口，进程内 | 进程内/宿主 fork |
| --- | --- | --- | --- | --- |
| `/bin/busybox true`（fork 加 exec） | 2916 | 3633 | 6830 | 1.88 |
| `(:)`（子 shell：fork、exit） | 2585 | 1982 | 3951 | 1.99 |

（原生的 busybox sh 把 `/bin/busybox true` 当作不 fork 的 applet 跑，没有可比的数字。）

进程内 fork 的时间去了哪里（同一循环，在 `core/task/inprocess.c` 里临时插桩，每次 fork 的平均 µs）：

| 部分 | µs | 性质 |
| --- | --- | --- |
| `process_new`：预留分块窗口和它的表、重用一个关掉的引擎空间 | 316 | 可改：窗口的预留可以留着给下一个进程（像引擎空间一样复用）。已做，见下面"窗口的复用" |
| `mm_fork_copy` | 910 | 部分固有：私有内存只能拷。可改的是私有文件映射里从没写过的页（busybox 和 musl 的代码、只读数据）：pagemap 第 61 位说它们仍是文件的页，子进程可以从同一个文件再映射，而不是拷。这要求区域记下宿主的文件和偏移（当时 `GuestRegion` 只有对象）。已做，见下面"私有文件映射从文件再映射" |
| `thread_fork`、`fork_state`、CLONE_CHILD_SETTID | 9 | |
| `start`：起宿主线程（含 1 MiB 的调度栈） | 221 | 小部分可改（线程复用） |
| 结束：进程表、关描述符（`end_kernel`） | 110 | 固有 |
| 结束：关引擎空间、还窗口（`release`） | 440 | 可改：同 `process_new`，复用窗口。已做（关引擎空间的部分没有改） |
| **子进程里的翻译** | 约 2000 | **可改，最大的一块**：子进程的引擎空间是空的，fork 之后要把父进程已经翻译过的 shell 代码重新翻译一遍，exec 的程序也从零翻译；宿主 fork 的子进程继承父进程的翻译（写时复制），zygote 起的 worker 经实例共享的 bank 拿到别的进程翻译过的代码 |

所以 fork 加 exec 慢一倍不是拷贝造成的：拷贝和窗口的建拆合计约 1.7 ms，子进程里重新翻译约 2 ms（总时间减去上面各部分）。

**共享翻译（已做）**：一个宿主进程里的每个引擎空间都用实例共享的 bank（27-shared-translations.md 第 12 节）。bank 的头和单元格是宿主进程里同一地址的，所以第一个引擎空间以外的每个用一个视图：同一组 bank 在另一个地址再映射一次，头和单元格是它自己的（`X86SharedBanks.view`，`host/linux/shadow_x86_64.c` 的 `shared_view_make`）。同一份代码要在每个视图里跑，共享代码就翻译成地址无关的（`X86TranslateRequest.position_independent`：按实例的 bank 地址翻译，绝对地址改成 RIP 相对，块头的入口地址由引擎换算），指纹里记着；窗口模式的代码经 GS 和 FS 寻址，本来就与窗口基址无关（分块窗口的表也经 GS）。fork 时 `x86_shadow_fork_space` 让子进程的引擎从父进程关于共享的记录开始（可以共享的区域、映像是否已扫描），子进程按需从索引采用父进程的共享块；父进程已经退出共享时子进程也不共享，直到它的下一个程序（不然子进程会重新扫描被父进程改过的映像，跑索引里旧字节的翻译）。私有翻译（JIT、可写页上的代码）仍各自翻译。exec 出来的程序和 fork 的子进程于是像 zygote 起的 worker 一样，在映像和文件的代码上直接用别的进程翻译过的块。

之后的测量（同一台 4 核虚拟机，Intel Xeon 2.1 GHz，别的任务也在跑，负载 2–9；每轮依次跑原生和两个构建（之前 `1889f75`、之后）的三种模式，5 轮交错，中位数，µs）：

| 用例 | 原生 | 普通 | 窗口，宿主 fork | 进程内，之前 | 进程内，之后 | 之后/之前 | 之后/宿主 fork | 之后/普通 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `proc.fork-exit-wait` | 91.4 | 1328 | 1314 | 1253 | 840 | 0.67 | 0.64 | 0.63 |
| `proc.fork-exec` | 177 | 2245 | 2598 | 2330 | 1360 | 0.58 | 0.52 | 0.61 |
| `proc.posix-spawn` | 137 | 2070 | 2413 | 1458 | 976 | 0.67 | 0.40 | 0.47 |
| busybox sh `/bin/busybox true` 300 次，每次 | – | 2915 | 3458 | 6237 | 3042 | 0.49 | 0.88 | 1.04 |
| busybox sh `(:)` 300 次，每次 | – | 1738 | 1868 | 3830 | 2226 | 0.58 | 1.19 | 1.28 |

（普通和宿主 fork 两列是之后的构建的；之前的构建在这两种模式下在噪声以内：`true` 2805 和 3353，`(:)` 1717 和 1801。）

fork 加 exec 现在比宿主 fork 快；子 shell 还慢约 20%：子进程的块要逐个从索引采用（每个约 1–2 µs，一次一把引擎锁），窗口和引擎空间的建拆、拷贝仍在（上表的 `process_new`、`release`、`mm_fork_copy`）。fork 时把父进程的共享块全部预先登记进子进程试过：每块约 450 ns，busybox sh 的 1600 个块要 0.7 ms，比子 shell 按需采用的几百个块还贵，没有采用。

**窗口的复用（已做）**：关掉的窗口像引擎空间一样留给下一个进程（`guest_window_close`，`core/mm/guest_window.{h,c}`）。放在 core 的 `guest_window.c` 而不是 `core/task/inprocess.c`：只有它知道窗口的表，知道怎样把一个用过的窗口变回新窗口的样子；它也是每个宿主的窗口提供者（Linux、macOS、Windows）共用的一层，提供者不用改，也不要新原语（还回落点用已有的 `GuestWindowHost.release`）。留着的窗口是宿主进程级的（`tools/globals.txt` 的 `host`），最多 `GUEST_WINDOW_KEPT`（8）个，多了的照旧还回；`guest_window_linear`、`guest_window_chunked_init` 先找同一提供者、同一种类（线性窗口同样大小，分块窗口同样的块和 arena）的窗口。
- 留着的窗口不留下上一个进程的任何东西：调用者先解除 guest 的所有映射（`linux_memory_destroy` 里的 `linux_memory_reset`，每一段回到预留：没有内容，访问出错），只有区域表空了（真的全解除了）才留，不然照旧还回。分块窗口 arena 之外的落点在关掉时还回，表项回到 `GUEST_WINDOW_NO_CHUNK`：从 reverse 表已建的页里找（和 `guest_window_destroy` 一样），不碰没建的页；arena 和它后面那一块的落点留着，表项就是新窗口会给的。翻译不按窗口记：引擎空间在窗口之前关掉，翻译跟着丢掉，窗口模式的代码在同类的任何窗口里都能跑（27-shared-translations.md 第 12 节）。
- 测试：`tests/core/test_guest_window.c`（关掉后留着、arena 外的落点还回而不建新的表页、别的种类不拿、同种类拿回来后与新窗口一样、最多留 8 个）；`tests/linux/fork_file.c` 的 `recycled`：fork 的和 posix_spawn 的进程相继在同一地址（arena 里，和 arena 外的 96 TiB）映射、填写、跑代码，后来的进程映射之前读那里出错，映射后是零，跑的是自己的代码。故意不解除映射就留窗口的构建在这里失败。

**私有文件映射从文件再映射（已做）**：见第 15.3 节"区域记下私有文件映射的文件"和 `mm_fork_copy`。busybox sh 的 fork 里拷贝的大部分是 busybox 和 musl 的代码和只读数据，从没写过，现在子进程从同一个文件映射它们。

插桩（同上法，在 `process_new`、`process_release`、`mm_fork_copy` 周围；busybox sh 的两个循环各 300 次，之前 `9705d42` 和之后交错各 3 轮，每次 fork 的平均 µs，范围）：

| 部分 | 之前 | 之后 |
| --- | --- | --- |
| `process_new` 里的窗口（`open_window`） | 128–310 | 1–3 |
| `mm_fork_copy` | 793–1289 | 178–267 |
| 结束：解除 guest 的映射（`linux_memory_reset`） | 56–154 | 47–68 |
| 结束：还窗口（`linux_memory_destroy` 的其余） | 90–187 | 9–16 |
| 结束：关引擎空间（`LinuxEngine.close`，没有改） | 106–159 | 118–202 |

（窗口本身的建拆在单独的程序里只要约 19 µs 和 6 µs；在 worker 里贵得多，是因为每次都改宿主的地址空间：和同时退出的上一个子进程的解除映射争同一把锁，并要打断别的线程刷新 TLB。）

测量（`tests/perf/micro.c` 的 `proc.*`，静态 musl，`-b 1000`；busybox sh 的两个循环各 300 次，每次的 µs；Intel Xeon 2.1 GHz 的 4 核虚拟机，和别的代理共用，它们的构建和 wine 测试一直在跑）。两次，都交错：第一次 5 轮，负载 6–12，每轮依次原生、之前（`9705d42`）、只有窗口复用、两者都有，各三种模式；第二次 7 轮，负载 12–18（原生 fork 慢到 7 倍），构建的次序每轮轮换。绝对数是第一次的中位数（普通和宿主 fork 两列是两者都有的构建的）；比值是每轮里同一用例两个构建之比的中位数（同一轮里负载相近），写成"第一次 / 第二次"。

| 用例 | 原生 | 普通 | 宿主 fork | 进程内，之前 | 进程内，窗口复用 | 进程内，两者 | 复用/之前 | 两者/复用 | 两者/之前 | 两者/宿主 fork | 两者/普通 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `proc.fork-exit-wait` | 101 | 1234 | 1259 | 1836 | 1314 | 816 | 0.72 / 1.00 | 1.21 / 0.76 | 0.77 / 0.78 | 0.66 / 0.57 | 0.69 / 0.52 |
| `proc.fork-exec` | 191 | 2458 | 2183 | 2372 | 1446 | 1235 | 0.79 / 0.95 | 0.96 / 1.03 | 0.98 / 1.00 | 0.56 / 0.54 | 0.56 / 0.66 |
| `proc.posix-spawn` | 134 | 2200 | 2729 | 1804 | 1005 | 1266 | 0.86 / 1.06 | 1.19 / 0.85 | 1.13 / 0.92 | 0.46 / 0.52 | 0.46 / 0.58 |
| sh `/bin/busybox true` | – | 2744 | 3189 | 3793 | 3261 | 1931 | 0.91 / 1.06 | 0.69 / 0.70 | 0.63 / 0.78 | 0.65 / 0.63 | 0.70 / 0.68 |
| sh `(:)` | – | 1644 | 1754 | 2770 | 2339 | 1258 | 0.99 / 1.07 | 0.54 / 0.61 | 0.60 / 0.64 | 0.72 / 0.73 | 0.76 / 0.77 |

窗口复用本身在端到端的数字里分不出噪声（第一次 0.72–0.99，第二次 0.95–1.07；没有改动的普通模式在两次里也差到 ±20%），插桩里它每个进程省下约 0.35 ms（建窗口约 250 µs，还窗口约 110 µs）。私有文件映射从文件再映射在 busybox sh 上省得最多（`true` 0.69 / 0.70，`(:)` 0.54 / 0.61）；`proc.*` 是静态小程序，几乎没有要拷的文件页，在噪声以内。两者合起来，进程内 fork 的 busybox sh 循环比宿主 fork 快（0.63–0.73），也比普通模式快（0.68–0.77）；之前子 shell 比宿主 fork 慢（上表：`(:)` 1.19）。

还没做的（按重要性）：

1. **子进程采用块的代价**：按需采用每块要进一次引擎、取一次锁、建一条 `X86Block`（`record_block`）。可以更便宜的：批量采用父进程最近跑过的块（要记下"最近"），或让查找表在没有块记录时也能指向共享块（要处理链接：`link_if_free` 找不到记录就不链接）。
2. **fork 和结束里剩下的**：关引擎空间（约 150 µs，`x86_shadow_close` 的 `reset_all`）；起宿主线程（约 220 µs，可复用线程）；`mm_fork_copy` 剩下的约 0.2 ms 是匿名内存碰过的页和写过的文件页的拷贝，加每段一次 pagemap 的读（每次 `open` 一次 `/proc/self/pagemap`）。父进程不能读（`PROT_NONE`）的私有页子进程拿不到父进程写的字节（文件映射得到文件的内容，匿名内存得到零）：要临时让宿主页可读，或者用 `process_vm_readv` 一类的宿主原语。
3. **macOS 和 Windows 的 worker**：填 `KernelInprocessOps`。macOS AArch64 已做，只编译过（第 15.9 节），要在 Apple Silicon 上按那里的清单验证；Windows x64 已做（第 16.7 节，wine 下测过），Windows ARM64 的窗口宿主已是每个地址空间一份，worker 还没填。arm64 引擎的回调已有；arm64 引擎的实例共享翻译已有（27-shared-translations.md 第 15 节），macOS 上只编译过。macOS 和 Windows x64 的 x86-64 引擎拿到了视图和地址无关的翻译（引擎是共用的），但它们的宿主不给视图（只有第一个引擎有共享 bank），只编译过。窗口的复用在那里不用改什么（`guest_window_close` 是 core 的），但留着的窗口占着地址空间（Linux 上一个分块窗口约 97 GiB 的预留，最多 8 个）：地址空间少的宿主（iOS）要让提供者定留几个；私有文件映射在那里要补 `file_keep`、`file_drop`、`unwritten`，不然 fork 照旧全拷。
4. **已知差别**（第 15.6.1 节的盘点）：CPU 时间（`RUSAGE_SELF`、`times`、`CLOCK_PROCESS_CPUTIME_ID`）是宿主进程合计，进程内子进程不进 `RUSAGE_CHILDREN`；宿主文件的 POSIX 记录锁按宿主进程记；vDSO 页只刷新一个进程的；tmpfs 节点的可写映射标记按持有者记（第 15.6 节）；一个继承来的 signalfd 读的还是创建它的进程的信号；几个 guest 进程同时改继承来的同一个 epoll 的本地 watch 没有共同的锁。
5. 窗口模式下已有、和本节无关的问题（`30a0bfc` 上就有）：`lea disp(%rsp), %rsp` 翻译错，之后的 `pop` 以 #SS 结束（宿主报 SIGBUS）。最小复现是一个静态程序执行 `push $42; sub $8, %rsp; lea 8(%rsp), %rsp; pop %rax`；`/usr/local/bin/python3.13`（BOLT 过的非 PIE 程序，`visit_decref` 里有这条指令）在窗口模式下直接跑就以 SIGBUS 结束，`bash -c 'python3 ...'` 按 PATH 先找到它。`arch/x86_64/window.c` 对 LEA 只特殊处理了 `lea r, [rsp+…]`（r 不是 RSP，`emit_lea_from_rsp`）和 `lea rsp, [r+disp]`（r 不是 RSP，`emit_rsp_fast`），`lea rsp, [rsp+disp]` 落进 `emit_rsp_value` 的通用路径。按契约，基于 RSP 的地址计算在宿主地址上照原样做就对（和 push/pop 一样），所以 `lea rsp, [rsp+disp]`（没有 index）应该原样发出（`X86_WINDOW_PLAIN`）。翻译器的修正另做，并更新 `test_digest`。
### 15.9 macOS AArch64（`ELFRUN_WINDOW=chunked`、`=linear`；只编译过）

和 Linux 一样，worker 只填 `KernelInprocessOps`，流程全在 core（`kernel_inprocess_fork`、`_exec`、`_end`）；这几个回调和引擎在内核层眼中的样子在 `host/darwin/aarch64_guest.c`，macOS worker（`worker/darwin_aarch64.c`）和 iOS worker（`worker/ios_aarch64.c`，总是进程内，06-hosts.md 第 6.4 节）共用。开关和 Linux 一样：有窗口就开，window-fork=host 还用宿主 fork；macOS 的命令行还不是共用的那一份，所以它们仍是启动器传给 worker 的 `ELFRUN_WINDOW`、`ELFRUN_WINDOW_FORK`，由 worker 拼成开关的文本再用共用的解析（第 16 节开头的"开关"）；能 checkpoint 的或恢复出来的 worker 不开（它们本来就不 fork）。`check_build` 的 B、G 能编译链接；没有在 Mac 上跑过任何一行。

原来按"一个宿主进程一个 guest 进程"写的静态变量，按归属分开：

| 层 | 每个 guest 进程一份 | 宿主进程一份 |
| --- | --- | --- |
| 内存（`window_memory.{h,c}`、`guest_advice.c`） | `DarwinGuestSpace`：`GuestMemory`、窗口的表、loader 的落点、私有文件映射留着的文件（`DarwinAdvice`）；`darwin_space_init_like` 建同类同大小的空窗口，`darwin_space_destroy` 还回它，`darwin_space_forked` 把落点和留着的文件给 fork 子进程（子进程里丢弃私有文件映射的页，读到的是文件，和 Linux 一样） | `GuestWindowHost`（页大小）、留着的文件描述符表（按 inode 共用，引用计数）、checkpoint 预留（固定地址，只能一个） |
| 内核层（`darwin_guest.c`，两个 macOS worker 共用） | `DarwinGuestProcess`：`KernelProcess`、描述符表和文件状态、`GuestHost` 和 sockets、break、资源限制、线程表、信号 relay 线程 | mount 表的宿主目录、broker、进程锁、宿主子进程（宿主 fork 才有）、vfs（`/proc/self` 经 `kernel_current` 找进程）、egress、`snapshot_mappings`（只有根进程能 checkpoint） |
| 引擎宿主（`fixed_native.c`） | `FixedProcess`：它的 `DarwinGuestSpace`、引擎空间和 `AArch64ShadowHost`（内存、窗口、`fixed_bias`）、活线程数、第一个线程 | 进程锁和条件变量、CPU 模型、统计、关掉的引擎空间（给下一个进程 `aarch64_shadow_rebind`）、待 join 的结束线程 |

一个调用怎样找到自己的进程：`darwin_guest.c` 经 `kernel_current`（vfork 子进程沿 `kernel_vfork_parent` 找到它跑在其线程上的进程，`owner_of`），没有当前任务（启动、根进程的装入）时是根进程；`fixed_native.c` 经任务的内存（`DarwinGuestSpace.owner`），vfork 子进程和父进程共用内存，也就共用引擎。引擎回调 `protect`/`protect_shared` 不带空间：用运行线程的进程（结束一个进程时由释放它的线程临时指定）。

锁：所有 guest 进程共用一把宿主锁（`KERNEL_LOCKS_HOST`，原来的进程锁，同时是引擎锁）。fork 的线程持着它，所以新进程的第一个线程起来后等它放开再跑（core 的 `start` 在 HOST 模式不另外加锁）。进程单独结束时 `kernel_inprocess_end` 要在不持锁时调（它先从 `KernelProcessSet` 拿掉进程，等可能读到它的 relay 走完，而 relay 要这把锁），然后自己用 `kernel_lock_host` 拿锁（core 的改动，Linux 的 FINE 模式下什么都不做；后来 macOS 也是 core 的锁，HOST 模式和 `kernel_lock_host` 已删，见 06-hosts.md "Darwin 的锁"）；`process_release` 在锁外被调，`fixed_native_process_release` 自己拿锁。

信号：宿主的处理函数整个宿主进程一张。多进程时 `route_signal` 不再设 `SIG_IGN`（一个进程的处理方式不是别的进程的）；宿主进程自己发给自己的（`si_pid == getpid()`）给被打断线程所在的进程，别的（实例外来的）给根进程；门铃的 relay 是 `kernel_process_set_relay`；`HostProc.end_alone` 是 core 的 `kernel_inprocess_end_signal`；每个进程有自己的 relay 线程（signalfd 再看一遍、踢能收信号的线程），进程结束时 join。子进程的 SIGCHLD 信箱按进程收（实例服务线程对每个进程各收一次，`wait` 收调用者自己的）。`instance_shared.c` 不再"导入"宿主是本宿主进程的记录的结束（进程内的子进程由 core 结束，问 supervisor 会把整个宿主进程当成结束了）。

单独结束：`exit_group`、`fatal`（引擎不能继续，例如跳到不可执行的地址）、宿主故障而 guest 不能接（没有处理函数或被阻塞），对根进程以外的进程都只结束这个进程：`kernel_process_end_request` 加 `kernel_process_end_apply`，别的线程在到达内核时结束。到达内核有两处：系统调用的出口（`task->exiting` 时走线程结束），以及安全点。安全点在引擎里，原来不看 `exiting`：一个不做系统调用的循环线程永远不结束（macOS 上另一个线程的 execve 也是这样）。引擎加了一个可选回调 `AArch64ShadowHost.ended`，安全点之后任务在 `exiting` 时调它（持锁，不返回）；Windows ARM64 worker 不设它，行为不变。最后一个线程放开锁后调 `kernel_inprocess_end`，再由 `process_release` 关引擎空间（留给下一个进程）、还窗口、停 relay、释放对象。

线程的存储：原来结束的线程是 detach 的、存储（调度栈、信号栈）不释放；进程内 fork 每次都起新线程，不释放就每次漏几百 KiB。现在 worker 起的线程不 detach，结束时挂到待 join 的表上，下次分配线程状态时（持锁）join 再释放；进程的第一个线程的存储是 core 的第一个任务，进程结束时才挂上去。

还缺的、已知的差别：

- 宿主的终端信号（^C）只给根进程：macOS worker 没有 Linux 那样的"宿主终端"记录（`kernel_terminal_inherit`、`kernel_process_set_terminal`），前台管道里的进程内子进程收不到。
- ~~epoll 的 registry 绑着根进程的描述符表，macOS 的进程内子进程因此没有 `epoll_*` 和 `eventfd`（`GuestHost.events` 置空）~~：已修（第 15.6.1 节），registry 是宿主进程的，每次调用带调用者的表；子进程照常用它。
- `start` 失败（起宿主线程失败）时 core 在持锁的线程里调 `kernel_process_set_remove`，若这时 relay 正在等这把锁，会死锁（Linux 的 FINE 模式没有这个问题）；只在 `pthread_create` 失败时发生。
- vfork 子进程里的 `fatal` 结束的是它跑在其线程上的那个进程（非根时），不是 vfork 子进程自己。
- arm64 引擎没有实例共享的翻译（第 15.5 节），进程内的子进程都从零翻译。
- 性能：没有数字（Linux 上的测量见第 15.8 节）。

在 Apple Silicon 上要验证的（还没跑过）：

1. 构建：`sh runtime/build.sh /tmp/vm`（得到 `/tmp/vm/elfrun` 和 `ELFRuntimeWorker`）。Alpine aarch64 minirootfs 解到 `/tmp/a64`。测试程序：`zig cc -target aarch64-linux-musl -O1 -static tests/linux/inprocess.c -o /tmp/a64/inprocess`，`zig cc -target aarch64-linux-musl -O1 -static tests/linux/spawn.c -o /tmp/a64/spawn`（两个都在 Linux 原生下先跑过，全部通过）。
2. fork 加 wait、fork 加 exec、posix_spawn、双向信号、SIGKILL/SIGTERM 杀带线程的子进程、子进程的故障、带线程的 `exit_group`、48 个子进程各带一个孙进程、三进程管道：对 `W` 取 `chunked` 和 `linear` 各跑一次 `ELFRUN_WINDOW=$W /tmp/vm/elfrun run --rootfs-rw /tmp/a64 /inprocess /inprocess`，打印 `PASSED`、退出 0；`ELFRUN_WINDOW=$W /tmp/vm/elfrun run --rootfs-rw /tmp/a64 /spawn` 打印 `PASSED`。再用 `ELFRUN_WINDOW=$W ELFRUN_WINDOW_FORK=host` 各跑一次，结果一样（宿主 fork 的对照）。
3. busybox sh 的管道、命令替换、子 shell、被杀的后台任务、并发子 shell：`ELFRUN_WINDOW=$W /tmp/vm/elfrun run --rootfs-rw /tmp/a64 /bin/busybox sh -c 'i=0; while [ $i -lt 50 ]; do i=$((i+1)); x=$(echo $i); done; echo $x; echo abc | tr a-z A-Z | cat; (exit 3); echo sub=$?; sleep 5 & kill $!; wait $!; echo killed=$?; for j in 1 2 3 4; do (echo c$j) & done; wait; echo done'`，输出里有 `50`、`ABC`、`sub=3`、`killed=143`、`done`（`c1`–`c4` 的顺序不定），两种窗口都是。
4. 宿主进程数：在另一个终端里，上一条跑着的时候（把 `sleep 5 & kill $!` 换成 `sleep 5 | sleep 5 & sleep 4`）执行 `pgrep -x ELFRuntimeWorker | wc -l`，是 1；`ELFRUN_WINDOW_FORK=host` 时大于 1。`sudo dtruss -f -t fork /tmp/vm/elfrun run ...`（或 `sudo fs_usage -f exec`）看不到 worker 的 fork/vfork/posix_spawn。
5. 信号和 kill：`ELFRUN_WINDOW=$W /tmp/vm/elfrun run --rootfs-rw /tmp/a64 /bin/busybox sh -c 'sh -c "while :; do :; done" & p=$!; sleep 1; kill -TERM $p; wait $p; echo term=$?; sh -c "trap \"echo got; exit 7\" USR1; while :; do sleep 1; done" & q=$!; sleep 1; kill -USR1 $q; wait $q; echo usr1=$?'` 打印 `term=143`、`got`、`usr1=7`（第一个子进程在不做系统调用的循环里，靠安全点的 `ended` 结束）。从宿主发：`ELFRUN_WINDOW=$W /tmp/vm/elfrun run ... /bin/busybox sh -c 'sleep 30 & wait'` 运行中 `kill -TERM <ELFRuntimeWorker 的 pid>`，根进程（sh）收到 SIGTERM、整个运行结束。
6. 故障和 fatal：`printf 'int main(){*(volatile int*)8=1;}' | zig cc -target aarch64-linux-musl -static -x c - -o /tmp/a64/segv`，`ELFRUN_WINDOW=$W /tmp/vm/elfrun run --rootfs-rw /tmp/a64 /bin/busybox sh -c '/segv; echo status=$?; echo after'` 打印 `status=139` 和 `after`（子进程单独结束，shell 还在）。
7. 线程存储回收：`ELFRUN_WINDOW=$W /tmp/vm/elfrun run --rootfs-rw /tmp/a64 /bin/busybox sh -c 'i=0; while [ $i -lt 2000 ]; do i=$((i+1)); /bin/true; done; echo ok'` 打印 `ok`，期间 `ps -o rss= -p <ELFRuntimeWorker 的 pid>` 不随次数线性增长（`vmmap --summary` 看 `VM_ALLOCATE` 也不线性增长）。
8. 回归：不设 `ELFRUN_WINDOW` 时第 13 节的 madvise 和 checkpoint 清单照旧通过（这些改动对单进程不改行为）；`ELFRUN_WINDOW=chunked` 下多线程程序的 execve（`tests/elf-runtime` 里有的）也照旧，因为安全点现在会结束 `exiting` 的线程。

## 16. Windows 上的窗口（实验性，`--debug window`）

两个 Windows worker 都能把进程的内存放进窗口，开关和语义与 Linux、macOS 一样，默认关闭。

**开关（每个宿主都一样）。** `vmia run`（和 `vmia restore`）的 `--debug window=linear[:GIB]|chunked[:ARENA_GIB[:SHIFT]]` 和 `--debug window-fork=host|inprocess`，和别的调试开关一样经共用的命令行（`cli/command.c` → `RunSpec.debug`）到 worker：Linux 上直接在内存里，Windows 上在 worker 选项的 section 里（`WindowsWorkerOptions.debug`），iOS 上在外壳给的 `RunSpec` 里。语法只在一处解析：`core/instance/window_setting.{h,c}`（`window_setting_parse`、`window_setting_from_debug`，开关表 `window_debug_options` 由每个 worker 列进自己的 `instance_debug_options`），得到 `WindowSetting`（种类、线性窗口的大小或分块窗口的 arena、块大小、`fork_host`）；宿主只把它变成窗口（`linux_memory_init_window`/`_chunked`、`windows_window_open`、`darwin_space_init_linear`/`_chunked`），能不能做到（预留不下、x64 Windows 没有分块变体）由宿主拒绝。放在 core 而不是 `cli/`：macOS worker 和 iOS worker 不链接命令行，Windows x64 的 fork 子进程要从继承来的调试开关里重新读同一个设置（`ForkProcess` 不再单带窗口的文本）。默认值各宿主相同（64 GiB、块 2^30），只有 iOS worker 不给 `--debug window` 时用自己的 `chunked:8:30`（app 的地址空间小），而且拒绝 `window-fork=host`（没有宿主 fork）。Windows 的 launcher 不再读任何 `ELFRUN_WINDOW*`，`WindowsWorkerOptions.window` 删掉了；`tools/wine_smoke.sh` 用自己的 `WINDOW`、`WINDOW_FORK` 变量把开关加到每个 `vmia run` 上，`tests/migrate/run.sh` 的窗口矩阵直接写 `--debug window`。

**macOS 也一样了。** macOS 的 `vmia` 是共用的命令行（[31-cli.md](31-cli.md) 第 4 步），`--debug window…` 经 `WorkerSpec` 到 worker，`worker/darwin_aarch64.c` 用 `window_setting_from_debug` 读；原来把 `ELFRUN_WINDOW*` 拼成开关文本的 `window_from_environment` 和 `host/darwin/process.c` 的转发都删掉了。第 15.9 节和第 13 节的 macOS 验证步骤里的 `ELFRUN_WINDOW=$W /tmp/vm/elfrun run --rootfs-rw ROOT` 今天写作 `/tmp/vm/vmia run --debug window=$W --root ROOT`（只编译过）。

### 16.1 内存提供者（`host/win32/window_memory.{h,c}`，两个 worker 共用）

- `GuestWindowHost` 的原语都在占位符上：整个窗口（线性窗口的大小，分块窗口的 arena 和每次 64 GiB 的落点组）一次用 `VirtualAlloc2(MEM_RESERVE | MEM_RESERVE_PLACEHOLDER)` 预留，对齐靠先多预留、再拆掉头尾。分块窗口的表页按视图的粒度（64 KiB）懒建：一个 section 先在别处映射、填满 `GUEST_WINDOW_NO_CHUNK`，再用 `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` 一次换掉表里那一页的占位符，别的线程看到的要么是会出错的占位符，要么是整页。
- guest 的映射仍由 `host/win32/memory.c` 管，没有再写一份：窗口模式下它的函数一律用 guest 地址，Win32 调用前换算成宿主地址（`host_of`），`next_run` 在窗口片段的边界处截断（块至少 2 MiB，一个粒度不会跨片段）。没有窗口时，“空闲地址空间”在窗口里就是窗口的占位符：私有映射的粒度用 `MEM_REPLACE_PLACEHOLDER` 换成 guest 的预留，共享映射的粒度合并成一个占位符再由视图替换；guest 交还的变回占位符（`MEM_PRESERVE_PLACEHOLDER`，大小必须写明，0 不行），能合并的和相邻占位符合并（同一次预留里的才能合并，跨预留的 wine 拒绝，不影响正确性）。`VirtualQuery` 分不出占位符和预留，所以由映像和 loader 的两张表说哪些是 guest 的。
- loader 的内存（栈、vDSO，`windows_guest_alloc`）放在窗口的 arena 里，位置由 core 的 `mm_place_in` 按窗口布局算；fork 子进程在父进程的 guest 地址上重新预留并填内容（`windows_reserve_at`、`windows_copy_to_guest`）。execve 在旧映像旁边建新映像时，loader 不复用自己已有的预留（新 vDSO 曾落进旧 vDSO 的预留，跟着旧映像一起被释放）。
- 测试：`tests/windows/test_window_{linear,chunked}.c` 在 wine 9.0 下通过（arena 内放置、mprotect、打洞、固定地址、共享视图、mremap、arena 外的块、loader 内存，以及 guest 交还的地址空间始终不是空闲的）。

### 16.2 Windows ARM64（`host/win32/shadow_aarch64.c`，只编译链接过）

和 macOS AArch64 worker 一样：`AArch64ShadowHost.window` 决定翻译模式，x27 放窗口基址或 delta 表，线程 attach 之后才用 `aarch64_set_guest_sp` 设 SP；向量化异常处理补表页、把写监视的宿主地址换成 guest 地址，翻译代码的其他访问错误用 `aarch64_shadow_defer_fault` 留到安全点（x28 是线程状态），由 `raise_window_fault` 按 guest 地址归类为 `SEGV_MAPERR`/`SEGV_ACCERR`。这台机器上没有 Windows ARM64，check D 只能编译链接。

### 16.3 Windows x64：TEB 槽变体（`X86_WINDOW_SLOT`）

GS 是 TEB，没有设置 FS 基址的 API，所以 Linux 的 `gs:` 前缀用不了。第 4.2 节测过的 `reg`（保留 r15）的原型分支已经不在了；先实现并测量的是 TEB 槽变体（后来 `reg` 重新实现，测下来更便宜，成了默认，见第 16.8 节；槽变体用 `--debug window-variant=slot` 选）：窗口基址放在 TEB 的一个 TLS 槽里（`TlsAlloc` 的前 64 个槽在 `gs:[0x1480 + 8 * index]`），每个跑 guest 代码的线程先 `TlsSetValue`。翻译代码照旧经 GS 找线程状态（普通的 trampoline），内存操作数走分块窗口的那条路：借一个寄存器，delta 是一次 `mov r, gs:[slot]`（不查表，块号是空操作，reverse 是 `-base`）。由 `X86TranslateRequest.window_slot`/`X86ShadowHost.window_slot` 按宿主选择；Linux 的 GS 变体和普通模式的输出逐字节不变（`test_digest`）；`test_window` 的全部用例和 5000 条随机指令在槽模式下都与普通模式一致。共享翻译的指纹带上 `window_slot`，所以不同变体的翻译不会互相复用。分块窗口在 x64 Windows 上还没有：查表需要表基址和块号两个寄存器，现在拒绝（“a chunked guest window has no x86-64 variant on Windows yet”）。

wine 9.0 下线性窗口（当时的 `ELFRUN_WINDOW=linear`，今天的 `--debug window=linear`）：smoke 279 项通过，失败的是已知的 5 项加上线性窗口固有的 `mmap-high-hint`、`mmap-high-noreplace`；dlopen、statwalk、isa、timers、xstate、fuse、unix、shm、spawn、cred、scope、两种 overlay 都通过；escape 除 `far_jmp_compat`（窗口里 32 位代码是 SIGILL）外都通过。fork、vfork+exec、execve、管道都能用（fork 仍是新宿主进程，窗口随子进程重建）。

### 16.4 测量（交错，`taskset -c 2`，7 轮中位数）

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

### 16.5 结论

- TEB 槽变体在访存密集的代码上贵：CPython +125–156%，qsort +90%，和 Linux 上的分块窗口同一量级（第 14 节，`cpu.py-calls` +190%）。原因相同：每次访问借一个寄存器，要存、取、再取 TEB 槽，三次额外的内存访问压在依赖链上。
- 第 4.2 节的 `reg`（保留 r15）在 CPython 上是 +20–22%、`cpu.interp` +41%，`[base+disp]` 不多指令。即使考虑到测量条件不同（另一台机器、基址为 0），差距也远大于噪声。**所以 x64 Windows 上更便宜的是 `reg`，TEB 槽不是赢家。** 槽变体留下来作为能跑的实现（正确性、迁移、内存提供者都由它验证过），不是性能上的选择。
- 下一步，按顺序：(1) ~~在 x64 上实现 `reg` 变体（r15 保留，改名表，`X86_WINDOW_REG`），与槽变体在 wine 下交错对比，再决定默认~~ 已做，`reg` 比槽变体便宜，成了默认（第 16.8 节）；(2) 槽变体的便宜改进：块内活跃性分析，借用的寄存器在后面被整体写掉时不存不取（第 14 节第 2 项），对槽和分块窗口都有用；(3) x64 Windows 的分块窗口（槽里放表基址，需要第二个借用寄存器）。
- 第 12 节的建议不变：Windows 的进程创建先靠 20 的推测和 worker 池；窗口在 Windows x64 上的每条指令税目前高于第 0 节的估计。

### 16.6 快照跨模式、跨宿主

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

### 16.7 Windows x64：一个宿主进程里的多个 guest 进程（`--debug window=linear`）

和 Linux 一样（第 15 节）：窗口模式下 fork 在本宿主进程里建子进程，vfork 子进程的 execve 在本宿主进程里的新 guest 进程中开始；流程是 core 的（`kernel_inprocess_fork`/`_exec`/`_end`），`host/win32/shadow_x86_64.c` 只填 `KernelInprocessOps`。Windows 上这一步的意义比 Linux 大：宿主 fork 是从快照起一个新 worker（`spawn_child`），Windows 上 26–70 ms，wine 下约 100 ms。`--debug window-fork=host` 保留宿主 fork 作对比（fork 子进程从继承来的调试开关读同一个设置）；从快照恢复的进程也用宿主 fork。只有线性窗口（TEB 槽或 reg 变体，第 16.3、16.8 节）；分块窗口在 x64 Windows 上本来就没有。

改了什么：

- **worker 不再假定一个宿主进程一个 guest 进程**：原来的静态 `worker` 里属于 guest 进程的部分（`KernelProcess`、映像和内存、引擎、描述符表、`KernelFiles`、程序、futex 表和 futex words、`GuestHost`、`GuestSockets`、第一个线程）搬进 `WorkerProcess`，代码从任务的进程找到它（`worker_process`，按内存，vfork 子进程用父进程的）。`worker` 里剩下的是宿主进程级或实例级的：实例、mounts、CPU 和指令策略、引擎列表、窗口设置、进程集合。剩下的静态：代码 bank（宿主进程级）、共享 bank（只给根进程的引擎，见下）、`window_tls`（所有线程同一个 TLS 槽，每个线程写自己进程的窗口基址）、diverter（一个线程，轮流处理所有引擎）、快照用的 `snapshot_process`/`restoring`（只有根进程，多进程时拒绝快照）、宿主 fork 路径的 `ForkProcess`/`ForkThread`（宿主 fork 只在单进程时发生）。`host/win32/threads.c` 的线程登记数的是"同一块内存里的线程"（`windows_thread_remove` 的返回值），`signals.c` 的等待和广播本来就是宿主进程级的。
- **窗口每个地址空间一份**：`WindowsWindow`（`window_memory.h`）含表、loader 的预留列表和设置；`memory.c` 原来经全局 `windows_window()` 找窗口和 `loader_allocations`，现在从 `GuestMemory.window` 找（`windows_window_of`），`windows_guest_free`、`windows_reserve_at`、`windows_copy_to_guest`、`windows_commit`、`windows_reservation_of`、`windows_memory_untouched`、`windows_release_allocations`、`windows_allocations_keep` 都带上内存。ARM64 worker 和 `tests/windows` 跟着改了接口。
- **宿主原语**：`MmHost.share`：子进程的视图用父进程视图的 section（复制一个句柄），同样的粒度和偏移，先全部无访问，再按区域给权限（同一视图的多个区域只映射一次）。`MmHost.untouched`：没提交的页一定是零；提交了的页读一遍，全零的也算（子进程的新内存读出来也是零）。没有用 `QueryWorkingSetEx`：不在工作集里的页可能是从没碰过，也可能是写过后被修剪到 standby 列表的页，二者分不出来，按它跳过拷贝会丢数据（这一点在真 Windows 上成立，wine 下没有修剪，测不出来）。`GuestWindowHost.release`：先列出窗口里的每个分配（视图、预留、占位符），再逐个释放；边查边放是错的，先放掉的地址空间会立刻被别的线程拿走（另一个 guest 进程的新窗口），后面的查询会把它也放掉（wine 下 fork 循环里出现过，子进程的 `mm_fork_copy` 以 ENOMEM 失败）。
- **引擎**：每个 guest 进程一个引擎空间（`WindowsEngine`，`X86ShadowHost.context`），结束的进程关掉的引擎给下一个进程（`x86_shadow_close`/`x86_shadow_rebind`）。fork 用 `x86_shadow_fork_space` 和 `x86_shadow_thread_fork`。diverter 和没有 guest 线程的写故障要遍历所有引擎：遍历不能拿着锁做（diverter 在 `pause_unlocked` 里等某个引擎的线程，那线程可能在等这把锁，wine 下实际死锁过），所以每个引擎有使用计数，关引擎时先标记 `closing`、等计数归零、再 `x86_shadow_close`，`process` 指针到关完才清（不然 diverter 的 `unlock_memory` 读到空指针，wine 下出现过）。共享翻译只有根进程的引擎有（第 15.8 节的视图 Windows 宿主还不给），子进程从零翻译。
- **单独结束**：根进程以外的进程，最后一个线程结束时 `kernel_inprocess_end`，再关引擎、放映像、关窗口；`exit_group` 和默认动作经 `kernel_process_end_request`/`_apply`（`HostProc.end_alone`），线程在系统调用出口和安全点看到 `exiting` 结束。vfork 子进程的 `_exit` 和被杀本来就只在进程表里结束。
- **留着的窗口**：wine 下预留一个窗口的代价和窗口大小成正比（wine 按页记保护，拆分和合并占位符也按剩下的大小算），64 GiB 的窗口一次 fork 光建拆窗口就要 10 ms 以上。结束的进程的窗口用 core 的 `guest_window_close` 留给下一个进程（`windows_window_close`：loader 的预留放掉，整个窗口必须只剩占位符才留，否则 `guest_window_destroy`）。真 Windows 上预留是 O(1)，这一步主要是为 wine；最多留 `GUEST_WINDOW_KEPT` 个，64 GiB 的线性窗口每个 68 GiB 地址空间，Windows 有 128 TiB，不是问题。
- **core 的两处**：`kernel_process_fork_state` 不再覆盖宿主已经给子进程的 futex words（Windows 每个进程有自己的 futex 表，私有 key 是地址，两个进程同一地址不能进同一张表）。FUSE 设备的 `FUSE_DEV_IOC_CLONE` 和 `BACKING_OPEN` 查描述符用调用线程的表（`KernelTask.syscall_host`；`core/fs/fuse/dev.c`）：devfs 是宿主进程级的，原来记的是根进程的表，子进程里的 FUSE ioctl 查错表（poll、epoll、eventfd 的同类问题由 `682ebd8` 修了）。

测试（wine 9.0）：`tools/wine_smoke.sh` 在线性窗口（进程内；当时的 `ELFRUN_WINDOW=linear`，今天的 `WINDOW=linear sh tools/wine_smoke.sh`）下 278–280 项通过，失败的是已知的 6 项（窗口固有的 `mmap-high-*` 在内）加偶发的 `sigchld-once`（负载下 40 轮里有 1 轮没看到 SIGCHLD，宿主 fork 模式同样出现）；FUSE、AF_UNIX、shm、spawn、cred、scope 都过，scope 除了 `signalfd-fork`、`signalfd-scm`（第 15.8 节已知差别：继承来的 signalfd 读的是创建它的进程的信号）；宿主 fork 的对照是 `WINDOW_FORK=host`（每个 `vmia run` 带上 `--debug window-fork=host`）。`tests/linux/inprocess.c`（fork 加 wait、私有和 `MAP_SHARED` 内存、fork 加 exec 经管道、posix_spawn 和 vfork、双向信号、SIGKILL 和 SIGTERM 杀带线程的子进程、子进程故障、带线程的 `exit_group`、48 个子进程各带一个孙进程、三进程管道）在窗口进程内模式下连续 9 次通过，宿主 fork 和普通模式也通过；`tests/linux/spawn.c` 通过；300 次 fork 加 wait 的循环连续 10 次通过；busybox sh 的循环、命令替换、管道、子 shell、被杀的后台任务（`killed=143`）和后台子 shell 都对（`tr`、`cat` 这种 Alpine 的符号链接命令在 Windows worker 下普通模式也找不到，与本节无关，测试里用 `busybox tr`）。运行中的宿主进程数（winedbg 的 `info proc`）：进程内模式 2 个（launcher/broker 和一个 worker），宿主 fork 模式同一脚本 7 个。`tests/windows/test_window_{linear,chunked}.c` 加了"fork 进同一宿主进程的第二个窗口"（私有拷贝、共享相同、第二个窗口整个还回去）。

测量（wine 9.0，4 核虚拟机 Intel Xeon 2.10 GHz，别的任务也在跑，负载 5–6；3 轮交错：普通、窗口加宿主 fork、窗口进程内 64 GiB、窗口进程内 4 GiB；中位数）。`proc.*` 是 `tests/perf/micro.c`（静态 musl，`-b 1500`）每次的 ms；busybox sh（Alpine）的循环 40 次，减去同样循环只跑 `:` 的时间（含 wine 启动）后每次的 ms：

| 用例 | 普通 | 窗口，宿主 fork | 进程内 64 GiB | 进程内 4 GiB | 进程内 64 GiB / 普通 | 进程内 4 GiB / 普通 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `proc.fork-exit-wait` | 78.9 | 105.1 | 15.7 | 4.3 | 0.20 | 0.055 |
| `proc.fork-exec` | 86.1 | 124.7 | 41.2 | 15.9 | 0.48 | 0.18 |
| `proc.posix-spawn` | 53.8 | 116.1 | 15.9 | 6.9 | 0.29 | 0.13 |
| sh `/bin/busybox true` | 90 | 120 | 44 | 27 | 0.49 | 0.30 |
| sh `(:)` | 79 | 107 | 19 | 9.6 | 0.24 | 0.12 |

限制：wine 不是 Windows。wine 的宿主 fork（新进程、wineserver）和它的虚拟内存（按页的保护表，所以窗口大小影响这么大）都和真 Windows 不同；真 Windows 上宿主 fork 是 26–70 ms，窗口预留不按大小收费，进程内的数字应当更接近 4 GiB 一列或更好，但没有在 Windows 上量过。负载下变异较大（同一格子三轮之间差到 ±30%）。进程内 fork 仍比 Linux 上的同一路径（约 0.8 ms，第 15.8 节）慢得多：子进程从零翻译（没有共享 bank 的视图）、拷贝内存、wine 的每次虚拟内存调用都要进 wineserver。

还没做的：子进程的共享翻译（给 Windows 宿主做第 15.8 节的视图）；signalfd 跟着进程走；引擎内部错误（`X86ShadowHost.fault`）仍结束整个宿主进程，和 Linux 一样；Windows ARM64 worker 的 `KernelInprocessOps`；在真 Windows 上跑一遍。

### 16.8 Windows x64：保留 r15 的变体（`X86_WINDOW_REG`，默认）

第 4.2 节的 `reg` 重新实现在 `arch/x86_64/window.c`（`x86_window_r15_plan`、`x86_window_emit_operand`）和 `shadow_emit.c`（`emit_r15`、`emit_reg_operand`）里，是又一个按宿主选的窗口变体，和槽变体一样由 `X86ShadowHost.window_slot` 给出线程块里窗口字的位置，`window_reg` 选它。Windows x64 worker 默认用它（`--debug window-variant=slot` 回到槽变体）；Linux worker 也能跑它和槽变体（`--debug window=linear --debug window-variant=reg|slot`，GS 是线程块，不需要 FSGSBASE），所以这段与宿主无关的代码在 Linux 上原生测过。

**线程块的窗口字**（`shadow_abi.h`，`X86_WINDOW_WORD_*`）：基址、guest 的 r15、三个暂存字（`HOLD`、`HOLD2`、`HOLD3`）。Windows 上是 TEB 里相邻的 5 个 TLS 槽（`take_window_slots`；槽变体不用 r15 的字），Linux 上是 `LinuxGuestThread.window_words`。两种变体的线程都把 `X86ThreadState.window_words` 指向它们（修复记录 `X86_RESTORE_HOLD` 从这里读）；r15 的字只有 reg 变体用，引擎和汇编都按 `x86_window_reg_slot` 判断。翻译代码运行时 r15 是窗口基址，guest 的 r15 在它的字里：调度器进翻译代码时（`shadow_entry.S`，popfq 之前）把 `saved_r15` 写进字、r15 装基址，各个出口的 `x86_save_gprs` 再把字取回 `saved_r15`，所以引擎和 core 看到的线程状态里 r15 总是 guest 的；在翻译代码里被打断的线程（故障、单步、Windows 的 diverter）由 `load_host_registers` 从字里取（`X86ThreadState.window_words`，宿主在线程进翻译代码前设好，diverter 也能读别的线程的 TEB）。汇编按全局 `x86_window_reg_slot`（字在 GS 里的位置，0 为没有）判断，普通模式和 GS 变体多一次不跳的比较。

**内存操作数**（`emit_reg_operand`）：

- `[base+disp]` → `[r15+base*1+disp]`，`[index*s+disp32]`、`[disp32]` 和 guest 地址在 disp32 以内的 RIP 相对操作数 → 以 r15 为 base：都不多一条指令，只重新编码（原来没有 REX 的加一个，AH–BH 的字节指令加不了、走下面的暂存路；两字节 VEX 变三字节；超过 15 字节也走暂存路）。
- `[base+index*s+disp]`：指令在别处不用 base（reg 字段、vvvv、index、隐式寄存器）时，`lea base,[r15+base]`，原指令照旧，再 `not r15; lea base,[base+r15+1]; not r15` 换回，不访存；否则、以及 VSIB、`67` 前缀、超出 disp32 的 RIP 相对，借一个寄存器暂存在窗口字里，`tmp = r15 + base`（或整个 guest 地址）作 base。
- 串指令：`lea rdi,[rdi+r15]`、`lea rsi,[rsi+r15]`，之后同样用 `not r15` 换回。RSP 当值、`enter`、`leave`、`xlat`、`moffs` 沿用线性或分块的写法，`rdgsbase` 换成 `mov r, r15`；设 RSP 是一条 `lea rsp,[r15+r+disp]`。

**指名 r15 的指令**（`x86_window_r15_plan`）。先要知道哪些字段指的是通用寄存器：`all_gpr_fields` 按 map、操作码和强制前缀列出 ModRM 的 reg、寄存器形式的 rm、VEX.vvvv 和操作码低三位哪些是 GPR（其余是向量、掩码、x87、段、控制寄存器），内存操作数的 base 和 index 总是 GPR（VSIB 的 index 除外）。然后三种做法，按代价从低到高：

- **以字为操作数**（`MEMORY`）：r15 只在寄存器形式的 rm（或 reg，换成反方向的 ALU/mov 形式）里、而且指令有语义相同的内存形式时，换成 `gs:[字]`，不多指令：`mov rax, r15` → `mov rax, gs:[字]`，`add r15, 8` → `add qword gs:[字], 8`，`push r15`/`pop r15` → `push/pop qword gs:[字]`。32 位写入另加一条 `mov dword gs:[字+4], 0`（寄存器的 32 位结果会清高半）。BT 的寄存器形式（内存形式按位串寻址）、XCHG（内存形式隐含 LOCK）、CMPXCHG 不这样做。
- **guest 的 r15 放进 r15 本身**（`DIRECT`）：不访问 guest 内存、不把 RSP 当值的指令（`lea r15,[rax+1]`、`imul r15, rax`、`bswap r15`），`mov r15, gs:[字]`、原指令、可能写 r15 时写回、`mov r15, gs:[基址]`；整个覆盖 r15 的不先取。
- **换名**（`RENAMED`）：其余的把 r15 换成 r8–r11、r14 中指令没用的一个（高位与 r15 相同，前缀不变；不用 r12、r13，它们作 base 时的低三位另有含义），它的原值存进暂存字，guest 的 r15 取进来，换名后的指令照常走窗口模式，最后写回、取回。r15 只出现在地址里时（`mov rax,[r15+0x38]`）直接 `[r15+tmp+disp]`，或 `lea tmp,[地址]` 后 `[r15+tmp]`。

**故障**：两种新的修复记录 `X86_RESTORE_HOLD`（寄存器在暂存字里）和 `X86_RESTORE_UNBASE`（减去窗口基址）；guest 的 r15 在指令做完之前一直是字里的值。外层改写（换名、间接跳转的目标寄存器）的暂存经 `X86Emit.held` 加进内层的每条记录（`X86_FIXUP_RESTORES` 从 4 加到 6）。`tests/linux/window_fault.c` 加了 9 行 r15 和暂存路径的故障（`mov rax,[r15]`、`mov r15,[rbx]`、`add r15,[rbx+rcx*8]`、`mov ah,[rbx]`、远 RIP 相对、`call [r15+8]`、`div r15` 等），Linux worker 的普通、GS、分块、槽、reg 五种模式都与宿主内核逐行一致。

**借来的寄存器不放在 RSP 下方。** 起初槽和 reg 变体沿用 GS 和分块窗口的写法，`enter`、`leave`、RSP 当值、串指令、`xlat`、`moffs`、`maskmovdqu` 把借来的寄存器存在红区下方的槽里（`window.c` 的 `SLOT0` 等）。Linux 的信号帧在信号栈上，碰不到它们；Windows 却在线程栈上、紧贴 RSP 建异常帧，访存一出故障就把槽盖掉：wine 下 `enter` 一行多出 r10、r11 的错值，`leave` 一行进程直接结束（RSP 已经是 guest 未映射的 RBP 的宿主地址，没有栈可以建异常帧）。wine 只盖掉了离 RSP 较远的槽，真 Windows 没有红区，所有这些槽都不可靠。现在这两种变体把它们放进窗口字（`window.c` 的 `borrow`、`give_back`，修复记录 `X86_RESTORE_HOLD`），存取各一条 `gs:` 指令，和槽一样：`enter`、`leave`、串指令和 `xlat`、`moffs`、`maskmovdqu` 用 `HOLD`、`HOLD2`；RSP 当值用 `HOLD3`，因为外面可能有换名的 r15（`HOLD`）、里面可能有经暂存字的操作数（`HOLD2`）。RSP 当值也不再要第二个寄存器和设 RSP 用的槽：guest 的 RSP 进借来的寄存器，指令在它上面做，`lea rsp,[r15+tmp]`（槽变体先 `mov rsp, gs:[基址的字]`）设回 RSP；不访存但会出故障的（`div rsp`）也登记了。`leave` 先读 `[rbp]` 再设 RSP（见第 13 节）。按变体而不是按宿主选写法：槽和 reg 变体在 Linux 和 Windows 上是同一份代码，所以 Linux worker 上原生跑的 `window_fault` 就检查了 Windows 上会跑的代码；GS 和分块窗口的输出不变（只给不访存的 `div rsp` 加了修复记录，不改字节）。`window_fault` 加了 `leave` 的 16 位形式和 `div rsp`，wine 下槽、reg 和普通模式都与 Linux 宿主内核逐行一致；真 Windows 没有跑过。

**测试**：`test_window` 的全部用例（加了 78 条 r15、字节寄存器、VEX、暂存路径的用例，共 203 条）、5000 条随机指令，以及另 5000 条偏向 r15 的随机指令（REX 的 R、X、B 多半置位，ModRM 和 SIB 的字段多半是 7）在 reg 模式下都与普通模式一致；`test_digest` 加了 GS、槽、reg 三种变体的摘要，普通模式、GS 和槽变体的摘要在改动前后不变。共享翻译的指纹带上模式（`window`）和 `window_slot`，变体之间不会互用翻译。Linux worker 上 reg 模式跑 `inprocess`（进程内 fork、exec、信号）、`spawn`、smoke（与 GS 变体相同的失败：线性窗口固有的 `mmap-high-*` 和窗口模式已有的 `fork-prot-none`、`fcntl-*`）都通过。wine 9.0 下 `ELFRUN_WINDOW=linear`（reg 默认）跑 `tools/wine_smoke.sh`：282 项通过，失败的 7 项是已知的 6 项加 `fork-prot-none`，另有 ptrace 超时和 scope 的 `signalfd-fork`、`signalfd-scm`（第 16.7 节已知）；`fork-prot-none`、ptrace 超时在槽变体下同样出现（同一个 smoke 程序、同一个 worker 逐一对照，失败一项不差），不是 reg 带来的。

**测量**（交错，`taskset -c 2`，7 轮中位数，ms；Intel Xeon @ 2.10 GHz 4 核虚拟机，同时有别的任务在跑，负载 5 左右；wine 9.0）。程序同第 16.4 节（`membench` 重写过，规模不同，绝对值不能与第 16.4 节比；静态 musl；`tests/perf/calls.c`；宿主 python3.12 跑 `tests/perf/pyloop.py`）。

Windows x64 worker（wine 下）：

| 用例 | 普通 | 槽 | reg | 槽/普通 | reg/普通 |
| --- | ---: | ---: | ---: | ---: | ---: |
| qsort | 140.4 | 237.8 | 199.0 | +69% | +42% |
| 链表追逐 | 562.6 | 544.4 | 519.2 | −3% | −8% |
| 哈希表 | 14.2 | 28.5 | 14.8 | +100% | +4% |
| memcpy | 39.7 | 58.4 | 48.0 | +47% | +21% |
| 字节读写 | 50.5 | 149.1 | 75.1 | +195% | +48% |
| cpu.fib | 31.9 | 36.8 | 28.5 | +15% | −11% |
| cpu.dispatch | 267.3 | 284.5 | 280.4 | +6% | +5% |
| cpu.interp | 221.3 | 284.5 | 257.4 | +29% | +16% |
| cpu.unwind | 93.4 | 102.1 | 84.4 | +9% | −10% |
| cpu.py-calls | 12.7 | 29.0 | 14.3 | +129% | +13% |
| cpu.py-dicts | 114.3 | 248.3 | 180.4 | +117% | +58% |

变异系数 0.03–0.42（槽变体的 memcpy、哈希表最大）；第 3 轮有几次 wine 起不来，那几格少一个样本。

Linux x86-64 worker（原生，同一台机器、同一轮交错）：

| 用例 | 原生 | 普通 | GS | 槽 | reg | GS/普通 | 槽/普通 | reg/普通 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| qsort | 110.7 | 134.2 | 187.8 | 223.5 | 179.3 | +40% | +67% | +34% |
| 链表追逐 | 398.6 | 407.6 | 415.6 | 391.2 | 403.3 | +2% | −4% | −1% |
| 哈希表 | 12.9 | 12.6 | 12.4 | 15.8 | 13.6 | −2% | +25% | +8% |
| memcpy | 37.7 | 37.8 | 36.5 | 48.9 | 38.6 | −3% | +29% | +2% |
| 字节读写 | 43.9 | 44.7 | 44.9 | 115.8 | 59.2 | +0% | +159% | +32% |
| cpu.fib | 26.1 | 36.6 | 72.5 | 37.2 | 32.4 | +98% | +2% | −11% |
| cpu.dispatch | 160.3 | 252.8 | 313.9 | 268.6 | 260.8 | +24% | +6% | +3% |
| cpu.interp | 165.1 | 211.7 | 197.0 | 288.8 | 251.1 | −7% | +36% | +19% |
| cpu.unwind | 63.5 | 90.4 | 180.7 | 92.8 | 99.3 | +100% | +3% | +10% |
| cpu.py-calls | 7.1 | 11.6 | 13.7 | 24.4 | 13.5 | +18% | +110% | +16% |
| cpu.py-dicts | 69.3 | 102.0 | 128.3 | 185.8 | 122.8 | +26% | +82% | +20% |

变异系数 0.03–0.29。

**结论**：

- reg 在 wine 下每一项都比槽变体快：CPython 的两项从 +129%/+117% 降到 +13%/+58%，qsort 从 +69% 到 +42%，字节读写从 +195% 到 +48%。**Windows x64 的默认改成 reg。** 槽变体留着（`--debug window-variant=slot`），作对照，也给不想占 r15 的场合。
- Linux 上原生的数字（不受 wine 影响）与此一致：reg 比槽变体便宜得多，而且和 Linux 自己的 GS 变体同一量级：访存密集的 qsort、CPython、cpu.interp 上 GS 与 reg 互有胜负（差别多在噪声以内），push/pop/call/ret 多的 fib、unwind 上 reg 明显好，因为 RSP 的访问不带段基址（第 16.4 节说过非零 GS 基址拉长加载链）；带下标的操作数（memcpy、字节读写里 `[base+index]` 和 `[r15+index]`）GS 不花代价，reg 要几条 ALU 指令或两次线程块访问。所以 Linux 的默认不变（GS），这一节不改 Linux。
- wine 的局限：wine 不是 Windows，但这些用例几乎不进内核，差别主要在翻译出来的代码上；wine 下 TEB 和 Linux 的线程块一样是普通内存。wine 下普通模式本身的数字也和 Linux 不同（wine 的 TLS 和异常分发）。真 Windows 没有跑过。
- 还贵的地方：r15 作 base 的访问（CPython 把 r15 当常驻指针，每次要存取一个暂存字和取一次 guest 的 r15，3 次线程块访问）、`[base+index]`（4 条 ALU 指令）。可以再做的：块内跟踪"已经是宿主地址"的寄存器，`[rbp+r14*8]` 这种循环里不必每次换算再换回；r15 写得少时在线程块里另存一份 r15 的宿主地址，r15 作 base 的访问省掉暂存。

**x64 Windows 上的分块窗口**：查表要表基址和块号两个寄存器。reg 变体让表基址常驻 r15（`mov r, [r15+r*8]` 代替 Linux 的 `mov r, gs:[r*8]`，reverse 表在 `[r15 + r*8 - reverse_bytes]`，disp32 够用），借用寄存器的数目就和 Linux 的分块窗口一样：没有下标的操作数借一个，有下标的借两个；r15 的换名照旧。所以 reg 让分块窗口在 x64 Windows 上可行；还没有做，代价预计是 Linux 分块窗口（第 14 节）的量级再加 r15 换名的那部分。
