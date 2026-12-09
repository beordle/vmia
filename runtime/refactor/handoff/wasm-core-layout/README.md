# 交接：WebAssembly 用 core 的地址布局（为了快照迁移）

这个文件夹是一次没有合进 main 的工作的全部经验和代码，留给接手的人。TODO.md 第 2 节"WebAssembly 用 core 的地址布局"指向这里。

## 1. 前因

目标是让 WebAssembly 宿主参加跨主机的快照迁移（11-snapshot.md "跨主机迁移"）：在 Linux 上拍一个正在跑的 guest，在浏览器里的 `vmia.wasm` 接着跑，反过来也行。

快照里是**逻辑的 guest**：寄存器、区域表、每段内存的字节，都按 guest 地址记。guest 内存里存着大量指针，所以恢复时 guest 地址不能变，只能让每个宿主都把 guest 放在同一个布局里。Linux、macOS、Windows 都用 core 的布局（`core/mm/mm.h`：arena，程序在 `MM_ARENA_PROGRAMS` = 0x400000000000，栈在 0x500000000000 下面）。

WebAssembly 宿主一直不用这个布局：

- 开始时每个进程一个 128 MiB 的线性窗口，guest 地址就是窗口里的偏移。
- 现在 main 上是 `claude/blissful-planck-mqln7p` 合进来的**分页窗口**（34-wasm.md 第 4 节，`core/mm/guest_paged.h`）。guest 地址空间是 4 GiB（`WASM_SPACE_BYTES`），按 64 KiB 的块查一张平的表。它有按需给内存、写时复制、软件页保护、共享映射直接是对象的字节，比下面这个分支的做法好得多。但地址只到 4 GiB，core 布局里的高地址放不进去，所以 Linux 拍的快照恢复不到 wasm 里，wasm 拍的也不能去 Linux 恢复。

分支 `claude/serene-curie-x324p4`（`3042032e`，加上合并 `a4e65725`）走了另一条路：用 core 的布局，内存按 16 MiB 的单位按需给。它和 main 的分页窗口改的是同一块代码，冲突十几个文件，所以没有合并。结论是**以 main 的分页窗口为准**，把这个分支里"高地址也能快速访问"的做法移植过去。下面写的就是要移植的东西，以及试过的路。

## 2. 要做的事（给接手的人）

在 main 的分页窗口上做到：

1. guest 用 core 的布局。WasmSpace 的 `low`、`high` 和 `wasm_space_view` 要像别的宿主一样：不设 `use_window_arena`，设 `map_32bit_limit`，`high` 是 Linux x86-64 的 TASK_SIZE。可以看 `final/memory.c.txt` 的 `wasm_space_init` 和 `wasm_space_view`。
2. 分页表能覆盖 47 位的 guest 地址。平的表（地址右移 16 位当下标）要 2^31 项，开不出来。core 布局实际只用到几片：低处、程序区（64 TiB）、栈和 mmap 区（80 TiB 下面）。两种思路：
   - 两级表，再加一个"上次用的二级表"的缓存；
   - 几片各自连续的表，访问时先看落在哪片。

   用户问过"两级分页其实没有用啊"，那是针对本分支更早的一版尝试（stash 掉了，没留），当时没有量化过它对热路径的代价。选哪种，要用下面第 5 节的方法量了再定。
3. 解释器和 AOT 代码的访问路径要和今天一样快。本分支的办法是两个窗口（第 3 节），可以作为分页表前面的快速路径：窗口命中就不查表，不中再查。软件页保护也要放进窗口：窗口只对着"整片可读写"的块，或者窗口里也带权限位。
4. 然后才是 WebAssembly 的快照：worker 拍快照、恢复；嵌入方（`embed/js/vmia.mjs`、`node.mjs`）导出、导入快照；检查 V 里加一条 Linux ↔ wasm 的迁移检查；还要加一个"放不下"的检查：可访问内存超过 wasm 的容量时，明确说放不下。设计写进 11-snapshot.md 和 34-wasm.md。

## 3. 本分支的做法（`3042032e`）

完整说明是当时 34-wasm.md 的 4.7 节，在 `patches/0001-*.patch` 里。要点：

- **内存按需给**（`host/wasm/memory.c`，见 `final/memory.c.txt`）：guest 地址空间按 16 MiB 的单位（`WASM_UNIT_SHIFT` 24）切。一个单位里第一次出现可访问的映射时才给它内存，一次调用里缺的单位连成一块（`WasmBlock`，用 malloc 分配）。`PROT_NONE` 的预留不占内存。块里没有映射了就释放；主栈也算一个映射。块按地址排序，查找是二分加一个记忆。
- **查找式窗口**（`arch/window.h` 里的第三种 `GuestWindow`）：一个 `look` 回调，加一个内联的"最近一段"缓存，core 的拷贝按段走。main 的分页窗口已经有自己的一种，这一条不用搬。
- **直通路径是两个窗口**（`IrWindow`，`arch/ir/ir_interp.h`）：一个给栈访问（`IR_MEM_STACK`），一个给其余访问，各对着一块。窗口归 worker 所有（`WasmProcess.windows`），不归内存空间，所以 `host/wasm` 不依赖 `arch/ir`（检查 A 的布局规则）。块被释放时空间的 `released` 加一，worker 每个块之前比较一下，变了就清空窗口。
- **两个窗口要对称**：每次访问先试自己的窗口，再试另一个。
  - 数据访问要试栈窗口：libc 的数据、mmap 的堆和栈在同一块。只有一个窗口时，一次 mix 移动了 330 万次。
  - 栈访问也要试数据窗口：x86 前端把以 RBP 为基址的访问都算作栈访问（SS 段），而省略帧指针的代码里 RBP 是普通寄存器。不试的话，shloop 每 2000 次迭代窗口要移动 4 万次；试了之后是 4 次。
- **AOT 代码**（`arch/ir/wasm.c`，见 `final/wasm.c.txt` 的 `host_address`、`inside`、`window_host`）：块开头把自己用到的窗口读进局部变量，先比自己的窗口，再从上下文内存读另一个窗口来比，两次都是内联代码。都不中，就按 `IR_FAULT_MAPERR` 离开这个块，由 worker 交给解释器重做；解释器的 refill 移动窗口。`IR_WASM_ABI` 是 2，AOT 指纹的窗口种类是 2（`--window lookup`）。
- **共享映射**（合并时补的，`final/memory.c.txt` 的 "Shared mappings"）：块里放副本，按 M:1 的所有权迁移保持一致；补了 `MmHost.move`。main 的做法是直接映射对象的字节，更好，这部分不用搬。`final/shared_memory.c.txt` 多了私有内存的 mremap 检查（跨单位、`MREMAP_FIXED`、`MREMAP_DONTUNMAP`），在原生和 wasm 上结果一致，**值得搬进 `tests/wasm/shared_memory.c`**。

## 4. 经验（试过、不要的做法，和踩过的坑）

以下都在这个容器里测：4 核 Intel Xeon 2.10GHz，Node 22（V8 12.4）。

- **不中时调一个出线函数，再回到块里：稳态慢 1.4 倍。** 冷路径的调用汇合回热路径，TurboFan 为了跨过这个调用，把热路径上的值放到栈上。不中就离开块，热路径上就没有汇合回来的冷路径。
- **把窗口当块函数的参数，随尾调用往下传：慢 1.5 倍。** 8 个参数超出了 V8 在 x64 上用寄存器传参的个数，每次尾调用都要搬栈帧。
- **第二次检查命中后，把那个窗口"提升"进局部变量：更糟。** 之后访问自己窗口里的地址时两次都不中，每 2000 次迭代有 58 万个块交给了解释器。
- **翻译器摘要不能用模块字节数。** `engine/aot/ir_wasm.c` 原来记探针模块的大小，但前端在函数实参里造操作数，gcc 和 clang 的求值顺序不同，局部变量编号跟着变，编号过 128 时 LEB128 多一个字节，大小就变了，AOT 镜像在另一种编译器编的模块里被拒绝。改成记后端写出的指令数（`ir_wasm_module_instructions`）。**main 上如果还是按字节数，同样的问题还在。**
- **`tools/aot_build.c` 的 `read_profile`**：读不到文件时 `line` 未初始化，clang 报错。本分支改成读不到就直接说 "cannot be read"。
- **基准的噪声有 ±10–15%。** 能用的办法：`taskset` 固定到一个核，`node --single-threaded`，交替跑 15 轮，正反顺序交替，看最小值和中位数（`bench/minbench.py`）。量的时候不能同时跑别的 CPU 活：构建、检查、另一个基准都不行。每个版本要用它自己那棵树的嵌入方（`node.mjs`），不要拿工作树里的。

## 5. 测量（本分支对比 128 MiB 线性窗口，AOT 模式，最小值，括号里是中位数）

| 负载 | 新/旧 |
| --- | --- |
| sort（`seq 1 20000 \| sort -r`） | 0.980（1.039） |
| md5（8 次 `md5sum`） | 1.005（1.052） |
| mix（一个静态的计算程序，3000000） | 0.999（1.045） |
| shloop（sh 的算术循环，2 万次） | 1.401（1.164） |
| shloop（10 万次） | 1.253（1.174） |

- **shloop 没解决。** busybox sh 用 malloc 分配的字符串和栈在同一块，大量数据访问走第二次检查，而第二次检查要从上下文内存读三个字段。还没试的办法：块开头把两个窗口都读进局部变量，第二次检查也用局部变量。
- 解释器模式下（改窗口归属之前测的），五个负载在 0.90–1.01 之间。改完之后的复测没跑完。
- 代码大小 2.153 MB，旧版 1.899 MB。
- 浏览器和真机都没测过。

## 6. 文件

- `patches/0001-*.patch`：`3042032e` 整个提交（`git format-patch`），基于当时的 main。不能直接 `git am` 到今天的 main 上：内存部分和分页窗口冲突，只当参考。
- `final/*.txt`：合并之后（`a4e65725`）这几个文件的完整内容：`memory.c`、`memory.h`、`arch/ir/wasm.c`、`worker/wasm_x86_64.c`、`tests/wasm/shared_memory.c`。改成 `.txt` 是为了不进构建。
- `bench/minbench.py`、`bench/mk.sh`：第 4 节的量法。需要环境变量 `WB`（放 `base/`、`out-V/`、`aot-V/`、`root.pack`、`root/`、`aot-new/p.*` 的目录）和 `ZIG`，在仓库顶层运行。`mix` 是一个静态的计算程序，源码没有留下，换成任何一个 CPU 密集的静态程序就行。
- 分支 `claude/serene-curie-x324p4`：完整的代码和历史都在上面。
