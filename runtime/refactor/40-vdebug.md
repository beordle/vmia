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

macOS 的启动器还不是共用的命令行（`31-cli.md` 第 3 节、第 4 步），它的 `vmia run --gdb PORT` 把端口放进 `ELFRUN_GDB`；启动器（`host/darwin/process.c` 的 `worker_debug_arguments`）把它换成 worker 命令行前面的 `--debug=gdb=PORT`，两个 macOS worker 用 `debug_options_take` 收下自己的开关，引擎和其他宿主一样用 `gdb_rsp_port()` 读。worker 本身不读环境；macOS 改用 `RunSpec` 时只删启动器里的那次翻译。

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

一个宿主进程只有一个调试会话：`g_rsp`、`gdb_rsp_enabled` 和传输的两个描述符登记为 `host`（`tools/globals.txt`）。会话记着当前的引擎（`gdb_rsp_set_engine`），引擎停下或进入翻译代码时更新它，所以 `execve` 换了引擎以后失效回调仍然落在对的引擎上。还欠调试器的第一次停止（`gdb_entry_pending`）是引擎自己的字段。

`gdb_rsp_enabled` 是数据，`gdb_rsp_active()` 在头文件里内联读它：x86-64 引擎的无向量区（`core/no_vector.h`）在快速系统调用路径上要问它，而那里不能调用别处的函数；它列在 `tools/no_vector_symbols.txt` 的"Data the zone reads"下。

**一次只有一个线程和调试器说话。** 会话的 `stop_lock`（`core/host_sync.h` 的 `KernelMutex`）在线程停下时取得，调试器让它继续时放开；另一个线程同时停下就在锁上等，调试器在前一个继续之后才看到它的停止。停止回答里是停下的那个线程的 Linux tid（x86-64 取自 `X86ThreadState.task`，没有任务的引擎测试是 1）。

**客机退出。** 每个 worker 在结束进程的地方（正常退出和被信号结束）调用 `gdb_rsp_on_exit(status)`，参数是 Linux 的 wait status：低 7 位为 0 时发 `W` 和退出码，否则发 `X` 和信号，然后关掉连接。它也取 `stop_lock`，所以不会插进另一个线程和调试器的对话。调用点：`worker/linux_x86_64.c`、`worker/win32_x86_64.c`、`worker/win32_aarch64.c`、`worker/darwin_x86_64.c` 和 `host/darwin/fixed_native.c`。

**fork 的子进程放开会话。** 宿主 fork 出来的子进程（Linux、macOS 的 `x86_shadow_thread_alone`、`aarch64_shadow_forked`，Windows 在新宿主进程里的 `windows_run_fork`）调用 `gdb_rsp_fork_child()`：关掉自己那份监听和连接的描述符（`gdb_rsp_host_forget`，不发任何东西），清掉断点和单步状态，`gdb_rsp_enabled` 置 0；之后 `gdb_rsp_port()` 在这个进程里总是 0，所以它的 `execve` 也不会再开一个会话。调试器继续调试父进程，子进程照常运行，这就是 GDB 默认的 `follow-fork-mode parent`、`detach-on-fork on`。子进程从父进程带来的翻译可能仍在断点的地址处结束一个块；引擎在那里查会话的断点表（`gdb_rsp_has_breakpoint`），子进程的表是空的，所以照常继续。

一个宿主进程运行多个客机进程时（`22-single-process.md`），会话要挂到它调试的那个客机进程上（`KernelProcess`），调试器才能分得清进程。没有做：在进程内 fork 的客机窗口（`--debug window`）里，子进程与父进程共用会话，见第 4 节。

## 4. 已知的缺口

修过的四个（这一版之前）：GDB 不接受 x86-64 的 target 描述（缺 x87 和 SSE）；Linux 和 Windows 上客机退出时调试器只看到连接断开；x86-64 的停止回答总说线程 1；`fork` 的子进程继承会话，两个进程可能在一个连接上说话。做法见第 2、3 节，用例见第 5 节。

还没有的：

| 缺口 | 现象 | 处理 |
| --- | --- | --- |
| 不是 all-stop | 一个线程停下时其余线程照常运行，调试器读到的内存可能在变。`core` 已有冻结全部线程的原语（`kernel_snapshot_freeze`），但 AArch64 引擎是持着引擎锁停下的，在那里冻结别的线程会和要进引擎的线程互等 | AArch64 先在放开引擎锁的安全点停下，再在 `gdb_rsp_stop_context` 前后冻结和解冻其余线程 |
| 线程列表只有停下的那个 | `qfThreadInfo` 回答当前线程；`info threads` 只看到一个，`H` 包被接受但不切换 | 从进程的任务表列出全部线程；随 all-stop 一起做，切换线程才有意义 |
| 单步状态属于会话而不属于线程 | 一个线程单步时，另一个线程走到同一页也可能被当成单步停下 | 单步状态记在线程上（`X86ThreadState`、`AArch64ThreadState`） |
| 进程内 fork 共用会话 | `--debug window` 时子进程在同一个宿主进程里，没有 `gdb_rsp_fork_child`，它的停止也报给调试器，tid 是子进程的 | 会话挂到 `KernelProcess`（第 3 节最后一段） |

## 5. 验证

- **检查 L**：`tests/vdebug/run.sh` 用这次构建的 `vmia` 和 `VMIA_TEST_ROOTFS`。gdb 四例：从第一条指令单步（`rip` 前进），继续后客机输出与原生相同，gdb 报 `exited normally`；一个静态程序在断点处停下，`rax` 是断点前写进去的 `0x42`，再继续就以 `SIGSEGV` 停在出错的指令上；寄存器（`xmm0` 的低 64 位、`st0` 为 1、`fctrl` 为 `0x37f`，`set $rdi = 7` 之后程序以退出码 7 结束，gdb 报 `exited with code 07`）；fork（`sh -c '/bin/busybox false; echo forked-ok'`：子进程退出码 1，不能打断父进程的会话，gdb 看到父进程 `exited normally`）。lldb 一例：单步和继续。没有这次的修改时，退出的三例和 fork 一例都失败（检查过）。两个调试器都没有、或没有 `VMIA_TEST_ROOTFS` 时，L 说明跳过了这部分，不算失败；只有一个时跑那一个的用例。
- macOS：`tests/vdebug/test_vdebug_arm64.sh`、`test_vdebug_x86_64.sh` 驱动 macOS 的启动器（`ELFRUN_GDB`，现在经 worker 的 `--debug=gdb=PORT`），这里**没有跑过**；macOS 的 worker 和启动器只编译过（检查 B），iOS 的只编译过（检查 G）。
- Windows：x64 和 ARM64 的退出包、x64 的 `windows_run_fork` 放开会话**只编译过**，没有在 wine 或 Windows 上用调试器跑过。
- `tools/vtrace_darwin/` 也用这个协议（它自己的翻译器，没有引擎对象，失效回调忽略引擎参数）；只用 zig 编译过它的文件，没有在 macOS 上跑过，也不在任何检查里。
