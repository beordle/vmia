# 54. 原生 WebAssembly Guest 执行通道（零 WASI + 零 AST 流式插桩 + ELF 混跑）

## 1. 背景与动机

`vmia.wasm` 通过 IR 解释器和在线/离线 AOT（[39-aot.md](39-aot.md)）在浏览器和 Node.js 中运行未修改的 Linux ELF。对没有源码的二进制程序，这是唯一方案；但对于**有源码的计算密集型 C/C++ 程序**，ELF → WASM 二进制翻译仍受制于两道物理墙：

1. **软件分页查表（SoftMMU）**：每次访存需查 `load/store` 表并做跨 64 KiB 块与越界检查；
2. **软件返回栈（`IrWasmJump`）**：每次 `RET` 和虚函数调用需查表 `return_call_indirect`，无法利用宿主 CPU 硬件返回栈预测器。

本设计为 `vmia.wasm` 新增一条**原生 WebAssembly Guest 执行通道**：允许有源码的 Linux 程序直接编译为 `wasm32-freestanding`（**不依赖 WASI**），直接吃满浏览器/WebKit 的原生 WASM JIT 算力，同时完整接入 VMIA 的 `core/` Linux 内核（VFS/overlay、`/proc`、`/dev`、管道、信号、Wisp 网络、Wayland），并与现有 x86-64 / AArch64 ELF 在同一个实例内通过 `execve` 无缝混跑。

## 2. 架构与接口

### 2.1 `execve` 双模识别（`\x7fELF` vs `\0asm`）

- `worker/wasm_x86_64.c` 在 `instance_start` 与 `exec_host.prepare` 中统一走 `wasm_prepare_program`：
  - 魔数为 `\0asm`（`0x00 0x61 0x73 0x6d`）时，标记 `WasmProcess.native_wasm = 1`，不走 ELF 解析；
  - 否则照旧走 `kernel_program_prepare(..., GUEST_ANY, ...)` 运行 ELF。
- 由此在同一个 VMIA 实例中，ELF 进程（如 `/bin/sh`）可以 `fork()` + `pipe()` + `execve()` 直接拉起原生 `.wasm` 子进程，标准流、管道、FD 继承与 `wait4()` 退出码完全一致。

### 2.2 零 WASI 契约与 64 位 ABI 复用（`core/` 零改动）

- Guest `.wasm` 仅导入一个核心函数：`vmia.syscall(nr: i64, a0..a5: i64) -> i64`。
- `worker/wasm_x86_64.c` 将 `self->process.machine` 设为 `GUEST_AARCH64`（采用现代 Linux `asm-generic` 系统调用号表与 64 位结构体布局），直接路由到 `linux_aarch64_syscall()`，**`core/` 无需任何修改**。

### 2.3 独立线性内存与 O(1) 按需精准同步

- Guest `.wasm` 持有自己独立的 `WebAssembly.Memory`（无需 `-fPIC` 动态重定位，也避免 guest 越界写破坏 VMIA 内核内存）。
- `guest_mirror.mjs` 的 `mirrorSyscall` 按 syscall 语义做精准字节区间拷贝（`mirrorRange`）：
  - 纯标量 syscall（`getpid`、`close`、`lseek`、`exit_group`、`clone` 等）**同步 0 字节**；
  - `write`/`read`/`openat`/`pipe2`/`uname`/`clock_gettime`/`wait4`/`fstat`/`getdents64` 等仅拷贝实际触碰的指针区间；
  - 当 guest 通过 `memory.grow`（如 `malloc`）扩容内存时，在进入 `core/` 前自动扩展 `WasmSpace` 映射。
- 嵌入方从 `vmia.mjs` 的 `programMemory`（`{bytes, limit}`）读到正在运行的 guest 自己的内存：内核的内存（`onMemory`）里没有它。共享内存的 `limit` 是链接时的 `--max-memory`，其余是 4 GiB（模块自己的上限从外面读不到）。guest 一直占着线程时定时器不会触发，所以要在 `stdout`、`stderr` 之类的回调里读。

每个线程都用同一份同步表（`embed/js/guest_mirror.mjs`）：跑内核的那个线程和 guest 的其他线程各有一个内核实例，
但哪个调用读写哪些字节只写一次。线程还要做两件事：
- 调用前把 guest 新增长的内存告诉内核（`mirrorGrowth`），否则内核认为刚分配的地址不存在；镜像块的查找和增长在
  地址空间的锁下进行（`native_wasm_lock_space`），因为几个线程会同时来。
- 一次调用从拷入之前到拷出之后（停下等待时也算）用 `mirrorEnter`、`mirrorLeave` 围住。两次调用之间没有人读镜像，
  所以最后一个离开的调用在镜像超过 4 MiB 时按 `MADV_DONTNEED` 放掉它；否则 guest 读写过文件的内存在内核里都会一直
  留着一份。几个线程的调用可以一直首尾重叠，没有谁是最后一个，所以超过之后，新来的调用先等正在进行的都离开。其中可能有一个正
  睡在内核里、等的就是这个线程，所以最多等 20 毫秒；白等一次，下次要到两倍大时才再等。
- 别的线程增长共享内存后，本线程的 `memory.buffer` 可能还是旧长度，用之前先刷新（`embed/js/shared_memory.mjs`）。

`tests/wasm/native_wasm_thread_files.mjs` 让一到八个线程在内存增长的同时做文件调用，并逐字节核对。

### 2.4 `vmia.meta` 特征码与零 AST 流式插桩（`runtime/embed/js/wasm_stream_instrument.mjs`）

原生 WASM 的调用栈对宿主不可见，普通同步 syscall 不受影响，但真 `fork()` 与单线程阻塞 syscall（`KERNEL_PARK`，如读空管道、`wait4`）需要把调用栈落入线性内存：

1. **可选自定义段 `vmia.meta`（Section ID = `0`）**：
   - 格式：`magic "VMIA"` (4B) + `flags` (u32 LE: bit 0 = `NEEDS_ASYNC`, bit 1 = `HAS_BITSET`) + `asyncBase` (u32 LE) + 可选染色函数位图；
   - 当 `flags & 1 == 0` 时，加载器 **0 ms 直接原样透传实例化**，不解析任何代码段。
2. **零 AST 流式重写**：
   - 未调 syscall 的纯算力函数（实际项目中通常占 90%+）**不解码任何指令，整段字节直接 `Uint8Array.set`（`memcpy`）透传**；
   - 仅对染色函数做单遍线性重写：带轻量操作数类型栈追踪（支持 `-O2` 下跨 `call` 的操作数栈自动 spill）、`br`/`br_if`/`br_table` 跳转深度修正，以及 Unwind/Rewind 状态机；
   - 通过导入可变全局 `vmia.__async_base` 在实例化后动态 `memory.grow(1)` 分配 64 KiB `async_stack`，无需特殊的 `--global-base` 链接参数。
3. **真 `fork()`、`KERNEL_PARK` 与可移植热快照（`VMIAWASM`）闭环**：
   - `SYS_clone`（无 `CLONE_VM`）直接复用 `core/` 的 `kernel_inprocess_fork`，触发父进程 Unwind → 整块拷贝独立线性内存给子进程实例 → 父进程 Rewind 返回 `child_pid`，子进程 Rewind 返回 `0`；
   - 阻塞 syscall 返回 `KERNEL_PARK` 时触发 Unwind 并返回 `KERNEL_SLICE_PARKED`；事件就绪后 `run_slice` 重试 syscall 并经 `native_wasm_resume` 注入返回值后 Rewind 恢复执行；
   - **可移植快照（`Vmia.snapshotNativeWasm` / `Vmia.restoreNativeWasm`）**：在任意 syscall 边界触发 Unwind，将 `asyncBase`、线性内存大小、原始未插桩 `.wasm` 与所有非零 64 KiB 内存页打包成平台无关的 `VMIAWASM` v1 二进制流（实测计数器快照仅 136 KB），可在全新实例中逐字节无损恢复继续执行；后续在原生端 `vmia`（Linux / macOS / Windows）集成轻量 WASM JIT（如 WAMR Fast JIT）后，即可直接加载同一份 `VMIAWASM` 快照实现浏览器 ↔ 桌面全平台跨架构热迁移。

### 2.5 SDK 里的 musl：符号表自己读

`tools/build_guest_wasm_sdk.sh` 把上游 wasi-libc 的 musl 对象挑一部分放进 `libvmia_musl_pure.a`：碰到 WASI 的（任何名含 `__wasi_` 或 `__imported_wasi_` 的符号，定义或引用）和与 `libvmia_libc.a` 重复定义全局符号的，都不要。挑选由 `tools/wasm_objects.py` 直接读每个对象的 `linking` 自定义段符号表（未定义且无显式名的符号取 import 段的字段名），不调用宿主的 nm：zig 不带 llvm-nm，GNU nm 读 WebAssembly 对象什么也不列，那样筛不掉任何对象（一度让 CI 的自托管 runner 上检查 V 失败）。与 llvm-nm 18 的结果逐个比对过：zig 0.15.2 的 734 个对象，留 576 个，完全一致。

`tools/build_guest_musl_sdk.py`（完整的 C/C++ SDK）不挑：它编译上游 musl 1.2.5 发行包的全部源码，发行包原样放在 `third_party/musl/`，脚本核对 SHA-256，构建不联网。不用 zig 自带的那份，因为 zig 每个版本都把一部分 musl 源码搬进自己的 `lib/c`：0.15.2 没有 `strcasecmp`、`abs`、`bzero`，0.17.1 连 `unistd/` 也没有，编出来的 `libc.a` 就缺这些函数。静态链接时 `__cpp_exception` 和 `__c_longjmp` 两个异常标签来自 `eh_tags_static.o`。zig 0.17.1 的 compiler-rt 与 musl 都有 `__sinl`、`__cosl` 而参数不同，wasm-ld 会警告；取用的是 musl 的那份，`libc_whole` 用例查 `sinl`、`cosl`、`tanl` 的结果。

### 2.6 协作式调度：在系统调用处让出

原生 WASM guest 的调用栈在 V8 的栈帧里，宿主拿不走，所以它**不被抢占**：只在系统调用的边界让出 worker，快照和迁移也只在这里（2.4）。x86-64 和 AArch64 guest 不同，它们的状态在 worker 手里，靠燃料随时可停（34-wasm.md 第 6.2 节）。约定是：

1. **`sched_yield` 一定让出**：core 记下 `KernelTask.yield_slice`（36-scheduler.md 第 6 节），`vmia_native_wasm_syscall` 给嵌入方动作 4，嵌入方像快照一样 Unwind，并把返回值存进 `resume_ret`；`native_wasm_run` 返回 -2（`KERNEL_SLICE_YIELD`），下一片 Rewind 后这次调用照常返回。
2. **时间片用完的第一次系统调用让出**：一片从 `run_slice` 开始算，过了 `NATIVE_WASM_SLICE_NS`（10 ms）之后的第一次系统调用以同样的方式让出。读时钟在 wasm 上要经 JS 的 `performance.now()` 和 BigInt，约占一次 `getpid` 的一半，所以不是每次都读：两次读之间的调用数按调用的快慢倍增或减半，让两次读相隔约 `NATIVE_WASM_CLOCK_NS`（1 ms），最多隔 `NATIVE_WASM_CLOCK_STRIDE_MAX`（256）次。调用很慢时每次都读；调用很快时 256 次读一次。代价是：从很快的调用突然变成很慢的调用，最多晚 256 次调用才发现时间到了。
3. **没插桩的模块**（`vmia.meta` 说不需要异步，或者根本没有通往系统调用的函数）不能 Unwind，动作 4 被忽略，照旧跑下去。
4. **一直不做系统调用的纯计算**谁也让不出来：同一实例的其他进程、Ctrl-C 和页面的输入都要等它下一次系统调用。这是协作式的限制，不加回边检查就没有办法；回边检查（再配 JSPI 或 COOP 才收得到页面的消息）留作以后，见第 4 节。

测量（Linux x86-64 容器，Node，空闲时同机交错各 5 次，含约 30 ms 启动）：100 万次 `getpid` 改前 202–214 ms，改后 208–221 ms，每次调用多约 9 ns（约 4%）；每次都读时钟的版本是 376–384 ms（另一次、机器忙时测的）。

`call_indirect` 也算进染色（2.4）：经函数指针走到系统调用的函数，以及调用点，都要能 Unwind，否则在 musl 的 `f->write` 这类路径上让出、停下或 `fork` 会丢掉中间那一层的状态（修之前实例卡死）。染色在直接调用之外加两条：一个函数被染色，它的签名就算"可能停下"，以这个签名（按结构比较）做 `call_indirect` 的函数和调用点都被染色；模块导入了表、或者是动态库（`dylink.0`）时，表里可能是看不见的函数，于是所有 `call_indirect` 都算。`vmia.meta` 的位图只往里加，不再代替扫描：Unwind 对不对由运行时负责。JS（`wasm_stream_instrument.mjs`）和 C（`engine/wasm_jit/instrument.c`）逐字节一致，`tests/arch/wasm_jit_a1_interop.sh` 有一个经函数指针的用例。

### 2.7 `vmia-mt.wasm` 上的线程：跑在第一次跑它的 worker 上

共享内存的 guest（`--shared-memory`）在 `vmia-mt.wasm` 上，`CLONE_THREAD` 给每个线程一个 core 的 `KernelTask`（`vmia_native_wasm_spawn_thread_mt`），由 M:N 调度器分给各个 worker：worker 0 是 `vmia.mjs`，其余是 `mt_worker.mjs`，每个 worker 有自己的一份 guest 实例，共用 guest 的线性内存。进程的主线程固定在 worker 0。

一个线程 Unwind 之后，它的帧在线性内存里（`asyncBase` 之后），但是否已经开始、停在哪次调用（`parkedCall`）、信号和 SA_RESTART 要重做的调用，这些记在**跑它的那个 worker 的 JavaScript** 里，别的 worker 看不到。所以线程第一次被调度时，`run_slice` 用 `kernel_sched_pin` 把它钉在这个 worker 上（`KernelSchedThread.pinned`，worker 号加一，0 表示哪里都行；原来只能钉在 worker 0 的 `pin_worker0` 是它的特例）。同一进程的不同线程仍然分在不同 worker 上并行。

钉之前（2026-12-16 查清）：线程让出后被另一个 worker 拿走，那边没有它的记录，就当成新线程从入口重跑；`native_wasm_mt` 十次里挂四次，打出的日志里同一个线程开头出现两次。另外 `mt_worker.mjs` 让出后没有把状态置为 REWINDING（`vmia.mjs` 置了），第二片会从 Unwind 的状态进入；worker 0 遇到别的 worker 起的线程时直接当它退出，现在从 core 读它的上下文（`vmia_native_wasm_get_thread_ctx`）。

代价：线程不能为了负载均衡换 worker；一个 worker 上钉了两个忙的线程时，它们分时，别的 worker 可能空着。要搬，得先把上面那些 JavaScript 状态挪进 core 的 `WasmThread`，见第 4 节。

### 2.8 自己一个 worker 的线程：futex 不经过 core

SDK 的 musl 先用 `0x564d0006`（`VNR_VMIA_THREAD_SPAWN`）建线程：`vmia.mjs` 给它一个专门的 worker（`native_wasm_mt_worker.mjs`），线程在里面一口气跑完，不经 M:N 调度（2.7 是另一条路：`CLONE_THREAD`）。这样的线程等 futex 是在 guest 线性内存上 `Atomics.wait`，core 的 futex（`core/event/futex.c`）里没有它；主线程在有这种 worker 时也一样。所以凡是叫醒或搬动等待者的操作都得在 `handleSharedFutex` 里答，送进 core 的那一个找不到人，等待者就永远睡着：`FUTEX_WAIT`/`WAIT_BITSET`、`FUTEX_WAKE`/`WAKE_BITSET`、`FUTEX_REQUEUE`、`FUTEX_CMP_REQUEUE`、`FUTEX_WAKE_OP`。`Atomics` 不能把等待者挪到另一个字上，所以要被 requeue 的等待者改为直接叫醒：这是 futex 等待者本来就得容忍的虚假唤醒，结果和 Linux 一样（`FUTEX_REQUEUE` 返回叫醒的个数，`FUTEX_CMP_REQUEUE` 加上搬走的个数）。`FUTEX_WAKE_OP` 用 `Atomics` 的原子操作改第二个字，比较和 Linux 的 `futex_atomic_op_inuser` 一样（移位超过 31 取低 5 位，未知的操作和比较是 `ENOSYS`）。

修之前（2026-12-16 查清）：只有 WAIT 和 WAKE 在 JavaScript 里，其余送进 core。musl 的 `pthread_cond_broadcast` 只放第一个等待者，每个醒来的等待者拿到互斥锁后用 `FUTEX_REQUEUE` 把下一个挪到锁上；core 里没有等待者，下一个就一直睡在自己的 barrier 上（值已是 0），`join` 它的主线程也跟着睡。`native_wasm_mt_pthread.mjs` 的 C++ 用例在 8 个并行时 1320 次里挂 10 次（C++ 运行时里两个线程同时等同一个条件变量时才走到 requeue），CI 的 `vmia:ci-linux-3` 曾挂一个多小时。现在用例 `c_cond_broadcast_mt` 每轮广播给 3 个等待者，300 轮；改前 3 次挂 3 次。

**常见的等和叫醒不出 wasm。** 每次系统调用的参数在 JavaScript 里都是对象（BigInt），而 WebKit 把共享内存算进每个线程的堆，内存有 1 GB 时要攒下几百 MB 垃圾才回收：线程抢一把忙锁，网页进程就涨到几 GB。所以带线程的 libc（`vmia_musl_bridge.c` 的 `vmia_futex`）对进程私有的 futex 直接用 `memory.atomic.wait32` 和 `memory.atomic.notify`，与 `Atomics.wait` 共用一份等待者名单。仍归 JavaScript 的：带超时的等待；等过 20 毫秒的，由它看程序是否已结束、是否要停下；以及一个 worker 里轮流跑的线程，它们的等待者只在 core 里，所以一次 `notify` 真的叫醒过人之后才在 wasm 里等。2026-12-30，Linux x86-64，4 核，Node 22：一个网格计算任务的主线程从每秒最多 4.5 万次 futex 调用降到几乎没有，`thread_alloc` 四线程从 1693 毫秒到 965 毫秒。检查：`tests/wasm/native_wasm_thread_futex.mjs`。

**让出处理器也不出 wasm。** 空闲的线程池会不停调用 `sched_yield`。专门 worker 里的线程由宿主调度，让出对它没有意义，所以 `vmia_yield` 直接返回；每 1024 次才真正进一次内核，好让信号和进程退出送达。

**这些 worker 由谁建。** 浏览器启动一个 worker 要用建它的那个线程的事件循环。guest 的线程建了另一个线程，接着在 `Atomics.wait` 里等它，事件循环就停了：在 WebKit 里新 worker 永远起不来，两边一直互等。所以 worker 只由 `thread_spawner.mjs` 建，它自己也是一个 worker，不跑 guest 的代码，也从不等待；要线程的一方（主线程，或另一个线程）发一条消息就可以立刻睡下。线程因此没有数量上限，也不用预先建好；每个 worker 的内核栈和 TLS 归它管，线程结束后留给下一个。`Vmia.load` 在 guest 开始之前等它就绪。

**怎么停。** WebKit 停不掉无限期睡在 `Atomics.wait` 里的 worker，它建的 worker 也跟着留下，所以 futex 的等待分段（没有快照机制时每段 100 毫秒）。

2026-12-28 在 WebKitGTK 2.52.6（Linux x86-64，`tests/wasm/webkit.mjs`）上，guest 不插桩：改之前建一个线程并等它，12 秒没有结果；改之后 24 个线程一个建一个 1.2 秒，40 个同时存在 1.0 秒，中途结束网页的 worker 后线程不再运行。

**怎么结束程序。** `exit`、`execve` 和崩溃都发生在 guest 调用 JavaScript 的途中，得把它的调用栈整个丢掉。抛 JavaScript 异常不行：C++ 的 `catch (...)` 会接住它，而 `std::terminate` 里正有一个，于是 `abort` 永远不结束。`guest_exit.mjs` 的 `endGuest` 因此用一个真的 wasm trap，它不会被 wasm 接住，JavaScript 再抛出同一个对象也一样；结束的原因记在旁边，外层用 `reasonOf` 取回。别的线程 `exit_group` 或崩溃时，睡在 `Atomics.wait` 里的线程没人叫醒，所以每段等待之后问一次 core 程序是否已经结束。检查：`tests/wasm/native_wasm_exit.mjs`（在 Node，主线程和另一个线程各四种结束方式）；2026-12-29 同样的程序在 WebKitGTK 2.52.6 上也都结束。

优先级继承的操作（`LOCK_PI`、`WAIT_REQUEUE_PI` 等）的状态在 core，仍送进去：专门 worker 里的线程在 core 里阻塞不了（`vmia_native_wasm_syscall_on` 不处理 `KERNEL_PARK`），见第 4 节。

### 2.9 `munmap` 的页都能再用

线性内存只增不减，所以 guest 的 libc 必须自己记住 `munmap` 还回来的页，忘掉的页到进程结束都不能再用。`guest/wasm32/musl-arch/vmia_page_pool.h` 把空闲区的记录放在空闲区自己的第一页里，数量没有上限；记录按地址组成 treap，每个节点知道子树里最大的一块。相邻的空闲区总是合并；分配取地址最低的、够大的一块，没有才增长（至少 4 MB，与上次增长相连时接着用剩下的）。记录不放在区的最后一页：分离的线程 `munmap` 自己的栈时还在用栈顶。

以前是一张 256 项的表，满了以后 `munmap` 的页直接丢掉，而且每次只与一侧的邻居合并。一个约 1.4 万个三角形的网格计算任务，线性内存峰值单线程从 898 MB 降到 278 MB，四线程从 1666 MB 降到 288 MB（Linux x86-64，Node），单线程输出逐字节相同。

检查：`tests/core/test_wasm32_page_pool.c`（E）用随机的分配和释放对照逐页的占用表。没有做的：`mremap` 仍返回 `ENOMEM`，`realloc` 大块时新旧两份同时存在；没有在 WebKit 里测。

### 2.10 多个线程同时分配内存

musl 的堆（mallocng）只有一把锁。在 Linux 上抢不到锁只是一次 futex；在这里 futex 要出 wasm 调 JavaScript，线程一多就都耗在抢锁上：一个网格计算任务四线程比单线程还慢，每个线程约 75% 的时间在 futex 里。两处改动：

- `guest/wasm32/musl-arch/vmia_thread_cache.c`：带线程的 libc 里，`malloc` 和 `free` 给每个线程留一个小缓存，4 KB 以内的块多半不碰锁；某一档空了，一次加锁从堆里拿一组。堆仍只有一个，缓存里的块对它来说是用着的块，谁释放的内存别的线程都能用。每个线程每一档最多压 16 KB，线程结束时还回去。归还在 `__pthread_exit` 拿任何锁之前：`fork` 先拿堆的锁再拿线程表的锁，反过来会死锁。单线程的 libc 不变。
- `shared_memory.mjs` 的 `refreshed`：`memory.grow(0)` 在 V8 里要拿全进程的一把锁并打断每个线程，单独一个线程 0.4 微秒，四个线程同时每次 4 微秒。知道自己读写到哪里的调用者（futex 只读四个字节）说出来，够得着就不刷新。

2026-12-30，Linux x86-64，4 核，Node 22，那个网格计算任务：

| 线程 | 之前 | 只改 `refreshed` | 都改 | 都改后的 CPU 时间 |
|---|---|---|---|---|
| 1 | 66 s | | 67 s | 70 s |
| 2 | 55 s | | 38 s | 69 s |
| 4 | 101 s | 87 s | 28 s | 72 s |

输出相同，四线程的线性内存峰值从 353 MB 变成 375 MB。WebKitGTK 2.52.6 里四线程从 133 s 到 73 s（单线程 103 s）。检查：`tests/wasm/native_wasm_thread_alloc.mjs`（内容、对齐、跨线程释放，和线程反复起停后内存不再增长）。程序链接时写的最大内存只是愿望：宿主给不了（手机上常见，有的引擎一次就要把上限整段留出来），`sharedMemoryUpTo` 就每次少要四分之一，直到给为止，`programMemory.limit` 说的是实际得到的。

没有做的：大于 4 KB 的块、`calloc`、`realloc` 和 `aligned_alloc` 仍直接用堆。

## 3. 实测结果

测试环境：macOS Apple Silicon，Node v24.3.0，`zig 0.15.2`。

1. **真实上游开源库（未修改 Facebook Zstandard `runtime/third_party/zstd/zstd_decoder.c`）**，40 轮 × 379 KiB（14.8 MiB）解压 + `/tmp` 落盘 + `fork()`/`pipe()`/`waitpid()` 子进程校验（哈希一致 `0x6a859589`）：
   - `zstd_app.wasm`（`vmia-cc` 零 WASI 原生 WASM32，388 KB）：**23.9 ms（618.1 MiB/s）**；零 AST 透传率 **94.4%**（63,392 / 67,183 B），插桩膨胀 **2.7%**；
   - `zstd_app.elf`（同源码 x86-64 Linux 静态 ELF，1.9 MB，VMIA 在线 JIT）：**588.8 ms（25.1 MiB/s）**；
   - **原生 WASM 通道快 24.6×，体积小 5×**。
2. **50 MiB 堆内存 syscall 延迟**：10,000 次 `getpid()` 耗时 **8.2 ms（0.82 μs/次）**。
3. **验证用例**：`tests/wasm/native_wasm_guest.mjs`（接入检查 V `tests/wasm/run.sh`）。其中 6–8 是 2.6 节的：父进程忙等子进程的回答，子进程要等父进程的时间片结束才能跑；有 `sched_yield` 时第 1 圈就等到（原生单 CPU 也是 1 圈），只有非阻塞 `read` 时靠时间片（原生 1.8 万到 3.6 万圈）；经函数指针的阻塞 `read` 停下再恢复，调用者的局部值不丢。

## 4. 尚未完成与已知限制

- **内嵌指针结构体**：借壳 64 位 `aarch64` ABI 时，带内嵌指针的 syscall（如 `iovec`/`msghdr`/`sigaction`/`execve` 参数数组）需由 guest libc 包装层做 32→64 位指针扩展；
- **纯计算不让出**（2.6）：不做系统调用的循环会挡住同一实例的所有进程和页面；
- **`argv`/`envp` 传递与 `vmia-musl` SDK**：当前原型 `_start()` 未接收 `argv`/`envp`，正式 `vmia-musl` 工具链将在后续提交中独立落地；
- **线程不换 worker**（2.7）：`vmia-mt.wasm` 上一个线程钉在第一次跑它的 worker 上；要能搬，线程停下时的 JavaScript 状态（`parkedCall`、要重做的调用）得先归 core 的 `WasmThread`；
- **专门 worker 里的线程不能在 core 里阻塞**（2.8）：`vmia_native_wasm_syscall_on` 不处理 `KERNEL_PARK`，所以这种线程的优先级继承 futex（`LOCK_PI` 等）和其他会阻塞的系统调用还不对；
- **跨端快照**：原生宿主 WASM JIT 的跨端快照保存/恢复将在后续迭代中补齐；
- **未在浏览器和原生 Linux/Windows 宿主上运行**：本次仅在 macOS 上的 Node v24 中实测验证。
