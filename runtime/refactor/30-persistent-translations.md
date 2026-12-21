# 持久化的共享翻译：设计和实现（Linux）

目的：一个实例结束时把它共享的翻译（[27-shared-translations.md](27-shared-translations.md)：索引加共享银行里的代码）存进磁盘，下一个运行同一程序的实例启动时载入。这样新实例的第一次运行就像今天同一实例里的第二次运行：块是采用来的，不用翻译。翻译之后的路径（采用、链接、退出共享）一行不改。

它取代 [17-persistent-shadow.md](17-persistent-shadow.md)。那份设计建立在 AOT 的基础设施上（位置无关的翻译、`X86Image`、内容缓存层），这些已经随 AOT 删除（[05-engine.md](05-engine.md)"AOT 退役"）；之后才有的实例内共享翻译已经做好了它要做的大半，见第 2 节。文件名相对 `runtime/`。

## 0. 依据

### 0.1 收益的上限：同一实例里的第二次运行

同一个实例里先后运行同一程序两次（`elfrun-linux /bin/sh twice.sh 程序`，`twice.sh` 依次运行两次并各计墙钟），第二次的块几乎全是采用的（`python3 -S -c pass` 第二次只翻译 12 个块，采用 5624 个）。持久缓存要做到的就是"新实例的第一次 = 今天的第二次"。同一台 4 核虚拟机，毫秒，各三轮：

| 程序 | 第一次 | 第二次 | 原生 |
| --- | --- | --- | --- |
| `python3 -c 'import json, re, collections'` | 83–92 | 44–49（约 -47%） | 16–18 |
| `python3 -S -c pass` | 47–52 | 21–23（约 -55%） | 约 8 |
| `perl -e 1` | 18–21 | 9 | 2 |
| `git --version` | 15–20 | 9–11 | 2 |
| `ls /` | 12–13 | 7–8 | 2 |

剩下的部分：每进程的固定开销（worker 的启动、`execve`、装载，小程序那 5–7 ms），以及采用本身（每个采用的块经一次查找未命中进引擎，第 10 节）。

### 0.2 载入的代价

把 6 MB 代码从缓存文件读进新建的 memfd（`MADV_POPULATE_WRITE` 后 `read`，页缓存热）：1.7–2.5 ms；20 MB：4.9–7.4 ms。python 一次运行的共享代码约 6 MB（出口桩缩小以后，perf-jsc.md 第 10 项），索引另有几百 KB。

### 0.3 与 AOT 的区别

AOT 失败在三件事上（17-persistent-shadow.md 第 0 节）：整镜像翻译（块数是实际执行的 10–30 倍）、按内容作键（每次装入对整镜像取 SHA-256）、复杂度（重定位、后台翻译、脱离实例的副本、入口点发现）。本设计：

- 只存实例实际翻译并共享过的块；
- 键是文件身份（`stat`），不读文件内容，热路径上没有哈希；
- 不做位置无关：共享银行在每个实例里本来就在同一地址（第 4.1 节），代码原样放回；
- 没有后台翻译、没有翻译进程：存的就是运行时已有的翻译；
- 不新增运行时路径：载入以后就是一个"已经有人发布过很多块"的实例。

## 1. 决定

| 问题 | 决定 | 理由 |
| --- | --- | --- |
| 缓存的单位 | 一个实例的全部共享翻译，按实例的**第一个程序**分文件 | 载入的代价与文件大小成正比；不相干的程序不互相拖慢。同一程序的子进程（`sh` 起的 `python`）在同一文件里，正是要的 |
| 有效性 | 按区域：区域的键（文件身份 + 映射位置 + 范围）在新实例里对上了，它的块才会被查到 | 共享代码里只写同一区域内的链接（27 第 9 节第 1 条），一个区域失效不会经链接把别的区域带坏 |
| 文件身份 | dev、inode、大小、mtime、ctime（都到纳秒），加"稳定期"规则 | ctime 用户态改不了，`cp -p`、`tar`、包管理器设回 mtime 也会换 ctime；粒度问题由稳定期规则挡住（26-shared-images.md，`kernel_file_settled`） |
| 防损坏 | 写临时文件再 `rename`；读时只核对头部记的总长度与 `fstat` 的大小 | `rename` 原子，读者只会看到完整的文件；不对内容取校验和 |
| 防篡改 | 不防 | 项目负责人的决定：缓存目录归用户，能写它的人本来就能改用户的程序 |
| 谁写 | 实例的第一个进程（guest pid 1）正常退出时（Linux：`exit_process`），或 `vmia stop` 结束实例时（第 4.1 节）；文件系统上的事（建目录、开文件、改名、删除、清扫）是 broker 的（Linux：`linux_broker_cache`，第 4.4 节） | 实例随 pid 1 结束（broker 随后杀掉其余成员，zygote 来不及做任何事），那时共享的翻译已经全了；pid 1 的 worker 有代码和索引的全部视图，但它在沙箱里，没有通往状态目录的路径 |

## 2. 已经有的

27-shared-translations.md 实现的，正是持久缓存要的那一半：

- **索引**（`engine/shadow/share.h`，`ShadowShareArea`）：区域（内容身份、origin、范围）、翻译器指纹、块项（区域内偏移 → 代码位置、长度）、按页的反查表。只增不改。
- **区域的资格**：不可变、映射以来没被写过（"污染"）、不是检查块、一次性块、单步块、32 位块；文件映射要 settled 才报给引擎（`x86_shadow_mapped_file`）。
- **只在同一区域内链接和学习**，跨区域的内联点在共享代码里放弃比较（27 第 10 节"跨区域的内联点"）。
- **共享银行在同一地址**：Linux 在 `MM_ARENA_END + 序号 × 64 MiB`（`linux_shadow_share_reserve`，通常是第 0 个位置）；Windows 由第一个进程选，记在实例内存里。
- **采用**：进程查不到本地块时查索引，命中就建本地块记录、登记查找表，不翻译。

缺的只有两样：程序映像这类区域的身份是实例内的对象编号（第 3.2 节），以及存和取本身（第 4、5 节）。

## 3. 缓存什么

### 3.1 内容

| 部分 | 内容 |
| --- | --- |
| 头部 | 魔数、格式版本、worker 的构建身份（第 3.3 节）、共享银行的基址和个数、各部分的长度、总长度 |
| 指纹 | `ShadowShareArea.fingerprints[1..fingerprint_count]` 原样 |
| 区域 | `regions[1..region_count]` 的键（链表字段不存） |
| 块项 | `entries[1..entry_count]`（`next`、`next_on_page` 不存） |
| 分配器 | 每个银行已切出的代码和单元格的量（`banks[]`） |
| 代码 | 每个银行从头之后到已切出的末尾的代码（私有头不存：每个进程自己写） |

不存：私有头、单元格（每个进程从空开始，27 第 3 节）、`full` 标志、令牌（每个实例重新取）、哈希桶的头（载入时重建，第 5 节）。

### 3.2 区域的身份要能跨实例

- **文件区域**（`X86_SHARE_FILE`）：身份已经是 `X86FileIdentity`（dev、ino、大小、mtime、ctime），而 worker 只为宿主文件的私有映射报告它（`mapped_code`，`host_backed`），stat 是宿主的，所以总带可持久标志。core 的 tmpfs、memfd、`/proc` 下的文件、guest 的 FUSE 文件、imagefs 的文件不是宿主文件，不报告。
- 区域键里原来的保留字改成标志字（`X86ShareRegionKey.flags`，`SHADOW_SHARE_PERSISTENT`），不参与区域的比较；没有它的区域照常在实例内共享，存盘时连同它的块项一起跳过。imagefs 可以用它镜像的内容身份（快照身份）派生出可持久的身份，第一步先不做。
- **映像区域**（`X86_SHARE_IMAGE`）：原来的身份是映像对象的键（映像表的槽位和代次），只在实例内有意义。现在是映像表里记着的 `KernelImageKey` 的文件身份部分（dev、ino、大小、mtime、ctime；布局由区域的 origin 和范围体现），引擎经 `X86SharedBanks.image_identity` 向宿主要（宿主调 `kernel_image_identity`）。映像只在文件 settled 时才发布（`kernel_image_acquire`），所以身份规则与文件区域相同；发布时记下文件是不是宿主文件（`KernelImageSlot.persistent`），这就是可持久标志。在实例内，这个身份也比槽位更好：与槽位是否被重用无关。

### 3.3 构建身份

缓存里的代码是某个 worker 构建翻译的，换了构建（改了翻译器、改了跳板的约定、改了银行头的布局）就不能用。键里放 **worker 可执行文件自己的文件身份**：Linux `stat("/proc/self/exe")`，Windows 对 `GetModuleFileNameW(NULL)` 打开的句柄取 `FileIdInfo` 和时间戳。重新编译、重新安装都会换 ctime，不需要维护版本号。指纹（翻译器选项、指令策略、查找表哈希）已经在每个块项里，不同的指纹只是查不到。

## 4. 存

### 4.1 时机和条件

实例的第一个进程（guest pid 1）退出时存一次（实例随它结束），条件是：

1. 共享开着、这个实例的索引比载入时多出至少 `X86_CACHE_GROWTH`（64）项、并且至少多出载入时的十六分之一：照旧运行的程序每次总会翻译几个块（依输入、环境、时间而走的路径），为它们重写整个文件不划算（实测 python 每次多 6–20 项，每次重写 5 MB 要几毫秒）；
2. 没有满（`full` 未置位）；
3. 代码总量不超过整个缓存目录的预算（4.5 节）：一个文件单独就比预算大，就不存，连同旧文件删掉，下次从空开始。原来这里是每个程序一个固定上限（64 MiB），一整个安卓系统一次开机的翻译（165 MB）就超了，每次都被丢掉；现在上限是目录的，按磁盘定（4.5 节）。

实例异常结束（宿主进程被杀）就不存，下次用旧文件或从空开始，都是对的。

`vmia stop` 也存（Linux）。原来 broker 收到 `stop` 就在宿主上 SIGKILL pid 1，由 pid 1 结束的实例（ReDroid 的 init、一切常驻服务）从来存不下。现在 broker 把 `stop` 像其余命令一样交给第一个进程：它的控制线程先存（`ControlHost.keep`，与 `exit_process` 同一个 `keep_translations`），再答复客户端，然后像 SIGKILL 那样结束 pid 1（`stop_first`），broker 照旧随 pid 1 结束实例、以 137 返回。存的时候实例的其余进程还在跑、还在翻译，与 pid 1 先于其余成员退出时一样，共享银行的锁保证存下的是一致的一份。`stop` 必须不管 guest 在做什么都结束实例：交不过去（第一个进程还在做前一个命令）时 broker 立即杀 pid 1；交过去以后 broker 等 10 秒（`STOP_PATIENCE_NS`），pid 1 还在（冻住、卡住）就自己杀。in-process broker（`--debug window`）的 `stop_instance` 同样先存。check L 的 `shadow-cache-stop`/`shadow-cache-stopped`：带名字的实例跑一个常驻 shell，`vmia stop` 之后下一次运行采用了它存的翻译（旧的 broker 上下一次运行什么都没采用）。Windows（启动器 `TerminateJobObject`）和 macOS 的 `stop` 没有改，仍然不存。

ReDroid 10（`tests/android/run_redroid_shadow.sh`，`VMIA_ANDROID_STATE` 保留状态目录）一次开机共享的翻译有 165 MB，超过默认上限，被丢掉（`too large, dropped`）；`--debug translation-cache-limit=1073741824` 时存下、下次采用 524288 项。这正是共享索引的容量（`SHADOW_SHARE_ENTRIES`，2^19）：索引满了，热启动仍翻译约 221 万次（129 万个不同的块地址），开机时间不变（15 秒）。目录有了按磁盘定的预算（4.5 节）以后预算不再是限制，但这份翻译超过共享银行的一半，热启动也几乎用不上（地址随机化），仍然不存，测量见 4.5 节。剖析里翻译本来只占实例 CPU 的约 4%（43-android-devices.md），开机的时间不在翻译上。 后来 `SHADOW_SHARE_ENTRIES` 提到 2^21（区域 64 MiB 多，Linux 和 macOS 预留 256 MiB、按需触及；Windows 整块提交，上限随之提到 128 MiB）：开机不再把索引用满（`shared_full=0`），开机时间仍是 15–16 秒，再一次说明瓶颈不在翻译。

### 4.2 写法

写到同目录的临时文件（`<名字>.tmp.<pid>`），写完 `rename` 到正式名字（Windows `MoveFileExW` 带 `MOVEFILE_REPLACE_EXISTING`）。不 `fsync`：断电后最坏是这个文件被截断或是空的，载入时大小对不上就当没有。两个实例同时存同一个文件，后 `rename` 的为准，先存的那份新增的块丢掉，下次运行再补上。

### 4.3 文件的位置和名字

目录：`$ELFRUN_CACHE_DIR`，否则 Linux `$XDG_CACHE_HOME/vmia/translations`（默认 `~/.cache/vmia/translations`），Windows `%LOCALAPPDATA%\vmia\translations`。名字：对"构建身份、共享银行基址、worker 被要求运行的程序（命令行上的路径，原样）、`ELFRUN_ROOT`"取 64 位 FNV-1a 哈希的十六进制。名字只是分文件：程序换了内容，区域的键对不上，块自然查不到，所以不需要按程序的文件身份起名，也就不必在装载之前解析路径。目录有一个总的预算，超过 30 天没被载入过的文件和超过预算时最久没被载入的文件由目录的主人删除（4.5 节；看 mtime：载入时 `utimensat` 摸一下）。

`ELFRUN_SHADOW_SHARE=0`（不共享）时不存也不取；`ELFRUN_CACHE_DIR=`（空）关掉持久化，实例内共享照旧。

### 4.4 Linux：目录归 broker

Linux 的 worker 在沙箱里（45-sandbox.md）：没有 Landlock 时（`--root /`、旧内核）它根本没有路径系统调用，有 Landlock 时状态目录不在放行之列（`enter_linux_sandbox`：不让 worker 碰别的实例的控制套接字和别的程序的缓存）。原来的做法是 worker 自己开、写、改名，结果两种沙箱下都既不取也不存（check L 的 `shadow-cache-*` 一直失败，main 上也是）。现在 worker 把文件交给 broker：

- 进程表建好、broker 启动之前，worker 把缓存目录告诉 broker（`linux_broker_set_translation_cache`，`--debug no-translation-cache` 时是空）。
- 第一个进程在 fork zygote、运行 guest 之前算出名字（第 4.3 节的哈希），用 `LINUX_BROKER_CACHE_OPEN` 报给 broker：只收一次，只收 pid 1 的宿主进程，名字必须是 16 位十六进制。broker 建目录、只读打开文件，把 fd 交回；没有文件答 `ENOENT`，这时照样会存。
- 载入之后 `TAKEN`（broker 摸一下 mtime）或 `REFUSED`（不是这个构建能用的，broker 删掉）。
- pid 1 退出时 `WRITE` 取一个新临时文件（`<名字>.tmp.<broker 的 pid>`）的写 fd，`shadow_cache_save` 写进去，然后按结果 `KEEP`（broker 改名换上去，再让目录合乎预算，4.5 节：这个文件单独就超过预算时也删掉它，答 `EFBIG`，跟踪里是 `too large, dropped`）、`DISCARD`（丢掉临时文件）或 `DROP`（连同旧文件一起删，超过 `--debug translation-cache-limit` 时）。pid 1 没收尾就结束时，broker 在 `end_instance` 里删掉临时文件。
- 一个宿主进程跑整个实例时（`--debug window=...`，没有 broker 进程）同一段代码在 worker 自己里做；这时如果有 Landlock，状态目录照样打不开，缓存不取不存（没有改）。
- **每种客体架构一个文件**（`LinuxBrokerCacheFile`）：x86-64 worker 上 x86-64 客体的翻译归 shadow 引擎（`LINUX_BROKER_CACHE_X86_64_GUESTS`），AArch64 客体的归 IR JIT（`LINUX_BROKER_CACHE_AARCH64_GUESTS`，`worker/linux_x86_64.c` 的 `a64_jit_*`）。broker 对每一种各收一次名字，两种不许同名（`EEXIST`）；`WRITE`、`KEEP` 等步骤带着是哪一个。原来 broker 只收一个名字，而 shadow 引擎在知道程序是哪种架构之前就报了名，IR JIT 的 `OPEN` 总是 `EPERM`；IR JIT 取不取又是按默认引擎（`chosen_engine()`，从来不是它）判断的。两处都让 AArch64 客体的翻译从来不存不取。现在第一个进程在运行客体之前给 IR JIT 的文件起名（`a64_jit_share_name`，哈希里有 IR JIT 的标签、构建身份、根、CPU 和程序），第一个启动 IR JIT 的进程在它建好共享池之后载入（`a64_jit_share_take`，在 `start_engine` 里，只一次），pid 1 结束时（退出或 `vmia stop`）存。
- **IR JIT 的共享池**（`arch/ir/ir_jit_share.c`）：元数据和代码两块各保留 3 GiB 地址（块内偏移是 32 位，不能超过 4 GiB）（`MAP_NORESERVE`，写进翻译才占内存），目录的组数随元数据块的大小定（每 8 KiB 一组、每组 4 路，取 2 的幂），不再是固定的 65,536 项：ARM64 ReDroid 10 一次开机发布约 29 万个块、元数据和代码各约 550 MB，原来的 32 MiB 和 65,536 项在开机早期就满了，之后各进程退回私有翻译、各自重复翻译。文件格式因此到第 7 版（头里记的是头和目录合起来的字节数，载入的池必须同样大）。
- **共享池的写锁**（今天只有存盘拿，见下条）：原来发布和存盘都要拿池头里的写锁，池在实例的所有进程间共享。持锁的进程可能在发布途中被杀（安卓的 Watchdog 对 system_server 发 SIGKILL），原来的自旋锁就永远停在 1，之后每个进程每翻译一个块都要空转 13 万次再放弃发布（ARM64 ReDroid 上 audioserver 因此 100% CPU 十几分钟）。现在宿主经 `IrJitShareExecOps.lock`/`unlock` 给锁：Linux worker 用实例进程表的锁字（`kernel_ptable_lock_word`），它记下持有者，持有者的宿主进程不在了就接管；被杀的写者写了一半的元数据和代码在 `meta_used`/`code_used` 之外，或还没挂进目录，接管者照常覆盖。不给锁的宿主（`cross_x86_64_elf.c`，单进程）还是原来的自旋。
- **发布不拿锁**：发布原来在写锁里把块的记录排进池、再生成代码；生成代码是发布的大头，实例里各进程的发布就在这把锁上排队（4 核上 ARM64 ReDroid 冷启动，发布占全机采样 11.5%，其中 7% 是等锁的 `sched_yield`）。先改成锁外生成、锁里复制，等锁还剩 6%：锁里的活虽少，持锁线程被抢占、池里新页第一次被碰到时的缺页都在锁里。现在发布完全不拿锁：块的记录和代码先在发布者自己的暂存区（`IrJitShareStage`，每个 `IrJit` 一块，代码 64 KiB 起、按需长到 1 MiB）里排好、生成；再用比较交换在两个池里各取一段（`meta_used`、`code_used`），复制过去，按 `IR_JIT_RELOC_META_*` 把代码里指向块的指针移到新位置（池存盘后装进别处的池靠的是同一件事：代码除重定位之外与位置无关），最后用比较交换挂进目录的组。记录在 `code_bytes` 写上（释放序，在其余字段之后）才算完整。写锁只剩存盘用：存盘先置 `saving`、再等 `filling` 归零（约 1 秒为限），发布先加 `filling`、再看 `saving`（都是顺序一致），所以存盘时没有新的发布，写下的字节不会变；被杀在半途的发布者，若记录已有长度就成了空洞，装入时跳过，若连长度都没有，存盘只存到它之前。两个进程同时发布同一块，两份都进池，后挂的在组里遮住先挂的。旧的在锁里生成的路径去掉了（两个 worker 都有重定位发射器）。暂存区原来每次 `malloc` 256 KiB，musl 对这么大的块每次 `mmap`/`munmap`，开机反而慢了 15 秒。测量见下。
- AArch64 客体的键里有客体地址（`IrJitShareKey.pc`），和 x86-64 的一样：库的地址每次不同就对不上。在 x86-64 宿主上 IR JIT 把库放在固定的窗口里（`a64_jit_open` 的 `lib_hint_*`），同一个程序两次运行的地址相同，所以能用上；check L 的 `irjit-aarch64-cache-cold`/`-warm`：第二次运行载入第一次存的全部块。
- 没做的：根进程是 x86-64、只有子进程是 AArch64 时，IR JIT 的池建在子进程里，pid 1 没有它，不存；AArch64 宿主（Apple Silicon 以外的 Linux AArch64）上的 x86-64 客体（`worker/cross_x86_64_elf.c`）另有一套，没有改。

### 4.5 目录的预算

缓存目录作为一个整体有预算，不是每个程序一个上限：一个程序（一整个安卓系统）可以占几百 MB，几十个小程序的文件加起来也不会无限占盘。

- **预算**（`core/util/cache_budget.c`，`cache_budget_bytes`，与宿主无关）：目录可以占的空间（它的文件现在占的加上磁盘对这个用户剩下的）的十分之一，不超过 4 GiB（`CACHE_BUDGET_MOST`），不少于 64 MiB（`CACHE_BUDGET_LEAST`，原来单个文件的上限，磁盘再满也不比原来差）。把文件已占的算进去，是为了预算不随缓存长大而缩小。`--debug translation-cache-limit=BYTES` 把预算固定为 BYTES。
- **淘汰**（`cache_budget_trim`）：先是年龄：30 天没被载入的文件、写了一半超过一天的临时文件；然后，还超过预算就按 mtime 从旧到新删，直到放得下。刚存的文件不删，除非它单独就比预算大（这时删掉它，告诉存的人）；别的实例正在写的临时文件只按年龄删。大小按磁盘上占的块算（`st_blocks`）。
- **宿主**：只列目录、报磁盘剩余（`fstatvfs`）、按结果删。POSIX 的一份在 `host/posix/cache_directory.c`（`posix_cache_directory_trim`）：Linux 的 broker 在 `KEEP` 之后调用（4.4 节），macOS 的实例在 ir-jit 缓存目录被取用之前调用（`host/darwin/launch.c`，原来那里自己按年龄清理，临时文件一小时；现在与 Linux 同一条规则，临时文件一天）。worker 存之前只拿最大可能的预算（或固定的那个）比一下，省得写出注定被删的文件；真正的判断在目录的主人那里，因为只有它看得到目录。
- **不超过共享银行的一半**（`shadow_cache_save`，与宿主无关）：下一个实例运行之前就把文件载入它的银行，文件占得越多，留给新翻译的越少；银行满了（`full`）各进程就退回私有翻译。所以文件的代码超过银行代码容量的一半时也算太大，不存。ReDroid 10 上量出来的：预算是目录的以后，默认设置下一次开机的 388 MB 存下了，热启动载入 1,482,110 项，但几乎用不上（冷启动翻译 1,724,864 个块，热启动反而 2,182,954 个），载入的代码又把银行（Linux 8 × 64 MiB）占满，开机中途所有进程退回私有翻译。用不上的原因：区域的键里有映射的地址（`ShadowShareRegionKey` 的 `origin`、`start`、`end`），安卓每次开机的库地址不同（ASLR），上一次的翻译对不上。加了这条以后 ReDroid 的翻译不再存（`too large, dropped`），两次开机各翻译约 175 万到 180 万个块、银行不满，与没有缓存时相同；小程序（check L 的 `shadow-cache-*`）照旧存取。让翻译跨地址可用要改区域的键和翻译器（翻译出来的代码里有客体地址），不在这一期（90-known-defects.md）。
- **没做的**：一个文件单独超过预算时只能整份不存，没有按区域挑最常用的一部分存（要改文件格式）；Windows 的 worker 还不存翻译，没有目录可管；macOS 的 shadow 引擎的单文件缓存（`ELFRUN_CACHE_DIR` 下 `aarch64-darwin.tc`）不在 ir-jit 的目录里，不受这个预算管（它只有一个文件，上限同样是 4 GiB 或固定的那个）。macOS 只编译过，没有运行。

测试：`tests/arch/x86_64/test_share_cache.c`（超过银行一半），`tests/core/test_cache_budget.c`（预算的取值、淘汰的顺序、刚存的文件、真实目录上的删除），check L 的 `shadow-cache-budget`（固定预算比前两个文件之和少一个字节：第三个程序存下后最旧的那个被删；比任何一个文件都小时 `too large, dropped`）。

## 5. 取

时机：共享银行建好之后、第一个 guest 进程运行之前（Linux：`linux_shadow_share_reserve` 之后、fork zygote 之前；Windows：broker 建好 section 之后、启动第一个 worker 之前）。

1. 打开文件，`fstat`，读头部：魔数、格式、构建身份、基址和银行数与这个实例的相同，总长度等于文件大小。任何一项不对就当没有缓存（格式或构建不对的顺手删掉）。
2. 代码直接 `read` 进共享代码的可写视图（先 `MADV_POPULATE_WRITE`，与 `shared_prepare_code` 同样的做法），不经中间缓冲。
3. 索引：把指纹、区域、块项写进实例内存里的 `ShadowShareArea`，重建区域和块项的哈希桶、按页的反查表（`shadow_share_import`，在 `share.c`，与 `shadow_share_publish` 用同一套插入）；分配器的量照抄。
4. 单元格模板：已切出的单元格所在的页按今天切出时的做法填成空块头地址。
5. 摸一下文件的 mtime（4.3 的淘汰用）。

之后的一切与今天相同：第一个进程 `shadow_share_attach` 写下基址和令牌；进程映射文件、加入区域时按区域的键查，对上了就采用。文件改过（ctime 变了）、映射位置不同、范围不同的区域查不到，它的块就永远不会被跑到：从别的区域经链接也到不了它（只在同一区域内链接）。

## 6. 正确性

- **代码与 guest 字节对应**：一个块被采用的前提是区域的键对上：同一个文件身份（内容没变）、同一个 origin（guest 地址相同）、同一个范围。块里嵌的 guest 地址、RIP 相对的位移都只取决于这些。
- **代码里的宿主地址**：共享代码只经私有头的桩到跳板（rel32），经头里的槽取查找表的地址，单元格是 RIP 相对的；共享银行之间、银行内的链接是 rel32；学习桩里的绝对地址都在共享银行里。银行基址相同，这些就都对。基址不同就不载入（第 5 节第 1 步）。
- **身份的剩余风险**：同一个 tick 里改写文件的情形由稳定期规则挡住；dev 号在重启后被另一个文件系统复用、且 inode、大小、两个纳秒时间戳都相同，概率可以忽略。就地 `write(2)` 改文件会换 ctime，跨实例不会命中；实例内的旧问题（27 第 10 节"就地写的文件"）不变。
- **被截断的文件**：大小与头部记的不符就不用。
- **32 位代码、检查块、一次性块、单步块**：今天就不进共享，自然也不进缓存。
- **计数构建**：指纹里有，代码里嵌着计数器的地址；不同构建的身份本来也不同。

## 7. 与其他机制

- **fork、execve、退出共享**：不变。退出共享是一个进程的事，不改索引，也不影响存盘。
- **满了**：载入的块越多，实例越早满（`full`），满了以后各进程退回私有翻译，已采用的照常。一个实例载入的不会超过一个文件，而文件又在目录的预算以内（4.5 节）。
- **快照**：恢复的进程不共享（27 第 9 节第 6 条），缓存与它无关；缓存也从不进快照。
- **Windows**：section 由 broker 建，broker 存和取；第一个 worker 选的地址第一次运行时写进缓存头，以后 broker 先按缓存里的地址建，不行就不载入。wine 下验证。
- **macOS、Windows ARM64**：另一个引擎，不在本期。
- **多个用户**：缓存目录在各自的家目录下。

## 8. 分层

| 层 | 做什么 |
| --- | --- |
| `engine/shadow/share.{h,c}` | 导出和导入（`shadow_share_export`、`shadow_share_import`）：只读写一段内存，不碰文件；导出只含有 `SHADOW_SHARE_PERSISTENT` 标志的区域和它们的块项 |
| `engine/shadow/share_cache.{h,c}` | 文件格式（`ShadowCacheHeader`）、头部校验、载入（代码直接读进银行、重建索引、填单元格模板）、存盘的条件（增长、上限）和持锁写出：与宿主无关，I/O 由宿主给的读写函数做 |
| `engine/shadow/x86_64.c` | 映像区域的身份改成文件身份，并带上可持久标志（第 3.2 节）；文件区域（worker 只报宿主文件）总是可持久 |
| `core/task/image.{h,c}` | 映像表的槽位记下 `persistent`（映像的文件是宿主文件，`guest_resource_host_file`），`kernel_image_identity` 按对象键取它的 `KernelImageKey` |
| 宿主（`host/linux/shadow_x86_64.c`；Windows 的 worker 只提供映像身份，存取还没做） | 缓存目录、构建身份（`/proc/self/exe` 的 stat）、文件名、`read`、临时文件和 `rename`；目录的预算和淘汰是 `core/util/cache_budget.c` 的规则，由 broker 经 `host/posix/cache_directory.c` 执行；`linux_shadow_share_reserve` 之后载入，pid 1 的 `exit_process` 存盘 |

## 9. 实现和测量（Linux）

代码：`engine/shadow/share_cache.{h,c}`、`engine/shadow/share.{h,c}`（导出、导入）、`engine/shadow/x86_64.c`（映像区域的身份）、`core/task/image.{h,c}`（`kernel_image_identity`）、`host/linux/shadow_x86_64.c`（"Kept for later instances"一节）、`worker/linux_x86_64.c`（`exit_process`）。测试：`tests/arch/x86_64/test_share_cache.c`（往返、增长门槛、上限、别的构建、别的基址、截断、谎报代码量），`tests/linux/run.sh` 的 `shadow-cache-*`（冷、热、库被换名覆盖、库被就地重写、缓存截断、三个实例同时运行）；其余测试用 `ELFRUN_CACHE_DIR=` 关掉缓存，统计照旧确定。`tests/perf` 的 vmia 用每次运行自己的缓存目录，预热那一轮填满它（`runners.py`）。`ELFRUN_SHADOW_TRACE` 打印载入和存盘各一行。

测量（同一台 4 核虚拟机，`perf stat -r 15` 的墙钟，毫秒，三轮）：

| 程序 | 原生 | 不开缓存 | 热缓存 | 变化 |
| --- | --- | --- | --- | --- |
| `python3 -S -c pass` | 约 8 | 52.8–55.3 | 28.1–31.4 | -45% |
| `python3 -c 'import json, re, collections'` | 20.0 | 100.8–104.2 | 73.0–75.6 | -28% |
| `perl -e 1` | 1.5 | 18.7 | 11.8 | -37% |
| `git --version` | 1.1 | 13.4 | 9.3 | -31% |
| `ls /` | 1.2 | 10.8 | 7.0 | -35% |
| `sh -c true` | 1.0 | 9.8 | 6.6 | -33% |

热缓存的那次 python 只翻译 13–22 个块（不开缓存 15 000–20 000 个），其余都是采用。缓存文件：`-S -c pass` 4.9 MB，带 import 6.1 MB；载入约 3 ms（`read` 进 memfd 和给它分页各一半）。热缓存时剩下的大头是执行冷代码本身（带 import 的 python 里 guest 的工作原生就要 20 ms）、每个进程采用块的开销（下一节第 1 条）和实例自己的启动。

## 10. 之后可以做的（不在本期）

- ~~**采用的代价**~~ 已做：在 `ShadowShareArea` 中为每个区域维护单向链表（`ShadowShareRegion.entry_head` + `area->region_next[]`，不改变 `ShadowShareEntry` 24 字节大小），公共层提供带懒触发阈值（32 次，避免 `/bin/true` 这类极短进程写脏 1 MiB 查找表）的迭代器 `shadow_share_prefill_region()`。x86-64 shadow 在回调中零分配批量写入 `engine->table`；AArch64 shadow 复用同一迭代器批量预填 1 KiB 单元。实测（Intel Xeon 6981E-C, 8 vCPU, Linux 5.4.241，独立 `VMIA_HOME` 5 轮交替中位数）：
  - `node -e 'console.log(1)'`：原生 68.4 ms，基线 149.6 ms（2.19×）→ 预填后 **132.1 ms（1.93×，-11.7%）**，`indirect_misses` 29,937 → 1,280（-95.7%）；
  - `python3 -c 'print(1)'`：原生 17.2 ms，基线 61.5 ms（3.58×）→ 预填后 **54.5 ms（3.17×，-11.4%）**，`indirect_misses` 6,321 → 60（-99.1%）；
  - `50× fork+exec /bin/true`：原生 50.6 ms，基线 285.5 ms（5.64×）→ 预填后 **263.2 ms（5.20×，-7.8%）**。
- **imagefs 的可持久身份**（第 3.2 节）。
- **更细的淘汰**：按区域记最后使用时间，存盘时去掉很久没用的区域的块。

## 11. 步骤

1. 本文。
2. 区域身份可持久：`KernelStat` 的标志、映像区域改用 `KernelImageKey`；行为不变。检查 A、E、L。
3. `shadow_share_export`、`shadow_share_import` 和 `tests/core` 的单元测试：导出、导入到一块新内存，再用 `shadow_share_find`、`shadow_share_entry_at` 查，结果相同。检查 E。
4. Linux：`core/translation_cache` 和宿主的存取。`tests/linux` 新增：
   - 冷、热两次运行：第二次 `ELFRUN_SHADOW_STATS` 的 `blocks` 接近 0，`shared_adopted` 与实例内第二次运行相当；
   - 文件换了内容（新写再 `rename`、就地写、`touch -d` 回拨 mtime）：不采用旧块，结果正确；
   - 被截断的缓存、格式号不对的缓存：不用，程序照常；
   - 两个实例同时运行同一程序、同时存盘：两边都正常，之后的运行能用；
   - `ELFRUN_CACHE_DIR=` 关掉时与今天相同。
   检查 L、E。
5. 测量（第 11 节），写进本文。
6. Windows：存取，wine 下验证（检查 C、S、W，`tools/wine_share.sh` 加冷、热两遍）。Windows 的实例也随 pid 1 结束，存盘的时机与 Linux 相同；载入在第一个 worker 建好共享 section 之后（`shared_create`）。

第 2–5 步已完成（第 9 节），第 6 步未做。

## 12. 预期和验收

预期（第 0 节的测量）：热缓存的第一次运行接近今天实例内的第二次运行，加上载入的 2–7 ms：`python3 -S -c pass` 约 50 → 25 ms，`python3 -c 'import ...'` 约 88 → 50 ms，小程序快 30–40%。

验收：

1. 热缓存时 `start.*`、`app.git`、`app.compile` 不慢于不开缓存（噪声以内算通过），`start.python` 至少快 40%。
2. 冷缓存（文件不存在）不慢于不开缓存。
3. 稳态（`cpu.*`）不变：代码就是同样的代码。
4. 第 11 节第 4 步的测试全部通过；check L 全过。

## 13. 与地址无关的翻译（AArch64 客体，x86-64 宿主）

### 13.1 问题

共享池（`arch/ir/ir_jit_share.c`）原来按 `(文件, 偏移, pc, 风味)` 找翻译。pc 在键里，是因为翻译里写着绝对地址：ADR/ADRP 的结果、字面量的地址、`BL` 写进 X30 的返回地址、块的出口地址，都是提升时算好的常量。vmia 的 `mmap` 按请求的次序从上往下放（`core/mm/mm.h`），同一个库在每个进程里的地址取决于这个进程之前映射过什么，所以各不相同：每个进程把同一个库重新翻译一遍，存盘的缓存里也是一个库一份地址一份翻译。

一次 arm64 ReDroid 10 冷启动后的缓存（3.73 GB，100 万项），按文件和 `pc - 偏移` 数：运行时 APEX 里的 `libc.so` 18.1 万项、695 MB，85 种偏移，即每个原生进程一份；`libc++` 92 种；`libbinder` 32 种；`libhidlbase` 21 种。按文件和偏移去重后约 55 万项：将近一半是同一段代码在别处的副本。热启动时载入的项大多和本次的地址对不上，池子又被它们占满，新块只能私有编译，热启动（81–91 s）反而比冷启动（47–59 s）慢。

### 13.2 决定

翻译与客体地址无关：随运行地址而变的值在运行时算出，一份代码给所有映射了这个文件的进程用，不论映射在哪。

另一条路是按 `(文件, 偏移)` 存一份"样板"，换地址时复制代码、按记下的重定位改常量。它不动生成的代码，但每个地址仍要一份代码，池子的浪费不变，只省了提升和生成，所以不取。

### 13.3 IR

`IrBlock.relocatable`（`ir.h`）说块里凡是随地址而变的值，要么相对块的 `pc`（终结的 `pc`/`pc_false`、跳到地址的 `EXIT_IF` 的 `imm`、`insn_pc`、`ranges`），要么是带 `IR_CONST_PC` 的 `CONST`：在 `pc` 运行时是 `imm`，在 `pc + d` 运行时是 `imm + d`，`d` 是 4 KiB 的倍数。AArch64 前端（`arch/aarch64/lift.c`）把 ADR、ADRP、LDR（字面量）的地址和 `BL`/`BLR` 的返回地址做成 `ir_const_pc`，并置上 `relocatable`。优化器（`opt.c`）只做保持这一点的折叠（37-ir.md 第 2 节）。`ir_block_movable` 再查一次：地址都在 `pc` 的 2 GiB 之内，没有 `IR_TRAP_FETCH`（它的 info 是绝对地址），没有运行时记下的间接跳转目标。

只在 `pc` 运行块的那些层（解释器、wasm、AArch64 宿主的发射器、私有编译）把 `IR_CONST_PC` 当普通常量。

### 13.4 x86-64 发射器

块从进入到离开，guest 的 PC（`IrGuest.pc_offset`）一直是进入它的地址：调度器按它找块，链接和 RAS 跳进来之前也先写它，块内不写它，只有出口写。所以为共享池生成的代码（`ir_x64_emit_jit_reloc`，块可搬动时，`X64EmitState.movable`）不写绝对地址，而是读 PC 再加上到 `pc` 的距离（`emit_x64_guest_addr`）：

- `IR_CONST_PC` 在每处用到时这样重新算出（和普通常量一样不占寄存器）；
- 出口的目标（直接跳转、分支两边、系统调用后的地址、自循环的出口）同样算；调用的返回地址在写 PC 之前先算进 RDX，RAS 用它；
- 链接表的槽（`ir_jit_chain_index`）不能再在生成时算好，改在运行时按目标地址算（`emit_x64_chain_entry`，原来间接跳转就这样算）；自循环开头查自己的链接也一样；
- 出口的辅助函数和冷值的补算（`ir_jit_recover_cold`）都在写 PC 之前调用，加上 `ir_jit_block_bias`（PC 减 `pc`）。出错、陷入和终结的出口原来 x86-64、AArch64 两个宿主的发射器各有一份相同的，现在是 `ir_jit_fast.h` 的 `ir_jit_exit_fault`、`ir_jit_exit_trap`、`ir_jit_exit_term` 一份，两边的发射器只留生成的代码调用的入口。

代价是每个这样的地址多读一次内存（状态在 L1 里），直接跳转出口的链接查找多 6 条指令。

### 13.5 共享池

`ir_jit_share_set_reloc_emitter(share, emit, movable)`：Linux x86-64 worker 的 AArch64 客体池是 `movable`（`worker/linux_x86_64.c`）；x86-64 客体在 AArch64 宿主上的池不是（那里的发射器不生成可搬动的代码，`cross_x86_64_elf.c`）。`movable` 的池里：

- 查找的键不含 pc（`IrJitShareKey.pc` 为 0，`ir_jit.c` 的 `compile_slot`），`ir_jit_share_lookup` 多带要找的地址，按差（`bias`）到那里比对代码字节；差不是 4 KiB 的倍数时不用（键里的偏移已经保证页对齐，这里再查一次）；
- 只发布 `ir_block_movable` 的块，别的块照旧私有编译；
- 一个线程的槽采用了别处做的项，此后比对代码（`slot_code_matches`）也按槽的地址减项的 `pc` 偏移。

块的每一段（超块）都必须在同一个文件、同一个偏移差里（发布时原来就查），所以按差比对每一段就是比对这个进程里这段代码的字节。文件格式号升到 8：旧文件里的键含 pc，载入时整个不用。

### 13.6 测量（arm64 ReDroid 10，4 核 x86-64 虚拟机，16 GB，交错运行，到 `sys.boot_completed=1` 的秒数）

| | 冷启动 | 存下的缓存 | 带缓存启动 |
| --- | --- | --- | --- |
| 之前（7219ae62） | 54（另一组 47、53） | 3.73–3.78 GB | 81、91 |
| 之后 | 48、53 | 2.28–2.38 GB | 63、57、57、53 |

带缓存启动仍不比冷启动快。剖析（`perf record -a`，带缓存的一次）：29% 空闲，vmia 自己 38%，翻译后的代码 23%；vmia 的那部分里一半是找块：共享池的命中 2265 万次，每次算键、按地址读出代码字节比对（`memcmp`、`guest_read_code`、`ir_jit_share_lookup`、`slot_code_matches`）。命中多是因为每个线程的槽表只有 4096 个（`cross_aarch64_elf.c`，`ir_jit_init` 的 12 位），system_server 的热代码放不下，块不断被挤出又采用。试过 16384 个：命中减半（1192 万），启动 51 s，在噪声之内；每个线程的表大四倍，没有采用。启动主要在等（system_server 逐个起服务），不是缺 CPU。

热启动每次仍新发布约 8.5–10 万项，原因没有查。

### 13.7 测试

- 检查 L 的 `irjit-aarch64-closure`（`tests/linux/cross_aarch64.c` 的 `moved_code`）：一段代码（`svc`、循环、分支、ADR、ADRP、字面量、`BL` 的返回地址、读出错的地址）放进 memfd，先后映射在三个地址、每次先映射新的再解除旧的，在每处运行并核对它算出的地址都是这一处的；再在子进程里映射到它没映射过的地方、再到父进程的那处运行。运行时把地址写成常量（键仍不含 pc）的变体在这里失败。qemu-aarch64 下原生通过。
- 检查 X 的 `tests/arch/ir_jit_cross_arch.sh`（x86-64 宿主跑 AArch64 ELF）：共享池按 `movable` 发布、另一个"进程"全部采用、改过字节的同一文件不采用。这个测试此前没有挂上带重定位的发射器，`3697d14e`、`f9449549` 去掉不记重定位的发布之后它一直失败（-8），这次一起改了。

没有验证的：macOS 上 AArch64 客体走 hv 或别的引擎，不用这个池；Windows 的 AArch64 worker 只链接过。
