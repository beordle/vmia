# 宿主目录：一个文件系统，各平台只给原语

目标：宿主目录（guest 的根目录、`--mount`/`ELFRUN_ROOT_UPPER` 之类挂进来的宿主目录、Linux 的宿主 `/dev`）的 Linux 语义只在 `core/` 实现一次，改一处，三个 worker 一起生效。宿主只提供一组很薄的原语（一个函数指针表），每个原语是一两次宿主调用。挂载表也只在 `core/` 按一份声明建一次，worker 只把自己的命令行和环境变量翻译成这份声明。

范围：Linux x86-64 worker、Windows x64 worker（Windows ARM64 用同一份宿主代码）、macOS ARM64 worker 和它的 launcher。macOS x86-64 worker（`worker/darwin_x86_64.c`）只做机械替换，不另设计。

本文的行号对应 `5ce6f2b`。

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
| FIFO、socket 节点 | 宿主的 `mknodat` | 没有 `mknod`（`EPERM`），所以宿主目录里不能 `bind` AF_UNIX（`core/net/unix_socket.c:531` 走 `mknod`） | 只有 FIFO（`dir_fs.c:477`）；socket 走 launcher 自己的 `local_namespace` |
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
| 快照里的种类 | `dir`，按路径，可重新绑定 | `dir` | `darwin-dir`，身份是 `dev:ino`，只有 `/tmp` 可重新绑定（`proxy_fs.c:166`） |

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

`hostfs` 对外仍是一个 `KernelFsOps`，所以 overlayfs、indexfs、快照、`/proc/self/fd` 都不用改。管道、终端、标准流仍是各宿主自己的 `host_file`；只有从宿主目录打开的文件改用 `core` 的 `kernel_hostfs_file_ops`。

### 2.2 原语

句柄 `int64_t`：POSIX 的描述符、Windows 的 `HANDLE`、IPC 客户端里是 launcher 句柄表的编号（见第 3 节）。`name` 永远是**一个宿主名字分量**（名字策略编码之后的 UTF-8 字节，Windows 的实现自己转 UTF-16）：非空，不是 `.` 或 `..`，不含 `/` 和 NUL；`core` 保证这一点，原语不再走路径。所有返回值是 0 或负的 Linux errno。没有列出的 errno 一律按宿主映射（`EIO` 兜底）。

```c
typedef struct {
    uint64_t dev, ino, nlink, size, blocks;
    uint32_t type;          // S_IFREG, S_IFDIR, S_IFLNK（只在宿主有原生链接时）, S_IFIFO, S_IFSOCK, S_IFCHR, S_IFBLK
    uint32_t perm;          // 宿主的 07777；没有模式的宿主给 0777 或 0555（只读属性）
    uint32_t rdev, blksize;
    uint8_t own_user;       // 宿主文件属于 worker 的宿主用户
    int8_t has_blob;        // 1 有、0 没有元数据块，-1 不知道（要读才知道）
    uint8_t maybe_marker;   // 宿主标记它可能是模拟节点（2.4）
    uint8_t has_btime;
    KernelTimespec atime, mtime, ctime, btime;
} KernelHostStat;
```

| 原语 | 契约 | 特有错误 |
| --- | --- | --- |
| `probe(root, &caps)` | 挂载时一次：这个卷的能力位（2.3） | |
| `stat(dir, name, &st)` | 不跟随宿主链接；`name` 为 NULL 是 `dir` 自己 | `ENOENT`、`ENOTDIR` |
| `open(dir, name, flags, perm, &h, &st)` | `flags`：`READ`、`WRITE`、`APPEND`、`CREATE`、`EXCL`、`TRUNC`、`DIRECTORY`（只开目录）、`PATH`（不读写，只作节点或 `O_PATH`）、`NONBLOCK`、`LINK_ITSELF`（打开原生链接本身）、`DELETE_ON_CLOSE`（可选）。从不跟随 `name` 处的宿主链接（不带 `LINK_ITSELF` 时遇到链接回 `ELOOP`）；`&st` 非空时同一次返回打开的是什么（Linux 多一次 `fstat`，Windows 本来就有） | `ELOOP`、`EISDIR`、`ENOTDIR`、`EEXIST`、`ETXTBSY` |
| `open_path(dir, path, flags, &h)` | 可选：多个分量的路径，中途遇到任何链接就失败（Linux `openat2(RESOLVE_BENEATH \| RESOLVE_NO_SYMLINKS)`）。只给 indexfs 那种按根路径打开的场合用；失败时 `core` 逐个分量走 | 任何错误都表示"逐个走" |
| `read_entries(h, buf, cap)` / `seek_entries(h, cookie)` | 即 `KernelListingSource`（`listing.h:24`），记录里是**宿主名字**和宿主给的 `d_type`、`d_ino`、cookie | |
| `mkdir(dir, name, perm)` | | `EEXIST` |
| `mknod(dir, name, type, perm)` | 只建宿主原生支持的 FIFO/socket | `EOPNOTSUPP`：宿主没有 |
| `symlink(dir, name, target)`、`readlink(dir, name, buf, cap)` | 可选：宿主原生链接 | `EOPNOTSUPP` |
| `unlink(dir, name, is_dir)` | 去掉名字；`caps.posix_unlink` 时打开的句柄继续有效、名字立刻消失 | `ENOTEMPTY`、`EISDIR`、`ENOTDIR`、`EBUSY` |
| `rename(fdir, fname, tdir, tname, mode)` | `mode`：`NOREPLACE`、`REPLACE`、`EXCHANGE`。`REPLACE` 只保证宿主能保证的原子性（`caps.atomic_dir_replace`） | `EOPNOTSUPP`：没有 `EXCHANGE`；`EXDEV` |
| `link(fdir, fname, tdir, tname)`、`link_handle(h, tdir, tname)` | 硬链接；后者给打开的文件（`linkat` 魔法链接，`O_TMPFILE`）加名字 | `EPERM`：目录；`ENOENT`：已无名字 |
| `blob_get(dir, name 或 h, buf, cap)`、`blob_set(dir, name 或 h, bytes, len)` | 每个文件**一个**小的元数据块（`user.vmia.owner` xattr、`VMIA.OWNER` EA、IPC 下同 xattr）；`len` 0 删除；不存在返回长度 0 | `EOPNOTSUPP`：卷上没有 |
| `set_perm(dir, name 或 h, perm)` | POSIX `fchmodat`；Windows 只读属性 | |
| `set_times(dir, name 或 h, times[2])` | `KERNEL_UTIME_OMIT` 不改；纳秒按宿主刻度截断 | |
| `statfs(h)` | | |
| `unnamed_create(dir, flags, perm, &h)`、`unnamed_staged(h)`、`unnamed_release(h)` | 即 `core/host_unnamed.h` 现有的三个函数，改为表里的成员 | `EOPNOTSUPP` |
| `handle_path(h, buf, cap)` | 打开的句柄现在在挂载根下的宿主路径（`/proc/self/fd`、`F_GETPATH`、`GetFinalPathNameByHandleW`），`core` 逐段解码后给 `describe`/`describe_file` | `ENOENT`：已移出根 |
| 句柄上的 `read`、`write`、`pread`、`pwrite`、`fsync(data_only)`、`truncate`、`fstat`、`dup`、`close` | 与今天 `host_file` 的同名操作相同；等待的调用由原语自己放锁（`KernelBlockHooks`） | |

句柄上的原语**永远在持有句柄的进程里执行**：macOS 上 launcher 把打开的描述符传给 worker（今天就是这样），读写不经过 IPC。

### 2.3 能力位

`probe` 在挂载时回答一次，存在 `KernelHostFs.caps`；`core` 只看它，不看平台。

| 能力 | Linux（ext4/xfs/btrfs/tmpfs） | Windows NTFS | macOS APFS | 来源 |
| --- | --- | --- | --- | --- |
| `case_sensitive` | 1（vfat/exfat/ntfs3 为 0） | 0 | 0（区分大小写的卷为 1） | `statfs` 的 f_type；`FILE_CASE_SENSITIVE_SEARCH`；`pathconf(_PC_CASE_SENSITIVE)` |
| `normalization_insensitive` | 0 | 0 | 1 | |
| `forbidden` | 无 | `<>:"\|?*`、控制字符、结尾的点和空格、`CON` 等设备名 | 无 | 固定表 |
| `name_max` | 255 字节 | 255 个 UTF-16 单元 | 255 字节 | `pathconf`、卷信息 |
| `has_blob` | 试写一次 `user.vmia.owner` | `FILE_SUPPORTS_EXTENDED_ATTRIBUTES` | 试写 | |
| `native_symlink`、`native_fifo`、`native_socket` | 1、1、1 | 0、0、0（默认：创建原生链接要特权，见第 9 节） | 1、1、0 | |
| `atomic_exchange` | `renameat2` 可用 | 0 | 1 | |
| `atomic_dir_replace` | 1 | 0 | 1 | |
| `posix_unlink` | 1 | `FILE_SUPPORTS_POSIX_UNLINK_RENAME` | 1 | |
| `time_granularity_ns` | 今天的表（`host_file.c:729`） | 今天的表 | 今天的表 | 原来每个文件问一次，改为每个挂载一次 |
| `has_btime` | 1（`statx`） | 1 | 1 | |
| `pins_ancestors` | 0 | 1：目录下有打开的句柄时目录不能改名 | 0 | |
| `remote` | 0 | 0 | 1（IPC 客户端） | 决定批处理（第 3 节） |
| `concurrent` | 1 | 1 | 1（每线程一个请求槽，见第 3 节） | `KernelFsOps.concurrent` |

### 2.4 `core` 怎样补上宿主没有的

**名字：一条规则，由能力位决定。** `core/fs/namecodec.c` 扩成 `kernel_name_policy(caps)`：

| 名字 | 什么时候编码 |
| --- | --- |
| 以 `.vx~`、`.vc~`、`.vu~` 开头 | 永远（转义，保证编码可逆、暂存名不可见） |
| 含 `forbidden` 里的字符、结尾的点或空格、设备名 | 有 `forbidden` 时 |
| 含大写 ASCII | `!case_sensitive` |
| 含非 ASCII 字节 | `!case_sensitive || normalization_insensitive`（Unicode 的大小写和规范化折叠都会撞） |
| 编码后超过 `name_max` | `ENAMETOOLONG` |

编码格式不变（`.vx~` 十六进制、`.vc~` 14 位 CJK），所以 Windows 上已有的目录照旧可读。Linux 的规则只剩第一行：每个名字比较 4 个字节。

**查名字**（把 `nt_host_name` 的规则搬进 `core`，并去掉多余的打开）：编码后的名字和原名相同 → 直接用。否则先 `stat(编码名)`；不存在再 `stat(原名)`，存在说明是宿主或别的程序建的（Windows 的 `Documents`），就用原名。这一步本身就是 lookup 的 stat，不再像 `nt_host_name` 那样先开一次再开一次。新建永远用编码名。列目录时每个宿主名字解码一次（`namecodec_decode`），解不出的（`.vu~`）不列。所以宿主建的文件按它自己的名字打开，guest 建的文件在任何宿主上都按 guest 的名字出现。

**所有宿主都解码。** Linux 也把 `.vx~` 名字解码、把以这些前缀开头的 guest 名字转义。代价是列目录时每条记录比较前 4 个字节（只有以 `.` 开头的才需要），换来的是一个在 Windows 上写过的目录（`--rootfs-upper` 的上层、拷过来的项目）拿到 Linux 或 macOS 上名字不变（第 6 节）。

**属主和模式：元数据块。** `core/fd/owner.h` 的记录升到第 2 版：在第 1 版的 16 字节后加 `type`（`S_IFLNK`/`S_IFIFO`/`S_IFSOCK`/`S_IFCHR`/`S_IFBLK`，0 表示普通）和 `rdev`，共 24 字节；仍读第 1 版。`hostfs` 的 stat：原语的 stat，经 owner 缓存（按 dev、ino、ctime，`owner.h:57`）得到记录，`kernel_owner_apply`。`has_blob == 0`（Windows 从 `FILE_EA_INFORMATION`/目录查询的 `EaSize` 免费得到）时连缓存都不查。没有块的卷：属主是标准用户，`chown` 到别人是 `EPERM`（今天的规则，`fs.h:94`）。

**符号链接、FIFO、socket、设备节点：标记文件。** 宿主没有原生支持（能力位为 0）时，`core` 建一个普通文件，块里记类型；链接的目标是文件内容（不放进块：块保持定长，owner 缓存的条目不变大；宿主工具看到的是一个可读的小文件）。Windows 上另设 `FILE_ATTRIBUTE_SYSTEM`，原语据此报 `maybe_marker`，getdents 对这样的项报 `DT_UNKNOWN`、其他照报宿主的类型。

- 读到类型：在 owner 缓存这一步，和读属主是同一次读块，不多花宿主调用。**每个宿主都认标记文件**（Linux 读块本来就做），只在缺原生支持时才建。
- FIFO：打开时用实例 FIFO（`kernel_shared_fifo_open`，按标记文件的 dev、ino；实例对象表加一种键 `KERNEL_OBJECT_HOST_FIFO`），和 tmpfs 的 FIFO 是同一份代码。
- socket：`core/net/unix_socket.c` 经 `mknod` 建节点、按 inode 登记，标记文件即可，不用改它。
- 设备节点：只给 overlay 的 whiteout（0:0 字符设备）用，打开一律 `ENXIO`，与今天 `mknod` 的 `EPERM` 相比只放宽 whiteout。

**rename 和 unlink。** `EXCHANGE`：宿主没有就 `EINVAL`，这是 Linux 对不支持它的文件系统的回答；不模拟，因为三次改名给不出 Linux 承诺的原子性。目录替换目录：宿主不原子时 `core` 先把目标改成暂存名（`.vu~` 空间，guest 看不见），再改名，再删暂存；失败时把暂存名改回去。中间仍有一个目标名不存在的窗口，写进文档，不假装原子。`!posix_unlink`（Wine、旧 Windows）：`core` 先把文件改成暂存名再删，于是名字立刻消失、句柄照常可用；替换打开着的文件同理。

**`O_TMPFILE`。** 宿主原语就是 `core/host_unnamed.h` 现有的三个函数（Linux 原生、Windows 暂存加关闭即删、macOS 临时项目目录）；调用它们的逻辑（`fs_tmpfile`、`fs_link_file`，今天在 `dir_fs.c:380`、`400` 和 Windows 的 `152`、`167` 各一份，macOS 没有）只在 `hostfs` 里写一次。macOS 由 launcher 创建并把描述符传回。

**留给宿主语义的（故意不模拟）**：

- 大小写不敏感的卷上，不需要编码的全小写名字原样传给宿主，所以 guest 查 `foo` 会打开宿主建的 `FOO`。精确比对要每次查名字多一次宿主调用，不值得。
- 宿主建的 Windows 原生链接和 junction：不跟随，按普通文件或目录报告（今天的行为，`FILE_OPEN_REPARSE_POINT`）。
- 时间戳精度、`statfs` 的数值、配额、宿主 ACL（`EACCES` 照传）。
- 目录项的 `d_ino` 用宿主的；`st_dev` 是宿主卷的。

### 2.5 一次 lookup 花几次宿主调用

| 宿主 | 今天 | hostfs |
| --- | --- | --- |
| Linux | `fstatat` 加（目录）`openat`，owner 缓存未命中时 `getxattrat` | 相同 |
| Windows，不编码的名字 | 开一次取 stat 和 EA，关；目录再开一次 | 一次 `NtCreateFile`（属性、EA、遍历权限），得到 stat；是目录就留着当节点，不是就关 |
| Windows，要编码的名字 | `nt_host_name` 多开 1–2 次 | 先 stat 编码名，不存在再 stat 原名：多出的调用只在宿主建的名字上 |
| macOS | 每个前缀一个 IPC，没有缓存 | 未命中一个 IPC 走完剩下的全部分量（第 3 节）；命中时 TRUST 0 次，REVALIDATE 每条路径一次 |

## 3. macOS：IPC 只是另一组原语

`host/posix/hostdir_ipc.c` 是 `KernelHostDirOps` 的客户端：每个原语一个请求。launcher 的服务端把请求交给 `host/posix/hostdir.c`，就是 Linux 用的那份 POSIX 原语。`proxy_fs.c`、`darwin_file.c` 里的目录部分（`directory_listing`、`file_getdents`、`file_lseek` 的目录分支、`file_chmod` 的代理）、`rootfs.c` 的 `answer`、以及 `ROOTFS_OPEN` 到 `ROOTFS_CHMOD_FD` 这些按路径的请求都删掉；socket 和作业请求留着。

客户端和服务端都只用 POSIX（`socketpair`、`SCM_RIGHTS`），所以 **在 Linux 上的 `tests/core` 里就能跑**：同一个测试，原语表换成"IPC 客户端 + 本进程里的服务端线程"，结果必须和直接用 POSIX 原语一样。

**节点不再传描述符。** 今天每个带节点的请求经 `SCM_RIGHTS` 传一个描述符，launcher 再用 `F_GETPATH` 核对它在挂载里（`rootfs.c:75`）。改为 launcher 持有目录描述符，worker 只拿编号（每个挂载一张表，编号带代数，防止重用后错指）：

- 安全性不靠检查路径：名字只有一个分量、永远 `O_NOFOLLOW`/`AT_SYMLINK_NOFOLLOW`，`..` 由 `core` 的解析栈处理，从不发给 launcher；编号只能是 launcher 自己发出去的。被宿主移出挂载的目录仍可往下走，与 Linux 上持有一个描述符的情况相同。
- 表的大小由 dcache 的节点上限（256）和打开的目录决定；`node_release` 一个请求放掉一个编号，可以攒到下一个请求里捎带。

**批处理：一次请求走完剩下的分量。** `KernelFsOps` 加一个可选成员 `lookup_many(fs, dir, names[], n, out[])`：从 `dir` 依次查最多 `n` 个分量，返回每个的 stat 和（目录的）节点，在第一个不存在、不是目录、或是链接的分量处停。`kernel_path_resolve` 在 dcache 连续未命中时，把剩下的分量一次交给它。`hostfs` 在 `caps.remote` 时用一个请求实现它，在本地宿主上就是循环调用 lookup（不实现也行）。同样，`revalidate_many` 把一条路径上连续的 REVALIDATE 命中一次复核。所以：

| 操作（`/a/b/c/d` 的 stat） | 今天 | 之后，冷 | 之后，热（TRUST） | 之后，热（REVALIDATE） |
| --- | --- | --- | --- | --- |
| IPC 次数 | 4（每个前缀一个 `ROOTFS_STAT`） | 1（`lookup_many`）+ 1（最后一个分量永远问文件系统） | 1 | 2 |

**缓存策略和 Linux 一样由 `core` 定**（第 5 节）：实例自己的根（默认只读或 `ELFRUN_WRITABLE_ROOT`）是 TRUST，`--home` 是 REVALIDATE。

**列目录。** `read_entries` 每次一个请求，launcher 回一批（64 KiB，比本地的 8 KiB 大，摊薄往返）；`seek_entries(0)` 重新读，`rewinddir` 看到最新的内容。临时文件不要了。

**并发。** 今天 `proxy_fs_ops` 没有 `concurrent`，每个文件系统调用都独占进程的表。客户端给每个线程一个请求槽（或带请求号的单通道），`hostfs` 就能是 `concurrent`。

**其余原语照搬。** `blob_get`/`blob_set` 让 macOS 有了 `chown`；`unnamed_create` 让它有了 `O_TMPFILE`；句柄上的锁走实例锁表（第 4 节）。

## 4. 锁、映射、`O_TMPFILE` 都是 `core` 的策略

### 4.1 文件锁：实例锁表，Linux 的宿主锁作为挂载选项保留

`kernel_hostfs_file_ops` 有 `lock_description`（今天 Windows 的做法，`host/win32/host_file.c:601`），没有 `flock`/`lock`：`sys_file.c:1323` 的 `lock_in_instance` 先接手，所有宿主上锁都在实例锁表里，Linux 的语义（POSIX 锁属进程、OFD 和 flock 属描述，`file_lock.h:7`）一份代码。

Linux 的宿主内核锁不作为默认，理由：

- **一致**：今天 macOS 的锁只在本进程有效（真实的缺陷），Windows 用实例表，Linux 用宿主内核；默认统一之后三处同一个行为，`tests/linux` 的锁测试就是三处的测试。
- **性能**：实例表是共享内存里一个锁字加一次表扫描，没有系统调用；宿主锁每次一个 `fcntl`。等待都走 `KernelWakePoint`。
- **语义**：宿主的 POSIX 锁属于宿主进程，guest 的 `CLONE_FILES`、vfork 子进程与宿主进程不一一对应（`guest_fd_lock_owner`），宿主锁在这些地方本来就不准。

保留 `locks=host`（Linux 的挂载选项，`ELFRUN_ROOT_LOCKS=host`、`--mount ...:hostlocks` 之类，名字待定）：挂载的文件改为今天的宿主锁，给要和宿主进程互相看见锁的场合（宿主和 guest 同时开一个 SQLite 库）。只有 Linux 宿主的锁就是 Linux 语义，所以只在 Linux 提供。是否把它留作默认见第 9 节第 1 问。

没有实例的 worker（Windows ARM64，`worker/win32_aarch64.c:330`；macOS 不带 `--instance` 时）拿不到实例锁表。今天 Windows 在那里用每个文件一个命名 section（`file_locks.c`），让同一台机器上的几个 worker 互相看见锁；macOS 退到进程内的表。统一的做法是把这种跨进程的锁表也做成 `core` 的策略（`KernelInstanceLocks` 放进一块按文件身份命名的宿主共享内存，宿主只给"按名字开一块共享内存"的原语），在那之前 `file_locks.c` 保留，只给没有实例的 Windows worker 用（第 9 节第 7 问）。

### 4.2 映射：`core` 选映射源，宿主只映射

今天三个 worker 各有一份"mmap 一个打开的文件时映射什么"：`worker/linux_x86_64.c:320` `map_open_file`、`host/win32/image.c:419` `windows_image_map_shared` 和 `361` `map_file`、`host/darwin/darwin_guest.c:1664` 和 `1695`。它们做的是同一件事：memfd、tmpfs 的内存对象、FUSE passthrough 的后备文件、宿主文件；访问模式检查；对象键（`KERNEL_OBJECT_HOST_FILE`）。合成一个 `kernel_file_map_source(file, args, &source)`（`core/mm/`），宿主只剩 `MmHost.map`。

私有映射的语义在 `core`：`MmSource` 带宿主句柄时，宿主做写时复制映射。

- Linux、macOS：`MAP_PRIVATE` 的描述符。macOS 默认模式的 `map_guest_backing` 改为经 `MmSpace`（检查点模式已经是，`darwin_guest.c:1664`）。
- Windows：文件 section 的 `FILE_MAP_COPY` 视图，不再整个文件读进内存。视图要求地址和文件偏移模 64 KiB 同余：非固定地址的映射由 `mm_place` 按偏移选同余的地址；固定地址且不同余时，只拷映射的那一段（不是整个文件）。限制见第 9 节（被映射的文件不能截短）。

### 4.3 `O_TMPFILE`

见 2.4。`I_LINKABLE`、链接计数减掉暂存名、`/proc/self/fd` 显示 `" (deleted)"`、最后一个引用时 `unnamed_release`，都在 `hostfs` 里一份。

## 5. 一个挂载表构建器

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
    struct { char path[64]; KernelHostDirSource dir; unsigned flags; int cache; int host_locks; } mounts[8];
    struct { char path[64]; KernelFileMount file; } files[2];  // Windows 交给 worker 的解释器、替换程序
    enum { TMP_AUTO, TMP_ROOT, TMP_TMPFS, TMP_HOSTDIR } tmp;
    KernelHostDirSource tmp_dir;             // TMP_HOSTDIR
    enum { DEV_FALLBACK_AUTO, DEV_FALLBACK_NONE, DEV_FALLBACK_ROOT, DEV_FALLBACK_HOST } dev_fallback;
    KernelHostDirSource host_dev;            // DEV_FALLBACK_HOST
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
| `/dev` 回退 | 宿主的设备就是 Linux 设备（Linux 宿主）时：宿主 `/dev`；否则根目录的 `dev/`（加实例终端，今天 `darwin_devices_ops` 的做法） |

**各 worker 只翻译选项，名字都不变：**

| 来源 | 选项 | 声明 |
| --- | --- | --- |
| Linux 环境变量 | `ELFRUN_ROOT`、`ELFRUN_ROOT_UPPER`、`ELFRUN_ROOT_CACHE`、`ELFRUN_SNAPSHOT_REMAP` | `root_dir`、`upper_dir`、`root_cache`；remap 照旧给快照 |
| Windows 命令行 | `--rootfs`、`--rootfs-writable`、`--rootfs-upper`、`--mount /GUEST=DIR[:ro\|:immutable]`（`launcher.c:523`）、`--remap` | `ROOT_IMAGE`、`UPPER_TMPFS`/`UPPER_HOSTDIR`、`mounts[]` 或 `root_dir`（`/GUEST` 是 `/` 时） |
| macOS launcher | `--rootfs`、`--home`、`--instance`、`ELFRUN_WRITABLE_ROOT`、`ELFRUN_ROOT_CACHE` | `root_dir`、`mounts[] = {"/root", ...}`、`tmp`（见下）、`root_read_only` |

声明是纯数据（句柄是整数），所以 Windows 的 fork 子进程直接继承这份声明（取代 `WindowsMountsRecord`，`mounts.c:143`），macOS 的 launcher 用一个请求把它交给 worker（取代 `ROOTFS_MOUNTS`）。

**macOS 的 `/tmp` 暂时是 `TMP_HOSTDIR`**：macOS 的 AF_UNIX 绑定只能落在 launcher 的目录里（`darwin_guest.c:665` "only the launcher's directories hold sockets"），`/tmp` 改成 tmpfs 会让 `/tmp/.X11-unix` 之类失效。macOS 的 AF_UNIX 改用 `core/net/unix_socket.c`（14-unix-sockets.md）之后，macOS 也用规则里的 tmpfs，launcher 的 `scratch` 目录删掉。这是唯一一处按 worker 不同的默认值，原因写在声明的注释里。

## 6. 快照

快照里的宿主目录记录（`snapshot.c:899` 写、`1657` 读）是挂载点、种类、identity、能否重新绑定；打开的文件按 guest 路径记录，恢复时按路径重新打开并核对 dev、ino（`snapshot.c:1748`），除非那个挂载被 remap。

| | 之前 | 之后 |
| --- | --- | --- |
| 种类 | Linux、Windows `dir`；macOS `darwin-dir` | 全部 `dir`，`rebind = 1`，identity 是宿主路径（只用于消息） |
| 恢复旧快照 | | `restore_mount` 把 `darwin-dir` 当 `dir` 接受（一张别名表）。旧 macOS 记录的 `rebind = 0`、identity 是 `dev:ino`，按 `dir` 处理会放宽挂载检查；但打开的文件仍逐个按 dev、ino 核对，所以换了目录的恢复仍会失败，除非用户 remap |
| 跨宿主 | Linux ↔ Windows 已可（`--remap`、`ELFRUN_SNAPSHOT_REMAP`） | macOS 也可以；三处同一组选项 |
| 名字 | 快照只有 guest 路径，宿主编码与快照无关 | 不变 |

**目录本身跨宿主。** 名字的编码由宿主卷的能力决定，但每个宿主都解码（2.4），所以一个在 Windows 上写的上层目录拷到 Linux 或 macOS 上名字仍对；在 Linux 上写的原样名字拿到 Windows 上靠"宿主建的名字"规则打开。元数据块跨宿主靠拷贝工具带不带 xattr/EA：`user.vmia.owner` 和 `VMIA.OWNER` 内容相同，名字不同，拷贝工具不转就丢属主和标记文件的类型（标记文件会变成内容是链接目标的普通文件）。这一点只写进文档，不做转换。

## 7. 性能

### 间接在哪里

| 热路径 | 今天 | 之后 | 增加的 |
| --- | --- | --- | --- |
| lookup | `KernelFsOps.lookup` → `dir_fs` → `fstatat` | → `hostfs` → `ops->stat`（`const` 表里的一个间接调用）→ `fstatat` | 一次可预测的间接调用（约 1 ns），对一次 `fstatat`（约 300 ns）不到 1% |
| 名字 | 无（Linux） | 4 字节比较 | 同上量级 |
| stat 的属主 | owner 缓存 | 同一缓存，块里多出类型 | 0 |
| open | 同 lookup | `open` 原语在同一次返回 stat | Linux 0；Windows 少一到三次 `NtCreateFile` |
| read/write | `host_file` 的 `KernelFileOps` | `kernel_hostfs_file_ops` → 句柄原语 | 一次间接调用 |
| getdents | `getdents64` 进批 | 同上，加一遍扫描：以 `.` 开头且是编码前缀的才重写记录 | 每条记录几个 ns |
| 锁 | Linux 一次 `fcntl` | 实例表，无系统调用 | 负 |

函数指针表而不是链接时绑定：同一个 worker 要用两组（macOS launcher 用 POSIX、worker 用 IPC），测试要换上假宿主（下面）；代价是上表的一次间接调用。

### 怎么量

- `tests/perf`（`bench.py`）里文件系统的用例：`io.small-files`（建、stat、开、删）、`io.walk`、`io.walk-mt`（查名字是否在一个进程里串行）、`io.walk-overlay`（根是 overlay）、`io.walk-image`（不可变的根）、`io.read`、`io.write`，以及 `app.git`、`app.compile`、`app.sqlite`。每一步前后在 Linux 上跑这些，`bench.py gate` 对 `baseline/linux-x86_64.json`。
- Windows：这些 `micro()` 用例今天没标 `wine=True`（`workloads.py:65`），第 3 步把 `io.*` 标上，在 wine 下比较前后（只比相对值）。
- macOS 在这里跑不了：用请求计数代替时间。IPC 客户端数每个原语的请求，`tests/core/test_hostfs.c` 在 Linux 上用 IPC 原语跑 `io.walk` 同样的树，断言冷走一遍和热走一遍的请求数（第 3 节的表），这个数不许变大。
- `tests/core/test_dcache.c` 的命中统计、`kernel_owner_cache_stats` 的读块次数，各平台的原语都要在测试里跑一遍。

## 8. 迁移步骤

每一步结束时：Linux 跑 `tests/linux/run.sh`、`tests/core/run.sh`；Windows 在 wine 下跑 `runtime/tools/wine_smoke.sh`、`runtime/tools/wine_share.sh` 和 `tests/windows/run.sh`；macOS 用 `runtime/tools/check_build.sh` 的 B、G（zig 加 `tools/macos-sdk-stubs`）编译、链接通过。

1. **`core/fs/hostfs.c`、`hostfs_file.c` 和 POSIX 原语。** 新增 `KernelHostDirOps`、`KernelHostStat`、能力位；`host/posix/hostdir.c`（取自 `dir_fs.c` 和 `host_file.c` 的属主部分，Linux 上 stat 改用 `statx` 报 btime）；`core/fs/namecodec.c` 加 `kernel_name_policy`；owner 记录第 2 版；`tests/core/test_hostfs.c` 用一组内存里的假原语，按能力位分别扮演大小写敏感、不敏感、规范化不敏感、没有块、没有原生链接的宿主，Windows 和 macOS 的语义在 Linux 上就能测。Linux worker 的根、上层和 `/dev` 改用 `hostfs`；macOS launcher 的 `rootfs.c` 把 `dir_fs_ops` 换成 `hostfs` 的 `KernelFsOps`（协议不变）；macOS x86-64 worker 机械替换。这一步 Linux 的锁仍走宿主（`kernel_hostfs_file_ops` 暂时带 `flock`/`lock`），行为不变。删除：`host/posix/dir_fs.{h,c}`，`host_file.c` 的属主部分，`tests/core/test_dir_fs.c` 并入新测试。
2. **映射源和锁。** `kernel_file_map_source` 取代 Linux 的 `map_open_file`；锁改为实例锁表，`locks=host` 选项保留宿主锁。`tests/linux` 加宿主目录上的锁和 `O_TMPFILE` 用例（`tests/linux/tmpfile.c` 已有，扩到宿主目录）。删除：`host_file.c` 的 `file_flock`、`file_lock` 的默认路径。
3. **Windows。** `host/win32/hostdir.c`（取自 `dir_fs.c`、`nt.c` 的打开、改名、链接、属性、EA 部分）；Windows 有了链接、FIFO、socket（标记文件）、TRUST/REVALIDATE 策略、目录替换的暂存法、非 POSIX unlink 的暂存法；私有文件映射改为写时复制视图；`kernel_file_map_source` 取代 `windows_image_map_shared` 的选源部分；`io.*` 加 `wine=True`。删除：`host/win32/dir_fs.{h,c}`，`nt_host_name`、`nt_encode_name`、`nt_decode_name`（规则在 `core`），`host_file.c` 的目录列表；`file_locks.{h,c}` 只剩没有实例时的用途。
4. **macOS。** `host/posix/hostdir_ipc.c`（客户端）、launcher 服务端（`rootfs_ipc.c` 改为分发原语）、`KernelFsOps.lookup_many`/`revalidate_many` 和解析器的批处理；IPC 原语在 `tests/core` 里用 `socketpair` 跑全部 hostfs 测试和请求计数。删除：`host/darwin/proxy_fs.{h,c}`、`darwin_file.c` 的目录部分和 `darwin_proxy_file`、`rootfs.c` 的 `answer`/`open_entry`/`list_entries`/`rootfs_check_node`、`RootfsQuery` 里的文件系统请求，`darwin_guest.c` 的 `map_guest_backing` 改走 `MmSpace`。
5. **挂载表构建器。** `core/fs/mount_plan.c`；三个 worker 只翻译选项。删除：`linux_x86_64.c` 的 `mount_file_systems`/`root_cache_policy`、`host/win32/mounts.c` 的大部分（留选项翻译）、`WindowsMountsRecord`、`darwin_guest.c` 的 `mount_file_systems`、`proxy_fs_mount`（第 4 步已删）、launcher 的 `ROOTFS_MOUNTS`。macOS 得到 `/etc` 身份文件。快照的 `darwin-dir` 别名在这一步加上。
6. **macOS 的 AF_UNIX 进 `core` 之后**（14-unix-sockets.md）：macOS 的 `/tmp` 改用规则里的 tmpfs，删除 launcher 的 `scratch`。

要改的旧文档：

- `refactor/03-files.md` 的"macOS 的实现""Windows 的实现""挂载表的初始内容"三节（350–398）：文件名（`macos/proxy_fs.c`、`windows/image_fs.c`）、"Windows 没有目录句柄"、挂载表都已不对；改为指向本文。
- `refactor/12-fuse.md` 第 13、292、350、510、603 行：说 macOS 没有 `KernelInstanceShared`，现在有了（`host/darwin/instance_shared.c:250` 接上它，`core/instance/instance_local.c:87` 给了 `fuse`）；macOS 上 FUSE 能做到哪一步要重新确认后改写。
- `refactor/18-path-resolution.md:37`："macOS 的 worker 用 `host/posix/dir_fs.c`，同一套代码和策略"不对（macOS worker 用 `proxy_fs`，没有 lookup、策略 NONE）；第 1 节"实现了 `lookup` 的"一行、第 3 节的策略表（Windows 的 host 目录默认 NONE）随本文的步骤更新。
- `host/posix/dir_fs.h`、`host/win32/dir_fs.h`、`host/darwin/rootfs.h`、`core/host_unnamed.h`、`core/fd/owner.h` 的头注释随代码删改。

## 9. 风险和要请项目负责人定的事

风险：

- **Windows 打开的目录句柄挡住改名**（`pins_ancestors`，今天 Windows 不开 dcache 的原因，`dir_fs.h:28`）。dcache 持有的目录节点会让宿主（和 guest 自己）改不了上面的目录名。打算：`pins_ancestors` 的挂载里 dcache 只存条目不存节点（`kernel_dcache_set_node` 已支持没有节点的条目），代价是走路径时重新开目录；要在真的 Windows 上量。
- **Windows 写时复制视图挡住截短**：有视图的文件 `SetEndOfFile` 失败（`ERROR_USER_MAPPED_FILE`），Linux 允许。共享映射今天已有这个问题；私有映射改成视图后，"映射一个文件、另一个进程截短它"会从成功变成失败。缓解：只对映射时不可写的私有映射（库、字体、locale，主要场景）用视图，其余拷映射的那一段。
- **大小写不敏感卷上全小写名字的放行**（2.4）：`foo` 能打开宿主的 `FOO`；`ext4` 的 casefold 目录、Windows 按目录开启的大小写敏感（WSL 目录）能力位按卷给不出来，要按目录问一次宿主。
- **macOS 名字变成编码**：今天 macOS 原样存名字。按本文规则，大写和非 ASCII 的新名字在宿主上变成 `.vx~...`，Finder 里难看；已有的原样名字仍能按"宿主建的名字"规则打开。
- **IPC 批处理改到了解析器**：`lookup_many`/`revalidate_many` 是 `core/fd/files.c` 解析循环的改动，影响所有文件系统的代码路径（只有 `remote` 的才用）；只能在 Linux 上用 IPC 原语测。
- **标记文件对宿主工具可见**：Windows 上的 guest 链接在资源管理器里是一个小文件；宿主程序改了它（或拷贝时丢了 EA）就变回普通文件。
- **快照别名放宽了旧 macOS 记录的挂载检查**（第 6 节）。

要定的事：

1. Linux 宿主目录的锁默认用实例表（本文）还是保留宿主内核锁为默认？前者三处一致、更快，后者让宿主进程和 guest 互相看见锁（SQLite、`flock(1)` 脚本）。`locks=host` 选项的名字也要定。
2. macOS 用不用和 Windows 相同的名字规则（大写、非 ASCII 编码，正确但宿主上难看），还是给 macOS 一个 `names=raw` 的挂载选项（接受大小写和规范化冲突）？默认取哪一个？
3. Windows 要不要读写 WSL 的元数据（`$LXUID`/`$LXGID`/`$LXMOD` EA、`IO_REPARSE_TAG_LX_SYMLINK`）以便和 WSL 共用目录，还是只用自己的 `VMIA.OWNER` 和标记文件？
4. Windows 上有开发者模式时，要不要用原生符号链接（`native_symlink = 1`）代替标记文件？宿主工具能看懂，但能力随机器设置变化，同一个目录在两台机器上会有两种链接。
5. `/dev` 回退：Linux 默认仍回退到宿主 `/dev`（`/dev/dri`、`/dev/kvm` 等），还是改为根目录的 `dev/`、宿主 `/dev` 只在显式选项下？
6. 宿主建的 Windows 链接、junction：继续当普通项（今天），还是给只读的 `readlink`？
7. 没有实例的 worker（Windows ARM64、不带 `--instance` 的 macOS）上的锁：把 `file_locks.c` 的跨进程锁表做成 `core` 的策略推广到三处，还是只要求这些 worker 有实例？
8. 文档编号：`refactor/` 里已有 `28-sysv-ipc.md`，本文按要求叫 `28-host-files.md`，是否改号。
