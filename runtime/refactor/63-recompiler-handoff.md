# 63-交接. 静态重编译引擎：做到哪了，怎么接着做

写于 2027-01-01，分支 `claude/amazing-faraday-h442n8`。给接手的人（或另一个会话）看，读完这一份就能动手。
设计、每一步的理由和数字在 [63-recompiler.md](63-recompiler.md)，这里只讲现状、重现、规矩和下一步。

## 1. 一句话

给一个没有源码、没有符号的 x86-64 Linux 静态程序，写出它的 C：

- **运行版**（第 0–10 档）：每个函数一个 `.c`，编成动态库，逐次与 IR 解释器对照。它是分析结论的验证场，不是给人读的。
- **阅读版**（`reading.c`）：给人和模型读的。同一份文本能编译成一个独立程序，里面没有原来的机器码，不需要 VMIA。

两者来自同一套分析。文本里去掉的是只跟机器有关的东西（栈指针、标志位、保存寄存器、没人读的值），所以可读和快大体是同一件事。

## 2. 现状

| | Lua 5.4.7 | SQLite 3.50.4 |
| --- | --- | --- |
| 写出的函数（含 C 库） | 896 | 1704 |
| 阅读版编成独立程序，输出与原生比 | 8 个脚本逐字节相同 | 225 行逐字节相同 |
| 阅读版逐函数与解释器对照 | 335 个函数，3508 次，0 不同 | 1192 个函数，14287 次，0 不同 |
| 运行版第 10 档对照 | 76752 次，0 不同 | 422832 次，0 不同 |
| 没有栈指针的函数 | 893 | 1697 |

Lua 的阅读版约 9 万行（896 个函数，含 C 库）。速度：`programs/lua-speed.lua` 上，独立程序 `-O2` 是原生的 2.9 倍时间，还没有优化过。

**“等价”的准确说法：验证过，没有证明。**大多数改写只凭代码本身；少数结论参考了运行（函数指针调到谁、某个参数用没用到）。
走到过的路径 0 不同；没走到的路径、没被调用的函数没有验证。

**只支持**：x86-64 Linux、静态链接、地址固定、单线程。信号处理函数、线程、动态链接、PIC、C++、别的编译器都没有试。

## 3. 重现

需要 `cc`（gcc）、`clang`、zig 0.15.2（`pip install ziglang==0.15.2`）和 python3。在仓库根目录：

```sh
export ZIG=.../ziglang/zig
sh tests/recompiler/run.sh /tmp/rc                     # 检查 X 的这一部分，4 核约 70 秒；留下 /tmp/rc/rc_guest

# 两个真实程序，手工跑。源码不在仓库里：
curl -fsSLo lua.tgz https://www.lua.org/ftp/lua-5.4.7.tar.gz                              # 见下面的校验和
curl -fsSLO https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip
sh tests/recompiler/programs.sh lua    LUA_SRC    /tmp/rc /tmp/rc-lua    alone reading    # LUA_SRC 里有 lvm.c
sh tests/recompiler/programs.sh sqlite SQLITE_SRC /tmp/rc /tmp/rc-sqlite alone reading    # SQLITE_SRC 里有 sqlite3.c
OPT=-O2 sh tests/recompiler/programs.sh lua LUA_SRC /tmp/rc /tmp/rc-lua alone speed
sh tests/recompiler/programs.sh lua    LUA_SRC    /tmp/rc /tmp/rc-lua    running          # 第一次要编译每个函数，很慢
```

SHA-256：`lua-5.4.7.tar.gz` 是 `9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30`，
`sqlite-amalgamation-3500400.zip` 是 `1d3049dd0f830a025a53105fc79fd2ab9431aea99e137809d064d8ee8356b032`。

`programs.sh` 开头写了每一步做什么。`running` 只重编 C 变了的函数，所以输出目录留着（SQLite 约 430 MB）。

**看结果**（都在 `OUT/reading/`）：

| 文件 | 内容 |
| --- | --- |
| `reading.c` | 阅读版。`python3 tests/recompiler/reading_stats.py reading.c` 数 goto、转换、没人读的赋值等 |
| `stack.txt` | 每个函数拿什么、给什么、留什么、不知道什么 |
| `frame.txt`、`types.txt`、`program.txt` | 栈帧里的对象、指针和结构、谁调用谁 |
| `reading_run.N.txt` | 每个函数对照了几次；没对照的写着为什么（`not compared: …`） |

程序的符号在 `OUT/lua.symbols`、`OUT/sqlite.symbols`，重编译器看不到，只供人查对：`nm` 出来的地址就是 `f_地址`。

## 4. 代码在哪

`runtime/recompiler/`（引擎，不认识前端、宿主、内核；代码和运行的事实经 `RcSource` 问来）。一条流水线：

| 文件 | 做什么 |
| --- | --- |
| `entries`、`unwind`、`switch` | 把函数找全：代码、数据、展开表里的地址，`switch` 的跳转表 |
| `func`、`program` | 一个函数的块和边；整个程序的调用图 |
| `slots`、`ssa`、`bits` | 寄存器的槽；每个读读的是哪个写；值的哪些位有人要 |
| `stack` | 栈指针在哪；每个函数的参数、结果、留下的寄存器。调用图上的不动点，最常改的一处 |
| `frame`、`values` | 栈帧里的对象，哪些别人看不见；哪些写可以省 |
| `records`、`types`、`globals` | 结构、数组、指针类型、全局变量 |
| `structure` | 循环、条件、`switch` |
| `emit_c`、`skips`、`tidy` | 写 C（运行版和阅读版在同一个文件里），再整理文本 |
| `emitted.h`、`reading.h` | 写出来的 C 包含的头：运行版的、阅读版的 |

`tests/recompiler/`：`rc_guest.c` 是运行器（解释执行、发 C、对照），`rc_reading.c` 让阅读版的函数在运行器里跑，
`rc_alone.c` 让它自己跑，`guest.c` 和 `alone.c` 是被重编译的小程序，`run.sh` 是检查，`programs.sh` 是上面两个真实程序。

## 5. 规矩

- **减去外面看不见的信息，不是把文本改好看。**依据是代码本身；推不出来就保守留着，不猜，不为某个程序开特例。
- 对照推翻了一个分析，就在分析的源头改，或者撤掉它。不在写 C 的地方绕过去，也不放宽对照。
- 一步一个提交：代码，加 `run.sh` 里的一条检查，加 `63-recompiler.md` 里的一节（含没做的、没验证的）。
- 改了分析，就比较前后的 `stack.txt`，每一处变化都要说得出原因。这最容易发现悄悄变坏。
- 每步的验收：`run.sh` 全过；两个程序的 `alone` 和 `reading` 都过；运行版的 C 变了就跑 `running`；`reading.c` 用 gcc 和 clang 都编得过。
- 要改 `runtime/arch/` 之类引擎以外的代码，先问仓库的主人。
- 提交和文档里不写参考过哪些别的项目。

## 6. 下一步：速度（同时变短）

用 gdb 对 `programs/lua-speed.lua` 采样 3 轮、共 178 次（粗，但三轮一致）：**近一半时间在一个函数里，C 库的 `strlen`**。它用 SSE2 一次看 16 字节，
阅读版写成 `ir_op_vlanes(IR_VMINU, 1u, …)`，那是 `arch/ir/ir_ops.h` 里一个通道一个通道的循环（单它就占约四成），加上同类的 `ir_op_vshift`、`ir_op_vshuf32`。
其余分散在 `lua_geti`、`luaV_execute` 这些本来就热的函数里。所以次序是：

1. **整数向量运算写成编译器认得的写法。**用编译器自带的向量类型（`vector_size`）或固定通道数的直接写法，放在 `reading.h`，语义以 `ir_ops.h` 为准，
   两边逐位对比（随机输入，每种运算和通道宽度）。`ir_ops.h` 属于 `arch/`，解释器和别的后端都用，想直接改它要先问。这一步工作量小，先做它，再量。
2. **标量浮点写成 C 的浮点。**这个脚本里浮点少，看不出来，但现在每个 `divsd`、`addsd` 都经 `rc_helper_of("sse", …)` 按名字查辅助函数、存取状态，
   对计算密集的程序会非常慢，也最难读。现在是
   `const IrV128 v91 = rc_as_v128((IrV128){ir_op_zext(IR_I64, g_1000210), 0}); r_xmm2 = addsd(r_xmm2, v91);`，想要的是 `x + 0.5` 这样的一行。
   `bits` 已经知道高半边有没有人要：没人要的，变量就可以声明成 `double`。先做加减乘除、比较、转换。
   当心：NaN 的位、`min`/`max` 的操作数次序、舍入方式和异常标志（`mxcsr`）、C 里越界的浮点转整数没有定义。
   要另找一个浮点多的脚本来量。

每步前后用 `programs.sh … alone speed` 量，用 `reading_stats.py` 记行数的变化。

## 7. 之后，和已知的缺口

- SQLite 里没能逐函数对照的，按原因（条数）：系统调用写了栈帧而函数自己的参数没说 28，读了没人保留的寄存器 18，用了没人赋值的东西 12，
  解释器没有从它返回 7，把栈帧地址当数用 1。多半是对照办法的限制，没有逐个查。更多的函数是运行里根本没有调用。
  同一份文本两次跑，对照到的函数数差过 1 个（1193 和 1192），原因没有查。
- 类型会认错：例如 `strlen` 的结果写成了指向结构的指针。
- 认错的函数：`__floatscan` 里有几个块被当成函数；少数函数仍读进来时的 `rsp`。
- 栈帧不能整个弄清的 Lua 3 个、SQLite 7 个函数，独立运行时各有固定的 64 KiB，用得更多就错。
- 独立程序的数据段必须放在原来的地址，函数指针经表查，都因为数据里的指针没有改写。
- 可读性：同一个结构有多个声明没有合并；变量、函数还没有名字（适合交给模型，函数边界、参数、结构都已给出）。
- 更大的方向，没有开始：给用户用的命令；和 `engine/aot`、JIT 接上；C++、PIC、动态链接；别的架构的客体；信号和线程。
