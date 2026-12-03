# 阶段 5：统一执行引擎和 worker

目的：影子翻译引擎的骨架只写一次；原地执行引擎成为一份独立的 `Engine` 实现；三个 worker 合并成一个，引擎在运行时选择；Windows 获得信号投递。

前置：阶段 4 完成。到这时 worker 里已经没有 Linux 语义，剩下的只有"引擎适配"和"宿主装配"两类代码，本阶段把它们分开。

行号对应提交 `2a9b31f`，按函数名定位。

## 现状

同一个引擎有三份适配代码：

| 文件 | 行数 | guest 架构 | 宿主 | 翻译粒度 |
| --- | --- | --- | --- | --- |
| `macos/fixed_native.c` | 1714 | aarch64 | Darwin | 按页（`translate_page_locked`，550） |
| `windows/aarch64_worker.c` | 738 | aarch64 | Win32 | 按页（`translate_page_locked`，190） |
| `windows/x86_shadow.c` 加 `windows/worker.c` 的一部分 | 458 加若干 | x86-64 | Win32 | 按基本块（`translate_block_locked`，174） |

前两份针对同一个翻译器 `arch/aarch64/shadow_emit.c`，函数名都相同：

| 职责 | `macos/fixed_native.c` | `windows/aarch64_worker.c` | 两份的差别只在 |
| --- | --- | --- | --- |
| 分配代码银行 | `allocate_bank`（385） | `allocate_bank`（103） | `mmap(MAP_JIT)` 对 `VirtualAlloc(PAGE_EXECUTE_READWRITE)` |
| 页表下标 | `table_index` | `table_index` | 无 |
| 淘汰一页并撤销指向它的回填 | `evict_page_from_table`（406） | `evict_page_from_table`（122） | 写代码前后的 `pthread_jit_write_protect_np` 和刷新指令缓存的调用 |
| 翻译一页 | `translate_page_locked`（550） | `translate_page_locked`（190） | 同上 |
| 取得某个 guest PC 的影子地址 | `enter_guest_pc_locked`（616） | `enter_guest_pc_locked`（252） | 无 |
| 间接跳转、直接跳转回填 | `aarch64_shadow_resolve_indirect`、`_direct` | 同名 | 写代码的方式 |
| 写监视 | `arm_watch`（502）、`handle_write_watch_fault`（526） | `arm_watch_locked`、`page_is_immutable` | `mprotect` 对 `VirtualProtect`；故障来自信号对来自 VEH |
| 陷入 | `aarch64_shadow_handle_trap` | 同名 | 无 |
| syscall 入口 | `aarch64_shadow_handle_syscall` | 同名 | 阶段 4 之后应当相同 |
| 故障入口 | `fn_signal_handler`（1606） | `win_veh_handler`（565） | 宿主的故障上报方式 |

> **进度（x86-64）。** 5.2 第 1 步已完成，并比原计划多走一步：`windows/x86_shadow.c` 移到 `engine/shadow/x86_64.c`，宿主原语经 `X86ShadowHost`（分配代码、保护页、可选的内存锁、故障），Windows（`windows/worker.c`）和 Linux（`linux/shadow.c`）共用同一份。每线程指针没有采用下文的 `shadow_host.inc` 宏方案，而是定成一个跨宿主的约定：GS 基址指向一个线程块，`X86_THREAD_BLOCK_SELF`（0x30）是块自身，`X86_THREAD_BLOCK_STATE`（0x28）是 `X86ThreadState*`。Windows 的 TEB 天然是这个形状；Linux 给每个 guest 线程一个 `LinuxGuestThread`；macOS x86-64 若需要也同样提供。调用约定差异由 `X86_ARG1..3`、`X86_CALL_SPACE` 宏吸收。这样汇编里没有宿主名字，也不需要按宿主选择的包含文件。

> **进度（AOT）。** AOT 引擎不是第三份实现，而是影子引擎的预翻译模式，翻译器和代码银行完全共用：
>
> - **整镜像预翻译**（`engine/shadow/x86_64_image.c`，`x86_shadow_translate_image`）：输入是 `core/guest.h` 的 `GuestCodeImage`（镜像的代码范围加入口点：ELF 入口、`elf_function_addresses` 找到的函数符号）。从入口沿直接分支和调用返回地址递归下降，翻译进镜像自己的代码银行，结束后把镜像内的直接分支全部链接。只经指针可达的代码和运行期生成的代码在第一次跳到时翻译，任何 guest 指令都不会未经翻译就执行。
> - **磁盘缓存**：键是 SHA-256（`core/sha256.c`），覆盖翻译器版本（`X86_TRANSLATOR_VERSION`）、指令策略、入口点、镜像代码区的地址、权限和内容。每个银行开头有一组跳板桩（`X86_STUB_*`），块经桩到达跳板，所以代码只依赖银行地址和 guest 地址；下次运行在同一地址映射银行即可原样使用，地址拿不到就当未命中。宿主只提供按键存取字节块（`X86ShadowHost.cache_load/cache_store`；POSIX 的实现是 `host/posix/content_cache.c`）。缓存条目整体校验（格式、键、载荷摘要、每个块和补丁的边界）后才使用。
> - **指令策略**（`arch/x86_64/insn_policy.c`）：CPUID、RDTSC、RDTSCP、RDRAND、RDSEED 各自放行、模拟或禁止（SIGILL）。翻译器在这类指令处结束块，经 `x86_64_shadow_trap_trampoline` 交给引擎，此时全部 guest 寄存器都在 `X86ThreadState` 里。影子模式和 AOT 模式都执行同一张表。
> - **快照的安全点**：系统调用、陷入、间接分支未命中三处入口都已把全部 guest 寄存器存进 `X86ThreadState`，引擎持有线程状态；快照在这些点停住线程，由 core 序列化内存映射和 fd 表（尚未实现）。
> - **kick**（`engine/shadow/x86_64.h`）：别的线程调用 `x86_shadow_request_safe_point` 后打断目标线程，宿主把被打断的寄存器交给 `x86_shadow_steer`（与宿主无关）：在块入口立即停下，块中间用 TF 单步到下一个块入口，调度器回到翻译代码之前在 `L_x86_restore_and_go` 检查请求。停下时全部 guest 寄存器在 `X86ThreadState` 里，引擎调用 `X86ShadowHost.safe_point`。翻译代码里的故障走同一条路（`x86_shadow_catch_fault`），引擎重新翻译该块找出出错的 guest 指令。Linux 的宿主部分是一个实时信号（`linux/thread.c`），Windows 可以用挂起线程、改写上下文实现同一组调用。Linux worker 把 guest 地址空间上限固定在 2^46，guest 布局每次运行都相同，这既是缓存命中的前提，也是快照和重放的前提。
>
> Linux 上两个引擎（`ELFRUN_ENGINE=shadow|aot`，默认 aot）跑同一组测试（`tests/linux/run.sh`），另有缓存命中、策略模拟和禁止的测试。Windows 的 x64 影子构建用同一份引擎，但还没有接缓存和策略的宿主部分；Windows 的模式 (i)（构建期 profile 改写）以后可以由 AOT 模式取代。
>
> **Linux 原地引擎已退役。** 它（Syscall User Dispatch + FSGSBASE）让 guest 指令直接在宿主 CPU 上执行，因此无法执行指令策略，也没有快照需要的安全点；Linux 宿主又只用于开发和验证，没有产品路径依赖它。翻译引擎同样让 guest 留在自己的地址上。实测（静态 musl 程序，单位秒，宿主 / 原地 / 影子 / AOT）：递归 fib(32) 0.01 / 0.01 / 0.05 / 0.05，紧循环 0.05 / 0.06 / 0.05 / 0.05，qsort 200 万项 0.61 / 0.72 / 5.66 / 5.46，函数指针调用 1 亿次 0.11 / 0.11 / 2.23 / 2.21。直线代码没有可测的开销，间接跳转、经指针调用和返回当时慢 8 到 20 倍：每次都经调度器切栈、`pushfq`/`popfq`、查表。macOS 和 Windows 的原地路径是产品路径，在 aarch64 有 AOT 之前保留。
>
> **间接分支优化（翻译器第 4 版）。** 三处改动，影子模式和 AOT 模式同时受益：
>
> 1. 查找表在生成代码里内联探测，只用不改 RFLAGS 的指令：表项存 guest RIP 的相反数，`lea` 求和后 `jrcxz`；下标是 RIP 低 16 位加上 `bswap` 后的 16..31 位，`bswap`、`movzx`、`lea` 就能算。表地址放在每个代码银行头部，用 RIP 相对寻址读；guest 的 rax、rcx、rdx 暂存在红区以下。命中路径不碰线程状态，不切栈，不保存 RFLAGS；未命中才进 `x86_64_shadow_dispatch_indirect`。
> 2. `call` 压 guest 返回地址改成一次 8 字节写（`push imm32` 或 `push [rip + 字面量]`，字面量放在块尾）。原来是两次 4 字节写，被调用者 `ret` 的 8 字节读无法从存储转发，每次调用都停顿十几个周期，直接调用加返回因此比宿主慢 17 倍。
> 3. 线程状态去掉 `table_base`；`x86_shadow_table` 只在引擎内部可见。
>
> 优化后（单位秒，宿主 / 影子 / AOT，取三次最好）：fib(32) 0.01 / 0.01 / 0.01，紧循环 0.05 / 0.05 / 0.05，qsort 200 万项 0.62 / 0.92 / 0.94，函数指针调用 1 亿次 0.10 / 0.24 / 0.24；直接调用加返回 1 亿次 0.05 / 0.14。
>
> **每个跳转点的格子（翻译器第 5 版）。** 每个间接分支点在代码银行末端有一个 8 字节格子，指向该点上次去的块的块头；每个块的代码前有 16 字节块头，存它的 key。跳转点先比对格子所指块头的 key，不中再查全局表，全局表命中时把块头地址写进格子。格子只用一次 8 字节写更新，读者看到的要么是旧块头要么是新块头；块被逐出时块头 key 置空，指向它的格子自然不命中，不需要反查。格子和代码至少隔一页，更新格子不会被 CPU 当作改写正在执行的代码。代码不在运行时改写，AOT 镜像里格子一律从空开始（镜像格式第 2 版）。`tests/linux/smoke.c` 的 `check_code` 经同一个调用点反复调用被改写的代码，覆盖这条失效路径。
>
> 结果：函数指针调用 0.24 → 0.19，直接调用加返回 0.14 → 0.11，单一目标的函数指针调用 0.26 → 0.18（宿主 0.10）；qsort 不变（0.90）。格子的另一个好处在微基准里看不出：全局表 1 MB，大程序里常不在 L2，格子挨着它的代码所在的银行。
>
> **EVEX 和完整的向量状态（翻译器第 6 版）。** 动态链接后 guest 用的是宿主的 glibc，它在 AVX-512 机器上选 EVEX 编码的字符串函数。解码器认 EVEX（`0x62`，映射 1、2、3、5、6），远距离 RIP 相对改写按 VEX3 的方式处理 EVEX 的 P0；APX 和带 fs 前缀的 EVEX 拒绝翻译。进出 guest 时原来只保存 XMM0–15，宿主代码（同样是 glibc）会改掉 guest 的 YMM 高半、ZMM 和掩码寄存器，所以改为 `XSAVEOPT`/`XRSTOR` 保存 XCR0 中 x87、SSE、AVX、opmask、ZMM 各分量（`X86ThreadState.xsave_buffer`，运行时 64 字节对齐）。没有 OSXSAVE 或 XSAVEOPT 的 CPU 上引擎初始化失败。代价：每次系统调用约多 35 ns（113 → 148 ns；普通 `XSAVE` 是 55 ns）。

`windows/x86_shadow.c`（现 `engine/shadow/x86_64.c`）原来的形态最接近目标：它已经是一个独立模块，对外只有 `x86_shadow_init`、`x86_shadow_lookup_or_translate`、`x86_shadow_reset_all`、`x86_shadow_handle_veh`、`x86_shadow_stats` 五个函数，失效经 1.2 的 `ExecHooks`。但它直接调用 Win32 接口，并且它的进入汇编 `arch/x86_64/shadow_entry.S:120`、`210` 用 `gs:[0x30]` 取 Windows 的 TEB 来找线程状态。

`fixed_native.c` 里除了引擎适配，还有三类不属于引擎的内容。它们在阶段 4 已经迁走，这里列出来是为了确认本阶段开始时它们确实不在了：

| 内容 | 函数 | 去向 |
| --- | --- | --- |
| 信号语义 | `fn_dequeue_signal_locked`、`fn_has_deliverable_signal_locked`、`fn_sigaltstack_locked`、`fn_kill_locked`、`fn_rt_sigqueueinfo_locked`、`fn_sigtimedwait_locked`、`fn_sigsuspend_locked` | 阶段 4b，`core/signal.c` |
| 线程创建 | `fn_clone_thread`、`fn_thread_start`、`publish_tid`、`writable_tid` | 阶段 4d，`core/sys_task.c` 加 `HostThread` |
| 杂项 syscall | `fn_sysinfo`、`fn_affinity` | 阶段 4c |

## 目标

```
engine/shadow/
    engine.c        Engine 接口的实现：load、run、kick、invalidate、block_enter、block_leave、reset
    cache.c         代码银行、guest PC 到影子地址的查找表、淘汰
    patch.c         直接跳转的回填和撤销
    watch.c         写监视的登记和触发后的失效
    threads.c       线程状态的登记，按 tid 查找，安全点
    fault.c         把宿主上报的故障分类：写监视命中、guest 的内存错误、引擎自身的错误
    translator.h    每个 guest 架构的翻译器要实现的接口
arch/aarch64/       翻译器、进入和分发的汇编、AArch64ThreadState
arch/x86_64/        同上
```

引擎骨架与翻译器之间的接口：

```c
typedef struct ShadowTranslator {
    size_t thread_state_size, thread_state_align;
    size_t bank_header_bytes;
    int (*build_bank_header)(void *buf, size_t cap);
    // 从 guest_pc 开始翻译一个单元。单元的大小由翻译器决定：aarch64 是一页，x86-64 是一个基本块。
    int (*translate)(const ShadowTranslateRequest *req, ShadowTranslateResult *out);
    // 把一个尚未解析的直接跳转改成直达目标，以及撤销。
    void (*patch_direct)(void *site, uintptr_t target);
    void (*unpatch_direct)(void *site);
    // 由影子代码里的宿主 PC 反查 guest PC（异步信号和故障用）。
    uint64_t (*guest_pc_of)(const ShadowUnit *unit, uintptr_t host_pc);
    // 线程状态与 GuestContext 之间的转换。
    void (*context_get)(const void *thread_state, GuestContext *out);
    void (*context_set)(void *thread_state, const GuestContext *in);
    // 进入影子代码，不返回。
    _Noreturn void (*enter)(void *thread_state, uintptr_t shadow_pc);
} ShadowTranslator;
```

引擎骨架需要的宿主能力全部来自 `Host`：

| 能力 | 接口 | Darwin | Win32 |
| --- | --- | --- | --- |
| 分配可执行内存 | `HostMem.exec_alloc` | `mmap(MAP_JIT)` | `VirtualAlloc` |
| 写代码前后的开关 | `HostMem.exec_write_begin`、`exec_write_end` | `pthread_jit_write_protect_np`，结束时 `sys_icache_invalidate` | 结束时 `FlushInstructionCache` |
| 写监视 | `HostMem.protect` | `mprotect` | `VirtualProtect` |
| 故障上报 | `HostThread.set_fault_handler`，回调参数是宿主无关的 `HostFault { address, access, host_pc, 寄存器的读写函数 }` | `sigaction(SIGSEGV, SIGBUS)` | 向量化异常处理 |
| 让目标线程到达安全点 | `HostThread.interrupt` | `pthread_kill` 加信号处理函数 | 挂起线程、改写上下文、恢复 |
| 每线程指针 | 见 5.1 | x18 | x18（ARM64）、TEB 槽（x64） |

## 步骤

### 5.1 闸门：确认 aarch64 的两份适配可以合并

**做什么。** 逐函数对比上表列出的十组同名函数，写出一张差异表，放进本文件的附录。每一处差异归入下面三类之一：

| 类别 | 处理 |
| --- | --- |
| 宿主原语不同（分配、保护、刷新缓存） | 进 `Host` |
| 一边有、另一边没有的功能（例如 macOS 的代码银行在 `fork` 之后需要重建，`fixed_native.c:1434`） | 进引擎骨架，由宿主能力标志控制 |
| 行为不同且说不清原因 | 停下来报告 |

同时处理每线程指针：`arch/x86_64/shadow_entry.S` 里 `gs:[0x30]` 加 `X86_TEB_STATE_OFF` 的两处，改成一个宏 `SHADOW_LOAD_THREAD_STATE reg`，定义在由 `-I` 路径选择的 `shadow_host.inc` 里。Win32 的定义就是现在的两条指令。这样汇编文件本身不再出现宿主名字。

**闸门。** 第三类差异超过五处，或者合并后的骨架需要超过三个"宿主能力标志"，说明两份实现的差距比表面上大。停下来报告，本阶段改为只做 5.3 和 5.4。

### 5.2 抽出引擎骨架

顺序固定，每一步之后三个目标都能构建并通过回归：

1. **以 `windows/x86_shadow.c` 为起点。** 它已经是独立模块。把其中的 Win32 调用换成 `Host` 的调用，把对 `arch/x86_64` 的直接调用换成经 `ShadowTranslator`。移到 `engine/shadow/`。这一步只影响 Windows x64。
2. **Windows ARM64 接入。** 给 `arch/aarch64` 写 `ShadowTranslator` 实现，`windows/aarch64_worker.c` 删除自己的十组函数，改用 `engine/shadow/`。这个 worker 功能最少、用户最少，适合先验证骨架对"按页翻译"也成立。
3. **macOS 接入。** `macos/fixed_native.c` 删除同样的十组函数。这是风险最大的一步，单独提交，按 `PERFORMANCE_HANDOFF.md` 复测。

骨架里"翻译单元"的抽象要同时容纳按页和按块两种粒度：查找表的键是 guest PC，值是影子地址；淘汰和失效按 guest 地址范围进行。翻译器在 `ShadowTranslateResult` 里报告这个单元覆盖的 guest 地址范围。

**性能约束。** 间接跳转的快路径在汇编里，不经过骨架的 C 代码。骨架只在未命中、回填、失效时被调用。本步骤不得改变快路径的指令序列；每一步之后对比 `PERFORMANCE_HANDOFF.md` 里的指标，下降超过 2% 就停下来查原因。

**完成标准。**

- `allocate_bank`、`evict_page_from_table`、`translate_page_locked`、`enter_guest_pc_locked` 在仓库里各只有一份定义。
- `engine/shadow/` 不包含任何宿主头文件。
- `arch/` 不包含任何宿主头文件，汇编文件里没有 `gs:[0x30]`。

### 5.3 合并 worker

到这时三个 worker 的 `main` 做的是同一件事，只有装配的对象不同：

```c
int worker_main(const WorkerConfig *config) {          // worker/main.c
    const Host *host = host_get();                       // 由链接进来的宿主目录提供
    Instance *instance = instance_connect(config);       // 有 supervisor 时连接，否则用进程内默认实现
    KernelProcess *process = kernel_process_create(host, instance);
    kernel_mounts_setup(process, config->mounts, config->mount_count);   // 挂载表
    const GuestAbi *abi = guest_abi_for(config->image);  // 由 ELF 头里的 e_machine 决定
    const Engine *engine = engine_select(abi, config->image, NULL);  // native 或 shadow，规则见阶段 1.1
    kernel_process_bind(process, abi, engine);
    return kernel_exec_initial(process, config->argv, config->envp);     // 不返回，直到进程退出
}
```

**做什么。**

1. 新增 `worker/main.c`，内容如上。
2. 每个宿主提供 `host/<name>/worker_entry.c`：解析启动参数和环境变量，填好 `WorkerConfig`（rootfs 的位置、挂载列表、标准输入输出、是否在实例里），调用 `worker_main`。沙箱相关的初始化（macOS 上与 launcher 的握手，Windows 上 AppContainer 内的初始化）留在这里。
3. `macos/worker.c`、`windows/worker.c`、`windows/aarch64_worker.c` 删除。
4. **Windows 的两个 worker 合并成一个可执行文件的源码**：guest 架构由 ELF 头决定，不再由"编译的是哪个 worker"决定。一个宿主架构的构建产物只链接它能运行的翻译器（ARM64 宿主链接 `arch/aarch64`，x64 宿主链接 `arch/x86_64`）。跨架构翻译不在本计划范围内，但到这时它只是"再链接一个翻译器"。

**这一步自然消除的差异。** Windows ARM64 的 worker 现在缺少大量功能（没有信号处置表，创建线程时不保存 `CLONE_CHILD_CLEARTID`，阻塞读取时持有全局锁）。合并后它与 x64 走同一份代码，这些差异不再存在。

**完成标准。**

- 仓库里只有一个 `worker_main`。
- `runtime/sources.txt` 里 `windows-x64` 和 `windows-arm64` 两段的区别只有 `arch/` 下的文件。
- Windows ARM64 的回归套件失败名单不长于 x64 的。

### 5.4 Windows 的信号投递

**为什么现在可以做。** 阶段 4b 之后，选信号、算掩码、默认动作、`SA_RESTART`、信号帧的编码都在 `core/` 和 `abi/` 里，引擎只需要做两件事：在安全点调用 `kernel_signal_deliver`，以及实现 `kick`。5.2 之后这两件事在引擎骨架里只写一次，macOS 上已经验证过。Windows 缺的只有宿主原语。

**做什么。**

1. `abi/x86_64/signal_frame.c`：实现 `GuestAbi.signal_frame_push` 和 `signal_frame_pop`，布局按 Linux x86-64 的 `rt_sigframe`（`ucontext` 加 `siginfo`，浮点状态用 `FXSAVE` 格式）。在 Linux 上写单元测试：构造一个帧，再解析回来，寄存器应当一致；另外用一个真实的 Linux x86-64 程序在信号处理函数里把自己的帧打印出来，对比偏移。
2. `HostThread.interrupt` 的 Win32 实现：`SuspendThread`，`GetThreadContext`，判断线程是否停在影子代码里（PC 落在代码银行内）。在影子代码里就把 PC 改到引擎的异步信号跳板再 `ResumeThread`；在宿主代码里就只设置待处理标志，线程回到 guest 之前的安全点会检查它。阻塞在宿主等待里的线程由 `KernelThreadBlocker` 的唤醒机制处理（`core/waiter.h`）。
3. 故障类信号（`SIGSEGV`、`SIGBUS`、`SIGFPE`、`SIGILL`）：VEH 回调经 `fault.c` 分类后调用 `kernel_fault`。
4. `kernel_block_begin` 返回"被信号打断"时，syscall 返回 `-EINTR` 或按 `SA_RESTART` 重启，这部分已经在 `core/` 里。

**不做的事。** 不实现"Windows 进程之间"的信号。Windows 上 guest 进程之间发信号需要实例服务，见阶段 7。本步骤完成后，进程给自己发信号、线程之间发信号、定时器信号、故障信号、终端产生的 `SIGINT` 可用。

**完成标准。**

- 回归套件里 `signal.*` 的用例在 Windows 上通过；gVisor 的 `sigaction`、`sigaltstack`、`sigreturn`、`kill`（对自身）、`alarm`、`itimer`、`fault` 套件在 Windows 上的失败名单与 macOS 一致。
- `windows/` 或 `host/win32/` 里没有任何 Linux 信号号和信号帧结构。

### 5.5 原地执行引擎

**前置。** 5.3 完成（只有一个 worker 入口）。可以与 5.4 并行。

**做什么。**

1. **macOS。** 把 `macos/worker.c` 里原地执行的部分（`map_image`、`install_x18`、`map_library`、`enter_guest`、`dispatch_syscall`、`clone_thread`、`capture_signal`、`dispatch_fault`），连同 `guest_code.c`、`guest_jit.c`、`syscall_entry.c`、`entry.S`，整理成 `Engine` 的一份实现：
   - 与宿主无关的部分（补丁点的来源和应用、syscall 跳板布局、写监视和 JIT 双映射的登记）进 `engine/native/`；
   - `MAP_JIT`、`pthread_jit_write_protect_np`、信号捕获、进入和返回的汇编进 `host/darwin/`。
   - `darwin_guest.c` 剩下的 `guest_code_available` 和 `guest_jit_*` 调用改为经 `Engine` 的能力接口（可执行映射、JIT 双映射）。
2. **Windows x64。** 模式 (i) 的 `find_profile`、陷阱改写、`handle_trap` 按同样的划分进 `engine/native/` 和 `host/win32/`。`ELF_RUNTIME_X86_SHADOW` 删除：一个可执行文件同时链接两个引擎，`engine_select` 在运行时选择——有匹配 profile 时用 native，否则用 shadow。`windows/build.py` 和 `build_x86_64_shadow.sh` 合并成一个构建，回归套件改为运行这一个可执行文件。
3. 补丁点的来源抽象成一个接口，profile 和运行时扫描是它的两份实现。两个平台的构建期 profile 生成（`macos/rewrite_x18.py`、`windows/build.py` 的 objdump 部分）共用这个格式。

**完成标准。**

- `engine/native/` 不包含任何宿主头文件。
- macOS 和 Windows x64 各只有一个 worker 可执行文件，引擎在运行时选择。
- `grep -rn ELF_RUNTIME_X86_SHADOW runtime/` 无结果。
- 回归套件在两个平台上的失败名单不增加；按 `PERFORMANCE_HANDOFF.md` 复测静态 PIE 在 native 引擎下的耗时，不下降。

## 本阶段完成后的状态

- 两个引擎：原地执行和影子翻译。影子翻译有一个骨架、两个翻译器。一个 worker 入口，引擎在运行时选择。
- 增加一个宿主不需要写引擎代码；增加一个 guest 架构不需要写宿主代码。
- 三个宿主和架构的组合（Darwin 上的 aarch64、Win32 上的 aarch64、Win32 上的 x86-64）在功能上的差异只来自宿主原语的能力，例如 Windows 没有 `fork`。

## 附录：5.1 的差异表

由执行者在 5.1 填写。
