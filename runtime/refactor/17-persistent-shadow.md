# 持久化的影子翻译：设计（搁置，备案）

> **已被取代**：[30-persistent-translations.md](30-persistent-translations.md) 在实例内共享翻译（27）之上重做了这件事：存实例实际共享的翻译，按文件身份作键，不做位置无关，不要翻译进程。下文只作历史。

> **搁置（备案）。** 项目负责人决定：AOT 引擎整个退役，只留按需翻译的影子引擎，**不做任何持久缓存**，本文的设计不实施。理由是第 0 节的测量：AOT 只在单个大程序的冷启动上占优，在小程序和多进程的负载上（`app.git` 4.99× 对影子的 2.75×）反而更慢，整镜像翻译的块是实际执行的 10–30 倍，稳态与影子相同，而缓存带来格式、后台翻译、信任边界和缓存投毒的复杂度与风险。持久缓存只为省下启动时的翻译，它要付的代价（第 3–5 节）与这点收益不相称。
>
> 本文留作备案：以后若有负载证明启动时的翻译值得缓存，从这里开始。文中说"沿用""保留"的 AOT 代码（`engine/shadow/x86_64_image.c`、`host/posix/content_cache.c`、`windows/content_cache.c`、位置无关的翻译、`X86_TRANSLATOR_BUILD`、`GuestCodeImage`、`ExecHooks.image_mapped`）已随 AOT 删除，最后一个带 AOT 的树是 `72c9a9d`；05-engine.md"AOT 退役"记录删除了什么、留下了什么。

下文是原设计，未改。

**当时的决定（已撤回，见上）。** AOT 引擎（装入时整镜像预翻译）退役，只留一个引擎：影子引擎（按需逐块翻译），加上一个持久的缓存，缓存里只放影子引擎**实际翻译过**的块。缓存归 broker 所有；写缓存的翻译在 broker 启动的一个低权限翻译进程里做，worker 只报告"这个文件的这些块执行过"（偏移），从不交出代码，对缓存目录只有读权限。

本文回答：缓存什么、用什么作键、何时由谁写、何时怎样读、信任边界、与 fork/execve/快照/写监视/aarch64 的交互、从 AOT 删什么留什么、分几步迁移、预期数字和验收标准，最后是要负责人决定的问题。现状见 [05-engine.md](05-engine.md)"进度（AOT）""进度（AOT 冷启动和位置无关的条目）"和 [perf-shadow.md](perf-shadow.md) 第 5、6 步；文件名相对 `runtime/`。

## 0. 依据

启动时间（毫秒，中位数，perf-shadow.md 第 6 步；4 核共用机器，噪声大）：

| 程序 | shadow | AOT 热 | AOT 冷 | 说明 |
| --- | --- | --- | --- | --- |
| 动态 glibc hello | 9.7 | 14.3 | 21（以前 87） | shadow 最快 |
| 动态 musl hello | 8.8 | 8.1 | 7.8 | 噪声以内 |
| python3 `-c pass` | 76.5 | 54.4 | 未测 | AOT 唯一明显的收益 |

`tests/perf/results/f457797-linux-x86_64.md`（同一次运行，相对原生的倍数，原生的毫秒数在括号里）给出同样的结论，而且在多进程的真实负载上 AOT 热缓存反而更慢：

| 用例 | 原生 | AOT 热 | shadow |
| --- | --- | --- | --- |
| `start.dynamic-glibc` | 2.36 ms | 6.32× | 3.69× |
| `start.python` | 9.96 ms | 5.07× | 6.23× |
| `app.git`（`app.sh git`，几十次 `execve`） | 151 ms | 4.99× | 2.75× |
| `app.compile` | 7735 ms | 5.01× | 4.63× |
| `cpu.py-dicts`（稳态） | 54.5 ms | 1.88× | 1.88× |

其余依据：

- **稳态相同。** 同一个翻译器、同样的块粒度、同样的代码（`cpu.*` 两列逐项在噪声以内）。AOT 只省启动时的翻译。
- **AOT 热启动的 36% 是 SHA-256**：每次装入都对每个镜像的全部代码和记录取摘要（`x86_64_image.c` 的 `image_key`、`validate`），再加上 `copy_code` 复制全部代码、`copy_current` 安装前逐字节比较一遍。这三项都与镜像大小成正比，与程序用到多少无关；`app.git` 的每个进程都为 libc 和 git 付一遍。
- **整镜像翻译的块数远多于用到的块数**（同一报告的"Engine statistics"，shadow 的 `blocks` 是实际执行到而翻译的块，AOT 的 `image_blocks` 是镜像里装入的块；`shadow_bytes` 是代码区用量）：

  | 用例 | shadow 翻译的块 | AOT 镜像里的块 | 比例 | shadow 代码字节 | AOT 代码字节 |
  | --- | --- | --- | --- | --- | --- |
  | `start.dynamic-glibc` | 2 493 | 88 226 | 2.8% | 0.45 MB | 14.7 MB |
  | `start.python` | 29 747 | 175 161 | 17% | 5.0 MB | 27.6 MB |
  | `app.python` | 34 166 | 175 161 | 20% | 5.7 MB | 27.6 MB |
  | `app.git`（最后退出的进程） | 2 586 | 20 372 | 13% | 0.44 MB | 3.5 MB |
  | `app.node` | 90 432 | 946 634 | 9.6% | 16.5 MB | 173 MB |

  按镜像的细分见第 8.1 节。
- **AOT 带来的复杂度**：缓存格式和重定位、后台翻译线程（`start_thread`、作业队列）、进程退出时脱离实例的 fork 副本（`run_apart`，broker 的 `waitpid(0)` 为它破例）、`aot`/`aot-wait` 两种模式、入口点发现（符号表加 `.eh_frame_hdr` 的 FDE）、以及缓存投毒的风险：条目由 worker 写，被 guest 攻破的 worker 能写下别的运行会执行的机器码（90-known-defects.md"缓存条目由 worker 写"）。

结论：AOT 的收益只来自"跨进程复用已经翻译过的块"，而它的代价来自"整镜像"和"按内容作键"。本设计保留前者，去掉后者。

## 1. 缓存什么

### 1.1 可缓存的映射

只缓存**文件支撑的、不可变的可执行映射**里的代码。一个 guest 映射区域可缓存，当且仅当：

1. 私有映射（`MAP_PRIVATE`），有 `PROT_EXEC`，不是 `GUEST_SHARED`；
2. 自映射以来**从未可写过**（下称"原样"，pristine）：`mprotect` 加上 `PROT_WRITE`、`/proc/self/mem` 或 `process_vm_writev` 写入、`ptrace` 改写都会永久去掉这个标记，即使之后再改回只读；
3. 背后的文件在宿主上有**稳定的身份**（第 2 节）：本地文件系统上的普通文件。guest 的 FUSE 守护进程提供的文件、core 的 tmpfs、`memfd`、`/proc` 下的文件、宿主上的网络文件系统都没有；FUSE passthrough 打开的文件按它的后备文件算；
4. 文件的 ctime 早于"现在减 2 秒"（第 2.3 节的"沉降"规则）。

不缓存的：匿名内存、JIT 生成的代码、可写共享映射和双映射 JIT 的 RX 别名（`GUEST_SHARED`）、文本重定位（`DT_TEXTREL`）改过的代码页（它们因第 2 条失去资格）。这些照旧只由影子引擎在进程内翻译，与今天的 `shadow` 完全相同。

两个特例：

- **vDSO**：字节来自运行时本身（`core/task/vdso.c`），身份就是翻译器的构建标识，按内置镜像缓存。
- **Linux worker 自己装入的程序**：它把程序的段读进私有匿名内存（perf-shadow.md 第 3 步剩下的问题 4），区域没有文件。装载器知道它从哪个文件、哪个偏移读的，所以由装载器给区域记下来源（第 1.2 节），效果与文件映射相同。改用文件映射装入只读段是另一件事，两者不冲突。Windows 的 rootfs pack 同理：pack 是宿主文件，成员在 pack 里的偏移进入来源。

### 1.2 区域的来源

`core/mm/mm.h` 的区域记录（`GuestRegion` 旁，mm 内部的表）增加：

```c
typedef struct {
    HostFileIdentity file;   // 第 2 节；全零表示没有来源
    uint64_t file_offset;    // 区域起点对应的文件偏移
    uint64_t file_size;      // 映射时的文件大小：越过文件末尾的页是零
    unsigned pristine : 1;   // 见 1.1 第 2 条
} MmOrigin;
```

`mm_map` 从 `MmSource` 得到来源（宿主原语 `file_identity(host_file)`，Linux 一次 `fstat`，Windows 两次 `GetFileInformationByHandleEx`），`mm_protect` 加写权限时、mm 的写路径（`/proc/self/mem` 等）写到区域时清掉 `pristine`。`ExecHooks.image_mapped` 的参数在 `GuestCodeImage` 之外带上各段的来源。区域拆分（部分 `munmap`、`mprotect`）时来源跟着平移偏移。

### 1.3 条目的单位和内容

单位是**镜像视图**：一个文件，加上它被映射成一个镜像的方式。镜像视图由文件身份和各可执行段的布局决定：每段的文件偏移、长度、相对镜像起点的地址偏移、权限、段末的零填充。块的翻译依赖段的边界（块不跨出可执行区域，`exec_region`），RIP 相对操作数依赖各段之间的相对位置，所以布局进键（第 2 节）；同一个文件以标准方式装入时布局总相同，两个程序里的同一个 libc 共用一个条目。

条目就是今天 AOT 条目的格式（`x86_64_image.c`，镜像格式第 5 版）加少量字段，升为第 6 版：

| 部分 | 内容 | 来源 |
| --- | --- | --- |
| 头部 | 魔数、格式、翻译器版本、`X86_TRANSLATOR_BUILD`、键、代次（第 3.3 节）、计数、翻译时的镜像起点和银行地址、`far_rip_relative`、记录的校验和 | 沿用，代次和校验和是新的 |
| 块索引 | 按 guest 偏移排序的 `X86ImageBlock`（guest 偏移 → 代码偏移，两边的长度），每块多 8 字节：它的 guest 字节的 64 位摘要 | 沿用；摘要是新的（第 4.3 节） |
| 直接链接 | 条目内块之间已链接的 `jmp rel32`（`X86ImagePatch`，含撤销用的原 rel32） | 沿用 |
| 重定位 | `GUEST64`、`BANK64`、`GUEST_DISP32`，每项 `uint32_t` | 沿用（第 4.2 节讨论怎样让代码页不被它们改动） |
| 代码 | 从 64 KiB 对齐的偏移开始，银行布局，到文件末尾 | 沿用 |

与 AOT 条目的差别只有一条，而它决定了一切：**块的集合是执行过的块，不是从入口点可达的全部块。**所以条目小（第 0 节的表：2.8%–20%），按需增长（第 3 节），也不再需要入口点发现。

条目里不放：格子（每进程从空开始，与今天相同）、跨镜像的链接（运行时建立）、统计。

## 2. 键

### 2.1 组成

```
键 = SHA-256( "x86-64 persistent shadow", 格式,
              X86_TRANSLATOR_VERSION, X86_TRANSLATOR_BUILD,
              指令策略（动作表、cpuid 覆盖）, guest_isa_policy_hash（enforced、native、emulated）,
              文件身份, 镜像视图的布局 )
```

前两行与今天的 `image_key` 相同，每个进程只算一次；变化的只有后两行，几十个字节。所以**热路径上没有内容哈希**：每个镜像一次 `fstat`（或者直接用 `mm_map` 时已经取得的身份）、对一百来字节取一次摘要。翻译器版本和构建标识保证另一个构建写的条目只是未命中；CPU 模型只经指令集策略进键（翻译出的代码不含 CPUID 的结果，05-engine.md"guest 的 CPU 模型"）。

### 2.2 文件身份

| 宿主 | 身份 |
| --- | --- |
| Linux | `st_dev`、`st_ino`、`st_size`、`st_mtim`、`st_ctim`（都到纳秒），加文件系统类型（`fstatfs` 的 `f_type`，只认本地文件系统的白名单：ext4、xfs、btrfs、overlay、宿主 tmpfs 等） |
| macOS | 同上，加 `st_gen`（inode 代号，防止 inode 复用）；APFS 的时间戳到纳秒 |
| Windows | 卷序列号和 128 位文件 ID（`FileIdInfo`）、`EndOfFile`（`FileStandardInfo`）、`LastWriteTime` 和 `ChangeTime`（`FileBasicInfo`）；pack 的成员另加它在 pack 里的偏移和长度 |

ctime（Windows 的 `ChangeTime`）是关键：用户态改不了它（`touch -d`、`tar`、`rsync -t` 只能设 mtime），文件内容、大小、权限任何一项变了它都变。inode 被删除后复用，新文件的 ctime 也是新的。

### 2.3 身份键的剩余风险和对策

身份相同而内容不同，只可能出在：

1. **时间戳粒度**：Linux 的 ctime 取自粗粒度时钟（一个 tick，约 1–4 ms），FAT 是 2 秒。文件在翻译器 `fstat` 之后、同一个 tick 之内又被改写，新内容的 ctime 可能与旧的相同。对策是 ccache 的"文件太新"规则：**ctime 晚于"现在减 2 秒"的文件不缓存**（worker 照常按影子翻译）。翻译器读文件前后各 `fstat` 一次，两次不同就丢弃这次翻译。之后的改写必然得到更晚的 ctime。
2. **宿主时钟回拨**，或者文件系统不维护 ctime（网络文件系统、某些 FUSE）。后者被 2.2 的白名单挡住。
3. **共享可写映射写文件**：Linux 在页第一次被写脏时更新时间戳，写回之后的再次写脏同样更新，不会漏，但更新落在写之后，与第 1 条同理。

剩下的概率很小，但后果是执行错误的代码，所以加一道与镜像大小无关的检查：**每个块记下自己的 guest 字节的 64 位摘要**（用非加密哈希，如 CRC32C 硬件指令或 xxh3：威胁是陈旧而不是对手，对手写不了缓存，第 5 节），装入时对条目覆盖的 guest 字节校验（第 4.3 节）。它的代价与**执行过的代码**成正比（python 约 3 万块、平均二三十字节，即约 0.7 MB），不与镜像成正比（libpython 加 libc 约 18 MB）。

### 2.4 何时仍然对内容取哈希

- **热路径上：从不。** 没有稳定身份的文件（匿名内存、`memfd`、guest FUSE、core tmpfs）根本不缓存：要缓存就得在 worker 里先对内容取哈希才能查到键，这正是要去掉的开销。
- **翻译进程里，每个新身份一次（可选）。** 翻译器把它读过的段取内容摘要记在条目里，另建一张"内容摘要 → 条目"的别名表：同一个 libc 出现在两个 rootfs 目录里（身份不同、内容相同），第二个第一次被报告时，翻译器发现内容相同，就给它建一个指向同一份代码的条目（硬链接或只有头部的别名条目），不重新翻译。这在后台做，只做一次。
- **装入时的块摘要**（2.3）：只覆盖执行过的字节，算校验，不算内容寻址。

## 3. 何时写、谁写

### 3.1 worker 记下什么

影子引擎每在一个可缓存镜像里翻译一个块（缓存未命中），就把它的 guest 偏移追加到该镜像的"已执行"缓冲区：一次存储，相对一次翻译（约 1 µs）可以忽略。缓存命中的块不记。

### 3.2 何时报告

worker 在下列时机把缓冲区作为一条消息发给 broker，发完清空：

| 时机 | 理由 |
| --- | --- |
| 某个镜像累计 256 个新块，或新块的 guest 字节超过 64 KiB | 长跑的进程（node、python 服务）不必等到退出 |
| 空闲：最后一个新块之后 500 ms 没有新块 | 启动阶段结束的自然标志；由 worker 已有的 broker 线程（Linux）或计时器检查，不打扰 guest 线程 |
| `execve` | 旧程序的镜像马上没了 |
| `exit_group`、最后一个线程退出 | 短进程（`app.git` 里的几十个 git）只有这一次 |

消息：`{镜像的键（或键的输入）, worker 装入的代次（没有为 0）, 偏移列表（升序，差分加变长整数编码）}`，再附上镜像文件的宿主句柄（Linux 用 `SCM_RIGHTS`；Windows 由 broker 用 `DuplicateHandle` 从 worker 取，broker 已经持有每个成员的进程句柄）。每个镜像第一次报告时才带句柄，之后只带键。一次报告通常几百字节到几 KB。

**worker 不等回复**，也不需要回复：它在本进程里已经有这些块的翻译。

### 3.3 broker 和翻译器怎样写

broker 按键合并各进程报告的偏移（同一实例里几十个 git 进程报告的 libc 块大部分相同，合并后只剩一份），在下面任一条件满足时交给翻译器一个作业：某镜像的待翻译偏移超过阈值；距最后一次报告过了 1 秒；实例结束。

作业：`{镜像文件的只读句柄, 当前代次条目的只读句柄（没有就无）, 偏移列表, 布局, 策略, 输出文件的可写句柄}`。翻译器：

1. 再 `fstat` 文件，身份不符就放弃（第 2.3 节第 1 条）。
2. 映射文件，按布局摆出镜像（零填充段末），**从文件自己的字节**翻译每个偏移处的块，位置无关（`X86TranslateRequest.relocations`，与今天 `build_block` 相同）。偏移不是指令边界、落在可执行段外、翻译失败的，跳过。worker 说谎只能让缓存里多出某个文件某个偏移处的**正确**翻译，而 guest 本来就可以跳到那里让影子引擎翻译同一段字节；条目的大小由配额限住（第 3.5 节）。
3. **合并**：新代次 = 旧代次的全部代码原样复制（块的代码偏移不变）+ 新块追加在后面；条目内的直接链接重新计算，新块到旧块、旧块到新块都链上（只改输出文件，不改旧文件）。块索引重新排序。
4. 写完头部（最后写校验和），交回 broker。

broker 检查输出（头部和记录的边界检查，与今天 `validate` 相同，只是不再需要防 worker），然后**原子发布**：Linux 输出是 broker 在缓存目录里用 `O_TMPFILE` 建的匿名文件，发布是 `linkat` 到临时名再 `rename` 到条目名；Windows 是 `FILE_RENAME_INFORMATION_EX`（替换、POSIX 语义，与今天 `windows/content_cache.c` 相同）。正在用旧代次的进程映射的是旧 inode，不受影响；之后装入的进程拿到新代次。

**多个写者。** 同一用户同时跑几个实例，各自的 broker 都可能写同一条目。每个条目旁有一个锁文件，broker 在交出作业前取排他锁（`flock`，Windows `LockFileEx`），读当前代次、合并、发布、放锁，所以并发的合并不会丢掉对方的块。取不到锁就把作业推迟，不等。

代次只在一个镜像出现新块时增加。新块越来越少：一个程序跑两三次之后，它常走的路径全在缓存里，之后的报告为空或只有零星几个块（第 8 节的收敛测量）。

### 3.4 实例结束时

broker 在实例的最后一个成员退出后，把还没做完的作业交给翻译器，然后**不等**它，照常以 pid 1 的状态退出：翻译器不是 guest 进程，不持有任何 guest 内存、guest fd 或终端，它比实例多活几百毫秒没有问题，这与今天的 `run_apart`（一个含全部 guest 内存的 worker 副本脱离实例）完全不同。翻译器做完就退出（或者按第 9 节问题 1 的选择常驻）。

### 3.5 大小限制和淘汰

- 目录：`$ELFRUN_CACHE_DIR` 或 `$XDG_CACHE_HOME/elfrun`（Windows `%LOCALAPPDATA%\vmia\cache`），下面按 `x86-64/<构建标识>/<键>` 分层。构建标识不同的整个子目录在翻译器启动时删除（超过 7 天未用的）。
- 每个条目最多一个银行（64 MiB 代码）；满了就不再追加。
- 总配额默认 1 GiB（可设）。worker 的报告里附带它装入过的条目的键（每个镜像一个 32 字节的键），broker 据此更新一张"最后使用时间"表（worker 写不了缓存目录，`atime` 又常被 `noatime` 关掉）；超出配额时翻译器按最后使用时间删除条目（`unlink`，正在映射它的进程不受影响）。
- 文件换了版本（升级 libc），旧身份的条目再也不会被查到，自然被淘汰。

## 4. 何时读、怎样装入

### 4.1 装入

时机与今天相同：`mm_map` 宣告镜像（`ExecHooks.image_mapped`，在 mm 写锁和内核锁下，引擎只记下来），映射它的线程离开内核时（`continue_at` 里的 `x86_shadow_translate_mapped`，不持锁）处理：

1. 用区域的来源算键（第 2 节；不读镜像的任何字节）。
2. 在 broker 交给 worker 的只读缓存目录句柄下打开条目（`openat`；Windows `nt_open`），`mmap(PROT_READ, MAP_SHARED)`（Windows `MapViewOfFile(FILE_MAP_READ)`），所有进程共享页缓存。
3. 检查头部（常数时间）和记录的校验和（与记录数成正比，几千到几万条，CRC32C 每 GB 几百毫秒级的速度下是几十微秒）。
4. 校验块摘要（4.3）。
5. 把代码放进银行（4.2），作为 `X86Image` 登记（`x86_shadow_add_image`，块在第一次查找时才建 `X86Block`，安装开销与大小无关，沿用）。

查找路径不变：`find_block` 先查块哈希表，再在活的镜像里二分查找，找到就用缓存的块，找不到才翻译。**未命中的代价就是今天的影子引擎**，缓存只会让一部分查找命中。

与 AOT 热启动相比，去掉的是：对全部代码的 SHA-256（`image_key`）、对全部记录的 SHA-256（改成校验和）、`copy_code` 的整镜像复制、安装前 `copy_current` 的整镜像比较（原样标记代替它：区域原样，guest 内存就是文件的字节）。

### 4.2 代码页的共享

条目代码以 `MAP_PRIVATE` 映射到银行（`ContentCache.map`，今天的 Linux 做法），没写过的页一直是页缓存的页。写它的有两类：重定位（镜像或银行的地址与翻译时不同），以及运行时的改写（每个进程写自己的银行头部，运行时建立的链接，失效时清块头）。三种做法：

| 做法 | 共享程度 | 代价 |
| --- | --- | --- |
| (a) 今天的做法：地址不同就按重定位表修正 | 同一程序每次运行布局相同（core 的布局规则），零重定位，页全部共享；libc 在不同程序里地址不同，几乎每页都有重定位（返回地址字面量到处都是），整份变成私有 | 无新代码。私有的只是执行过的块的代码（hello 0.45 MB，python 5 MB），远小于 AOT 的整镜像 |
| (b) 首选地址：条目头部记下翻译时的镜像起点，银行放在与之相同的距离 | 同 (a)，只是把"零重定位"的情形最大化 | 无 |
| (c) 文本和地址分开：代码页里不出现任何 guest 地址或银行地址 | 任何地址、任何程序都共享 | 翻译器改动，见下 |

(c) 的做法：

- **guest 地址进每进程的字面量池。** `call` 压返回地址已经是 `push [rip + 字面量]`（翻译器第 4 版），出口的目标 RIP、陷入和系统调用的 guest RIP 也都是字面量；把字面量从块尾挪到银行里一段每进程私有的区域（与格子区一样，在代码之外，地址与代码保持固定距离），代码里只剩 RIP 相对的 disp32，与位置无关。装入时按"池项 = 镜像起点 + 偏移"一次填好（10 万项也只是几十微秒）。热路径不多一条指令。
- **块头进每进程的块头表。** 块头里的 key 是 guest RIP 的相反数，入口地址是银行地址，两者都随位置变。格子本来就指向块头，命中后经块头里的入口地址跳转，所以块头搬到代码之外不增加格子命中路径的指令；要改的是全局表命中时由入口地址反推块头（今天是 `entry - 16`）、`x86_shadow_steer` 认块入口的办法（今天看入口前 8 字节）。
- **`BANK64` 改成 `lea rip` 相对**，不需要重定位。
- **RIP 相对的 guest 操作数**（`GUEST_DISP32`）要么让银行与镜像保持固定距离（Linux 上银行在 guest 窗口外，非 PIE 程序做不到），要么一律用远形式（经寄存器，`far_rip_relative`）。后者每次访问多一次池的读取，是 (c) 唯一的稳态代价，PIC 代码里这类访问很多，必须在 `cpu.*` 和 `app.python` 上量过再定。
- 条目内的链接是相对跳转，不需要改；运行时从缓存块链接到运行时块要写代码页，这一页变私有（缓存收敛之后这种出口越来越少）。

建议：先做 (a) 和 (b)（不改翻译器），用 `mem.python-instances` 和 `mem.forks-dynamic` 量私有内存；(c) 是否值得做留给第 9 节问题 4。

Windows 今天没有 `ContentCache.map`，每个进程复制条目的代码。条目只含执行过的块，复制量从整镜像（libc 15 MB）降到几百 KB 到几 MB，比今天好得多；要共享页仍按 perf-shadow.md 第 3 步第 5 点（`VirtualAlloc2` 占位区、`MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`），worker 只需要条目的读和执行权限（`PAGE_EXECUTE_WRITECOPY` 的节只要求文件的 `GENERIC_READ|GENERIC_EXECUTE`）。macOS 上加固运行时不允许把未签名的文件页映射成可执行，只能把条目代码复制进 `MAP_JIT` 区（不共享页，但复制的只是执行过的块）。

### 4.3 装入时的校验

缓存的写者可信（第 5 节），所以装入时的检查只防两件事：文件损坏（掉电后的半截文件），以及身份键的剩余风险（第 2.3 节）。

- 头部：魔数、格式、版本、构建标识、键、大小与计数一致。
- 记录：校验和，加今天 `validate` 的全部边界检查（块在镜像的可执行段内、按偏移严格递增、链接和重定位在银行代码内）。边界检查留着是纵深防御，代价与记录数成正比。
- 块摘要：对每个块，取 guest 内存里它的字节（`guest_bytes` 个）算 64 位摘要，与记录比较。全部相符才装入；任何一个不符，整个条目不用（本进程按影子翻译），并在下一次报告里告诉 broker"这个键的条目与文件不符"，broker 删除它。这一步可以做成懒的：只在块第一次被查到时校验，但条目内的直接链接会让一些块从不经过查找，所以懒校验必须连同经链接可达的块一起做；简单起见先在装入时全部校验，量过再说（第 9 节问题 3）。

## 5. 信任和归属

### 5.1 角色

| 角色 | 可信吗 | 能做什么 |
| --- | --- | --- |
| worker | 不可信：运行 guest 代码，翻译器或引擎的缺陷可能让 guest 控制它 | 读缓存目录（只读句柄，不知道路径）；向 broker 报告偏移；从不写缓存，从不交出代码 |
| broker | 可信（每实例一个，不运行 guest 代码，13-broker.md） | 拥有缓存：键的规则、存放、合并、去重、淘汰、谁可以读；验证报告者是实例成员；启动和喂养翻译器；发布条目 |
| 翻译进程 | 半可信：它处理的输入（guest 可以写的文件）是对手可控的 | 只读 broker 交给它的文件句柄，只写 broker 交给它的输出句柄，别的什么都碰不到 |

### 5.2 为什么要单独的翻译进程

翻译器要解码对手可控的字节（guest 能写 rootfs 上层里的任何文件，然后执行它），解码器的缺陷可能被利用。如果翻译在 broker 里做，攻破翻译器就攻破了实例的信任根；如果在一个能写整个缓存目录的进程里做，攻破它就能给 libc 的条目写进任意机器码，影响这个用户之后的所有运行。所以：

- 翻译进程**没有缓存目录的访问权**，只有当前作业的输出句柄和旧代次的只读句柄。攻破它最多能写坏当前作业的那一个条目，即它正在翻译的那个文件。而能让翻译器在文件 F 上出错的人，本来就能让在进程内翻译 F 的影子引擎出同样的错，运行 F 的进程没有因此多出风险。
- **按镜像隔离**：在 POSIX 上，常驻的翻译进程是一个"母体"（zygote）：启动、初始化翻译器之后不再读任何输入，每个作业 fork 出一个子进程做（fork 约 0.1–0.3 ms，作业很少）。一个作业里的恶意文件因此碰不到后面作业的输出。Windows 没有 fork，见第 9 节问题 2。
- 翻译器确定性：同一文件、同一偏移、同一策略，翻译结果逐字节相同（今天的位置无关翻译已经如此）。将来可以让 broker 抽查（用第二个翻译进程重译几个块比较）。

### 5.3 各宿主的做法

| | Linux | Windows | macOS |
| --- | --- | --- | --- |
| 翻译进程 | broker 启动的 `elfrun-linux` 的一个模式；`PR_SET_NO_NEW_PRIVS`，seccomp 只放行 `read`/`pread`/`mmap`/`munmap`/`mprotect`/`write`/`pwrite`/`ftruncate`/`fstat`/`close`/`recvmsg`/`sendmsg`/`fork`/`exit`，Landlock 拒绝一切路径访问；`nice` 10 | 启动器（broker）启动的 `elfrun.exe` 的一个模式，在不带任何能力的 AppContainer 里（或受限令牌加低完整性级别）；`IDLE_PRIORITY_CLASS` | supervisor（broker）启动，`sandbox_init` 默认拒绝的配置；后台 QoS |
| 文件句柄进翻译进程 | worker 的报告带 `SCM_RIGHTS`，broker 转给翻译进程；broker 自己 `fstat` 确认身份、确认是普通文件，不信 worker 说的键 | broker 用 `DuplicateHandle` 从 worker 取文件句柄，再以只有 `FILE_READ_DATA` 的权限复制给翻译进程 | 同 Linux |
| 输出 | broker 在缓存目录里 `open(O_TMPFILE)`，把这个 fd 交给作业 | broker 在缓存目录里建临时文件（`FILE_SHARE_DELETE`），把写句柄复制给翻译进程 | broker 在缓存目录里 `mkstemp`（Darwin 没有 `O_TMPFILE`），把 fd 交给作业 |
| 发布 | `linkat` + `rename` | `FILE_RENAME_INFORMATION_EX` | `rename` |
| worker 对缓存的访问 | broker 打开缓存目录 `O_RDONLY|O_DIRECTORY`，经 broker 通道交给 worker；worker 只 `openat` 和 `mmap(PROT_READ)` | 启动器给缓存目录的 ACE 从今天的读写（能力 `vmiaContentCache`）改为只读加执行；目录句柄以只读权限经 worker 选项交给 worker（`HANDLE_CACHE`，今天已有） | 同 Linux |

worker 写不了缓存目录：Linux 上它拿到的目录句柄是只读打开的，而它所在的进程与用户的其他进程同一个 uid，所以只读句柄挡不住它自己按路径打开 `~/.cache/elfrun`。要真正挡住，worker 要么在 Landlock 或挂载命名空间里看不到缓存路径（06-hosts.md 的沙箱方向），要么缓存目录属于另一个用户。第一步先做到"worker 不需要写权限"（代码里没有写路径），真正的隔离随 worker 的沙箱一起来；Windows 的 AppContainer 今天就能挡住（ACE 改成只读即可）。

### 5.4 代价

- **热路径不变。** 翻译代码、查表、格子、链接与今天的影子引擎相同；缓存命中的块与今天 AOT 的块相同。
- **未命中已经被藏起来了**：worker 照常按影子翻译，不等翻译进程；翻译进程的工作在后台、低优先级、而且只发生在出现新块的时候。
- **每个进程每个镜像最多几条小消息**（第 3.2 节）。`app.git` 每个 git 进程退出时一条，几十个进程合起来几十条，每条一次 `sendmsg`。
- 第一次运行（冷缓存）的代价就是今天 shadow 的代价，加上记录偏移和一条消息。

## 6. 与其他机制的交互

- **fork（Linux，宿主 fork）。** 子进程继承条目的映射和引擎状态，什么都不用做。子进程继承父进程还没报告的偏移缓冲区：子进程把它清空（父进程会报告），只报告自己新翻译的块。
- **fork（Windows，新 worker）。** 今天父进程把镜像列表放进 fork 快照（`PART_IMAGES`，`x86_shadow_each_image`），子进程用 `x86_shadow_load_image` 从缓存装入。改为列表里带每个镜像的来源（身份和布局），子进程用它算键，从缓存只读装入，不需要文件句柄。父进程里只在本进程翻译、还没进缓存的块，子进程照常按需翻译（与今天"父进程还在后台翻译的镜像，子进程里也是未命中"相同）。父进程在写 fork 快照前先报告一次，下一个 fork 出来的子进程就更可能命中。
- **execve。** 先报告，再丢掉所有镜像（`X86Image.release`，与今天相同）。新程序的镜像照常经 `image_mapped` 从缓存装入。
- **快照。** 缓存是宿主状态，从不进快照，与今天"引擎的翻译不在快照里"相同（11-snapshot.md）。恢复的进程从当时存在的缓存开始：恢复出来的区域今天没有文件来源，所以先全部按影子翻译（与今天恢复后的 AOT 相同）。以后可以让快照的区域记录带上来源（guest 路径和宿主身份），恢复时同一路径的文件身份相同就重建来源、重新可缓存；跨宿主恢复时身份必然不同，内容别名（第 2.4 节）可以接上。
- **写监视和失效。** 可缓存的区域都是不可变的（不可写、不共享），写监视碰不到它们。改变它们的只有 `munmap`、`mprotect`、`MAP_FIXED` 覆盖：这些经 `ExecHooks.invalidate` 让镜像整体作废（`invalidate_images_locked`，撤销指向变化区域的链接、清块头，沿用）；加写权限还去掉区域的原样标记，之后这段代码再也不从缓存取。
- **双映射 JIT。** 共享映射从不可缓存，`arm_shared_locked`、`drop_shared_locked` 不变。
- **dlopen 和库换地址。** 条目与位置无关（沿用），同一个库在任何地址命中同一个条目；`tests/linux/dlopen.c` 的 `shift` 场景照旧。
- **aarch64 引擎（16 KiB 页）。** 同一设计，单位从块换成页：aarch64 的翻译单元本来就是一个 16 KiB 的 guest 页（`translate_page_locked`），条目里的"块索引"变成"页索引"（页偏移 → 翻译后的页、它的 `offset_map`），报告的是执行过的页。要先做的是 aarch64 翻译器的位置无关翻译（今天它把 guest 地址和银行地址直接编进 `adrp`/`ldr` 字面量），以及 `aarch64_page_same_source` 的摘要换成第 4.3 节的块摘要。aarch64 引擎在两个 worker 里还各有一份（05-engine.md 5.2），应在它合并成 `engine/shadow/aarch64.c` 之后做。这取代 16-shared-translation-layer.md 第 4 节第 6 步"给 aarch64 做整页预翻译的缓存"。
- **FUSE。** guest 守护进程提供的文件没有宿主身份，不缓存；passthrough 打开的文件按后备文件的身份缓存（映射本来就是后备文件的映射）。
- **指令策略和 CPU 基线。** 进键（第 2.1 节），不同基线各有各的条目，与今天相同。

## 7. 删什么、留什么、怎样迁移

### 7.1 删除

| 删除 | 位置 |
| --- | --- |
| 整镜像翻译：从入口点递归下降、`Build`、`build_image`、`build_block` 的递归部分、`link_built` 的全镜像链接 | `engine/shadow/x86_64_image.c` |
| 入口点：`GuestCodeImage.entries`，`elf_function_addresses` 和 `.eh_frame_hdr` 的 FDE 枚举（vDSO 的 `core/task/vdso.c` 也用它，一并去掉） | `core/task/elf.c`、`core/task/program.c`、`core/task/vdso.c` |
| 后台翻译：作业队列、`run_jobs`、`X86ShadowHost.start_thread`、`run_apart`、`x86_shadow_finish_images`、`x86_shadow_fork_child` 里作业的部分、Linux 的 `start_thread`/`run_apart`、broker `end_instance` 里为副本写的注释和 `waitpid(0)` 的理由 | `x86_64_image.c`、`linux/shadow.c`、`linux/broker.c`、`windows/worker.c` |
| 模式：`X86ShadowMode`（`aot`、`aot-wait`、`shadow`），`ELFRUN_ENGINE`，`--engine`，`x86_shadow_configure` 的 `engine` 参数，Windows worker 选项 `OPTION_ENGINE` | `engine/shadow/x86_64.h`、`x86_64_config.c`、`linux/worker.c`、`windows/worker_options.c` |
| 按内容作键和整镜像校验：`copy_code`、`copy_current`、`image_key` 对代码的哈希、`validate` 里的记录 SHA-256 | `x86_64_image.c` |
| worker 写缓存：`ContentCache.store` 的调用和 worker 一侧的实现（Linux 的 `mkstemp`/`rename`，Windows 的 `nt_rename` 路径），AppContainer 能力的写权限 | `host/posix/content_cache.c`、`windows/content_cache.c`、`windows/launcher*.c` |

### 7.2 保留

- **位置无关的翻译**（`X86TranslateRequest.relocations`、`X86Relocation` 的三种重定位、`far_rip_relative`）和装入时的重定位（`relocate`、`place_entry`）。
- **翻译器的构建标识**（`X86_TRANSLATOR_BUILD`，`sources.txt` 的 `identity`）。
- **镜像的运行时结构**：`X86Image`、按需登记块（`find_block` 的二分查找）、`invalidate_images_locked`、`find_instruction` 对镜像块的重译。
- **条目格式**的骨架（头部、块和链接记录、64 KiB 对齐的代码），升为第 6 版。
- **宿主缓存层**的读一半：`ContentCache.load`、`release`、`map`（`host/posix/content_cache.c`、`windows/content_cache.c`），键改为第 2 节的身份键。写一半搬到 broker。
- `ExecHooks.image_mapped` 和 `x86_shadow_each_image`（带上来源）。
- 统计：`image_*` 字段改名为 `cache_*`，加 `cache_blocks_reported`。

### 7.3 迁移步骤

每步一个或几个小提交，每步之后 check_build 的相关检查全部通过。前四步不删任何东西，第 5 步量过、达到验收标准才删 AOT。

1. **本文。**
2. **区域来源。** `HostFileIdentity` 和宿主原语（Linux `fstat`+`fstatfs`，Windows 两次 `GetFileInformationByHandleEx`，macOS `fstat`），`MmOrigin`，`pristine` 的维护，`image_mapped` 带来源；Linux 装载器给读进匿名内存的程序记来源。行为不变。测试：`tests/core` 新增 mm 的单元测试（映射、拆分、`mprotect` 加写去掉原样、共享映射没有来源）。检查 A、E、L、S。
3. **记录执行过的块。** 影子模式按镜像记偏移；`ELFRUN_SHADOW_STATS` 打印 `cache_blocks_reported`，`ELFRUN_SHADOW_TRACE` 打印每个镜像的偏移数。行为不变。检查 L。
4. **持久缓存，暂时由 worker 自己写。** 条目格式第 6 版、身份键、块摘要、合并和代次；worker 在第 3.2 节的时机自己从文件翻译报告的块并写缓存（与今天 AOT 同样的信任，所以只是过渡）。新的引擎设置 `ELFRUN_ENGINE=shadow` 加缓存目录时启用；`aot` 不变。`tests/linux/run.sh` 新增 `cache-*` 格：冷运行写入、热运行装入（"N blocks loaded from the cache"、运行时翻译的块数为 0 或接近 0）；文件改写后不命中（换内容、`touch -d` 回拨 mtime 同样不命中，因为 ctime 变了）；`dlopen` 的库换地址仍命中；并发两个进程写同一条目，两边的块都在；ctime 太新的文件不缓存；损坏的条目（截断、改一个字节）被拒绝、程序照常运行。检查 L。
5. **测量和闸门。** 用第 8 节的方法量 `start.*`、`app.git`、`app.compile`、`app.python`、`cpu.*`、`mem.*`，结果记进 perf-shadow.md。不达标就停下报告，AOT 不删。
6. **默认改为持久化影子**，`aot` 仍可选。`tools/wine_smoke.sh` 的两遍改为"影子冷缓存、影子热缓存"，"aot cache hit"检查改为影子热缓存命中。检查 L、S、P。
7. **删除 AOT**（第 7.1 节，不含 worker 写缓存那一行）。`tests/linux/run.sh`：`LINUX_TEST_PARTS` 的 `shadow aot shared` 改为 `cold warm shared`（同一引擎，缓存从空开始和预先填好），`for engine in shadow aot` 的循环改为两种缓存状态；`aot-cache-*` 改为 `cache-*`，`aot-dlopen` 改为 `cache-dlopen`，`aot-relocate` 改为 `cache-relocate`，`aot-background-*`、`aot-apart` 删除（没有后台翻译和副本了），用 `aot-wait` 的测试改用热缓存。`tests/perf`：配置 `vmia-aot-warm`、`vmia-aot-cold`、`vmia-shadow` 改为 `vmia-warm`、`vmia-cold`、`vmia-nocache`（`runners.py` 的 `Vmia`，`bench.py` 的矩阵，README 的矩阵一节），闸门（`GATE`）的用例不变，基线重录。`tests/migrate/run.sh`、`tests/net/run.sh`、`tests/snapshot-compat/add.sh` 里的 `ELFRUN_ENGINE` 去掉。检查 L、S、P、M、R、N。
8. **Linux：broker 拥有缓存。** 翻译进程（`elfrun-linux` 的一个模式，seccomp、Landlock、母体加按作业 fork），broker 的新操作（`KERNEL_BROKER_EXECUTED`，编号新取，`core/broker.h`；`kernel_broker_serve` 检查格式，单元测试在 `tests/core/test_broker.c`），broker 交给 worker 只读的缓存目录句柄，worker 删除写路径。测试：worker 的写尝试失败（测试钩子）；报告了不存在的偏移、非指令边界、文件外的偏移，条目里只有正确的块；翻译进程崩溃（测试钩子让它 `abort`）时 broker 照常、worker 照常；实例结束后翻译进程做完剩下的作业，下一次运行命中，实例的退出不等它。检查 E、L。
9. **Windows：启动器拥有缓存。** 同上：翻译进程在没有能力的 AppContainer 里，`DuplicateHandle` 传文件和输出句柄，缓存目录的 ACE 改为只读，worker 删除写路径（`nt_rename`）。wine 上没有 AppContainer，只能验证受限令牌之外的部分，提交说明写明。检查 C、S、W。
10. **Windows 共享页**：`VirtualAlloc2` 占位区加 `MapViewOfFile3`（perf-shadow.md 第 3 步第 5 点）。检查 C、S，量 `mem.*`（wine 下只作参考）。
11. **（可选）文本和地址分开**（第 4.2 节 (c)）：翻译器版本加一，格式第 7 版。检查 X（翻译器单元测试）、L、P；`cpu.*` 和 `app.python` 下降超过 2% 就不合入。
12. **aarch64**（第 6 节），在 aarch64 引擎合并之后。

## 8. 预期数字和测量

### 8.1 执行过的块和镜像的块

第 0 节的表来自 `tests/perf/results/f457797-linux-x86_64.md` 的引擎统计：执行过而翻译的块是镜像块数的 2.8%（glibc hello）到 20%（python 的负载），代码字节同比例。按镜像细分（libc、libpython、ld.so 各自用到多少）没有测：写本文时机器的磁盘已满，测量脚本没有跑完。迁移第 3 步加上按镜像的计数（`ELFRUN_SHADOW_TRACE` 打印每个镜像的偏移数）之后，用第 8.3 节的命令补上。

### 8.2 预期

一个块的翻译约 1 µs：python 启动 shadow 比 AOT 热多翻译约 2.8 万块，AOT 热又多付约 16 MB 代码的哈希、复制和比较（按 SHA-NI 约 1.4 GB/s 计约 15 ms）；两者之差和 2.8 万块的时间对得上。据此估计热缓存的启动（毫秒，与第 0 节同一台机器、同样的噪声）：

| 程序 | shadow | AOT 热 | 持久化影子，热（估计） | 依据 |
| --- | --- | --- | --- | --- |
| 动态 glibc hello | 9.7 | 14.3 | 约 7 | shadow 减去约 2500 块的翻译，加上装入 4 个条目（每个几十微秒） |
| 动态 musl hello | 8.8 | 8.1 | 约 8 | 只有约 650 块，省不了多少 |
| python3 `-c pass` | 76.5 | 54.4 | 约 35–45 | AOT 热减去整镜像的哈希、复制和比较，加上执行过的约 0.7 MB guest 字节的块摘要 |
| `app.git` | 2.75× | 4.99× | 低于 2.75× | 每个进程省下 libc 和 git 的那几千块的翻译，而不付整镜像的哈希 |

冷缓存：与 shadow 相同（加记录偏移和一条消息，测不出来）。稳态：与 shadow 和 AOT 都相同。内存：每进程私有的翻译代码不超过 shadow（同一程序同一地址时为零，第 4.2 节 (a)）；磁盘：每个镜像只存执行过的块（hello 的 libc 约 0.5 MB，AOT 条目约 15 MB）。

### 8.3 怎样测

- 配置：`vmia-nocache`（缓存关闭，`ELFRUN_CACHE_DIR=`，即今天的 shadow）、`vmia-cold`（每次重复前清空缓存）、`vmia-warm`（先跑两次不计时，让缓存收敛；每次重复之间等翻译进程空闲）；迁移的第 5 步还要并列 `vmia-aot-warm`。
- 命令：`ZIG=... python3 tests/perf/bench.py run --matrix main --cases start app.git app.compile app.python cpu mem --out OUT`，`bench.py report OUT/results.json`。
- 引擎统计（`ELFRUN_SHADOW_STATS`）：`blocks`（运行时翻译的块）、`cache_hits`、`cache_blocks`、`cache_blocks_reported`、`bank_bytes_committed`、`metadata_bytes`。
- **收敛**：同一程序连跑 5 次，每次记 `blocks`；第二次起应接近 0（只剩与输入有关的路径）。`app.git` 看所有进程的合计。
- **私有内存**：`mem.python-instances`、`mem.forks-dynamic` 的 PSS 和 private，对照 `vmia-nocache`。
- **磁盘**：缓存目录的总大小，对照今天 AOT 的缓存目录。

### 8.4 验收标准

1. 热缓存的启动不慢于冷缓存的 shadow：`start.*` 每项 `vmia-warm` ≤ `vmia-nocache`（在噪声以内算通过）。
2. python 的收益不小于 AOT 热的收益：`start.python` 的 `vmia-warm` ≤ AOT 热（54.4 ms，或同一次运行里 `vmia-aot-warm` 的值）。
3. `app.git`、`app.compile` 的 `vmia-warm` 不慢于 `vmia-nocache`，并明显快于 `vmia-aot-warm`。
4. 稳态没有退步：`cpu.*`、`app.python`、`app.node` 与 `vmia-nocache` 相差在 2% 或噪声以内。
5. 冷缓存不慢于 `vmia-nocache`（同上的容差）。
6. 私有内存不多于 `vmia-nocache`。
7. 收敛：第三次运行起，`start.*` 的运行时翻译块数不超过第一次的 5%。

## 9. 待决定的问题

1. **翻译进程的寿命**：每个实例一个（broker 启动，实例结束后做完剩下的作业就退出，第 3.4 节），还是每个用户一个常驻服务（几个并发实例共用，空闲一分钟后退出；跨实例的合并就不需要锁文件）？
2. **Windows 上按镜像隔离**：每个作业起一个翻译进程（约 10 ms，后台、少见），还是一个常驻进程处理所有作业（一个恶意文件攻破它之后能写坏之后作业的条目）？
3. **块摘要校验**（第 4.3 节）默认打开吗？它的代价与执行过的代码成正比（python 约 0.7 MB），换来的是身份键的剩余风险归零。
4. **页共享做到哪一步**：(a)+(b) 就停，还是做 (c) 文本和地址分开（翻译器改动，RIP 相对 guest 操作数可能有可测的稳态代价）？
5. **只缓存执行过的块，还是适度外推**：翻译器顺带翻译执行过的块的直接后继（同一镜像内、一层），让下一次运行走到稍有不同的路径时也命中？代价是条目变大、"条目里都是执行过的块"不再成立。
6. **配额和位置**：默认 1 GiB、`~/.cache/elfrun`；要不要一个只读的系统级缓存（例如随 rootfs 一起分发、预先跑过的条目），作为第二个查找位置？
7. **过渡期的 `--engine aot`、`ELFRUN_ENGINE=aot`**：删除时报错，还是忽略并提示？
