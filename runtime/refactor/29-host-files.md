# 宿主目录：一个文件系统，各平台只给原语

目标：宿主目录（guest 的根目录、`--mount`、`--upper` 挂进来的宿主目录、Linux 的宿主 `/dev`）的 Linux 语义只在 `core/` 实现一次，改一处，三个 worker 一起生效。宿主只提供一组很薄的原语（一个函数指针表），每个原语是一两次宿主调用。挂载表也只在 `core/` 按一份声明建一次；三个平台接受同一组挂载选项，由 `core/` 解析。

取舍的原则（项目负责人定）：统一优先于兼容今天各平台的选项和机制，但不以性能为代价。今天的选项留不留，看它妨不妨碍统一；去掉或改名的列在 5.2 的迁移表里。统一和性能相互拉扯的地方都写明了取了哪一边、为什么，汇总在 7.2。

范围：Linux x86-64 worker、Windows x64 worker（Windows ARM64 用同一份宿主代码）、macOS ARM64 worker 和它的 launcher。macOS x86-64 worker（`worker/darwin_x86_64.c`）只做机械替换，不另设计。

本文的行号对应 `5ce6f2b`。第 9 节是已经定下的决定，第 10 节是独立评审之后的修订。

## 1. 现状

### 三份实现

| | Linux | Windows | macOS ARM64 |
| --- | --- | --- | --- |
| 目录文件系统 | `host/posix/dir_fs.c`（`dir_fs_ops`，689–716） | `host/win32/dir_fs.c`（`windows_dir_fs_ops`，457–480）加 `nt.c` | worker 侧 `host/darwin/proxy_fs.c`（`proxy_fs_ops`，178–196），每个操作一次 IPC；launcher 侧 `rootfs.c`、`rootfs_ipc.c` 用 `host/posix/dir_fs.c` 回答 |
| 打开的文件 | `host/posix/host_file.c` | `host/win32/host_file.c` | `host/darwin/darwin_file.c` 包一层 `host/posix/host_file.c` |
| 挂载表 | `worker/linux_x86_64.c:1139` `mount_file_systems` | `host/win32/mounts.c:110` `windows_mounts_mount` | `host/darwin/darwin_guest.c:805` `mount_file_systems` 加 `proxy_fs_mount`、launcher 的 `rootfs_init`（`rootfs.c:18`） |

`core/` 已有的、本设计直接复用的：挂载表和 `KernelFsOps`（`core/fs/fs.h:56`）、`KernelFileOps`（`core/fd/fd_table.h:47`）、按节点解析和 dcache（`core/fs/dcache.h`，18-path-resolution.md）、目录列表的公共部分（`core/fs/listing.h`，宿主只给"读一批"和"跳到某处"两个原语）、名字编解码（`core/fs/namecodec.c`）、属主记录的编解码和缓存（`core/fd/owner.h`）、实例锁表（`core/fd/file_lock.h:151`）、实例 FIFO（`core/event/shared_pipe.h:99`，按 dev/ino 开）、无名文件的契约（`core/host_unnamed.h`）、tmpfs、overlayfs、imagefs/indexfs、kernfs。

### 每个平台缺的不一样（逐条核对过代码）

| 语义 | Linux | Windows | macOS |
| --- | --- | --- | --- |
| 名字 | 原样 | 编码 `[a-z0-9._-]` 以外的一切（`nt_encode_name`，`nt.c:210`）；宿主自己建的名字靠 `nt_host_name`（`nt.c:229`）找到，每个要编码的名字多一到两次 `NtCreateFile` | 原样；APFS 默认大小写不敏感、规范化不敏感，`Makefile` 和 `makefile`、NFC 和 NFD 的同一个名字会撞 |
| 属主、模式 | xattr `user.vmia.owner`（`host_file.c:458` 起） | EA `VMIA.OWNER`（`nt.h:110`） | launcher 有代码但没有请求：`proxy_fs_ops` 没有 `chown`，一律 `EPERM` |
| 符号链接 | 宿主的 | `symlink` 为空（`EPERM`），`readlink` 永远 `EINVAL`（`dir_fs.c:248`） | 宿主的 |
| FIFO、socket 节点 | 宿主的 `mknodat`；`user.` 扩展属性放不上，属主永远是标准用户（postgres 的 socket 显示成 root 的，`chmod` 得 `EPERM`） | 没有 `mknod`（`EPERM`），所以宿主目录里不能 `bind` AF_UNIX（`core/net/unix_socket.c:531` 走 `mknod`） | 只有 FIFO（`dir_fs.c:477`）；socket 走 launcher 自己的 `local_namespace` |
| `RENAME_EXCHANGE` | `renameat2` | `EINVAL`（`dir_fs.c:292`） | `RENAME_SWAP` |
| 目录替换目录 | 原子 | 先删目标再改名，不原子（`prepare_replace`，`dir_fs.c:85`） | 原子 |
| 打开着的文件被 unlink/rename | 宿主的 | 有 POSIX 语义时同 Linux，Wine 和旧 Windows 上名字到最后一个句柄关掉才消失（`nt.h:57`） | 宿主的 |
| `O_TMPFILE` | 宿主的（`host/linux/unnamed.c`） | 暂存名加关闭即删（`host/win32/unnamed.c`） | `proxy_fs_ops` 没有 `tmpfile`：`EOPNOTSUPP` |
| `lookup`、dcache | 有，根目录默认 TRUST | 有，但策略默认 NONE 且没人设置（`dir_fs.h:28`，worker 里无赋值） | 没有 `lookup`：路径的每个前缀一次 `ROOTFS_STAT`，每次都是一个 IPC；策略 NONE |
| getdents | 宿主 `getdents64` 经 `core/fs/listing.h` | `NtQueryDirectoryFile` 经 `listing.h` | launcher 把整个目录写进临时文件（`rootfs.c:106`），之后 `rewinddir` 看到的还是旧的列表（`darwin_file.c:412`） |
| 文件锁 | 宿主内核的 `flock`/`fcntl`（`host_file.c:823`、`840`）：没有 `lock_description`，所以 `sys_file.c:1370` 直接交给宿主 | 实例锁表（`host_file.c:601` 的 `lock_description`）；实例之外用每个文件一个命名 section（`file_locks.h`） | `darwin_file_ops`（`darwin_file.c:587`）没有 `flock`/`lock`/`lock_description`：退到 `kernel_file_lock`，只在本进程内有效 |
| 时间 | 无 btime（`host_stat_to_kernel` 只在 Apple 上填 `has_btime`，`host_file.c:444`） | 有 | 有；`darwin_file_ops` 没有 `time_granularity` |
| 私有文件映射 | `MAP_PRIVATE` | 整个文件读进内存再拷（`image.c:371`），只有 ELF 库例外 | 自己的映射代码（`darwin_guest.c:1664`、`1695`） |
| `/tmp` | 根目录的 | tmpfs，根是宿主目录时用根的（`mounts.c:122`） | 有实例时 launcher 的临时目录；没有实例时落在只读的根上 |
| `/etc` 身份文件 | `KERNEL_BUILTIN_IDENTITY` | 同左 | 没有 |
| `/dev` 回退 | 宿主 `/dev`（`linux_x86_64.c:1178`） | 无 | 根目录的 `dev/<name>` 加实例终端（`darwin_devices_ops`） |
| 快照里的种类 | `dir`，按路径，可重新绑定 | `dir` | 原为 `darwin-dir`，身份是 `dev:ino`，只有 `/tmp` 可重新绑定；现在也是 `dir`，可重新绑定（第 6 节） |

此外 macOS launcher 每个带目录节点的请求都用 `describe`（`F_GETPATH`）核对节点在挂载里（`rootfs_check_node`，`rootfs.c:75`），每个请求还要经 `SCM_RIGHTS` 传一次描述符。

结论：三份代码各自实现同一组 Linux 语义，每加一项（btime、链接、锁）都要做三遍，漏了的就成了平台差异。

## 2. 设计：`core/fs/hostfs.c` 加宿主原语

### 2.1 分层

```
KernelFsOps / KernelFileOps            core 的接口，不变
└─ core/fs/hostfs.c                     全部 Linux 语义：名字策略、属主模式、链接/FIFO/socket 的模拟、
   core/fs/hostfs_file.c                O_TMPFILE、锁、describe、快照、dcache 策略、能力检查
   └─ KernelHostDirOps（函数指针表）      宿主原语，每个一两次宿主调用
      ├─ host/posix/hostdir.c           Linux，和 macOS launcher（同一份 POSIX 代码）
      ├─ host/win32/hostdir.c           NT 原生调用（取自 dir_fs.c、nt.c）
      └─ host/posix/hostdir_ipc.c       客户端：把每个原语变成一个请求；服务端在 launcher 里调 hostdir.c
```

`hostfs` 对外仍是一个 `KernelFsOps`，所以 overlayfs、indexfs、快照、`/proc/self/fd` 都不用改。

**`hostfs` 只管三种东西：普通文件、目录、它自己的标记文件（2.4）。** 宿主目录里的其他东西（宿主原生的 FIFO、终端和其他字符设备、块设备、socket 节点）由 `core` 按原语返回的原始类型（`KernelHostStat.type`）交给宿主今天的特殊文件路径：`KernelHostFiles.open_special(handle, kflags, &resource)`，POSIX 上就是 `host_file_open`（ioctl、终端、poll、设备的 mmap 都在那里），Windows 宿主目录里没有原生的特殊文件，macOS 的 launcher 拒绝打开设备和 socket（第 3 节）。管道、终端、标准流也照旧是各宿主的 `host_file`。

**宿主句柄的访问器。** 今天很多调用方直接拿 `host_file_fd()`、`windows_file_handle()` 取描述符或句柄（mmap、O_ASYNC、epoll、FUSE passthrough、测试钩子）。`core` 加 `int64_t kernel_file_host_handle(const GuestFdResource *)`：`hostfs` 的文件给它的句柄，其他文件问宿主登记的 `KernelHostFiles.handle_of`（`host_file_fd`、`windows_file_handle`、`darwin_file_mappable`），都没有给 -1。第 8 节第 1 步列出全部调用方和它们的新写法。

### 2.2 原语

句柄 `int64_t`：POSIX 的描述符、Windows 的 `HANDLE`、IPC 客户端里是 launcher 句柄表的编号（见第 3 节）。`name` 永远是**一个宿主名字分量**（名字策略编码之后的 UTF-8 字节，Windows 的实现自己转 UTF-16）：非空，不是 `.` 或 `..`，不含 `/` 和 NUL；`core` 保证这一点，原语不再走路径。所有返回值是 0 或负的 Linux errno。没有列出的 errno 一律按宿主映射（`EIO` 兜底）。

```c
typedef struct {
    uint64_t dev, ino, nlink, size, blocks;
    uint64_t rdev;          // 64 位，宿主的原样
    uint32_t type;          // 原始类型：S_IFREG, S_IFDIR, S_IFLNK（宿主原生链接）, S_IFIFO, S_IFSOCK, S_IFCHR, S_IFBLK
    uint32_t perm;          // 宿主的 07777；没有模式的宿主给 0777 或 0555（只读属性）
    uint32_t blksize;
    uint8_t own_uid, own_gid; // 宿主文件的属主、属组分别是不是 worker 的宿主用户、组（今天 host_stat_to_kernel 分开判断）
    int8_t has_blob;        // 1 有、0 没有元数据块，-1 不知道（要读才知道）
    uint8_t has_btime;
    KernelTimespec atime, mtime, ctime, btime;
} KernelHostStat;
```

| 原语 | 契约 | 特有错误 |
| --- | --- | --- |
| `probe(root, &caps)` | 挂载时一次：这个卷的能力位（2.3） | |
| `stat(dir, name, &st)` | 不跟随宿主链接；`name` 为 NULL 是 `dir` 自己。Linux 用 `fstatat`，不用 `statx`（7.2）；guest 的 `statx` 要 btime 时才走 `stat_btime` | `ENOENT`、`ENOTDIR` |
| `stat_btime(dir, name 或 h, &st)` | 同上，另取创建时间（Linux `statx(STATX_BTIME)`；Windows、macOS 的 `stat` 本来就有，可以为空） | |
| `open(dir, name, flags, perm, &h, &st)` | `flags`：`READ`、`WRITE`、`APPEND`、`CREATE`、`EXCL`、`TRUNC`、`DIRECTORY`（只开目录）、`PATH`（不读写，只作节点或 `O_PATH`）、`NONBLOCK`、`LINK_ITSELF`（打开原生链接本身）、`DELETE_ON_CLOSE`（可选）。从不跟随 `name` 处的宿主链接（不带 `LINK_ITSELF` 时遇到链接回 `ELOOP`）；`&st` 非空时同一次返回打开的是什么（Linux 多一次 `fstat`，Windows 本来就有） | `ELOOP`、`EISDIR`、`ENOTDIR`、`EEXIST`、`ETXTBSY` |
| `open_path(dir, path, flags, &h, &st)`、`stat_path(dir, path, &st)` | 可选：多个分量的宿主路径一次走完，中途遇到任何链接就失败，从不跟随（2.6 的表：Linux `openat2`、macOS `O_NOFOLLOW_ANY`、Windows 核对最终路径）。解析器的快路和 indexfs 按根路径打开都用它 | 任何错误都表示"逐个走" |
| `read_entries(h, buf, cap)` / `seek_entries(h, cookie)` / `tell_entries(h)` | 即 `KernelListingSource`（`listing.h:24`），记录里是**宿主名字**和宿主给的 `d_type`、`d_ino`、cookie。`tell_entries` 可选：宿主自己的位置就是打开文件描述的位置、别的进程（fork、`SCM_RIGHTS` 经 broker 的副本）一起移动时（Linux：描述符的偏移），列表不超前于 guest 要的读，`lseek(SEEK_CUR)` 问宿主；macOS、Windows 没有它，仍然一次读一批、超前 | |
| `mkdir(dir, name, perm)` | | `EEXIST` |
| `symlink(dir, name, target)` | 只在 `native_symlink` 时建宿主原生链接 | `EOPNOTSUPP` |
| `readlink(dir, name, buf, cap)` | 读宿主原生链接的目标（Linux、macOS；Windows 读宿主建的 symlink 和 junction，见 2.4） | `EINVAL`：不是链接 |
| `unlink(dir, name, is_dir)` | 去掉名字；`caps.posix_unlink` 时打开的句柄继续有效、名字立刻消失 | `ENOTEMPTY`、`EISDIR`、`ENOTDIR`、`EBUSY` |
| `rename(fdir, fname, tdir, tname, mode)` | `mode`：`NOREPLACE`、`REPLACE`、`EXCHANGE`。`REPLACE` 只保证宿主能保证的原子性（`caps.atomic_dir_replace`） | `EOPNOTSUPP`：没有 `EXCHANGE`；`EXDEV` |
| `link(fdir, fname, tdir, tname)`、`link_handle(h, tdir, tname)` | 硬链接；后者给打开的文件（`linkat` 魔法链接，`O_TMPFILE`）加名字 | `EPERM`：目录；`ENOENT`：已无名字 |
| `blob_get(dir, name 或 h, buf, cap)`、`blob_set(dir, name 或 h, bytes, len)` | 每个文件**一个**小的元数据块（`user.vmia.owner` xattr、`VMIA.OWNER` EA、IPC 下同 xattr）；`len` 0 删除；不存在返回长度 0。宿主因为属主自己没有读（写）权限而拒绝（`EACCES`）、而文件属于 worker 的宿主用户时，原语临时补上属主的那一位再试，之后改回（今天 `host_file.c:531`–`571` 的做法，搬进 POSIX 原语）。句柄是 `PATH` 打开的（`O_PATH` 描述符上 `fgetxattr` 是 `EBADF`）时，Linux 用 `getxattrat(fd, "")`，没有这个调用的内核经 `/proc/self/fd/N` 的路径（今天 `owner_name` 的做法，`host_file.c:490`） | `EOPNOTSUPP`：卷上没有 |
| `set_perm(dir, name 或 h, perm)` | POSIX `fchmodat`；Windows 只读属性 | |
| `set_times(dir, name 或 h, times[2])` | `KERNEL_UTIME_OMIT` 不改；纳秒按宿主刻度截断 | |
| `statfs(h)` | | |
| `unnamed_create(dir, flags, perm, &h)`、`unnamed_link(h, dir, name)`、`unnamed_staged(h)`、`unnamed_release(h)` | 即 `core/host_unnamed.h` 现有的四个函数（`host_unnamed_create`、`_link`、`_staged`、`_release`，`host_unnamed.h:34`–`46`），改为表里的成员；`unnamed_link` 也是 `link_handle` 的实现 | `EOPNOTSUPP` |
| `lock(h, kind, type, start, end, wait)`、`lock_test(h, kind, type, start, end, &conflict)` | 宿主的劝告锁，作为实例锁表的后备（4.1）：`kind` 是 POSIX/OFD 记录锁或 flock。Linux：OFD 锁（`F_OFD_SETLK[W]`）和 `flock`；macOS：`fcntl` 记录锁（没有 OFD）和 `flock`；Windows：`file_locks.c` 的跨进程锁表。可以为空 | `EAGAIN`、`EINTR` |
| `handle_path(h, buf, cap)` | 打开的句柄现在在挂载根下的宿主路径（`/proc/self/fd/N`，对 `O_PATH` 描述符也有效；`F_GETPATH`；`GetFinalPathNameByHandleW`），`core` 逐段解码后给 `describe`/`describe_file` | `ENOENT`：已移出根 |
| 句柄上的 `read`、`write`、`pread`、`pwrite`、`fsync(data_only)`、`truncate`、`fstat`、`dup`、`close` | 与今天 `host_file` 的同名操作相同；等待的调用由原语自己放锁（`KernelBlockHooks`） | |

句柄上的原语**永远在持有句柄的进程里执行**：macOS 上 launcher 把打开的描述符传给 worker（今天就是这样），读写不经过 IPC。

### 2.3 能力位

`core` 只看能力位，不看平台。**能力按 `st_dev` 缓存，用到时才问**：一个挂载里可以有几个宿主文件系统（宿主的 `/` 下面挂着 tmpfs、vfat 的 U 盘、NFS），刻度和大小写敏感因此不能按挂载定。`hostfs` 每个挂载有一张按 dev 的小表；原语第一次报出某个 dev 时，用那个文件（或目录）的句柄调 `probe(h, &caps)` 填一行。名字规则用**所在目录**的 dev 的能力。不认识的文件系统取保守值：大小写不敏感、规范化不敏感（名字一律按最严的规则编码），时间刻度未知（-1，`core/task/image.h` 按 `KERNEL_IMAGE_UNKNOWN_GRANULARITY_NS`，3 秒处理）。

| 能力 | Linux（ext4/xfs/btrfs/tmpfs） | Windows NTFS | macOS APFS | 来源 |
| --- | --- | --- | --- | --- |
| `case_sensitive` | 1（vfat/exfat/ntfs3 为 0） | 0 | 0（区分大小写的卷为 1） | `statfs` 的 f_type；`FILE_CASE_SENSITIVE_SEARCH`；`pathconf(_PC_CASE_SENSITIVE)` |
| `normalization_insensitive` | 0 | 0 | 1 | |
| `forbidden` | 无 | `<>:"\|?*\`、控制字符、结尾的点和空格、`CON` 等设备名 | 无 | 固定表 |
| `short_names` | 0 | 1：NTFS 的 8.3 短名，`PROGRA~1` 这样的名字会打开另一个文件 | 0 | 卷信息 |
| `name_max` | 255 字节 | 255 个 UTF-16 单元 | 255 字节 | `pathconf`、卷信息 |
| `has_blob` | 试写一次 `user.vmia.owner` | `FILE_SUPPORTS_EXTENDED_ATTRIBUTES` | 试写 | |
| `native_symlink` | 1 | 0（开发者模式下也不建原生链接，第 9 节第 4 条） | 1 | guest 的 FIFO、socket 在所有宿主上都是标记文件（2.4），没有对应的能力位 |
| `atomic_exchange` | `renameat2` 可用 | 0 | 1 | |
| `atomic_dir_replace` | 1 | 0 | 1 | |
| `posix_unlink` | 1 | `FILE_SUPPORTS_POSIX_UNLINK_RENAME` | 1 | |
| `time_granularity_ns` | 今天的表（`host_file.c:729`） | 今天的表 | 今天的表 | 原来每个文件问一次，改为每个 dev 一次；不认识的为 -1 |
| `has_btime` | 1（`statx`） | 1 | 1 | |
| `pins_ancestors` | 0 | 1：目录下有打开的句柄时目录不能改名 | 0 | |
| `remote` | 0 | 0 | 1（IPC 客户端） | 决定批处理（第 3 节） |
| `concurrent` | 1 | 1 | 1（每线程一个请求槽，见第 3 节） | `KernelFsOps.concurrent` |

### 2.4 `core` 怎样补上宿主没有的

**名字：只在宿主表示不了时才编码。** `core/fs/namecodec.c` 扩成 `kernel_name_policy(caps)`，决定一个 guest 名字的**宿主名**。默认就是 guest 名字本身；只有下面几种才编码成 `.vx~`（十六进制）或 `.vc~`（14 位 CJK）：

| 名字 | 什么时候编码 |
| --- | --- |
| 以 `.vx~`、`.vc~`、`.vu~` 开头 | 永远（转义，保证编码可逆、暂存名不会被冒充） |
| 含 `forbidden` 里的字符（Windows 含 `\`）、结尾的点或空格、设备名 | 有 `forbidden` 时 |
| 含 `~` 后面紧跟数字（8.3 短名的样子，如 `foo~1`） | 有 `short_names` 时 |
| 和本目录里已有的另一个名字只差大小写，或只差 Unicode 规范化 | 大小写不敏感、规范化不敏感时（见下） |
| 编码后超过 `name_max` | `ENAMETOOLONG` |

所以 Linux 上除了以保留前缀开头的名字，从不编码；Windows、macOS 上绝大多数名字（包括大写字母、非 ASCII）也原样写下，宿主的工具看到的就是 guest 的名字。

**大小写冲突只在冲突时编码。** 大小写不敏感的卷上，guest 建 `Foo` 时先按原样名问宿主（`open` 带 `CREATE|EXCL`，或 `stat`）：没有同名项就原样建 `Foo`；宿主报已有一项、而那一项的真名（宿主返回的名字，Windows `FileNameInformation`、macOS `F_GETPATH`）和 `Foo` 不完全相同（例如 `foo`），才把 `Foo` 编码成 `.vx~…` 建下。只在建的时候核对真名（建本来就少，多一次调用无妨）；查找不核对，见下面的目录标志。规范化不敏感（APFS）同样处理，比较的是字节。

**旧编码不沿用。** 今天 Windows 的 `needs_encoding`（`namecodec.c:38`–`44`）把 `[a-z0-9._-]` 以外的一切都编码。新规则下这些名字大多应当原样。旧目录在挂载时迁移一次：根目录的标志（下面）里没有"已迁移"位、目录里却有 `.vx~`/`.vc~` 名字时，`core` 把每个解码后能原样写下的旧编码名改名为原样名，然后置位。热路径上不保留旧规则。

**目录标志：这个目录里是否可能有"不照字面"的项。** 每个目录的元数据块（和属主同一个块，2.4 末尾）多一位 `NONLITERAL`：本目录里可能有编码名、标记文件或暂存名。

- **只增不减**：任何进程在一个目录里建编码名、标记文件、暂存名（建、改名进来、硬链接进来）之前，先给目录置位，再建项。置位幂等，不需要锁，没有竞态：读者要么看到位已置，要么看不到那一项。位从不清除（一个曾放过 socket 的目录永远按"可能有"处理，代价见下）。
- **读**：按目录的 dev、ino、ctime 经 owner 缓存取，和文件的属主同一条路径。REVALIDATE 的挂载在走路径时本来就 stat 每个目录分量，ctime 是现成的；置位会改目录的 ctime，所以缓存不会把旧的 0 用下去。
- **标志为 0 的目录**（几乎所有目录）：lookup 未命中就是不存在，一次宿主调用；列目录时宿主的 `d_type` 直接可信，名字不用检查前缀。
- **标志为 1 的目录**（放 socket、FIFO 的 `/run`、`/tmp`，Windows 上有编码名的目录）：只有标记文件、没有编码名时，lookup 和标志为 0 的目录一样（标记文件和 guest 同名）。有编码名时，`core` 给这个目录记一份**编码名索引**（目录里所有编码名解码后的 guest 名字，列一遍得到，按目录的 dev、ino、ctime 作废，放在挂载的 LRU 表里），lookup 先查索引：在索引里就用它记下的宿主名，不在就用原样名，仍是一次宿主调用；每个目录版本至多列一遍。列目录时解码 `.vx~`/`.vc~` 名字、藏起 `.vu~`，对 `d_type` 是普通文件的项补读元数据块得到真类型（Windows 的目录查询带 `EaSize`，`EaSize` 为 0 的不读；Linux、macOS 每项一次 `getxattr`，这类目录通常很小）。

**重名。** 一个目录里同时有原样的 `A` 和编码的 `.vx~41`（只可能是宿主上的别的程序在 guest 之外建的）时，编码的那个赢，原样的那个从列表里藏起来。这条规则和宿主无关。

**建、`O_EXCL`、改名的目标：先找已有的。** 先按上面的 lookup 找已有的项，找到就用它的宿主名（`O_CREAT` 打开它、`O_EXCL` 报 `EEXIST`、改名替换它）；没有才按规则建。宿主进程和 guest 同时在一个目录里建只差大小写的两个名字时，结果取决于谁先到，写进文档，不加锁（宿主进程不认我们的锁）。

**属主、模式和类型：元数据块。** `core/fd/owner.h` 的记录升到第 2 版：在第 1 版的 16 字节后加 `type`（`S_IFLNK`/`S_IFIFO`/`S_IFSOCK`，0 表示普通）和目录的 `flags`（`NONLITERAL`、根目录的"已迁移"），共 24 字节；仍读第 1 版。`hostfs` 的 stat：原语的 stat，经 owner 缓存（按 dev、ino、ctime，`owner.h:57`）得到记录，`kernel_owner_apply`。今天每次 stat 本来就经这个缓存读属主，所以类型和标志不多花调用。`has_blob == 0`（Windows 从 `FILE_EA_INFORMATION`/目录查询的 `EaSize` 免费得到）时连缓存都不查。没有块的卷（FAT、部分网络文件系统）：属主是标准用户，`chown` 到别人是 `EPERM`（今天的规则，`fs.h:94`），也建不了标记文件和编码名（`EPERM`、`EINVAL`，与 Linux 在 vfat 上相同）。

**guest 建的 socket、FIFO：标记文件，所有宿主相同。** guest 的 `mknod`/`mkfifo`/`bind` 在宿主目录里建一个**与 guest 同名**的普通空文件，块里记类型和属主，再给目录置 `NONLITERAL`。不建宿主原生的 FIFO、socket 节点，Linux 也不建。理由：

- guest 的 AF_UNIX 不用宿主的 socket（14-unix-sockets.md）：节点只提供名字和身份（inode），宿主进程本来就连不上它。原生节点没有任何功能。
- 原生的 FIFO、socket、设备在 Linux 上放不了 `user.` 扩展属性，属主只能是标准用户（postgres 以 `postgres` 用户 `bind` 的 socket 显示成 root 的，`chmod` 得 `EPERM`）；Windows 根本建不了。标记文件的属主就在文件自己身上，跨运行、跨实例、跨宿主都在，快照也不需要另外的段。
- 一条代码路径：三个宿主同一份 `core` 代码，同一个目录在哪个宿主上读都一样。

细节：

- **类型永远是 `hostfs` 报的类型**：lookup、stat、getdents、dcache 的复核都用它。dcache 的 REVALIDATE 复核比较 `hostfs` 报的类型，不是宿主的原始类型（今天 `host/posix/dir_fs.c:676` 比较 `st_mode` 的类型位）；块的类型经 owner 缓存按 ctime 取，没变时不多花调用。
- FIFO：打开时用实例 FIFO（`kernel_shared_fifo_open`，按标记文件的 dev、ino；实例对象表加一种键 `KERNEL_OBJECT_HOST_FIFO`），和 tmpfs 的 FIFO 是同一份代码。
- socket：`core/net/unix_socket.c` 经 `mknod` 建节点、按 inode 登记，不用改它。
- **符号链接**：Linux、macOS 照用原生链接（`readlink` 一次调用；宿主工具和现成 rootfs 里的链接也都是原生的），只有 Windows 用标记文件（与 guest 同名，内容是目标，块里类型 `S_IFLNK`）。所以列一个 Windows 上的目录时，标志为 1 才可能有链接。
- **宿主自己建的原生 FIFO、socket、设备**仍打开宿主的那个对象（经宿主的特殊文件路径，2.1），属主是标准用户。
- **设备**：guest 的字符设备、块设备 `mknod` 在宿主目录里照旧 `EPERM`。overlay 的 whiteout 是 `.wh.NAME` 文件（`overlayfs.c:47`、`140`），不需要设备。
- **宿主改了标记文件**（写进内容、去掉了块）：它就是宿主上的普通文件，按普通文件报告。与"宿主可以改动挂载里的一切"一致。

**rename 和 unlink。** `EXCHANGE`：宿主没有就 `EINVAL`，这是 Linux 对不支持它的文件系统的回答；不模拟，因为三次改名给不出 Linux 承诺的原子性。目录替换目录：宿主不原子时 `core` 先把目标改成暂存名（`.vu~` 空间，guest 看不见），再改名，再删暂存；失败时把暂存名改回去。中间仍有一个目标名不存在的窗口，写进文档，不假装原子。`!posix_unlink`（Wine、旧 Windows）：`core` 先把文件改成暂存名再删，于是名字立刻消失、句柄照常可用；替换打开着的文件同理。

**`O_TMPFILE`。** 宿主原语就是 `core/host_unnamed.h` 现有的四个函数（Linux 原生、Windows 暂存加关闭即删、macOS 临时项目目录）；调用它们的逻辑（`fs_tmpfile`、`fs_link_file`，今天在 `dir_fs.c:380`、`400` 和 Windows 的 `152`、`167` 各一份，macOS 没有）只在 `hostfs` 里写一次。macOS 由 launcher 创建并把描述符传回。

**宿主建的 Windows 链接和 junction：只读。** 今天它们不被跟随，按普通文件或目录报告。之后原语读 reparse 数据（`FSCTL_GET_REPARSE_POINT`，只认 `IO_REPARSE_TAG_SYMLINK` 和 `IO_REPARSE_TAG_MOUNT_POINT`），lookup 报 `S_IFLNK`，`readlink` 给目标：相对目标把 `\` 换成 `/`；绝对目标在本挂载的宿主根之下时换成 guest 路径，不在时原样给出（guest 跟随它会在 guest 的名字空间里找不到，`ENOENT`）。跟随由 `core` 在 guest 的名字空间里做，所以出不了挂载；原语仍用 `FILE_OPEN_REPARSE_POINT` 打开，从不让宿主跟随。只读的意思是 guest 不能建也不能改这种链接（guest 的 `symlink` 永远建标记文件）；`unlink` 删掉的是链接本身，与 Linux 相同。

**崩溃后留下的 `.vu~` 暂存名。** 暂存名（无名文件、非原子的目录替换、没有 POSIX unlink 时的删除）在进程或机器崩溃后可能留下。guest 永远看不见它们（解码失败），但它们占着名字、让目录删不掉。

- **清扫**：标志为 1 的目录第一次被列（建编码名索引的那次，或 guest 的 getdents），以及挂载时的根目录，对其中的 `.vu~` 名字逐个试"独占打开再删"：Windows 上活着的暂存文件开着、带关闭即删，独占打开失败，就留着；没人开着的就删。POSIX 宿主上暂存名只在 macOS 的临时项目目录里（宿主自己清），挂载里不会有，清扫不做事。
- **rmdir**：目录里只剩 `.vu~` 名字时，`core` 先清扫；还有活着的（别的进程开着的暂存文件）就把它们改名到挂载根下的 `.vu~staging/` 再删目录，与 Linux 上"打开着的已删除文件不妨碍 rmdir"一致。只剩 guest 看不见的名字时不报 `ENOTEMPTY`。

**留给宿主语义的（故意不模拟）**：

- 大小写不敏感的卷上，不需要编码的全小写名字原样传给宿主，所以 guest 查 `foo` 会打开宿主建的 `FOO`。精确比对要每次查名字多一次宿主调用，不值得。
- 宿主目录里原生的设备节点、FIFO、socket 打开的是宿主的那个对象（经宿主的特殊文件路径，2.1）。
- 时间戳精度、`statfs` 的数值、配额、宿主 ACL（`EACCES` 照传）。
- 目录项的 `d_ino` 用宿主的；`st_dev` 是宿主卷的。

### 2.5 一次 lookup 花几次宿主调用

| 宿主 | 今天 | hostfs |
| --- | --- | --- |
| Linux | `fstatat` 加（目录）`openat`，owner 缓存未命中时 `getxattrat` | 相同 |
| Windows，不编码的名字 | 开一次取 stat 和 EA，关；目录再开一次 | 一次 `NtCreateFile`（属性、EA、遍历权限），得到 stat；是目录就留着当节点，不是就关 |
| Windows，要编码的名字 | `nt_host_name` 多开 1–2 次 | 1 次：目录标志为 1 时按编码名索引选宿主名 |
| 未命中（PATH 搜索、import） | Linux 1 次 | 1 次；标志为 1 且有编码名的目录，每个目录版本第一次查时列一遍（编码名索引） |
| macOS | 每个前缀一个 IPC，没有缓存 | 每条路径一个 IPC（2.6） |

### 2.6 深路径：整条路径的快路

逐个分量解析（今天三处都是）让一条 10 层的路径花 10 次以上的宿主调用，macOS 上还是 10 个请求。改为：**一个挂载里剩下的几个分量，先一次交给宿主走完**，宿主保证不跟随任何链接；走不通就退回 `core` 逐个分量。链接永远由 `core` 按 guest 的语义跟随，从不交给宿主。

**每个宿主的一次调用（`open_path` 原语，2.2；`stat_path` 同理）：**

| 宿主 | 一次走完的调用 | 遇到链接 | 不支持时 |
| --- | --- | --- | --- |
| Linux | `openat2(dir, "a/b/…/f", how)`，`RESOLVE_BENEATH \| RESOLVE_NO_SYMLINKS \| RESOLVE_NO_MAGICLINKS`；stat 用 `O_PATH` 打开再 `fstat` | `ELOOP` | 5.6 之前的内核 `ENOSYS`，记下，以后逐个分量 |
| macOS（launcher 里） | `openat(dir, "a/b/…/f", flags \| O_NOFOLLOW_ANY)`（macOS 11 起）；stat 用 `fstatat(…, AT_SYMLINK_NOFOLLOW_ANY)` | `ELOOP` | 编译期没有这个标志：逐个分量（`lookup_many`，仍是一个请求） |
| Windows | `NtCreateFile` 以目录句柄为根、名字是 `a\b\…\f`：NT 的对象管理器一次走完。NTFS 会跟随**中间**的 reparse point，所以打开后用 `GetFinalPathNameByHandleW` 核对最终路径就是挂载根加这几个分量；不是就关掉、退回。会改动文件的打开（`O_CREAT`、`O_TRUNC`、写）只一次打开**父目录**、核对，再相对它开最后一个分量，这样不会经 junction 改到挂载以外的文件 | 核对不符，退回 | 无 |

**什么时候用快路**（`core/fd/files.c` 的解析器决定）：

- 剩下的分量都在同一个挂载里（解析器本来就在挂载点切开路径），至少两个分量，而且 dcache 对下一个分量没有可用的条目。
- 调用者跳过搜索权限检查（guest 的 root，`CAP_DAC_READ_SEARCH`，默认的身份）。快路不经过中间目录，`core` 拿不到它们的属主和模式，没法替非 root 用户检查 `x` 位；非 root 用户逐个分量，和今天一样。宿主自己的权限照样由宿主检查。
- 路径由各分量的**规范宿主名**拼成（2.4）。快路失败（`ENOENT`、`ENOTDIR`、`ELOOP`、核对不符）时：先对父目录前缀再走一次快路，成功就只剩最后一个分量按 2.4 的规则查（宿主建的名字、编码名索引都在这里处理）；父目录前缀也失败，就从头逐个分量。中间是标记文件（`ENOTDIR`）、链接（`ELOOP`）或宿主建的名字（`ENOENT`）时就这样落回 `core`。

**dcache 怎样用快路的结果。** 快路只知道终点，不知道中间各层是谁，所以：

- 中间各层**不**进按名字的 dcache（它们的身份要一层一层 stat 才有，那正是要省掉的）。
- 解析器拿到的是终点所在目录（父目录）的句柄，`fstat` 一次得到它的身份 `KernelNodeId`，于是最后一个分量照常按（父目录身份，名字）查 dcache、记 dcache；终点是目录时（`chdir`、`openat` 的目录描述符）它的句柄就是走下去的节点。
- TRUST、IMMUTABLE 的挂载上另记一条**前缀捷径**：键是（起点目录身份，前缀的宿主路径的哈希），值是父目录的节点和身份。只有改变目录结构的事件才作废它：目录或链接的删除、改名、替换，目录的 chmod（日志的事件加一个"结构"标志，按挂载记一个结构代数）；建文件、写文件不动它，所以编译这样的写很多的负载里捷径一直有效。没有日志时捷径不记。
- REVALIDATE 的挂载上不记捷径，每次都走快路：**快路本身就是复核**，一次调用确认整条前缀仍然通到一个目录，比逐层 `fstatat` 便宜。代价是中间目录被外面 chmod 之后，非 root 用户才需要的模式位看不见；非 root 用户本来就逐个分量（下面的 `revalidate_many`）。

**`revalidate_many`**（REVALIDATE 挂载上、非 root 调用者逐个分量时）：没有比逐层 `fstatat` 更便宜的宿主调用（Linux、macOS 都没有批量 stat，Windows 没有）。所以本地宿主不实现它，逐层 `fstatat`；macOS 上它把一条路径上连续的复核放进一个请求，在 launcher 里逐层 `fstatat`（本地系统调用，每次约 1 µs，比一次 IPC 便宜一两个数量级）。

**10 层路径的代价**（`/m/a/…/i/f`：9 层目录加最后一个分量，都在一个宿主目录挂载里，调用者是 root；括号里是今天）：

| | 已缓存，TRUST | 已缓存，REVALIDATE | 未缓存 |
| --- | --- | --- | --- |
| Linux，`open` | 1 次系统调用（1） | 1：`openat2` 整条（10：9 次 `fstatat` 复核加 1） | 1：`openat2` 整条（约 19：每层 `fstatat` 加 `openat`，再加 1） |
| Linux，`stat` | 1（1） | 3：`openat2` 父目录、`fstatat`、`close`（10） | 3，之后 TRUST 上有捷径（约 19） |
| macOS，`open` | 1 个请求，launcher 1–2 次系统调用（今天没有缓存：10 个请求，launcher 约 55 次） | 1 个请求，launcher 2 次（`openat` 加核对类型的 `fstat`） | 同左 |
| macOS，`stat` | 1 个请求，1 次 | 1 个请求，1 次（`fstatat` 整条） | 同左 |
| Windows，`open`（只读） | 1 次 `NtCreateFile`（今天 dcache 关着：约 20–40 次） | 2：整条打开加核对 | 2 |
| Windows，`open`（建、截短、写） | 1 | 3：父目录、核对、最后一个分量 | 3 |
| 非 root 调用者 | 同上一行的 TRUST 列 | Linux 10 次；macOS 1 个请求加 launcher 10 次 `fstatat` | 逐个分量：Linux 约 19 次；macOS 1 个请求（`lookup_many`） |

（TRUST 的已缓存列：中间各层在 dcache 里，0 次；最后一个分量永远问文件系统，18-path-resolution.md 第 1 节。）

## 3. macOS：IPC 只是另一组原语

`host/posix/hostdir_ipc.c` 是 `KernelHostDirOps` 的客户端：每个原语一个请求。launcher 的服务端把请求交给 `host/posix/hostdir.c`，就是 Linux 用的那份 POSIX 原语。`proxy_fs.c`、`darwin_file.c` 里的目录部分（`directory_listing`、`file_getdents`、`file_lseek` 的目录分支、`file_chmod` 的代理）、`rootfs.c` 的 `answer`、以及 `ROOTFS_OPEN` 到 `ROOTFS_CHMOD_FD` 这些按路径的请求都删掉；socket 和作业请求留着。

客户端和服务端都只用 POSIX（`socketpair`、`SCM_RIGHTS`），所以 **在 Linux 上的 `tests/core` 里就能跑**：同一个测试，原语表换成"IPC 客户端 + 本进程里的服务端线程"，结果必须和直接用 POSIX 原语一样。

**节点不再传描述符。** 今天每个带节点的请求经 `SCM_RIGHTS` 传一个描述符，launcher 再用 `F_GETPATH` 核对它在挂载里（`rootfs.c:75`）。改为 launcher 持有目录描述符，worker 只拿编号（每个挂载一张表，编号带代数，防止重用后错指）：

- 安全性不靠检查路径：名字只有一个分量、永远 `O_NOFOLLOW`/`AT_SYMLINK_NOFOLLOW`，`..` 由 `core` 的解析栈处理，从不发给 launcher；编号只能是 launcher 自己发出去的。被宿主移出挂载的目录仍可往下走，与 Linux 上持有一个描述符的情况相同。
- 表的大小由 dcache 的节点上限（256）和打开的目录决定；`node_release` 一个请求放掉一个编号，可以攒到下一个请求里捎带。
- **编号按进程计数，fork 要告诉 launcher。** worker 用 `fork()` 建子进程（`darwin_guest.c:1212`），子进程继承父进程手里的编号和同一条通道。所以每个请求带发送者的 pid，launcher 给每个编号记各个 pid 的引用数；子进程在跑 guest 代码之前发一个 `FORK(父 pid)` 请求，launcher 把父进程的引用复制一份给它；一个进程的 `node_release` 只放自己的引用；launcher 得知进程结束（它管着实例的进程，`instance_jobs.c`）时放掉这个 pid 的全部引用。pid 只是记账用的：一个撒谎的 worker 只能放掉同一个实例里的编号，碰不到挂载以外的东西。
- **剩下的 socket 请求也改用编号**：`local_socket_path`（`darwin_guest.c:664`–`668`）今天把解析出的 `resolved.node.handle` 当描述符发给 launcher，改成发编号。

**整条路径和批处理。** 深路径在 macOS 上的代价是这里最要紧的事，见 2.6：常见情况一个请求、launcher 里一次系统调用。退回逐个分量时（路径上有链接、标记文件、宿主建的名字，或调用者不能跳过搜索权限检查），`KernelFsOps.lookup_many(fs, dir, names[], n, out[])` 也只花一个请求：launcher 从 `dir` 依次查最多 `n` 个分量，返回每个的 stat 和（目录的）编号，在第一个不存在、不是目录、或是链接的分量处停；`core` 跟随链接之后再接着要。本地宿主上 `lookup_many` 就是循环调用 lookup（可以不实现）。

**缓存策略和 Linux 一样由 `core` 定**（第 5 节）：受限的根是 TRUST，其他 `--mount`（原来的 `--home`）是 REVALIDATE。

**哪些原语在哪里跑。** 沙箱不让 worker 列目录（`rootfs.c:104`），也不让它按路径或在描述符上改元数据（今天才有 `ROOTFS_CHMOD_FD`）：

| 在 launcher 里（一个请求） | 在 worker 里（它持有的描述符上） |
| --- | --- |
| `probe`、`stat`、`stat_btime`、`open`、`open_path`、`mkdir`、`mknod`、`symlink`、`readlink`、`unlink`、`rename`、`link`、`handle_path` | `read`、`write`、`pread`、`pwrite`、`fsync`、`truncate`、`fstat`、`fstatfs`、`dup`、`close` |
| `read_entries`、`seek_entries`：列表的状态（今天 `host_file.c:224`–`286` 的 `readdir` 加每 128 项一个 `telldir` 检查点）跟着目录的编号留在 launcher | `blob_get` 在描述符上（`fgetxattr`） |
| `blob_get`/`blob_set`/`set_perm`/`set_times`：按名字的；在描述符上的写也在这里，worker 把描述符随请求发过去（今天 `ROOTFS_CHMOD_FD` 的做法） | `lock`、`lock_test`（`flock`、`fcntl` 记录锁）：锁属于持有描述符的进程，必须在 worker 里 |
| `unnamed_create`、`unnamed_link`（`link_handle`）、`unnamed_release`：暂存文件在 launcher 建，它记着暂存路径，链接按路径做（macOS 没有按描述符建链接的调用） | |

launcher 的 `open` 照旧拒绝设备和 socket（`rootfs.c:97`–`98`，只交出普通文件、目录、FIFO）：这是沙箱的性质，不是 `hostfs` 的策略，`hostfs` 在 macOS 上因此只会遇到 FIFO 这一种特殊文件。

**列目录。** `read_entries` 每次一个请求，launcher 回一批（64 KiB，比本地的 8 KiB 大，摊薄往返）；`seek_entries(0)` 重新读，`rewinddir` 看到最新的内容。临时文件不要了。

**并发。** `proxy_fs_ops` 现在是 `concurrent`：每个请求本来就带自己的应答 socketpair，broker 通道是 `SOCK_DGRAM`，所以线程可以同时发（31-cli.md"挂载"，为 `--upper` 的 overlay 而做）。

**其余原语照搬。** `blob_get`/`blob_set` 让 macOS 有了 `chown`；`unnamed_create` 让它有了 `O_TMPFILE`；锁走实例锁表加 worker 里的宿主后备锁（4.1）。

## 4. 锁、映射、`O_TMPFILE` 都是 `core` 的策略

### 4.1 文件锁：实例锁表是权威，宿主的劝告锁是后备

**权威**：所有平台上都是实例锁表。`kernel_hostfs_file_ops` 有 `lock_description`（今天 Windows 的做法，`host/win32/host_file.c:601`）：`sys_file.c:1323` 的 `lock_in_instance` 先接手，Linux 的语义（POSIX 锁属进程、OFD 和 flock 属描述，`file_lock.h:7`）一份代码。它对 `CLONE_FILES`、vfork、fork 都对（`guest_fd_lock_owner`），宿主的 POSIX 锁属于宿主进程，在这些地方本来就不对。今天 macOS 的锁只在本进程有效（真实的缺陷），之后和另外两处一样。

**后备**：宿主有劝告锁时（原语表的 `lock`、`lock_test`），实例表批准之后 `core` 再在宿主上拿同一把锁，让**另一个实例和宿主上的进程**也被排斥：

- 每个锁的属主（POSIX 锁的进程、OFD 和 flock 的描述）对每个文件有一个**后备句柄**：描述的句柄本身，POSIX 属主则是它第一次加锁用的句柄的一份复制，属主在这个文件上的锁全没了才关。实例表改了属主的锁（加、减、拆分、合并、转换）之后，`core` 算出这个属主在宿主上要多拿和要放的区间，在后备句柄上照做。实例里两个属主的锁已经由实例表排好，所以宿主只会因为实例之外的人拒绝。
- 宿主的锁：Linux 用 OFD 锁（`F_OFD_SETLK`，属于后备句柄的打开文件描述，不属于 worker 进程，所以与 guest 进程怎样对应宿主进程无关）和 `flock`；macOS 用 `fcntl` 记录锁（没有 OFD；属于 worker 进程，在 worker 里调用）和 `flock`；Windows 用 `file_locks.c` 的跨进程锁表。Windows 不用 `LockFileEx`：它是强制锁，会让同一实例里别的句柄的读写失败（`file_locks.h` 开头写了这个理由），与 Linux 的劝告锁不符。
- 顺序：先实例表（要等就在那里等），再宿主（`TRY` 遇到外人就撤销实例表里刚批准的、报 `EAGAIN`；`WAIT` 就在宿主上等，放开进程的锁，信号来了 `EINTR` 并撤销）。`F_GETLK`：实例表里有冲突就报它，没有再问宿主（`lock_test`），外人的锁报 pid -1。
- 代价：Linux 每次加锁一次系统调用，和今天一样；实例表在共享内存里，没有系统调用。Windows x64 今天只用实例表，之后多一次 `file_locks.c` 的操作（命名 mutex 加共享内存，约 1–2 µs），取舍见 7.2。

`locks=host` 这个选项不要了：后备锁默认就让宿主进程看见 guest 的锁。

**没有实例的 worker**（Windows ARM64，`host/win32/shadow_aarch64.c:330`；不带 `--instance` 的 macOS）：权威是进程内的锁表（`kernel_file_lock`，`file_lock.h:142`），单进程的 worker 只需要它；后备照样是原语表的 `lock`。Windows ARM64 的原语就是今天的 `file_locks.c`，所以它跨进程的锁原样保留。

### 4.2 映射：`core` 选映射源，宿主只映射

今天三个 worker 各有一份"mmap 一个打开的文件时映射什么"：`worker/linux_x86_64.c:320` `map_open_file`、`host/win32/image.c:419` `windows_image_map_shared` 和 `361` `map_file`、`host/darwin/darwin_guest.c:1664` 和 `1695`。它们做的是同一件事：memfd、tmpfs 的内存对象、FUSE passthrough 的后备文件、宿主文件；访问模式检查；对象键（`KERNEL_OBJECT_HOST_FILE`）。合成一个 `kernel_file_map_source(file, args, &source)`（`core/mm/`），宿主只剩 `MmHost.map`。

私有映射的语义在 `core`：`MmSource` 带宿主句柄时，宿主做写时复制映射。

- Linux、macOS：`MAP_PRIVATE` 的描述符。macOS 默认模式的 `map_guest_backing` 改为经 `MmSpace`（检查点模式已经是，`darwin_guest.c:1664`）。
- Windows：文件 section 的 `FILE_MAP_COPY` 视图，不再整个文件读进内存。视图要求地址和文件偏移模 64 KiB 同余：非固定地址的映射由 `mm_place` 按偏移选同余的地址；固定地址且不同余时，只拷映射的那一段（不是整个文件）。限制见第 9 节（被映射的文件不能截短）。

### 4.3 `O_TMPFILE`

见 2.4。`I_LINKABLE`、链接计数减掉暂存名、`/proc/self/fd` 显示 `" (deleted)"`、最后一个引用时 `unnamed_release`，都在 `hostfs` 里一份。

## 5. 一个挂载表构建器

### 5.1 声明和默认值

`core/fs/mount_plan.{h,c}`：一份纯数据的声明，加一个 `kernel_mount_plan_apply(plan, files, vfs, instance)`。

```c
typedef struct {
    const KernelHostDirOps *ops;   // 哪组原语
    int64_t root;                  // 根句柄（Windows 由 launcher 打开后继承；macOS 是 launcher 的编号）
    char host_path[KERNEL_PATH_MAX]; // 只用于消息和快照的 identity
} KernelHostDirSource;

typedef struct {
    enum { ROOT_HOSTDIR, ROOT_IMAGE, ROOT_EMPTY } root_kind;
    KernelHostDirSource root_dir;            // ROOT_HOSTDIR
    const void *image; size_t image_size;    // ROOT_IMAGE（imagefs）
    enum { UPPER_NONE, UPPER_TMPFS, UPPER_HOSTDIR } upper;
    KernelHostDirSource upper_dir;
    int root_read_only;
    int root_cache;                          // -1：按规则（下表）；否则 KernelFsCachePolicy
    struct { char path[64]; KernelHostDirSource dir; unsigned flags; int cache; } mounts[8];
    struct { char path[64]; KernelFileMount file; } files[2];  // Windows 交给 worker 的解释器、替换程序
    enum { TMP_AUTO, TMP_ROOT, TMP_TMPFS, TMP_HOSTDIR } tmp;
    KernelHostDirSource tmp_dir;             // TMP_HOSTDIR
    int host_dev;                            // --host-dev：/dev 回退到宿主的 /dev，否则回退到根的 dev/
    KernelHostDirSource host_dev_dir;        // host_dev 时（只在 Linux）
} KernelMountPlan;
```

**默认值是 `core` 的规则，各 worker 相同：**

| 项 | 规则 |
| --- | --- |
| 根的缓存策略 | 宿主的根 `/`：REVALIDATE；受限的根目录：TRUST；`immutable`：经 indexfs、只读；上层：TRUST（今天 Linux 的 `root_cache_policy`，`linux_x86_64.c:1128`，推广到全部）。其他宿主目录挂载：REVALIDATE，`immutable` 同上 |
| `/proc`、`/sys`、`/dev`、`/dev/shm` | 永远挂；`/dev/shm` 加入实例 |
| `/tmp` | 根可写且是宿主目录：根的 `/tmp`；否则 tmpfs（实例共享） |
| `/etc` | 永远 `KERNEL_BUILTIN_IDENTITY`；根缺 `/etc/hosts` 时用生成的（`DEFAULT_HOSTS`）；根的 etc 回退 |
| `/run/udev` | 有实例且根里有这个目录时挂实例的 tmpfs（今天只在 macOS，`darwin_guest.c:810`） |
| `/dev` | devfs（`null`、`zero`、`full`、`urandom`、`random`、`tty`、`std*`、`fd/`、`net/tun`、`fuse`、串口、摄像头），加上 `ptmx` 和 `pts/`（新，见下）；devfs 没有的名字回退到根目录的 `dev/`（今天 macOS 的做法），那里的设备节点经宿主的特殊文件路径打开（2.1）。宿主 `/dev` 不再是默认，Linux 上用 `--host-dev` 打开（5.2） |

**第 9 节第 5 条的实际效果。** 不加 `--root` 时根就是宿主的 `/`，"根目录的 `dev/`"就是宿主的 `/dev`：Linux 默认配置下 devfs 没有的名字照旧落到宿主的设备上，行为不变。变的只是 `--root DIR`（受限的根，如解开的 rootfs）：devfs 没有的名字今天落到宿主 `/dev`，之后落到 `DIR/dev`。`tests/linux/run.sh:554` 的 `shadow-confined-root` 就是这种配置，所以伪终端必须由 devfs 自己提供：

**`/dev/ptmx` 和 `/dev/pts/`。** 今天 Linux 的伪终端来自宿主 `/dev` 的回退（`posix_openpt` 开的是宿主的 `/dev/ptmx`），macOS 的来自 `darwin_devices_ops`，Windows 没有。去掉宿主 `/dev` 的默认回退之前，devfs 加上这两个名字，后面是一个宿主钩子（`KernelDevFs.open_ptmx`、`open_pts`，和今天的 `open_terminal` 同一种）：Linux 开宿主的 `/dev/ptmx`、`/dev/pts/N`（`host_file`），macOS 把 `darwin_devices_ops` 的终端部分搬过来，Windows 不给钩子（`ENOENT`，与今天相同）。

声明是纯数据（句柄是整数），所以 Windows 的 fork 子进程直接继承这份声明（取代 `WindowsMountsRecord`，`mounts.c:143`），macOS 的 launcher 用一个请求把它交给 worker（取代 `ROOTFS_MOUNTS`）。

**macOS 的 `/tmp` 暂时是 `TMP_HOSTDIR`**：macOS 的 AF_UNIX 绑定只能落在 launcher 的目录里（`darwin_guest.c:665` "only the launcher's directories hold sockets"），`/tmp` 改成 tmpfs 会让 `/tmp/.X11-unix` 之类失效。macOS 的 AF_UNIX 改用 `core/net/unix_socket.c`（14-unix-sockets.md）之后，macOS 也用规则里的 tmpfs，launcher 的 `scratch` 目录删掉。这是唯一一处按 worker 不同的默认值，原因写在声明的注释里。

### 5.2 一组选项，各平台相同

选项只有一套语法，由 `core` 解析（`kernel_mount_plan_option`），每个入口（Linux worker、Windows launcher、macOS launcher、`cli/`）把收到的选项原样交给它。Linux worker 今天只从环境变量读挂载设置，改为和另外两个一样从命令行读（`elfrun-linux [选项] 程序 参数...`，第一个不以 `--` 开头的参数是程序）；挂载相关的环境变量全部去掉，不再有两种机制。

```
--root DIR[:ro][:immutable][:cache=trust|revalidate|none]               宿主目录作根
--rootfs PACK                                                            打包的 rootfs（imagefs）作根
--upper DIR | --upper tmpfs                                              根之上的 overlay 上层
--mount /GUEST=DIR[:ro][:immutable][:cache=...]                          再挂一个宿主目录（可重复）
--host-dev                                                               /dev 回退到宿主的 /dev（只在 Linux）
--remap /GUEST                                                           恢复快照时用这里的挂载代替快照的（可重复）
```

不加 `--root` 和 `--rootfs` 时，根是宿主的 `/`（Linux、macOS 今天的默认）或空的 tmpfs（Windows 今天的默认：Windows 没有能当根的宿主 `/`）。这是平台能力，不是选项差别。`--host-dev` 在 Linux 以外报错。

迁移表（旧选项 → 新选项）：

| 平台 | 旧 | 新 | 说明 |
| --- | --- | --- | --- |
| Linux | `ELFRUN_ROOT=DIR` | `--root DIR` | |
| Linux | `ELFRUN_ROOT_UPPER=DIR` | `--upper DIR` | |
| Linux | `ELFRUN_ROOT_CACHE=trust\|revalidate\|none\|immutable` | `--root DIR:cache=...`、`--root DIR:immutable` | 上层仍是 TRUST |
| Linux | `ELFRUN_SNAPSHOT_REMAP=/a,/b` | `--remap /a --remap /b` | |
| Linux | 默认回退到宿主 `/dev` | `--host-dev` | 默认改变 |
| Linux | 宿主目录上只用宿主内核锁 | 不需要选项：实例锁表加宿主后备锁（4.1） | 语义改变，宿主进程仍看得见 guest 的锁 |
| macOS x86-64 | `ELFRUN_ROOT=DIR`（`worker/darwin_x86_64.c:823`） | `--root DIR` | |
| macOS x86-64 | `--rootfs ROOT`、`--rootfs-rw ROOT`（`darwin_x86_64.c:838`） | `--root ROOT:ro`、`--root ROOT` | |
| macOS x86-64 | `--bind-ro HOST GUEST`、`--bind-rw HOST GUEST`（`darwin_x86_64.c:830`；`cli/instances.c:405` 传） | `--mount GUEST=HOST:ro`、`--mount GUEST=HOST` | |
| Windows | `--mount /=DIR` | `--root DIR` | `/` 不再经 `--mount` |
| Windows | `--rootfs-writable` | `--upper tmpfs` | |
| Windows | `--rootfs-upper DIR` | `--upper DIR` | |
| Windows | `--mount /GUEST=DIR[:ro\|:immutable]` | 相同；后缀可以组合，多了 `:cache=` | 可以重复，不再只限一个（`launcher.c:525`） |
| Windows | `--rootfs PACK`、`--remap` | 相同 | |
| macOS | launcher 的 `--rootfs DIR`（是目录） | `--root DIR` | `--rootfs` 在所有平台都只指打包的 rootfs |
| macOS | `--home DIR` | `--mount /root=DIR` | |
| macOS | `ELFRUN_WRITABLE_ROOT=1` | 默认可写；只读用 `--root DIR:ro` | 默认改变：与 Linux、Windows 的宿主根一致 |
| macOS | `ELFRUN_ROOT_CACHE=immutable` | `--root DIR:immutable` | |
| Linux、macOS | — | `--rootfs PACK` | 新增：imagefs 本来就在 `core` |

入口遇到去掉的环境变量时报错并指向新选项，不悄悄忽略。

调用方（`grep -rE 'ELFRUN_ROOT(_UPPER|_CACHE)?|ELFRUN_WRITABLE_ROOT|ELFRUN_SNAPSHOT_REMAP|--rootfs-(writable|upper|rw)|--bind-r[ow]|--home|--rootfs|--mount'`，不含 `legacy/`、`archive/`、`tests/external/`；只用 Windows 的 `--rootfs PACK`、`--mount /GUEST=...` 的不用改，也逐个看过），随第 6 步一起改：

| 位置 | 用的旧东西 | 改成 |
| --- | --- | --- |
| `runtime/cli/instances.c:233`、`242`、`244`、`405`、`409` | `ELFRUN_WRITABLE_ROOT`、`--rootfs`（macOS 的目录）、`--home`、`--bind-ro`/`--bind-rw`、`--rootfs-rw` | `--root`、`--mount /root=`、`--mount` |
| `runtime/host/darwin/launcher.c`（`--rootfs`、`--home` 的解析，216–246）、`host/darwin/rootfs.c:19`、`rootfs.h` | 同上，`ELFRUN_WRITABLE_ROOT`、`ELFRUN_ROOT_CACHE` | 交给 `core` 的解析 |
| `runtime/worker/linux_x86_64.c`（`getenv("ELFRUN_ROOT…")`，1128–1150、1482） | 环境变量 | 命令行 |
| `runtime/worker/darwin_x86_64.c:823`、`830`–`842`、`907` | `ELFRUN_ROOT`、`--bind-*`、`--rootfs*`、用法文字 | 新选项 |
| `runtime/host/win32/launcher.c:523`（解析）、`634`、`656`–`669`（帮助文字）、`768`–`875`；`host/win32/shadow_x86_64.c:1810`（注释）；`host/win32/mounts.h` | `--rootfs-writable`、`--rootfs-upper`、`--mount /=` | `--upper`、`--root` |
| `runtime/tools/wine_smoke.sh:154`、`461`、`478`；`runtime/tools/wine_share.sh`；`tests/snapshot-compat/lib.sh:54`（`--mount '/=Z:\'`）、`add.sh` | `--mount '/=…'`、`--rootfs-writable`、`--rootfs-upper` | `--root`、`--upper tmpfs`、`--upper` |
| `tests/linux/run.sh`（`ELFRUN_ROOT`、`ELFRUN_ROOT_CACHE`，554 起）、`tests/linux/smoke.c` | 环境变量 | 命令行 |
| `tests/perf/runners.py`、`bench.py`、`README.md`；`tests/apps/apps.py`、`README.md`；`tests/migrate/run.sh` | `ELFRUN_ROOT*`、`--rootfs-upper` | 新选项 |
| `tests/elf-runtime/suite.py:454`（`--home`）、`usb_camera.py:84`（`ELFRUN_ROOT`）、`baseline_probe.py:390`、`rosetta_smoke.sh:85`、`macos_x64_wine.py`、`claude_startup.py`、`bun_jsc.py`、`windows_audio_hotplug.py`、`windows_session_checkpoint.py`、`backends.py`、`README.md`、`THREADING.md` | macOS 的 `--rootfs DIR`、`--home`、`ELFRUN_ROOT`、Windows 的 `--mount /=` | 新选项 |
| `tests/gui/e2e/macos_app.py`、`udev_camera.py:53`、`udev_camera_checkpoint.py:31`、`qt_quick_gpu.py:113`、`qt_quick_hotplug.py:83`、`checkpoint_sysv.py:27`（`--home`） | macOS 的 `--rootfs DIR`、`--home` | `--root`、`--mount /root=` |
| 文字：`README.md`、`runtime/README.md`、`core/fs/indexfs.h:9`、`refactor/03-files.md`、`06-hosts.md`、`11-snapshot.md`、`18-path-resolution.md`、`90-known-defects.md` | 旧选项名 | 新选项名 |

## 6. 快照

快照里的宿主目录记录（`snapshot.c:899` 写、`1657` 读）是挂载点、种类、identity、能否重新绑定；打开的文件按 guest 路径记录，恢复时按路径重新打开并核对 dev、ino（`snapshot.c:1748`），除非那个挂载被 remap。

| | 之前 | 之后 |
| --- | --- | --- |
| 种类 | Linux、Windows `dir`；macOS `darwin-dir` | 全部 `dir`，`rebind = 1`，identity 是宿主路径（只用于消息） |
| 恢复旧快照 | | 不接受：没有别名。macOS 以前记的 `darwin-dir` 只出现在没有公开过的快照里，恢复时照实报“不是 dir 种类”。macOS 的 identity 是根的 `device D, inode I`（worker 不知道启动器的宿主路径），只用于消息 |
| 跨宿主 | Linux ↔ Windows 已可（Windows `--remap`、Linux `ELFRUN_SNAPSHOT_REMAP`） | macOS 也可以；三处都是 `--remap`（macOS 经 `WorkerSpec` 的 `remap=` 交给 worker）。**已做**（`host/darwin/proxy_fs.c` 的 `fs_snapshot`） |
| 名字 | 快照只有 guest 路径，宿主编码与快照无关 | 不变 |

**目录本身跨宿主。** 名字的编码由宿主卷的能力决定，但每个宿主都解码（2.4），所以一个在 Windows 上写的上层目录拷到 Linux 或 macOS 上名字仍对；在 Linux 上写的原样名字拿到 Windows 上靠"宿主建的名字"规则打开。元数据块跨宿主靠拷贝工具带不带 xattr/EA：`user.vmia.owner` 和 `VMIA.OWNER` 内容相同，名字不同，拷贝工具不转就丢属主和标记文件的类型（标记文件会变成内容是链接目标的普通文件）。这一点只写进文档，不做转换。

## 7. 性能

### 7.1 间接在哪里

| 热路径 | 今天 | 之后 | 增加的 |
| --- | --- | --- | --- |
| lookup | `KernelFsOps.lookup` → `dir_fs` → `fstatat` | → `hostfs` → `ops->stat`（`const` 表里的一个间接调用）→ `fstatat` | 一次可预测的间接调用（约 1 ns），对一次 `fstatat`（约 300 ns）不到 1% |
| 名字 | 无（Linux） | 无：目录标志为 0 时名字原样（2.4） | 0；标志为 1 的目录见 7.2 |
| stat 的属主 | owner 缓存 | 同一缓存，块里多出类型和目录标志 | 0 |
| open | 同 lookup | `open` 原语在同一次返回 stat | Linux 0；Windows 少一到三次 `NtCreateFile` |
| read/write | `host_file` 的 `KernelFileOps` | `kernel_hostfs_file_ops` → 句柄原语 | 一次间接调用 |
| getdents | `getdents64` 进批 | 标志为 0：同上；标志为 1：解码编码名，普通文件补读块得真类型 | 0；标志为 1 的目录每个普通文件一次 `getxattr`（Windows 0） |
| 锁 | Linux 一次 `fcntl` | 实例表（无系统调用）加一次宿主 OFD 锁 | Linux 0；Windows x64 多一次 `file_locks.c` 操作 |

函数指针表而不是链接时绑定：同一个 worker 要用两组（macOS launcher 用 POSIX、worker 用 IPC），测试要换上假宿主（下面）；代价是上表的一次间接调用。

### 7.2 统一和性能的取舍

| 处 | 统一要的 | 性能要的 | 取了哪边，为什么 |
| --- | --- | --- | --- |
| `hostfs` 和原语之间 | 一份 `core` 代码加函数指针表 | 每个平台直接调宿主 | 统一：一次间接调用约 1 ns，`io.*` 测不出来；gate 守住 |
| 目录标志 `NONLITERAL` | 名字规则和标记文件处处相同，目录跨宿主可读 | 普通目录什么都不做 | 两边都要：标志为 0 的目录（几乎全部）lookup、未命中、getdents 都和今天一样；只有放过 socket、FIFO 或有编码名的目录多付代价。只编码宿主表示不了的名字，编码名本身就少 |
| 编码名索引 | 有编码名的目录里一次 lookup 找到 | 未命中只一次调用 | 只用在标志为 1 且有编码名的目录（Windows 上的大小写冲突、禁用字符）；每个目录版本至多列一遍；`app.compile`、`app.python`、`io.small-files` 量它 |
| guest 的 FIFO、socket 用标记文件 | 三个宿主一条路径，属主跨运行、跨实例、跨宿主 | 原生节点 | 统一：查找、打开时类型来自本来就读的块，0 次额外调用；FIFO 的数据走实例 FIFO（与 tmpfs 相同），`io.fifo`（宿主目录上和 tmpfs 上的 FIFO 吞吐）量它 |
| Linux 的 lookup 用 `fstatat` 而不是 `statx` | 一个调用报全部字段（含 btime） | 不变慢 | 性能：`statx` 在 gate 的 `io.walk`、`io.walk-mt`、`io.small-files`、`io.walk-overlay`、`app.git` 上没有证明不慢之前，只有 guest 要 btime 的 `statx` 才走 `stat_btime` |
| Windows 的后备锁 | 另一个实例、ARM64 worker 也被排斥 | 只用实例表 | 统一（正确性）：多 1–2 µs 一次；新加的 `io.lock`（`fcntl` 加锁、解锁的循环，加进 `tests/perf/micro.c`）在 wine 下量 |
| 原生链接 | 所有宿主都用标记文件 | 有原生链接就用原生的 | 性能：标记文件的 `readlink` 多一次打开和读；只有 Windows 用标记文件链接 |
| 整条路径的快路（2.6） | 只有逐个分量一种解析 | 一条路径一次宿主调用 | 性能，但规则统一：快路只是一次走完、不跟随链接，失败就回到同一个逐个分量的 `core` 解析；三个宿主各自给一个调用 |
| 只给远程原语的 `lookup_many`/`revalidate_many` | 原语表越小越好 | macOS 退回逐个分量时仍只一个请求 | 性能：机制放在 `core`，对所有远程原语通用 |
| Windows 私有映射用写时复制视图 | 与 Linux 相同的截短语义（拷贝不挡截短） | 不读整个文件 | 性能，但只用在映射时不可写的私有映射上；可写的只拷映射的那一段 |
| Windows 的 dcache 节点（`pins_ancestors`） | 与 Linux 相同的缓存 | 持有目录句柄省掉重开 | 正确性优先：这样的挂载只缓存条目不缓存节点，代价是走路径时重开目录；要在真的 Windows 上量 |
| `/dev`、选项 | | | 两边一致：不在热路径上 |

### 7.2a 路径调用的并发：按挂载点决定，而不是按整张挂载表

测出来的（Linux，`io.walk-mt`，4 个线程遍历同一棵树）：12,299 ns/项，原生 563；单线程 `io.walk` 4,647。原因是 `kernel_files_concurrent`（`core/fs/mount_space.c:143`）的规则：进程的挂载表里只要有一个不是 `KernelFsOps.concurrent` 的挂载点（`exclusive_mounts`），所有路径调用（open、stat、getdents、close）都拿独占锁。每个 worker 都挂的 tracefs 没标，所以这条规则让路径调用在所有平台、所有进程里都没并发过。tracefs 本身无状态，已单独标上（提交 `60f62d8`）：降到 2,468 ns/项。

剩下的不可并发的：overlayfs、indexfs（Windows 的根目录是镜像，Linux 的 `--root DIR:immutable` 也是它）、FUSE、macOS 的 `proxy_fs` 和设备文件系统。它们挂着，就照样整个进程串行：Windows 和带可写上层的 Linux 一直如此。本设计的要求：

1. **按挂载点决定**：去掉 `exclusive_mounts`。路径解析走进一个不可并发的挂载点时，才返回 `KERNEL_RESTART_EXCLUSIVE`，由分发器拿独占锁重跑；没走进去的调用照样并发。
2. **hostfs 可并发**，与今天的 `dir_fs` 一样。
3. **overlayfs、indexfs 改成可并发**（各自的状态加自己的锁，与 tmpfs 一样），FUSE 的连接本来按请求排队，也标上。属于迁移的第 1 步之前的独立一步，各平台立刻受益。
4. `io.walk-mt` 进性能门槛：4 线程每项的时间不得高于单线程 `io.walk` 的一半。

做了的（第 1、3、4 条；第 2 条随迁移第 1 步）：`exclusive_mounts` 和 `kernel_files_concurrent` 删掉，分发器只看挂载命名空间是否过期（`kernel_files_current`）；解析器进入挂载点（根、cwd、dirfd、路径分量、`..`、链接目标）、按打开文件问挂载点（`node_of`、`describe_file`）和问挂载点的 fallback 时都经 `kernel_files_may_use`（`core/fd/files.h`），不可并发的才在改动任何东西之前返回 `KERNEL_RESTART_EXCLUSIVE`；`tests/core/test_resolve.c` 的 `test_shared_calls` 逐条核对。overlayfs 不加锁（层的调用可能放开进程的锁、期间可能 fork），共享的状态都是原子的一步，对上层的改动本来就要经得起共用上层的别的进程（`overlayfs.h` 的 "Threads"），层必须可并发；indexfs 本来就无锁发布，是否可并发取决于来源（`kernel_indexfs_ops_of`：macOS 的 `proxy_fs` 原来不可并发，用不可并发的那一组；它标上 `concurrent` 后用可并发的）；imagefs 的文件和来源标上。FUSE 没有标：条目缓存把 lookup 分两步交给打开的文件（`lookup` 再 `take_lookup`，两次拿锁），中间别的线程会把它拿走，变成 ESTALE。第 4 条字面上在这台 4 核虚拟机上做不到：原生的 `io.walk-mt` 每项只比 `io.walk` 快约 1.2 倍（宿主的 dcache 上互相争），所以门槛要的是 2 倍和原生倍数里较小的那个，再除以门槛的噪声余量 1.25（`workloads.GATE_SCALING`，`tests/perf/README.md`）。

### 7.2b ripgrep：整条路径的快路先落在 Linux，读不再经中转缓冲

`rg -uuu -c zqxjkvw /usr`（约 10 万个文件，4 个线程）在 worker 里一次搜索约 78 万次 `newfstatat`、27 万次 `fstat`，原生是 1 万次 `statx`、1 万次 `fstat`。三个原因，都已改：

1. **深路径每层复核一次。** 宿主根是 REVALIDATE 的挂载，按节点走的解析器在每个分量上 `fstatat` 复核一次，`/usr/share/doc/x/f` 开一次要 5 次。按 2.6 做了 Linux 这一半：`KernelFsOps.open_whole`、`stat_whole`（`core/fs/fs.h`），解析器在 `KERNEL_PATH_WHOLE`（`openat`、`stat` 类调用）下把剩下的分量整个交给文件系统（`core/fd/files.c` 的 "Whole paths"），`dir_fs` 用 `openat2(RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS)` 一次走完；`ENOENT`、`ENOTDIR` 是答案，别的（链接是 `ELOOP`）退回逐个分量。条件和 2.6 一致：调用者跳过搜索权限检查、剩下的分量没有 `.`、`..`、不经过挂载点、不进挂载点的 fallback（`vfs.etc` 只盖 `/etc`）；另加一条：只在 NONE、REVALIDATE 的挂载上用，TRUST、IMMUTABLE 上按节点走、dcache 命中时一次宿主调用都不要，更便宜，也让 dcache 留着条目。`tests/core/test_resolve.c` 的 `test_whole_paths` 用一个按 `openat2` 规则拒绝链接的 tmpfs 核对。
2. **每个打开的文件三次 `fstat`。** `kernel_terminal_opened`、`atomic_position` 和读各自 `fstat` 一次去问文件是什么。`host/posix/host_file.c` 的 `file_kind` 问一次、记下，四处共用。
3. **读经中转缓冲。** `read`、`pread` 先读进 64 KiB 的 malloc 缓冲再拷进 guest。`KernelFileOps.read_held`：读的时候不放开调用者的锁（普通文件的读不会久等，`pread` 一直如此），于是可以直接读进 guest 内存（`core/fd/file_io.c` 的 `guest_read_held`）。前提是后端让宿主直接写 guest 内存（`exec_plain_stores`：没有 `copy_out` 钩子、靠页保护看到对翻译过的代码页的写，x86-64 的 shadow 引擎是这样）；宿主的 `read` 碰到这种页返回 `EFAULT`，就退回中转缓冲，拷贝经过后端。顺带修了 `pread` 的中转路径绕过 `copy_out` 钩子直接 `memcpy` 进 guest 的问题（aarch64 的后端会留下旧翻译）。Windows 的 `ReadFile` 碰到不可写的页时会不会已经读走数据没核实，先不设 `read_held`。

结果（这台 4 核虚拟机，各 3 轮）：搜索墙钟 1.78–1.83 s → 1.63–1.68 s（原生 1.29–1.32），系统态 CPU 1.19–1.31 s → 0.95–1.05 s（原生 0.79），`newfstatat` 78 万 → 10 万，`fstat` 27 万 → 9.5 万。

**链接、macOS、Windows（第二轮）。** 整条路径做成了各平台一份策略、各宿主一个原语：

- **链接在最后一个分量上**（`rg --files` 对约 1 万个链接 `statx`）：文件系统直接读出目标交回 `core`（`KERNEL_FS_LINK`、`KernelFsLink`），`core` 从链接所在目录接着解析（`kernel_path_relink`）：那个目录的路径是文件系统刚走过、不含链接的，所以目标开头的 `..` 按字面在它上面算，和逐个分量走的结果一样；然后又是整条路径。`stat` 先开父目录、再 `fstatat` 最后一个分量，链接不必先失败一次。链接在中间仍退回逐个分量。最多跟 40 个，之后交给逐个分量的解析报 `ELOOP`。条件多了两条：解析器知道起点的 guest 绝对路径，且没有 chroot。`test_whole_paths` 加了最后分量的链接、链、绝对目标、指进另一个挂载点的目标和自环。
- **macOS**：launcher 加 `ROOTFS_OPEN_WHOLE`、`ROOTFS_STAT_WHOLE` 两个请求，用的是同一份 `host/posix/dir_fs.c`（`O_NOFOLLOW_ANY`）；答复的 `outcome` 说是答案、`KERNEL_FS_WALK` 还是 `KERNEL_FS_LINK`（目标放在答复的 `path` 里）。`proxy_fs` 没有 `lookup`，解析器以前每个前缀一个 `ROOTFS_STAT`，所以整条路径不再要求文件系统按节点走：从一个节点起、还没有走过的部分为空就行。深路径的 `open`、`stat` 从每层一个请求变成一个请求。只做了交叉编译检查。
- **Windows**：`NtCreateFile` 以目录句柄为根、名字是整条 `a\b\f`。NT 会跟随中间分量的 reparse point，今天的逐个分量不跟随，所以打开后核对 `GetFinalPathNameByHandleW`：必须正好是目录的最终路径加这几个分量，否则关掉、退回（经过 junction、大小写不同都退回）。编解码器会改写的名字（可能要找宿主建的名字）、`STATUS_OBJECT_PATH_NOT_FOUND`（分不清中间缺了还是不是目录）也退回。Windows 的目录缓存默认 NONE，今天每层要开、查、关 4–5 次，收益最大。wine 下核对过：深路径一次打开，中间的宿主链接退回逐个分量，结果不变。

结果（`rg -uuu --files /usr`，各 3 轮）：墙钟 0.18–0.22 s → 0.11–0.15 s（原生 0.05），`newfstatat` 10 万 → 2.3 万。

还没做的：

- **guest 的 `fstat` 每次一个 `getxattrat`**（属主记录）：属主缓存按 (dev, ino) 记下"没有记录"。
- **父目录一次拿到（合并原来的两条：整条路径只给 `open`、`stat`；整条路径的 `stat` 是三次宿主调用）。** 两件事的根子相同：先一次拿到父目录，再对最后一个名字操作。
  - 现状。`ls -lR /usr/share`（coreutils 的 `ls` 对每项用完整路径 stat，约 3.3 万项）每项是 `openat2` 父目录、`fstatat`、查属主的 `newfstatat`、`close` 四次，原生是 `statx` 加 `lgetxattr` 两次；`unlink`、`mkdir`、`rename`、`chmod`、带 `O_CREAT` 的 `open` 这些仍逐个分量走，深路径每层约两次。
  - 做法。core 加可选原语 `lookup_whole`：到父目录为止的前缀一次交给文件系统，换回父目录节点（`dir_fs` 的 `open_parent` 已经是它，只是藏在 `stat_whole` 里、用完就关）；`stat_whole` 改成它加普通 `stat`，其余操作是它加原有的按名字的操作，宿主的按名字接口不变。core 记住最近用过的父目录节点（同一目录下连着的 stat、写一串文件都命中）。条件同整条路径（权限豁免、不跨挂载点、没有 `.` 和 `..`、NONE 或 REVALIDATE 的挂载）；中间有链接、宿主没有这个原语都退回逐个分量。`rename`、`link` 两个父目录各走一次。前缀里的目录不在节点栈里，REVALIDATE 挂载上改动之后目录项缓存的失效要专门测。
  - 待定的取舍：缓存的父目录被宿主上别的程序改名或换成链接时。A：每次命中先用一次调用核对它还是原来那个（推荐，符合 REVALIDATE 的本意）；B：只在 guest 自己改动时作废，最快，但能短暂看到外部改动前的位置。
  - 为什么还没做：收益有限。实测（4 核虚拟机，各 5 轮）`ls -lR /usr/share` worker 0.15–0.16 s、原生 0.087 s，按 A 估计只到 0.13 s 左右；按深路径（14 层）建、改名、chmod、删 300 个文件，`newfstatat` 是 2.9 万次对原生 730 次，扣掉 python 启动后 worker 约 0.06 s、原生约 0.03 s，估计到 0.04–0.05 s。`rm -r` 用目录描述符加单个名字，不受益。工作量：core 约 200 行，三个宿主各几十行（macOS 只能交叉编译）。有具体程序被它卡住时再做。
- **`rm -r` 的额外调用**：worker 里删 1200 个文件多出约 1600 次 `readlink`、1600 次 `fcntl`、1600 次 `fstat`（原生没有 `readlink`，`fcntl`、`fstat` 各几百次），来源没查。
- **Windows 的 `read_held`**：`ReadFile` 碰到不可写的页时是否已读走数据没核实。

### 7.3 怎么量

- `tests/perf`（`bench.py`）里文件系统的用例：`io.small-files`（建、stat、开、删）、`io.walk`、`io.walk-mt`（查名字是否在一个进程里串行）、`io.walk-overlay`（根是 overlay）、`io.walk-image`（不可变的根）、`io.read`、`io.write`，以及 `app.git`、`app.compile`、`app.sqlite`、`app.python`；新加 `io.lock`（4.1）。每一步前后在 Linux 上跑这些，`bench.py gate` 对 `baseline/linux-x86_64.json`。
- Windows：这些 `micro()` 用例今天没标 `wine=True`（`workloads.py:65`），第 4 步把 `io.*` 标上，在 wine 下比较前后（只比相对值）。
- 2.6 的表本身是测试：`tests/core/test_hostfs.c` 数每种情况下的原语调用（假原语和 IPC 原语都数），`tests/linux` 用 `strace -c` 在一个 10 层的树上核对 Linux 的系统调用数。
- macOS 在这里跑不了：用请求计数代替时间。IPC 客户端数每个原语的请求，`tests/core/test_hostfs.c` 在 Linux 上用 IPC 原语跑 `io.walk` 同样的树，断言冷走一遍和热走一遍的请求数（第 3 节的表），这个数不许变大。
- `tests/core/test_dcache.c` 的命中统计、`kernel_owner_cache_stats` 的读块次数，各平台的原语都要在测试里跑一遍。

### 7.4 第 10 条的实现和代价

第 10 条（guest 的 FIFO、socket 是标记文件）先于第 8 节的迁移做了：`core/fs/hostfs.c` 包在各宿主今天的目录文件系统外面（Linux、macOS x86-64 的 `host/posix/dir_fs.c`，Windows 的 `host/win32/dir_fs.c`，macOS aarch64 worker 经 launcher 的 `host/darwin/proxy_fs.c`），转发其余的一切，只加：

- `mknod` 的 FIFO、socket：先给挂载根置 `KERNEL_OWNER_DIR_MARKERS`、给所在目录置 `NONLITERAL`，再建空的普通文件，再写带类型的记录（`kernel_owner_update`，chmod、chown 保留类型）；
- `open`：挂载根说可能有标记文件时，看打开的是不是标记文件（`KernelHostfsLower.marker`：一次 fstat，空的普通文件再读记录）；FIFO 换成实例的 FIFO（`kernel_host_fifo_open`，对象种类 `KERNEL_OBJECT_HOST_FIFO_END`，stat 由管道记录回答），socket 是 `ENXIO`；
- `rename`、`link` 把标记文件带进别的目录时给那个目录置 `NONLITERAL`；
- getdents：`core/fs/listing.c` 在 `NONLITERAL` 的目录里对普通文件补读记录，给出 `DT_FIFO`、`DT_SOCK`。

宿主只给三个原语：按路径读、写记录，判断一个打开的文件是不是标记文件。macOS aarch64 的 launcher 协议因此多了 `ROOTFS_RECORD_READ`、`ROOTFS_RECORD_FD`、`ROOTFS_RECORD_WRITE` 和 `ROOTFS_CHOWN`（这个 worker 原来没有 `chown`）。

**挂载级的门槛。** 直接在每次 `open` 后看一眼，代价是每次一个 fstat：在这台 4 核虚拟机上，Linux worker 反复打开一个已有文件从约 1430 ns 到约 1575 ns（原生约 520 ns），因为 core 的整条路径快路（openat2）事先不 stat，拿不到现成的类型。所以门槛按挂载：根的 `MARKERS` 位为 0 的挂载（rootfs、项目目录这类从没放过 FIFO、socket 的），`open` 和列目录都不看，与之前相同；同一实例里别的进程放了第一个标记文件，经 `KernelSharedFifos.host_markers` 的计数得知，重读根的记录。交错测量（`openbench`：一个文件反复 open/close，一个 65 项的目录反复 open/getdents/close，各 6 轮取中位数）：

| 挂载 | open（之前 → 之后） | 列目录（之前 → 之后） |
| --- | --- | --- |
| 根没有 `MARKERS`（宿主 `/`） | 约 1426 → 约 1430 ns，噪声内 | 约 8550 → 约 8650 ns，噪声内 |
| 根有 `MARKERS`（放过一个 FIFO 的目录根） | 约 1390 → 约 1540 ns（+11%，那次 fstat） | 约 8450 → 约 8650 ns |

所以一个放过 socket 的 rootfs（`/run`、`/tmp` 在 rootfs 里时）每次 open 多一个 fstat。更细的门槛（按目录的 `NONLITERAL`）要解析器把它解析到的目录记录交给 `open`，留给第 8 节第 1 步：那一步本来就要让 `hostfs` 自己做按节点的解析。

**挂载根写不上标志时**（`--root /` 时根是宿主的 `/`，普通用户改不了它的扩展属性；或根在宿主的只读挂载上、下面另有可写的挂载，systemd 的 `ProtectSystem=strict` 加 `PrivateTmp` 给服务的 `/` 就是这样，CI 的 runner 两样都有）：根上的 `MARKERS` 只是"下面没有标记文件"的承诺，用来省掉 open 后那次 fstat；根写不上，就没有谁能做这个承诺，这个挂载里每次 `open` 都看（`KernelHostfsLower.may_record`：宿主不写任何东西地回答"这个用户能不能写这条记录"，Linux 的做法是删一个没有文件会有的属性 `user.vmia.probe`，由内核做权限检查，`ENODATA` 就是能，`EACCES`、`EPERM`、`EROFS` 是不能；每个进程每个挂载问一次）。代价是上表第二行那一次 fstat，只落在根写不上的挂载里。标记文件照常建在所在目录里，所以别的 guest 用户的 FIFO、socket 仍归它，FIFO 经实例相通。

退回宿主原生节点只剩两种情形：宿主文件系统根本不存扩展属性（`may_record` 是 `EOPNOTSUPP`，没有记录也就没有标记文件），或宿主拒绝写所在目录的记录（直接建在别的用户的、带粘滞位的 `/tmp` 下：`EPERM`）。这时 FIFO 用宿主原生的（Linux、macOS 有），属主是标准用户；socket 是宿主的 socket 节点，`open` 它不是 `ENXIO`，`connect` 不受影响（它经 stat 认类型）。

这个缺口以前没有被看见：本机的检查以 root 跑，`/` 上早已写下 `MARKERS`；CI 的 runner 以普通用户跑，`/` 写不上，`special-*` 全部失败（宿主 6.8 内核，2026-12）。L 的 `shadow-special-refused-root` 以 root 跑时降成 nobody，用一个 root 的目录当 `--root`，在本机重现这个情形；`shadow-special-readonly-root` 让根归 nobody 但挂成只读、下面挂一个可写的 `/tmp`，重现 runner 的沙箱（只认 `EACCES`、`EPERM` 的第一版在这里仍然失败）。没有实例的进程（不带 `--instance` 的 macOS、Windows ARM64、macOS x86-64）FIFO 也用宿主原生的：标记 FIFO 要实例的 FIFO 才能在进程之间相通。

**验证。** `tests/linux/smoke.c` 的 `special-*`：非 root 用户在宿主目录里 `mkfifo`、`bind`，属主是它、`chmod` 生效、FIFO 传数据、socket 能连、`open` socket 是 `ENXIO`、getdents 给出 `DT_FIFO`、`DT_SOCK`，原生和 Linux worker 相同。Wine 下 smoke 也全过，但那里的 `/tmp` 是 tmpfs；Windows 宿主目录里的标记文件要 NTFS 的 EA，Wine 没有（写记录是 `EPERM`，`mknod` 因此失败），所以只编译过，没有在真的 Windows 上运行。macOS 两个 worker 只交叉编译（检查 B、G）。

### 7.5 带属主创建

文件在有名字的那一刻就属于它的属主（15-credentials.md 第 4 节）：core 先算属主（`KernelNewOwner`），`hostfs` 让需要记录的文件和记录一起出现（`KernelHostfsLower.create`），不再先建后补。宿主的做法见 15-credentials.md；`hostfs` 只决定需不需要记录（`kernel_owner_record`：标准用户、没有特殊位的文件不需要，照原样建）和暂存名放在哪里：

- 下层要先在别处建（目录；没有 `O_TMPFILE` 的普通文件）时，`create` 先回答 `KERNEL_HOSTFS_STAGES`，`hostfs` 给挂载根置 `NONLITERAL` 后再让它在根下的 `.vu~staging` 里建；根和目标不是同一个宿主文件系统（`EXDEV`），根写不上标志，或根下的 `.vu~staging` 不归当前宿主用户（别的用户先建的，比如先前以 root 跑过留下的 0700 目录：进不去，也不该信）时，在目标目录里建，并给目标目录置 `NONLITERAL`。`NONLITERAL` 的目录列出时藏起 `.vu~` 名字（`core/fs/listing.c`）。
- 下层一步做不到时（`EOPNOTSUPP`：没有不覆盖的 rename），退回先建、再写记录。

解析器以前只在路径到 `node` 为止时才交出 `node` 的 stat（`KernelPath.has_status`）；`mkdir` 这类只要最后一个名字的调用因此每次重新解析父目录。现在总是交出，`stat_parent` 免费；root 在 set-group-ID 目录里建的文件也因此拿到目录的组（以前 root 不看父目录，组是 root 的，Linux 是目录的）。

代价（Linux worker，受限根在宿主 tmpfs 上，同一台 4 核虚拟机，交错 6 轮取中位数，每轮各建 2000 个文件和目录；原生建一个约 1.7 µs 文件、1.35 µs 目录）：

| | 之前 | 之后 |
| --- | --- | --- |
| root 建文件 | 约 4580 ns | 约 4360 ns |
| root 建目录 | 约 2030 ns | 约 1890 ns |
| 普通用户建文件（要记录） | 约 10160 ns | 约 6060 ns |
| 普通用户建目录（要记录） | 约 6700 ns | 约 4380 ns |

需要记录的创建反而快了：以前是建、stat、经 `/proc/self/fd/N/name` 写扩展属性，现在 Linux 的文件是 `O_TMPFILE`、`fsetxattr`、`linkat`，目录是 `mkdirat`、`setxattrat`（6.13 起，旧内核退回路径方式）、`renameat2`。Windows 少两次 `NtCreateFile`（只编译过）；macOS 走暂存加 `RENAME_EXCL`（只编译过）。

### 7.6 set-ID、粘滞位只在记录里

guest 的 set-user-ID、set-group-ID、粘滞位（07000）是 guest 内核的语义，放在记录里；宿主文件只有权限位（0777，`HOST_FILE_PERMISSIONS`，`host/posix/host_file.h`）。设计一直这样写（15-credentials.md 第 4 节），实现以前却把 07777 交给宿主：`dir_fs.c` 的 `open`、`O_TMPFILE`、`mkdir`、`mknod`、`chmod` 和带记录创建的几条路，`host_file.c` 的 `fchmod` 和 `chown` 里的 chmod，broker 的 `openat`、`mkdirat`、`mknodat`、`fchmodat`、`fchmod`。后果有两个：

- systemd 的 `RestrictSUIDSGID=yes`（CI runner 的服务就这样跑，`.github/runner/service.conf`）用 seccomp 让带 `S_ISUID`、`S_ISGID` 的 `chmod`、`mkdir`、`open(O_CREAT)` 等得 `EPERM`，于是 L 的 `shadow-cred-root`、`shadow-cred-setuid-*` 在 runner 上失败（`setgid-dir`、`new-owner`、`chown-clears-setuid`、`setuid-made`）。
- guest 做一个 set-user-ID 程序，就在宿主上留下一个真的、属于宿主用户的 set-user-ID 文件。

现在宿主的调用一律只带 0777（broker 自己也只取 0777，被关的 worker 给不了它别的）。哪条路写记录：

- 创建：`hostfs` 的 `new_record` 本来就为特殊位要记录（`kernel_owner_record`），文件和记录一起出现（7.5）。`O_TMPFILE` 的文件没有名字可用 `create`，core 在 `stamp_file_owner` 里用请求的模式补上（经打开文件的 `chown`，即 `host_owner_chown_at`）。
- `chmod`、`fchmod`：`host_owner_chmod_at` 先改记录（`kernel_owner_chmod`：没有记录的文件是标准用户的，得到特殊位就写一条；去掉特殊位、记录不再需要就删），再改宿主的权限位。以前只改已有的记录，没有记录的文件靠宿主拿着 set-ID 位。
- `chown`、`fchown`：记录里的模式是 core 算好的（去掉 set-ID 的那个），宿主只拿 0777。被关的 worker 的 `fchown` 以前只 chmod、不写记录（打开的文件 chown 给别的属主不生效，set-ID 也不清），现在同样走 `host_owner_chown_at`，记录的调用经 broker。
- `mkdir`：Linux 的 `vfs_mkdir` 只取模式的权限位和粘滞位，set-group-ID 只从 set-group-ID 的父目录继承。以前宿主的 mkdir 替 core 做了这件事；记录接手以后，core 自己做（`kernel_files_mkdir`，对每种文件系统都对）。

**之前建的文件**：宿主上带着 set-ID 位、没有记录。`kernel_owner_apply` 只在有记录时用记录的 07000，所以 stat 仍显示宿主的位；之后的第一次 `chmod`（或 `chown`）把它们写进记录（要的话），并把宿主的位清掉。不主动迁移：没有一次扫描能找到它们，也不需要。

**宿主不存记录时**（`--debug test-owner-unsupported`、没有用户扩展属性的文件系统、没有 broker 的被关 worker；宿主自己的 FIFO、socket、设备也放不了记录）：没有地方放这些位，宿主上又不该放。照 vfat 的做法：`chmod` 要设特殊位是 `EPERM`（15-credentials.md 本来就这样写；overlay 的 copy-up 遇到 `EPERM` 退回不带特殊位的模式），创建时请求的特殊位丢掉（`hostfs` 的 `drops_special_bits`：记录只为特殊位而要、写记录得 `EPERM` 时，不带它们再建一次），去掉特殊位的 `chmod` 照常到宿主（也清掉旧文件宿主上的位）。

**借权限打开**：15-credentials.md 第 4 节说 core 允许、宿主拒绝的 `open`（root 打开 0000 的文件）借属主的位再试一次，实现里以前没有：宿主用户是 root 时宿主不拒绝，看不出来；runner 上以普通用户跑，`root-reads` 得 `EACCES`。现在 `dir_fs.c` 的 `open_lent` 对宿主用户自己的普通文件、目录补上这次 open 需要的属主读、写位，打开后改回。core 一定先查过（`whole` 路径只给能越过模式的调用者，`dir_fs` 不自己决定权限），所以借位不越过 guest 的检查。

**验证。** `tests/linux/cred.c` 的 `root` 加了 `setid-create`、`setid-fchmod`、`setid-fchown`、`setid-chmod`、`setid-mkdir`，先在宿主内核上跑（`cred-host-root`），再在 worker 上；`run.sh` 之后断言测试目录里没有宿主 set-ID 位（`shadow-cred-no-host-setid`），宿主让设时再做一个"之前建的"文件（`shadow-cred-legacy-*`）。以 root 跑 L 时 `shadow-cred-restricted*` 降成 nobody，在 `tests/linux/restrict_suid.c`（与 systemd 相同的 seccomp 过滤，更严：`open` 不论有没有 `O_CREAT` 都查）下跑 `root`、`setuid-exec` 两种，再断言没有宿主 set-ID 位；改之前它重现了 runner 上的五行失败。macOS 的 `dir_fs.c`、`host_file.c`、`rootfs.c` 只交叉编译（B、G）；Windows 的 EA 本来存整个模式（`KERNEL_OWNER_FULL_MODE`），没有改动，只编译（C）。

## 8. 迁移步骤

每一步结束时：Linux 跑 `tests/linux/run.sh`、`tests/core/run.sh`；Windows 在 wine 下跑 `runtime/tools/wine_smoke.sh`、`runtime/tools/wine_share.sh` 和 `tests/windows/run.sh`；macOS 用 `runtime/tools/check_build.sh` 的 B、G（zig 加 `tools/macos-sdk-stubs`）编译、链接通过。

1. **`core/fs/hostfs.c`、`hostfs_file.c` 和 POSIX 原语。** 新增 `KernelHostDirOps`、`KernelHostStat`、按 dev 的能力表；`host/posix/hostdir.c`（取自 `dir_fs.c` 和 `host_file.c` 的属主部分，含借权限和 `O_PATH` 的路径）；`core/fs/namecodec.c` 加 `kernel_name_policy` 和编码名索引；owner 记录第 2 版；`tests/core/test_hostfs.c` 用一组内存里的假原语，按能力位分别扮演大小写敏感、不敏感、规范化不敏感、有短名、没有块、没有原生链接的宿主，Windows 和 macOS 的语义在 Linux 上就能测。Linux worker 的根、上层和 `/dev` 改用 `hostfs`；macOS launcher 的 `rootfs.c` 把 `dir_fs_ops` 换成 `hostfs` 的 `KernelFsOps`（协议不变）；macOS x86-64 worker 机械替换。这一步 Linux 的锁仍只走宿主（`kernel_hostfs_file_ops` 暂时带 `flock`/`lock`、没有 `lock_description`），行为不变。

   为了这一步全绿，`host_file` 的调用方在同一步改完。`hostfs` 打开的普通文件和目录不再是 `host_file`，所以：

   | 调用方 | 今天 | 之后 |
   | --- | --- | --- |
   | `worker/linux_x86_64.c:324` `map_open_file` | `host_file_fd(host)` | `kernel_file_host_handle(host)`（第 3 步再换成 `kernel_file_map_source`） |
   | `worker/linux_x86_64.c:834`（exec）、`1535`（新 worker 接手） | `&host_file_handoff` | 调用处不变：`kernel_handoff_put_files`/`kernel_handoff_get`（`core/task/exec_record.c`）先认 `hostfs` 的文件，用 `core` 自己的记录（新的记录标签：挂载前缀、句柄、描述 id、是否无名），其余照旧交给 `host->put`/`get`；`host_file.c:1307`–`1372` 的 `handoff_put` 里"有 owner 的文件"那一半删掉 |
   | `host/win32/host_file.c:958` `windows_file_handoff`（`host/win32/shadow_x86_64.c:1086` 的 `socket_handoff` 用） | Windows 的目录文件 | 同上，第 4 步：`core` 先认 `hostfs` 的文件 |
   | `host/darwin/rootfs.c:95` `open_entry` | `host_file_fd(&opened.resource)` | `kernel_file_host_handle(&opened.resource)`（第 5 步整个换成 `open` 原语） |
   | `host/darwin/memory_x86_64.c:326` | `host_file_fd(guest_resource_host_file(resource))` | `kernel_file_host_handle(guest_resource_host_file(resource))` |
   | `host/linux/signals.c:370` `async_host_fd`（O_ASYNC） | `host_file_fd(resource)` | `kernel_file_host_handle(resource)` |
   | `host/posix/host_events.c:206` `host_events_init`（epoll 的宿主描述符） | 传 `host_file_fd` | 传 `kernel_file_host_fd`（`kernel_file_host_handle` 的 `int` 包装） |
   | `worker/linux_x86_64.c:896` `test_handle` | `host_file_fd(file)` | `kernel_file_host_handle(file)` |
   | `core/fs/fuse/dev.c:123` `backing_open`（passthrough 的后备文件） | `file->kind == GUEST_FILE_NATIVE`，取 `file->handle` | `kernel_file_host_handle(file)` ≥ 0 且是普通文件；`hostfs` 的普通文件照旧标 `GUEST_FILE_NATIVE`，`handle` 是宿主句柄，保持 `GuestFdResource` 的惯例 |
   | `worker/linux_x86_64.c:506`、`1071`、`1105`（收到的描述符、标准流、`/dev/tty`） | `host_file_open` | 不变：它们是特殊文件或流，仍是 `host_file` |
   | `host/win32/image.c:442`、`fd_events.c:69` | `windows_file_handle` | 第 4 步换成 `kernel_file_host_handle` |
   | `host/darwin/darwin_file.c:46`、`620`、`797` | `host_file_owner`、`host_file_open`、`host_file_fd` | 第 5 步随 `darwin_proxy_file` 删掉或换成访问器 |

   删除：`host/posix/dir_fs.{h,c}`，`host_file.c` 的属主部分和 `host_file_owner`、`host_file_note_unnamed`，`tests/core/test_dir_fs.c` 并入新测试。
2. **整条路径的快路**（2.6）：`open_path`、`stat_path` 的 Linux 原语，解析器的快路、前缀捷径和日志的"结构"标志；2.6 的调用数测试。随后的编号顺延。
3. **映射源和锁。** `kernel_file_map_source` 取代 Linux 的 `map_open_file`；宿主目录上的锁改为实例锁表加宿主后备锁（4.1），`lock`、`lock_test` 原语接上 Linux 的 OFD 锁和 `flock`。`tests/linux` 加宿主目录上的锁和 `O_TMPFILE` 用例（`tests/linux/tmpfile.c` 已有，扩到宿主目录），以及两个实例之间、实例和宿主进程之间互相排斥的锁用例；`io.lock` 加进 `micro.c`。删除：`host_file.c` 里宿主目录文件的 `file_flock`、`file_lock`（特殊文件仍用）。
4. **Windows。** `host/win32/hostdir.c`（取自 `dir_fs.c`、`nt.c` 的打开、改名、链接、属性、EA 部分）；Windows 有了链接、FIFO、socket（标记文件）、宿主建的链接和 junction 的只读 `readlink`、TRUST/REVALIDATE 策略、目录替换的暂存法、非 POSIX unlink 的暂存法；私有文件映射改为写时复制视图；`kernel_file_map_source` 取代 `windows_image_map_shared` 的选源部分；`io.*` 加 `wine=True`。`file_locks.c` 变成 Windows 的 `lock`/`lock_test` 原语（x64 的后备，ARM64 的跨进程锁），`windows_file_handoff` 由 `core` 先认 `hostfs` 的文件。删除：`host/win32/dir_fs.{h,c}`，`nt_host_name`、`nt_encode_name`、`nt_decode_name`（规则在 `core`），`host_file.c` 的目录列表和锁的入口。
5. **macOS。** `host/posix/hostdir_ipc.c`（客户端）、launcher 服务端（`rootfs_ipc.c` 改为分发原语）、`KernelFsOps.lookup_many`/`revalidate_many` 和解析器的批处理；编号的按进程引用和 `FORK` 请求，socket 请求改用编号；launcher 的 `open_path`/`stat_path`（`O_NOFOLLOW_ANY`）；IPC 原语在 `tests/core` 里用 `socketpair` 跑全部 hostfs 测试、请求计数和 fork 之后的编号引用。删除：`host/darwin/proxy_fs.{h,c}`、`darwin_file.c` 的目录部分和 `darwin_proxy_file`、`rootfs.c` 的 `answer`/`open_entry`/`list_entries`/`rootfs_check_node`、`RootfsQuery` 里的文件系统请求，`darwin_guest.c` 的 `map_guest_backing` 改走 `MmSpace`。
6. **挂载表构建器和统一的选项。** `core/fs/mount_plan.c` 和选项解析；三个入口把选项交给 `core`，5.2 迁移表里的调用方一起改。去掉宿主 `/dev` 的默认回退之前先给 devfs 加 `ptmx`、`pts/`（5.1 的 `/dev/ptmx` 一段）。依赖宿主 `/dev` 的测试（逐个查过）：

   | 测试 | 用到的宿主设备 | 处理 |
   | --- | --- | --- |
   | `tests/linux/smoke.c:1401`、`2685`（`posix_openpt`） | `/dev/ptmx`、`/dev/pts/N` | devfs 的 `ptmx`、`pts/` 接住，测试不改 |
   | `tests/linux/tty.c:46`（`posix_openpt`，再开从端） | 同上 | 同上 |
   | `tests/elf-runtime/fixtures/instance_unix.c:130`、`206`、`289` | 同上 | 同上 |
   | `tests/linux` 各处的 `/dev/tty`、`null`、`zero`、`full`、`urandom`、`std*`、`fd/`、`shm`、`fuse`、`net/tun` | 无：devfs 自己的 | 不变 |
   | `check_build.sh` L 的 LTP 和 gVisor 冒烟子集 | 可能有 `/dev/loop*`、`/dev/kmsg` 之类 | 这一步跑一遍；新失败的用例按名字列进已知失败表并写明原因，或在 runner 里加 `--host-dev` |

   删除：`linux_x86_64.c` 的 `mount_file_systems`/`root_cache_policy`、`host/win32/mounts.c` 的大部分（留选项翻译）、`WindowsMountsRecord`、`darwin_guest.c` 的 `mount_file_systems`、`proxy_fs_mount`（第 5 步已删）、launcher 的 `ROOTFS_MOUNTS`。macOS 得到 `/etc` 身份文件。（原计划这一步加快照的 `darwin-dir` 别名；后来定为不要别名，见第 6 节。）
   **做了的一半：构建器。** `core/fs/mount_plan.{h,c}`：宿主把它打开的东西（宿主目录、镜像）作为 `KernelFsLayer` 放进 `KernelMountPlan`（根、上层、其余目录、`/dev` 下的宿主设备层），`kernel_mount_table_build` 按 5.1 的规则建其余的一切，四个入口（`worker/linux_x86_64.c`、`worker/wasm_x86_64.c`、`host/win32/mounts.c`、`host/darwin/darwin_guest.c` 加 `proxy_fs_open`）只剩打开来源。和 5.1 的声明不同的一点：声明里是 `KernelHostDirSource`（原语表加句柄），这里是已经打开的层，因为第 1 步的 `KernelHostDirOps` 还不存在（今天的 `hostfs` 包在各宿主的 `dir_fs` 上）；原语表落地之后，打开层这件事也可以挪进 `core`，计划的其余部分不变。规则现在对所有宿主一样：`/proc`、`/dev`（含 `/dev/shm` 和 core 的 `ptmx`、`pts/`）、`/sys`、`/sys/kernel/tracing`、`/etc` 身份文件永远挂；`/tmp` 在根是宿主目录（只读的也是，如同对它的绑定挂载）、或宿主在 `/tmp` 挂了目录时是那里的，根是镜像或空的时是实例的 tmpfs。这一条比 5.1 表里的"根可写且是宿主目录"窄：只读或 `immutable` 的根若换成 tmpfs，guest 看到的内容会随缓存方式变（`tests/linux/run.sh` 的 `shadow-immutable-walk-*` 要求 `immutable` 和 `trust` 两种根走出同一棵树）；`/run/udev` 在根里有这个目录时挂实例的 tmpfs；tmpfs 上层新建时取根的属主、模式和时间（`kernel_tmpfs_attach_as`）。因此 Windows 和 macOS 得到了 core 的伪终端（39-terminals.md 第 3 节），macOS 得到了 `/etc` 身份文件，wasm 得到了 tracefs 和 `/tmp` 的 tmpfs。没做的另一半：5.2 的统一选项和 `--host-dev`（Linux 的 `/dev` 仍默认回退到宿主），以及上面"删除"一句里的 `WindowsMountsRecord`、launcher 的 `ROOTFS_MOUNTS`。快照别名不做了：macOS 的宿主目录直接记为 `dir`（第 6 节）。
7. **macOS 的 AF_UNIX 进 `core` 之后**（14-unix-sockets.md）：macOS 的 `/tmp` 改用规则里的 tmpfs，删除 launcher 的 `scratch`。

要改的旧文档：

- `refactor/03-files.md` 的"macOS 的实现""Windows 的实现""挂载表的初始内容"三节（350–398）：文件名（`macos/proxy_fs.c`、`windows/image_fs.c`）、"Windows 没有目录句柄"、挂载表都已不对；改为指向本文。
- `refactor/12-fuse.md` 第 13、292、350、510、603 行：说 macOS 没有 `KernelInstanceShared`，现在有了（`host/darwin/instance_shared.c:250` 接上它，`core/instance/instance_local.c:87` 给了 `fuse`）；macOS 上 FUSE 能做到哪一步要重新确认后改写。
- `refactor/18-path-resolution.md:37`："macOS 的 worker 用 `host/posix/dir_fs.c`，同一套代码和策略"不对（macOS worker 用 `proxy_fs`，没有 lookup、策略 NONE）；第 1 节"实现了 `lookup` 的"一行、第 3 节的策略表（Windows 的 host 目录默认 NONE）随本文的步骤更新。
- `host/posix/dir_fs.h`、`host/win32/dir_fs.h`、`host/darwin/rootfs.h`、`core/host_unnamed.h`、`core/fd/owner.h` 的头注释随代码删改。

## 9. 已定的决定

| # | 决定 | 理由 |
| --- | --- | --- |
| 1 | 实例锁表是所有平台（含 Linux）的权威；宿主有劝告锁时 `core` 另拿宿主锁作后备；没有 `locks=host` 选项（评审后修订，第 10 节第 7 条） | 处处同一个行为，对 `CLONE_FILES`、vfork、fork 都对；后备让别的实例和宿主进程也被排斥，Linux 上和今天一样一次系统调用 |
| 2 | macOS 用和 Windows 相同的名字规则，没有 `names=raw` | 一条规则，目录在各宿主上读起来一样 |
| 3 | 暂不读写 WSL 的元数据 | 先把自己的一条路径做对 |
| 4 | 暂不用 Windows 原生符号链接，Windows 上一律标记文件 | 一条代码路径；同一个目录在不同机器上不出现两种链接 |
| 5 | Linux 默认不再回退到宿主 `/dev`，与其他平台相同；`--host-dev` 打开它 | 默认相同；伪终端改由 devfs 提供，测试的处理见第 8 节第 6 步 |
| 6 | 宿主建的 Windows 链接和 junction 有只读的 `readlink` | 宿主上现成的链接对 guest 可见，guest 又造不出只有宿主才认的链接 |
| 7 | 没有实例的 worker（Windows ARM64、不带 `--instance` 的 macOS）以进程内的锁表为权威，宿主后备照旧；Windows ARM64 的 `file_locks.c` 就是它的后备原语 | 单进程的 worker 只需要进程内的锁表 |
| 8 | 文档编号 29 | 28 已被 `28-sysv-ipc.md` 占用 |
| 9 | 统一优先于兼容今天的选项和机制，但不以性能为代价 | 旧选项的去留见 5.2，取舍见 7.2 |
| 10 | guest 建的 FIFO、socket 在所有宿主上都是与 guest 同名的标记文件，类型和属主在它自己的元数据块里；名字只在宿主表示不了时才编码；目录元数据块的 `NONLITERAL` 位说明目录里可能有不照字面的项，为 0 时一切和今天相同；旧的宽编码挂载时迁移一次，不保留 | 属主跨运行、跨实例、跨宿主（postgres 的 socket）；Windows 宿主目录里能 `bind`；普通目录的 lookup、未命中、getdents 都不多花调用（2.4） |

本文对第 4 条的理解：Windows 上不论机器设置如何都用标记文件；Linux、macOS 有原生链接，仍用原生的（7.2 的取舍）；FIFO 和 socket 不在此列，所有宿主都用标记文件（第 10 条）。如果本意是连 Linux、macOS 也只用标记文件，要改的只是 2.3 的能力位，`core` 的代码不变。

剩下的风险：

- **Windows 打开的目录句柄挡住改名**（`pins_ancestors`，今天 Windows 不开 dcache 的原因，`dir_fs.h:28`）：这样的挂载只缓存条目不缓存节点，性能要在真的 Windows 上量。
- **Windows 写时复制视图挡住截短**（`ERROR_USER_MAPPED_FILE`）：只用在映射时不可写的私有映射上，仍会让"映射着的库被截短"从成功变成失败。
- **大小写不敏感卷上全小写名字的放行**：`foo` 能打开宿主的 `FOO`；ext4 的 casefold 目录、Windows 按目录的大小写敏感给不出按卷的能力位。
- **macOS 宿主上的新名字变成 `.vx~...`**：Finder 里难看；已有的原样名字仍按"宿主建的名字"规则打开。
- **默认改变的选项**（Linux 的锁和 `/dev`、macOS 的可写根、去掉的环境变量）会让没跟着改的脚本出错或换了行为；5.2 列了全部，入口对去掉的环境变量报错。
- **IPC 批处理改到了解析器**：只有远程原语用，但改的是所有文件系统共用的解析循环；macOS 只能在 Linux 上用 IPC 原语测。
- **编码名索引的列目录**：每个目录版本第一次未命中时列一遍；很大、又常被外面改的目录（REVALIDATE 挂载上的下载目录）会反复列。
- **后备锁和实例表的两步**：实例表批准、宿主拒绝时要撤销，撤销之前实例里的别人看见过这把锁（一个短窗口）；macOS 沙箱里的 `fcntl` 记录锁和 `flock` 要在真机上确认。
- **名字的竞争**：宿主进程和 guest 同时在一个目录里建同一个名字的不同写法时，`O_EXCL` 可能各自成功（2.4）。
- **标记文件对宿主工具可见**，拷贝时丢了 EA/xattr 就变回普通文件。
- **快照别名放宽了旧 macOS 记录的挂载检查**（第 6 节）。

## 10. 评审后的修订

对 `cf5dc34` 的独立评审提出的问题，和设计现在的回答：

| # | 问题 | 现在的设计 |
| --- | --- | --- |
| 1 | 第 1 步会让依赖 `host_file` 的调用方（mmap、exec 交接、O_ASYNC、epoll、FUSE passthrough、测试钩子、launcher、macOS x86-64 的映射）坏掉 | `core` 加 `kernel_file_host_handle` 和 `hostfs` 文件的交接记录；第 8 节第 1 步的表逐个列出调用方和新写法，同一步改完 |
| 2 | `hostfs` 遇到宿主的 FIFO、终端、设备、socket 怎么办 | `hostfs` 只管普通文件、目录、标记文件；其他按原始类型交给宿主的特殊文件路径（2.1）；第 9 节第 5 条对默认根（宿主 `/`）没有实际变化，只改 `--root DIR`（5.1） |
| 3 | 新名字规则读不到今天的旧编码；同一目录 `A` 和 `.vx~41` 会列两次；未命中要多次 stat | 三种写法都找（2.4）；按目录的编码名索引决定要不要试别的写法，没有编码名的目录未命中只一次调用；重名时编码的赢、原样的藏起来 |
| 4 | 建、`O_EXCL`、改名目标没有先找已有的项 | 先按 lookup 找已有的写法，没有才用规范名建；剩下的竞争写明（2.4） |
| 5 | Windows 的 `\`；8.3 短名 | `\` 进 `forbidden`；`~` 加数字在每个宿主上都编码，短名的卷上这种名字从不按原样 stat（2.4） |
| 6 | 一个挂载里能力会变（刻度、大小写） | 能力按 `st_dev` 用到时才问；不认识的文件系统取保守值，刻度未知按 `image.h` 的默认（2.3） |
| 7 | 只用实例表时别的实例和宿主进程看不见锁 | 实例表是权威，宿主劝告锁作后备（Linux OFD 锁和 `flock`、macOS `fcntl` 和 `flock`、Windows `file_locks.c`）；`locks=host` 删掉（4.1） |
| 8 | macOS 的编号没有按进程计数、fork 之后会错；socket 请求还在传描述符；列目录和 `link_handle` 在 worker 里跑不了 | 编号按 pid 计数加 `FORK` 请求；socket 请求改用编号；原语在哪里跑见第 3 节的表；launcher 拒绝设备和 socket 作为沙箱性质保留 |
| 9 | 标记文件让 dcache 复核和 getdents 的类型不对；whiteout 的理由不对 | 复核、getdents 都用 `hostfs` 报的类型；标记文件与 guest 同名，目录的 `NONLITERAL` 位为 1 时 getdents 补读普通文件的块（第 9 节第 10 条，取代原来的 `.vm~` 前缀）；没有设备的标记文件，whiteout 是 `.wh.NAME` 文件（2.4） |
| 10 | 崩溃后留下的 `.vu~` | 第一次列目录和挂载时清扫，`rmdir` 不把它们算作内容（2.4） |
| 11 | 迁移表漏了调用方 | 5.2 的调用方表，按 grep 重新列全 |
| 12 | Windows ARM64 的跨进程锁 | `file_locks.c` 就是 Windows 的 `lock` 原语（4.1） |
| 13 | `host_unnamed` 有四个函数 | 改正（2.2、2.4） |
| 14 | macOS 宿主建的名字要两次 stat | 编码名索引说目录里没有这个名字的编码写法时，直接 stat 原样名，一次（2.4） |
| 低 | `KernelHostStat` 的属主、属组分开，`rdev` 64 位；`statx` 要过 gate；借权限和 `O_PATH` 的路径没写进契约 | 都已改（2.2）；Linux 的 lookup 仍用 `fstatat`，`statx` 只给要 btime 的调用，`statx` 换上之前要过 7.2 列的 gate 用例 |
| 15 | 项目负责人：macOS 上打开一条深路径不能每层一个请求或一次 stat | 整条路径的快路：Linux `openat2`、macOS `O_NOFOLLOW_ANY`、Windows 打开后核对最终路径；常见情况 macOS 一个请求加一次系统调用、Linux 一次系统调用；链接、标记文件、宿主建的名字退回 `core` 逐个分量；dcache 用父目录的身份和前缀捷径接住结果；10 层路径的代价表在 2.6 |

## 11. Darwin 的描述符保护选项

`guarded_open_np` 和 `guarded_open_dprotected_np` 把调用者请求的保护位传给
`kernel_files_openat_guarded`。两种调用都检查保护值、复制保护、关闭时机和未知位。
普通打开不带保护位。SQLite 在 iOS 26.1 请求关闭、复制、套接字传递和文件端口保护
（掩码 15），随后通过普通写调用更新数据库。只有显式请求写保护时才要求带保护值写入。

检查 I 的 `darwin_guarded_db` 在独立临时目录内检查写入和带保护值的关闭，并让系统
SQLite 在 WAL 模式下建表、插入数据、关闭和重新打开。Shadow 还检查复制、普通关闭
和写保护。此项不实现文件内容加密或新的文件系统隔离策略。模拟器的 SQLite 仍报告
无法设置文件描述符的 confinement 属性，已观察到数据库可以落盘。
