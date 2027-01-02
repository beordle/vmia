# 路径解析：按节点查找和目录项缓存

`kernel_path_resolve`（`core/fs.c`）把 guest 的路径解析成“哪个挂载、哪个目录节点、剩下的最后一个分量”。原来的实现每个分量都从文件系统根按整条路径重新问一遍（`ask_stat` 加 `host/posix/dir_fs.c:walk_path`），路径越深越慢（平方级）；overlay 在每一层再重复一遍；每次 stat 都调 `getuid`/`getgid`；权限检查对每个前缀再 stat 一次。`io.walk` 跑出原生的 14 倍以上，每个 guest 路径约 80 次 host 打开。

## 1. 按节点查找

`KernelFsOps` 新增三个操作（`core/fs.h`）：

- `lookup(fs, dir, name, &stat, &child)`：在目录节点 `dir` 里查一个名字，像 Linux 的 `inode_operations.lookup`。返回它的 stat（不跟随链接）；是目录时还返回它的节点（host 上是 `O_PATH` 描述符，tmpfs 上是 inode）。一次调用只走一个分量。
- `cache_policy(fs)`：这个文件系统的条目能缓存到什么程度（第 3 节）。
- `revalidate(fs, dir, name, &cached)`：REVALIDATE 策略下，命中的条目是否还是同一个文件、没有变过。

有 `lookup` 的文件系统，解析器按节点走：保留一个层级栈（`ResolveLevel`：节点、目录项、身份 `KernelNodeId {dev, ino}`、stat），每个分量从上一层的节点往下查；`..` 弹出一层，栈底之上才退回原来的 `describe`。搜索权限用 lookup 返回的属性检查，不再 stat 每个前缀。没有 `lookup` 的文件系统（procfs 等）照旧按路径问。

挂载根和工作目录的身份（`KernelMount.root_id`、`KernelCwd.id`）第一次用到时 stat 一次，记在挂载和 cwd 里。

最后一个分量**永远问文件系统本身**（打开、stat、创建都由 fs 的按路径操作完成），缓存只回答中间目录和链接的目标。所以缓存出错的后果只限于“走到哪个目录”，不会让一个已经删掉的文件被打开。

实现了 `lookup` 的：`host/posix/dir_fs.c`、`windows/dir_fs.c`、`core/fs/indexfs.c`（rootfs 镜像和声明为不可变的 host 目录，第 9 节）、`core/fs/tmpfs.c`、`core/fs/overlayfs.c`（第 4 节之后的“overlay”）。

逐分量查询普通文件或目录的状态时，`NONE` 和 `REVALIDATE` 挂载在判断最后一个
分量是否为链接时已经能取得最新状态。该结果只传给本次 `stat` 调用，仍须完成
路径权限、容器和尾斜杠检查。请求绝对路径时沿用这次遍历的父目录节点和名字。
`test_fs_path.c` 用每次返回不同 inode 的文件系统验证每次调用只查询一次，
也验证第二次调用会重新读取。

## 2. 目录项缓存（`core/fs/dcache.h`、`core/fs/dcache.c`）

- 键：（文件系统指针，父目录的 `KernelNodeId`，名字）。按目录身份而不是路径做键：从不同 cwd 走到同一目录共用条目；目录改名后它下面的条目仍然正确。
- 值：lookup 的 stat、链接目标（读过一次后）、目录的节点。负条目表示名字不存在。
- 条目有引用计数；LRU 淘汰没有引用的条目（最多 16384 个），持有的打开节点最多 256 个（超出时只放掉节点，条目留着，下次用到再 lookup 一次取回节点）。
- 缓存是本 host 进程的状态：所有线程共享，一个自旋锁保护；host fork 把它（连同描述符）复制给子进程，`kernel_dcache_forked` 在子进程里重置锁。

## 3. 一致性和各文件系统的策略

| 策略 | 含义 | 谁用 |
| --- | --- | --- |
| `NONE` | 不缓存（默认） | procfs、sysfs、devfs、`/dev` 的 host 目录、Windows 的 host 目录（默认） |
| `IMMUTABLE` | 名字和权限永远不变，永久保留 | indexfs（第 9 节）：打包的 rootfs（imagefs），以及声明为不可变的 host 目录（Linux 的 `ELFRUN_ROOT_CACHE=immutable`、Windows 的 `--mount /GUEST=DIR:immutable`、macOS launcher 的 `ELFRUN_ROOT_CACHE=immutable`） |
| `TRUST` | 只有本实例会改它；本实例的修改通过日志通知所有进程 | Linux worker 的受限根（`ELFRUN_ROOT`）及其 upper 层，默认；tmpfs（它的名字只经 core 修改）；各层都允许时的 overlay（Windows 的 rootfs：tmpfs upper 加 imagefs lower） |
| `REVALIDATE` | 外部可能改它；命中时先 `revalidate` 一次（dev、ino、ctime 到纳秒、类型都相同才用），不存负条目 | Linux worker 的 host 根 `/`（没有 `ELFRUN_ROOT` 时），默认；`dir_fs_init` 的默认；Windows 的 host 目录可选（`WindowsDirFs.cache`，按 FileId 和 ChangeTime 复核） |

overlay 的策略取各层里最弱的一个（IMMUTABLE 的 lower 永不复核，upper 按它自己的策略）。Linux worker 的策略可以用 `ELFRUN_ROOT_CACHE=trust|revalidate|none|immutable` 覆盖（`worker/linux_x86_64.c:root_cache_policy`；`immutable` 见第 9 节）。没有实例共享内存（没有日志）时 TRUST 按 REVALIDATE 处理。macOS 的 worker 用 `host/posix/dir_fs.c`，同一套代码和策略。

**不用 inotify/fanotify。** 外部修改的处理只有两种：挂载声明信任（实例拥有的 rootfs），或者命中时廉价地按（dev, ino, ctime 纳秒）复核。TRUST 挂载上，外部对中间目录的修改（改名、删除、新建一个之前查过不存在的名字）在本实例下一次修改同一名字之前可能看不到；这是选择 TRUST 的代价，测试 `paths-external` 和 `test_dcache` 的外部修改部分记录了这一行为。

### 本实例的修改

每个改名字或权限的调用（创建、unlink、rename、link、symlink、mkdir、rmdir、mknod、chmod、chown、unix socket 的 bind 和删除）之前声明（`kernel_path_changing`），在文件系统完成之后调 `kernel_path_changed`（按目录加名字）或 `kernel_files_file_changed`（fchmod、fchown，按 inode）。它们失效本进程的条目，并写进实例共享内存里的日志（`KernelInstanceShared.dcache`，512 个事件的环）。事件有三种：NAME（目录的 dev、ino 和名字的哈希）、INODE（dev、ino：这个文件的所有条目和它里面的所有条目）、FLUSH。

每次解析之前，以及每次要用一个 TRUST 条目时，读日志（`kernel_dcache_sync`）。顺序保证：修改先完成再发布，读者先同步再解析，所以一个进程通过管道、wait 等得知另一个进程改了什么之后再解析路径，一定看得到。每个事件槽有序号（写时为 0，写完为序号加一，类似 seqlock）；读者落后超过 512 个事件，或读到正在被覆盖的槽，就清空整个缓存。

改目录权限（chmod 一个目录）发 INODE 事件，权限检查读的属性立刻更新。guest 的 xattr 不影响缓存（属主 xattr guest 不能写）。

第四种事件 NODE（`kernel_dcache_changed_node`）：目录本身在它的文件系统里变了，不只是名字（overlay 目录 copy-up 之后有了 upper 层，或者被改名）。它像 INODE 一样失效条目，另外让每个进程的 `kernel_dcache_generation` 加一；缓存之外持有的节点（cwd、打开的目录、进行中的解析）发现计数变了就重新检查自己。

**查找和修改同时进行。** 路径调用并行运行，从问文件系统到存入缓存之间，别的线程可能改了同一处。规则：

- 查找之前记下 `kernel_dcache_changes`（这个名字所在条带的修改次数加上不限于一个名字的修改次数），`kernel_dcache_add` 时变了就不存。否则修改之前的回答在修改已经处理过之后才存入，不会再有事件让它失效：TRUST 挂载上一个"不存在"会一直留着。
- 条目没有节点时，解析器自己再问一次目录并把节点交给条目。条目这时可能已经离开缓存（被清空，或被另一个线程较新的回答替换），`kernel_dcache_set_node` 不收，节点就归这次解析持有。以前这里把节点丢掉并返回 ENOMEM：四个线程同时创建和列目录时，`openat`、`stat` 偶尔无故失败（`overlay-threads` 在 CI 失败过一次，2026-12-31）。
- 日志的 `head` 在拿到锁之后重新读。以前用锁外读的值，另一个线程先读到更后面时相减回绕，当作落后太多而清空整个缓存：不会答错，但白白丢掉缓存，也让上一条更容易发生。
- overlay 目录 copy-up 从 mkdir 到报告 NODE 事件之间，第三个线程可能已经看到上层目录并在里面建了文件。所以每次修改在生效之前先向整个实例声明，报告之后才撤销（`kernel_dcache_changing`、`kernel_change_end`；`dcache.h` 的 "Changes under way"）。声明还在时，与它有关的 TRUST 条目不用，没有上层的节点不凭计数相信自己，都去问文件系统。
- overlay 节点后来得到的上层目录是一个指针（`OverlayNode.attached`），一次发布。以前先占位、再写节点、再置位，占位失败的线程会拿着空节点（host 描述符 0）去打开文件，得到 ENOTDIR；在这期间 fork 的子进程则永远得不到上层。

测试：`test_dcache` 的 `test_changes_during_lookup`、`test_overlay_cache` 的 `test_copy_up_under_way` 在查找或 mkdir 中间插入另一个线程会做的事，每次都能重现。`attached` 的占位窗口没有单元测试，只在 worker 里插入延时时见过 ENOTDIR；重新读 `head` 那一条和内存不足的路径也没有。

声明对所有进程有效，但不排他（[63-overlay-objects.md](63-overlay-objects.md) 5.4）；overlay 里同时改一个名字的调用由目录的锁排开（5.5）。

overlay 以前先建目录再标成不透明，持有旧目录节点的线程（例如 cwd 在那里）在两步之间重新检查，会把新目录当作自己的上层。现在盖住下层目录的 whiteout 一直留在旁边，节点看到它就不接（`walk_merged`；[63-overlay-objects.md](63-overlay-objects.md) 第 4 节，`test_overlay_steps`）。

## 4. host 目录：`dir_fs` 的快速路径

`host/posix/dir_fs.c` 在一个调用里走自己的路径时（按路径的操作，以及没有缓存的挂载），用 `openat2` 一次打开前缀：从文件系统根开始用 `RESOLVE_IN_ROOT`，从别的目录开始用 `RESOLVE_BENEATH`，都加 `RESOLVE_NO_MAGICLINKS`。内核不支持时（`ENOSYS`）记住并退回逐个分量走。

**只在一个挂载之内、且这个挂载下面没有子挂载时用。** dir_fs 拿到的路径都已经由 core 按挂载切开（core 在路上的每个挂载点都切换文件系统，`core/fs.h`），所以前缀里的一切都属于这个 dir_fs，一次 `openat2` 就够；core 给的前缀里也没有符号链接（core 自己跟随链接）。万一前缀里出现链接（外部刚改过），`openat2` 的处理和逐个分量的走法一样：`RESOLVE_IN_ROOT` 把绝对链接和 `..` 限制在 dir_fs 的根，`RESOLVE_BENEATH` 下越界返回 `EXDEV`，再由逐个分量的走法接手。这条规则写在 `walk_beneath` 的注释里。

不用 `RESOLVE_CACHED`：它只在内核 dcache 全部命中时成功，否则返回 `EAGAIN`，冷路径上就多一次系统调用；而我们自己的缓存已经覆盖了热路径。

macOS 上整条路径的打开只向宿主传 `O_NOFOLLOW_ANY`，它也覆盖末项。
宿主同时收到 `O_NOFOLLOW` 和 `O_NOFOLLOW_ANY` 会返回 `EINVAL`，导致普通文件
和缺失路径都要逐段重试。工作进程保留来宾的原始标志，遇到链接时仍按原语义决定
是否跟随。`test_dir_fs` 验证找到文件、文件缺失、末项链接和中间链接四种情况。

最后一个分量的符号链接惰性处理：先用 `O_NOFOLLOW` 打开或 stat，是链接（`ELOOP` 或 `S_ISLNK`）才再走一遍。

其他 host 侧的改动：`host_uid`/`host_gid` 缓存在原子变量里；属主 xattr 在 Linux 6.13 以上用 `getxattrat`（系统调用 464）直接按目录描述符读，不再拼 `/proc/self/fd/N` 路径，内核不支持时退回原来的方式。

## 4a. overlay（`core/fs/overlayfs.c`）

像 Linux 的 `ovl_entry`：overlay 的目录节点（`OverlayNode`）持有它在每一层的节点（有 upper 时先是 upper，然后按顺序是各 lower）、合并到了哪些层、是否 opaque。`lookup(父节点, 名字)` 从上到下问父节点持有的每一层一次，遇到文件、whiteout（`.wh.NAME` 或 0:0 字符设备）或 opaque 目录（`.wh..wh..opq`）就停。缓存未命中时每层至多一次 host 调用；一层只有在下面某层有这个名字时才再问一次 whiteout，不论它自己有没有这个名字（whiteout 可以和名字并存，63-overlay-objects.md 4.1），所以只在 lower 里有、而 upper 也有这个目录时，upper 要问两次（名字和 `.wh.名字`），两层都有的目录问三次（加上 opaque）。命中时零次。目录的身份是（overlay 的 dev，最底层编号加该层 ino），copy-up 不改变它。

**双层目录的批量查询。** 当 macOS 的根目录和可写层都由同一个代理管理时，
挂载计划为这个 overlay 安装 `stat_tree` 和 `open_tree`。从根开始的属性查询先用
`take_whole` 排除跨挂载、回退目录和点分量。即使只剩根下一个名字，上层条目、
白化标记和下层条目也可能各需一次往返，因此同样由代理一次查询。末项链接
按调用者的跟随标志处理，保留末尾斜杠的目录要求。代理在本地逐级执行 `step`，沿途的
目录描述符用完即关。遇到无法判断的错误、需要逐层判权的目录时，
交回原路径解析器。只有具备搜索权限覆盖能力的调用者可以穿过非全员可搜索的目录。

**挂载点之前的目录。** 从根做元数据查询时，如果遇到第一个挂载点，且其前面有至少
两个正常分量，可以把这些分量合成一次 `stat_tree`。代理确认祖先可搜索，核心再
检查父目录的类型和搜索权限，然后由 `enter_mount` 进入挂载点。覆盖的名字本身
可能在下层不存在。父目录不存在、遇到链接、需要逐级判权或后备树时沿原路径解析。

对允许跟随链接的整路径 stat，若调用者有搜索权限覆盖能力，根和目标挂载由同一
代理管理，`stat_crossing` 可把父目录和挂载内后缀放在一个 `ROOTFS_STAT_WHOLE`
请求中。代理先重新查询叠加层父目录，确认为目录后才从目标挂载根查询后缀。
只有后缀明确不存在时才能直接返回 ENOENT。后缀含点分量、空分量、另一挂载点，
或需要跟随链接时走原解析器。核心仍进入目标挂载并检查完整来宾路径。

**嵌套卷的祖先查询。** Darwin 的 `statfs` 和 `fstatfs` 要找出同一设备上最靠近根的
连续目录。对根叠加层，核心先检查挂载、进程根和每级容器访问限制。`volume_tree`
在一次 `ROOTFS_OVERLAY_STAT` 中逐级遍历父路径，按合并目录的底层设备号记录
最后一次设备变化处的前缀长度。不能用 `descend` 跳过中间目录。描述符原来的名字
可能已经消失，因此从父目录查起。父目录与目标设备不同则原路径就是边界。
若最上层分量仍在同一设备，继续用原解析器核对根目录。查询遇到链接、白化、
不可搜索的祖先或不确定的设备号时，退回逐级查找。

Darwin 按路径查询 `statfs` 时，用 `kernel_path_resolve_stat` 同时取得路径及属性。
若这次解析已确认叠加层目标存在，`kernel_overlayfs_statfs_known` 直接读取可写层
的实时卷统计并设置叠加层 fsid，省去在同一调用中再次遍历路径。没有取得属性时
仍走挂载的常规查询。白化或不透明标记隐藏的目标必须返回 ENOENT，父目录没有
搜索权限时返回 EACCES。检查 I 同时验证独立挂载和直接访问叠加层两种情况。

查询结果都仅在当前调用内使用。即使来宾只读，宿主也能修改下层而不经过来宾
目录项变更日志，故不跨调用保存属性、卷边界或 ENOENT。检查 E 的 `test_fs_path`
和 `test_overlayfs` 覆盖查询次数、重新挂载、白化、不透明标记、权限和设备边界。
检查 I 的 `darwin_overlay_refresh.py` 与 `darwin_volume_attrs` 逐次握手，在同一进程
两次查询间从宿主修改文件及挂载点的父目录，并核对原生和来宾结果。未保证宿主
与查询并发改名时的原子快照，也未在非 Darwin 宿主上启用这两个代理操作。

逐段解析在来宾根目录中遇到已确认的符号链接时，若还需要读取目标，工作进程可以
只把该链接的名字交给 `stat_tree`，用 `KERNEL_TREE_READLINK` 请求原文。
代理在一次调用中重新选择可见层并读取目标，省去逐层查询和白化标记检查的往返。
只接受 `KERNEL_FS_RAW_LINK`，其他结果仍由原来的 `readlink` 处理。
后缀留在工作进程中，由 `kernel_walk_follow` 计数并继续检查挂载点。
检查 E 的 `test_fs_path` 覆盖目标变化、相对和绝对链接、拒绝探测、禁止跟随和循环链接。

整条路径查询允许跟随链接时，代理从已选中的层读取链接内容，把未走的后缀一并返回。
相对目标开头的 `../` 可以退掉已经查过且没有跨挂载的目录。一旦出现新名字，
后面的点分量都交回来宾解析。代理不在宿主跟随链接，工作进程从
来宾根重新解析返回的绝对路径，重新检查挂载点和可见性，并保留末尾斜杠。
逐段解析和整条路径重试共用 40 次链接上限。原名回退重走时不重复计数。
链接内容不可读或拼接后过长时仍逐段解析。检查 I 让绝对链接再指向
相对链接，并核对末尾斜杠、循环链接和上层替换。核心测试另检查跨挂载和第 41 个链接。

末项是符号链接时，`lstat` 直接使用可见层的链接属性，`readlink` 原样返回链接内容，
保留相对目标开头的 `../`。短缓冲区按来宾提供的长度截断，不补零。
`O_NOFOLLOW` 允许解析中间链接，遇到末项链接仍交回逐段解析。
检查 I 的 `darwin_volume_attrs.c` 在原生和 Shadow 中创建相对目录别名和悬空链接，
核对短读、完整读和末项拒绝跟随，再将该链接换成目录并验证能从别名打开。

在 10 核 M1 Max 上交替运行三轮 `tests/perf/darwin_metadata.py`。对
`/etc/localtime` 的 stat 中位耗时从原生的 965.7 倍降至 151.2 倍
（5.673 毫秒降至 0.888 毫秒），打开并关闭从 288.0 倍降至 45.0 倍
（6.026 毫秒降至 0.942 毫秒）。两项均三轮改善。同期宿主负载波动很大，
这组数据只衡量文件操作，不能据此推算应用启动时间。

后续在同一台机器上与 `4153699a5` 交替运行五轮。CoreFoundation 框架链接的
`lstat` 中位耗时从 1.280 降到 0.181 毫秒（原生的 752.9 倍降至 106.2 倍），
`readlink` 从 0.687 降到 0.162 毫秒（654.7 倍降至 154.5 倍），两项均五轮改善。
其他项目有快有慢。另在 Claude 冷启动时跟踪到，对已挂载 Preboot 下缺失的
日志配置文件，经过相对链接并带 `O_NOFOLLOW` 打开时，最常见的代理请求次数
从 17 次降到 15 次，修正宿主打开标志后降到 6 次。三次跟踪的系统负载不同。

进入只含下层的目录后，如果调用者具有目录搜索权限覆盖能力，可以一次打开
剩余的父目录。先检查各段长度、保留名和点分量，再用 `O_NOFOLLOW_ANY` 拒绝
路径中任何位置的符号链接。仅成功时才替换当前持有的目录句柄，失败时从原位置
逐级解析。末项仍由 `step` 检查。检查 I 在下层目录中放置指向合并目录的相对
链接，验证登录 shell 通过链接读到上层替换的值。

* `ROOTFS_OVERLAY_STAT` 可直接返回普通文件或目录的属性。确认各可见层中没有
  该名字，或被 whiteout、opaque 规则遮蔽时，本次请求返回 `ENOENT`。
  调用方仍检查容器可见性和尾斜杠。不会把负查找结果保留到下次请求。
  `access` 可直接用这次取得的模式、属主和组做权限检查，仍区分真实身份与
  `AT_EACCESS`，写入仍检查只读挂载。文件系统提供独立的 `access` 时，先走到
  父目录，把末项名字交给它判断。
* `ROOTFS_OVERLAY_OPEN_READ` 用于有权限覆盖能力的只读打开。末项为下层普通文件时，
  代理在检查上层、whiteout 和 opaque 后交回下层父目录描述符。工作进程仍用
  原来的文件系统接口打开末项，不跟随替换后的符号链接。遇到目录替换
  或缺少独立父目录句柄时逐段重试。写入、创建、截断和 `O_PATH` 不使用这个请求。
  代理无法确定可见层时返回 `KERNEL_FS_WALK`，继续逐级解析。若已经选定下层
  普通文件，实际只读打开返回 `EACCES` 时直接返回该错误。重新从原路径走一遍
  可能因并发改名改变错误或打开别的文件。该规则只适用于 `open_tree` 的最终打开，
  不改变沙箱预检和其他整路径接口的回退条件。检查 E 的 `test_fs_path` 分别模拟
  明确拒绝和无法确定的查询。
  末项为下层独有的目录时，与下述目录打开共用同一流程。
* `ROOTFS_OVERLAY_OPEN_DIR` 仅用于有权限覆盖能力的只读 `O_DIRECTORY` 打开。
  末项仅在下层时，代理交回下层目录描述符和原始属性。工作进程用查询前的目录
  缓存代数构造普通 overlay 目录，沿用合并枚举和 copy-up 后的刷新逻辑。
  上层或合并目录仍走原流程。`.` 和 `..` 沿用打开目录时的 inode，
  不再为这两条合成记录分别向代理查询属性。
* 一次枚举一层时，`ROOTFS_LIST_SMALL` 带上调用者的缓冲区容量。完整的
  getdents64 记录不超过 4 KiB 时直接放在回复中，超过 4 KiB 到 16 KiB 时
  通过非阻塞管道交回完整快照。超限、分配失败或管道短写时丢弃前缀，
  再走 `ROOTFS_LIST` 的可定位临时文件。回调返回的错误原样传出，避免重复枚举。
  各条路径沿用相同的过滤和合并规则，重新打开目录会重新取快照。
* 打开的目录按批读取快照，共享偏移只越过已交付的整条记录。检查 I 的
  `darwin_overlay_refresh.py` 在两次打开之间增删宿主条目，跨过两个容量边界，
  同时核对上层重名、whiteout 和回退后的完整性。`test_overlayfs` 检查来源溢出、
  错误长度和回调中止。

macOS 文件代理的每条专用流连接同时只有一个待答请求。发送时把原来的四字节
长度和正文放进同一次发送，描述符只随首段传递。接收方按实际字节数补齐长度和
正文，拒绝越界长度、多余数据和截断帧。共享数据报通道仍使用原来的报文。
检查 I 的 `darwin_shell_env.py` 在合并目录下两次打开同一个下层文件，交替读取并
核对两个描述符的文件位置，同时检查登录 shell 导出的结果。

直连模式继续使用目录缓存。overlay 重验条目时只比较设备号、inode、类型和
变更时间。有 `lookup_identity` 的层可以省去读取目录标志的开销，未提供它
的层仍调用 `lookup`。上层的目录标志由代理在返回属性前单独校验。
macOS 直连目录检查两段相对路径时，可以用限制在起始目录下且不跟随符号链接的
`fstatat` 确认缺失，避免为了不存在的遮蔽标记打开父目录。存在的条目和其他
错误仍走常规解析，保留属主记录和权限检查。

**过期的合并信息。** 目录 copy-up、改名之后，别处持有的旧节点（cwd、打开的目录、另一个进程缓存的条目）会过期。overlay 在这些修改之后报告：

| 修改 | 报告 |
| --- | --- |
| 文件 copy-up | 这个名字（`kernel_files_entry_changed`） |
| 目录 copy-up（连同上面每个还没有 upper 的目录） | 每个复制的目录：NODE |
| 目录改名 | 被移动的目录：NODE（节点里记的路径要重新取） |
| unlink、rmdir、mkdir、rename 本身 | 和其他文件系统一样，由 core 按名字报告 |

节点记着上次检查时的代数；之后再用到时代数变了，就重新检查：没有 upper 的去找 upper，有 upper 的问 upper 它现在在哪（`describe`）。同一进程里的 copy-up 直接把 upper 装进节点。没有日志（没有实例共享内存）时，其他进程的 copy-up 对本进程已持有的节点不可见，overlay 这时也不缓存（TRUST 退为 REVALIDATE，revalidate 重新走一步）。

列目录也按节点读各层。

## 5. 快照

缓存不进快照：`kernel_snapshot_restore` 一开始就清空缓存（`kernel_dcache_flush`），恢复的进程、Windows fork 的子进程、新 worker 都从空缓存开始。挂载根和 cwd 的身份在恢复后第一次用到时重新取得。

## 6. 测试

- `tests/core/test_dcache.c`：命中统计；rename、unlink、exchange 后的一致性；负条目；chmod、fchmod 后权限立即生效；`..` 不出根、符号链接循环；跨挂载；另一个进程（fork）的修改，包括日志溢出；TRUST 和 REVALIDATE 下的外部修改。
- `tests/linux/smoke.c` 的 `paths` 和 `external`（`tests/linux/run.sh` 里的 `*-paths-*`）：三种策略下 guest 里父子进程互相看到对方的修改；REVALIDATE 下看到 host 在实例之外的改名。
- `tests/core/test_overlay_cache.c`：tmpfs upper 加 imagefs lower（Windows rootfs 的组合）的 overlay，策略 TRUST；第二遍走零次未命中、负条目；unlink 和 rmdir 的 whiteout、rmdir 再 mkdir 的 opaque；fork 的子进程 copy-up 深层目录、跨层改名、删除 lower 文件、在负条目上新建、改名父进程 cwd 所在的目录之后，父进程经缓存、cwd、打开的目录和 `openat` 都看到新状态；同一进程里 cwd 和打开的目录在 copy-up、改名之后。`test_overlayfs.c` 不变。
- `tests/linux/smoke.c` 的 `overlay`（`*-overlay`，`ELFRUN_ROOT_UPPER`）：父进程 cd 进只在 lower 里的目录并打开它，子进程在里面新建文件（copy-up）、把 lower 的文件移到另一个目录、删掉 lower 的文件，父进程立刻看到。

## 7. 测量

`strace -f -c` 下运行 `micro -b 0 io.walk`（受限根，TRUST）：建 2201 个条目、走两遍、再删掉，约 11800 次 guest 路径调用。

| host 系统调用 | 之前 | 之后 |
| --- | --- | --- |
| openat | 131250 | 2815 |
| close | 131852 | 3414 |
| newfstatat | 56627 | 10809 |
| lgetxattr | 52627 | 0 |
| getuid、getgid | 各 53231 | 0 |
| readlinkat、readlink | 4604 | 2009 |
| 合计 | 496141 | 31150 |

每次 guest 路径调用的 host 系统调用从约 42 次降到约 2.6 次，其中打开从约 11 次降到 0.24 次。

overlay 根（`ELFRUN_ROOT` 为 lower，`ELFRUN_ROOT_UPPER` 为空的 upper），同样的 `io.walk`：

| host 系统调用 | 之前（按路径） | 之后（按节点并缓存） |
| --- | --- | --- |
| newfstatat | 768698 | 22292 |
| openat2 | 430828 | 3 |
| close | 434886 | 5274 |
| getxattr | 137298 | 1812 |
| 合计 | 1789998 | 47736 |

`io.walk` 的时间（shadow 引擎）：受限根约 2.2 µs/条目（不变），overlay 根从约 58 µs/条目降到约 2.8 µs/条目（原生 0.7）。`start.python`（benchmark rootfs 加 upper）的 host 系统调用从 5667 降到 1421（不加 upper 时 1364），启动时间在噪声之内（约 60 到 68 ms，两者都是）。`tests/perf` 新增 `io.walk-overlay`。

## 7a. 每个系统调用的开销（io.walk 走向原生）

受限根下的 `io.walk`（musl 的 `nftw`，2201 个条目）每个条目约 1.6 次 guest 系统调用（`fstatat`、`openat`、`getdents64`、`close`）。原生每个条目约 700 ns，其中大部分是 host 内核本身（路径查找、ext4 读目录）；vmia 的每次调用在这之上的开销按下面的预算衡量：

| 部分 | 预算 | 现在（这台 VM 上量的） |
| --- | --- | --- |
| 进出（trampoline 的 XSAVEOPT/XRSTOR、`popfq`、上下文复制、回到翻译代码） | 约 20 ns | `sys.getpid`（不进 host）120 ns，原生 71 ns；其中 XSAVE/XRSTOR 和 `popfq` 约 55 ns |
| 信号检查（没有待处理的信号时） | 一次标志测试 | 两个队列各两次普通读（`kernel_signal_queue_take` 的轮次计数），`forward` 一次读 |
| vDSO 时钟页是否该刷新 | 不读计数器 | 读一次 host 的粗时钟（Linux 约 3.4 ns） |
| 4 个分量的 dcache 命中 | 50 到 80 ns | 每个分量一次 `kernel_dcache_find`（自旋锁、哈希），挂载检查一次位测试 |
| 权限检查和 stat 转换、属主 | 约 25 ns | 属主命中缓存时零次 host 调用 |
| seccomp 过滤器 | 20 到 40 ns | 约 6 ns（每次 host 调用；8 条指令，结果只取决于架构和号码，内核的动作缓存直接放行） |

这一轮的改动（每项一个提交）：

1. **属主缓存**（`core/owner.c`）：属主记录（xattr `user.vmia.owner`，Windows 上的 EA `VMIA.OWNER`）按文件身份和改变时间缓存（Linux/macOS 的 dev、ino、ctime 纳秒；Windows 的卷序列号、FileId、ChangeTime），2048 组 × 4 路。读之前记下时间，改变时间离那时不到 50 ms 的（“racy”，像 git 的 racy-clean）不当作干净；本实例的 chown 和 dcache 日志的 INODE/NODE/FLUSH 事件让条目失效；fork 之后锁重置。外部（实例之外）改 xattr 必然改 ctime，下一次 stat 就重新读。host 只提供“读一条记录”。
2. **目录列表**（`core/fs/listing.c`）：core 持有缓冲区、位置（最后给出的记录的 `d_off`，`telldir` 和 `lseek(SEEK_CUR)` 的值）、seek 和 rewind、把整条记录交给任意大小的 guest 缓冲区；host 只提供“读下一批”和“移到一个 cookie”。Linux 直接用 `getdents64` 和 `lseek`（不再 `fstat`、`dup`、`fdopendir`、`rewinddir`、第二次 `close`），macOS 用 `readdir`/`telldir`/`seekdir`，Windows 用已有的 `FileIdBothDirectoryInfo` 批次。
3. **解析的快速路径**（`core/fs.c`）：解析时的 guest 路径就地追加、截回，长度随身带；某个分量处只有当某个挂载前缀恰好这么长（`KernelFiles.prefix_lengths` 的一位）时才找挂载，再按长度和 `memcmp` 比；解析的状态（几十 KiB）从几个无锁的备用槽取，不再每次 `malloc`/`free`。挂载仍按 guest 路径做键：`mount(2)` 记下的就是词法规范化的路径，每个进程从实例的表接上挂载；按节点身份做键需要路上每个目录的身份，没有缓存策略的 host 文件系统拿不到。长度过滤让常见情况同样便宜。`host/posix/dir_fs.c` 收到的一个名字（core 按节点走时给的都是）不再走一遍步进。
4. **系统调用出口**：没有待处理信号时不再取队列的锁（`taking` 改成轮次计数：读到两个相同的偶数之间的位为空就返回），`forward` 先读再交换；vDSO 页的刷新按 host 粗时钟判断（`host_clock_coarse_ns`，晚到至多一个时钟节拍）；回到翻译代码时先查查找表（`continue_unlocked`，和翻译代码自己的间接跳转一样），只有没找到、正在回收代码空间或要链接时才拿引擎的锁。回收（`recycle_locked`）和它的配合见那里的注释和 `tests/linux/jit.c` 的 churn。
5. **seccomp**：量过，不在预算之上，没有改。
6. **Windows 的 stat**：`FileStatInformation` 加卷信息两次 native 调用（以前四次）；没有这个信息类的 host（Windows 10 1709 之前，wine 9）退回原来的调用。

7. **O_DIRECTORY 打开的不问是否终端**（每个 `opendir` 少一次 fstat；musl 的 `nftw` 不带 O_DIRECTORY，io.walk 不受影响）。

这台 VM 没有硬件性能计数器（`perf stat -e instructions` 不支持），所以主要依据是确定的 host 系统调用数，CPU 时间（`perf stat` 的 task-clock，减去一次遍历的启动，交错运行的中位数，机器有负载）只作参考：

| 提交 | io.walk host 调用/遍历 | io.walk-overlay host 调用/遍历 | io.walk CPU ns/条目 | sys.getpid ns |
| --- | --- | --- | --- | --- |
| 之前 | 7621 | 9451 | 2108 | 158 |
| 属主缓存 | 5223 | | 1910 | |
| 目录列表 | 3610 | | 1804 | |
| 解析快速路径 | 3617 | | 1644 | |
| 系统调用出口（信号） | 3617 | | 1486 | 133 |
| vDSO 粗时钟、无锁回到翻译代码 | 3617 | 4224 | 1435 | 120 |
| 原生 | 3616 | | 743 到 791 | 71 |

（前五行来自同一次交错运行，原生 791；最后一行来自另一次，那次“之前”是 2091、原生 743。overlay 的 CPU 时间 2699 → 1948 ns/条目，原生 826。）io.walk 从约 2.7 倍原生到约 1.9 倍。

剩下的差距（约 700 ns/条目，按 perf 的采样分摊；host 内核部分两边相同）：

- 进出约 120 ns/次、约 200 ns/条目：主要是 XSAVEOPT/XRSTOR（worker 的 C 代码和它链接的 glibc 会用任何向量寄存器，包括 AVX-512，所以要存全部状态）和 `popfq`，其次是进程锁、上下文复制。要到预算的 20 ns 只能让 C 代码不碰向量寄存器（单独编译、不用 glibc 的字符串函数）再只存通用寄存器，这超出本轮。
- core 的路径解析约 17% 的样本、约 250 ns/条目：每个分量一次 `kernel_dcache_find`（自旋锁、哈希、字符串比较、LRU 链表的移动）和 `kernel_dentry_node`、`kernel_dcache_put`，以及 `kernel_walk_next` 的 `strspn`/`strcspn`。可以做的：命中时不移动 LRU（用引用位），一次加锁取到条目和节点，最后一个分量之前的目录按（目录身份，名字）做 per-thread 的小缓存。
- stat 转换和属主缓存的查找约 5%：属主缓存每次查找碰 4 个槽（cache miss），可以改成先比较紧凑的标签。
- Windows 的进出还有两次 `InterlockedExchange(in_host)`：它和发信号的线程之间是 Dekker 式的配合（先置标志再读 safe_point），不能换成普通写。

## 8. 尚未完成

- Windows 的 host 目录（`windows/dir_fs.c`）有 `revalidate`（FileId 和 ChangeTime），但默认仍是 NONE：缓存最多保持 256 个目录句柄打开，NTFS 上一个目录下面有打开的句柄时它可能不能改名，这还没有在真正的 Windows 上试过。
- cwd 在一个被 rmdir、又在原处 mkdir 的 overlay 目录里时，行为和 Linux 不完全相同：没有 upper 的节点按路径重新检查，可能接上新目录（Linux 上 cwd 留在已删除的目录）。

## 9. 不可变层的索引（`core/fs/indexfs.h`、`core/fs/indexfs.c`）

目标：不可变层上的元数据调用（stat、fstatat、statx、getdents、readlink、access、打开一个不存在的名字）由 core 里的索引回答，**零次 host 调用**，三个 host 都一样。

### 契约

不可变层是“挂载它的实例运行期间，没有任何东西改它，实例自己也不改”的层。只有两种：

| 层 | 怎么声明 |
| --- | --- |
| rootfs 镜像（`ELFROOT` pack，`core/fs/imagefs.h`） | 总是：镜像只读（原生宿主就地映射，wasm 预载进内存，都经数据源读），内容由 sha256 确定 |
| host 目录 | 调用者承诺：Linux worker 的 `ELFRUN_ROOT_CACHE=immutable`（`ELFRUN_ROOT`）；Windows 的 `--mount /GUEST=DIR:immutable`；macOS launcher 的根加 `ELFRUN_ROOT_CACHE=immutable`（和 `ELFRUN_WRITABLE_ROOT=1` 互斥） |

不可变层的挂载是只读的，或者是 overlay 的 lower 层（Linux：`ELFRUN_ROOT_UPPER`；Windows：`--rootfs-writable`、`--rootfs-upper`），实例的修改只进 upper 层。upper 层、tmpfs、`/dev`、没有声明的 host 目录都不是不可变层。

索引回答的：`lookup`、`stat`（`stat`/`lstat`/`fstatat`/`statx`/`access` 都经它，`access` 按 stat 的 mode）、`readlink`、打开和列目录（目录的打开文件是索引自己的，`getdents`、`fstat`、`fchdir`、`/proc/self/fd` 的描述都不碰 host）、不存在的名字（`ENOENT`、`ENOTDIR`、`ELOOP` 由索引判断）、写（`EROFS`：写打开、`O_TRUNC`、创建；改名字的操作没有槽，挂载本来就是只读的）。仍然问 host 的：打开不是目录的文件（它的数据，见下面“惰性的 host fd”）、`statfs`（空闲空间会变，不是名字的元数据；结果加上 `ST_RDONLY`）。

### 怎么建：第一次碰到时按目录填，只在进程内存里

一个目录在第一次有人往里看（查一个名字、列它、打开它）时填：源（`KernelIndexSource`）列出它的全部名字，给出每个条目的 stat 和每个链接的目标，索引全部留下。之后这个目录的一切都从内存回答，填过的目录永不改变。

- **不在挂载时建全量。** bench 的 Alpine rootfs 有 8116 个条目；挂载时全走一遍要约一万次 host 调用，每次启动都付，而 `start.python` 这样的程序只碰几十个目录。按目录填，进程只为它碰到的目录各付一次，挂载本身零成本（只 stat 根一次）。
- **不持久化。** host 目录的持久索引要有正确性的说法：下次启动时怎么知道目录没变？没有 inotify/fanotify（不用，见第 3 节），能做的只有逐个目录比 ctime，那就是按目录付 host 调用，省不下什么；比内容哈希更贵。不比较，就是把契约从“这个实例运行期间”扩大到“从建索引到永远”，host 上两次运行之间改了 rootfs（升级包）就会被静默地答成旧的。所以 host 目录的索引只活在进程里，契约的窗口等于实例的生命期。真正持久的索引已经有了：rootfs 镜像本身就是持久化的索引（就地读，身份是 sha256，内容不可能和自己不一致），imagefs 只是 indexfs 的另一个源。
- **并发。** 填目录不拿锁：源的调用会阻塞（Linux 的 `dir_fs` 打开时 `block_begin` 放掉进程的大锁），所以不能在锁里调源。填好的目录用一次 compare-and-swap 发布，读者无锁；两个线程同时填同一个目录时都建，先发布的赢，另一个释放自己的。
- **进程。** 索引属于 host 进程：host fork 连同它复制给子进程（写时复制）；Windows fork 的子进程（新 worker）、恢复的进程从空的开始。实例里的每个进程各自填。

### 每个条目的内存

一个目录填好后是一整块 `calloc`：条目数组（按源列出的顺序，`getdents` 照这个顺序给）、子目录的 `IndexDir`、开放寻址的哈希槽（`uint32`，至少 2n+1 个，取 2 的幂）、名字和链接目标的字符串。

| 部分 | 字节 |
| --- | --- |
| `IndexEntry`（`KernelStat` 160，cookie，名字和目标的指针，子目录指针，长度和 FNV-1a 哈希） | 208 |
| 名字（加 NUL） | 平均约 12 |
| 哈希槽 | 8 到 16 |
| 链接的目标（加 NUL） | 只有链接 |
| 每个目录：`IndexDir` 24 加块头 40 | 64 / 目录 |

约 230 到 250 字节一个条目；整个 Alpine rootfs 全碰一遍约 2 MB，只碰到的目录才占。stat 占了大头，以后可以只存 guest 看得到的字段压到一半左右。

### 惰性的 host fd

目录不开 host 描述符：索引自己的打开文件就是目录。其他文件（普通文件、设备、FIFO、`O_PATH` 的链接）在 guest 打开它时才由源打开，用的是从层根开始的路径加 `KOPEN_NOFOLLOW`（路径上的链接已经由 core 用索引跟随过）。Linux 的 `dir_fs` 为此一次 `openat2`（`open_whole`：和第 4 节同样的 `RESOLVE_IN_ROOT`/`RESOLVE_BENEATH` 规则，不创建，失败就交回逐个分量的走法）。打开的是 host 文件，`read`、`mmap`（Linux worker 映射 host 文件）、`fstat` 都照旧经 host。imagefs 的源返回镜像里的文件（Windows 映射成 section 的拷贝）。

### 和 overlay、属主、快照的关系

- **overlay。** 索引就是一个有 `lookup` 的 `KernelFsOps`，直接当 overlay 的 lower 层（`KernelFsLayer`，现在在 `core/fs.h`）；overlay 没有为它写任何特殊代码。lower 未命中的查找和列目录（`kernel_fs_list`，overlay 和索引共用）都是内存；copy-up 经索引的打开读 lower 文件（照样校验），写进 upper；whiteout 和 opaque 标记只在 upper 里，索引看不到也不需要看到。upper 用它自己的策略：Linux 上 `ELFRUN_ROOT_CACHE=immutable` 只给 lower，upper 是 `TRUST`（实例会改它）。overlay 的策略取最弱的，所以是 `TRUST`，lower 的条目不复核。
- **属主（`core/owner.c`）。** 源给的 stat 已经应用了属主记录（`dir_fs` 的 lookup/stat 调 `host_owner_apply_at`，imagefs 读 `ELFROOT3` 的记录），索引存的就是 guest 看到的 uid、gid、mode，之后不再查属主缓存。层是只读的，guest 改不了属主；host 改 xattr 属于违反契约（见下）。
- **快照。** 索引不进快照，`snapshot` 报告源的身份：imagefs 是 `imagefs` 加 sha256，host 目录是那个目录本来的身份（`dir` 种类，和不加索引时相同）。所以加不加索引拍的快照可以互相恢复，`--remap` 的规则不变。恢复的进程从空索引开始；打开的目录按描述（`/` 加路径）重新打开。

### 违反契约时会怎样（如实）

文件系统看不到修改（没有监视），只在打开时能看到一部分：

- **能发现的：** 经源打开的文件（普通文件等），打开后 `fstat` 和索引比较 dev、ino、大小、类型、mtime、ctime（纳秒）；任何一个不同就关掉它，返回 `ESTALE`，并在 host 的 stderr 上报告一次（`vmia: /PATH changed in a layer declared immutable; refusing it (ESTALE)`）。改内容一定改 ctime（用户设不了 ctime），所以在 ctime 可靠的文件系统上，被改过的文件打不开，而不是读出新旧混合的东西。多一次 `fstat`。
- **发现不了的：** 填过的目录里新加的名字（继续 `ENOENT`）、删掉的名字（stat 仍然成功；打开时 host 报 `ENOENT`，照实传给 guest）、改名、改 mode/属主/时间（stat 报旧值）、链接改了目标（跟随旧目标）、目录的列表。已经打开的描述符和已有的映射直接看到 host 上的新内容。实例的各个进程在不同时间填自己的索引，违反契约之后它们可能看到不同的状态。
- **填目录时：** 列出之后、stat 之前消失的名字跳过；列不出的目录（权限等）把错误交给 guest 的那次调用。
- 访问时间（atime）是填目录时的值，读文件不更新它。

一句话：契约成立时答案精确；契约被破坏时，打开会拒绝改过的文件，其余的答案停在填目录的那一刻。

### 实现和各 host

- `core/fs/indexfs.c`：索引本身和 `KernelFsOps`；一个通用的源 `kernel_indexfs_init_layer`（任何有 `open`、目录的 `getdents`、`lookup` 或 `stat`、`readlink` 的文件系统）。
- `core/fs/imagefs.c`：原来自己的 walk、lookup、getdents 是一个索引，现在删掉，只剩镜像的源（列目录、填 stat、按 cookie 打开、sha256）和文件读取；`kernel_imagefs_ops` 不再存在，挂载用 `kernel_indexfs_ops` 和 `KernelImageFs.index`。
- 镜像的字节经数据源 `KernelImageSource`（`core/fs/imagefs.h`，不含宿主头文件）读：`read(context, offset, out, length)`，加上可选的"整个镜像就在内存里"的 `bytes`。头、记录表和字符串池（`pool_end` 之前）在文件系统存在期间常驻内存：源有 `bytes` 就就地用，没有就开头读一次拷进来；文件内容、链接目标、校验和 sha256 都经 `read`。`kernel_imagefs_contents`（装载器免拷贝地取 ELF）只对就地的源成立，其余的源回 `-EINVAL`，调用方照旧读。原生宿主不变：`kernel_imagefs_init(fs, bytes, size)` 就是映射出来的内存做源；wasm 的嵌入方把预载的包交给 `kernel_imagefs_open`（`host/wasm`）。按块取的源（浏览器里的 HTTP Range，34 第 8.2 节）以后对没到的块回 `-EAGAIN` 并给一个等待队列，读停下、块到了重做；今天没有源这样回答，`read` 和装载器的读也还没有开放停下（`KernelImageSource.read` 的注释）。测试：`tests/core/test_imagefs.c` 的 `test_source`（不在内存里的源：stat 跟链接、readlink、pread、源的错误传到读、`contents` 拒绝、同一个镜像的快照身份相同、开头部分或链接读不到时拒绝挂载）。
- `core/fs/listing.c`：`kernel_fs_list`、`kernel_fs_list_open`，overlay 读各层和索引填目录共用。
- Linux（`worker/linux_x86_64.c`）：`ELFRUN_ROOT_CACHE=immutable` 用 `kernel_indexfs_init_layer` 包住 `ELFRUN_ROOT` 的 `dir_fs`；`host/posix/dir_fs.c` 加 `open_whole`。
- Windows（`host/win32/mounts.c`）：`--mount ...:immutable` 经 `OPTION_MOUNT_IMMUTABLE` 和挂载记录传给 worker 和 fork 的子进程，用索引包住 `windows_dir_fs`。
- macOS（`host/darwin/rootfs.c`、`proxy_fs.c`）：launcher 在 `ROOTFS_MOUNTS` 的回答里加 `immutable` 位（后来成了每个挂载的 `ROOTFS_IMMUTABLE` 标志，31-cli.md"挂载"），worker 用索引包住根的 `proxy_fs`，名字和 stat 不再每次经 broker 往返。这样的根里不能 bind 或 connect guest 的 Unix socket（本来也是只读的）。只编译检查过（检查 G）。

### 测试

- `tests/core`：`test_imagefs.c`、`test_overlayfs.c`、`test_overlay_cache.c` 经索引挂载镜像（原来的测试全部照旧通过）。
- `tests/linux/run.sh` 的 `shadow-immutable*`：`smoke immutable`（`EROFS`、`ENOENT`、`ENOTDIR`、链接、悬空链接、`readlink`、`access`、`statfs` 的只读位、列目录、`openat`、`/proc/self/fd`、`fchdir`/`getcwd`、`..`、fork 的子进程）；`smoke statwalk /` 打印每个条目的 lstat（除 atime）、链接目标和跟随后的 stat、普通文件能否打开且是同一个 inode、目录的列表，加索引和不加（`trust`）的输出必须逐字节相同，在带链接和 FIFO 的树上，有 `VMIA_TEST_ROOTFS` 时也在它的一份拷贝上（Alpine：8116 个条目、24884 行，相同）；`smoke overlay` 在索引做 lower 时全部通过；`immutable-changed`：host 在实例运行中改 `/etc/issue`，打开得到 `ESTALE`。
- `tools/wine_smoke.sh`：dlopen 的检查（本进程和 fork 的子进程）在 `--mount /=DIR:immutable` 下再跑一遍；`statwalk` 比较加不加 `:immutable`，只有 `..` 不同：Windows 的 host 列表把 `..` 的 inode 给成目录自己的（`host_file.c`），索引给父目录的，和 Linux 一样。

### 测量

`tests/perf` 新增 `io.walk-image`：和 `io.walk` 同样的 2201 个条目，但树在 bench 根建好时就做好（`micro -m`），根声明为不可变（`image` 根）；`io.walk` 在运行中建树，它的根不能是不可变的，所以不受影响。

`strace -c -f`，`micro io.walk-image` 在同一棵树上，整个 worker 进程：

| | 2 遍（`-b 0`） | 约 10 遍（`-b 200`） | 每遍 |
| --- | --- | --- | --- |
| `trust` | 8164 | 22594 | 约 3600（和 io.walk 的 3617 相同） |
| `immutable` | 3973 | 3969 | **0**（第一遍填索引：newfstatat 2214、getdents64 408、openat2 203，加上目录打开的 fstat、fcntl、close；其余是启动） |

`bench.py run --matrix main`（shadow 引擎，ns/条目，原生为 1.00）：

| 用例 | 之前 vmia（原生） | 之后 vmia（原生） |
| --- | --- | --- |
| io.walk | 1438（678），x2.12 | 1487（694），x2.14 |
| io.walk-overlay | 1706（625），x2.73 | 1854（762），x2.43 |
| io.small-files（ns/文件） | 25830（19420），x1.33 | 86860（83380），x1.04，这次整台机器都慢 |
| io.walk-image | 没有这个用例；同一个 worker 在同一棵树上用 `trust`：1554 到 1629 | **678（776），x0.87**；同上用 `immutable`：680 到 715 |

不可变根上的遍历比原生还快：原生每个条目要进 host 内核做路径查找和 ext4 的 stat，vmia 只剩进出和 core 的解析。默认策略没有变，cpu.* 和 start.* 抽查在噪声之内（start.static 4.36 → 4.21 ms，start.python 50.7 → 47.7 ms，cpu.fib 36.6 → 36.8 ms，cpu.dispatch 211 → 209 ms，cpu.interp 149 → 147 ms）。

## 10. 无锁的缓存命中（RCU-walk）：量过，没有做

设想：像 Linux 的 RCU-walk，缓存命中时不拿 `dcache.c` 的自旋锁、不加引用、不移动 LRU（条目上加 seqcount，读者校验，变了就退回现在的加锁走法；释放条目和节点等所有线程经过一个静止点，比如系统调用出口；LRU 换成 CLOCK 的引用位）。先量它能省多少，再决定做不做。

**多线程：瓶颈不是这把锁。** 新用例 `io.walk-mt`（`tests/perf`：同一进程的 4 个线程同时 `nftw` 同一棵树，按所有遍历的条目合计计时）。`bench.py run --matrix main --repeat 7`：

| 用例 | 原生 | vmia |
| --- | --- | --- |
| io.walk（单线程） | 795 | 1562 |
| io.walk-mt（4 线程，合计每条目） | 1034 | 7042，比单线程慢 4.5 倍 |

`perf record`（cpu-clock）下 io.walk-mt 的样本约 51% 在 host 内核的任务切换和 futex 唤醒（`finish_task_switch`、`_raw_spin_unlock_irqrestore`），`strace -c` 里 futex 占系统调用时间的 66%（每次 guest 系统调用约 2 次 futex）；`kernel_dcache_find`、`kernel_dentry_node`、`kernel_dcache_put`、`find_locked` 合计约 2.8%。原因是进程锁：Linux worker 是 `KERNEL_LOCKS_COARSE`，每个系统调用整个持有公平的 `big`（`core/kernel_lock.c`），`newfstatat`、`openat` 都是 FD 类；Windows x64 是 `KERNEL_LOCKS_FINE`，FD 类整个持有 `files`。同一进程的路径解析本来就一个接一个，dcache 的锁从不争用；不同进程各有自己的缓存。无锁读取在这里省不下任何东西。要让 io.walk-mt 扩展，得先让路径调用不持有进程锁（描述符表、挂载表、cwd 各自的保护），那是另一件事。

**单线程：上限约 2% 到 4%。** io.walk 的 `perf annotate`：三处加锁（`kernel_dcache_find`、`kernel_dentry_node`、`kernel_dcache_put` 的 `xchg`）合计约 4% 的样本；名字的 FNV-1a 哈希约 2.4%。把锁换成空操作并且命中时不移动 LRU（只为量上限，不正确）的 worker 和原来的交错跑 9 次（`micro -b 300 io.walk`，固定在一个 CPU 上）：中位数 1466 → 1435 ns/条目（−31），最小值 1406 → 1347（−59）。RCU-walk 本身还要付 seqcount 的读和校验、静止点的记录，实际收益会更小，而代价是条目和节点的延迟回收、每个线程的静止状态（阻塞在 host 调用里的线程要算作离线，回到 core 时要重新上线并加一次全屏障）、未命中时从无锁走法转成引用走法。在噪声（这台共享的机器上单次 ±10%）之内的收益不值得这些复杂度，所以没有做。

如果以后路径调用不再持有进程锁，同一组数字要重新量：那时 dcache 的锁会真的被争用，这一节的设计（seqcount、系统调用出口的静止点、CLOCK）就是要做的事。单线程更便宜的改进是减少每个分量的加锁次数（查找时一起取到节点，一次加锁）和哈希的开销。

**拆锁之后（23-roadmap.md 1.2）。** 路径调用现在是 `KSYS_LOCK_PATH`：只拿 `files` 的读侧，同一进程的线程并行解析（Linux 和 Windows x64 都是 `KERNEL_LOCKS_FINE`）。只做这一步时 io.walk-mt 没有变好（手工量 7000 到 10000 ns/条目）：`nftw` 每打开一个目录就有一次 `close` 和一次 `fcntl`，两者仍是 FD 类，拿写侧，读写锁的排队比原来的互斥锁还多。`close` 和 `fcntl` 的描述符命令也改成 PATH 之后（只关 `concurrent` 的文件，其余重跑），争用落到了上面量过的 dcache 自旋锁上：这时它真的被争用了。于是做了这一节设计里最便宜的一半，没有做 RCU：引用计数原子化，`put`、`hold` 不加锁；查找只拿 64 条带之一的桶锁（每条带一个缓存行），命中时标记引用位而不移动 LRU（裁剪时给第二次机会）；改树的操作先拿全局锁再拿条带锁；解析用的备用缓冲按线程错开，各占一个缓存行。

这时单线程反而慢了几个百分点（固定在一个 CPU 上交替跑 `micro -b 300 io.walk`：1361 对 1429 ns/条目）：`perf` 里多出来的几乎全是锁，路径调用拿两把 glibc 读写锁（`mm`、`files`），各一次调用、两次原子操作，原来只拿一把互斥锁。两处改动把它拿了回来：改地址空间的类别（MM_WRITE、ALL）同时拿 `files` 的写侧，于是持有 `files` 就等于持有 `mm` 的读侧，PATH、FD 只拿一把锁；Linux 的 `KernelRwLock` 换成自己的 futex 读写锁，读侧一次比较交换、一次减法，内联。另外每个路径调用都要问的 `kernel_files_concurrent` 改成计数，不再逐个看挂载。新线程等创建者的 clone 原来拿 ALL，等 `mm` 写侧的写者挡住创建者的下一个调用，每个线程多一次上下文切换（proc.thread 每线程 5.4 对 4.4 次），改成 SIGNAL。

同一台机器，基线 7108694 和这个分支（最终）交替各跑两次（`bench.py run --cases io.walk io.walk-mt sys.getpid proc.thread --matrix main`，ns，括号里是同一次的原生；这台共享机器上单次有 ±10% 的噪声）：

| 用例 | 基线 第 1 次 | 基线 第 2 次 | 分支 第 1 次 | 分支 第 2 次 |
| --- | --- | --- | --- | --- |
| io.walk（单线程，每条目） | 1384（628） | 1615（789） | 1492（731） | 1628（746） |
| io.walk-mt（4 线程，合计每条目） | 6325（893） | 6496（916） | 1397（991） | 1407（850） |
| sys.getpid | 122.1 | 121.0 | 112.3 | 116.6 |
| proc.thread | 96860 | 90130 | 100800 | 86420 |

io.walk-mt 降到原来的约 22%（比单线程还快，4 个线程真的并行了）。单线程的 io.walk 交替跑 10 次（固定 CPU，`micro -b 300`）中位数 1631 对 1673，逐对差的中位数 +16 ns（约 1%），在噪声之内；proc.thread 每线程的上下文切换和 CPU 时间与基线相同（4.4 次）。剩下的差距：每个线程都从同一个根目录往下解析，热条目落在同一条带上；不是 `concurrent` 的文件系统（overlay、indexfs、imagefs、FUSE）上的调用仍按 FD 独占重跑，所以 io.walk-overlay、io.walk-image 的多线程不会变好。seqcount 的无锁查找（上面的 RCU-walk 设计）仍是下一步，要先在新的瓶颈上重新量。

## 11. openat2 的解析规则（`RESOLVE_*`）

`openat2(dirfd, path, how, size)`（`core/fd/sys_file.c`，`sys_openat2`）先按 Linux 的 `copy_struct_from_user` 读 `struct open_how`（`guest_copy_struct_in`，clone3 和 sched_setattr 用同一个：短的补零，长出来的部分必须全零，否则 `E2BIG`；小于 24 字节 `EINVAL`，大于一页 `E2BIG`），再按 `build_open_flags` 检查：未知的 `O_*` 位、未知的 `RESOLVE_*` 位、`BENEATH` 和 `IN_ROOT` 同时给、没有 `O_CREAT`/`O_TMPFILE` 却给了 mode、mode 超出 07777、`O_CREAT|O_DIRECTORY`、`O_PATH` 带了 `O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC` 以外的位，都是 `EINVAL`（openat 忽略这些）。flags 以 guest 的编码到来，x86-64 只是四个已知位的位置不同，未知位在两种编码里一样未知。之后就是 openat：规则变成解析的标志（`core/fd/files.h`，`KERNEL_PATH_RESOLVE`），由 `resolve_path` 执行。

**作用域就是解析的根。** `Resolve.root` 原来总是进程的根（`chroot` 的 `KernelFsContext.root`）；`BENEATH` 和 `IN_ROOT` 时它换成 `Resolve.scope`：解析开始的目录（dirfd 或 cwd），解析期间由作用域持有它的节点（`enter_scope`/`leave_scope`：路径正好指向作用域本身时把节点交给结果）。于是原有的两处就是两种规则：

- `"/"`（路径开头或链接目标，`enter_root`）：`IN_ROOT` 回到作用域；`BENEATH` 返回 `EXDEV`。绝对路径加 `BENEATH` 不看 dirfd 就是 `EXDEV`，和 Linux 的 `nd_jump_root` 一样。
- `".."` 到了根（`go_up` 里的 `at_root`，按节点或按 `(dev, ino)` 比较）：`IN_ROOT` 停在原地，`BENEATH` 返回 `EXDEV`（Linux 的 `follow_dotdot`）。

`NO_XDEV`：走进别的挂载（`enter_mount`、`enter_root` 里的 `may_cross`）返回 `EXDEV`；比较的是挂载项，同一文件系统的 bind 也算另一个挂载，和 Linux 比较 `vfsmount` 一样。`NO_SYMLINKS` 就是已有的 `KERNEL_PATH_NO_SYMLINKS`。

**魔法链接**（`/proc/self/fd/N` 这类，文件系统回答 `KERNEL_FS_STAT_OPENED`）：`NO_MAGICLINKS` 返回 `ELOOP`，有作用域时返回 `EXDEV`（`magic_permitted`，Linux 的 `nd_jump_link`）。`NO_XDEV` 要问的是链接打开的文件在不在链接所在的挂载上，只有打开之后才知道：解析标记 `KernelPath.magic`，打开后由挂载的文件系统认领它（`KernelFsOps.owns`）并且 bind 号相同才算同一个挂载（`opened_on`），否则 `EXDEV`。没有任何规则时，最后一个分量以外的魔法链接照旧按目标文本走，不多问一次文件系统。

**捷径都关掉。** 整条路径交给文件系统（`KERNEL_PATH_WHOLE`、树的探测 `stat_tree`/`open_tree`）是从实例的根看路径、跨挂载也不问的，`unconfined` 为假（有 chroot，或有任何 `RESOLVE_*`）时一律逐个分量走。

**`RESOLVE_CACHED`** 总是 `EAGAIN`：这个内核不能保证解析不碰文件系统；Linux 也是在不能保证时这样回答，调用者会去掉它再问一次。

没有做的：Linux 在有作用域的解析期间若有挂载或改名发生，会返回 `EAGAIN`（`mount_lock`、`rename_lock` 的序号）；这里解析持有挂载表的读锁且解析本身不睡眠，挂载表在一次解析中不会变，所以从不需要回答 `EAGAIN`（gVisor 的 `*RaceWith*` 用例要求至少出现一次 `EAGAIN`，它们以 uid 65534 在原生上跳过，不算）。最后一个分量以外的魔法链接加 `NO_XDEV` 时按目标文本走，目标在 procfs 里时会多报一次 `EXDEV`。挂载点的路径最长 63 字节（`KernelMount.prefix`），gVisor 在长临时目录下 mount 的用例因此 `ENAMETOOLONG`（同样只在 guest 是 root 时才跑到）。

测试：`tests/core/test_resolve.c` 的 `test_openat2`；gVisor 的 `openat2_test` 在原生通过的 38 个全部通过。

## 12. 睡眠中的路径：挂载表会移动

一个调用可以在持有 `KernelPath` 时不带进程锁睡眠：`host/posix/dir_fs.c` 打开 FIFO 要等另一端，打开前 `block_begin` 放掉锁（`kernel_block_begin`）。这期间别的线程可以 `mount`/`umount`，挂载表的项是按前缀长度排好的数组，插入和移除都会移动项（`kernel_files_mount`、`remove_entry`），于是 `KernelPath.mount` 醒来时可能指着别的挂载。曾经的后果：`openat(dirfd, ...)` 和另一个线程的 tmpfs 挂载/卸载并发时，worker 用 `/dev` 的文件系统去释放 hostfs 的节点，宿主进程崩溃（`tests/linux/mount_race.c`，检查 L 的 `shadow-mount-race`）。

规则：**`KernelPath` 不靠挂载表项活过睡眠。** 它记下节点所属的文件系统（`node_ops`、`node_fs`，`kernel_path_release` 只用它们释放节点）和挂载的身份（`KernelMount.mountinfo_id`，项移动时不变），以及当时挂载表的布局号（`KernelFsContext.layout`，每次插入或移除时加一，在挂载表的写锁下）。可能睡眠的操作之后，用到挂载的地方经 `kernel_path_mount` 取：布局没变就是原来的指针，变了就按身份重新找，挂载已经被移除就是 `NULL`（Linux 的打开持有挂载的引用，懒卸载后照样打开成功；这里同样成功，只是不再找下层）。`open_resolved_link` 的下层回退、`kernel_path_changed` 都这样取；打开的文件记下的是挂载的身份（`kernel_path_stamp`，`GuestFdResource.mount_id`，`03-files.md`），`NO_XDEV` 的 `opened_on` 比较身份。另外 `dir_fs` 只在可能等待的打开（不是 `O_PATH`，`OPEN_WAITS`）时才放锁，`chdir` 这类 `O_PATH` 打开不睡眠，拿到的挂载一直有效。

没有做的：被移除的挂载，它的文件系统对象是否还活着，取决于类型（tmpfs 在还有引用时 `keep_detached`）；一个在睡眠中被卸载并清除、又没有 `keep_detached` 的文件系统，释放节点时会用到已经交还的对象。目前只有 FUSE 和 binfmt_misc 的类型有 `detach`，它们的打开不经 `dir_fs` 睡眠。

## 13. 不存在的目录后面的 `..`

走到一个不存在的中间目录时，只有两种情况还能往下走（变成按字面走，`Resolve.lexical`）：路径通向更深的挂载
（`leads_to_mount`，挂载可以盖在文件系统没有的名字上），或者挂载的下层回退（`KernelMount.fallback`，如根
文件系统缺的 `/etc` 默认文件）可能有它，即路径在回退的前缀之下或通向它（`fallback_may_hold`）。别的地方，
不存在的目录就是不存在，`/不存在/../tmp` 是 `ENOENT`，和 Linux 逐个分量查找一样（gVisor `StatTest.PathNotCleaned`）。
原来只要挂载有回退就按字面走，根挂载的回退是 `/etc`，于是任何不存在的目录后接 `..` 都被抵消了。

