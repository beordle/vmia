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

实现了 `lookup` 的：`host/posix/dir_fs.c`、`windows/dir_fs.c`、`core/fs/imagefs.c`、`core/fs/tmpfs.c`、`core/fs/overlayfs.c`（第 4 节之后的“overlay”）。

## 2. 目录项缓存（`core/dcache.h`、`core/dcache.c`）

- 键：（文件系统指针，父目录的 `KernelNodeId`，名字）。按目录身份而不是路径做键：从不同 cwd 走到同一目录共用条目；目录改名后它下面的条目仍然正确。
- 值：lookup 的 stat、链接目标（读过一次后）、目录的节点。负条目表示名字不存在。
- 条目有引用计数；LRU 淘汰没有引用的条目（最多 16384 个），持有的打开节点最多 256 个（超出时只放掉节点，条目留着，下次用到再 lookup 一次取回节点）。
- 缓存是本 host 进程的状态：所有线程共享，一个自旋锁保护；host fork 把它（连同描述符）复制给子进程，`kernel_dcache_forked` 在子进程里重置锁。

## 3. 一致性和各文件系统的策略

| 策略 | 含义 | 谁用 |
| --- | --- | --- |
| `NONE` | 不缓存（默认） | procfs、sysfs、devfs、`/dev` 的 host 目录、Windows 的 host 目录（默认） |
| `IMMUTABLE` | 名字和权限永远不变，永久保留 | imagefs（打包的 rootfs，Windows 和其他用 imagefs 的 rootfs） |
| `TRUST` | 只有本实例会改它；本实例的修改通过日志通知所有进程 | Linux worker 的受限根（`ELFRUN_ROOT`）及其 upper 层，默认；tmpfs（它的名字只经 core 修改）；各层都允许时的 overlay（Windows 的 rootfs：tmpfs upper 加 imagefs lower） |
| `REVALIDATE` | 外部可能改它；命中时先 `revalidate` 一次（dev、ino、ctime 到纳秒、类型都相同才用），不存负条目 | Linux worker 的 host 根 `/`（没有 `ELFRUN_ROOT` 时），默认；`dir_fs_init` 的默认；Windows 的 host 目录可选（`WindowsDirFs.cache`，按 FileId 和 ChangeTime 复核） |

overlay 的策略取各层里最弱的一个（IMMUTABLE 的 lower 永不复核，upper 按它自己的策略）。Linux worker 的策略可以用 `ELFRUN_ROOT_CACHE=trust|revalidate|none` 覆盖（`linux/worker.c:root_cache_policy`）。没有实例共享内存（没有日志）时 TRUST 按 REVALIDATE 处理。macOS 的 worker 用 `host/posix/dir_fs.c`，同一套代码和策略。

**不用 inotify/fanotify。** 外部修改的处理只有两种：挂载声明信任（实例拥有的 rootfs），或者命中时廉价地按（dev, ino, ctime 纳秒）复核。TRUST 挂载上，外部对中间目录的修改（改名、删除、新建一个之前查过不存在的名字）在本实例下一次修改同一名字之前可能看不到；这是选择 TRUST 的代价，测试 `paths-external` 和 `test_dcache` 的外部修改部分记录了这一行为。

### 本实例的修改

每个改名字或权限的调用（创建、unlink、rename、link、symlink、mkdir、rmdir、mknod、chmod、chown、unix socket 的 bind 和删除）在文件系统完成之后调 `kernel_path_changed`（按目录加名字）或 `kernel_files_file_changed`（fchmod、fchown，按 inode）。它们失效本进程的条目，并写进实例共享内存里的日志（`KernelInstanceShared.dcache`，512 个事件的环）。事件有三种：NAME（目录的 dev、ino 和名字的哈希）、INODE（dev、ino：这个文件的所有条目和它里面的所有条目）、FLUSH。

每次解析之前读日志（`kernel_dcache_sync`）。顺序保证：修改先完成再发布，读者先同步再解析，所以一个进程通过管道、wait 等得知另一个进程改了什么之后再解析路径，一定看得到。每个事件槽有序号（写时为 0，写完为序号加一，类似 seqlock）；读者落后超过 512 个事件，或读到正在被覆盖的槽，就清空整个缓存。

改目录权限（chmod 一个目录）发 INODE 事件，权限检查读的属性立刻更新。guest 的 xattr 不影响缓存（属主 xattr guest 不能写）。

第四种事件 NODE（`kernel_dcache_changed_node`）：目录本身在它的文件系统里变了，不只是名字（overlay 目录 copy-up 之后有了 upper 层，或者被改名）。它像 INODE 一样失效条目，另外让每个进程的 `kernel_dcache_generation` 加一；缓存之外持有的节点（cwd、打开的目录、进行中的解析）发现计数变了就重新检查自己。

## 4. host 目录：`dir_fs` 的快速路径

`host/posix/dir_fs.c` 在一个调用里走自己的路径时（按路径的操作，以及没有缓存的挂载），用 `openat2` 一次打开前缀：从文件系统根开始用 `RESOLVE_IN_ROOT`，从别的目录开始用 `RESOLVE_BENEATH`，都加 `RESOLVE_NO_MAGICLINKS`。内核不支持时（`ENOSYS`）记住并退回逐个分量走。

**只在一个挂载之内、且这个挂载下面没有子挂载时用。** dir_fs 拿到的路径都已经由 core 按挂载切开（core 在路上的每个挂载点都切换文件系统，`core/fs.h`），所以前缀里的一切都属于这个 dir_fs，一次 `openat2` 就够；core 给的前缀里也没有符号链接（core 自己跟随链接）。万一前缀里出现链接（外部刚改过），`openat2` 的处理和逐个分量的走法一样：`RESOLVE_IN_ROOT` 把绝对链接和 `..` 限制在 dir_fs 的根，`RESOLVE_BENEATH` 下越界返回 `EXDEV`，再由逐个分量的走法接手。这条规则写在 `walk_beneath` 的注释里。

不用 `RESOLVE_CACHED`：它只在内核 dcache 全部命中时成功，否则返回 `EAGAIN`，冷路径上就多一次系统调用；而我们自己的缓存已经覆盖了热路径。

最后一个分量的符号链接惰性处理：先用 `O_NOFOLLOW` 打开或 stat，是链接（`ELOOP` 或 `S_ISLNK`）才再走一遍。

其他 host 侧的改动：`host_uid`/`host_gid` 缓存在原子变量里；属主 xattr 在 Linux 6.13 以上用 `getxattrat`（系统调用 464）直接按目录描述符读，不再拼 `/proc/self/fd/N` 路径，内核不支持时退回原来的方式。

## 4a. overlay（`core/fs/overlayfs.c`）

像 Linux 的 `ovl_entry`：overlay 的目录节点（`OverlayNode`）持有它在每一层的节点（有 upper 时先是 upper，然后按顺序是各 lower）、合并到了哪些层、是否 opaque。`lookup(父节点, 名字)` 从上到下问父节点持有的每一层一次，遇到文件、whiteout（`.wh.NAME` 或 0:0 字符设备）或 opaque 目录（`.wh..wh..opq`）就停。缓存未命中时每层至多一次 host 调用；缺这个名字的层只有在下面某层有它时才再问一次 whiteout，所以只在 lower 里有、而 upper 也有这个目录时，upper 要问两次（名字和 `.wh.名字`）。命中时零次。目录的身份是（overlay 的 dev，最底层编号加该层 ino），copy-up 不改变它。

**过期的合并信息。** 目录 copy-up、改名之后，别处持有的旧节点（cwd、打开的目录、另一个进程缓存的条目）会过期。overlay 在这些修改之后报告：

| 修改 | 报告 |
| --- | --- |
| 文件 copy-up | 这个名字（`kernel_files_entry_changed`） |
| 目录 copy-up（连同上面每个还没有 upper 的目录） | 每个复制的目录：NODE |
| 目录改名 | 被移动的目录：NODE（节点里记的路径要重新取） |
| 新建时去掉一个 whiteout | 这个名字 |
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
