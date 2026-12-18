# 40. 调试器接口（vdebug）

用 GDB 的远程串行协议（RSP）把客机程序交给调试器：在第一条指令前停下，单步，软件断点，读写寄存器和内存，客机收到致命信号时停在出错的那条指令上。调试器连 `127.0.0.1:PORT`，看到的是客机的 Linux 进程，不是 worker。

状态：x86-64（Linux、Windows x64、macOS 经 Rosetta 的 worker）和 AArch64（macOS、Windows ARM64）的引擎都接上了。**只在 Linux x86-64 上用 gdb 和 lldb 跑过**（检查 L，见第 5 节）；macOS 和 Windows 只编译过。

## 1. 怎么打开

```sh
vmia run --debug gdb=PORT --root /tmp/alpine /bin/busybox echo hi &
gdb -ex "target remote 127.0.0.1:PORT"          # 或 lldb -o "gdb-remote 127.0.0.1:PORT"
```

客机退出时调试器收到 `W`（退出码）或 `X`（结束它的信号），gdb 报 `exited normally`、`exited with code NN`，lldb 报 `exited with status = NN`。

它是一个调试开关（`core/util/debug_options.h`，`31-cli.md` 第 3 节）：`gdb_rsp.c` 在自己的表 `gdb_rsp_debug_options` 里声明键 `gdb`，带引擎的 worker 把这张表列进 `instance_debug_options`，`vmia run --debug help` 列出它；值不是端口时引擎拒绝启动。不走环境变量，`RunSpec` 也没有专门的字段。

macOS 的 `vmia` 也是共用的命令行（`31-cli.md` 第 4 步）：`vmia run --debug gdb=PORT` 和别的开关一样放进 `WorkerSpec` 交给 worker（`core/instance/worker_spec.h`），两个 macOS worker 用 `debug_options_set` 收下自己的开关，引擎和其他宿主一样用 `gdb_rsp_port()` 读。worker 不读环境。

## 2. 各部分归谁

| 部分 | 在哪里 | 管什么 |
| --- | --- | --- |
| 协议 | `engine/shadow/gdb_rsp.c`（源文件段 `shadow-debug`） | 包的收发和校验、断点表、单步状态机、停止回答（`T05`、`T0b`）、内存读写；与体系结构和宿主都无关 |
| 体系结构 | 引擎的 `GdbRspArchOps`（`x86_64_gdb.c`、`aarch64.c`） | target 描述（XML）、寄存器的编码、进程信息；寄存器从引擎保存的 `GuestContext` 读写 |
| 引擎 | `x86_64.c`、`aarch64.c` | 在安全点把线程交给 `gdb_rsp_stop_context`；断点和单步所在的页重新翻译（`GdbRspInvalidateFn`，参数是引擎） |
| 传输 | 接口 `core/host_rsp.h`，实现 `host/posix/gdb_rsp_host.c`、`host/win32/gdb_rsp_host.c` | 一个监听套接字、最多一个连接，宿主原语，与 `host_sync.h` 同类 |

`shadow-debug` 单独成段：协议要传输，只有带宿主段的程序（各 worker、引擎测试）才链接它；翻译器的单元测试和 `vmia-aot-build` 只链接 `shadow-common`，不带调试器。

x86-64 的寄存器在 `x86_64_gdb.c` 的一张表里，`g` 包、`p`/`P`、lldb 的 `qRegisterInfo` 和 target 描述都由它生成，所以四者不会不一致。描述是 GDB 要的三个 feature：`org.gnu.gdb.i386.core`（通用寄存器、`eflags`、段寄存器、`st0`–`st7` 和八个 x87 控制寄存器）、`org.gnu.gdb.i386.sse`（`xmm0`–`xmm15`、`mxcsr`）、`org.gnu.gdb.i386.linux`（`orig_rax`）。x87 和 SSE 的值在线程的 XSAVE 区里（标准格式的前 512 字节）：`XSTATE_BV` 里某个分量的位是 0 时它处于初始状态，读出的是 `FNINIT` 之后的值（FCW `0x37f`、MXCSR `0x1f80`，其余为 0），写入时把位置上；标记字在区里是缩写的一字节，读写时与 GDB 要的完整两字节互相换算。`orig_rax` 读出全 1（不在系统调用里），写入被忽略。

## 3. 状态的范围

一个宿主进程只有一个调试会话：`g_rsp`、`gdb_rsp_enabled` 和传输的两个描述符登记为 `host`（`tools/globals.txt`）。会话记着当前的引擎（`gdb_rsp_set_engine`），会话所属进程的线程停下或进入翻译代码时更新它，所以 `execve` 换了引擎以后失效回调仍然落在对的引擎上；别的客机进程的引擎从不记，它可能先于会话的进程结束、被释放。还欠调试器的第一次停止（`gdb_entry_pending`）是引擎自己的字段。

`gdb_rsp_enabled` 是数据，`gdb_rsp_active()` 在头文件里内联读它：x86-64 引擎的无向量区（`core/no_vector.h`）在快速系统调用路径上要问它，而那里不能调用别处的函数；它列在 `tools/no_vector_symbols.txt` 的"Data the zone reads"下。

**会话属于一个客机进程。** 第一次停下的线程所在的 `KernelProcess` 就是会话的进程（`g_rsp.process`）。引擎把停下或单步的线程的 `KernelTask` 交给会话（`gdb_rsp_stop_context`、`gdb_rsp_before_enter_context`、`gdb_rsp_after_enter_locked`、`gdb_rsp_stepping`）；别的进程的线程（`--debug window` 时进程内 fork 出来的子进程就在同一个宿主进程里）不停、不单步，它们的退出也不报给调试器（`gdb_rsp_on_exit` 带上进程）。没有任务的引擎（引擎测试、`tools/vtrace_darwin`）传 NULL，调试器看到线程 1。

**all-stop。** 一个线程要停下给调试器时，先让进程里的其余线程都停下，调试器让它继续时再一起放开，与 GDB 的 all-stop 模式一致。用的是 core 给快照的冻结（`KERNEL_STOP_PARK`），包成三个函数（`core/task/sys_signal.h`）：

- `kernel_debug_stop_others(task, regs)`：停下的线程不能持有进程的锁（持有时返回 `-EDEADLK`，会话退回只停这一个线程）。若已有别的冻结在进行（另一个线程正停给调试器，或在拍快照），它先在那里停着（`kernel_signal_park`，寄存器在它的 `task->regs` 里，那边的调试器能看到它），冻结结束后再取 FD、SIGNAL（和 `KERNEL_LOCKS_HOST` 的宿主锁），确认没有新的冻结后调用 `kernel_signal_stop_others(task, KERNEL_STOP_PARK)`：其余线程在下一次进内核（系统调用结束、安全点）时停住，寄存器在 `task->regs`，以后从那里继续。返回时进程是冻结的，锁都已放开：调试器停多久，别的进程给它发信号、`kill` 都不会被它的锁卡住（停住的线程被唤醒后看见仍在冻结，接着等）。线程在等的时候被另一个线程的 `execve` 或 `exit_group` 结束，返回 `-EINTR`，它就不再停。
- `kernel_debug_threads(task, each, context)`：冻结期间列出停下的线程和每个停住的线程（正在结束、没有停住的不列）。
- `kernel_debug_resume_others(task)`：解冻。

先冻结、再取会话的 `stop_lock`，顺序对所有线程一样，所以两个线程同时停下不会互等：后来的那个在冻结里停住，前一个继续之后它再成为停下的线程。它停下的原因若是一个断点，而调试器在前一次停止时删了这个断点，它就不再停（`gdb_rsp_stop_context` 再查一次断点表）。

AArch64 引擎是持着引擎锁停下的（`aarch64_shadow_gdb_stop_locked`），而别的线程要走到能停住的地方可能要这把锁，所以引擎给会话一对回调（`GdbRspEngineOps.unlock`、`lock`），冻结和解冻前后放开再取回它；x86-64 引擎停下时不持锁，不给。

**线程。** 停下时会话把线程排成一张表：停下的那个在前，其余按进程的线程表顺序，每个带寄存器（一个 `GuestContext`：停下的线程是引擎的那份，停住的线程是它的 `task->regs`）。`qfThreadInfo` 列出全部；`Hg` 选 `g`、`G`、`p`、`P` 读写哪个线程的寄存器，写给停住的线程的寄存器在它继续时生效（与 ptrace 改寄存器同一条路）；`Hc` 选不带线程的 `s` 单步哪个线程；`T` 问线程在不在。停止回答和 `qC` 是停下的那个线程的 Linux tid。

**单步属于一个线程。** 会话记着单步的线程（`step_tid`）。`vCont;s:TID;c`（GDB 默认的 `scheduler-locking replay`）单步 TID，其余线程继续；不带线程的 `s` 单步 `Hc` 选的线程，默认是停下的那个。只有这个线程完成单步、停下（x86-64 的 `single_rip` 只给它设，`gdb_rsp_before_enter_context` 只认它）；AArch64 的单步翻译是整页的、所有线程共用，别的线程执行到它的单步陷阱时不停，照常进下一条（`gdb_rsp_stepping`）。停在断点上的线程继续时跨过断点（`OVER_BP`），也只是它自己。

**客机退出。** 每个 worker 在结束进程的地方（正常退出和被信号结束）调用 `gdb_rsp_on_exit(process, status)`，参数是 Linux 的 wait status：低 7 位为 0 时发 `W` 和退出码，否则发 `X` 和信号，然后关掉连接。它也取 `stop_lock`，所以不会插进另一个线程和调试器的对话；不是会话的进程时什么也不做。调用点：`worker/linux_x86_64.c`、`host/win32/guest.c`、`worker/darwin_x86_64.c` 和 `host/darwin/fixed_native.c`。

**fork 的子进程放开会话。** 宿主 fork 出来的子进程（Linux、macOS 的 `x86_shadow_thread_alone`、`aarch64_shadow_forked`，Windows 在新宿主进程里的 `windows_run_fork`）调用 `gdb_rsp_fork_child()`：关掉自己那份监听和连接的描述符（`gdb_rsp_host_forget`，不发任何东西），清掉断点和单步状态，`gdb_rsp_enabled` 置 0；之后 `gdb_rsp_port()` 在这个进程里总是 0，所以它的 `execve` 也不会再开一个会话。调试器继续调试父进程，子进程照常运行，这就是 GDB 默认的 `follow-fork-mode parent`、`detach-on-fork on`。子进程从父进程带来的翻译可能仍在断点的地址处结束一个块；引擎在那里查会话的断点表（`gdb_rsp_has_breakpoint`），子进程的表是空的，所以照常继续。

**`--debug gdb-follow-fork`：跟随子进程。** 带上这个开关时，fork 的子进程不放开会话，而是给自己另开一个会话：`gdb_rsp_fork_child()` 一样关掉从父进程带来的监听和连接描述符、清掉断点和单步，但保留 `gdb_rsp_enabled`，把 `g_rsp.process` 清成 NULL（子进程第一次停下时认自己作会话的进程），再在一个新端口上监听——端口由内核挑（`gdb_rsp_host_listen(0, …)` 绑 0 号端口，`getsockname` 读回真实端口并打印那行 `vdebug: listening on 127.0.0.1:PORT`）。fork 只复制调用线程，子进程此刻单线程，所以不取停止锁也能动 `g_rsp`。它返回非 0，宿主 fork 钩子据此把子进程引擎的 `gdb_entry_pending` 置 1（x86-64 的 `x86_shadow_thread_alone`），于是子进程在第一条指令前为新调试器停下，和父进程用 `--debug gdb=PORT` 时一样；子进程后续的 `execve` 会话照旧跟随（`gdb_rsp_port()` 仍是 0，不会再开第二个会话），断点由控制脚本连上后重设。一个控制脚本盯着 stderr 上每一行 `listening`，就能给每个客机进程各配一个 gdb——这正是要在每个 Wine 进程里改写 `KUSER_SHARED_DATA` 所需要的。aarch64 和 Windows 的子进程也会重新监听，但还没有强制那个入口停顿（只编译过）。

**只读页改写的宿主归属。** 调试器读守护页（`PROT_NONE`）、写只读页（代码、`KUSER_SHARED_DATA`）走 ptrace 的 FOLL_FORCE 远程读写（`core/task/remote.h`，`m`/`M` 包里，写完由引擎回调 `invalidate_locked` 丢掉受影响的翻译）。这是宿主能力，所以 `gdb_rsp.c` 自己不引入 `kernel_remote_read/write`，只持一对函数指针（`gdb_rsp_set_remote_access`）；带宿主的构建用 `engine/shadow/gdb_rsp_remote.c` 的构造函数把它们注册进去。这个翻译单元单独成节（`sources.txt [shadow-debug-host]`），只有带宿主的目标（原生 worker）链接它——不跑调试器的引擎单元测试（`arch-*-engine-tests`）链 `gdb_rsp.c` 却不链它，于是不会把宿主原语拖进没有宿主的构建。没有注册时，对守护页和只读页的改写失败，普通可读写页仍照常。

## 4. 已知的缺口

第 4 节原来列的八个都已做完：GDB 接受 x86-64 的 target 描述；客机退出时发 `W`/`X`；停止回答带真实的 tid；宿主 fork 的子进程放开会话（上一版）；all-stop；完整的线程列表和按线程读写寄存器；单步属于线程；会话属于一个客机进程（上一版）。做法见第 2、3 节，用例见第 5 节。这一版又加上 `--debug gdb-follow-fork`：fork 的子进程不放开会话，而是各自开一个会话、各占一个内核挑的端口，一个控制脚本据此给每个客机进程配一个 gdb。

还没有的：

| 缺口 | 现象 | 处理 |
| --- | --- | --- |
| 不能只让一个线程走 | `set scheduler-locking on`（或 `step`）时 GDB 发 `vCont;s:TID`，只要 TID 走、其余仍停着；这里其余线程也一起继续。冻结是整个进程的 | core 的冻结按线程放开（一个线程的 `parked` 之外再有"仍被调试器停着"），会话照 vCont 的动作逐个放开 |
| non-stop 模式、`QNonStop` | 不支持，GDB 退回 all-stop | 要按线程停住和报告，先有上一行 |
| 一个连接服务多个进程 | `follow-fork-mode child` 已可用（`--debug gdb-follow-fork`），但每个客机进程各占一个端口、各要一个 gdb；多进程扩展（`multiprocess+`、`vFile`）不支持 | 在一个连接上按 `multiprocess+` 复用，把各子进程的端口并成一条会话 |
| 停下时持锁的宿主 | `KERNEL_LOCKS_HOST` 的 worker（macOS、Windows ARM64）在 AArch64 引擎里停下时持着的引擎锁就是宿主锁，靠 `GdbRspEngineOps` 放开；macOS x86-64 worker 的停止点持什么锁没有核对过 | 在这些宿主上跑第 5 节的用例 |

## 5. 验证

- **检查 L**：`tests/vdebug/run.sh` 用这次构建的 `vmia` 和 `VMIA_TEST_ROOTFS`。gdb 七例：从第一条指令单步（`rip` 前进），继续后客机输出与原生相同，gdb 报 `exited normally`；一个静态程序在断点处停下，`rax` 是断点前写进去的 `0x42`，再继续就以 `SIGSEGV` 停在出错的指令上；寄存器（`xmm0` 的低 64 位、`st0` 为 1、`fctrl` 为 `0x37f`，`set $rdi = 7` 之后程序以退出码 7 结束，gdb 报 `exited with code 07`）；fork（`sh -c '/bin/busybox false; echo forked-ok'`：子进程退出码 1，不能打断父进程的会话，gdb 看到父进程 `exited normally`）；threads（手写的两线程静态程序：一个线程在内存里计数，另一个等它数到 1000 后在断点处停下；`info threads` 列出两个线程，隔 0.3 秒读两次计数相同，说明计数的线程也停了，切到它读到它自己的 `rip`，`si` 单步的是它、停止报告给它、`rip` 前进一条指令，最后 gdb 写内存里的标志让程序退出）；window-fork（`--debug window=chunked`，一个程序 fork，父子都经过同一个断点：只有父进程停下，`rbx` 里 fork 的返回值不是 0，gdb 看到父进程 `exited normally`）；follow-fork（`--debug gdb-follow-fork`，同一个 fork 程序但走真正的宿主 fork：父进程在断点处 `rbx` 是子进程的 pid、不为 0 且 `exited normally`，子进程在 stderr 上另报一个端口，第二个 gdb 连上去在同一个断点处读到 `rbx` 为 0、`exited with code 03`）。lldb 一例：单步和继续。没有上一版的修改时，退出的三例和 fork 一例失败；没有这一版的修改时，threads 失败（`info threads` 只有一个线程，`Unknown thread 2`），window-fork 让 gdb 自己断言失败退出（子进程的停止被报给它）（都检查过）。修的时候发现会话的引擎指针会被子进程的引擎覆盖，子进程结束后父进程再停下就用到已释放的引擎，宿主段错误：`gdb_rsp_set_engine` 只认会话的进程。两个调试器都没有、或没有 `VMIA_TEST_ROOTFS` 时，L 说明跳过了这部分，不算失败；只有一个时跑那一个的用例。
- macOS：`tests/vdebug/test_vdebug_arm64.sh`、`test_vdebug_x86_64.sh` 驱动 macOS 的 `vmia run --debug gdb=PORT`，这里**没有跑过**；macOS 的 worker 和 `vmia` 只编译过（检查 B、G），iOS 的只编译过（检查 G）。
- Windows：x64 和 ARM64 的退出包、x64 的 `windows_run_fork` 放开会话**只编译过**，没有在 wine 或 Windows 上用调试器跑过。
- **检查 I** 在 Apple Silicon macOS 上运行 `tools/vtrace_darwin/test_vtrace_darwin.sh`。覆盖系统 `echo`、`ls`、`uname`、LLDB 单步和断点，以及并发的文件审计。传一个 Codex CLI 路径可以加跑 `codex --version` 对照。

## 6. Darwin 原生程序的会话文件审计

`vtrace_darwin` 在自己的进程内翻译启动的 Mach-O 程序。Darwin 翻译器保留 commpage
所选的 `ACNTVCT_EL0` 计时指令。普通 pthread 使用一个挂起创建的宿主 pthread，宿主
保留原生 TSD，翻译后的线程使用 guest 单独的 TSD 和寄存器状态。线程退出回到宿主的
pthread 入口清理。进程内的线程共用翻译缓存，发布后的代码不会在其他线程仍可能运行
它时被覆盖。LLDB 远程模式当前仅支持单线程。

启动参数为 `--session ID --audit-log PATH`。每个启动目标固定使用一个 ID。同一个
日志可以接收多个会话的追加写入。直接的 `execve` 和 `posix_spawn` 延续 ID，后者
把原来的文件动作、属性和环境交给宿主内核。日志记录成功的普通文件写入、带创建或
截断标志的打开、截断、重命名和删除，包含路径、PID、父 PID、操作及写入字节数。
审计模式关闭原有调用参数预览，文件内容不进入日志。

范围限于显式启动并能被翻译的原生程序。共享映射写入、任意 fork 进程树、对运行中
进程的附加，以及同一个 App Server 内多个 Codex 会话的自动识别均未验证。整个
Codex App Server 与 Codex 桌面壳（本机的 `ChatGPT.app`）都在 guest libpthread
查询 workqueue 支持时触发同一个初始化断言。
可以在原生 App Server 的受沙箱子命令入口显式启动 tracer，并传入调用方持有的会话
ID。这样可追踪该命令的写入，App Server 自己的文件 API 仍在 tracer 外执行。

在 SIP 开启的 Apple Silicon macOS 26.0.1 上验证了 `codex-cli 0.174.0-alpha.17`
的版本命令，以及两个原生 Codex App Server 通过受沙箱命令各自启动的复制操作。


### Apple Silicon HV

`vtrace_darwin --engine hv /bin/echo hello-hv` 用现有 Mach-O 装载器和 Darwin
系统调用分发启动真实的系统 `echo`。Linux HV worker 和此模式共用 Hypervisor
API、EL1 异常入口以及 16 KiB 页表查找。内存按 Mach-O、栈、共享缓存和 guest
申请的映射登记。Darwin 的 vCPU 配置启用数据地址的 top-byte-ignore，dyld
共享缓存的认证重定位由同一个 vCPU 使用 guest PAC 密钥完成。指令指针认证的
A 密钥按主程序的 Mach-O 子类型启用，让普通 arm64 程序的间接跳转收到普通地址。
异常入口使用非零 HVC 编号，避免有效的 guest `x0` 值被硬件虚拟机当成固件调用号。

这是单进程的开发工具路径。它以调用者权限代理宿主 Darwin 系统调用，应只用于
受信任的程序。Shadow 仍是默认模式，支持远程调试和跟踪子进程。
两种引擎共用 Darwin pthread 的启动和退出逻辑。HV 为每个 guest pthread 创建
独立的 vCPU 和 TLS，所有线程共用页表与 guest PAC 密钥。修改映射时暂停正在运行
的 vCPU，修改完成后，受影响的 vCPU 在继续执行前刷新 TLB。线程退出时释放
vCPU 和待回收的栈，再通知等待 join 的线程。对 Hypervisor 无法直接映射的已知
只读共享页，HV 使用页副本。

检查 I 同时验证两条路径。macOS `/bin/echo` 经 HV 原样输出，Linux 固定地址
ELF 验证页故障使用 `GuestMemory` 解析独立 backing，再将其映射到 vCPU。
pthread 用例在宿主原生执行、Shadow 和 HV 下分别运行，覆盖并发启动、TLS 隔离、
显式退出、从线程入口返回以及 join。

SIP 开启时，Codex CLI `0.174.0-alpha.17` 的 `--version` 和 `--help` 在两种
引擎下均成功退出。交互启动在 HV 下止于 `hv_vm_map` 返回 `HV_ERROR`，失败页
来自只读 Mach 映射。在 Shadow 下，交互启动止于 Darwin 库内的 `brk #0xb001`。

## 7. 用 Darwin 应用内核运行签名桌面程序

完整 Darwin Shadow worker 按客体可执行文件的签名身份执行库验证。对于来自宿主
只读卷的签名 arm64 主程序，VMIA 验证实际装入的 Mach-O slice 并保存签名证书的
指纹。dyld 请求 `F_CHECK_LV` 时，内核重新验证已打开的只读库文件中指定的
slice，只接受同一张签名证书。宿主提供文件内容和底层卷是否只读的事实，签名
身份由 VMIA 的代码签名验证器判断。

这一实现覆盖同证书签名的只读应用包。其他签名布局、可写卷上的应用包和恢复后
对签名身份的重新确认仍需验证。`mach_port_deallocate` 对当前 task 的空端口
和 dead-name 哨兵按 Darwin 语义成功返回，这也允许客户端释放 `mach_vm_region`
返回的空对象端口。
`mach_vm_region` 按地址查找覆盖查询点或紧随其后的映射。固定地址上的重映射
可能让内部记录的顺序不同于地址顺序。Darwin Mach 测试覆盖这种情况下返回的
区间与访问权限。
Darwin 内核通过 `KERN_OSTYPE` 和 `kern.ostype` 报告客体系统名 `Darwin`。
`KERN_VERSION` 报告当前所用 Darwin 系统库对应的宿主内核版本字符串，供 `uname()` 使用。

Darwin VFS 在路径和描述符上共用卷属性的打包逻辑。它报告 VFS 支持的卷属性、
能力和 UUID，按 Darwin 的固定字段顺序写入结果。UUID 由客体设备号派生，合并目录
使用提供其 inode 的底层卷设备号（见 `03-files.md`）。可用的宿主只读和 sealed 信息仍由已有文件原语取得。
检查 I 在原生 macOS 和 Shadow 比较路径与描述符的属性布局，以及短缓冲区返回的
完整长度。

SIP 开启时，Claude Desktop 19.9903.1 的三个卷属性查询都成功。将宿主 Preboot
以只读方式单独挂到 `/System/Volumes/Preboot` 后，CarbonCore 能区分它和
overlay 根卷，AppKit 继续初始化。HIServices 在登记应用时因拿不到 Launch Services
的应用序号（ASN）而终止。宿主能查到 `com.apple.coreservices.launchservicesd`，
Darwin 客体 bootstrap 还没有这个端点。


Darwin 为私有映射中的一段建立实时共享 memory entry 时，用同一个 backing
映射原地址和别名，只替换导出的页，保留原有访问权限。VMIA 先准备好拆分后的地址
区间记录，宿主重映射成功后再发布记录。检查 I 在原生 macOS 和 Shadow 上验证
双向写入可见，并检查两边的相邻页。

Shadow 的 LDRAA/LDRAB 按客体地址完成认证与写回，再通过 GuestWindow 转换
实际访存地址。检查 I 覆盖带偏移和写回的认证加载。

在 SIP 开启的本机 macOS 26.0.1 上，修复共享页与认证加载后，客体 launchd
启动 launchservicesd 与 runningboardd。最小 AppKit 程序成功创建 NSApplication，
GetCurrentProcess 返回 0，进程序号为 0x2002。测试主线程成功退出后，后台事件线程
仍可能在 CoreFoundation 触发 BRK，退出竞态尚未修复。

同一实例中的官方 Claude Desktop 19.9903.1 进入 V8 初始化，随后因 sandbox
虚拟地址预留失败而终止。跟踪记录了带 MAP_NORESERVE（0x40）的 mmap 请求连续返回
EINVAL。此次验证尚未显示 Claude 窗口。

完整系统服务启动后的第二次测试同样取得 AppKit 的有效 ASN。Claude 在更早的
虚拟内存预留步骤触发 BRK，日志显示 32 GiB 的 PROT_NONE 映射成功，随后两个
16 GiB 映射请求返回 ENOMEM。两次测试均尚未验证 Claude 出窗口。
