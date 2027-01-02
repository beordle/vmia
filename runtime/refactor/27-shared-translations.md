# 实例共享的翻译：设计

目的：同一个实例的进程共用 x86-64 影子引擎翻译出的代码，而不是每个进程各翻译一遍、各存一份。依据（Linux，Electron 9 个进程，总 PSS 629 MB）：翻译出的代码区是最大的一项，173 MB；各进程翻译的块大部分相同（Electron、V8 的启动代码）。CPU 上翻译本身约占 10–12%，能省的是 exec 出来的进程的那部分。

现状：Linux 的 fork 已经共享代码区（memfd，写之前父子共用页），所以要解决的是 exec 出来的进程、互不相干的进程，以及 Windows（它的 fork 是新开进程）。

## 1. 什么阻碍代码原样共享

（盘点见提交前的调研，行号对应 `engine/shadow/x86_64.c`、`arch/x86_64/shadow_emit.c`。）

1. **发布后还写代码**：直接链接（`link_block` 改出口的 rel32）、内联点学习（`learn_site` 写第一次的目标 D、跳转 B、未命中计数，`skip_compare` 改比较指令）、失效时清块头的键（`forget_block`）、撤销链接、Windows 的 `divert_locked`。写进去的都是本进程的块地址和本进程的历史。
2. **代码里嵌着本进程的东西**：银行头里的查找表地址（`X86_BANK_TABLE_SLOT`，`mmap` 挑的地址）、"是否多线程"标志（`X86_BANK_SHARED_CELLS`，运行时改）、跳板地址（Windows 上 worker 的装载地址各进程不同）；单元格（cell）在代码里是 RIP 相对地址，位置取决于线程的代码空间。
3. **块放在哪里因进程而异**：取决于哪个线程翻译、翻译顺序、选了哪个银行。
4. **块的形状取决于本进程的状态**：可变、检查、一次性（transient）、单步，都由本进程的写监视历史决定。

## 2. 第一次的方案（封存）及其结论

先试过"封存"：共享代码发布后一字节不写，链接、内联点的目标都放进每进程的旁路槽，代码经 `jmp [rip+槽]` 间接访问（分支 `shadow-sealed-blocks`，`23db53a`，未合入）。正确，但慢：`cpu.jcc` 2 倍、`cpu.fib` +64%、`cpu.unwind` +54%、node 热循环 +10%（间接出口多一次内存读取，条件出口命中时跳两次，内联点从内存读目标）。性能是硬约束，所以不用。

## 3. 设计：共享代码照常改写，只写"各进程都一样"的内容

**观察**：共享块链接到另一个共享块时，目标在每个进程里都在同一个地址；所以这个链接写进共享代码，对所有用共享代码的进程都对。代码形状与今天的私有代码完全相同，没有稳态代价。

**共享银行**：`[私有头][共享代码][间隔][私有单元格]`，每个进程里在同一宿主地址。

- 私有头（一个提交单位，64 KiB）：跳板桩、查找表地址、多线程标志、空块头。各进程自己写；代码经 rel32 访问的偏移与今天相同。块从头之后的下一个提交单位开始，不与头同页。
- 共享代码：Linux 是一个 memfd 的 `MAP_SHARED` 只读执行视图加读写别名；fork 时"各自换新 memfd"（`make_own`）对共享银行不做。
- 私有单元格：每个进程自己的匿名内存；单元格的偏移由共享分配器给（各进程同一个块的单元格在同一偏移），内容各进程自己的。进程第一次用到某页单元格时，把它初始化为空（指向本进程的空块头）。

**共享代码里可以写什么**（都在实例的锁字下，用今天跨线程改代码时的原子写法）：

| 改写 | 共享代码里 | 理由 |
| --- | --- | --- |
| 直接链接到共享块 | 写 | 目标地址各进程相同 |
| 直接链接到私有块 | 不写，出口留给查找 | 目标只在本进程有效；同一映像的目标都会进共享区，所以少见 |
| 内联点学到的目标是共享块 | 写（已有人写过就不写） | 同上 |
| 内联点学到的目标是私有块 | 不写 | 同上 |
| 未命中计数、放弃比较 | 照写 | 只是启发式，不影响正确性 |
| 失效时清块头的键 | 从不 | 失效只是本进程的事 |

**块的位置和索引**：代码空间从实例共享的分配器切（锁字在实例共享内存里）。实例共享的索引：`(内容身份, guest RIP, 翻译器指纹)` → `(代码偏移, 代码字节数, guest 字节数, 单元格偏移)`。内容身份、指纹、资格同第 4 节。

## 4. 资格、查找、发布

- **内容身份**：块的全部字节在同一个区域里；区域是程序映像（`KERNEL_OBJECT_IMAGE`）或宿主文件的私有映射（dev、ino、大小、mtime、ctime 加文件偏移，时间戳规则同 26-shared-images.md）。
- **翻译器指纹**：翻译器版本、指令策略和 guest 指令集、查找表哈希、宿主标志。
- **资格**：不可变；页从映射起从未可写过、内容未被改过（引擎按页记"污染"，到解除映射为止）；不是检查块、一次性块、单步块；第一版不含 32 位代码。
- **查找**：本进程未命中 → 有资格就查共享索引 → 命中则建本进程的块记录（`X86Block.shared`）并登记查找表，不翻译。
- **发布**：未命中且有资格 → 翻译进共享银行，写完再发布索引项；两个进程同时翻译同一块，先发布的进索引，后到的作废。

## 5. 进程退出共享

共享代码里的链接没法只为一个进程撤销，所以一个进程**要让任何共享块失效时**（解除映射、权限变化、页被污染），它整体退出共享：

1. 标记本进程不再用共享代码：此后不查共享索引、不往共享银行翻译。
2. 清掉本进程指向共享块的查找表项、全部单元格、从私有块到共享块的链接（私有代码里的 `DirectPatch`）。
3. 让本进程的线程都离开共享银行：踢每个线程到安全点（`host.kick`），等它们的纪元越过退出的那一刻（与回收银行的"退役、推进纪元、等线程"同一机制）。离开后它们只能经查找回到代码，而查找已经找不到共享块。
4. 丢掉本进程的共享块记录。此后这个进程私有翻译；别的进程不受影响。

退出是罕见事件（dlclose、运行时改代码）；Electron、node 的正常启动和运行不应触发，要用计数验证。

## 6. 生命周期

- **fork**（Linux）：子进程继承共享银行的映射和私有头、单元格的副本，引擎记录也是副本，直接可用。
- **execve**：放掉本进程的块记录、清私有头和单元格；共享银行的映射保留（它们属于实例）。
- **回收**：共享银行在实例存续期间不回收；满了就退回私有翻译。

## 7. 各宿主

| 宿主 | 共享银行怎么到同一地址 |
| --- | --- |
| Linux x86-64 | 第一个 worker 在 fork 出 zygote 之前预留并映射，所有 worker 都是它的后代 |
| Windows x64 | 第一个进程选地址，记在实例共享内存里；其他进程启动早期用 `MapViewOfFile3`/`MapViewOfFileEx` 映射到那里，失败就不共享 |
| macOS ARM64、Windows ARM64 | 另一个引擎（按页翻译），不在本期 |

## 8. 步骤

1. Linux：共享银行（zygote 之前建好）、实例共享的分配器和索引、资格和污染、共享代码里的写规则、退出共享。已完成，见第 10 节。
2. Windows，用 wine 验证。已完成，见第 11 节；下面是当初的设计，实现与它不同的地方（谁建 section、转向、文件身份）以第 11 节为准：
   - **银行**：broker 建实例时用 `CreateFileMappingW(SEC_RESERVE)` 建两个 section：共享代码（`count × 64 MiB`）和单元格模板（同样大小，只用每个银行最后 8 MiB）。第一个 worker 在 arena 末尾（`MM_ARENA_END` 起，与 Linux 同一位置规则）选一个地址，把地址和 section 句柄记进 `KernelCodeShare`（另加几个字段，或在 `area` 前另留一个头）。其他 worker 启动早期、映射任何 guest 内存之前，用 `MapViewOfFile3`（`MEM_REPLACE_PLACEHOLDER`）把代码 section 以 `PAGE_EXECUTE_READ` 映射到那里，另映射一个 `PAGE_READWRITE` 视图给引擎写；单元格用模板 section 的 `FILE_MAP_COPY` 视图（写时复制），`reset_cells` 用 `VirtualFree(MEM_DECOMMIT)` 之后重新映射那一段视图来丢掉私有页。任何一步失败，这个进程就不共享（`shared` 为 NULL），不影响别的进程。
   - **私有头**：Windows 的 fork 是新开进程，没有继承关系：每个进程在头的位置自己建一个小 section（与现在的私有银行同样的双视图），不需要 `make_own`。跳板地址各进程不同（worker 的装载地址不同），这正是头必须私有的原因；共享代码只经头里的桩到跳板，所以不受影响。
   - **锁**：实例锁字照用 `kernel_ptable_lock_word`；锁序与 Linux 相同。
   - **转向（第 9 节第 8 条）**：`divert_locked` 会改正在跑的块的出口，共享块的出口改了就是所有进程都改。做法：共享块不转向，`divert_locked` 遇到共享块返回 0（与可变块一样等线程走到别的块）；同时共享块的指纹里 `poll_safe_points` 为真，即 Windows 的共享块像可变块一样在入口轮询安全点。代价是共享块入口多一次比较；先测 `cpu.*`，不可接受再改为"实例级转向计数 + 共享块入口检查"。
   - **文件身份**：Windows 的 `mapped_code` 对应处是 `host/win32/image.c` 的 `map_memfd`/文件映射：用 `GetFileInformationByHandleEx(FileIdInfo)` 的卷序号和文件号代替 dev/ino，时间戳用 `ChangeTime`/`LastWriteTime`，粒度规则同 `kernel_file_settled`。
   - **验证**：wine 下跑 tests/windows 全套两遍（共享开、关），另加与 tests/linux 第 10 节同样的四个测试。

## 9. 评审的结论（已并入设计，优先于上文）

独立评审对照代码找出的问题和定下的做法，实现以此为准：

1. **只在同一区域内写链接和学习**。不同进程同一地址可能是不同的库（映射顺序不同）。"区域"＝内容身份加映射位置（guest 起点减文件偏移）。共享代码里的直接链接和内联点目标只写同一区域内的共享块；跨区域的内联点在共享代码里不学习（走单元格）。进程**以区域为单位加入**：第一次采用某区域的块时检查整个区域（身份、权限、没有污染），此后这个区域的共享块对它都可用。
2. **退出的触发**：本进程已加入的区域发生任何变化（解除映射、权限变化、`MAP_FIXED` 覆盖、污染），不看本进程有没有那个块的记录。**出错定位**：实例级的"宿主页 → 共享索引项"表，`find_instruction`、FIP 映射、`block_at_locked` 本地找不到时查它（代码不可变，按记下的 guest 字节数重新翻译即可）。
3. **单元格和代码页事先就绪**：私有单元格区以写时复制映射一页"全是空块头地址"的模板（空块头地址各进程相同）；共享代码区在每个进程里事先整段映射成只读执行。
4. **退出共享的步骤补全**：第 2 步也把共享块记录从块哈希桶里摘掉；第 3 步等待之后再清一遍查找表和单元格（与 `recycle_locked` 一样，老纪元的线程会把表项和单元格写回去）；第 4 步的记录等等待之后才释放；本进程在共享代码里的链接记录（`DirectPatch`）只丢弃、不撤销；"站点在共享区则目标必须在共享区"在 `link_block`、`learn_site` 里每次都检查，与本进程是否还在共享无关。
5. **私有头不放进 memfd**：头是独立的私有映射，fork 后各自一份；`execve`（`reset_all_locked`）不释放共享银行，只重写头、重置单元格、清退出标志。
6. **快照恢复的进程不共享**（共享银行可能占用快照映射要的地址）。Linux 上已改：银行在快照的内存映射好之后才建，见第 17 节。
7. **实例锁字**：链接和学习用 trylock（本来就可选）；发布索引项先写全再一次 release 写入；分配器是一次写入的递增；锁序是 内存锁 → 引擎锁 → 实例锁，所以 fork（持引擎锁）不会复制一个被持有的锁字。
8. **Windows 的转向**改写共享代码、且"正在转向"是每进程的：第一版 Windows 不做，第二步再定（实例级的转向计数，或共享块里轮询安全点）。
9. **翻译器指纹**确切包含：`immutable && !refresh_code`、`frames_on_stack`、`divert`、`poll_safe_points`（`x86_shadow_reset_with_polling` 会在运行中改它）、`insn_actions` 和 `isa`、查找表哈希（CRC32C 取决于 CPU）、`X86_TABLE_SIZE`、计数构建（它在代码里嵌入 `&x86_64_site_counts`）、`x87_note`（AMD 的 guest 的翻译在 x87 指令之后记指针，37-ir.md 第 11.6 节）。

**性能上的结论**：共享代码里学到私有目标时不学（也不放弃比较），每进程另有"别再问"的办法，免得一个进程把内联点为所有进程关掉；共享银行要放在 guest 代码 ±2 GiB 以内（程序区和库区各一组），否则 RIP 相对操作数多用远形式，私有银行到共享银行的 rel32 也可能够不着；每进程的统计（`shadow_bytes_used`）要分开记共享部分。

**评审确认没问题的**：所有写者持同一把锁时同一站点的并发改写是安全的（都是对齐的 4 或 8 字节写，先 D 后 B）；窄比较和宽比较只取决于 guest RIP，RIP 相对的近远形式只取决于块的固定地址和 RIP；块边界取决于剩余空间但 `guest_bytes` 有记录；Linux 上退出时持内存写锁等待不会死锁；排除检查块、一次性块、单步块、32 位块是对的。

## 10. 第一步的实现（Linux）

代码：`engine/shadow/x86_64.c`（"Shared translations"、"Leaving" 两节）、`engine/shadow/share.{h,c}`（实例共享的索引）、`core/instance/code_share.h`（`KernelInstanceShared.code_share`）、`host/linux/shadow_x86_64.c`（共享银行）、`worker/linux_x86_64.c`（zygote 之前预留；文件映射报给引擎）。`ELFRUN_SHADOW_SHARE=0` 关掉共享，行为与以前相同。测试：tests/linux `shadow-share-*`（`tests/linux/share.c`）。

与上文不同或上文没说的地方：

- **银行的位置**：只有一组，在 arena 末尾（`MM_ARENA_END` 起，8 个 64 MiB 银行）。第 9 节说程序区和库区各一组，但 `MM_ARENA_PROGRAMS` 周围 ±2 GiB 全在 `[space->low, space->shared_low)` 里，那是 guest 独占的地址（快照要能在任何宿主把映射放回原址），引擎自己的私有银行也从不放在那里。所以 PIE 程序（Electron 的主程序）的代码今天就是远形式，共享以后一样；库和解释器在 arena 顶部往下放，离共享银行与离私有银行一样近；私有银行也在这附近，私有块到共享块的 rel32 都够得着。要给程序区一组，得先改 core/mm 的布局（在 arena 里给宿主开一个洞），那是另一件事。
- **区域的键包括范围**：`(身份, origin, start, end)`。第 9 节第 1 条的"区域＝内容身份加映射位置"在两个进程映射了同一文件同一位置、但其中一个的范围被裁掉一段（那段里是别的内容）时不够：同一区域里的链接可能把后者带进那段。范围也进键，两个进程的区域相同就是整段字节相同。
- **区域的末尾**：块的字节在区域末尾截断（后面的字节在别的进程里可能是别的）。截断可能改变块：最后一条指令不完整时翻译器在那里结束块，或者把它变成 SIGILL，而另一个进程那里的字节可能接着这条指令。所以块的末尾离区域末尾不到一条最长指令（15 字节）的，不发布，由本进程私有地再翻译一遍（`X86ThreadState.private_rip`）。guest 的内存区域可以是一块而共享记录分成两段（同一文件相邻的两个可执行映射、只改了一部分的 mprotect）；同一身份、同一 origin、首尾相接、尚未加入的记录合成一段。
- **"污染"的实现**：进程记下可以共享的代码段（`ShareRecord`）：程序映像在 execve 后第一次查找时从区域表里取（那时装载器已放好、还没有东西改过），私有文件映射在 mmap 当时由 worker 报给引擎（`x86_shadow_mapped_file`：可执行、不可写、文件 settled）。任何内存变化（exec 钩子）碰到的部分从记录里去掉，直到那里重新映射。这就是按页、到解除映射为止的污染。
- **就地写的文件**：文件身份在映射时取。映射以后有人用 write(2) 就地改文件（不是写新文件再 rename），私有映射里本进程没写过的页跟着变，身份却还是旧的：之后采用的进程运行的是别的进程按当时读到的字节做的翻译，而自己翻译的进程会读到文件的新内容。程序不会去写它正在运行的库（包管理器写新文件再 rename），引擎对自己也不监视不可变代码的这种写；但共享让一个进程的过时翻译成为之后每个进程的。加入区域时再 stat 一次要引擎留着文件，不便宜，这一步没做（`engine/shadow/x86_64.h`，`X86FileIdentity`）。
- **跨区域的内联点**：第一个目标在别的区域（典型是 PLT 调用、跨库返回）时，共享代码里放弃比较（与未命中计数一样是启发式，各进程都可以写），之后走单元格，与第 9 节第 1 条一致；不放弃的话每次执行都要进引擎。目标是本进程私有的代码时既不学也不放弃，本进程"别再问"（`share_quiet`，一个无锁的有损表）。
- **退出共享要三轮**：共享块的键从不清空，所以"桶 → 查找表 → 单元格 → 运行"每一步都可能晚一个纪元才断：每轮清查找表和单元格、推进纪元、等线程，三轮（`recycle_locked` 因为清了键，两轮就够）。字节在引起退出的那次变化里的共享块记录，像被忘掉的块一样留到下一个程序，带着变化之前的字节：在退出之前出错、还在等内存锁的线程按做代码时的字节定位指令。退出以后不再从索引的页表定位没有记录的共享块（字节可能变了），这样的出错报告为不精确。
- **满了**：共享银行或索引满了，实例记下（`ShadowShareArea.full`），之后每个进程第一次翻译不了共享块时整体退出共享（`share_quit_locked`；统计 `shared_full`，`ELFRUN_SHADOW_TRACE` 有一行）：否则共享块到它私有翻译的块的直接分支连不上，每次都进引擎。采用已经在索引里的块到那时为止照常。
- **单元格**：回收私有银行和退出共享时只扫本进程写过的共享单元格页（`X86SharedBanks.written_cells`，Linux 读 `/proc/self/pagemap`：私有的匿名副本），不碰模板的页。
- **实例内存**：Linux 的 `KernelInstanceShared` 改成稀疏的 memfd（`elfrun-instance`）共享映射：共享匿名内存映射时整段计入 commit（`overcommit_memory=2` 时 `MAP_NORESERVE` 也不管用），memfd 只按写过的页计。macOS 的实例内存本来就是稀疏文件，Windows 只保留不提交。
- **银行的令牌**：宿主做银行时取一个随机数，第一个进程把它写进索引，之后的进程令牌不同就不共享（同一地址的别人的银行）。
- **线程的共享代码空间**（`X86ThreadState.shared_space`）：每次从实例切 64 KiB 代码加一页单元格；guest fork 的子进程不继承（否则父子会往同一段写）。没用完的部分丢掉，只占地址空间。单元格模板每切一次填一页。
- **统计**：`shared_adopted`、`shared_published`、`shared_exits`、`shared_bytes`（实例已切出的共享银行字节）、`shared_located`（经索引的页定位的出错和 FIP）、`shared_full`；`shadow_bytes` 不含共享部分。与原有统计一样，fork 出的进程的计数包含父进程 fork 之前的。
- **索引的大小**：一项 24 字节（区域内偏移代替 RIP，指纹与区域编号同一个字），2^18 个桶；Electron 一次运行约 29 万项，实例内存多用约 10 MB。发布前只在桶头变了时才再找一遍。
- **启动的代价**：共享代码空间切出时像私有银行提交时一样预先映射两个视图的页（`X86SharedBanks.prepare_code`），不然每页要缺页两次（一个只有一个进程的实例里 `node -e 0` 慢约 10 ms）；代价是线程没填满的空间也占内存（Electron 约 10 MB）。头的内容没变时不重写（execve 紧跟 fork 时不必把 8 个头都变成自己的）。

测量（同一台 4 核虚拟机，开 / 关交替，各两次；最终版本）：

| | 共享开 | 共享关 |
| --- | --- | --- |
| 一个实例里 `node -e 0` 十次（`elfrun-linux /bin/sh -c 'i=0; while ...; do node -e 0; ...'`）墙钟 / user | 0.52 / 0.33 s；0.51 / 0.34 s | 0.94 / 0.72 s；1.01 / 0.79 s |
| Electron（`rus.py`）墙钟 / user / sys | 4.22 / 4.06 / 1.18 s；4.11 / 4.12 / 1.01 s | 4.26 / 4.25 / 1.13 s；4.03 / 3.91 / 1.01 s |
| Electron total-ms，loaded-ms | 3418, 859；3414, 806 | 3577, 884；3278, 898 |
| Electron PSS 合计（IPC_ONLY，14 s，8 个 worker） | 605.6；600.8 MB | 644.1；650.6 MB |
| 其中 memfd:elfrun-code / elfrun-cells / elfrun-instance | 142.1 / 18.4 / 11.1；142.2 / 18.4 / 11.1 MB | 172.1 / – / 1.0；172.4 / – / 1.0 MB |
| 其中 [heap] / [anon] | 87.2 / 105.4；87.3 / 100.4 MB | 116.2 / 113.2；116.5 / 119.2 MB |
| `cpu.*`（bench.py，5 次中位数） | 与关闭相同，±1% 以内；`cpu.py-dicts` 10 次：71.35 ms | `cpu.py-dicts` 10 次：70.5 ms |

同一实例里反复启动同一个程序时，第二次起几乎不再翻译：`node -e 0` 十次快 45%。Electron 的 PSS 少 44 MB（7%）：重复的代码少了 30 MB，引擎的堆少了 29 MB（采用的块不必翻译），私有单元格少了约 14 MB，加上共享单元格 18.4 MB、索引约 10 MB。Electron 的 CPU 与墙钟在噪声以内：它的进程翻译的代码大多各不相同（浏览器、渲染器、工具进程各跑各的），而 Linux 的 fork 原本就共享 fork 出的子进程的代码。没有出现退出共享（`shared_exits=0`）。一个实例只有一个进程时没有东西可采用，发布的开销约 2%（`node -e 0` 单独运行 150 ms 里多约 3 ms）。

## 11. 第二步的实现（Windows x64）

代码：`host/win32/shadow_x86_64.c`（"Shared banks" 一节：`shared_create`、`shared_join`、`shared_map`）、`engine/shadow/x86_64.c`（`stop_in_shared_locked`、`x86_shadow_mapped_images`、`leaving_with_memory`）、`core/instance/code_share.h`、`host/win32/launcher.c`（把 `ELFRUN_SHADOW_SHARE` 交给 worker）。测试：`runtime/tools/wine_share.sh`。Linux 的行为不变。Windows ARM64 用的是另一个引擎，只要求能编译。

与第 8 节的设计不同、或那里没说到的地方：

- **谁建 section，谁持有句柄**：broker 不知道引擎，所以 section 不由它建。实例的第一个 worker（`start_guest` 起的进程，不是 fork 子进程，也不是快照恢复的进程）在启动引擎时用 `CreateFileMappingW(SEC_RESERVE)` 建两个页文件 section：代码和单元格模板。映射好以后交给 broker 持有（`Instance.hold_handle`，得到两个持有号），再把持有号、地址、银行数和令牌写进 `KernelCodeShare.host`（在锁字下写，`state` 最后写）。之后的 worker（fork 子进程，以及 vfork 后 execve 出来的新 worker，都走 `windows_run_fork`）在启动引擎时读这条记录，用 `Instance.fetch_handle` 取得自己的句柄，映射到同一地址。
  - section 的寿命就是 broker 持有的时间，也就是实例的寿命；各进程的视图和句柄随进程结束。
  - 以下进程不共享，照旧自己翻译，也不影响别的进程：没有记录的（第一个 worker 没有共享）、取不到句柄的、地址被占的、映射不成功的。
- **实例内存的布局**：`KernelCodeShare`（锁字和宿主的记录，几十字节）挪到管道缓冲之前，broker 建实例时就已提交，每个进程都能读。32 MiB 的索引（`KernelCodeShareArea`）仍放在最后，只保留不提交。
  - 共享的进程各自在自己的视图上提交整个索引（`shared_commit_index`，做法与管道缓冲相同，`Instance.commit_reserved`）。提交别的进程已经提交过的页，不会改变页的内容。
  - `VirtualAlloc(MEM_COMMIT)` 遇到不在页边界上的地址，返回的是所在页的起点，所以不能拿返回值去和参数比较。
- **地址**：从 `MM_ARENA_END` 开始，每隔 64 MiB 试一个位置，最多试 64 个，用第一个能整段映射的位置。理由与第 10 节相同：
  - 库和解释器从 arena 顶部往下放，离这里在 ±2 GiB 以内，RIP 相对操作数可以保持 disp32；
  - 进程自己的银行（`shadow_allocate_code`）也在这附近，rel32 互相够得着；
  - 程序区 `MM_ARENA_PROGRAMS` 离得太远，任何银行都够不着，因为 arena 里只能放 guest 内存。
- **银行数**：Windows 用 4 个（256 MiB），Linux 用 8 个。
  - 单元格是模板 section 的写时复制视图（`PAGE_WRITECOPY`）。Windows 在映射时就按整个视图的大小计入 commit，因为每一页都可能变成私有页。所以每个共享的进程要占 4 × 8 MiB = 32 MiB 的 commit；用 8 个银行就是 64 MiB。
  - 代码 section 是 `SEC_RESERVE`，只按提交了的页计入，而且只计一次（commit 属于 section）。
  - 4 个银行装不下时，实例记下"已满"，各进程与 Linux 一样退回私有翻译。
- **每个进程的映射**：先用 `VirtualAlloc2(MEM_RESERVE_PLACEHOLDER)` 占住整段，再用 `VirtualFree(MEM_PRESERVE_PLACEHOLDER)` 拆成头、代码、间隙、单元格几段，然后用 `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` 把每段换成视图。宿主没有这组调用时，改用 `MapViewOfFileEx` 直接映射到那个地址；这中间地址可能被别的线程占掉，那样这个进程就不共享。
  - 头：进程自己的一个 64 KiB section，执行视图在银行开头，可写视图放在别处，登记进 `code_banks`，引擎把它当作自己的银行来提交和写。跳板地址各进程不同，所以头必须是私有的。
  - 代码：代码 section 的只读执行视图。另有一个覆盖整段的可写视图放在别处（`shared.code`），引擎写代码和链接都经过它（`shadow_writable_code` 先查这里）。
  - 单元格：模板 section 的写时复制视图。`reset_cells` 先在别处映射一个同样的视图，确认有它要的 commit（没有就保留旧视图，返回失败），再解除旧映射（保留 placeholder）、在原处重新映射，丢掉本进程写过的页。重新映射仍可能失败（没有 placeholder 时地址可能被别的线程占掉，或 commit 被别的进程用掉）：这个银行就没有单元格了，以后也不再重置。
  - `reset_cells` 失败时（`X86SharedBanks.reset_cells` 返回 -1），引擎不再碰共享单元格（`engine.share.cells_out`），进程不共享：退出共享时失败，丢掉私有页只是为了省内存，进程本来就已退出；execve 时失败（`share_reset_locked`），新程序不共享，下一次 execve 再试。
  - 提交：两个 section 的页都只由切出它的进程提交一次。`prepare_code` 提交可写视图和执行视图中的那一段，`cells_template` 提交模板的那一页并填好。commit 属于 section，所以之后才映射的进程和早已映射的进程都看得到。wine 下验证过：fork 子进程能采用父进程发布的块。
  - `written_cells` 返回 -1。Windows 没有像 `/proc/self/pagemap` 那样便宜的办法查出哪些页是私有副本，所以引擎读全部共享单元格（回收私有银行和退出共享时，共 4 × 8 MiB）。
- **fork、exec 和快照**：
  - fork 子进程是新进程，它的引擎从空开始（不像 Linux 那样继承父进程的块），共享块从索引里采用。`windows_run_fork` 把它标为加入者。
  - 进程内的 execve 与 Linux 相同：`reset_all_locked` → `share_reset_locked`，重写头、重置单元格、清掉退出标志。
  - 快照恢复的进程既不建银行也不加入（`worker.share` 为 none），因为快照的映射可能要用到那段地址。它的 fork 子进程经 `windows_run_fork` 加入，但恢复出来的实例没有第一个 worker 来建银行，记录是空的，所以同样不共享。
- **库的代码**：Windows 的装载器把 glibc 的 ld.so 要映射的库整个当作映像来装（`host/win32/image.c` 的 `map_library`，即 `core/task/image.h` 的映像对象），不经过 Linux 那样的 `x86_shadow_mapped_file`。所以第 8 节说的文件身份（`FileIdInfo`）用不上：库就是映像。映像区域的身份原来是映像对象的键（槽位和代次），30-persistent-translations.md 把它改成了映像表记下的文件身份（`kernel_image_identity`），以便跨实例保留。
  - 原来引擎只在 execve 之后第一次查找时扫一遍映像。之后 dlopen 进来的库（以及 ld.so 装的 libc）都不在记录里，不会共享。
  - 新增 `x86_shadow_mapped_images`：worker 在每次非匿名 mmap 之后报给引擎，引擎把这段里的映像区域加进记录。已有相同记录的区域不动，因为在装载器已经放好的段上再 `MAP_FIXED` 一次并不算变化。
  - 其他私有文件映射在 Windows 上是拷贝，不共享。
- **转向（第 9 节第 8 条）**：没有采用"共享块入口轮询"，而是在 `divert_locked` 遇到共享块时改走 `stop_in_shared_locked`。
  - 此时线程已经暂停。引擎按块的指令边界重新翻译一遍：如果线程停在某条 guest 指令翻译的开头（那里所有 guest 寄存器都是 guest 的，与 `find_instruction` 的道理相同），就用 `X86ShadowHost.paused_registers`（`GetThreadContext`）取它的寄存器，用 `stop_at` 把它变成停在那条指令处的 guest 状态，再用 `set_paused_registers`（`SetThreadContext`）写回，线程就直接去引擎。
  - 如果线程停在别处（一条指令的翻译中间、块后的查找、桩），就放它再跑一会儿，然后重新暂停。
  - 共享代码一个字节也不改，所以不需要实例级的转向计数。共享块的翻译与 Linux 完全相同（指纹不变，`poll_safe_points` 不变），平时没有任何代价。只有在转向时，才多一次翻译和两次线程上下文调用，与私有块转向的开销同一量级。统计 `diversions` 照常计数。
  - `patch` 测试里，打补丁的进程退出共享时，它的另一个线程正在共享代码里循环，就是靠这条路走到安全点的。
- **内存变化引起的退出共享会死锁**：退出共享的线程持有内存写锁，等其他线程离开共享代码。第 9 节说 Linux 上不会死锁，因为 Linux 的 kick 是信号，在信号处理函数里调用 `x86_shadow_steer`。Windows 的 kick 则是唤醒转向线程，而转向线程要先取内存读锁（`x86_shadow_lock`），永远取不到。即使转向线程先看了一眼"有没有人在等"再去取读锁也不行：它可能排在一个要写锁的线程后面（SRW 锁让后来的读者排在等待的写者之后），而那个线程拿到写锁以后正是要退出共享、等转向线程。
  - 约定：转向线程永不等内存锁。退出线程在等待期间（持引擎锁时）置上 `engine.share.leaving_with_memory`。转向线程循环：看到标志就只取引擎锁，取到后再确认一次（这期间内存由等待的线程持写锁，不会变）；否则用 `X86ShadowHost.try_lock_memory`（`TryAcquireSRWLockShared`）试取读锁，取到就照常；都不行就什么也不持、睡一毫秒再看。它只等引擎锁，而持引擎锁的线程只在 `wait_for_threads_locked` 里等转向线程，那里会放开引擎锁。
  - 写故障同理（`x86_shadow_write_fault`，宿主的信号处理函数或 VEH 里）：故障的线程还算"在跑"旧纪元的代码，退出共享的线程持写锁等它，它若等读锁就死锁。所以它也只用 `try_lock_memory` 试取读侧（线程已持有地址空间时不用取）；取不到就不读内存映射，照样作废代码，只是 `forget_block` 不留块的原字节（`X86ShadowSpace.map_unlocked`，见 `perf-locks.md` 的"写故障与内存映射"）。
  - 退出期间（从置上 `out` 到三轮等待结束，`engine.share.leaving`），本进程没有记录的共享块仍经索引的页找得到（`share_block_at_locked`）：线程可能正在一个它只经别的进程写的链接到达、从没查找过的共享块里循环，不然就永远转不走（`share linked` 测试复现了这个挂起）。这时块的字节还是块的：引起退出的内存变化在退出之后才做（期间持内存写锁），因为满了而退出则什么都不变。
  - 另外，`block_at_locked` 也能找到退出时作为"忘掉的块"留下的共享块（带着变化之前的字节），所以线程正在跑这样的块时也能转向。
- **`ELFRUN_SHADOW_SHARE=0`**：worker 的环境只带几个指定的变量，所以由 launcher 把它交给 worker。第一个 worker 不建银行，实例里没有记录，整个实例都不共享。
- **统计**：每个进程只计自己的（fork 子进程是新 worker，从零开始）。新增 `shared_diversions`：在共享代码里就地停下的线程数（也计入 `diversions`）。

验证（wine 9.0，engine-test 构建）：

- `runtime/tools/wine_share.sh`：跑 `share adopt`、`hazard strict`、`patch strict`、`rejoin first`、`forkspace`、`fault`、`linked`，按 tests/linux/run.sh 的条件检查统计：
  - adopt：第二个进程采用 ≥ 200 块，自己翻译 ≤ 50 块；
  - patch：打补丁的进程退出一次，兄弟进程不退出；
  - rejoin：退出两次；
  - fault：经索引的页定位；
  - hazard 有采用，forkspace 两个进程都有发布（共享悄悄关掉时不会通过）；
  - patch 的补丁进程有 `shared_diversions`（就地停下的路径真的走过）；
  - linked：第二个进程的线程在一个只经第一个进程的链接到达的共享块里循环时，它的主线程改了那一页，进程退出共享，线程经索引找到的块（`shared_located`）就地停下（`shared_diversions`）。没有上面"退出期间经索引查找"的修正时这个测试挂起。
  
  然后以 `ELFRUN_SHADOW_SHARE=0` 各跑一遍：都通过，没有进程采用或发布。`runtime/tools/check_build.sh` 的 S 在 wine_smoke 之后跑它。
  - 测试是 glibc 程序（要用 dlopen），放在一个带 ld.so 和 libc 的根目录里跑，与 wine_smoke 的 dlopen 检查一样。Windows worker 的 `/proc/self/exe` 给出的是宿主路径，所以 `share.c` 改读 `SHARE_SELF` 来找自己。
  - `share reload` 和 `share fixed` 跑不了：前者在库的地址上重新装另一个库，后者用 `MAP_FIXED` 盖住库的一页，Windows worker 的装载器都拒绝（"failed to map segment"、`mmap` 返回 EACCES），共享开不开都一样。
- wine_smoke：共享开、关各跑一遍，结果都是 247 项通过、7 项已知失败，外加原有的 escape、unix 两处失败（退出状态 1）。两遍的输出相同。

测量：wine，4 核虚拟机，共享开、关交替各跑两次。程序是 `wbench`（glibc 动态链接，做 qsort、strtod、snprintf、regex、mbstowcs、strftime）。CPU 是整机 /proc/stat 的差值，含 wineserver。

| | 共享开 | 共享关 |
| --- | --- | --- |
| fork 16 个子进程，依次跑同样的代码：墙钟 / user / sys | 1.64 / 0.37 / 1.26 s；1.28 / 0.36 / 0.84 s | 1.40 / 0.34 / 0.98 s；1.31 / 0.30 / 0.92 s |
| 同上，所有进程翻译的块 / 采用的块 | 2729 / 3773 | 21190 / 0 |
| fork 再 execve 同一程序 16 次（shell 的做法）：墙钟 / user / sys | 1.80 / 0.37 / 1.26 s；1.89 / 0.43 / 1.35 s | 1.90 / 0.46 / 1.31 s；1.89 / 0.43 / 1.32 s |
| 同上，翻译 / 采用 | 4225 / 8461 | 44507 / 0 |
| 一个进程里连续 execve 16 次：墙钟 / user / sys | 0.69 / 0.17 / 0.47 s；0.73 / 0.21 / 0.51 s | 0.74 / 0.21 / 0.48 s；0.76 / 0.21 / 0.51 s |
| 同上，翻译 / 采用 | 14528 / 5633 | 40134 / 0 |

翻译的块少了 3 到 10 倍，但墙钟和 CPU 都在噪声以内：这个程序的翻译只占几毫秒，而 wine 里创建每个进程要约 80 ms。第一遍 fork 的 1.64 s 是冷启动。翻译量大的程序（node、Electron）应当能省下与 Linux 相近的量，这里没有测。

连续 execve 只采用了约三分之一。原因是 Windows 的 execve 在旧程序还在时就装新程序（`windows_image_exec_build`，只有地址重叠时才先拆掉旧的），所以新程序和它的库放在与上一个程序不同的地址上。两种布局交替出现，而区域的键里带着位置，所以只有隔一次的程序才能采用。fork 再 execve（shell 的做法）每次的布局相同，后面的子进程什么都不用翻译。要让连续 execve 也共享，得让 execve 把新程序放到新进程里会放的位置；这会改变 execve 失败时的语义（过了不可回头点），不属于这一步。

未解决的风险：

- 只在 wine 9.0 上验证过。真的 Windows 要确认：一个进程映射了 `SEC_RESERVE` section 的写时复制视图之后，另一个进程才提交的页，这个视图也看得到（单元格模板就是这样用的；代码 section 的只读执行视图同理）；placeholder 调用的行为也要在真的 Windows 上确认。
- 没有 placeholder 调用时（`MapViewOfFileEx` 的退路），映射和重置单元格之间地址可能被别的线程占掉：那个进程就不共享，或那个银行没有单元格。
- 每个共享的进程多 32 MiB 的 commit（单元格视图），外加在自己的视图上提交 32 MiB 的索引。
- 连续 execve 只共享约三分之一（见上）。

## 12. 一个宿主进程里的多个引擎：视图（Linux，窗口模式）

窗口模式的进程内 fork 和 execve（22-single-process.md 第 15 节）让一个宿主进程里有多个 guest 进程、各有自己的引擎空间。共享银行的头和单元格是"本进程的"，在每个宿主进程里同一地址，所以原来只有宿主进程打开的第一个引擎空间能用（`shared_banks_take`），其余的从零翻译：fork 出的子 shell 重新翻译父进程翻译过的 shell 代码，exec 出的 busybox 也从零翻译（第 15.8 节的测量里约 2 ms 一次）。

做法：每个引擎空间都加入实例共享的银行，第一个以外的用一个**视图**。

- **视图**（`X86SharedBanks.view`；`host/linux/shadow_x86_64.c` 的 `shared_view_make`）：同一组银行在另一个地址再映射一次，布局与 `base` 处相同：每个银行的头是这个引擎自己的（一个 `CodeBank`，像 `base` 处的头），代码是同一个 memfd（`vmia-code`）的只读执行映射，单元格是模板 memfd（`vmia-cells`）的私有映射。宿主为此留着两个 memfd。视图放在 `base` 处的银行之后（每个 512 MiB，与私有银行和库代码一样在 rel32 之内），放不下时放在任何地方。引擎空间不释放，关掉后给下一个进程复用（f4deec2），视图跟着它；一个宿主进程最多 128 个。写共享代码经同一个可写视图（`shared_code` 认得所有视图），所以链接和学习对每个视图同时生效。
- **地址无关的代码**（`X86TranslateRequest.position_independent`）：同一份字节要在每个视图里跑，代码里就不能有绝对的宿主地址。按 `base` 翻译（`block_request` 的 `share_shift`：请求里的每个地址都换成 `base` 处的），rel32 和 RIP 相对的偏移与在视图里翻译时相同；剩下的绝对地址改成 RIP 相对：内联点的学习桩和命中桩取 A、B 两处跳转的地址、系统调用桩取跳板桩的地址都用 `lea [rip + ...]`；窗口里保留宿主 disp32 的 guest RIP 相对操作数（LEA，以及不访存的提示指令）用远形式，guest 地址写成绝对的。块头里入口的地址仍是 `base` 处的，引擎读它的两处（`block_entry`、`learn_site_in` 判断 B 是否连着块）用 `header_entry` 换算。单元格模板里的空块头是 `base` 处头的（每个宿主进程都有）。窗口模式翻译的代码按 GS（窗口基址或分块的 delta 表）寻址 guest 内存、按 FS 找线程状态，与窗口的基址无关，本来就可以跨窗口共用。
- **指纹**：`position_independent`（窗口模式为 1；`X86_SHARE_FORMAT` 升到 2），两种代码不会混用。只在窗口模式下给视图：普通模式的代码不是地址无关的，引擎遇到普通模式的视图就不共享（`share_start`）。`tests/arch/x86_64/test_position_independent.c` 把 4 万个随机块按相距 512 MiB 和约 45 TiB 的两个银行地址各翻译一次：除块头的入口地址外逐字节相同；不开这个选项时有 4254 个不同。`test_digest` 不变。
- **fork 的子进程**（`x86_shadow_fork_space`，Linux 的 `LinuxEngine.fork` 在子进程第一个线程之前调用）：子进程的内存刚从父进程拷来，父进程关于它的记录对子进程同样成立，所以照抄：可以共享的区域（`ShareRecord`，加入了的、拒绝了的）、映像是否还没扫描、指纹编号。块不抄：父进程的共享块就在索引里，子进程查到一个采用一个（每个约 1–2 µs）；全部预先登记要约 450 ns 一个，busybox sh 的 1600 个是 0.7 ms，而子 shell 在退出或 exec 之前只跑几百个。**父进程已经退出共享（或根本没有共享）时，子进程也不共享，直到它的下一个程序**：父进程可能改过映像的代码（`mprotect` 加写入），子进程的内存里是改过的字节，区域表却仍说那是映像；子进程若重新扫描映像，就会采用索引里按原来的字节做的翻译（`share_fork patch` 复现过这个错误）。统计像宿主 fork 一样从父进程的计数开始，`x86_shadow_rebind` 给下一个进程清零。
- 私有翻译（JIT、可写页上的代码）仍各进程自己翻译：私有银行里的代码按私有银行的地址翻译，查找表、单元格都是引擎自己的，搬不过去。

测试：`tests/linux/share_fork.c`（原生、普通模式、分块和线性窗口的进程内 fork、窗口加宿主 fork）：fork 前后打补丁的映像（子进程各自跑自己内存里的代码，包括孙进程）、父子同时反复改写自己的 JIT 代码、父子在同一地址轮流映射两个不同的代码文件、同一地址的两个不同静态程序轮流和同时运行；`tests/linux/share.c` 的 adopt、hazard、patch、reload、fixed、rejoin、forkspace、fault、linked 在窗口模式（进程内）再跑一遍（`shadow-share-window-*`），统计照第 10 节的条件检查。

## 13. 预先翻译的来源（AOT）：这一步之后成立什么、缺什么

要求：iOS 不能生成代码，那里的共享翻译要来自预先做好、签名、随 app 只读发布的翻译（32-no-jit.md 在另写；今天相关的机制是 30-persistent-translations.md 的持久缓存）。实例的共享翻译要能在 JIT 填的 bank 之外接一个只读的、预先做好的来源。下面三条是第 12 节之后（x86-64）的状态；arm64 的 AOT 来源已经做了（第 16 节），它对这三条的状态在本节末尾。x86-64 没有 AOT 来源。

**1. 同一个键，不管来源**

- 成立的：索引的键是（区域，区域内偏移，指纹）。区域是内容身份（映像或私有文件映射：dev、ino、大小、mtime、ctime）加映射位置（`origin`）和代码的范围；指纹是翻译器的一切别的输入：窗口的种类和分块大小（`window`、`window_shift`）、`position_independent`、指令策略和 guest 指令集（`actions`、`isa`，即 CPU 基线）、查找表的哈希和大小、宿主标志。JIT 发布的块和持久缓存载入的块用的是同一个键（30 的导出、导入照搬这个键）。
- 不成立的：（a）内容身份是宿主文件的 stat，换一台机器（app 里的文件）就不同；预先做的来源要用内容的哈希（或签名清单里的名字和哈希）做身份，键里 `identity` 的 7 个字留得下，但要一个新的 `kind`，查找时宿主给出同样的身份。（b）键里有 `origin`：翻译里嵌着 guest 地址（出口的目标 RIP、压栈的返回地址、RIP 相对操作数写成的绝对 guest 地址），所以一个块只在库装在同一 guest 地址时可用。vmia 的装载是确定的（同样的程序、同样的装载顺序得到同样的布局），预先做的来源要按这个布局做；装在别处的库只能现场翻译（iOS 上就是解释或不支持）。让翻译与 guest 装载地址无关是另一件事（guest 地址相对于区域基址，要多一个寄存器或一张表），这里没有做。

**2. 地址无关是代码本身的性质**

- 成立的：`position_independent` 的代码里除块头的入口地址外没有绝对的宿主地址（4e4fb90；`test_position_independent` 对 4 万个随机块在相距 512 MiB 和约 45 TiB 的两个地址逐字节比较，线性、两种分块大小、轮询安全点和 `ahead_of_time` 都是 0 个不同）。代码只经 RIP 相对访问它 bank 的"框架"：头里的桩、查找表地址槽、"多线程"标志（bank 起点的 64 KiB），以及 bank 末尾的单元格；guest 内存经 GS（线性窗口的基址或分块的 delta 表），线程状态经 FS：都是数据，每个进程各自绑定。窗口的基址不在代码里，所以一个块在任何同类窗口里都能跑。
- 不成立的：（a）块头的入口地址（`header + 8`）是翻译时的绝对地址，引擎在读它的两处（`block_entry`、`learn_site_in`）按来源的平移量换算（`header_entry`、`share.shift`）。只读映像在任意地址时，引擎要知道它翻译时用的地址（每个来源一个平移量，像视图一样），或者改成判断"入口前 8 字节等于入口减去来源的偏移"。代码字节不必改。（b）bank 框架里的桩是代码：`jmp [rip+0]` 加 8 字节的跳板地址，每个进程写一次。在 iOS 上不能写，要把桩的指令放进签名的映像，跳板地址放在单独的数据页里（`jmp [rip + 数据页里的槽]`）。这改变 bank 头的布局和翻译器发出的桩偏移，没有做。（c）只读映像要映射在一个"框架"里：前面是本进程可写的头（数据部分），后面是本进程可写的单元格，与 JIT 的共享 bank 同样的布局（`X86_SHARED_HEADER_BYTES`、`X86_SHARED_CELL_BYTES`）。第 12 节的视图正是这个形状（代码一份、头和单元格各进程自己的），只读来源可以当作一个代码是只读文件的视图。

**3. 采用是一次索引查找；直接分支经数据链接或不链接**

- 成立的：采用（`share_adopt_locked`）就是在索引里查（区域，偏移，指纹），得到代码在 bank 里的偏移，建本进程的块记录、填查找表；子进程（`x86_shadow_fork_space`）也只是按需查。代码偏移相对于 bank 的起点，不是绝对地址。翻译器有 `ahead_of_time` 方式：内联点不学习、直接出口经查找（`emit_indirect_exit_const`），代码放好后没有任何东西写它；出口的 rel32 仍报告出来，做映像的人可以在映像内部预先链好（映像内的 rel32 与映像在哪里无关）。
- 不成立的：（a）索引是实例内存里一个可写的哈希表（`ShadowShareArea`），只有一个；持久缓存是把文件拷进它和 bank（30），不是映射。只读来源要一个同样形状（`shadow_share_find` 能查）的只读索引，`share_adopt_locked` 先查它、再查实例的（或反过来），每个来源有自己的代码基址；区域编号各索引各自的，所以要按区域键而不是编号对上。（b）JIT 填的共享代码在发布后还被改写：直接链接（`share_link_locked` 改出口的 rel32）、内联点学习（写 D 和跳转 B、未命中计数、放弃比较）。这些写的都是"各进程都一样"的内容（第 3 节），但它们是改代码。从只读来源采用的块必须不被改：它们要按 `ahead_of_time` 翻译（指纹里已有 `ahead_of_time` 之外的一切；要把 `ahead_of_time` 加进指纹，或者只读来源用自己的指纹编号），而且 `share_link_locked`、`learn_site` 要认出"站点在只读来源里"并不写（今天它们只问站点是否在共享 bank 里）。从 JIT 块到只读块的链接可以写在 JIT 块里（rel32 要够得着：只读映像要映射在 bank 附近）；只读块的出口只经查找，或做映像时在映像内链好。

**arm64**：第 15 节之后 arm64 引擎有实例共享的翻译（同一个索引、同一种键），它发出的代码经测试是地址无关的（`tests/arch/aarch64/test_position_independent.c`）。bank 头的桩里仍有跳板的绝对地址（`emit_bank_stub`，与 x86 的桩同样的问题），头是每个引擎自己的；接 AOT 来源时缺的与上面（a）到（c）相同，只是没有单元格：arm64 的块记录（偏移表、桩的 guest PC、摘要）已经跟在共享代码后面作为数据发布（第 15 节，`AArch64UnitMeta`），只读来源照样带上即可。

**arm64 在 M5 之后**（第 16 节；32-no-jit.md 的 M5）。上面三条对 arm64 现在的状态：

| 要求 | 状态 |
| --- | --- |
| 1（a）跨机器的文件身份 | **成立**：区域的新种类 `SHADOW_SHARE_CONTENT`，身份是文件的大小加 SHA-256（`ShadowContentIdentity`，构建时记下）。与 stat 身份是一个联合（种类不同就不等）。宿主经 `aarch64_shadow_mapped_content` 报告；包后来更新了，摘要不同，永远对不上 |
| 1（b）键里的 `origin` | 照旧：AOT 按确定的装载布局做，装在别处的库查不到，走 JIT |
| 2（a）块头里的绝对入口 | arm64 没有这个问题（第 15 节） |
| 2（b）bank 头的桩是代码 | **未成立**：AOT 映像的 bank 头仍由引擎在运行时写（`share_start`，跳板的绝对地址）。Linux、macOS 上头是一块可写可执行的内存、映像的代码是只读可执行的文件映射，所以能跑；iOS 上头要作为签名的代码随 app 发布，跳板地址放进数据页，没做 |
| 2（c）只读映像映射在一个框架里 | **成立**：`[头 64 KiB][映像的代码]`，代码按 `PROT_READ \| PROT_EXEC` 从文件映射（`ShadowSharedBanks.aot_bank`），同一宿主进程的所有引擎共用一份 |
| 3（a）只读的索引，先查它 | **成立**：映像自带只读的索引（`share_aot.h`），`shadow_share_adopt` 先查它、再查实例的；按区域键对上（映像的区域编号是它自己的，记在进程的记录里，`ShadowShareRecord.aot_region`） |
| 3（b）只读来源的代码不被改 | **成立**：`ShadowShareHit.fixed`；采用进 `fixed` 的 bank 记录，`link_found_locked`、`learn_locked` 不写它；映像按 `ahead_of_time` 翻译，指纹里 `ahead_of_time` 为 1；映像内同一区域的直接分支在构建时链好，其余经查找 |

## 14. 与架构无关的一层（`engine/shadow/share.{h,c}`）

实例共享翻译里与指令集无关的部分从 x86-64 引擎里提出来，两个影子引擎共用（32-no-jit.md 第 7 节第 4 步）。x86-64 的行为、翻译出的代码和统计都不变（`test_digest`、`test_position_independent`、tests/linux 的 `shadow-share-*`、`shadow-cache-*`）。

| 文件 | 内容 |
| --- | --- |
| `share.h` | 宿主给的共享银行（`ShadowSharedBanks`；`X86SharedBanks` 是它的别名，单元格的几个回调只有带单元格的引擎用）、文件身份（`ShadowFileIdentity`）、索引的布局（`ShadowShareArea`、区域键、项）、指纹（`ShadowShareFingerprint`）、引擎自己保留的部分（`ShadowShare`）、统计（`ShadowShareStats`） |
| `share.c` | 索引：attach、指纹编号、区域、查找、发布、按页反查（`shadow_share_entry_at` 带"一个翻译最多多少字节"，x86 的块与 arm64 的单元不同）、分配（`shadow_share_room`、`shadow_share_hand_out`，按引擎给的 `ShadowShareLayout`）、导出导入。不碰 guest 内存，翻译器的单元测试也链接它 |
| `share_records.c` | 引擎记下的可共享区域（映像扫描、私有文件映射、裁剪、合并、加入、内存变化时是否要退出）、`shadow_share_target`（资格 + 加入 + 指纹编号）、`shadow_share_adopt`、`shadow_share_locate`、`shadow_share_publish_entry`、fork 子引擎的继承（`shadow_share_fork`） |
| `share_cache.{h,c}` | 持久缓存的文件格式和载入、存盘（原 `x86_64_cache`）：银行的布局和单元格模板里填的空块头偏移由调用者给（`ShadowCacheBanks.layout`、`empty_cell`），没有单元格的引擎给 NULL |

指纹分两层：共同的部分是引擎（`arch`）、翻译器版本、窗口的种类和分块大小、`position_independent`、`ahead_of_time`、CPU 基线（`GuestIsaPolicy`）；其余是引擎自己的字节（x86：`X86ShareEngine`，即原来的 `immutable`、`divert`、查找表哈希、指令动作等）。整体清零后填，按字节比较。格式升到 3（`SHADOW_SHARE_FORMAT`），持久缓存的格式升到 2，旧文件不再被采用（构建身份本来也不同）。

留给只读来源（AOT）的接口：引擎经 `shadow_share_adopt`、`shadow_share_locate` 查翻译，结果（`ShadowShareHit`）给出代码在本引擎地址空间里的位置和 `fixed`（只读来源的代码不许写链接、不许学习）。来源有两个：实例的索引（JIT 和持久缓存都写进它）和 arm64 预先翻译的只读映像（第 16 节），后者在这两个函数里先查，命中时 `fixed` 为 1；调用者不变。

## 15. arm64 引擎的实例共享（`engine/shadow/aarch64.c`，"Shared translations"）

arm64 引擎（macOS、Windows ARM64）按 1 KiB 的单元翻译。它经第 14 节的一层加入实例共享：同一个索引、同样的键（区域、单元在区域里的偏移、指纹），指纹的引擎部分是 CPU 模型（MRS 读到的 ID 寄存器）和计数构建，共同部分里的窗口种类和分块大小、指令集策略就是它的窗口变体和 CPU 基线。

**什么单元共享**：不可写的可执行单元（`page_is_immutable`），整个落在一个记录的区域里（`shadow_share_target`；区域的末尾不截断单元，单元要整个在区域里）。代码不能含本进程的宿主地址：在 guest 窗口里，翻译只有 guest 地址（`mov` 的立即数）和相对分支（到 bank 头的 `B`、单元内的分支、`ADR`）；没有窗口时只在没有低窗口（`fixed_bias` 为 0、不重定向）时共享，那时 guest 地址就是宿主地址。视图（同一宿主进程的另一个引擎）只在窗口里给。`test_position_independent.c` 把 3000 个随机单元（一半是分支、字面量读、ADR/ADRP、BLR/BR/RET、SVC）在相距 512 MiB 和约 127 TiB 的三个 bank 的同一偏移各翻译一次，七种方式（无窗口、线性、4 GiB、分块 16 MiB 和 4 KiB、无窗口和线性的 `ahead_of_time`）代码、偏移表、桩表、出口逐字节相同；对照：有低窗口时两个 `fixed_bias` 的翻译 200 个里 200 个不同。所以 arm64 不需要 x86 那样的 `position_independent` 请求、`share_shift` 和 `header_entry`：翻译器的输出本来就与 bank 在哪里无关，只与单元在 bank 里的偏移有关。

**bank 的布局**：`[引擎自己的头 64 KiB][代码 ...]`，没有单元格（`ShadowShareLayout.cell_bytes` 为 0）。头是 `aarch64_build_bank_header` 的跳板桩，每个视图里由它的引擎在启动时写一次（`share_start`）。线程从实例切 128 KiB 的共享代码空间（`AArch64ThreadState.shared_space`，`share_reserve_locked`），一个单元最多 64 KiB 代码加 3.1 KiB 的记录。

**单元的记录跟在代码后面**：引擎的页记录（`AArch64ShadowPage`）要偏移表、桩的 guest PC 表、主体的长度和摘要，这些在发布时写在代码之后（16 字节对齐，`ShareMeta`），采用时拷进本引擎的页记录（`share_keep_locked`）。所以本进程没有记录的共享单元也能定位：另一个进程写的链接把线程带进去时，安全点和故障的 guest PC 经索引的页反查和这段记录算出（`share_find_pc`，统计 `shared_located`）。索引项的 `code_bytes` 是 16 位，代码超过 65535 字节的单元（极少）不发布，本引擎私有地再翻译一次（`private_unit`）。

**写进共享代码的**：直接分支只链接到同一区域的共享单元；内联点只学同一区域的共享单元；第一个目标在别的区域时放弃比较（对所有进程），是本进程自己同区域的私有代码时不动。共享代码里的链接不记 `DirectPatch`，从不撤销。从本引擎私有代码到共享单元的链接照常记录，退出共享时撤销。

**退出**：本进程已加入的区域内存变化（`aarch64_shadow_invalidate`，以及 `aarch64_shadow_copy_out` 写私有可执行区）时整体退出到下一个程序：共享单元的记录离开查找表和桶，共享 bank 的记录像本进程的 bank 一样退役（撤销到它们的链接，推进纪元；还在共享代码里的线程按纪元回到引擎之前记录不释放，`request_reentry` 催它们），此后私有翻译。arm64 的回收本来就按纪元，所以不需要 x86 的三轮等待：共享单元的键不在 bank 退役之外的地方被别人放回本进程的表（表只由本引擎写）。满了（索引或 bank）时与 x86 一样退出（`shared_full`）。

**fork 和 exec**：`aarch64_shadow_fork_space` 是 `x86_shadow_fork_space` 的对应：子引擎照抄父引擎的区域记录（`shadow_share_fork`），父进程已经退出或指纹不同时子进程不共享，直到它的下一个程序。`aarch64_shadow_reset`（execve、close）退役所有 bank 后重建共享 bank 的记录、清区域记录。宿主 fork 后 bank 没有留下的子进程（macOS 的 MAP_JIT，`aarch64_shadow_forked`）不再共享。

**统计**：`shared_adopted`、`shared_published`、`shared_exits`、`shared_bytes`、`shared_located`、`shared_full`，接在 `aarch64_shadow_format_stats` 那一行后面。

**测试**：`tests/arch/aarch64/engine_share.c`（qemu-aarch64，三种 CPU）：五个引擎各在自己的 4 GiB 线性窗口里，共享一组 bank（第一个在 bank 的地址，其余经视图：同一 memfd 再映射一次，头是各自的）。第一个进程翻译并发布 3 个单元；第二个映射同一文件的同一程序，翻译 0 个，采用 1 个，其余经第一个进程写在共享代码里的链接直接跑到；它从没记录过的单元里的宿主 PC 经索引找到（`shared_located`）。fork 子引擎（`aarch64_shadow_fork_space`）自己不登记任何映射，翻译 0 个。第一个进程把代码改成可写、改掉被调函数、再改回可执行：它退出共享（`shared_exits` 1），跑出新结果；第二个进程和 fork 子进程仍跑自己内存里的旧代码，结果不变、不退出。已经退出的进程的 fork 子进程不共享，跑它内存里的新代码。另一个文件的程序放在同一地址：自己的区域，重新翻译并发布，结果是它自己的。第一个进程 execve 后重新共享，从索引采用、不再翻译。

**macOS**：只编译过（check B、G），没有在 Mac 上跑过。`host/darwin/shadow_share.{h,c}`：bank 的代码是一个 Mach 内存对象（`mach_make_memory_entry_64`），在 `base` 只读执行映射、在别处读写映射一次给引擎写（`darwin_shared_write`、`darwin_shared_patch`，之后 `sys_icache_invalidate`），头是进程自己的内存，写一次后改成只读执行；视图用 `mach_vm_remap`（不拷贝）。所有映射以 `VM_INHERIT_SHARE` 继承。`host/darwin/fixed_native.c` 在共享没有被 `--debug shadow-share=off` 关掉且有 guest 窗口时建 bank、把实例内存里的索引交给引擎；别的进程怎样拿到同一组 bank（宿主 fork 的继承、进程内 fork 的视图）还没有接，所以今天只有本进程的下一个程序能采用。代码不是 MAP_JIT 内存：hardened runtime 下要 `com.apple.security.cs.allow-unsigned-executable-memory`，要在 Mac 上确认。快照恢复的进程应不共享（第 9 节第 6 条），macOS 上这一条也还没接。

**没有做的**：Windows ARM64 worker 没有接共享 bank（只要求能编译）；arm64 的持久缓存（`share_cache.{h,c}` 可以直接用：没有单元格的引擎给 `cells` NULL）没有接，因为没有能跑 arm64 引擎的 Linux 宿主；多个引擎同时翻译同一单元的竞争（后发布的采用先发布的）只由代码保证，测试是顺序的。

## 16. 预先翻译的只读来源（arm64，32-no-jit.md 的 M5）

一个映像（AOT image）是 arm64 引擎预先翻译的单元的集合：开发者用录制的 profile（哪些文件的哪些单元跑过）和基础镜像的文件在构建机上做，随 runtime 只读发布（iOS 上是 app 包里签名的文件）。它是实例共享翻译的第二个来源，只读，查找时排在实例的索引前面。没有映像时什么都不变：翻译器的输出逐字节不变（`test_digest`），引擎只在 `ShadowSharedBanks.aot` 非空时多查一次。

代码：`engine/shadow/share_aot.{h,c}`（与架构无关：文件格式、打开和校验、查找、写映像、profile 的文本格式）、`engine/shadow/aarch64_aot.{h,c}`（arm64：单元在 bank 里的布局 `AArch64UnitMeta`、指纹、翻译器摘要、构建）、`engine/shadow/share_records.c`（内容身份的区域、先查映像）、`engine/shadow/aarch64.c`（"Shared translations" 的 "Made ahead of time" 一段）、`tools/aot_build.{c,sh}`（构建工具）。

**键**：与实例的索引同一个键，只是区域的身份是内容：

| 部分 | 内容 |
| --- | --- |
| 文件身份 | `SHADOW_SHARE_CONTENT`：文件的大小和 SHA-256（`ShadowContentIdentity`），构建时记下；与 stat 身份（`SHADOW_SHARE_FILE`、`SHADOW_SHARE_IMAGE`）是同一个联合，种类不同就不等。宿主经 `aarch64_shadow_mapped_content` 报告（有内容索引的宿主：imagefs、app 包里的基础镜像）。包后来更新了，摘要不同，什么都对不上，走 JIT |
| 映射偏移 | 区域的 `origin`、`start`、`end`（第 9 节第 1 条、第 10 节） |
| 窗口变体、CPU 基线 | 指纹的 `window`、`window_shift`（只有分块窗口的算数）、`isa`，引擎部分的 CPU 模型 |
| 翻译器 | 指纹的 `version` 和 `ahead_of_time`（映像里为 1）；另外映像头里有**翻译器摘要**：这个构建的翻译器对一组固定单元在四种窗口下的 `ahead_of_time` 输出（代码、偏移、桩、出口）的 SHA-256（`aarch64_aot_translator`）。引擎只接受摘要与自己相同的映像（`aarch64_aot_accepts`），所以映像只与做它的那个构建配套，不靠手工维护版本号 |

**文件**（`share_aot.h`）：头（魔数、格式、架构、翻译器摘要、各部分的数目、代码的偏移和长度），指纹，区域的键，项（与实例索引同一种 `ShadowShareEntry`，按（指纹、区域、偏移）排序，代码按同一顺序排），然后在 64 KiB 的边界上是代码：bank 从头之后的部分，每个单元的代码后面跟着引擎要的记录（`AArch64UnitMeta`、偏移表、桩的 guest PC，与实例共享的单元同一种布局）。查找是二分：按键找项，按宿主 PC 找项（代码与项同序）。打开时校验每一项都在它的区域里、在代码里、按顺序。代码最多 64 MiB，都在头的 B 的范围内。

**映射**（宿主）：整个文件只读映射一次给索引（`shadow_aot_open`）；另在一处保留 `64 KiB + 代码长度`，前 64 KiB 是可写可执行的头（引擎写，与共享 bank 的头相同；内容与已有的相同时不重写），后面是映像的代码，`PROT_READ | PROT_EXEC` 从文件映射。同一宿主进程的所有引擎（视图、进程内 fork）共用这一份：代码只相对地访问头。`ShadowSharedBanks.aot`、`aot_bank` 交给引擎。

**引擎**：

- 加入区域时（`join`）同时按区域键查映像的区域编号，记在进程的记录里（`ShadowShareRecord.aot_region`）；给指纹编号时也给映像的指纹编号（`ahead_of_time` 置 1 后在映像里找，`ShadowShare.aot_fingerprint`）。fork 子引擎照抄。
- `shadow_share_adopt` 先查映像：命中时 `ShadowShareHit.fixed` 为 1，代码在 `aot_bank + entry.code`。引擎把它采用进映像 bank 的记录（`CodeBank.fixed`，也是 `shared`：不释放内存、不按稀疏回收），统计 `aot_adopted`；`translated_pages` 只数自己翻译的单元。
- 不写映像：`link_found_locked`、`learn_locked` 遇到 `fixed` 的源直接返回（映像的单元本来就没有内联点，出口经查找或构建时已链好）。共享代码不链接到映像的单元（各视图里映像可能不在同一个相对位置；它们的 `share_region` 为 0）；引擎自己的私有代码可以链接过去（写的是私有代码）。
- 按宿主 PC 定位（安全点、故障）：`shadow_share_locate` 也认映像的范围，所以经映像内部的链接到达、本引擎没有记录的单元也能找到（`share_find_pc`，`ShadowShareHit.rip`）。
- 退出共享（本进程改了已加入区域的内存）时映像 bank 的记录与共享 bank 一起退役：映像在一个区域内的链接撤销不了。下一个程序重新加入。
- 映像里没有的单元照旧：JIT 翻译，发布进实例的共享 bank（以后是线程化层）。

**profile 和构建**：`aarch64_shadow_profile` 列出引擎现在保留的、属于内容身份区域的单元（单元在第一次运行时才翻译或采用，所以就是"跑过的"），`shadow_aot_profile_format` 写成文本（`vmia-aot-profile 1`，`region SHA256 SIZE ORIGIN START END`、`unit OFFSET`），多次运行的 profile 用 cat 拼接。构建工具 `vmia-aot-build`（`sh runtime/tools/aot_build.sh OUT` 在构建机上编出，用的是同一棵树的翻译器）：`vmia-aot-build -o IMAGE -p PROFILE... [--cpu BASELINE] [--window none|linear|linear4g|chunked:SHIFT] (--root DIR | FILE...)`；按大小和 SHA-256 在根目录（或给出的文件）里找 profile 的区域的文件，按区域把文件从 `start - origin` 起的字节（文件末尾之后补零，与映射相同）逐单元按 `ahead_of_time` 翻译到它在映像里的最终偏移，把同一区域内、映像里有目标单元的直接出口链好（`aarch64_link_direct_exit`，改的是映像文件里的字节，装载时不改任何代码），写出映像。`--cpu` 的基线按"设备有基线的全部特性"取策略，与那种设备上引擎的指纹相同。

**测试**：`tests/arch/aarch64/test_aot_image.c`（任何宿主）：构建、两次构建逐字节相同、每个单元按键和按宿主 PC 找到、单元的记录和摘要、构建时的链接、改过的文件和换了位置的映射找不到区域、JIT 的指纹和别的窗口与基线找不到指纹、另一个翻译器的映像不被接受、坏的映像被拒绝、profile 的往返和拼接。`tests/arch/aarch64/engine_aot.c`（qemu-aarch64，三种 CPU）：用 JIT 跑一个程序、取 profile；去掉一个单元做映像，新实例的进程结果相同，只翻译映像里没有的那一个（它被发布进实例的 bank），其余从映像采用；经映像内链接到达的单元按宿主 PC 找到；第二个进程和 fork 子进程什么都不翻译；改代码的进程退出共享、跑新代码，别的进程照旧；整个 profile 的映像下什么都不翻译；改过的文件、另一种窗口的映像、另一个翻译器的映像都不被采用；运行之后映像的代码与文件逐字节相同。`tests/arch/run.sh` 另外编出构建工具，对一个文件跑一次，再改一个字节确认它不再匹配。

**没有做的**：

- iOS 的签名和打包：映像作为 app 包里签名的代码（`.framework` 的代码段；iOS 上只有签名的 Mach-O 页能执行，签名的独立文件不行，见 39 第 7 节）、bank 头作为签名的代码（跳板地址放数据页，第 13 节 2（b））；没有 iOS 宿主。
- 预先翻译的映像没有接到 worker：Linux AArch64 的 worker 只接了实例共享和存盘（第 17 节）；macOS worker 的共享 bank 还没给别的进程（第 15 节），映像的映射和 `--debug` 的 profile 开关都没有接到 `host/darwin`。现在的验证是引擎级的（qemu-aarch64）。
- 文件的内容身份由宿主给：imagefs 的每文件摘要还没有（30 号文档第 3.2 节），Linux、macOS 的宿主文件不报告内容身份（要读整个文件取摘要）。
- 程序映像（`SHADOW_SHARE_IMAGE`）的区域没有内容身份，映像里只有私有文件映射的区域。
- x86-64 的 AOT：需要另一个翻译器的 `ahead_of_time` 和不写代码的 bank 头，没有计划。

## 17. Linux 宿主上两种引擎的共享 bank（`host/linux/shadow_share.{h,c}`）

bank 的预留、两个视图（可写的、只读可执行的）、每个进程私有的头、启动/领取/放手、fork 和 exec 之后重新接上、给 perf 的导出、存盘文件的读和写，与客体架构无关，从 `shadow_x86_64.c` 里拿出来成了一层；`shadow_x86_64.c` 和 `shadow_aarch64.c` 各给一个 `LinuxShadowShareLayout`（bank 数、头、单元格、预先映射的长度、引擎的共享表），只留引擎自己的事。

- **AArch64 的布局**：第 15 节的：没有单元格，头是引擎启动时写的跳板桩。bank 最多 `SHADOW_SHARED_MAX_BANKS`（16）个，x86-64 仍是 8 个。
- **写共享代码**经可写的视图（`linux_shadow_share_writable`）；写完在**执行**的那个地址上做指令缓存维护，不是在写的地址上。
- **位置**：先 `MM_ARENA_END` 起；39 位地址空间的内核上那里不存在（`ENOMEM`），才由内核选地方。别的失败不退到别处，否则可能落进 guest 的地址。
- **每个宿主进程只启动一次**（`linux_shadow_share_start`）：AArch64 的进程 exec 一个 ARM 程序会换到 IR JIT，再 exec 回 AArch64 时引擎又 `init` 一次，而关掉的空间被重新打开，不再写头。那时若重新映射头，跳板就成了全零，第一次离开共享代码就是 SIGILL（检查 L 的 `arm32-exec`）。x86-64 的 worker 不换回 shadow 引擎，走不到这里，同一处判断也管它。
- **存盘**（30-persistent-translations.md）：broker 每个实例收两个文件：shadow 引擎的（`LINUX_BROKER_CACHE_SHADOW`，本机架构的客体，不论 x86-64 还是 AArch64）和 IR JIT 的（`LINUX_BROKER_CACHE_CROSS`，别的架构的客体）。文件名的哈希里有 worker 这次构建的身份，x86-64 和 AArch64 的 worker 是两个文件，不会相互读到；同一份文件里的单元各带自己的指纹。
- **Darwin 客体**（48-personality.md 第 8 节）与 Linux 客体在同一个引擎里，系统调用号在 x16 而不是 x8，指针认证总由软件做；两者的指纹不同，不互相采用。

**保留的翻译直接从文件运行（两种引擎）。** 缓存文件（30-persistent-translations.md）里各银行的代码按页对齐，执行映射直接私有只读地映射它，同一个程序的所有实例用宿主页缓存里的同一份，memfd 里没有这一段。AArch64 引擎不再改这些代码。x86-64 引擎会改（把跳转接到目标块、学习间接跳转的目标），改之前在实例的锁字下调用 `ShadowSharedBanks.own_code`：把那 16 KB 复制进 memfd，在原地址映射成 memfd 的，从此是这个实例自己的。每个进程记着自己有哪些块从 memfd 运行；别的进程仍运行文件里的那份，翻译相同，只是少几处接好的跳转，等它自己要改那一块时换过来。保存时先把别的进程改过的块映射过来，写进新文件的是执行映射里的内容。改过的块多了，单凭这一点就重写文件（30-persistent-translations.md 第 4.1 节），否则之后每个实例都要再改一遍、再各占一份。

**从快照恢复的实例。** 银行在快照的内存映射好之后才建，所以不会占快照要的地址。快照文件就是这些代码的来源：只读可执行的私有区域以（快照文件的身份，地址）为键，和映射一个文件的代码一样。条件是单进程的本地快照、不是按需读取的，并且文件写完已超过文件系统的时间粒度。缓存以快照文件为名，由实例的第一个进程结束时写，所以一个新模板的第一个实例仍要自己翻译，它结束之后起的实例才用得上：发布模板时先恢复一次、跑一遍常用的操作再结束。恢复的实例里 fork 出的进程共享；经 zygote 起的新程序不共享，因为 zygote 在银行之前就 fork 了。

**自己的银行要够得着共享银行。** 直接跳转改成 `jmp rel32` 才不再回引擎，所以进程自己的代码（JIT 的，或不共享的）所在的银行要在共享银行 ±2 GiB 以内。`allocate_bank` 先试 guest 代码附近（RIP 相对操作数保持 disp32），那里不行就放在共享银行后面，最后才是任意地址。原来第二步没有，银行会落到 worker 映像附近，自己的代码每次直接调用共享代码都回一次引擎（约 160 ns）。`vmia run` 也有这个问题；恢复的 Node 最明显，因为 V8 重映射的内置代码在恢复后也共享：预热好的转译每次约 400 ms，改后约 100 ms，和拍快照之前一样。

检查：`shadow-share-reach`、`shadow-cache-warm-forks`、`shadow-snapshot-mappable-cache`。AArch64 宿主上从快照恢复的共享没有做。
