# 阶段 5：统一执行引擎和 worker

目的：影子翻译引擎的骨架只写一次；三个 worker 合并成一个；Windows 获得信号投递。原地执行已决定退役（[01-engines.md](01-engines.md)），guest 代码一律经翻译引擎执行。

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

### execve 复位

execve 时引擎一次丢掉旧程序的全部翻译（`x86_shadow_reset_all`），不逐块淘汰，也不写旧程序留下的页：在宿主 fork 出来的子进程里，写一页就要复制一页。Windows 在装入新程序之前调用它，Linux 在 `linux_memory_reset` 之前经 `LinuxEngine.exec` 调用，所以随后的内存复位在引擎里什么也找不到（以前 Linux 不复位，由内存复位逐块淘汰：写块头、撤销链接、清表项，posix_spawn 的约 20% 花在这上面，见 perf-process.md）。

- **查找表的空项是 0。** 表项存块头相对表地址的距离；表地址处是一个空块头（键 `X86_TABLE_EMPTY_KEY`），表项从它之后 `X86_TABLE_ENTRIES` 字节开始（`arch/x86_64/shadow_abi.h`）。于是空表就是全零的页，翻译代码的探测多一条 `lea`（不碰 RFLAGS）。
- **引擎的表在宿主给的内存里**（`X86ShadowHost.allocate_tables`）：查找表（1 MiB）和块的哈希桶（最多 2 MiB）。`clear_tables` 不写就把它们清零：Linux 用 `MADV_DONTNEED`（私有匿名页），Windows 先 decommit 再 commit。启动时也不再写满整张表。
- **块的哈希桶按块数增长**（`grow_buckets_locked`）。查找表（2^16 个下标 × 2 路 × 8 字节，1 MiB）的大小编进了翻译代码，固定不变；块的哈希桶只在表没命中时查，不在热路径上。宿主照旧给出最多 2^18 个桶（2 MiB）的零内存，引擎先用 2^12 个，块数超过桶数时翻倍，只有用到的桶所在的页被写过。以前桶数固定为 2^18：斐波那契哈希把几千个块均匀撒到每一页，python 这样的程序也让 2 MiB 全部驻留。翻倍在锁内原地进行：取乘积高位作下标，多一位就把桶 i 拆成 2i 和 2i + 1，从最后一个桶往前拆，落点要么是新桶，要么是已经拆过的桶。不需要新数组，也就没有要等纪元回收的旧数组。无锁查找（`find_block_unlocked`）同时进行：链表按插入从新到旧排，拆开的两半保持这个顺序，所以任何时刻的任何链接（包括读者手里的旧链接）都指向更早插入的块或空，链总会走完；读者最多找不到块，转去加锁的路径，与块刚发布时一样。测试：`tests/linux/jit.c` 的 `grow`（20 万个块，三个线程在翻倍期间经同一调用点随机调用）。实测（本容器，冷缓存，4 个 python3 实例）：每进程 PSS 少 1.9 MB（18.2 → 16.3 MB）；冷启动交替各跑 20–40 次，python（import 十个模块，约 2.7 万个块，翻倍 3 次）三轮中位数之比 0.94、0.99、1.01，最小值相同；node 0.98–1.01；`jit grow`（20 万个块，翻倍 6 次）0.99。
- **银行整块归还**（`release_code`：Linux `munmap` 两个视图并关掉 memfd，Windows `UnmapViewOfFile`），新程序在自己的代码附近重新开银行。两个宿主的银行表都复用释放了的槽，所以 execve 再多也用不完。
- 块和链接的记录仍逐条 `free`：它们是堆上的小块，程序越大越多，fork+exec 的测试程序只有几百个。

结果见 perf-process.md"What was changed"第 4 条。

### AOT 退役

x86-64 只剩一个引擎：影子引擎，guest 第一次到达一个基本块时翻译它。AOT 模式（装入时整镜像预翻译）和它的磁盘缓存一并退役，**不留任何持久缓存**；接替它的持久影子缓存设计（[17-persistent-shadow.md](17-persistent-shadow.md)）搁置备案，不实施。依据是那份设计第 0 节的测量（`tests/perf/results/f457797-linux-x86_64.md`）：

- AOT 热启动只在单个大程序上占优（`start.python` 5.07× 对 6.23×），小程序和多进程负载上更慢（`start.dynamic-glibc` 6.32× 对 3.69×，`app.git` 4.99× 对 2.75×）：每次装入都对整镜像取 SHA-256、复制并比较全部代码；
- 整镜像翻译的块是实际执行的 10–30 倍（`start.dynamic-glibc` 88 226 对 2 493）；
- 稳态相同：同一个翻译器、同样的代码（`cpu.*` 在噪声以内）；
- AOT 带来缓存格式和重定位、后台翻译线程、进程退出后脱离实例的副本、两种模式、入口点发现，以及缓存投毒的风险（条目由 worker 写，别的运行会执行它）。

**删除了什么**（最后一个带 AOT 的树是 `72c9a9d`）：

- 整镜像预翻译、镜像的登记和按需取块（`engine/shadow/x86_64_image.c`、`X86Image`）、`aot` 和 `aot-wait` 两种模式（`X86ShadowMode`），以及为镜像保留的银行（`X86_RUNTIME_BANKS`）；
- 磁盘缓存和它的格式、键（镜像内容的 SHA-256、`image_key`、`guest_isa_policy_hash`）、翻译器的构建标识（`X86_TRANSLATOR_BUILD`，`sources.txt` 的 `identity` 行和 `tools/sources.sh` 的 `runtime_identity`）和版本号（`X86_TRANSLATOR_VERSION`）；
- 只有 AOT 用的 `ContentCache` 各层：`core/content_cache.h`、`host/posix/content_cache.*`、`windows/content_cache.*`，Windows 启动器的缓存目录、`vmiaContentCache` 能力和 ACE，worker 选项里的缓存句柄（`HANDLE_CACHE`，选项格式升为 `VMIAWOP9`），`ELFRUN_CACHE_DIR`；
- 后台翻译（`X86ShadowHost.start_thread`、作业队列）、进程结束时的 `x86_shadow_finish_images` 和 Linux 上脱离实例的副本（`run_apart`）；
- 入口点发现：`GuestCodeImage`、`guest_code_image`、`kernel_program_code_images`、`guest_vdso_code_image`、符号表和 `.eh_frame_hdr` 的扫描（`elf_function_addresses`、`elf_mapped_code`）、`ExecHooks.image_mapped` 和 `MmSource.file`；
- 位置无关的翻译：`X86TranslateRequest.relocations`、`far_rip_relative`、`X86Relocation`、`X86TranslateResult.guest_relative`；
- Windows fork 快照的 `PART_IMAGES`（父子是同一个构建，快照格式不对外）；
- 测试：`tests/linux/run.sh` 的 aot 部分、`tools/wine_smoke.sh` 的第二遍和缓存检查、`tests/perf` 的 AOT 配置（基线里的 `vmia-aot-*` 行一并删去）。

**留下了什么**，都是影子引擎自己要的：指令策略表（`arch/x86_64/insn_policy.c`）、CPU 模型和指令集策略（`abi/cpu_model.h`、`abi/isa_policy.h`）、W^X 的双视图银行、写监视、共享可执行代码的失效、安全点和回收、快照。远处的 RIP 相对操作数照旧经寄存器改写（`emit_far_rip_rel`）：Windows 的银行总在 guest 代码 ±2 GiB 之外，这是运行时的路径，不是位置无关翻译的一部分。设整个通用寄存器的加载（`mov r, [rip+X]`、`movzx`/`movsx`）用目的寄存器本身作地址，它的 guest 值先像临时寄存器那样存起来（`emit_scratch_save`：红区下方，`frames_on_stack` 时 RSP 先降过去）并给访存登记修复记录，所以故障在指令边界上（`tests/linux/window_fault.c` 的 `load_rip`）；比不登记多一次存，加载本身就设了目的寄存器，不用取回。SHA-256（`core/util/sha256.c`）留给 imagefs 的快照身份、macOS 和 Windows ARM64 的按页摘要。快照从来不含翻译（`core/snapshot/snapshot.h`），格式不变，黄金快照照样恢复（检查 R）。

**兼容**：`ELFRUN_ENGINE` 和 `elfrun run --engine` 接受 `shadow`；`aot`、`aot-wait` 打印一行警告后照样用影子引擎运行，旧脚本不必改；其他名字报错（Linux worker 退出码 125）。Windows x64 worker 不再收到这个选项，由启动器处理。

下面标为 AOT 的各段是退役前的记录，留作历史。

> **进度（AOT，已退役）。** AOT 引擎不是第三份实现，而是影子引擎的预翻译模式，翻译器和代码银行完全共用：
>
> - **整镜像预翻译**（`engine/shadow/x86_64_image.c`，`x86_shadow_translate_image`）：输入是 `core/guest.h` 的 `GuestCodeImage`（镜像的代码范围加入口点：ELF 入口、符号表和动态符号表里的函数、`.eh_frame_hdr`（`PT_GNU_EH_FRAME`）二分表里每个 FDE 的起点，后者覆盖 static 函数、ld.so 和 IFUNC 的各个变体）。从入口沿直接分支和调用返回地址递归下降，翻译进镜像自己的代码银行，结束后把镜像内的直接分支全部链接。只经指针可达而又没有 FDE 的代码和运行期生成的代码在第一次跳到时翻译，任何 guest 指令都不会未经翻译就执行。
> - **每个映射的镜像都做**：不只是启动时的程序和解释器，ld.so 之后 `mmap` 的库、`dlopen` 的库和 vDSO 都是镜像。检测在 core，与宿主无关：`core/mm/mm.c` 的 `mm_map` 对每个私有、可执行的文件映射调用 `elf_mapped_code`（`core/task/elf.c`，经 `ElfReader` 读文件，找出偏移对上的 `PF_X` 段，算出入口），再交给 `ExecHooks.image_mapped`（`core/task/exec_hooks.h`，`image_machine` 选架构）。`MmSource.file` 是映射的 guest fd 资源，worker 只需把它填上。这个钩子在 mm 写锁和内核锁下被调用，所以引擎只把镜像记进队列（只取引擎自己的锁）；映射它的线程从系统调用回到翻译代码时（`x86_shadow_continue`，`x86_shadow_translate_mapped`）才翻译或载入，此时不持有任何内核锁。翻译在镜像代码的私有副本上进行（副本在锁内取），写进引擎还不知道的私有银行；安装时才再取锁，确认 guest 内存仍与副本相同（同一权限的区域覆盖每段、内容相同），然后收养银行并登记镜像。所以大库翻译或载入时不阻塞其他线程。镜像银行占用银行表，最后 `X86_RUNTIME_BANKS` 个留给运行时翻译。引擎在提前翻译模式（`X86ShadowHost.mode` 为 `X86_SHADOW_AHEAD_OF_TIME`）下注册这个钩子；worker 只需在文件映射的 `MmSource` 里填上 `file`，Linux 和 Windows x64 worker 都已填上。Windows 的装载器把一个库的整段 `MAP_PRIVATE` 映射一次装成整个镜像（`windows/image.c` 的 `map_library`，之后各段的 `MAP_FIXED` 映射已经在那里），不经 `mm_map`，所以它自己用 `guest_code_image` 算出镜像，同样经 `exec_image_mapped` 交给引擎；排队、翻译、缓存和安装只有引擎里的一份。为此 Windows 装载器还接受了 glibc 的 ld.so 的映射方式：忽略 Linux 也忽略的 `MAP_DENYWRITE`、`MAP_EXECUTABLE`，数据段的文件映射只到文件字节的末页（其余是匿名的 bss 映射），库的 `PT_INTERP` 不影响装载（glibc 的 `libc.so.6` 有一个，`elf_plan_library` 以前拒绝它）。vDSO 的镜像两边都由 `guest_vdso_code_image`（`core/task/vdso.c`）给出。缓存只有一条路径、一种键：`x86_shadow_translate_image` 经 `ContentCache`（种类 `X86_SHADOW_CACHE_KIND`）存取，键由引擎算，宿主只存字节。
> - **镜像块按需登记**：`X86Image`（`engine/shadow/x86_64_internal.h`）是银行加按 guest RIP 排序的块记录和链接记录，记录就是缓存条目里的那些（条目被映射时直接用视图里的，不复制）。引擎查块时先查哈希，再在活的镜像里二分查找，找到才建 `X86Block`；`find_instruction` 也按银行地址找。所以安装一个镜像的开销与其大小无关，私有元数据只与实际执行的块数成正比（python 3.12 从 4.8 MB 降到 0.6 MB）。guest 内存变化碰到镜像时，镜像整体作废：撤销指向变化区域的内部链接，清空该区域内块的块头键，以后不再从它取块。`execve` 时释放（`X86Image.release`：自建的记录数组，或缓存视图的句柄）。
> - **磁盘缓存**：键是 SHA-256（`core/util/sha256.c`，x86-64 宿主有 SHA 扩展时用 SHA-NI，16 MB 约 11 ms，软件实现约 136 ms），覆盖翻译器版本（`X86_TRANSLATOR_VERSION`）、镜像格式、翻译器的构建标识（`X86_TRANSLATOR_BUILD`：构建时对 `arch/x86_64`、`engine/shadow`、`abi` 下全部 `.c`、`.h`、`.S` 的路径和内容取 SHA-256 的前 64 位，由 `sources.txt` 的 `identity` 行经 `tools/sources.sh` 的 `runtime_cflags` 定义；改了生成的代码或银行布局而忘了升版本号时，别的构建写下的条目也只是未命中，条目头部同样记下并校验它）、指令策略（含执行的指令集，见"guest 的指令集"）、入口点、镜像代码区相对镜像起点的位置、权限和内容，不含镜像的地址：条目与位置无关，装入时按重定位表修正（下文"冷启动和位置无关的条目"），同一个库在任何地址都命中同一条目。每个银行开头有一组跳板桩（`X86_STUB_*`），块经桩到达跳板。库的内容一变，键就变，旧条目不再命中。宿主只提供按种类和键存取字节块（`X86ShadowHost.cache`，core 的接口 `ContentCache`，`core/content_cache.h`；种类名 `X86_SHADOW_CACHE_KIND` 由引擎定；POSIX 的实现是 `host/posix/content_cache.c`，Windows 的是 `windows/content_cache.c`）。载入时完整校验头部和记录（格式、键、记录摘要、块按 RIP 严格递增、每个块在镜像代码内、每个补丁的边界），不哈希代码本身：条目只由本引擎整体写进用户自己的缓存、以新名字替换，而每次启动都哈希大库的全部代码比条目省下的还多（镜像格式第 4 版）。
> - **指令策略**（`arch/x86_64/insn_policy.c`）：CPUID、RDTSC、RDTSCP、RDRAND、RDSEED 各自放行、模拟或禁止（SIGILL）。翻译器在这类指令处结束块，经 `x86_64_shadow_trap_trampoline` 交给引擎，此时全部 guest 寄存器都在 `X86ThreadState` 里。影子模式和 AOT 模式都执行同一张表。
> - **快照的安全点**：系统调用、陷入、间接分支未命中三处入口都已把全部 guest 寄存器存进 `X86ThreadState`，引擎持有线程状态；快照在这些点停住线程，由 core 序列化内存映射和 fd 表（尚未实现）。
> - **kick**（`engine/shadow/x86_64.h`）：别的线程调用 `x86_shadow_request_safe_point` 后打断目标线程，宿主把被打断的寄存器交给 `x86_shadow_steer`（与宿主无关）：在块入口立即停下，块中间用 TF 单步到下一个块入口，调度器回到翻译代码之前在 `L_x86_restore_and_go` 检查请求。停下时全部 guest 寄存器在 `X86ThreadState` 里，引擎调用 `X86ShadowHost.safe_point`。翻译代码里的故障走同一条路（`x86_shadow_catch_fault`），引擎重新翻译该块找出出错的 guest 指令。Linux 的宿主部分是一个实时信号（`linux/thread.c`），Windows 可以用挂起线程、改写上下文实现同一组调用。guest 布局由 core 的规则固定（`core/mm/mm.h`，04-kernel.md 4e），每次运行、每个宿主都相同，这既是缓存命中的前提，也是快照和重放的前提。
> - **附着之后的踢**：线程附着到引擎（`LinuxEngine.attach`，Linux 上 `shadow_attach`）以后，`linux_thread_current` 和 `engine_state` 就有了，踢的处理函数会把它交给引擎；但状态要到 `x86_shadow_thread_init`（启动，或恢复时 `x86_shadow_thread_restore`）才有 `engine`，`x86_shadow_thread_init` 还会先把整个状态清零一下。这之间来的踢以前让 `x86_shadow_steer` 读空指针：处理函数屏蔽了全部信号，SIGSEGV 由内核强制送达，worker 不经任何处理函数就以 SIGSEGV 结束，没有核心转储（Landlock 不让它写），也没有一行输出。恢复带终端的快照时最常见：`kernel_pty_console_attached` 发给 guest 的 SIGWINCH 变成一次踢，偶尔正好落在 `run_on_dispatch_stack` 的 attach 和 restore 之间（check H 的 `vmia restore` 页面快照，忙的机器上约 1/1500，2026-12 查明）。现在没有 `engine` 的状态不在翻译代码里，`x86_shadow_steer`、`x86_shadow_catch_fault`、`x86_shadow_catch_syscall` 对它什么也不做；踢不会丢：`LinuxGuestThread.interrupted` 还在，`shadow_start` 和 `shadow_resume` 进入 guest 前据此请求安全点。aarch64 引擎的 `shadow_interrupted` 本来就先看 `st->space`。检查：`--debug attach-kick`（`worker/linux_x86_64.c`，只为测试）在每个线程 attach 之后立刻踢它一次，修之前每次都以 SIGSEGV 结束；check L 的 `shadow-attach-kick-smoke`（新程序、线程、fork）和 `shadow-snapshot-counter-attach-kick`（恢复）。macOS 的宿主走同一个 `x86_shadow_steer`（`host/darwin/shadow_x86_64.c`），没有在那里跑过。Windows 的宿主不用它：踢只置请求，由分流线程暂停目标线程、拆掉它所在块的链接（`x86_shadow_divert_threads`，`host/win32/shadow_x86_64.c` 第 628 行附近的说明：单步异常的帧会写在 guest 的 RSP 以下），从不置 TF。
> - **迟到的踢**：x86-64 的踢有两个标记：线程的 `interrupted`（置位期间，它在宿主上的每个等待都立即返回 EINTR）和引擎的 `safe_point` 请求；安全点把两个都清掉。`shadow_kick` 先置前者再提请求，但随后调用的 `linux_thread_kick` 又置一次 `interrupted`。目标线程若在提请求和这第二次置位之间恰好到了安全点，留下的就是 `interrupted` 为 1 而没有请求：没有信号可投递，也没有谁再清它。此后它的无限期 futex 等待每次立即 EINTR，没有处理函数运行，于是原样重启同一条调用，占满一个 CPU，字已经变了也看不到，永不返回。现在标记只在提请求之前置一次，之后只发信号（`linux_thread_send_kick`）；别的引擎没有单独的请求，仍用 `linux_thread_kick`。`--debug kick-gap=USEC` 在提请求和发信号之间等一会儿，把这个窗口撑开；检查 L 的 `shadow-kick-wait-kick-gap=500`（`tests/linux/kick_wait.c`）在旧的顺序下第一轮就停住。外部套件里 `ProcTask.ProcRootNeverListsZeroTID` 的偶发超时就是它：现场的主线程停在 libc `fork()` 里读写锁的 futex 等待上，`interrupted` 为 1、请求为 0、没有待决信号。
> - **单步时的 PUSHF**：块中间用 TF 单步到块入口时，宿主的 TF 是引擎的，guest 自己的 TF（`guest_tf`）在翻译代码里从不打开。但 64 位代码的 `PUSHF` 在翻译代码里就是 CPU 的 `PUSHFQ`（32 位代码经线程状态里的一个槽，`shadow_emit.c` 的 `X86_COMPAT_PUSHF`），这一步压进去的映像带着引擎的 TF；之后取回它的 `POPF` 被当作 guest 打开单步（`X86_SYSTEM_POPF`），guest 在下一条指令后收到一个它没要过的 `SIGTRAP`。Wine 的系统调用分派器返回时正是这样恢复上下文的 EFlags（`ntdll.so` 的 `__wine_syscall_dispatcher`：`push %r11; popf; push %rcx; ret`，R11 是上下文里存的 EFlags），所以 Bambu Connect 偶尔死于 `Unhandled exception 0x80000004`（`EXCEPTION_SINGLE_STEP`），地址总是 `ntdll.so` 里 `popf` 之后的 `ret`。现在 `x86_shadow_steer` 记下每一步要执行的指令的宿主 PC（`X86ThreadState.step_pc`），下一次陷阱时若那是一条 `PUSHF`（前缀之后是 `9C`）且 RIP 正好在它之后，就把 RSP 处映像的第 8 位清掉（8 字节或带 `66` 的 2 字节，TF 都在前两个字节里）；RIP 不在它之后说明它出了故障没有执行，映像不动。检查：check L 的 `shadow-pushf_steer`（`tests/linux/pushf_steer.c`：一个线程跑长串 `PUSHFQ`/`POPFQ`，另一个线程不停地 `tgkill` 它；原生和修好的 worker 通过，修之前每次都以 `SIGTRAP` 结束）。32 位代码那条路只是推理过，没有测试；其他把宿主 RFLAGS 交给 guest 的地方（跳床的 `pushfq`、`SYSCALL` 的 R11）在 TF 已被 `x86_shadow_steer` 清掉之后才执行（单步一离开代码库就清 TF）。macOS 的宿主走同一个 `x86_shadow_steer`，只编译过。Windows 没有这个问题：它的引擎从不为安全点置 TF（踢经分流线程，`x86_shadow_divert_threads`），向量化异常处理遇到 `EXCEPTION_SINGLE_STEP` 只清掉 TF 继续（`host/win32/shadow_x86_64.c` 的 `shadow_exception`），所以翻译代码里的 `PUSHFQ` 压不进引擎的 TF。
> - **陷阱在哪里**（`--debug shadow-trap-sites=SECONDS`，`engine/shadow/x86_64.c` 的「Trap sites」一节）：按（guest RIP，种类，操作）给引擎代为执行的每一次陷阱计数，种类是陷阱的类别（`insn_policy.h`：CPUID、RDTSC 一类的策略指令，`X86_TRAP_SYSTEM` 的各个系统指令，基线之外的指令，过期代码），另记四种不是陷阱的引擎介入：踢停在的安全点（`safe-point`）、写监视页的写（`write-watch`，地址是被写的页）、交给客体的故障（`fault:SIGn`），以及翻译代码为找下一个块回到引擎（`exit:direct` 是还没链上或不能链的直接跳转，`exit:learning` 是学习目标的跳转，`exit:indirect` 是查表未中的间接跳转和返回；地址是要找的那个块的 guest RIP）。表有 `X86_TRAP_SITES`（65536）个槽，线程不加锁地填（键用比较交换只写一次，计数只增），信号处理函数里也能记；放不下的只计总数（`found no room`）。进程结束时（`exit_group`；带 `shadow-stats` 时随统计一起）、以及每 SECONDS 秒（0 表示只在结束时）把最多的 40 处打到 stderr，每处带那里的 8 个 guest 字节，行首是宿主进程号（`X86ShadowHost.report_id`），每行一次写出，实例里的进程共用 stderr 也不会混行。同一行里还有 `kicks`、`kick_steps`（为踢单步的总步数）和 `kick_stops_at_once`（踢时正好在块入口、不用单步的次数），这三个计数也进了 `shadow-stats`；以及 `shadow-stats` 里的 `lookups`、`indirect_misses`、`shared_exits`、`blocks`、`watch_faults`、`invalidations`、`translation_waits`，被杀掉的进程不经 `exit_group`，打不出 `shadow-stats`，按时的报告就是它们仅有的计数。行里另有 `shared_adopted`、`shared_published` 和 `translate_ms`（`translate_locked` 在锁外调翻译器所花的宿主时间，也进了 `shadow-stats`）：Bambu Connect 的一个 Chrome 进程启动的前 40 秒翻译约 45 万个块，约 1 s，每块约 2 µs。Windows 和 macOS 的 worker 也接受这个开关（它登记在引擎的 `x86_shadow_debug_options` 里）并计数，但不按时打印：Windows 只在 `shadow-stats` 的统计里一起打印，进程号一栏是 0（它不设 `report_id`），macOS 不打印；这两处只编译过。用它在 Bambu Connect 上找到了下面的段寄存器读。
> - **段寄存器的读**：64 位代码里 `MOV r/m, CS`、`MOV r/m, SS`（`8C /1`、`8C /2`）原来是系统指令（`X86_SYSTEM_SEGMENT`），每次都经陷阱由引擎的 `segment()` 执行。64 位代码的 CS 只能是 `__USER_CS`（0x33），SS 只能是 `__USER_DS`（0x2b：`MOV SS`、`POP SS` 只收它，`load_segment`；sigreturn 和 ptrace 都不改它），所以翻译器（`shadow_emit.c` 的 `lower_segment_read`，在翻译循环里像 32 位代码的降级一样替换 `raw`/`d`）把它换成常量的移动：寄存器目的按操作数大小写 `MOV r, imm`（16 位保留寄存器其余位，32、64 位清零高位，与 CPU 一致）；内存目的不论操作数大小都只写 16 位，换成 `66 C7 /0 iw`，保留 guest 的前缀、REX（去掉 W）、ModRM 的寻址和 SIB/位移，于是 RIP 相对、FS/GS 覆盖和窗口模式都照普通指令处理，访存故障也在原指令处、带原地址。带 `LOCK`（#UD）、`F2`、`F3` 的仍交给引擎；ES、DS、FS、GS 的读不是常量（`MOV DS` 等能改），仍走陷阱；32 位代码不变（它的系统指令在降级之前就交给引擎）。来由：Wine 的 `__wine_syscall_dispatcher` 在每次 NT 系统调用时把 CS、SS 存进上下文帧（`mov %cs,0x78(%rcx)`、`mov %ss,0x90(%rcx)`），AMD 构建机上 Bambu Connect 的两个 Wine 进程 90 秒里分别有约 306 万、206 万次陷阱，94% 是这两处。检查：check L 的 `segment_read-native`、`shadow-segment_read`、`shadow-segment_read-window`（`tests/linux/segment_read.c`：各种操作数大小写寄存器和内存，RIP 相对、SIB、FS 覆盖，写未映射地址的 `SIGSEGV` 的 RIP 和地址，以原生为准）和 `shadow-segment_read-traps`（带 `shadow-stats` 跑 1000 次循环，断言 `traps=0`；改之前是 2000）。`segment_read bench N` 每次循环存一次 CS、一次 SS：容器里（Intel Xeon @ 2.30GHz，4 vCPU，交替运行）原生 0.51 ns，改前 271.8 ns（533 倍），改后 0.26 ns（0.5 倍：原生的 `MOV m16, Sreg` 是微码，比存一个立即数慢）；AMD 构建机（AMD EPYC 9754，空闲，交替 3 轮）原生 0.65 ns，改前 581 ns（894 倍，一次陷阱约 290 ns），改后 0.33 ns（0.5 倍）。去掉这些陷阱本身没有让 Bambu Connect 的欢迎页出现：按每次 290 ns 算，它们只占那两个进程 CPU 时间的 1% 到 2%。
> - **预填的共享块**：实例里的进程共享翻译（共享银行，30-persistent-translations.md 第 10 节）；一个进程在一个区域里采用了 32 个块以后，那个区域的其余块一次写进它的查找表（`share_prefill_entry_locked`），但不留块记录。翻译代码里还没链上的直接跳转和内联目标的学习都经 `continue_learning` 先做无锁查找（`continue_unlocked`），表里有就在 `link_if_free` 里链接，而它要的是记录（`find_block`）：没有记录就不链，线程照样继续，下次经过又回到引擎，再无锁地找到它，从来不走会采用并留下记录的有锁查找。于是一个被别的进程启动的程序（shell 起的命令，Wine 的每个进程，Chrome 的 renderer），调用另一个已被别的进程翻译过的区域里的函数，每次都回到引擎。现在 `link_if_free` 遇到没有记录的共享块时返回 1，`continue_learning` 改走有锁的路：`translate_locked` 采用它（`share_adopt_locked`），留下记录，链上跳转，只此一次。用 `--debug shadow-trap-sites` 看到的：AMD 构建机上 Bambu Connect 最忙的进程（renderer 一类）40 秒里对 libc 的几个函数各回到引擎数十万到一百多万次（`exit:learning:shared`、`exit:direct:shared`），而这些站点都不是 `share_quiet` 的。检查：check L 的 `shared_link-native`、`shadow-shared_link`（`tests/linux/shared_link.c`：程序先跑一遍 64 个分支块和 `f`，再 exec 自己，在新进程里先采用够 32 个块触发预填，再经指针和直接调用各调 100 万次 `f`；断言 `--debug shadow-trap-sites=0` 的报告里没有哪处回到引擎达到 100 万次）。交替运行，容器（Intel Xeon @ 2.30GHz，4 vCPU）：原生每次间接调用 1.00 ns、直接调用 0.48 ns；改前 90.4 ns、91.1 ns（90 倍、190 倍）；改后 1.72 ns、1.23 ns（1.7 倍、2.6 倍）。`plt.c`（glibc 动态程序经 PLT 调 `strlen`，由 `sh -c` 连续启动三次）：原生 1.37 ns，改前 93.6 ns，改后 3.5 ns，`--debug shadow-no-share` 2.9 ns。
>
> Linux 上两个引擎（`ELFRUN_ENGINE=shadow|aot|aot-wait`，默认 aot）跑同一组测试（`tests/linux/run.sh`），另有缓存命中、策略模拟和禁止的测试，以及 `dlopen` 的库（`tests/linux/dlopen.c`）：映射时提前翻译（它的代码范围里没有一个块在运行时翻译，包括只经函数指针到达的 static 函数）、第二次运行从缓存载入、库内容改变后重新翻译并得到新结果。启动时间（毫秒，中位数，4 核机器负载约 15，噪声大；冷：缓存清空）：
>
> | 程序 | shadow | 之前 aot 冷 / 热 | 之后 aot 冷 / 热 |
> | --- | --- | --- | --- |
> | 动态 glibc hello | 6 | 21 / 12 | 76 / 12 |
> | 动态 musl hello（Alpine） | 5 | 57 / 25 | 41 / 6 |
> | python3 `-c pass`（Alpine） | 64–104 | 167 / 178 | 242 / 49 |
>
> 之前的 aot 只提前翻译程序和解释器，库（libc、libpython）在运行时逐块翻译，每次启动都重新翻译。之后只有冷启动多付整库的翻译（glibc 的 libc 8.8 万块），热启动的运行时翻译块数从 1926 / 26741 降到 115 / 1821。稳态（calls.c、qsort 回调）在噪声之内没有差别。Windows 的 x64 影子构建用同一份引擎，两种模式、缓存和指令策略都已接上（下一段）；Windows 原来的模式 (i)（构建期 profile 改写）已随原地执行退役删除。
>
> **进度（AOT 冷启动和位置无关的条目，已退役；翻译器第 11 版、镜像格式第 5 版）。** 上表"之后"的冷启动比 shadow 慢得多（glibc hello 76 ms 对 6 ms），因为 guest 要等整个 libc 翻译完才继续；条目的键又含加载地址，库换了地址就不命中。两处改动，Linux 和 Windows worker 走同一份代码（`engine/shadow/x86_64_image.c`），宿主只多三个可选原语：
>
> - **后台翻译**：缓存命中的镜像照旧在线程离开内核时装入。未命中的镜像不再让 guest 等：它成为一个作业，交给引擎自己的宿主线程（`X86ShadowHost.start_thread`，Linux 是屏蔽了全部信号的 pthread，Windows 是 `_beginthreadex`），guest 继续，用到的块像 shadow 一样在运行时翻译。线程一个接一个地在副本上翻译镜像、序列化条目，然后安装：取引擎锁，确认 guest 内存仍与副本相同（与原来的安装同一个检查，`copy_current`），才收养银行、登记镜像；不同就不装（银行经 `X86ShadowHost.release_code` 释放），条目照样存进缓存，因为它的键只描述副本。装上以后，运行时已经翻译的块继续用，其余的块从镜像取。所以冷启动的代价接近 shadow，下一次运行全部从缓存装入。
> - **进程结束时**（`x86_shadow_finish_images`，Linux worker 在 `exit_group` 和最后一个线程退出前、Windows worker 在 `exit_process` 里调用）：还没做完的作业交给 `X86ShadowHost.run_apart`。Linux 上它 fork 出一个进程副本（`setsid`、关闭全部 fd、0–2 指向 `/dev/null`，经管道确认已起来），副本做完剩下的翻译并存进缓存，不安装；guest 进程立即退出，退出码和时间都不受影响。broker 的 `end_instance` 改为只等自己进程组里的进程（`waitpid(0)`），脱离了进程组的副本不拖住实例。宿主没有 `run_apart`（Windows）时等作业做完再退出。副本翻译一个镜像前先查缓存里是否已有（`cached`），并行运行的几个进程不重复翻译。
> - **模式**：`aot`（默认）是上面的后台翻译；新的 `aot-wait`（`X86_SHADOW_AHEAD_OF_TIME_WAIT`，`ELFRUN_ENGINE=aot-wait`、`--engine aot-wait`）保留原来的同步行为，测试用它得到确定的"提前翻译"结果。没有线程或没有缓存时 `aot` 也同步翻译。guest 的 fork 子进程（Linux 经 `pthread_atfork`：fork 前取引擎锁，子进程里 `x86_shadow_fork_child` 放开锁、丢掉作业）不继承父进程的作业，它们由父进程做完。
> - **位置无关的条目**：翻译请求可以要求可重定位（`X86TranslateRequest.relocations`），翻译器把代码里每个含 guest 地址、银行地址或两者距离的位置记成一条重定位（`X86Relocation`：`GUEST64` 是 64 位 guest 地址，如字面量、出口桩的目标、陷入和系统调用的 guest RIP；`BANK64` 是 64 位银行地址，如出口桩的补丁位置、远跳板；`GUEST_DISP32` 是近 RIP 相对操作数的 disp32），`call` 压返回地址一律用字面量。块头不用记：键随 guest 地址、入口指针随银行地址移动，装入时统一修正。条目的块记录和链接记录用相对镜像起点的偏移（`X86ImageBlock.guest_offset`、`X86ImagePatch.target_offset`），头部记下翻译时的镜像起点和银行地址，重定位按 `uint32_t`（偏移 << 2 | 种类）存。键只有一种：它哈希相对镜像起点的一切，不含地址。
> - **装入时**：镜像在原地址时条目原样使用。换了地址时，银行先放在与镜像保持原距离的位置（RIP 相对操作数的 disp32 不变），拿不到就放在镜像附近，再按重定位表修正；距离超出 disp32 就当未命中。银行离镜像超过 1 GiB 时翻译器把每个 RIP 相对操作数都改写成经寄存器的远形式（`far_rip_relative`，头部记下），这样的条目放在任何地址都行；Windows 的银行总在 guest 代码 ±2 GiB 之外，它的条目都是这种。映射的代码（`ContentCache.map`）只有修正过的页被复制。
> - **银行保留区**：未能安装的镜像（代码在翻译期间变了、银行表满了、条目放不下）、没有块的镜像和收养失败的银行都经 `release_code` 释放（Linux `munmap`，Windows `VirtualFree`），不再留下 64 MiB 的空保留区。
>
> 启动时间（毫秒，中位数和最小–最大，除注明外各 7 次，4 核机器与其他任务共用，单次波动可达 ±50%；冷：每次运行前清空缓存，并等上一次的后台副本结束；热：先跑一次不计时）：
>
| 程序 | shadow | 之前 aot 冷 | 之前 aot 热 | 之后 aot 冷 | 之后 aot 热 |
> | --- | --- | --- | --- | --- | --- |
> | 动态 glibc hello | 9.7（7.4–14.6） | 87.3（80.6–183.4） | 13.7（13.3–19.9） | 21.2（12.2–24.4） | 24.5（23.4–39.3），交错复测 14.3 对之前 14.2 |
> | 动态 musl hello（Alpine） | 8.8（6.7–20.4） | 23.4（22.1–26.4） | 8.7（7.0–14.3） | 7.8（6.8–11.2） | 8.1（7.1–12.1） |
> | python3 `-c pass`（Alpine） | 76.5（53.8–95.4） | 209.1（180.4–237.0） | 54.4（43.4–64.3，5 次） | 未测 | 未测 |
>
> 之后的 glibc 热启动那一组（24.5）比其余各组都慢，而同样从缓存装入 4 个镜像、运行时翻译块数相同（115）；不持锁、两个构建交错各跑 15 次复测，中位数之前 14.2、之后 14.3 ms，所以按噪声处理。python 的之后两行因共用机器的锁队列没有测完，留待机器空闲时补测。冷启动时 glibc 只有程序本身（26 块）在 guest 退出前装上，libc、ld.so 由退出后的副本补进缓存；musl 同样。
>
> 缓存跨地址命中（宿主 glibc，先跑 hello 填缓存，再跑多链接了 libm、libresolv 的程序，libc 因此从 `0x4fffff5c5000` 移到 `0x4fffff4ca000`）：之前三个共有镜像（ld.so、vDSO、libc）命中两个，libc 的 79707 块重新翻译；之后三个都命中，libc 经重定位装入。`dlopen` 的库换地址（`tests/linux/dlopen.c` 的 `shift`）同样：之前 5 个镜像命中 4 个，之后 5 个。
>
> 测试（`tests/linux/run.sh`）：`aot-relocate` 在两个地址装入同一个库，第二次从缓存装入、经重定位（`image_relocations`），函数地址不同、结果正确；`aot-background-translate` 在 guest 睡眠时后台翻译完并装入（"translated in the background"，`image_background`），下一次全部从缓存装入；`aot-apart` 跑 `/bin/true`，进程退出后由副本补齐缓存，下一次全部从缓存装入。原来依赖同步翻译的测试改用 `aot-wait`。`tools/wine_smoke.sh` 新增 fork 子进程的检查：`dlopen` 测试程序在 fork 子进程里调用父进程 `dlopen` 的库，子进程从缓存装入全部镜像，库的范围里没有运行时翻译的块。
>
> **进度（Windows x64 的 AOT 引擎，已退役）。** Windows x64 worker 与 Linux worker 有了同样的引擎能力，设置和装配只有一份，worker 只提供宿主原语：
>
> - **设置一处读**：`x86_shadow_configure`（`engine/shadow/x86_64_config.c`）从三段文本得到模式、指令策略和 guest 的 CPU 模型（先 `x86_insn_policy_parse`，再在其上 `x86_insn_policy_choose_cpu`）。Linux worker 传 `ELFRUN_ENGINE`、`ELFRUN_INSN_POLICY`、`ELFRUN_CPU`，Windows x64 worker 传 `elfrun run --engine aot|shadow --insn-policy POLICY --cpu=BASELINE`（经 worker 选项，`OPTION_ENGINE`、`OPTION_INSN_POLICY`，格式 `VMIAWOP8`，含快照的 `--restore`、`--remap`、`--control`、`--dns`，以及身份的 `--user`、`--allow-setuid`）。两边默认都是 aot。`--cpu` 在 Windows 上原来就经 `x86_insn_policy_choose_cpu`，现在与 Linux 走同一个函数，同一条错误信息；ARM64 worker 拒绝 `--engine`、`--insn-policy`。
> - **模式属于引擎**（`X86ShadowHost.mode`）：按需模式下 `x86_shadow_translate_image` 什么也不做，所以调用它的地方（worker 装入程序时，以及以后在建立可执行文件映射时）不分模式。Linux 的两个 `LinuxEngine` 因此合成一个。指令策略的宿主部分：模拟的 RDTSC 默认读 guest 的单调时钟（引擎自己的默认，Linux 不再单独提供），RDRAND 和 RDSEED 用宿主的随机数（Windows 是 `BCryptGenRandom`）。
> - **vDSO 的时钟**（`core/task/vdso.h`，"The clock keeper"）：x86-64 的 vDSO 的 `clock_gettime`（`REALTIME`、`MONOTONIC`、`BOOTTIME` 和两个 `_COARSE`）、`gettimeofday`、`time`、`clock_getres` 读 worker 维护的数据页（seqlock，同 Linux 的 vvar），其他时钟和参数落回系统调用存根。页上的计数器就是 guest 的 RDTSC 在翻译代码里读到的那个，由指令策略决定（`x86_shadow_vdso_counter`，`engine/shadow/x86_64.h`）：run 且宿主 TSC invariant（CPUID 0x80000007 EDX 第 8 位）、宿主也信任它（Linux：时钟源是 `tsc`；Windows：QPC 在 invariant TSC 上就是 TSC）时直接读宿主 TSC，guest 代码里的 RDTSC 原生执行；emulate 时读引擎模拟的计数器（guest 单调纳秒，精确 1 GHz，读时陷入引擎，即引擎认可的路径）；forbid 时页不开。维护者（core 里一份，两个 worker 只在系统调用入口调 `guest_vdso_clock_tick`，装入和 `execve` 时 `guest_vdso_clock_attach`）把计数器对照宿主单调时钟取样、按最长的测量段算速率，在 seqlock 下写基准、倍率和实时偏移，含 guest 时钟偏移（`core/task/clock.h`），刷新不让单调时间倒退。guest 代码在 guest 页里，宿主不可执行；维护者写页时在 mm 读锁下经 `MmHost.protect` 临时打开写权限（`mm_host_access`）。fork 子进程（Linux 的宿主 fork、Windows 的 fork 快照）继承打开的页和参数，接着维护。快照里的页是关着的（11-snapshot.md"vDSO 的时钟页"）。测试：`tests/linux/vdso_clock.c`（与系统调用对照、不倒退、各策略、fork，宿主时钟源是 TSC 时还检查不进内核）。
> - **镜像**：`kernel_program_code_images`（`core/task/program.c`；单个 ELF 是 `core/task/elf.c` 的 `guest_code_image`）给出程序和解释器的 `GuestCodeImage`，原来 Linux 的 `code_image` 移到这里，两个 worker 共用。Windows worker 在引擎启动后、guest 开始前翻译程序、解释器和 vDSO（`translate_program`），之后 ld.so 和 `dlopen` 映射的库经上面的钩子翻译；`execve` 时 core 持有地址空间的写锁，而翻译要拿读锁，所以翻译放到系统调用返回、锁放开之后。
> - **缓存**：Windows 的 `ContentCache` 在启动器打开的目录里，句柄经 worker 选项（`HANDLE_CACHE`）交给 worker；worker 不知道路径，只经句柄相对打开、创建和改名（`nt_open`、`nt_rename`，`windows/nt.h`），这也是 AppContainer 里的 worker 唯一能做的。条目以只读视图装入（`MapViewOfFile`）。写入先写本进程自己的 `KEY.PID-N.tmp`，再改名到条目上（`FILE_RENAME_INFORMATION_EX`，替换、POSIX 语义；宿主不支持时退回 `FILE_RENAME_INFORMATION`）。几个 worker 同时写同一条目时总有一个赢，读者看到的是完整的旧条目或新条目；改名失败（条目正被别的进程映射而宿主没有 POSIX 语义）就删掉临时文件，原条目同样有效，因为键覆盖了条目依赖的一切（镜像内容和地址、特性集即指令策略和执行的指令集、翻译器和格式版本）。
> - **目录**是 `%ELFRUN_CACHE_DIR%`（设为空串则不用缓存），否则 `%LOCALAPPDATA%\vmia\cache`，不在启动器旁边：缓存属于一个用户和一台机器，Windows 的缓存都放在 LocalAppData；启动器所在的目录可能只读，又被所有用户共用（Program Files），一个用户不应执行另一个用户写下的翻译。AppContainer 里的 worker 经句柄打开条目时，Windows 仍按它的令牌检查，所以启动器给目录加一条可继承的 ACE，授予启动器自己的能力（`DeriveCapabilitySidsFromName("vmiaContentCache")`），只有它启动的 worker 带这个能力；任何一步失败，worker 就不带缓存运行。这条路径没有在真实 Windows 上跑过：wine 没有 AppContainer，engine-test 构建不走它。
> - **fork 子进程**：父进程把引擎知道的全部镜像（`x86_shadow_each_image`：程序、解释器、vDSO，以及之后映射的库，各自的起止和入口）连同指令策略、模式和缓存目录的句柄放进 fork 快照（`PART_IMAGES`），子进程用 `x86_shadow_load_image` 只从缓存装入，缓存里没有就按需翻译，不为一个可能马上 `execve` 的子进程提前翻译整个镜像。父进程还在后台翻译的镜像，子进程里也是缓存未命中，按需翻译。代码银行不是 guest 内存，不在快照里，父进程银行的地址在子进程里是空的。Windows 的 `allocate_code` 现在像 Linux 一样不把银行放进 arena（`core/mm/mm.h`：arena 只放 guest 内存；以前银行会放在镜像起点之后 64 MiB 处，挤占布局给之后映射的位置），银行离 guest 代码超过 ±2 GiB，条目都可重定位，地址被占时装到别处。子进程之间不共享页：没有 `ContentCache.map`（视图不能放进已保留的银行，要用 `VirtualAlloc2` 的占位区，见 perf-shadow.md 第 3 步第 5 点），每个进程复制条目的代码（90-known-defects.md）。
> - **测试**：`tools/wine_smoke.sh` 用两种模式各跑一遍 smoke（`--engine shadow`，然后 `--engine aot`，缓存从空开始，fork 子进程和 `execve` 后的程序已经从缓存装入），再跑一次检查程序从缓存装入（"aot cache hit"）；再用宿主 glibc 编译的 `tests/linux/dlopen.c` 跑两次（guest 的根是只放了宿主 ld.so、libc 和测试库的目录）：第一次 libc 和 `dlopen` 的库都在映射时提前翻译，库的范围里没有一个块在运行时翻译，第二次都从缓存装入（"dlopen library"）；x86-64-v2 的指令集检查也两种模式各一遍。wine 下的启动时间（仅供参考，见 90-known-defects.md 引擎待办）：从进程启动到退出，engine-test worker，wineserver 常驻，4 核开发机上各跑 11 次，单位秒，最好 / 中位：静态 PIE（`smoke isa`，缓存一项）影子 0.115 / 0.119，AOT 冷 0.125 / 0.130，AOT 热 0.119 / 0.167；动态 busybox（`true`，musl 装载器约两万个块，缓存两项）影子 0.053 / 0.116，AOT 冷 0.127 / 0.158，AOT 热 0.141 / 0.151。冷热之差就是整映像翻译的十几到几十毫秒；这样短的程序由 wine 的进程启动主导，热缓存也不比影子快：Windows 上缓存项是复制进代码区的（没有 `map`），装入两万个块的代价和影子只翻译用到的几百个块相当。AOT 的收益在跑得久、用到的代码多的程序上（没有运行时的翻译停顿），这里没有量。
>
> **Linux 原地引擎已退役。** 它（Syscall User Dispatch + FSGSBASE）让 guest 指令直接在宿主 CPU 上执行，因此无法执行指令策略，也没有快照需要的安全点；Linux 宿主又只用于开发和验证，没有产品路径依赖它。翻译引擎同样让 guest 留在自己的地址上。实测（静态 musl 程序，单位秒，宿主 / 原地 / 影子 / AOT）：递归 fib(32) 0.01 / 0.01 / 0.05 / 0.05，紧循环 0.05 / 0.06 / 0.05 / 0.05，qsort 200 万项 0.61 / 0.72 / 5.66 / 5.46，函数指针调用 1 亿次 0.11 / 0.11 / 2.23 / 2.21。直线代码没有可测的开销，间接跳转、经指针调用和返回当时慢 8 到 20 倍：每次都经调度器切栈、`pushfq`/`popfq`、查表（下面几版翻译器把这几项降到接近原生）。macOS 和 Windows 的原地路径后来以同样的理由退役（[01-engines.md](01-engines.md)）。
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
>
> **guest 的 CPU 模型（翻译器第 9 版）。** guest 启动时读一次 CPU 特性就记住了：glibc 的 ifunc 把 AVX2、AVX-512 版本的 memcpy 写进 GOT，库把 CPUID 的结果存在全局变量里。快照若在缺少这些特性的机器上恢复，guest 会死于 SIGILL。所以 guest 看到的 CPU 在启动时选定（具名基线），随快照记录，恢复时检查。
>
> - **唯一的拥有者**是 `abi/cpu_model.h`（`GuestCpuModel`）。每个 guest 架构的基线是一张表：x86-64 是 psABI 的 `x86-64-v1` 到 `x86-64-v4`、加 AES-NI 和 PCLMULQDQ 的 `x86-64-v2-crypto`、`x86-64-v3-crypto`，再加上 `host`；aarch64 是 `armv8`、`armv8-crypto`、`armv8-crypto-lse`，加上 `host`。模型的内容是 guest 看到的特性字：x86-64 是 CPUID 1、7.0、7.1、0x80000001 的特性寄存器，加上 XCR0 和 0xd.1 的 EAX；aarch64 是 AT_HWCAP、AT_HWCAP2。guest 看到的一切都由它导出：CPUID 和 XGETBV（`guest_cpu_x86_cpuid`、`guest_cpu_x86_xgetbv`，经指令策略模拟）；aarch64 的 MRS 读 ID 寄存器（`guest_cpu_aarch64_id_register`，翻译器经 `AArch64TranslateRequest.cpu`）；auxv 的 AT_HWCAP、AT_HWCAP2、AT_PLATFORM（`guest_cpu_auxv` 得到 `GuestCpuAux`，交给 `guest_initial_stack`）；`/proc/cpuinfo` 的 flags 或 Features 一行（`KernelProcFs.cpu_features`）。core 不认识模型，只收 `GuestCpuAux` 和特性文本。
> - **基线只含用户代码能用、该级别每颗 CPU 都有的特性。** hypervisor、HTT、APIC 一类信息位，以及 RDTSCP、1 GiB 页、ERMS 都隐藏。FSGSBASE 是唯一的例外：没有哪个级别有它，但 guest 的 FS、GS 基址在每个引擎里都是 guest 自己的状态，这四条指令由引擎执行，不靠宿主 CPU，所以每个具名基线都有它（`X86_ENGINE_LEAF7`，也不算宿主的欠缺），AT_HWCAP2 照 Linux 5.9 起的样子报第 1 位。经常换基址的程序因此不必进系统调用：Wine 的每次 unixlib 调用换两次。具名基线的 guest 看到的就是基线本身，不是宿主与基线的交集；宿主缺基线的任何一位，worker 启动失败。没有 XSAVE 的基线（v1、v2）整个 0xd leaf 为零，XGETBV 得到 SIGILL；v3、v4 的 0xd.0 只报基线的 XCR0 分量，0xd.1 只有 XSAVEOPT：XSAVEC 不是每颗 v3、v4 CPU 都有，而 glibc 一看到它就把 `_dl_runtime_resolve_xsavec` 写进 GOT。hypervisor 的 leaf（0x40000000 起）为零。品牌串、缓存和拓扑的 leaf 仍是宿主的：glibc 只用它们调参数，选哪份实现仍受特性位约束。厂商串（leaf 0）也是宿主的，只有一处例外：模型记着自己的厂商（下一条），宿主是另一家（GenuineIntel 与 AuthenticAMD 之间）时 leaf 0 报模型的。
> - **厂商**（`GuestCpuModel.vendor`，`GuestCpuVendor`：Intel 或 AMD；HygonGenuine 算 AMD，其余算 Intel）。架构把一些结果留给厂商，而引擎自己算它们、不是让宿主 CPU 执行时，按的是 guest 的厂商：`FXSAVE`/`XSAVE` 映像和信号帧里的 x87 指针（AMD 只在 FSW.ES 置位时存）、没有异常时的 FOP 和 FDP、`DPPS`/`DPPD` 遇到 NaN 时返回哪一个（[37-ir.md](37-ir.md) 第 11.6 节）。厂商在建模型时定下：`host` 和具名基线都取启动那台宿主的 leaf 0（以前 guest 看到的就是它）；没有 x86-64 宿主可问时（WebAssembly worker，它报 GenuineIntel）是 Intel。它随快照走：guest 搬到另一家的 CPU 上，引擎算的那些仍按它启动时的厂商。影子引擎原样执行的指令（64 位代码里的 x87、`DPPS`）是宿主硬件做的，搬家后是新宿主那家的结果，这改不了。`/proc/cpuinfo` 的 vendor_id 也是模型的（`KernelProcFs.cpu`，以前总是 GenuineIntel）。
> - **签名**（`GuestCpuModel.signature`：leaf 1 的 EAX，家族、型号、步进）。和厂商一样在建模型时取自宿主（vmia.wasm 记它自己报的 0x306c3），随快照走（HEADER 第 3 版），guest 看到的 leaf 1 EAX 和 `/proc/cpuinfo` 的 cpu family、model、stepping 是它，不是新宿主的。0 是没记（更早的快照），照给宿主的。保证见 11-snapshot.md"跨主机迁移"。
> - **XSAVE 区的大小不缩小。** 硬件 XSAVE 按宿主真实的 XCR0 写，与 guest 从 CPUID 得知的无关；glibc 的延迟绑定跳板用固定掩码（含 AVX-512）存进按 CPUID 0xd 定大小的缓冲区。所以 0xd.0 的 EBX、ECX 取宿主值与 2696（标准格式到 PKRU 为止）中较大的一个，guest 的缓冲区在它可能搬去的任何宿主上都够大。各分量的位置和大小（0xd.2 起的子 leaf）是模型的 XSAVE 区（`guest_cpu_x86_xstate`）：具名基线用 Intel 标准格式的位置，与宿主无关；`host` 用宿主 CPUID 给的位置。
> - **信号帧随 CPU 模型。** 信号帧的布局由同一个模型导出（`abi/signal_layout.h` 的 `guest_signal_layout`，不另设表），进程在 `kernel_signal_set_cpu` 时记下（`KernelProcess.signal_layout`，worker 在建好模型后调用，快照恢复时按记录的模型重设）。x86-64：模型没有 XSAVE（v1、v2）时 fpstate 是 512 字节的 FXSAVE 映像，`uc_flags` 不含 `UC_FP_XSTATE`，sw_reserved 为零；有 XSAVE 时是模型 XCR0 的分量（不含 AMX 的 XTILEDATA，Linux 要进程申请后才放进帧），位置同 CPUID 0xd，`xstate_size` 是最后一个分量的结尾，`FP_XSTATE_MAGIC2` 紧随其后，`extended_size` 多 4 字节。帧里的值来自引擎的 XSAVE 区（宿主格式），按分量搬到模型的位置；`rt_sigreturn` 按 Linux 的 `check_xstate_in_sigframe` 检查（magic 不对时只恢复传统区），只恢复 `xfeatures` 与模型共有的分量，其余回到初始状态；XSAVE 头或 MXCSR 不合法（`XRSTOR` 会 #GP）得到 SIGSEGV。`AT_MINSIGSTKSZ` 按 Linux 的公式（`sigframe_ia32` 的上界加 fpstate、magic2 和对齐）：v1、v2 1440，v3 1776，v4 3632，有 AMX 的宿主 11952。备用栈放不下帧时得到 SIGSEGV，与 Linux 一致。帧的大小：v1、v2 是 512 字节，v3 是 832（`xfeatures` 0x7），v4 是 2688（0xe7）。aarch64：帧是 `fpsimd_context`，同步故障后加 `esr_context`，再加终止记录，都在 `__reserved` 之内；`AT_MINSIGSTKSZ` 是 4720，与没有 SVE、SME 的 Linux 相同。模型有 SVE、SME 时没有布局，worker 拒绝启动。单元测试是 `tests/core/test_signal_layout.c` 和 `tests/core/test_signal.c`，guest 测试是 `smoke xstate`（`tests/linux/run.sh` 和 `tools/wine_smoke.sh` 在各基线、两个引擎上运行，`host` 的输出与宿主内核的相同）。
> - **默认是这台宿主完整具备的最好的具名基线**（`guest_cpu_default_baseline`）：x86-64 依次试 `x86-64-v3-crypto`、`x86-64-v2-crypto`、`x86-64-v2`、`x86-64-v1`，aarch64 依次试 `armv8-crypto-lse`、`armv8-crypto`、`armv8`。这样每个 guest 不加设置就能快照、在另一台机器（另一种操作系统）上恢复。`-crypto` 是 psABI 级别加 AES-NI 和 PCLMULQDQ：v3 的 CPU（Haswell、Excavator 起）全都有，而 openssl 的 AES-GCM 没有它们要慢 3–5 倍；SHA-NI 不进默认（Intel 的大核到 2019 年才有），AVX-512 也不进（AVX-512 宿主只损失 EVEX 版本的字符串函数）。`host` 仍可显式选择：不查表，guest 看到宿主的全部特性，只能在同型号机器上恢复。Linux worker 用 `ELFRUN_CPU`（`host`、`x86-64-v1` 到 `x86-64-v4`、`x86-64-v2-crypto`、`x86-64-v3-crypto`）选择，Windows x64 worker 用 `elfrun run --cpu=BASELINE`（模型和策略随 fork 快照传给子进程，auxv 按所选模型给）；两者都经 `x86_shadow_configure` 读设置，由 `x86_insn_policy_choose_cpu` 建模型和策略。Windows ARM64 worker 用 `--cpu=BASELINE` 选择，macOS 的翻译路径（`fixed_native.c`）只用默认；WebAssembly worker 例外，默认 `x86-64-v2`（它的解释器跑 SSE 路径更快），但执行到 `x86-64-v3-crypto`，所以各原生宿主默认基线的快照都能在那里恢复（[34-wasm.md](34-wasm.md) 第 5.4 节）；macOS 尚存的原地路径（静态 PIE，[01-engines.md](01-engines.md)）原样执行 guest 代码，看到宿主的全部特性。
> - **指令策略**新增 `xgetbv` 类（`0F 01 D0`）。`x86_insn_policy_set_cpu` 对具名基线把 CPUID 和 XGETBV 改为模拟（已禁止的保持禁止）；`cpuid-set`、`cpuid-clear` 在基线之后应用。翻译出的代码不含 CPUID 的结果（模拟发生在运行时），所以 AOT 缓存键不含模型本身，只含动作表和下文执行的指令集；翻译器版本升到 9，因为多了一类结束块的指令。
> - **快照记录**：`GuestCpuModel` 是 64 字节、没有填充的定长结构（特性字之后是厂商和一个保留字），快照逐字段写入（HEADER 第 2 版起有厂商；更早的快照读作 Intel，那时各引擎给的都是 Intel 的结果）。`guest_cpu_model_check(recorded, host, emulated, &shortfall)` 判断 guest 能否在这台宿主上继续运行（同一架构，记录里的每一位宿主都有，或引擎能模拟），`shortfall.fatal` 给出第一个宿主缺而无法模拟的特性名（不能恢复），`shortfall.emulated` 给出第一个靠模拟补上的（能恢复，这些指令走慢路径）。`host` 基线的记录要求新宿主有原宿主的全部特性位，信息位也算，所以它实际上只能在同型号的机器上恢复。
> - **隐藏也是拿走**（翻译器第 10 版，见下一段）：具名基线下，不问 CPUID 就执行基线没有的指令同样得到 SIGILL，在任何宿主上都一样。另有一处仍按宿主：aarch64 宿主的特性由 `guest_cpu_host` 探测：Linux 用 `getauxval(AT_HWCAP/AT_HWCAP2)`，macOS 用 `hw.optional.arm.FEAT_*`，Windows 用 `IsProcessorFeaturePresent`（只认得加密、CRC32、LSE、点积、JSCVT、LRCPC）。
>
>
> **guest 的指令集（翻译器第 10 版）。** 隐藏特性位只约束问过 CPUID 的代码。`-march=x86-64-v3` 编译的程序、手写汇编、JIT 都不问就执行 AVX2、BMI2、MOVBE；它们在 AVX-512 宿主上照样成功，快照搬到没有这些特性的机器上才死，死在无从预料的地方。所以具名基线也是 guest 的指令集：基线没有的指令在每台宿主上都得到 SIGILL，guest 在哪里启动都和它搬去的地方表现一致。
>
> - **两张表，各有唯一的拥有者。** 特性由 `abi/cpu_model.h` 命名：`GuestCpuFeature` 是特性字的下标加位号（`GUEST_CPU_FEATURE(word, bit)`，`GUEST_X86_AVX2`、`GUEST_X86_BMI2`、`GUEST_A64_SHA2` 等），名字表（`guest_cpu_feature_name`）也在那里，基线表照旧。指令要什么特性只在 `arch/x86_64/insn_isa.c` 的一处查（`x86_isa_requirement`）：按映射（单字节、0F、0F38、0F3A、VEX、XOP、EVEX）、操作码、强制前缀，组操作码看 ModRM.reg，有区别处看 VEX/EVEX 的向量长度（VEX.256 的整数运算是 AVX2，VEX.128 是 AVX）。结果是指令所属的扩展加编码本身的要求：VEX 要 AVX（BMI1/2、AMX、CMPCCXADD 等通用寄存器指令除外），EVEX 要 AVX512F。解码器（`arch/x86_64/decode.c`，从 `shadow_emit.c` 拆出，另给出 `pp`、`vl`、`evex_b`）只解码不分类。
> - **粒度**按 psABI 级别定：表准确区分决定 v1–v4 的一切和 v4 之外的扩展。AVX-512 里 v4 有的 F、CD、BW、DQ、VL 都算 AVX512F；v4 没有的 IFMA、VBMI、VBMI2、VNNI、BITALG、VPOPCNTDQ、BF16、FP16、VP2INTERSECT、GFNI、VAES、VPCLMULQDQ 以及 Xeon Phi 的 ER、PF 逐个命名。模型不记录的特性（`GUEST_CPU_FEATURE_UNRECORDED`：AVX-NE-CONVERT、AVX10.2、CLZERO、XOP 等）在具名基线下一律禁止。预取提示（0F 0D、0F 18–1F）和 CET、CLDEMOTE 借用的提示 NOP 在没有它们的 CPU 上就是 NOP，不要求特性。
> - **检查只在翻译时做一次**，在翻译器的第 1c 步（`shadow_emit.c`），排在指令策略（1b）之后，所以 `rdrand=emulate` 一类显式策略优先。影子和 AOT 走同一个翻译函数，翻译出的代码不含检查，运行时零开销。`host` 基线不查表（`X86IsaPolicy.enforced` 为 0）。策略由 `x86_isa_policy_init` 从 guest 模型和宿主模型算出（`x86_insn_policy_set_cpu` 调用它，`X86InsnPolicy.isa`），引擎把它放进翻译请求（`X86TranslateRequest.isa`）。每条指令有四种结果（`x86_isa_action`）：
>   - **执行**：guest 有、宿主有。
>   - **禁止**：guest 没有。翻译成陷入出口（`X86_TRAP_ISA_MISSING`），块在这条指令之前的部分照常执行，所以 SIGILL 时 guest 的寄存器正是执行它之前的值，`si_addr` 和 RIP 都是这条指令。`si_code` 是 `ILL_ILLOPN`：Linux 对 #UD 给的就是它（`handle_invalid_op`），不是 `ILL_ILLOPC`。Linux worker 经安全点投递，guest 可以捕获；Windows x64 worker 没有安全点，guest 以 132 退出。
>   - **旧形式**：guest 没有，但没有它的 CPU 把同一编码当作老指令执行：没有 LZCNT 的 CPU 把 `F3 0F BD` 当 BSR，没有 BMI1 的把 TZCNT 当 BSF（GCC 生成的 `rep bsf` 就靠这一点）。翻译器去掉 F3 前缀照原样发出，结果与真实的老 CPU 一致。
>   - **模拟**：guest 有、宿主没有，引擎能补上（`x86_isa_emulated`，现在是 POPCNT 和 LZCNT，各占一整个 CPUID 特性）。翻译器把指令改写成同一操作数的 `mov`（内存操作数、fs 和 RIP 相对都走原有的改写路径），后接陷入出口（`X86_TRAP_ISA_EMULATE`，操作在陷入信息的 24–31 位），`x86_insn_emulate` 从目的寄存器里的源值算出结果和标志。LZCNT 未定义的标志清零。这让 v2 的 guest 能搬到没有 ABM 的宿主上。更宽的降级（宿主只有 SSE 时把 AVX2 拆成两半 128 位操作）可以挂在同一个表项上，`insn_isa.h` 的开头说明了接法；在每条 AVX2 指令都有降级之前，AVX2 不进 `x86_isa_emulated`。
> - **模型初始化和恢复检查认得模拟。** `guest_cpu_model_init(model, machine, baseline, host, emulated)`：宿主缺基线的某一位时，若它在 `emulated` 里，worker 照样启动；`guest_cpu_model_check` 把差额分成致命的和模拟的（见上一段）。`host` 基线只能在同型号机器上恢复，它的检查不看模拟。
> - **AOT 缓存键**含 `X86IsaPolicy` 的 `enforced`、`native`、`emulated` 三项（`engine/shadow/x86_64_image.c` 的 `image_key`），所以 `host`、v2、v3 各有各的缓存条目，同一基线在缺不同特性的宿主上也不共用。翻译器版本升到 10。
> - **推荐的可迁移基线**：x86-64 用 `x86-64-v3`（2013 年以来的 Intel、2015 年以来的 AMD 都有；glibc 的 AVX2 字符串函数仍可用，AVX-512 宿主只损失 EVEX 版本）；aarch64 用 `armv8-crypto`，或者 `armv8-crypto-lse`（没有 LSE 的宿主上由翻译器模拟）。它们也是默认的一部分（见上文）；x86-64 的默认在有 AES-NI 的宿主上是 `x86-64-v3-crypto`。
> - **aarch64 的指令集。** 两个架构共用同一套策略（`abi/isa_policy.h`：`GuestIsaTranslator`、`GuestIsaPolicy`、`guest_isa_action`、`guest_isa_choose`、`guest_isa_restore`），各自只提供分类表。aarch64 的表在 `arch/aarch64/insn_isa.c`（`aarch64_isa_requirement`），以 AT_HWCAP、AT_HWCAP2 的特性命名（`GUEST_A64_*`）：LSE、AES、PMULL、SHA1/2/3/512、SM3、SM4、CRC32、FP16、点积、RDM、FHM、RCPC、JSCVT、FCMA、FRINT、BF16、I8MM、FlagM、CSSC、SB、PAC、BTI、MTE、SVE、SME 等；SVE、SME 和表不认识的扩展（`GUEST_CPU_FEATURE_UNRECORDED`）在具名基线下一律禁止。`shadow_emit.c` 在翻译每条指令前查一次（`AArch64TranslateRequest.isa`）：
>   - **禁止**：翻译成陷入（`FN_TRAP_ILLEGAL`），陷入跳板不再 `brk`，而是回到 worker 的 `aarch64_shadow_handle_trap`，它把这条指令当作精确故障交给宿主的安全点（`AArch64ShadowHost.safe_point`，即 core 的 `kernel_thread_safe_point`），在这条指令处投递 SIGILL（`ILL_ILLOPN`，`si_addr` 和 pc 是这条指令，寄存器是执行它之前的值），guest 可以捕获或 longjmp；没有处理函数时以 132 退出。
>   - **旧形式**：PAC 的 PACIASP、AUTIASP、XPACLRI，BTI、DGH、CLRBHB 在提示空间里，没有它们的 CPU 当 NOP 执行，翻译器也发出 NOP。
>   - **模拟**：只有 LSE 原子操作（LDADD/LDCLR/LDEOR/LDSET/LD{S,U}{MAX,MIN}、SWP、CAS、CASP，各种宽度和顺序）。它是唯一不经 HWCAP 询问就被使用的扩展（`-march=armv8.1-a` 及以上的编译器直接内联），而没有它的 v8.0 机器（Cortex-A53/A57/A72）仍很常见；每条都有几条指令的等价 LDXR/STXR 循环，没有额外内存访问，guest 照常速运行。FP16、点积等是经 HWCAP 分派的，精确模拟每条向量指令要几十条指令，看不到它们的 guest 就不用，所以禁止。翻译器借用的寄存器暂存在 `saved_x`（翻译代码执行期间它不保存 guest 寄存器）。
>   - **`host` 基线只带翻译器能正确改写的特性**（`aarch64_isa_translator.carried`）：SVE、SME（其访存不改写）、MTE、MOPS、LSE128、LRCPC3、非提示的 PAC 指令、BTI 的守护页、WFET/WFIT 不展示给 guest，guest 看到它们照样得到 SIGILL。
>   - **MRS 读 ID 寄存器**（ISAR0–2、PFR0–1、ZFR0、MMFR0–2、DFR0、MIDR、MPIDR）读的是模型，字段按 Linux 的 cpufeature 模拟给出；AT_HWCAP/AT_HWCAP2 和 `/proc/cpuinfo` 的 Features 也来自模型。
>   - **缓存和快照**：aarch64 没有持久的 AOT 缓存，翻译只在进程内按页摘要复用，进程内策略固定，所以没有翻译器版本可升、没有键要加；有了 aarch64 AOT 时按 x86-64 的做法把 `guest_isa_policy_hash` 放进键。快照头记录 `enforced`，恢复时 `guest_isa_restore` 对两个架构做同样的检查（快照目前只在 Linux x86-64 worker 上实现）。
>   - **测试**：`tests/arch/aarch64/test_insn_isa.c`（任何宿主）逐条检查分类、策略和翻译出的代码；`tests/arch/aarch64/guest_isa.c` 在 qemu-aarch64 的 cortex-a57（无 LSE，走模拟）、neoverse-n1、max 上执行翻译后的代码：禁止的指令停在自己的 pc 且寄存器不变，PAC 提示，MRS，每种原子操作在执行和模拟下结果相同。worker 投递 SIGILL 的路径（Windows ARM64、macOS）只编译过，没有在真机上执行。
>
> 实测（翻译器第 10 版，Linux worker，AVX-512、AMX 和 AVX512-FP16 宿主）：
>
> - `tests/linux/smoke.c` 的 `isa` 模式逐条执行 AVX2、BMI2、MOVBE、AVX-512、AVX512-FP16 指令，影子和 AOT 引擎、静态和动态链接结果相同：v1、v2 下五条都得到 SIGILL，`si_code`、`si_addr`、RIP 和执行前设的 rax 都对，LZCNT 按 BSR 得 7；v3 下 AVX2、BMI2、MOVBE 执行，AVX-512 和 FP16 得到 SIGILL；v4 下只有 FP16 得到 SIGILL；`host` 下全部执行，LZCNT 得 56。Windows x64 worker（wine）在 v2、v3、v4 下分别在 AVX2、AVX-512、FP16 那条指令以 132 退出，`host` 下全部执行。
> - `-march=x86-64-v3` 编译的 glibc 程序（`tests/linux/march.c`）在 v2 下死于 SIGILL（132），在 v3 和 `host` 下输出正确；普通的 glibc 程序、python3、sh 在 v1 到 v4 下都正常运行。
> - 翻译开销：逐块翻译 python3.11 的 `.text`（3 MB，84 万条指令），`host`（不查表）每条指令 46–48 ns，v3 50–52 ns，即翻译时间多约 7%（每条 3.5 ns），只在翻译时付出；冷启动 AOT 翻译 python3 加其库，两者的差别在噪声之内（220–300 ms）。运行时没有差别：翻译出的代码与 `host` 相同，只有被禁止或模拟的指令不同。
>
> 第 9 版的实测（Linux worker，AVX-512 和 AMX 宿主，glibc 2.39 的动态链接程序，`ld.so --list-diagnostics`）：`host` 下 `isa_1=0xf`，glibc-hwcaps 的 v4、v3、v2 子目录都可用；`ELFRUN_CPU=x86-64-v2` 下 `isa_1=0x3`，只有 v2 子目录可用，`xsave_state_size=0`（用 fxsave 跳板），`__builtin_cpu_supports("avx2")` 为 0，AT_HWCAP 是 `0x7888111`，`/proc/cpuinfo` 的 flags 只有 v2 的特性；`x86-64-v3` 下 `isa_1=0x7`，AVX2 可用而 AVX-512 不可用，`xsave_state_size` 是宿主的完整大小（XSAVE 跳板，不是 XSAVEC）。

> **Engine audit fixes (translator versions 11 to 16; 16 after the merge with position-independent AOT entries).** Findings 4 to 10 of the x86-64 engine audit, each with a test that failed before its fix:
>
> - **Lookup race** (#6): the inline probe read the key and then the PC of a table entry, so a concurrent refill for a colliding RIP sent a thread once to the wrong block. Table entries are block headers now (`{key = -rip, entry}`), the same pointers cells hold: one 8-byte load gives the key and the entry together. `tests/arch/x86_64/test_lookup_race.c` (32 million lookups against refills, none to the wrong block; translator version 11).
> - **XBEGIN** (#7): its rel32 was copied unchanged, so an abort jumped into the bank relative to the translation. The fallback is an exit to the guest's fallback RIP now (translator version 12).
> - **Code space reuse** (#8): banks were never reclaimed, so JIT churn and repeated `execve` on Windows ended in `X86_SHADOW_FAULT_INTERNAL` (exit 125). Once every bank is full the engine retires the banks of code translated at run time (images keep theirs), waits until no thread runs code of the epoch before (`X86ThreadState.running`, `.epoch`; `X86ShadowHost.kick` for a thread in a loop that never leaves), empties the cells again and reuses them (`recycle_locked`; stat `recycles`). `x86_shadow_reset_all` makes every bank reusable. `jit churn` under `ELFRUN_SHADOW_BANKS=6:65536` on Linux and wine. Mirror: the aarch64 engine (`macos/fixed_native.c`) allocates a new bank whenever the newest is full and never reuses one; it grows until `mmap` fails.
> - **Exception frames below RSP** (#5): indirect branches, returns and the fs: and far RIP-relative rewrites kept guest rax, rcx, rdx, the target and scratch registers 136 to 160 bytes below RSP, where Windows builds the exception frame of a kick, a single step or a write watch. Wine starts its frames about 300 bytes below RSP, so it does not show there; `tests/arch/x86_64/test_staging.c` single-steps translations with a handler that scribbles below RSP, which clobbered every staged register before. With `X86ShadowHost.frames_on_stack` (the Windows worker sets it; it is part of the AOT cache key) a translation lowers RSP by 160 before staging, so the slots are above it, and ends with `lea rsp, [rsp + 160]; jmp [rsp - 160]`; `x86_shadow_steer` goes past those two instructions itself (`x86_64_staging_jump`) instead of stepping between them. Only translator output in a bank or the dispatcher's restore tail is matched: a guest's own `jmp [mem]` is always rewritten, so the pattern cannot come from guest code. Scratch registers of rewrites that use RSP wait in `X86ThreadState.stage`. Linux keeps its code (its kernel skips the red zone, and the engine's handlers run on an alternate stack): the code is byte for byte the same, and a far RIP-relative load into a whole register now goes through that register (`movabs reg, target; mov reg, [reg]`), which made a far load 18% faster (bench: 34 to 28 ms). Under wine, indirect branches and far loads measured the same before and after (124 vs 128 ms, 27.2 vs 27.3 ms). A guest stack within about 300 bytes of its guard page still faults on the staging stores, as it did.
> - **Read before watch** (#4): `translate` read a writable page's bytes before it made the page read-only, so a write in between was neither translated nor caught, and the stale block ran for good. The page (and the next one, which a block may reach; unwatched again when the block ends before it) is watched first, under the engine lock. `jit smc` (one thread rewrites a function 20000 times, three call it and check that they never run a version older than the one they saw published) failed in every run before, thousands of stale calls each; it passes on Linux and under wine on both engines. Off the hot path: one hash lookup per translation of mutable code. aarch64 already watches first.
> - **Watch failures** (#10): `protect_page` returns -1 when the host cannot change the protection (Linux: `vm.max_map_count`). A page that cannot be watched makes the block transient: it runs once, for the thread that asked, with an empty key, and is never published, linked or found again, so a write to that page can never be missed. The pages made writable after a watch fault were the latest 16 (a writer that lost the race to a 17th took SIGSEGV for a legitimate write); they are a hash set now, emptied as the memory map changes. A page that cannot be made writable again makes the write the guest's fault rather than a fault retried forever. Not reproduced: it needs a host that refuses `mprotect`, which no test here can arrange. Mirror: `macos/fixed_native.c` `translate_page_locked` ignores `arm_watch`'s result, so a page `mprotect` refuses is translated and kept unwatched.
> - **Decoder** (`tests/arch/x86_64/test_decode_fuzz.c`): differential fuzzing against GNU objdump (`-M intel64`), 20000 mutated candidates per check X run, deterministic by seed. It found SSE4a's EXTRQ and INSERTQ (`66`/`F2 0F 78`, two imm8), MOV to and from control and debug registers (no SIB or displacement whatever mod says), and D5, APX's REX2 prefix, which the decoder took for AAD; D4, D5 and VIA's `0F A6`/`0F A7` are refused now (SIGILL, as #UD on other CPUs). Three million candidates over ten seeds then agree.
> - **Not done** (#9): the miss path takes the engine lock and a full XSAVEOPT/XRSTOR even when the block exists, and `find_instruction` scans every block. Neither is zero-risk (lock-free reads need blocks freed only at an epoch, which #8's epochs now give; an index by bank offset needs the image blocks sorted by code offset), so both stay follow-ups (90-known-defects.md).
> - **Measuring placement**: hot code moved 16 bytes changes fib in `tests/perf/calls.c` by up to 10% on this host (three builds that differ only in the first block's offset: 36.6, 37.3 and 41.0 ms), so a timing that moves with code layout needs builds compared at the same layout, or the emitted bytes compared.

> **Code other threads run while the engine changes it.** Two races of the x86-64 engine made multithreaded programs die of SIGSEGV now and then on several CPUs (go build about three runs in five, HotSpot about one in two; runtime/refactor/90-known-defects.md, "应用矩阵"), each with a test in tests/linux/jit.c that failed within a second before its fix:
>
> - **Links** (`jit relink`): `link_block` points an immutable block's exit `jmp rel32` at the target's block, and invalidation and reuse point it back at the stub, while other threads may be running that jump. The rel32 had no alignment, so it could straddle two cache lines, and a CPU fetching it as another stored it got half of each and jumped anywhere into the bank (`SIGILL`, or `SEGV_ACCERR` with the host PC as the address, at no guest instruction). The translator now puts NOPs before every exit `jmp` of an immutable block so that its rel32 is 4-byte aligned (`emit_exit_jmp`; the Jcc and LOOP forms skip with a rel8 over a padded `jmp`), and the engine changes it with one aligned 4-byte store (`set_rel32`), which x86 fetches whole; `rel32_to` refuses to link a site that is not aligned. Mutable blocks are never linked and take no padding. tests/arch/x86_64/test_branches.c checks the alignment and the targets of every branch form at every offset. The aarch64 engine links by replacing a `B` with a `B`, one aligned instruction, which the architecture allows to change while it runs.
> - **Watches let go** (`jit neighbour`): `translate` watches the page after the block's too (finding #4) and lets it go when the block ends before it, but did not record it as released, unlike a write fault. A thread that wrote the page meanwhile faulted, and its handler, once it had the lock, found the page neither watched nor released and gave the guest SEGV_ACCERR (HotSpot's compiler threads write new code next to code that runs). Every watch the engine itself ends goes through `release_page_locked` now. A change of the guest's mapping still takes a page out of both sets: the write that faulted then sees the new protection. The aarch64 engine keeps a page's watch record after it lets it go (`Watch.protected`) and retries by the guest's permissions.
> - `ELFRUN_SHADOW_FAULTS` (`trace_fault`) prints each fault of translated code the engine hands to the guest, with what it knows of the page: watched, released or neither, and the guest's permissions.

`windows/x86_shadow.c`（现 `engine/shadow/x86_64.c`）原来的形态最接近目标：它已经是一个独立模块，对外只有 `x86_shadow_init`、`x86_shadow_lookup_or_translate`、`x86_shadow_reset_all`、`x86_shadow_handle_veh`、`x86_shadow_stats` 五个函数，失效经 1.2 的 `ExecHooks`。但它直接调用 Win32 接口，并且它的进入汇编 `arch/x86_64/shadow_entry.S:120`、`210` 用 `gs:[0x30]` 取 Windows 的 TEB 来找线程状态。

`fixed_native.c` 里除了引擎适配，还有三类不属于引擎的内容。它们在阶段 4 已经迁走，这里列出来是为了确认本阶段开始时它们确实不在了：

| 内容 | 函数 | 去向 |
| --- | --- | --- |
| 信号语义 | `fn_dequeue_signal_locked`、`fn_has_deliverable_signal_locked`、`fn_sigaltstack_locked`、`fn_kill_locked`、`fn_rt_sigqueueinfo_locked`、`fn_sigtimedwait_locked`、`fn_sigsuspend_locked` | 阶段 4b，`core/task/signal.c` |
| 线程创建 | `fn_clone_thread`、`fn_thread_start`、`publish_tid`、`writable_tid` | 阶段 4d，`core/task/sys_task.c` 加 `HostThread` |
| 杂项 syscall | `fn_sysinfo`、`fn_affinity` | 阶段 4c |

### Isolation (translator version 11)

The x86-64 engines now keep guest code to what its translation lets it do; 16-isolation.md has
the whole of it, and what is still missing:

- **Only translated code runs.** Guest memory is never host-executable, also the program, its
  interpreter and the vDSO, which the Linux worker mapped `r-x` before its hooks were set.
- **CFI through the lookup.** Every way out of a block reaches a block's entry or the engine (links,
  cells keyed by guest RIP, the table, the stubs).
- **The instruction policy** has a class of its own, `X86_TRAP_SYSTEM` (`x86_insn_system`): `INT n`,
  `INT1`, `SYSENTER`/`SYSEXIT`/`SYSRET`, far `CALL`/`JMP`, `RETF`, `IRETQ`, loads of FS and GS,
  FSGSBASE, `RDPKRU`/`WRPKRU` and `XRSTOR` end their block, and `engine/shadow/x86_64_system.c`
  does what Linux does for a 64-bit process, precisely, in the engine both workers share; with a
  LOCK prefix each is #UD there first, and an instruction longer than 15 bytes is the engine's #GP(0),
  one cut short by memory that cannot be executed its page fault (`X86_SYSTEM_FETCH`; 37-ir.md
  sections 3.2 and 3.3). Segment overrides other than an effective FS are
  dropped, with the REX bytes among them (the CPU ignores those, and they must not reach the
  opcode), but INT3's: its trap is reported after it, and the engine finds the guest's instruction
  only after a copy as long as the guest's. PKRU is virtual (`X86ThreadState.pkru`). MOV
  moffs, the string instructions, XLAT, INS and OUTS with an FS or GS prefix in 64-bit code, whose
  operand has no ModRM to rewrite, are `X86_SYSTEM_SEGMENT_STRING` (57-windows.md section 3).
- **W^X.** A bank's code runs read-execute and is written through a second, never executable view
  of the same memory (`X86ShadowHost.writable_code`): a memfd on Linux, a section on Windows. Cells
  are read-write and never executable, `X86_BANK_CELL_GAP` apart.
- **seccomp.** The Linux worker and broker kill any system call that is not x86-64
  (`linux/syscall_filter.c`; `ELFRUN_UNSAFE_NO_SECCOMP=1` is unsafe).
- **Missing:** guest memory confinement (translated code reaches the whole worker; protection keys
  could close that on Linux, 16-isolation.md section 6), and the aarch64 engine's mirror of all of
  the above.

### 32 位代码（兼容模式，CS 0x23）

64 位进程里的 32 位代码（Wine 新式 WoW64 运行 32 位 Windows 程序的方式：远跳转到 `0x23`，系统调用经远跳转回 `0x33`）由共用的影子引擎翻译成 64 位宿主代码，不切换宿主 CPU 的模式，所以 Linux、Windows 和 Rosetta 下的 macOS 宿主走同一条路，不需要 Unicorn（macOS worker 仍保留它的 `X86ShadowHost.run_compat`，有它时引擎照旧交给它）。

- **降级层**（`arch/x86_64/compat.{h,c}`，与宿主和后端无关，跨 ISA 的后端日后也能用）：`x86_decode_compat` 按 IA-32 译码（40–4F 是 INC/DEC，C4/C5/62 在下一字节不是 mod 11 时是 LES/LDS/BOUND，D4/D5 带 imm8，9A/EA 带 ptr16:32，moffs 是 4 字节）；`x86_compat_kind` 分类；普通指令由 `x86_compat_lower` 改成一条等价的 x86-64 指令：内存操作数加 0x67（地址按 32 位计算、回绕），绝对 disp32 改成无基址无变址的 SIB（64 位下 mod 00 r/m 101 是 RIP 相对），moffs 改成 ModRM 形式（`mov eax, fs:[0x18]` 由此走 fs 改写），INC/DEC 改成 FF /0 /1，82 改成 80，VEX/XOP/EVEX 只留 32 位代码能用的寄存器。
- **发射器**（`shadow_emit.c`，"32-bit code" 一节）：栈操作和控制流没有单条对应，按 4 字节槽位生成序列：先写内存再移 ESP，首条指令的故障天然精确，之后可能故障的访存登记 `X86FaultFixup`（`fixup_rsp_bias` 记已移动的 ESP）；POPA 先读进 r8–r14 再赋值；RET 先 `mov r12d, [esp]`；间接 CALL/JMP 的目标进 r12；PUSHF/POPF 经 `pushfq`/`popfq`，RSP 临时指向线程状态的 scratch0 槽（`emit_rflags_slot`），不写 guest 栈；ENTER 嵌套 0、1 层在译码里，更多层交给引擎。32 位代码不会用到 r8–r15，所以间接跳转的查表把 guest 的 rax、rcx、rdx 和目标暂存在 r8–r11，不写 guest 栈；也不用内联目标比较。直接出口和陷阱出口也不走 64 位代码的出口桩（`lea rsp, [rsp - 128]; call` 会把返回地址和 guest 的 rax、rdx 留在 ESP 以下）：`emit_compat_exit` 在块里直接交接（scratch0/1/3，r9 带补丁位置或陷阱信息），跳到 direct、trap 跳板，每个出口多约 40 字节。临时寄存器（`emit_scratch_save`：经 FS、GS 的访存改写，AMD 客户的 x87 指令之后记下 FOP、FIP、FDP 的 `emit_x87_note`）在 64 位代码里把 guest 值存在红区以下，32 位代码里不碰栈：r8–r15 不是 32 位代码的寄存器，选中的是它们就不用保存，低 8 个寄存器的值放进 r14、r15（故障修复按 `X86_RESTORE_COPY` 取回）。此前 AMD 宿主（`vendor_amd`）上每条 x87 指令都会在 ESP-144 处写下两个宿主寄存器的值，compat_fuzz 的 `s` 在 AMD EPYC 9754 上几乎每例都不同（Intel 宿主不生成这段代码，所以看不到；在 Intel 上让 32 位代码也生成它可以复现）。32 位代码没有红区，原生运行时 ESP 以下除程序自己和栈上的信号帧外没有人写；翻译后的代码也不写。
- **块标识**：32 位代码块的标识是 EIP 加第 63 位（`X86_COMPAT_KEY_BIT`，不是规范地址，不会与任何 64 位 RIP 相同）。查表键、块桶、直接跳转链接、cell 都按标识；读 guest 字节、页监视、失效范围按地址（`block_start`、`x86_rip_address`）。线程当前的块标识由 CS 决定（`thread_block_id`），`saved_rip` 始终是 guest 的 EIP。
- **模式切换**（`x86_64_system.c`）：远 CALL/JMP（含 9A/EA）、RETF、IRET 可以到 `0x23`；进入 32 位代码时 guest 的 r8–r15 存进 `X86ThreadState.compat_high`，其余寄存器只留低 32 位，离开时 r8–r15 还原。信号帧（`x86_shadow_save_context`）里 CS 为 `0x23`、r8–r15 为 guest 的值；sigreturn 回到 CS `0x23` 继续执行 32 位代码。宿主寄存器（`load_host_registers`：kick、故障）不改 CS 和其余段寄存器（宿主的 FS、GS 选择子是 0，客户的 GS 指向它的 TLS 描述符），32 位代码里也不改 `compat_high`。调度器回到 32 位代码时经 r11 跳转（`shadow_entry.S`，`L_x86_restore_compat`），不在 guest 栈下方暂存。64 位代码不再能把 RSP 的高 32 位带过 32 位代码：Wine 的 32 位代码运行在低 4GB 的栈上，回到 64 位时调度器仍在那个栈下方暂存。
- **引擎模拟**（`X86_SYSTEM_COMPAT`）：DAA、DAS、AAA、AAS、AAM、AAD（`arch/x86_64/bcd.h`，未定义的标志按 guest 的厂商，37-ir.md 第 11.6 节）、SALC、INTO、BOUND、ARPL、LES、LDS、LSS、段寄存器的 PUSH/POP（32 位操作数的 PUSH 按 guest 的厂商写槽：Intel 只写低 16 位、高半保持原样，AMD 零扩展成 32 位，37-ir.md 第 11.6 节第 4 条）、带嵌套层的 ENTER；`INT 0x80`：宿主声明 `X86ShadowHost.ia32_syscalls` 时（Linux worker）是 IA-32 进程的系统调用，引擎置 `X86ThreadState.ia32_call` 交给宿主，由 core 的 IA-32 系统调用层回答（[57-ia32.md](57-ia32.md)）；否则只答 `set_thread_area`（Wine 从 64 位代码分配 32 位 FS 选择子）。
- **偏差**：段界限和 FS、GS 以外的段基址不起作用，DS 为空选择子时照常访问；16 位寻址（32 位代码里的 0x67）和 66 前缀的栈操作、近转移是 SIGILL。
- **32 位代码看不到的寄存器**：xmm8–15、ymm8–15 与 zmm8–15 的高位、zmm16–31 属于 64 位代码（Wine 的）。VZEROUPPER、VZEROALL 降为 xmm0–7 上的 VEX.128 指令；FXSAVE、XSAVE、XSAVEOPT、XSAVEC 由引擎让 CPU 对镜像副本执行，再还原 32 位代码不写的字节；FXRSTOR、XRSTOR 加载后保留这些寄存器（`keep_wide_registers`）。VEX/EVEX 的 W 在 32 位代码里对通用寄存器宽度无效的指令（BMI1/2、VMOVD、VPINSRD、VPEXTRD、转换）降低时清掉 W。例外按 guest 的厂商：AMD 的 CPU 在 32 位代码里拒绝 VEX.W1 的 VPEXTRD、VPINSRD（#UD，Zen 4c 上 compat_fuzz 实测；别的 W1 形式它也当 W0 执行），guest 是 AMD 的时翻译成 SIGILL（`x86_compat_invalid_on_amd`，37-ir.md 第 11.6 节）。
- **自修改代码**：写到正在执行的块中当前指令之后的代码时，该页的代码作废，写指令从头单独重跑（`X86ThreadState.single_rip`），之后的代码按新字节翻译，与 CPU 一致。已转为"进入时校验"的页（watch.h）不触发写故障，这种写要到下次进入块才生效：所以进程一旦在受监视的页上出现这种写，就不再有校验页（`shadow_watch_no_check`，已校验的页回到监视）；`ELFRUN_SHADOW_CHECKED=0` 一开始就关掉校验页，供排查。只在校验页上第一次出现的这种写仍看不到。
- **已知差别**：64 位代码原样执行的 FXSAVE、XSAVE（glibc 惰性绑定每次都用，留在快路径上）镜像里的 FIP 是翻译后代码的地址（信号帧、FNSTENV、FNSAVE 和 32 位代码的这些镜像是客户指令的地址：`x86_shadow_guest_fip`；AMD 的客户由退出时的 FNSTENV 保住 FOP、FIP、FDP，FCS、FDS 按规则写，见 [37-ir.md](37-ir.md) 第 11.6 节）；XRSTOR 把 SSE/AVX 状态初始化而 64 位代码的宽寄存器非零时，该部件记为在用（CPU 记为初始），之后的 XSAVE 会写出这个部件；没有 `ia32_syscalls` 的宿主上 `INT 0x80` 只答 set_thread_area。
- **TF 单步**：客户的 TF 在 `X86ThreadState.guest_tf`，翻译后的代码不带 TF 运行（POPF 弹出带 TF 的值时交给引擎）。TF 置位时引擎一次翻译一条指令（瞬时块），执行完发 SIGTRAP（TRAP_TRACE，trapno 1，si_addr 为下一条），PUSHF、POPF 由引擎读写 TF，REP 串指令每次迭代陷阱一次，SYSCALL 和 INT 0x80 之后不陷阱（与 Linux 一致）；64 位和 32 位代码相同（`tests/linux/step.c`）。
- **AC 对齐检查标志**：客户的 AC（RFLAGS 第 18 位）同样由引擎保存在 `X86ThreadState.guest_ac`，翻译后的代码不带 AC 运行（POPF 弹出带 TF 或 AC 的值时交给引擎）。原因：宿主 CPU 一旦带 AC，引擎自己的非对齐访问也会触发 #AC；Linux 宿主能在 `BUS_ADRALN` 里清掉 AC 重试（于是客户的 AC 被悄悄丢掉，PUSHF 读不回），Windows 则在任何向量化异常处理程序运行之前就结束进程（在真机上实测：0x80000002）。AC 置位期间引擎一次运行一条指令（与 TF 同一套机制，但不发 SIGTRAP），PUSHF、IRET、信号帧、SYSCALL 的 R11 都带上它。**未做**：不检查客户的对齐（Linux 下会发 SIGBUS/BUS_ADRALN）；AC 长期置位的程序会很慢。只有 `protect_exec` 的原生页上客户的 POPF 能让宿主带 AC，Linux 宿主的 `BUS_ADRALN` 处理留给它（`code-alignment-flag`、`code-alignment-flag-kept`）。
- **差分测试**：`tests/linux/compat_fuzz.c` 按种子生成随机 32 位代码，宿主内核原生执行与 worker 翻译执行逐例比对寄存器、标志、x87/向量状态、写过的内存、64 位侧寄存器与信号帧；`trunc=`、`dump`、`data` 把差别缩小到一个单元。种子 20–80（各 300 例，avx512，`skip=int80,xsave`）只找到一处：嵌套层大于 1 的 ENTER（引擎模拟）先读完要复制的帧指针再压栈，帧在栈顶时复制了旧内存，CPU 读的是刚压进的值；已改为按 CPU 的次序边读边压（`tests/linux/compat.c` 的 stack 例）。GitHub 托管的一台没有 AVX-512 的机器上（`isa=avx2`）种子 1 的第 383 例不同：ENTER 分出帧后 VPERMD 读 [ESP]，读到的是出口桩此前留在 ESP 以下的返回地址和 guest 寄存器（宿主地址，随 ASLR 变）；`isa=sse` 的第 292 例同理。出口改成不写栈（见上），比对也加严：一例跑完且没有调用 64 位代码时，`s` 哈希整个栈而不只是 ESP 以上（处理函数都在备用栈上，原生运行时 ESP 以下只有程序自己写），尾声在远跳回 64 位代码前把 ESP 移出栈区。改之前种子 1、4–9 每种 isa 每 400 例有 250–300 例不同，改后为零。64 位代码仍可能把数据留在红区以下（设计如此，信号帧也会落在那里），所以调用了 64 位辅助函数的例子仍只比 ESP 以上。
- **测试**：`tests/linux/compat.c`（算术、栈、间接转移、字符串、老指令、x87/SSE、LOOP、经 FS 的 TLS、32 位代码里的故障和信号、自修改代码、32 位与 64 位互调）先在宿主内核上原生跑，worker 的输出逐行比对（`tests/linux/run.sh` 的 `shadow-compat`，宿主 CPU 和 x86-64-v2 各一遍）；`tests/linux/escape.c` 的 `far_jmp_compat` 现在是一次往返。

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

> **进度（5.1）。** 差异表已写进附录（基于 `4250e78`，只读代码）。C 类差异 2 处，能力标志 1 到 2 个，闸门通过。附录同时记下了正文与代码不符之处（阶段 4 的线程和杂项 syscall 没有迁走；aarch64 影子引擎的线程状态在宿主 x28，不用 x18；`macos/guest_code.c` 属原地引擎），以及 `engine/shadow/aarch64.c` 的设计、迁移顺序和测试。下面关于 `gs:[0x30]` 的一段已由 x86-64 的进度注取代；aarch64 没有对应的问题。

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
3. **macOS 接入。** `macos/fixed_native.c` 删除同样的十组函数。这是风险最大的一步，单独提交，按 `tests/perf/README.md` 复测。

骨架里"翻译单元"的抽象要同时容纳按页和按块两种粒度：查找表的键是 guest PC，值是影子地址；淘汰和失效按 guest 地址范围进行。翻译器在 `ShadowTranslateResult` 里报告这个单元覆盖的 guest 地址范围。

**性能约束。** 间接跳转的快路径在汇编里，不经过骨架的 C 代码。骨架只在未命中、回填、失效时被调用。本步骤不得改变快路径的指令序列；每一步之后对比 `tests/perf/README.md` 里的指标，下降超过 2% 就停下来查原因。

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
    const Engine *engine = engine_for(abi, config->engine);  // 影子引擎
    kernel_process_bind(process, abi, engine);
    return kernel_exec_initial(process, config->argv, config->envp);     // 不返回，直到进程退出
}
```

**做什么。**

1. 新增 `worker/main.c`，内容如上。
2. 每个宿主提供 `host/<name>/worker_entry.c`：解析启动参数和环境变量，填好 `WorkerConfig`（rootfs 的位置、挂载列表、标准输入输出、是否在实例里），调用 `worker_main`。沙箱相关的初始化（macOS 上与 launcher 的握手，Windows 上 AppContainer 内的初始化）留在这里。
3. `macos/worker.c`、`windows/worker.c`、`windows/aarch64_worker.c` 删除。
4. **Windows 的两个 worker 合并成一个可执行文件的源码**（已做，见 06-hosts.md 6.5）：guest 架构由 ELF 头决定，不再由"编译的是哪个 worker"决定。一个宿主架构的构建产物只链接它能运行的翻译器（ARM64 宿主链接 `arch/aarch64`，x64 宿主链接 `arch/x86_64`）。跨架构翻译不在本计划范围内，但到这时它只是"再链接一个翻译器"。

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

> **进度（Windows x64 worker）。** 故障和 kick 已接上，走与 Linux 相同的引擎路径：
>
> - **故障**：`windows/worker.c` 的 VEH（`shadow_exception`）只做翻译：写监视交给 `x86_shadow_write_fault`；单步陷阱只清掉 TF 继续（引擎在 Windows 上不单步，踢经分流线程 `x86_shadow_divert_threads`）；其余异常由 `exception_of` 把 Windows 异常记录翻成处理器异常（`X86Exception`：#DE、#BP、#UD、#GP、#PF、#AC、浮点），交给 `x86_shadow_catch_exception`。由异常得出信号号、`si_code`、`si_addr` 的规则（MAPERR 和 ACCERR 按 guest 内存映射区分，#GP 是 `SI_KERNEL`，#BP 报在指令之后）在引擎里（`exception_signal`），按 Linux 的陷阱处理函数写；Linux worker 的宿主信号已经带着内核给的这些值，仍走 `x86_shadow_catch_fault`。两条路都在安全点由宿主的 `safe_point` 调 `kernel_signal_fault`。`windows/` 里没有 Linux 信号号。顺带修了引擎的两处：`si_addr` 是宿主 PC 的故障（SIGILL、SIGFPE）在安全点换成 guest 指令的地址；`x86_shadow_write_fault` 曾把第 0 页当成刚释放的写监视页（空槽是 0），访问地址 16 的写在 Windows 上因此无限重试，这就是 wine 下 SIGSEGV 处理函数"挂住"的原因。
> - **kick**：`windows_threads_set_kick` 挂在 `windows_thread_interrupt` 上。`kick_thread` 先 `x86_shadow_request_safe_point`，线程在 worker 自己的代码里（系统调用中、尚未进入 guest）就到此为止，它回 guest 之前会经过检查；否则（最初的做法）`SuspendThread`、`GetThreadContext`、`x86_shadow_steer`、`SetThreadContext`、`ResumeThread`。现在不再单步：`kick_thread` 只置请求并叫醒分流线程，分流线程暂停目标线程、拆掉它所在块的链接（`x86_shadow_divert_threads`），线程在下一个块的出口回到调度器取走安全点；单步异常的帧会写在 guest 的 RSP 以下，可能盖掉相邻 Go 协程的栈（`host/win32/shadow_x86_64.c` 第 628 行附近）。写监视的 VEH 返回前自己也查一次请求。没有选"在块入口和回边检查标志"的协作式方案：它让每个 guest 循环多一次内存读取，而挂起线程在 Windows 和 wine 上都可用（wine 用宿主信号实现挂起，与 Linux worker 的做法相同）。
> - **已知的差距**：Windows 在线程当前的栈上分派异常，也就是 guest 的栈，guest 红区（RSP 之下 128 字节）里的内容会被覆盖；陷阱（`int3`）的处理函数返回后，叶函数若在红区里留了数据会读到坏值。guest 栈溢出时 Windows 无法分派异常，所以 `SA_ONSTACK` 的栈溢出处理不可用（栈未溢出时备用信号栈正常工作）。翻译代码里没有处理函数的故障按信号的默认动作结束进程（退出码是 `windows_signal_exit_code`，父进程看到被信号结束），不再是退出码 139/132。

**不做的事。** 不实现"Windows 进程之间"的信号。Windows 上 guest 进程之间发信号需要实例服务，见阶段 7。本步骤完成后，进程给自己发信号、线程之间发信号、定时器信号、故障信号、终端产生的 `SIGINT` 可用。

**完成标准。**

- 回归套件里 `signal.*` 的用例在 Windows 上通过；gVisor 的 `sigaction`、`sigaltstack`、`sigreturn`、`kill`（对自身）、`alarm`、`itimer`、`fault` 套件在 Windows 上的失败名单与 macOS 一致。
- `windows/` 或 `host/win32/` 里没有任何 Linux 信号号和信号帧结构。

### 5.5 原地执行退役

原计划把 macOS 和 Windows x64 的原地执行整理成 `Engine` 的一份实现，与影子引擎在运行时选择。这个计划取消：原地执行退役，guest 代码一律经翻译引擎执行，理由、能力盘点和进度在 [01-engines.md](01-engines.md)。

- **Windows x64。** 模式 (i)（`find_profile`、陷阱改写、`handle_trap`）已删除，`ELF_RUNTIME_X86_SHADOW` 随之删除。只有一个构建 `windows/build_x86_64.sh`，产出 `elfrun.exe`（及测试用的 `elfrun-engine-test.exe`），回归套件运行它。
- **macOS。** 构建期 profile（路径 1）、原地 rebase（路径 3）和静态 PIE 的原地执行（路径 4，`map_image`、`enter_guest`、`dispatch_syscall`，以及 `guest_code.c`、`guest_jit.c`、`syscall_entry.c`、`entry.S`、`jit_alias.c`）都已删除，`macos/worker.c` 只装入影子引擎。
- **双映射 JIT。** 同一共享对象的 RW 和 RX 两个别名：从共享可执行映射翻译的代码不算不可变，翻译时把可写共享映射写保护，写任何一个就丢弃全部共享代码（`engine/shadow/x86_64.c` 和 `macos/fixed_native.c` 的 `arm_shared_locked`，01-engines.md"退役的进度"）。x86-64 有 `tests/linux/smoke.c` 的 `code-dual-mapped`；aarch64 只编译过。
- **完成标准。** 前两条已做到。尚待在 Apple Silicon 上确认：回归套件的失败名单不增加，`rewrite.elf-jit-alias-aarch64`、`rewrite.elf-jit-inflight-aarch64` 在影子引擎上通过（[90-known-defects.md](90-known-defects.md)"原地执行退役之后"）。

**后续（性能，来自删除的原地双映射实现，01-engines.md"JIT 改写代码的代价"）。** 都不影响正确性，这次没有移植：

1. **按共享对象记录别名。** 今天的失效是全局的：一旦有共享可执行代码，每个可写共享映射都被写保护，写任何一个都丢弃全部共享代码，重译时再全部武装。改为按对象（文件的 dev/ino，memfd 的身份）记录哪些可写映射是哪些可执行映射的别名，只保护和失效同一对象的映射；写别处的共享内存（共享环形缓冲、数据库页）就不再付代价。`mm_map` 已经知道映射的文件，记录要放在 `GuestRegion` 旁或 core 的映射表里，两种架构共用。
2. **经另一个视图重放写入，不解除保护。** 写故障时解码存储指令，经一个不受保护的宿主视图（同一对象的第二个宿主映射）写入，页保持只读，下一次写照样被看见。省去"解除保护、整页失效、重新武装"的来回；JIT 交替写和执行时这是主要代价。需要每个架构的存储指令解码（原实现是 aarch64 的 `guest_jit_store`，只解码单寄存器的存储，`STP` 这样的形式让 guest 收到 `SIGSEGV`；移植时要覆盖全部形式，否则不如今天的做法），以及宿主上的第二个视图（Darwin 的 `mach_vm_remap`，Linux 的 memfd 再映射一次，Windows 的 section 视图）。
3. **按 4 KiB 子页发布带版本的翻译。** 16 KiB 的页里只失效写到的子页；旧版本被正在执行它的线程持有，调用返回后再回收，所以不需要停下其他线程。aarch64 的 16 KiB 页上收益最大；x86 的页本来就是 4 KiB。

## 本阶段完成后的状态

- 一个引擎：影子翻译（按需逐块；AOT 已退役，见"AOT 退役"），一个骨架、两个翻译器。一个 worker 入口。
- 增加一个宿主不需要写引擎代码；增加一个 guest 架构不需要写宿主代码。
- 三个宿主和架构的组合（Darwin 上的 aarch64、Win32 上的 aarch64、Win32 上的 x86-64）在功能上的差异只来自宿主原语的能力，例如 Windows 没有 `fork`。

## 附录：5.1 的差异表

对比基于提交 `4250e78`，只读代码，没有在 macOS 或 Windows ARM64 上运行任何程序。按函数名定位；括号里的行数是这个提交的。

| 文件 | 行数 | 与 aarch64 影子引擎的关系 |
| --- | --- | --- |
| `macos/fixed_native.c` | 1239（正文写 1714） | 引擎适配、装载、`execve` 复位、线程、故障，以及阶段 4 没有迁走的若干 syscall |
| `windows/aarch64_worker.c` | 779（正文写 738） | 引擎适配、装载、线程，以及仍经 `GuestOperation` 的 syscall |
| `engine/shadow/aarch64.h` | 45 | 只有 `aarch64_shadow_save_context` 和 `_load_context` 两个内联函数，已被两个 worker 共用 |
| `macos/guest_code.c` | 583 | **不属于影子引擎**，见下文第 4 条（已随原地执行删除） |

### 正文与代码不符之处

1. **"阶段 4 已经迁走"的表不成立。** 信号那一行成立（`fn_dequeue_signal_locked` 等已不在 `fixed_native.c`）。线程和杂项两行不成立：`fn_clone_thread`、`fn_thread_start`、`publish_tid`、`writable_tid`、`fn_sysinfo`、`fn_affinity` 仍在 `fixed_native.c`。`aarch64_shadow_handle_syscall`（macOS）自己回答 `set_tid_address`（96）、`set_robust_list`/`get_robust_list`（99、100）、`gettid`（178）、`sched_getaffinity`（123）、`sysinfo`（179）、`clone`（220，含 fork 和建线程）和 `ppoll`（73）的一个特例，还自己处理线程退出（robust list、`clear_tid`、futex 唤醒）。Windows ARM64 的 syscall 仍经 `GuestHost`/`win_operation` 的 `GuestOperation` 分支，所以 M3 的"`GuestOperation` 删除"对这个 worker 没有达到。这些都是 kernel 语义，不是引擎差异，不计入闸门（见下文"不计入闸门的部分"），但它们决定了 `aarch64_shadow_handle_syscall` 本阶段还不能进引擎。
2. **正文现状表的"写监视"一行配错了函数。** Windows 一侧没有 `handle_write_watch_fault` 的对应函数，写故障的处理直接写在 `win_veh_handler` 里；`page_is_immutable` 两边都有，与写监视无关。fork 后的重建不在 `fixed_native.c:1434`，在 `aarch64_shadow_handle_syscall` 的 `case 220` 里。
3. **每线程指针。** 正文目标表写 aarch64 用 x18。影子引擎不用 x18，也不用任何宿主 TLS：进入 guest 后线程状态一直在宿主 x28（`shadow_entry.S`，guest 的 x18、x26..x28 虚拟化在 `virt_x` 里）。所以 aarch64 不需要 `SHADOW_LOAD_THREAD_STATE` 之类的宏，快路径里也没有宿主名字。x18 是 macOS 原地执行路径的约定。只有宿主的异步信号处理函数要从宿主线程找到线程状态，macOS 现在用 `darwin_guest_thread_current()`，也可以直接从 ucontext 读 x28。
4. **`macos/guest_code.c` 不是这个引擎的一部分。**（已随原地执行删除。）它是原地执行路径（当时的路径 1 和 4）的代码缓存：每条 guest 指令 8 个字的槽、自己的 veneer 和门，不调用 `arch/aarch64/shadow_emit.c`，调用者是 `macos/worker.c`。它归 5.5。但它的写监视和宿主作用域（`watch_source`、`release_watch`、`guest_code_host_enter/leave/block/unblock`、`guest_code_write_fault`）与 `fixed_native.c` 里的几乎逐行相同，是第三份；见下文"x86 与 aarch64 共用骨架"。
5. **`arch/` 里有宿主名字。** `arch/aarch64/shadow_abi.h` 用 `#ifdef __APPLE__` 选 `FN_PAGE_SHIFT`（14 或 12）和符号前缀 `FN_SYM`。页大小必须是编译期常量（快路径的 `ubfx` 直接用它），但应当由构建传入（`-DAARCH64_SHADOW_PAGE_SHIFT=14`），而不是由宿主宏推出。符号前缀是目标文件格式的事，可以留着。

### 差异表

类别：**A** 宿主原语（进 `AArch64ShadowHost`）；**B** 一边有的功能（进引擎；需要时由宿主能力标志控制）；**C** 行为不同且说不清原因（报告）。另有两类不计入闸门：**=** 行为相同、只是实现版本不同（合并时取较新的一份）；**K** 不属于引擎（kernel 语义，阶段 4 的残留）。

| # | 职责 | macOS（`fixed_native.c`） | Windows（`aarch64_worker.c`） | 差异 | 类别 | 合并后 |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 代码银行的结构 | `DarwinCodeBank` | `WinCodeBank` | 字段相同；都是 64 MiB、从不释放、没有数量上限 | = | 引擎 |
| 2 | 分配银行 | `allocate_bank`：`mmap(RWX \| MAP_JIT)`，头部先建在栈上再 `jit_publish` | `allocate_bank`：`VirtualAlloc(PAGE_EXECUTE_READWRITE)`，头部原地建，`FlushInstructionCache` | 分配和写入代码的方式 | A | `allocate_code`、`code_write_begin/end`、`flush_code` |
| 3 | 页表下标 | `table_index` | `table_index` | 无 | = | 引擎 |
| 4 | 已翻译页的查找 | `page_buckets`（4096 桶，`next_in_bucket`） | 遍历所有银行的所有页（`next_in_bank`） | 结果相同（都是最新的匹配版本），Windows 是 O(已翻译页数) | = | 取 macOS |
| 5 | 淘汰一页 | `evict_page_from_table`，计 `invalidated_pages` | 同名，不计数 | 只差统计 | = | 取 macOS |
| 6 | 按范围失效：回填撤销 | `fixed_native_invalidate`：成批时只切一次 `pthread_jit_write_protect_np`，`sys_icache_invalidate` | `invalidate_range_locked`：直接写，`FlushInstructionCache` | 写代码的方式 | A | 同 2 |
| 7 | 按范围失效：大范围 | 范围超过表大小时扫表（`FN_TABLE_SIZE` 项） | 总是逐页循环；`munmap` 几 GiB 的保留区要循环上百万次 | 结果相同，Windows 慢 | = | 取 macOS |
| 8 | 按范围失效：写监视 | `drop_watch_range` 只清 `protected` 标志，不恢复宿主保护 | 对 `protected` 的页 `VirtualProtect(PAGE_READWRITE)` 后清标志 | macOS 依赖调用者紧接着重设保护（`darwin_guest.c` 里每个 `exec_invalidate` 后面都是 `mmap(MAP_FIXED)`、`mprotect` 或 `munmap`）。原因可解释，但 `core/mm/mm.c` 的 `mm_advise` 在 `exec_invalidate` 之后调 `host->advise`，POSIX 的 `MADV_DONTNEED` 不改保护：macOS 一旦改用 `core/mm/mm.c`，被监视的页会保持只读而监视表认为它已打开，guest 写它就会无限重试（`handle_write_watch_fault` 对未保护的监视页返回"已处理"） | 可解释 | 取 Windows 语义：失效时恢复宿主保护 |
| 9 | 失效从哪里来 | 登记 `ExecHooks`（`invalidate`、`host_block`、`host_unblock`），由 `core/mm/mm.c` 和 `darwin_guest.c` 调用 | 不登记 `ExecHooks`；在 `win_operation` 的 `GUEST_MMAP/MPROTECT/MUNMAP/MREMAP/MADVISE` 里直接调 `invalidate_range_locked` | Windows ARM64 还没移植到 `ExecHooks`。副作用：`windows/memory.c` 已经走 `core/mm/mm.c`，那里的 `exec_invalidate` 在这个 worker 上是空操作；`translates_all` 为 0，guest 的 `PROT_EXEC` 映射在宿主上也是可执行的 | = | 引擎登记 `ExecHooks`，删除 `win_operation` 里的显式调用 |
| 10 | `mmap(MAP_FIXED)` 的失效时机 | 映射**之前**（`core/mm/mm.c` 的 `mm_map`、`darwin_guest.c`） | 映射**之后**（`win_operation` 的 `GUEST_MMAP`：先 `windows_mmap`，再 `invalidate_range_locked`）。按 #8，失效会把原来被监视的页 `VirtualProtect` 成 `PAGE_READWRITE`，覆盖新映射的保护：`MAP_FIXED` 映射成 `PROT_READ` 的页在宿主上可写，guest 写它不会得到 `SIGSEGV` | C1 | 按 #9 改走 `ExecHooks` 后自然消除；给 Windows 加回归用例 |
| 11 | 武装写监视 | `arm_watch`：`ELFRUN_CODE_WRITE_WATCH=0` 可关；有宿主作用域打开时（`host_writers` 非 0）不武装 | `arm_watch_locked`：总是武装 | 开关和宿主作用域，见 #13 | B | 引擎；开关进 `AArch64ShadowHost.watch_enabled` |
| 12 | 写故障 | `handle_write_watch_fault`：页在监视表里但 guest 无写权限，返回 0（真正的故障）；页已被另一个线程打开（`!protected`），返回 1 重试；否则 `release_watch`（先淘汰再 `mprotect`）并计数 | `win_veh_handler` 内联：只匹配 `protected` 的监视页；找不到就 `EXCEPTION_CONTINUE_SEARCH` | 两个线程同时写同一个被监视页：第二个线程拿到锁时页已打开，Windows 不认这个故障，进程以未处理的访问违例结束。代码和提交里都没有说明 | C2 | 取 macOS |
| 13 | 宿主作用域 | `fixed_native_host_enter/leave/block/unblock`：宿主内核要直接写 guest 内存的 syscall 前打开所有监视页，期间不武装新监视；`aarch64_shadow_handle_syscall` 用一张 syscall 号表决定哪些调用需要 | 无 | 原因可解释：macOS 把 guest 指针直接交给 `read(2)` 等，内核写只读页得到 `EFAULT` 而不是信号；Windows 的读写经 `core/file_io.c` 的 `guest_stream_rw` 中转缓冲区，最后一步是用户态 `memcpy`，写故障能被 VEH 接住 | B | 引擎提供机制（`aarch64_shadow_host_enter/leave`，以及 `ExecHooks.host_block/unblock`）；哪些 syscall 需要由调用者决定，不需要能力标志。号表本身违反设计约束 4，留在 macOS worker，等阶段 2 的描述表带上这个属性 |
| 14 | 写故障的识别 | `fn_signal_handler`：`SIGSEGV/SIGBUS` 且 ESR 为来自 EL0 的数据中止、WnR、权限错（DFSC 0x0c..0x0f） | `EXCEPTION_ACCESS_VIOLATION` 且 `ExceptionInformation[0] == 1` | 宿主的故障上报 | A | 宿主把它解码成 `AArch64ShadowFault`，交给引擎 |
| 15 | 宿主地址到 guest 地址 | `host_to_guest_fault_addr`：落在保留窗里就减 `fixed_bias` | 同样的换算写在 VEH 里，多判一次 `redirect_low_window` | 等价（Windows 的 `redirect_low_window` 为 0 时 `reservation_size` 也为 0） | = | 引擎 |
| 16 | 页是否不可变 | `page_is_immutable` | `page_is_immutable` | 无 | = | 引擎 |
| 17 | 翻译一页 | `translate_page_locked`：`redirect_low_window = (fixed_bias != 0)`，`jit_publish` | 同名：`redirect_low_window` 是单独的变量（Windows 能把固定地址程序直接映射在原地址时 `fixed_bias` 和它都为 0），`memcpy` 加 `FlushInstructionCache` | 只差写代码的方式；两种 `redirect_low_window` 的取法在所有到达的状态下相同 | A | 同 2；`fixed_bias` 由装载者告诉引擎 |
| 18 | 取得影子地址 | `enter_guest_pc_locked` | `enter_guest_pc_locked` | 无 | = | 引擎 |
| 19 | 间接跳转未命中 | `aarch64_shadow_resolve_indirect` | 同名 | 只差致命错误的出口（见 #22） | = | 引擎 |
| 20 | 直接跳转回填 | `aarch64_shadow_resolve_direct`：写前后切 `pthread_jit_write_protect_np` | 同名：直接写 | 写代码的方式 | A | 同 2 |
| 21 | 陷入 | `aarch64_shadow_handle_trap` | 同名 | 退出码相同（132、133、132） | = | 引擎 |
| 22 | 致命错误 | `fatal_guest_stop`：写 `diagnostic_fd`，打印统计，`_exit(128 + sig)` | `fatal_stop`：写 `stderr`，`ExitProcess(code)` | 输出位置和统计 | A | `AArch64ShadowHost.fatal` |
| 23 | 统计 | 计数并在 `report_stats` 打印（`ELFRUN_SYSCALL_STATS`） | 计数但从不打印 | 只差打印 | = | 引擎计数，`aarch64_shadow_stats()`；打印留在宿主 |
| 24 | 线程状态 | `allocate_thread_state`：`posix_memalign`，分发栈和信号栈各 `mmap` 一块 | `alloc_thread_state`：`_aligned_malloc`，分发栈 `VirtualAlloc` | 分配方式；macOS 多一个 `sigaltstack` 用的信号栈 | A | 分配留在 worker；引擎的 `aarch64_shadow_thread_init` 只填 `dispatch_sp`、`fixed_bias`、`table_base` |
| 25 | 进入 guest | 先 `pthread_jit_write_protect_np(1)` 再 `aarch64_shadow_enter_asm` | 直接 `aarch64_shadow_enter_asm` | 每线程的 W^X 状态 | A | 同 2（`code_write_end` 在 Windows 是空操作） |
| 26 | 异步信号跳板的回调 | `aarch64_shadow_handle_async_signal`：`deliver_signals`（`kernel_signal_deliver`）后继续 | 同名：只重新进入，不投递 | Windows 没有让运行中的线程停下的手段，没有人会把它导到这个跳板 | B | 引擎总是投递；Windows 在 5.4 之前不会到达这里，不需要标志 |
| 27 | 中断运行中的线程 | `interrupt_guest`（`DarwinSignalEngine.interrupt`）：在精确的指令边界（`find_shadow_guest_pc_exact`）把 ucontext 的 PC 改到异步信号跳板（`divert_to_signals`） | 无 | 同 26 | B | 查找和改目标进引擎（`aarch64_shadow_interrupt`）；"让线程停下"是宿主原语（`pthread_kill` 对 5.4 的挂起线程），宿主没有时不调用 |
| 28 | 故障交给 guest | `fn_signal_handler`：PC 在影子代码里（`find_shadow_guest_pc`）、guest 有处理函数且没屏蔽，就 `kernel_signal_post` 并导到异步信号跳板；否则 `terminate_by_signal` | 无：非写监视的故障一律 `EXCEPTION_CONTINUE_SEARCH` | Windows 没有故障信号（正文 5.4 第 3 步） | B | 引擎（`fault.c` 的分类），不需要标志：Windows 的 VEH 同样能改 `ContextRecord->Pc` |
| 29 | XNU 的 `SIGBUS` | 权限错在 XNU 上报成 `SIGBUS`，按 guest 的区域表改成 `SIGSEGV`（`SEGV_ACCERR` 或 `SEGV_MAPERR`） | 无 | 触发条件是 XNU 特有的；按区域表分出 `MAPERR`/`ACCERR` 是 Linux 语义，两个宿主都需要 | A（触发）加 B（分类） | 宿主报告访问类型和"是否越过文件末尾"，引擎按区域表分类 |
| 30 | fork 之后 | `case 220` 的子进程分支：`MAP_JIT` 不跨 fork 保留，重新初始化锁、清表、丢弃银行（不 `munmap`）、清监视和回填、重置宿主作用域计数 | 没有 fork | 一边有的功能 | B | 引擎的 `aarch64_shadow_fork_child`，受能力标志 `AARCH64_SHADOW_HOST_FORK_DROPS_CODE` 控制 |
| 31 | execve 之后 | `fixed_native_reset`（清表、释放页、银行用量归零，另外 `munmap` guest 内存）和 `exec_pending`（`handle_syscall` 末尾清寄存器、从新入口进入） | 没有 execve | 一边有的功能；`munmap` guest 内存是 mm 的事 | B | 引擎的 `aarch64_shadow_reset_all`；不需要标志（Windows 不调用）。注：`fixed_native_reset` 只 `free(p)`，漏释放 `snapshot`、`offset_map`、`stub_pcs` |
| 32 | 锁 | `engine.lock` 是 worker 传进来的进程锁（`pthread_mutex_t`） | `win_engine.lock`（`SRWLOCK`），同时是进程锁，`KernelBlockHooks` 阻塞时释放它 | 两边都用进程锁，不像 x86 引擎有自己的锁 | A | `AArch64ShadowHost.lock/unlock`，必须是 kernel 阻塞时释放的那一把 |

### 不计入闸门的部分（K：阶段 4 的残留）

| 内容 | macOS | Windows |
| --- | --- | --- |
| 建线程 | `fn_clone_thread`、`fn_thread_start`（自己检查 clone 标志、写 tid） | `clone_thread`，经 `GUEST_CLONE_THREAD`（`core/` 已检查标志） |
| 线程和进程退出 | `handle_syscall` 末尾：robust list、`clear_tid`、`darwin_futex_wake`、线程计数 | `exit_guest`：`windows_thread_clear_tid`、`windows_thread_remove` |
| 线程相关的 syscall | `set_tid_address`、`set/get_robust_list`、`gettid`、`sched_getaffinity`、`sysinfo` 自己回答 | 经 `win_operation` |
| 快捷 syscall | `clock_gettime`（113）不保存上下文、不调 `kernel_syscall_exit`，所以这里不是信号投递点；也不检查 `enter_guest_pc_locked` 的返回值（为 0 时跳到地址 0） | 无 |
| `ppoll(0, 0)` | 有可投递信号时直接 `EINTR` | 无 |

这些在两个 worker 里写法不同，但都是 kernel 语义，合并引擎不需要统一它们：`aarch64_shadow_handle_syscall` 像 x86 一样留在 worker 里，只是把"取影子地址、进入"换成引擎的接口。它们由阶段 4 的剩余工作和 5.3 处理。

### 闸门判定

- **C 类 2 处**（#10、#12），都是 Windows 一侧的缺陷，修正方向明确（取 macOS 的做法），不阻碍合并。上限是 5。
- **能力标志 1 个**（`AARCH64_SHADOW_HOST_FORK_DROPS_CODE`，#30）。保守地把"宿主能否中断运行中的线程"（#26、#27）也算一个，是 2 个。上限是 3。其余一边有的功能（宿主作用域、execve 复位、故障交给 guest、异步投递）都由调用者是否调用决定，引擎里不需要分支。
- 可解释的行为差异 1 处（#8），合并时取 Windows 语义。

**结论：闸门通过。** 两份适配的差距和正文估计的一样小：引擎部分逐行对得上，差异集中在写代码的方式、故障的上报方式，以及 macOS 多出来的四个功能。比正文估计大的是 syscall 入口：它不是"阶段 4 之后应当相同"，而是两边都还带着 kernel 语义。这不影响引擎合并，但意味着 5.2 只能把引擎抽出来，`aarch64_shadow_handle_syscall` 要到阶段 4 收尾后才能进骨架。

### 设计：`engine/shadow/aarch64.c`

照 `engine/shadow/x86_64.c` 的形状：一个与宿主无关的模块，宿主原语经一个结构体传入；汇编回调的符号由引擎定义，系统调用回调由 worker 定义。

#### 宿主原语

```c
// engine/shadow/aarch64.h
enum {
    // fork 的子进程里代码银行不可用（Darwin：MAP_JIT 不跨 fork 保留）。
    AARCH64_SHADOW_HOST_FORK_DROPS_CODE = 1u << 0,
};

typedef struct {
    GuestMemory *memory;          // 区域表、guest_memory_data；引擎只读
    unsigned flags;
    int watch_enabled;            // 0 时不武装写监视（ELFRUN_CODE_WRITE_WATCH=0）
    int trace;

    // 可执行内存：size 字节，可读可写可执行（Darwin 是 MAP_JIT），失败返回 NULL。引擎从不释放。
    void *(*allocate_code)(size_t size);
    // 本线程开始和结束写代码，成对调用，不嵌套；结束后本线程能执行银行里的代码。
    // Darwin：pthread_jit_write_protect_np(0) / (1)。Win32：空操作。
    void (*code_write_begin)(void);
    void (*code_write_end)(void);
    // [address, address + size) 里新写的指令对所有核可见（clean D-cache 到 PoU，invalidate I-cache）。
    // 不负责其他线程的流水线：那由页的 generation 和快路径的 isb 负责（不变）。
    // Darwin：sys_icache_invalidate。Win32：FlushInstructionCache。
    void (*flush_code)(void *address, size_t size);
    // 一个 guest 页（FN_PAGE_SIZE）在宿主上只读或可读写。失败返回 -1；
    // 引擎在打开监视页失败时调 fatal（今天 macOS 的 release_watch 失败会 abort）。
    int (*protect_page)(uint64_t guest_page, int writable);
    // 进程锁：kernel 阻塞前释放、醒来后重新取得的那一把（KernelBlockHooks）。
    // 翻译、回填、失效、写故障都在它之下。
    void (*lock)(void);
    void (*unlock)(void);
    // 结束进程，不返回。guest_pc 和 address 是诊断用；linux_signal 决定退出码 128 + signal。
    _Noreturn void (*fatal)(uint64_t guest_pc, uint64_t address, int linux_signal, const char *reason);
    // 线程状态所属的任务（异步投递和故障信号需要）。
    KernelTask *(*task_of)(AArch64ThreadState *state);
} AArch64ShadowHost;
```

与 `X86ShadowHost` 的区别和理由：`protect_page` 返回错误（macOS 今天检查 `mprotect` 的结果）；锁是必选的且就是进程锁（两个 aarch64 worker 都如此，阻塞时的释放靠它）；x86 不需要 `code_write_*` 和 `flush_code`（x86 的指令缓存与数据一致，也不用 W^X 切换）；`task_of` 是因为 aarch64 的引擎要做 x86 引擎还没做的异步投递和故障信号。

#### 引擎接口

```c
int  aarch64_shadow_init(const AArch64ShadowHost *host);   // 登记 ExecHooks：invalidate、host_block、host_unblock
// 装载者确定低 4 GiB 窗口之后（进程开始和每次 execve）。bias 为 0 表示不重定向。
void aarch64_shadow_set_window(uintptr_t fixed_bias, uintptr_t reservation, size_t reservation_size);
void aarch64_shadow_thread_init(AArch64ThreadState *state, void *dispatch_sp);  // dispatch_sp、fixed_bias、table_base
void aarch64_shadow_lock(void), aarch64_shadow_unlock(void);
// 持锁。guest_pc 的影子地址，按需翻译；0 表示不可执行或翻译失败。同时刷新 state->seen_gen。
uintptr_t aarch64_shadow_enter_pc_locked(AArch64ThreadState *state, uint64_t guest_pc);
// 不持锁。取影子地址、code_write_end、aarch64_shadow_enter_asm。失败时 fatal。
_Noreturn void aarch64_shadow_run(AArch64ThreadState *state, uint64_t guest_pc);
// 宿主内核要直接写 guest 内存的调用前后（#13）。持锁。
void aarch64_shadow_host_enter(void), aarch64_shadow_host_leave(void);
// 宿主上报的故障。持不持锁都可以（引擎自己取）。
typedef struct {
    uintptr_t host_pc, host_address;
    enum { AARCH64_ACCESS_READ, AARCH64_ACCESS_WRITE, AARCH64_ACCESS_EXEC } access;
    int permission;     // 地址有映射但权限不允许（Darwin：DFSC 0x0c..0x0f；Win32：访问违例都算）
    int past_eof;       // 文件映射越过文件末尾，Linux 上是 SIGBUS
    int illegal, breakpoint;  // SIGILL / SIGTRAP 一类
} AArch64ShadowFault;
typedef enum { AARCH64_FAULT_RETRY, AARCH64_FAULT_REDIRECT, AARCH64_FAULT_UNHANDLED } AArch64FaultAction;
// RETRY：写监视命中，重新执行；REDIRECT：*resume_pc 是异步信号跳板，宿主把 PC 改过去；
// UNHANDLED：*linux_signal 是进程该死于的信号。
AArch64FaultAction aarch64_shadow_fault(AArch64ThreadState *state, const AArch64ShadowFault *fault,
                                        uintptr_t *resume_pc, int *linux_signal);
// 宿主让一个运行中的线程停下之后：PC 在影子代码的精确指令边界上且有可投递信号，就返回 1 并给出跳板地址。
int  aarch64_shadow_interrupt(AArch64ThreadState *state, uintptr_t host_pc, uintptr_t *resume_pc);
int  aarch64_shadow_guest_pc(uintptr_t host_pc, int exact, uint64_t *guest_pc);
void aarch64_shadow_reset_all(void);     // execve
void aarch64_shadow_fork_child(void);    // 仅当 flags 有 FORK_DROPS_CODE；子进程里、单线程时调用
AArch64ShadowStats aarch64_shadow_stats(void);  // pages、reused_pages、indirect_misses、direct_patches、invalidated_pages、write_watch_faults、bank_bytes
```

引擎定义汇编需要的 `aarch64_shadow_resolve_indirect`、`_resolve_direct`、`_handle_trap`、`_handle_async_signal`。worker 定义 `aarch64_shadow_handle_syscall`，和 x86 worker 的 `x86_shadow_host_syscall` 一样（x86 的跳板先进引擎的 `x86_64_shadow_handle_syscall`，getpid、gettid 在那里由 `core/syscall_fast.c` 直接回答，见 `refactor/perf-syscall.md`，其余才交给 worker）：保存上下文、取锁、交给 kernel、处理退出和 execve、`kernel_syscall_exit`、`aarch64_shadow_enter_pc_locked`。fork 子进程里重新初始化锁是宿主的事（锁是宿主的），`aarch64_shadow_fork_child` 只管引擎自己的状态和宿主作用域计数。

#### 从两个 worker 搬走的东西

| 搬进引擎 | macOS 来源 | Windows 来源 |
| --- | --- | --- |
| 银行、页、回填、监视的数据结构和 `shadow_table`、`page_buckets` | `DarwinCodeBank`、`FixedWatch`、`DirectPatch`、`engine` 的对应字段、`host_scopes`/`blocked_scopes` | `WinCodeBank`、`WinWatch`、`WinDirectPatch`、`win_engine` 的对应字段 |
| 银行和翻译 | `allocate_bank`、`table_index`、`page_is_immutable`、`translate_page_locked`、`enter_guest_pc_locked` | 同名 |
| 失效和监视 | `evict_page_from_table`、`release_watch`、`drop_watch_range`、`fixed_native_invalidate`、`arm_watch`、`handle_write_watch_fault`、`fixed_native_host_enter/leave/block/unblock` | `invalidate_range_locked`、`arm_watch_locked`、VEH 里写监视的那一段 |
| 汇编回调 | `aarch64_shadow_resolve_indirect/direct`、`_handle_trap`、`_handle_async_signal`（连同 `deliver_signals`） | 同名 |
| 故障和中断 | `find_shadow_guest_pc`、`find_shadow_guest_pc_exact`、`host_to_guest_fault_addr`、`fn_signal_handler` 里分类和"交给 guest"的部分、`interrupt_guest` 里查找和改目标的部分 | 无 |
| 复位 | `fixed_native_reset` 的前半（表、页、银行）、`case 220` 子进程分支里引擎的部分 | 无 |
| 线程状态的引擎字段 | `allocate_thread_state` 里 `fixed_bias`、`table_base` 两行 | `alloc_thread_state` 里同样两行 |

留在 worker：装载（`fixed_native_install`、`main`）、guest 内存的 `munmap`、线程结构和栈的分配、`sigaltstack`、`aarch64_shadow_handle_syscall` 及表 K 的全部内容、`report_stats` 的打印、信号处理函数和 VEH 的外壳（解码 ucontext 或 `EXCEPTION_RECORD`，改 PC）。

#### 翻译单元：同时容纳按页和按块（5.2）

两个翻译器的单元不同，而快路径直接读单元的记录：aarch64 的 `bank_indirect` 读 `AArch64ShadowPage` 的前 32 字节（`FN_PAGE_GUEST`、`_SHADOW`、`_OFFSETS`、`_GEN`），x86 的跳转点读银行里块头的 key。所以骨架不能拥有这些记录的布局，只能在它们后面附一段公共部分：

```c
typedef struct ShadowUnit {
    uint64_t guest_start, guest_bytes;   // aarch64：页和 FN_PAGE_SIZE；x86：块的 RIP 和长度
    uintptr_t shadow_start;
    size_t shadow_bytes;
    unsigned immutable : 1;
    struct ShadowUnit *next_in_page;      // 按 guest 页的索引，见下
    struct ShadowUnit *next_all;
} ShadowUnit;
// AArch64ShadowPage { 汇编可见的 32 字节前缀不变; ...; ShadowUnit unit; }
// X86Block          { ShadowUnit unit; ... }
```

- **查找**分两层。快表（aarch64 的 `shadow_table`、x86 引擎的查找表）属于翻译器，布局由汇编决定，骨架不碰；骨架只经翻译器的 `publish(unit)`、`evict(unit)`、`clear()` 改它。慢路径的精确查找是骨架的"guest 地址到单元"，返回单元后由翻译器求入口：aarch64 是 `shadow_base + offset_map[(pc - page) / 4]`（页内任何字都能进入），x86 要求 `pc == guest_start`。
- **失效按 guest 地址范围。** 骨架按 guest 页给单元建索引：aarch64 的单元正好一页，x86 的块最多跨两页（`x86_shadow_exec_region` 限 1024 字节）。失效时范围小就逐页查索引，范围大就扫全部单元，这就是 macOS 的 `fixed_native_invalidate` 今天的做法，对 x86 也比现在的"扫全部块加最小最大值预判"好。翻译器在 `ShadowTranslateResult` 里报告 `guest_start`、`guest_bytes`。
- **版本复用是 aarch64 自己的。** aarch64 按内容（`snapshot` 的 `memcmp`）复用同一页的旧版本，并靠 `generation` 和 `seen_gen` 让其他线程在第一次跳进新代码前执行 `isb`；x86 不复用，用块头 key 让格子失效。这些留在各自的翻译器一侧。

#### 快路径不动

- `arch/aarch64/shadow_entry.S` 和 `shadow_emit.c` 在 5.2 的第 2、3 步里一行不改。汇编依赖的只有：`AArch64ThreadState` 和 `AArch64ShadowPage` 前缀的偏移（`_Static_assert` 已在 `shadow_emit.h`）、`state->table_base` 指向的表、`aarch64_build_bank_header` 填的四个跳板、五个回调的符号名。引擎保持这些全部不变，`shadow_table` 只是从 worker 的 `static` 变成引擎的 `static`。
- 骨架的 C 代码只在未命中、回填、系统调用、陷入、失效、故障时进入，今天这些路径本来就要切到分发栈、保存全部寄存器、取进程锁；多出来的是经 `AArch64ShadowHost` 的间接调用（每次翻译几次），与翻译一页的成本相比可以忽略。
- 校验办法：迁移前后对 `shadow_entry.o` 和 `shadow_emit.o` 做 `objdump -d` 比对，应当逐字节相同；对同一个 ELF，`ELFRUN_SYSCALL_STATS` 打印的 pages、indirect_misses、direct_patches 应当相同（翻译和回填是确定的，多线程程序除外）。

#### 迁移顺序和测试

本阶段之后的执行者在其他代理对 `macos/*`、`windows/aarch64_worker.c`、`arch/aarch64` 的改动合入后再开始，按下面的顺序，每步单独提交。

1. **只加文件。** 新增 `engine/shadow/aarch64.c`，内容是 Windows 一侧函数的搬移（Windows 的版本更短，且没有 `ExecHooks` 和宿主作用域的牵连），把 Win32 调用换成 `AArch64ShadowHost`；还不被任何构建使用。`sources.txt` 新增 `[shadow-aarch64]` 段。测试：`tools/check_build.sh` 的检查 B（macOS 编译）和 D（Windows ARM64 链接）。
2. **Windows ARM64 接入，只搬不改。** `windows/aarch64_worker.c` 删除差异表里"搬进引擎"的部分，实现 `AArch64ShadowHost`。行为与之前相同，包括 #10、#12 的缺陷。测试：检查 D；在真实 Windows ARM64 机器上跑 `tests/windows/run.sh`，失败名单不增加（`tests/windows/smoke_expected_failures.txt`）。这台机器在本环境里没有，提交说明写"未在 Windows ARM64 上运行"，直到有人跑过。
3. **Windows ARM64 的行为修正，每项一个提交。** (a) 引擎取 macOS 的较新实现：#4 的桶、#7 的大范围失效、#5、#23 的统计。(b) 登记 `ExecHooks`，删除 `win_operation` 里的显式失效（#9，同时消除 #10）。(c) 写故障取 macOS 的判断（#12）。#8 不用改：第 1 步搬来的就是 Windows 的语义。异步投递和故障交给 guest（#26、#28）不在这一步，属 5.4。为 (b)、(c) 各写一个回归用例：两个线程同时写同一个刚执行过的可写可执行页；`mmap(MAP_FIXED, PROT_READ)` 覆盖一个被监视的页后写它，应当得到 `SIGSEGV`。
4. **macOS 接入，单独提交。** `macos/fixed_native.c` 删除同样的部分，实现 `AArch64ShadowHost`（`MAP_JIT`、`pthread_jit_write_protect_np`、`sys_icache_invalidate`、`mprotect`、进程锁、`diagnostic_fd`），`fn_signal_handler` 和 `interrupt_guest` 改为解码后调用 `aarch64_shadow_fault` 和 `aarch64_shadow_interrupt`；`case 220` 的子进程分支改调 `aarch64_shadow_fork_child`，`fixed_native_reset` 改调 `aarch64_shadow_reset_all`。这一步唯一的行为变化是 #8：引擎在失效时恢复宿主保护，而 macOS 的调用者紧接着还会重设一次，结果相同，只多一次 `mprotect`。它无法拆成单独的提交（引擎只有一种语义），所以在提交说明里写明，并用写监视故障多的程序（Bun，看 `write_watch_faults`）确认没有可测的差别。本环境只能跑检查 B 和 C（编译和链接）。**必须在 Mac 上验证**：
   - `python3 tests/elf-runtime/suite.py --backend macos-runtime --case loader.fixed-arm64 --case rewrite.elf-jit-shadow-aarch64 --case rewrite.elf-jit-batch-aarch64 --repeat 3`；
   - 回归套件和 gVisor 的 `fork`、`exec`、`sigaction`、`sigaltstack`、`fault`、`mmap`、`mprotect` 套件，失败名单与迁移前相同；
   - 从影子引擎里 fork 然后在子进程里执行新代码（覆盖 `aarch64_shadow_fork_child`），从影子引擎里 execve（覆盖 `aarch64_shadow_reset_all`）；
   - `tests/perf/README.md` "路线 B"一节的指标，与迁移前同机交错比较，下降超过 2% 就停：Bun 整条命令墙钟（交错 736.44 ms，轻载 221.37 ms）、Bun 预热后热循环（18.01 和 15.85 ns/轮）、DFG 预热、混合对象形状校验、Claude Code 首个字节（0.974 s）、提示符就绪（1.343 s）、首次输入回显（1.628 s）、Worker CPU（1.44 s）。命令见该文件"重跑命令"一节。热循环一项最能反映快路径是否受影响，它应当在噪声范围内不变。
5. **收尾。** `grep -n "translate_page_locked\|allocate_bank\|evict_page_from_table\|enter_guest_pc_locked" runtime/` 只在 `engine/shadow/aarch64.c` 里有结果；`engine/shadow/` 不包含宿主头文件；`shadow_abi.h` 的页大小改由构建传入（正文不符之处第 5 条）。

可选但值得做：在 Linux 上给 aarch64 引擎一个最小宿主（`mmap` 加 `SIGSEGV`，4 KiB 页），用 `qemu-aarch64` 用户态或 aarch64 CI 机器跑翻译、回填、失效和写监视的单元测试。这是本环境里唯一能真正执行这份引擎的办法，阶段 6 的 Linux 宿主也会用到它。

### x86 与 aarch64 共用骨架

**建议共用机制，不共用引擎。** 先按上文得到 `engine/shadow/aarch64.c`，与 `x86_64.c` 并列；两份都稳定后，再把下列机制抽成两者都调用的小模块，作为单独的、不改行为的一步：

| 机制 | 今天 | 共用后 |
| --- | --- | --- |
| 代码银行 | x86：最多 32 个，靠近 guest 代码分配，头部桩、格子从末端向下长；aarch64：链表，无上限，头部一页 | `shadow_bank.c`：从宿主分配、按字节递增、写入时经 `code_write_begin/end` 和 `flush_code`。头部内容和格子区由翻译器决定 |
| 写监视和宿主作用域 | 两份（第三份 `guest_code.c` 已随原地执行删除）：x86 的散列表（`WatchPage`，最好的一份）、`fixed_native.c` 的数组；宿主作用域只有后者。共享代码的武装和丢弃（`arm_shared_locked`、`drop_shared_locked`）两边各一份，互相用 "Mirror:" 注释指着 | `shadow_watch.c`：散列表加宿主作用域计数，页大小作参数，连同共享代码的武装和丢弃。注意 x86 引擎今天没有宿主作用域：Linux 的 x86 worker 若把 guest 指针直接交给 `read(2)`，写进被监视页会得到 `EFAULT`，值得在 Linux 上写个用例确认 |
| 回填日志 | x86：链表，记 4 字节 rel32；aarch64：数组，记 4 字节指令 | `shadow_patch.c`：记地址、原字节（最多 8 字节）、目标的 guest 范围；撤销是"把原字节写回并刷新" |
| 按 guest 范围失效 | x86：扫全部块；aarch64：逐页或扫表 | 上文的按页单元索引 |
| 统计 | 各自的结构 | 公共前缀（单元数、回填、失效、写故障、银行字节），各自再加字段 |

> 进度：写监视一行已做，是 `engine/shadow/watch.{h,c}`（不叫 `shadow_watch.c`）：页记录的散列表、宿主作用域计数、页大小作参数，共享代码改为按对象页登记（`GuestRegion.object`），没有对象的内存保留原来"武装全部、写一处丢全部"的做法。两边的 `WatchPage`/`Watch`、`arm_shared_locked`/`drop_shared_locked` 都删了。另外加了写的重放：宿主给出第二个可写视图（`write_guest`）时，故障的存储指令由 `arch/*/store_decode.c` 解码后经该视图写入，页保持只读，只丢被写字节的翻译；见 perf-shadow.md"JIT 和自修改代码"。x86 引擎按页索引会变的块（`CodePage`），一次写不再扫全部块。 aarch64 另有"信任页"：guest 用 `IC IVAU` 说明改了哪些代码（翻译器在线程状态里攒范围，DSB/ISB 时交给引擎），每页的状态机（写监视、确认计数、信任、审计后撤销信任）也在 `watch.c`，x86 不调用它。 一个对象页的可写视图只在它第一次有代码被翻译时找一遍、写保护一遍（`ShadowSharedPage.armed`），同一页的其余块不再遍历全部区域：ART 的 JIT 代码页上每个块原先都要走一遍几千个区域。凡是可能让"可写视图都已被监视"不再成立的事都会连同记录一起拿走：对象的映射变化或新映射（`shadow_watch_changed`）、视图被放开（写故障、`shadow_watch_release`）、全部放开（`shadow_watch_release_all`，宿主写作用域；作用域内建的记录不算 armed）。测试：`tests/linux/jit.c` 的 `dual-page`（L 的 `shadow-jit-dual-page`），一页 64 个函数，经第一个可写视图、临时映射的第二个可写视图、改保护前后改写其中之一。

**不共用的**：快表及其发布和淘汰（布局由各自的汇编决定）、单元记录里汇编可见的部分、翻译请求和结果、aarch64 的版本复用和 generation、x86 的格子。

**为什么不做正文目标里的 `ShadowTranslator` 函数表。** 5.3 定下"一个宿主架构的构建产物只链接它能运行的翻译器"，所以运行时永远只有一个翻译器；函数表只在跨架构翻译时才有用，而那不在本计划内。用编译期选择（每个架构一个引擎文件，调用公共模块）就够了，也保证公共模块里没有经函数指针的热调用。快路径本来就在两份汇编里，不经过任何 C 代码，共用与否都不影响它；共用的模块只在未命中以后才被调用。验收照旧：x86 对照本文进度注里的数字（fib、qsort、函数指针调用、直接调用加返回），aarch64 对照 `tests/perf/README.md`，各自下降不超过 2%。
