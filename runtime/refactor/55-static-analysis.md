# 53. 静态分析（检查 J）

状态：已实现（`tools/static_analysis.sh`、仓库根的 `.clang-tidy`、`check_build.sh` 的检查 J、moon 的
`check-linux-static`，在 `ci-linux` 里）。发现数为零，只有一个只减不增的基线（第 4 节末，8 条）。只在本机（x86-64 Linux，
clang 18）跑过；CI 的 Linux 运行器有没有 clang-tidy，见第 6 节。

## 1. 分析什么

- **单元**：Linux x86-64 worker 的每个 C 单元（`sources.sh` 的 `linux-x86_64-worker` 目标，去掉
  `third_party/` 和汇编 `arch/x86_64/shadow_entry.S`），用 `build_linux.sh` 的选项
  （`-std=c11 -D_GNU_SOURCE -O2` 和目标的 `-I`）；再加 core 单元测试编译而 worker 不编译的单元
  （`core/`、`abi/` 下全部 `.c`，以及 `host-linux archive fetch fetch-linux host-gles-core` 几节），
  用 `tests/core/run.sh` 的选项（`-O1 -UNDEBUG`）；再加 `tests/core/test_*.c` 和
  `tests/cli/test_*.c` 本身。共约 370 个单元。
- **编译数据库**：脚本每次写 `OUT/compile_commands.json`，供编辑器或手工跑 clang-tidy。
- **头文件**：clang-tidy 报告项目自己的头文件（`HeaderFilterRegex`）；路径经过 `third_party/`
  的发现一律丢掉（clang-tidy 18 还没有 `ExcludeHeaderFilterRegex`）。`third_party/` 是原样
  vendored 的上游代码，不分析。
- **缓存**：每个单元经过 `tools/objects.sh` 的共享对象缓存，脚本自己（`--unit`）当"编译器"：
  键里有工具版本、检查器列表、`.clang-tidy`、选项和预处理后的源码，所以第二次只分析改了的单元。
  冷跑（四核、同时有另一个全量分析在跑）两遍合计约 19 分钟；moon 关掉了缓存（`VMIA_OBJECT_CACHE=off`），所以
  CI 每次都是冷跑。
- **头文件用的是 glibc 的**，不是 worker 实际链接的 musl：分析不依赖 C 库的实现，而 zig 的 musl
  头文件要 zig 的驱动。

## 2. Clang Static Analyzer 的检查器

`clang --analyze --analyzer-output text`，默认检查器（`core.*`、`unix.*` 的默认部分、
`deadcode.DeadStores`、`nullability.*`、`security.insecureAPI` 的默认几个）之外打开：

| 检查器 | 为什么 |
| --- | --- |
| `unix.Malloc`、`unix.MallocSizeof` | 释放后使用、重复释放、泄漏、`malloc(sizeof(T*))` 当 `T` 用 |
| `security.insecureAPI.*` | `gets`、`mktemp`、`rand` 之类；但见下面关掉的两个 |
| `alpha.security.ArrayBoundV2` | 越界读写；它找到了 `fd/files.c` 的堆溢出（第 4 节） |
| `alpha.unix.cstring.NotNullTerminated` | 把不以 0 结尾的东西交给 `strlen` 之类 |

试过、没打开或关掉的：

| 检查器 | 第一次全量的发现数 | 为什么不要 |
| --- | --- | --- |
| `security.insecureAPI.strcpy` | 64 | 对每个 `strcpy` 都报，不看长度；项目的 `strcpy` 都在长度检查之后。越界由 ArrayBoundV2 管 |
| `security.insecureAPI.DeprecatedOrUnsafeBufferHandling` | （数百） | 要求每个 `memcpy`/`snprintf` 换成 C11 附录 K 的 `_s` 版本，glibc 和 musl 都没有 |
| `alpha.unix.cstring.UninitializedRead` | 28 | 全是误报：分析器不认为 `static const` 数组和经过别的翻译单元写过的缓冲区已初始化 |
| `alpha.unix.cstring.OutOfBounds` | 12 | 全是误报：路径拼在符号长度之后（`kernfs.c`、`vmia_ctl.c`），它不做线性关系推理，断言也说服不了它 |
| `alpha.unix.cstring.BufferOverlap` | 2 | 两个都是 `snprintf` 的目标和 `%s` 参数是同一结构的不同字段 |
| `alpha.core.CastSize` | 1 | 唯一的发现是"头部在块前面"的写法（`task/call_memory.c`），这正是它分不出来的合法用法 |

## 3. clang-tidy 的检查

`.clang-tidy`：`bugprone-*`、`cert-err33-c`、`misc-redundant-expression`、`concurrency-*`，以及
`clang-analyzer-*`（手工跑时用；检查 J 的 tidy 一遍用 `--checks=-clang-analyzer-*` 关掉它们，
因为分析器一遍已经跑了同样的检查器，而且带 alpha 的）。关掉的，都是风格或与项目约定冲突：

| 检查 | 第一次全量的发现数 | 为什么关掉 |
| --- | --- | --- |
| `bugprone-easily-swappable-parameters` | 1423 | 风格：几乎每个有两个同类型参数的函数 |
| `bugprone-implicit-widening-of-multiplication-result` | 504 | 风格：乘积在乘之前就在范围内，加转换只是噪声 |
| `bugprone-assignment-in-if-condition` | 346 | 项目约定：`if ((error = f()))` |
| `bugprone-multi-level-implicit-pointer-conversion` | 288 | `void *` 和 `T **` 之间的转换，`grow((void **)&p, ...)` 的写法 |
| `bugprone-suspicious-string-compare` | 278 | 项目约定：`!strcmp(a, b)` |
| `bugprone-narrowing-conversions` | 129 | 风格：有意的截断（Linux ABI 的字段宽度） |
| `concurrency-mt-unsafe` | 66 | 看了全部：`strerror` 40 处只在诊断里，`getenv` 9 处在启动时（且在 `environment_known.txt` 里），`readdir` 5 处各自的 `DIR`，`sigprocmask` 4 处在 Linux 上是每线程的，`system`、`rand`、`nftw`、`glob` 在工具或测试里；没有一处是并发使用 |
| `bugprone-branch-clone` | 41 | 分支相同是有意的（按 Linux 的情形逐一列出，便于对照） |
| `bugprone-switch-missing-default-case` | 28 | 风格；对枚举的 `switch` 由 `-Wswitch` 管 |
| `bugprone-not-null-terminated-result` | 25 | 全是有意的按字节复制（长度字段在旁边） |
| `bugprone-signed-char-misuse` | 11 | 有意的 `int8_t` 符号扩展（客户机的字节） |
| `bugprone-inc-dec-in-conditions` | 10 | 风格：`while (n-- > 0)` |
| `bugprone-misplaced-widening-cast` | 6 | 看过，都是在乘积不溢出之后的加宽 |
| `bugprone-casting-through-void` | 5 | 有意的：`const void *` 当作 `sockaddr_in` 等 |
| `clang-analyzer-optin.performance.Padding` | — | 只关于结构体填充大小 |

另有三处选项：`bugprone-sizeof-expression` 不报 `sizeof` 指针数组的元素和与常量比较的
`sizeof`（25 处，都是本意）；`bugprone-reserved-identifier` 允许功能测试宏和 LeakSanitizer 的
`__lsan_*` 接口（3 处）；`cert-err33-c` 的函数表去掉 `printf` 家族、`fputs`/`fputc`/`putc`、
`snprintf` 家族、`fflush` 和 `raise`（输出诊断和有界字符串，逐个检查是噪声）。剩下的
`fclose`、`fseek`、`ftell`、`fwrite`、`remove`、`realloc`、`signal` 等都处理了：要么检查，
要么 `(void)` 明说不管（例如清理时的 `remove`）。

## 4. 找到的问题和修法

以最终的检查器和 `.clang-tidy` 在 origin/main（cb9e2913）上跑一遍，再在修完后跑一遍（372 个单元）：

| 检查器 | 之前 | 之后 |
| --- | --- | --- |
| `core.NullDereference` | 36 | 1（基线） |
| `alpha.security.ArrayBoundV2` | 34 | 4（基线） |
| `unix.Malloc` | 21 | 1（基线） |
| `core.UndefinedBinaryOperatorResult` | 14 | 0 |
| `core.CallAndMessage` | 7 | 1（基线） |
| `core.NonNullParamChecker` | 6 | 0 |
| `deadcode.DeadStores` | 5 | 0 |
| `core.uninitialized.Assign` | 5 | 1（基线） |
| `core.BitwiseShift` | 4 | 0 |
| `core.uninitialized.Branch` | 2 | 0 |
| `unix.MallocSizeof`、`core.DivideZero` | 各 1 | 0 |
| clang-tidy `cert-err33-c` | 44 | 0 |
| `bugprone-macro-parentheses` | 13 | 0 |
| `misc-redundant-expression` | 8 | 0（NOLINT） |
| `bugprone-suspicious-realloc-usage`、`suspicious-memory-comparison`、`posix-return` | 各 2 | 0 |

真问题（在 core/ 修的都是对所有宿主有效的语义）：

| 位置 | 会出什么错 | 修法 |
| --- | --- | --- |
| `core/fs/procfs.c` `descriptor_entries` | 先数描述符再分配，第二遍不看容量：共享表的另一个线程在两遍之间打开描述符，`/proc/PID/fd` 的列表写出堆缓冲区 | 第二遍以 `*count < available` 为界：之后打开的不列，如同在列表之后打开 |
| `core/fd/files.c` `descriptions_with` | 同样的竞争：第一遍循环会翻倍增长，但最后放 cwd 时不检查，`found[cap]` 越界一个 | 放 cwd 前也增长 |
| `core/net/socket.c` `endpoint_of` | IPv4/IPv6 以外的族不写 `port`，调用者读到栈上的垃圾 | 先置 0 |
| `core/task/sys_signal.c` `kernel_signal_park` | `KernelHoldWait` 未初始化，没有 hold 设截止时间时读到垃圾 `deadline_ns` | `{.deadline_ns = -1}` |
| `core/net/transport.c` `kernel_transport_signal` | 用 `memcmp` 比较 `GuestFileAsync`，它在 `owner_identity` 前有填充：成员相同而填充不同时同一信号会排两次 | 逐成员比较（`same_async`） |
| `personality/darwin/workqueue.c` `arm_timer` | `timebase()` 失败时可能已写下分母 0，之后除以它 | 没有 timebase 时重置为 1/1 |
| `personality/darwin/syscall.c` | `darwin_file_mount` 对没有描述符表的进程解引用 NULL；spawn 在没有当前表时继续提交动作 | 判 NULL；`-EBADF` |
| `core/fetch/fetch.c` `open_tunnel` | 代理 CONNECT 的回答后面跟着隧道数据时存进 `pending`，但循环不停：再读一次就覆盖（泄漏、丢字节） | 存下就 `break` |
| `cli/oci.c` `oci_patch_html_template` | `ftell` 失败（-1）时 pack 按 `SIZE_MAX` 字节哈希和编码；`fseek` 的失败都没看 | `oci_file_size` 检查后返回 -1 |
| `cli/oci.c` `parse_layer_digests` | 空的 manifest 回答（NULL）被解引用 | 返回 0 层 |
| `host/posix/host_file.c` `pipe_contents` | `FIONREAD` 给出负数时按巨大的 `size_t` 分配 | `available <= 0` 当空 |
| `host/posix/host_net.c` | `getsockname`/`accept`/`recvfrom` 对没有名字的套接字可以不写族（macOS 的未绑定 AF_UNIX），之后读未初始化的 `sockaddr_storage` | 置零 |
| `host/posix/dir_fs.c` `fs_tmpfile` | 失败而 `errno` 为 0 时返回 0，调用者以为文件有了 | `-EIO` |
| `host/linux/memory.c` `linux_memory_pagemap` | 同样：失败时 `-errno` 可能是 0，调用者读没写的条目 | `pagemap_failure` 从不返回 0 |
| `host/linux/broker.c` `cache_serve` | 名字为 NULL 时 `memcpy` | `-EINVAL` |
| `display/wayland.c` | `obj_add` 失败（id 0 或表满）时 surface、dmabuf params、buffer、shm pool、data source、text input 都泄漏；text input 还在失败后被使用 | 失败时释放（buffer 放回 pool 的引用） |
| `abi/x86_64/signal_frame.c`、`engine/shadow/x86_64_system.c` | 把 `&regs->r8`、`&state->saved_rax` 当数组走：越出指针所指的字段是未定义行为，编译器可以据此优化 | 按 `offsetof` 的字节拷贝；逐个寄存器的指针表 |
| `arch/ir/ir_ops.h` `ir_sext64`、`arch/x86_64/lift.c` `sext_bytes` | 宽度 0 时移位 64 位，未定义 | 宽度 0 原样返回 |
| `core/instance/process_table.c` `kernel_ptable_ptrace_attach` | `trace_at` 返回 NULL 而 `result` 为 0 时 `memset(NULL)` | `trace && !result` |
| `core/net/unix.c` `name_hash` | 按内存字节哈希，结果随主机字节序变（快照里的表） | 按移位取字节，与小端时相同 |
| 测试：`test_syscall_table.c`、`test_image.c`、`test_egress.c`、`test_process_table.c`、`test_kernfs.c`、`test_net_accounting.c`、`test_linux_lazy_fault.c`、`test_darwin_workqueue.c`、`test_snapshot_freeze_x86_64.c`、`tests/cli/test_command.c` | `realloc` 失败丢指针、提前返回时泄漏、读未初始化的结构、`malloc` 的大小写错（`sizeof` 指针）、算出却不检查的值（死存储） | 修了；死存储变成检查（`test_image.c` 的引用计数） |

这些都没有加客户机测试：竞争（procfs、descriptions_with）要另一线程恰好在两遍之间打开描述符，
不能确定地重现；其余是错误路径（分配失败、主机调用失败）或 macOS 才走到的路径。

误报的压制，按最窄的办法：

- **分析器**不读 `NOLINT`，所以用 `assert` 写出一个真实的不变量（构建不定义 `NDEBUG`，
  断言在运行时也成立）。约 65 处，每处带一句为什么成立，例如 `pipe.c`（两端都还在时释放一端
  不会销毁环）、`exec_record.c`、`signalfd.c`、`sysvipc.c`、`gap_tree.c`、`binder.c`、
  `snapshot.c`、`socket.c`（发布过的 socket 才有 instance）、`dns_cache.c`（上面已经腾出了块）、
  `opt.c`/`ir_interp.c`（IR 的操作数在操作之前、第二遍只生成第一遍数过的）。
- **clang-tidy** 用 `NOLINT(检查名): 理由`：`misc-redundant-expression` 8 处（5 处在 runtime，3 处在测试）（两次读同一字段是
  两个不同时刻、Linux 上 `ENOTSUP == EOPNOTSUPP` 等）、`bugprone-macro-parentheses` 3 个宏
  （参数是语句或成员名，不能加括号）、`bugprone-posix-return` 2 处（`postcopy_tcp.h` 不是 POSIX
  函数）、`bugprone-suspicious-memory-comparison` 1 处（比较的是同一槽的两份字节拷贝）。

- **改写而不是压制**，在分析器跟不上而代码可以说得更直白的地方：`call_memory.c` 释放时先摘下整条链
  （它不跟随 `unlink_block` 经 `link` 写回表头）、`overlayfs.c` 的 `probe_tree` 逐个赋值层（结构体
  参数拷进初始化器时它读成 0）、`dns.c` 的 `name_matches` 先处理等长、`signalfd.c` 的两个循环在释放前
  取 `next`、`unix.c`/`dir_fs.c`/`memory.c` 见上表。
- **置零**：分析器不跟变参函数（`fail()`、`snprintf`），不知道它们写了什么：`fetch.c` 的代理 `Url` 用
  `calloc`、`url.c` 的 `raw`、`gdb_rsp.c` 的包缓冲区、测试里的 `KernelStat` 初始化为 0，各带注释。
- **`#ifndef __clang_analyzer__` 一处**：`worker/linux_x86_64.c` 的 `run_thread` 释放线程记录
  （`thread != &self->main_thread` 时）。`self` 是经客户机内存里的记录找回来的（`worker_process`），
  分析器连不回 `thread` 所在的那个记录，把主线程当成别的线程，报告释放非堆内存；没有能说服它的断言。

**基线**（`tools/static_analysis_known.txt`，键是"路径: 消息 [检查器]"，不含行列号，行号变了也不失效）：
一条新发现让检查失败，一条不再出现的基线行也让它失败，所以它只能减少。剩 8 条：
`engine/shadow/x86_64.c` 7 条（这个文件正被另一项工作改动，等它合进来再修，以免冲突），
`personality/darwin/syscall.c` 1 条（`darwin_volume_parents` 用 `strrchr` 往回找 `/`，分析器不跟随
`strrchr` 的结果，试过的改写和断言都没能说服它）。

## 5. 检查 J

`check_build.sh --only J OUT`：跑 `static_analysis.sh OUT/J`。有任何发现就失败并打印前 80 条
（全部在 `OUT/J/findings.txt`）；有单元不能编译也失败；缺 clang（`CLANG`，默认 clang-18）、
clang-tidy（`CLANG_TIDY`，默认 clang-tidy-18）或分析器时 `skip J` 并说缺哪个，从不静默通过。
不在开发级别（`--all-quick`）里，因为冷跑太慢；改动 C 路径时场景表会选中它（core、abi、arch、
engine、host 的 posix/linux/common/gles/vulkan、worker 的 linux_*、cli、display、tests/core、
tests/cli）。moon 的 `check-linux-static` 跑它，`ci-linux` 依赖它。

## 6. 不覆盖的

- **别的宿主**：macOS（`host/darwin/`、`display/display_cocoa.m`、Objective-C 单元）、Windows
  （`host/win32/`）、WebAssembly（`host/wasm/`、`worker/wasm_*`）、iOS、ESP32 的单元，以及
  AArch64 的 worker 和翻译器（`arch/aarch64/`、`engine/shadow/aarch64*`）。用 zig 或 clang 的
  目标选项分析它们要各自的系统头文件（Apple SDK 的桩、mingw），不便宜，没有做。
  core/ 里的 Darwin 系统调用层（`personality/darwin/syscall.c`）作为 core 单元是分析了的。
- **`#if` 关掉的代码**：只分析 Linux x86-64 宿主上编出来的那一面。
- **跨翻译单元**：分析器一次只看一个单元，别的单元的函数当作未知；第 4 节的多数断言就是在
  告诉它另一个单元保证的事。
- **CI**：`.github/workflows/ci.yml` 装了 clang-18 但没装 clang-tidy-18，在那里 J 会说跳过；
  项目自己的运行器（`runtime.yml`）上是否有 clang-tidy 没有确认。
