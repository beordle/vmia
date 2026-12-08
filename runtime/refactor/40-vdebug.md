# 40. 调试器接口（vdebug）

用 GDB 的远程串行协议（RSP）把客机程序交给调试器：在第一条指令前停下，单步，软件断点，读写寄存器和内存，客机收到致命信号时停在出错的那条指令上。调试器连 `127.0.0.1:PORT`，看到的是客机的 Linux 进程，不是 worker。

状态：x86-64（Linux、Windows x64、macOS 经 Rosetta 的 worker）和 AArch64（macOS、Windows ARM64）的引擎都接上了。**只在 Linux x86-64 上用 lldb 跑过**（检查 L，见第 5 节）；macOS 和 Windows 只编译过。

## 1. 怎么打开

```sh
vmia run --debug gdb=PORT --root /tmp/alpine /bin/busybox echo hi &
lldb -o "gdb-remote 127.0.0.1:PORT"
```

它是一个调试开关（`core/util/debug_options.h`，`31-cli.md` 第 3 节）：`gdb_rsp.c` 在自己的表 `gdb_rsp_debug_options` 里声明键 `gdb`，带引擎的 worker 把这张表列进 `instance_debug_options`，`vmia run --debug help` 列出它；值不是端口时引擎拒绝启动。不走环境变量，`RunSpec` 也没有专门的字段。

macOS 的启动器还不是共用的命令行（`31-cli.md` 第 7 节），它的 `vmia run --gdb PORT` 把端口放进 `ELFRUN_GDB` 传给 worker，`host/darwin/fixed_native.c` 用同一个解析函数 `gdb_rsp_parse_port` 读。macOS 改用 `RunSpec` 时这条路删除，换成 `gdb_rsp_port()`。

## 2. 各部分归谁

| 部分 | 在哪里 | 管什么 |
| --- | --- | --- |
| 协议 | `engine/shadow/gdb_rsp.c`（源文件段 `shadow-debug`） | 包的收发和校验、断点表、单步状态机、停止回答（`T05`、`T0b`）、内存读写；与体系结构和宿主都无关 |
| 体系结构 | 引擎的 `GdbRspArchOps`（`x86_64.c`、`aarch64.c`） | target 描述（XML）、寄存器的编码、进程信息；寄存器从引擎保存的 `GuestContext` 读写 |
| 引擎 | `x86_64.c`、`aarch64.c` | 在安全点把线程交给 `gdb_rsp_stop_context`；断点和单步所在的页重新翻译（`GdbRspInvalidateFn`，参数是引擎） |
| 传输 | 接口 `core/host_rsp.h`，实现 `host/posix/gdb_rsp_host.c`、`host/win32/gdb_rsp_host.c` | 一个监听套接字、最多一个连接，宿主原语，与 `host_sync.h` 同类 |

`shadow-debug` 单独成段：协议要传输，只有带宿主段的程序（各 worker、引擎测试）才链接它；翻译器的单元测试和 `vmia-aot-build` 只链接 `shadow-common`，不带调试器。

## 3. 状态的范围

一个宿主进程只有一个调试会话：`g_rsp`、`gdb_rsp_enabled` 和传输的两个描述符登记为 `host`（`tools/globals.txt`）。会话记着当前的引擎（`gdb_rsp_set_engine`），引擎停下或进入翻译代码时更新它，所以 `execve` 换了引擎以后失效回调仍然落在对的引擎上。还欠调试器的第一次停止（`gdb_entry_pending`）是引擎自己的字段。

`gdb_rsp_enabled` 是数据，`gdb_rsp_active()` 在头文件里内联读它：x86-64 引擎的无向量区（`core/no_vector.h`）在快速系统调用路径上要问它，而那里不能调用别处的函数；它列在 `tools/no_vector_symbols.txt` 的"Data the zone reads"下。

一个宿主进程运行多个客机进程时（`22-single-process.md`），会话要挂到它调试的那个客机进程上（`KernelProcess`），调试器才能分得清进程。没有做。

## 4. 已知的缺口

| 缺口 | 现象 | 处理 |
| --- | --- | --- |
| GDB 不接受 x86-64 的 target 描述 | `warning: Architecture rejected target-supplied description`，寄存器全读不到。描述里只有通用寄存器和段寄存器，GDB 的 `org.gnu.gdb.i386.core` 要求 x87 寄存器，还要 `org.gnu.gdb.i386.sse`。lldb 只按描述读，所以能用 | 补上 x87 和 SSE 的寄存器（`g` 包的布局随之变）；补完后 `tests/vdebug/run.sh` 改用 gdb 再跑一遍 |
| Linux 上客机退出时调试器只看到连接断开 | lldb 报 `exited with status = -1 ... lost connection`，没有 `W` 包。`gdb_rsp_on_exit` 只有 `host/darwin/fixed_native.c` 调用 | 在 core 的进程退出路径上调用，所有宿主一样 |
| x86-64 的停止回答总说线程 1 | `x86_gdb_stop` 传 tid 1；多线程程序在调试器里只有一个线程 | 传停下的那个线程的 tid，并回答 `qfThreadInfo` |
| `fork` 出来的子进程继承了会话 | 子进程的 `gdb_rsp_enabled` 仍是 1，连接的描述符也继承下来：两个进程可能同时在一个连接上说话。没有测过 | 子进程里关掉会话（或像 `follow-fork-mode` 那样只留一边），先写用例 |

## 5. 验证

- **检查 L**：`tests/vdebug/run.sh` 用这次构建的 `vmia` 和 `VMIA_TEST_ROOTFS`，以 lldb 驱动两例：从第一条指令单步两次（`rip` 每次都前进），继续后客机输出与原生相同；一个静态程序在断点处停下，`rax` 是断点前写进去的 `0x42`，再继续就以 `SIGSEGV` 停在出错的指令上。没有 lldb 或没有 `VMIA_TEST_ROOTFS` 时 L 说明跳过了这部分，不算失败。
- macOS：`tests/vdebug/test_vdebug_arm64.sh`、`test_vdebug_x86_64.sh` 驱动 macOS 的启动器（`ELFRUN_GDB`），这里**没有跑过**。
- Windows：**没有跑过**。
- `tools/vtrace_darwin/` 也用这个协议（它自己的翻译器，没有引擎对象，失效回调忽略引擎参数）；只用 zig 编译过它的文件，没有在 macOS 上跑过，也不在任何检查里。
