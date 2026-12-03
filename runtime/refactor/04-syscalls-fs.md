# 阶段 4：收回文件类操作

目的：路径解析、标志校验、`stat` 编码、`fcntl` 语义等只在 `core/` 实现一次。平台只提供"按目录句柄加相对路径访问宿主文件"的原语，以及每种宿主文件的 `KernelFileOps` 表。

前置：阶段 2 完成。与阶段 3 没有依赖，可以并行。行号是阶段 1 之前的，按函数名定位。下文 "mac" 指 `macos/darwin_guest.c`，"win" 指 `windows/worker.c`。

本阶段分四步，顺序固定：4a 给宿主文件补 `ops` 表 → 4b 收回按 fd 的操作 → 4c 定义 `HostFs` 并收回按路径的操作 → 4d 管道和 memfd。

## 现状

### 操作的分发

`core/linux.c` 对文件类 syscall 已经做的归一化：

- 旧式调用转成 `*at` 形式（`open` → `openat(AT_FDCWD, ...)`，`mkdir`、`unlink`、`rmdir`、`rename`、`link`、`symlink`、`readlink`、`access`、`stat`、`lstat` 同理）。
- `open` 的标志转成规范的 `KOPEN_*`（`types.h:66-100`）。
- `fcntl` 的 `F_DUPFD`、`F_GETFD`、`F_SETFD` 在 `core/` 里处理，`F_GETFL`、`F_SETFL` 的标志做架构转换（`fcntl_guest`，`linux.c:580-610`）。
- `read`、`write`、`readv`、`writev`：长度截断、guest 内存校验、取文件引用（`read_write`，501-515；`io_vectors`，532-562）。
- `pread`、`pwrite`：偏移和长度校验（`pread_pwrite`，517-530），**只传 fd 号，没有取文件引用**。
- `close`、`dup`、`dup2`、`dup3` 完全在 `core/fd_table.c`。

其余一律以原始参数转给平台：

| 操作 | mac 处理函数 | win 处理函数 | ARM64 |
| --- | --- | --- | --- |
| `OPENAT` | `open_guest` 629-680 | 1121-1137 | 无 |
| `ACCESSAT` | `access_guest_path` 1010-1029 | 1121-1151 | 无 |
| `STATAT` | `stat_guest_path` 769-786 | `file_status` 934 → `fill_kernel_stat_path` 895-932 | 无 |
| `STATX` | `statx_guest` 788-834 | `file_statx` 948-963 | 无 |
| `FSTAT` | `stat_guest_fd` 738-749 | `fill_kernel_stat_fd` 864-893 | 无 |
| `STATFS` | `statfs_guest_path` 868-892 | 1227-1244 | 无 |
| `FSTATFS` | `statfs_guest_fd` 894-911 | 1245-1259 | 无 |
| `READLINKAT` | `readlink_guest` 1065-1109 | 1186-1199 | 无 |
| `MKDIRAT` | `mutate_guest(ROOTFS_MKDIR)` 448-462 | 1152-1160 | 无 |
| `MKNODAT` | 2514-2519，只支持 FIFO | **无** | 无 |
| `UNLINKAT` | 2520-2522 | 1161-1169 | 无 |
| `RENAMEAT` | 2523-2525 | 1170-1177 | 无 |
| `LINKAT` | 2526-2528 | **无** | 无 |
| `SYMLINKAT` | 2529-2530 | 1178-1185 | 无 |
| `FCHMODAT` | 2533 | **无** | 无 |
| `FCHMOD` | `chmod_guest_fd` 935-945 | **无** | 无 |
| `UTIMENSAT` | `set_guest_times` 958-1008 | **无** | 无 |
| `CHDIR`、`FCHDIR` | `chdir_guest` 1031-1051 | `CHDIR` 1207-1224；`FCHDIR` **无** | 无 |
| `GETCWD` | `getcwd_guest` 1053 | 1343-1350 | 无 |
| `GETDENTS` | `getdents_guest` 1120-1160 | 1284-1298 | 无 |
| `PREAD`、`PWRITE` | `pread_pwrite_guest` 913-933 | 1260-1275 | 无 |
| `LSEEK` | 2554-2566 | 1299-1305 | 无 |
| `FCNTL` | `fcntl_guest` 1314-1362 | 1306-1325 | 419-423 |
| `IOCTL` | `guest_ioctl` 1599-1706 | 1326-1337 | 424-430 |
| `FTRUNCATE` | 2621-2642 | 1200-1206 | 无 |
| `FALLOCATE` | 2583-2620 | **无** | 无 |
| `FSYNC` | 2536-2541 | 1276，直接返回 0 | 无 |
| `FLOCK` | 2643-2649 | 1280，直接返回 0 | 无 |
| `UMASK` | 2507-2511 | **无** | 无 |
| `MEMFD_CREATE` | `memfd_create_guest` 1284 | **无** | 无 |
| `PIPE` | `pipe_guest` 1364 | `guest_pipe` 1028 | 390-398 |
| `rw`、`readv`、`writev` 回调 | `rw` 311-342、`io_vectors` 344-375 | `stream_io` 418-427、455-472、445-453 | 322-358 |

### 几乎逐行重复的代码（mac / win）

| 逻辑 | 位置 |
| --- | --- |
| `statx` 的标志检查 | 789 / 950 |
| `stat` 结果的编码和拷贝到 guest | mac 7 处 / win 4 处 |
| `fstatfs` 走 `ops` | 897 / 1248 |
| `pread`、`pwrite` 走 `ops` | 916 / 1263 |
| `getdents` | 1124 / 1287 |
| `lseek` | 2558 / 1302 |
| `ftruncate` | 2624 / 1203 |
| `F_GETFL`、`F_SETFL` | 1344 / `win_hal.c:143` |
| 虚拟文件的 `readlink` | 1088 / 1186 |
| 文件锁命令列表 | 1319 / 1308 |
| 对内核对象的向量读写循环 | 345 / `win_hal.c:127` / ARM64 336 |
| 路径规范化 | 621 / 851 |
| 先查虚拟挂载再打开 | 637 / 1127 |
| 虚拟挂载的 `access` | 1016 / 1138 |
| `getcwd` | 1053 / 1343 |
| `pipe` 结果拷贝 | 1386 / 1033 / ARM64 396 |

### 宿主文件访问的现有接口

**macOS：rootfs 代理**（`macos/rootfs.h`）。worker 在沙箱里，不能直接打开文件，所有路径访问都是对 launcher 进程的一次 IPC：

```c
int rootfs_at(int channel, RootfsQuery query, RootfsHandle start, const char *path,
              RootfsHandle second, const char *other, int darwin_flags, mode_t mode,
              RootfsReply *reply, int *file);          // rootfs.h:109
```

- 请求种类（`rootfs.h:8-13`）：`OPEN`、`STAT`、`LSTAT`、`CWD`、`LIST`、`DESCRIBE`、`MKDIR`、`MKFIFO`、`UNLINK`、`RMDIR`、`RENAME`、`LINK`、`SYMLINK`、`READLINK`、`CHMOD`、`CHMOD_FD`、`TIMES`、`SOCKET_BIND`、`SOCKET_CONNECT`、`SOCKET_UNLINK`、`SOCKET_NAME`、`DEV_NULL`、`DEV_URANDOM`。
- `RootfsHandle{fd, mount}` 是目录句柄；`ROOTFS_ROOT` 表示根。路径相对句柄解析，符号链接在代理一侧解析（`rootfs.c:369-425`）。
- `RootfsReply{error, mount, writable, directory; stat | path}`，`stat` 是 Darwin 的 `struct stat`。
- 挂载有三个：ROOT、HOME、TMP。只读挂载返回 `EROFS`。
- `LIST` 返回一个快照 fd，内容是 `dirent64` 记录。
- `DESCRIBE` 把一个句柄转成 guest 路径字符串。

**Windows：两个来源。**

- 只读 rootfs 镜像（`windows/rootfs.h`）：内存映射的打包文件，二分查找，目录是合成的。`windows_rootfs_lookup`、`open`、`read`、`pread`、`seek`、`getdents`。
- 可写的宿主挂载（`windows/host_dir.h`），由环境变量 `ELFRUN_MOUNT` 配置：

```c
int64_t windows_host_mount_open(WindowsHostMount *m, GuestFdTable *files, const char *abs,
                                int dir_required, uint64_t kflags, uint32_t mode);   // 自己安装 guest fd
int64_t windows_host_mount_stat(WindowsHostMount *m, const char *abs, KernelStat *out);
int64_t windows_host_mount_mkdir(WindowsHostMount *m, const char *abs);
int64_t windows_host_mount_unlink(WindowsHostMount *m, const char *abs, int rmdir);
```

  路径是绝对的 guest 路径，前缀不匹配时返回 `KERNEL_VFS_PASSTHROUGH`。没有 `rename`、`link`、`symlink`、`readlink`、`chmod`、`utimens`、`getdents`。

**两边的差别。**

| 项目 | macOS | Windows |
| --- | --- | --- |
| 路径基准 | 目录句柄加相对路径 | 绝对路径字符串，按字面解析 |
| cwd | 目录句柄，目录被重命名后仍有效 | 字符串 |
| 相对于真实目录 fd 的路径 | 支持 | 返回 `EBADF`（`worker.c:856`、`904`） |
| 返回的文件 | 宿主 fd | 自己装进 FD 表 |
| `stat` 结果 | Darwin `struct stat` | `KernelStat` |
| 每次调用的代价 | 一次 IPC 往返 | 进程内调用 |
| 虚拟挂载的启用项 | `darwin_guest.c:227`：没有 tmpfs 和 `/etc` 回退 | `worker.c:1783`：有 tmpfs 和 `/etc` 回退 |

### `kind` 分支和已有的 `ops` 表

已有 `KernelFileOps` 表的对象：

| 表 | 位置 |
| --- | --- |
| `blob_ops`、`vdir_ops`、`dev_ops`、`tmp_ops` | `core/vfs.c:187`、`299`、`401`、`726` |
| `eventfd_ops`、`timerfd_ops`、`epoll_ops` | `core/epoll.c:100`、`222`、`353` |
| `pipe_ops`、`pair_ops` | `core/pipe.c:245`、`384` |
| `signalfd_ops` | `core/signal.c:284` |
| `netlink_ops` | `core/netlink.c:423` |
| `host_dir_file_ops` | `windows/host_dir.c:311`，没有 `getdents` |

**没有 `ops` 表、靠 `kind` 分支处理的对象：** `GUEST_FILE_NATIVE`、`STREAM`、`DIRECTORY`、`PTY_MASTER`、`PTY_SLAVE`、`EVENT`、`ROOTFS`、`SOCKET`。

`KernelFileOps`（`core/fd_table.h:23-49`）现在没有这些槽位：`fsync`、文件锁、`fallocate`、`fchmod`、`futimens`、"描述路径"、"取可映射的宿主句柄"。

平台代码里按 `kind` 分支的位置：

- mac：187、301、312、321、325、337、345、362、364、404、413、602、610、741、796、897、908、916、921、923、939、985、998、1039、1083、1124、1131、1321、1325、1344、1360、1602、1662、1683、1846、2539、2558、2562、2591、2624；另有 `macos/fd_events.c:64`、`199-213`、`333` 和 `macos/unix_message.c:56-61`。
- win：419-424、446-450、456-469、869-881、1105-1117、1203、1248、1263-1274、1291、1302、1318-1323、1329、1066、752；另有 `windows/rootfs.c:130`、`windows/fd_events.c:39`、`64`、`93`、`windows/win_hal.c:144`、`152`。
- ARM64：323-325、421、427。

## 4a 给所有文件对象补齐 `ops` 表

**做什么。**

1. 扩展 `KernelFileOps`，新增槽位：

```c
int (*fsync)(void *obj, int data_only);
int (*flock)(void *obj, int operation, const KernelBlockHooks *hooks);
int (*setlk)(void *obj, int cmd, KernelFlock *lock, const KernelBlockHooks *hooks);   // F_GETLK/SETLK/SETLKW 及 OFD 版本
int (*fallocate)(void *obj, int mode, int64_t offset, int64_t length);
int (*chmod)(void *obj, uint32_t mode);
int (*utimens)(void *obj, const KernelTimespec times[2]);
int (*describe)(void *obj, char *out, size_t cap);          // guest 可见的路径，供 /proc/self/fd/N 和 getcwd
int (*host_mapping)(void *obj, HostMapSource *out);         // 阶段 3e 的 mem_map_file 使用
```

2. 把 socket 专用的槽位（`shutdown`、`sendto`、`recvfrom`、`bind`、`getsockname`、`listen`、`connect`、`accept`）移到单独的 `KernelSocketOps`，`KernelFileOps` 里放一个可为空的指针 `const KernelSocketOps *socket`。`netlink_ops` 和 `pair_ops` 相应调整。
3. 给没有 `ops` 的对象各写一张表，函数体取自现有的 `kind` 分支：

| 对象 | 新表所在文件 | 函数体来源 |
| --- | --- | --- |
| mac 普通文件（`NATIVE`） | 新文件 `macos/host_file.c` | `rw` 311-342 的宿主文件分支、`pread_pwrite_guest`、2554-2566、2621-2642、2583-2620、2536-2541、2643-2649、`chmod_guest_fd`、`set_guest_times` 的 fd 分支、`fcntl_guest` 的锁分支 |
| mac 流（`STREAM`：宿主管道、FIFO、继承的标准流） | 同上 | `rw` 的流分支、`stream_transfer` 283 |
| mac 目录（`DIRECTORY`） | 同上 | `getdents_guest` 1120-1160、`GuestVfsFile` 的 `listing` 快照 |
| mac PTY 主从端 | 新文件 `macos/host_pty.c` | `guest_ioctl` 1599-1706 的终端分支、534-599 的打开逻辑 |
| mac kqueue 事件对象（`EVENT`） | `macos/fd_events.c` | 该文件现有的读写函数 |
| win 继承的标准流（`NativeStream`） | `windows/worker.c` 或新文件 | `native_stream_io`、`staged_stream_io` 385-416、`stream_set_flags` 1013-1026 |
| win rootfs 镜像文件（`ROOTFS`） | `windows/rootfs.c` | 该文件的 `read`、`pread`、`seek`、`getdents` |
| win 宿主挂载的目录 | `windows/host_dir.c` | 给 `host_dir_file_ops` 补 `getdents` |
| socket | `core/socket.c` | 现有函数，包装成 `KernelFileOps` 加 `KernelSocketOps` |

4. 每张表里读写函数的缓冲区是**宿主内存**。guest 内存的校验和分块拷贝由 `core/` 负责（`core/file_io.c:8-69` 已有分块，上限 64 KiB）。

**不改行为。** `operation()` 里的 `case` 这一步还在，只是函数体改为调用新表里的函数。

**完成标准。** 每个 `GuestFileKind` 的对象都有非空的 `ops`；`KernelFileOps` 里没有 socket 槽位。

## 4b 收回按 fd 的操作

**涉及的操作。** `FSTAT`、`FSTATFS`、`PREAD`、`PWRITE`、`LSEEK`、`FCNTL`、`IOCTL`、`GETDENTS`、`FTRUNCATE`、`FALLOCATE`、`FSYNC`、`FLOCK`、`FCHMOD`，以及 `GuestHost` 的 `rw`、`readv`、`writev`。

**做什么。** 新增 `core/sys_file.c`。每个函数：取文件引用（`guest_fd_acquire`）→ 检查 `O_PATH` → 调用对应的 `ops` 槽位，槽位为空时返回该操作在 Linux 上对这类对象的 errno → 释放引用。

| 函数 | 语义要点 | 槽位为空时 |
| --- | --- | --- |
| `sys_read`、`sys_write`、`sys_readv`、`sys_writev` | 现有 `read_write`、`io_vectors` 的逻辑，改为直接调用 `ops->read`、`ops->write`，经 `file_io.c` 分块。阻塞时通过 `KernelBlockHooks` 释放锁。**向量读写也要传 hooks**（mac 现在在 350 行传的是空指针，阻塞期间一直持有进程锁） | `EINVAL` |
| `sys_pread64`、`sys_pwrite64` | **补上取文件引用** | `ESPIPE` |
| `sys_lseek` | `whence` 校验；`SEEK_DATA`、`SEEK_HOLE` 继续返回 `EINVAL` | `ESPIPE` |
| `sys_fstat`、`sys_newfstatat` 的 `AT_EMPTY_PATH` 分支 | 调用 `ops->stat` 得到 `KernelStat`，**按 guest 架构编码**（现在 mac 一律编码成 aarch64 布局，win 一律 x86-64 布局） | 不应为空 |
| `sys_fstatfs` | 同上，`KernelStatfs` | 返回一个固定的默认值 |
| `sys_getdents64` | 调用 `ops->getdents` | `ENOTDIR` |
| `sys_ftruncate` | 长度校验；memfd 封印检查留在该对象的 `ftruncate` 实现里 | `EINVAL` |
| `sys_fallocate` | 模式校验 | `EOPNOTSUPP` |
| `sys_fsync`、`sys_fdatasync` | | 返回 0 |
| `sys_flock` | 操作码校验 | 返回 0 |
| `sys_fchmod` | | `EPERM`（待确认应取的值） |
| `sys_fcntl` | 在现有 `fcntl_guest` 的基础上，把锁命令（`F_GETLK` 等及 OFD 版本）的 `struct flock` 解码放进 `core/`，调用 `ops->setlk`；`F_ADD_SEALS`、`F_GET_SEALS` 调用对象上的封印槽位（4d 定义） | 锁：返回 0（Windows 现在的行为）；其他未知命令 `EINVAL` |
| `sys_ioctl` | `FIONBIO`、`FIONREAD`、`FIOCLEX`、`FIONCLEX` 在 `core/` 里处理；其余请求号原样交给 `ops->ioctl`，参数的 guest 内存拷贝按请求号的方向和长度在 `core/` 完成（终端类请求的表取自 `guest_ioctl` 1599-1706） | `ENOTTY` |

改完后：

- 删除 `GuestHost` 的 `rw`、`readv`、`writev` 字段和三个平台的实现。
- 删除上表对应的 13 个枚举项及 `case`。
- 删除 `win_hal.c` 里的 `windows_kernel_fd_rw`、`windows_kernel_fd_iov`、`windows_kernel_fd_fcntl`、`windows_kernel_fd_ioctl`。

**这一步自然消除的缺陷。**

- mac 上对内核对象（`GUEST_FILE_KERNEL`）执行 `ftruncate`、`fallocate`、`flock`、`FIONREAD`、`FIONBIO` 时，实际操作的是宿主的 0 号 fd（1690-1705、1817、2599-2644）。走 `ops` 之后不存在"把句柄当宿主 fd"的路径。
- Windows 的 `FIONBIO` 会清掉 `O_APPEND`（`win_hal.c:153`）。
- `stat` 的结构体布局取决于平台而不是 guest 架构。

**完成标准。** `grep -n 'GUEST_FILE_' macos/darwin_guest.c windows/worker.c windows/aarch64_worker.c` 只剩创建资源时给 `kind` 赋值的地方；`fd_events.c` 和 `unix_message.c` 里的 `kind` 判断改为比较 `ops` 指针或调用 `ops` 上的查询。

**验证用例。** `fixtures/fd_table.c`、`fd_events.c`；`rootfs.*`；`python.*`、`node.*`；`cli.*`（`vim`、`tmux` 覆盖终端 ioctl）；gVisor 的 `read`、`write`、`pread64`、`pwrite64`、`lseek`、`fcntl`、`ioctl`、`getdents`、`stat`、`flock`、`fallocate`、`ftruncate`、`fsync`。

## 4c 定义 `HostFs`，收回按路径的操作

**涉及的操作。** `OPENAT`、`ACCESSAT`、`STATAT`、`STATX`、`STATFS`、`READLINKAT`、`MKDIRAT`、`MKNODAT`、`UNLINKAT`、`RENAMEAT`、`LINKAT`、`SYMLINKAT`、`FCHMODAT`、`UTIMENSAT`、`CHDIR`、`FCHDIR`、`GETCWD`、`UMASK`。

### 接口

新增 `core/host_fs.h`。粒度与 macOS 代理的请求一一对应，保证一次 syscall 仍然只有一次 IPC：

```c
// 宿主文件系统里的一个目录位置。内容由平台解释。
typedef struct HostDir { uintptr_t handle; uint32_t mount; } HostDir;

typedef struct HostFs {
    HostDir root;

    // 打开文件。成功时 *out 是带 ops 的资源，尚未装入 FD 表。mode 已经应用过 umask。
    int64_t (*open)(HostDir dir, const char *path, uint64_t kflags, uint32_t mode, GuestFdResource *out);
    int64_t (*stat)(HostDir dir, const char *path, int nofollow, KernelStat *out);
    int64_t (*statfs)(HostDir dir, const char *path, KernelStatfs *out);
    int64_t (*readlink)(HostDir dir, const char *path, char *out, size_t cap);
    int64_t (*mkdir)(HostDir dir, const char *path, uint32_t mode);
    int64_t (*mkfifo)(HostDir dir, const char *path, uint32_t mode);
    int64_t (*unlink)(HostDir dir, const char *path, int remove_dir);
    int64_t (*rename)(HostDir from, const char *from_path, HostDir to, const char *to_path, unsigned flags);
    int64_t (*link)(HostDir from, const char *from_path, HostDir to, const char *to_path, int follow);
    int64_t (*symlink)(const char *target, HostDir dir, const char *path);
    int64_t (*chmod)(HostDir dir, const char *path, uint32_t mode, int nofollow);
    int64_t (*utimens)(HostDir dir, const char *path, const KernelTimespec times[2], int nofollow);

    // 把目录位置转成 guest 可见的绝对路径。getcwd 和虚拟挂载判断用。
    int64_t (*describe)(HostDir dir, char *out, size_t cap);
    // 从一个已打开的目录文件得到目录位置。openat 的 dirfd 和 fchdir 用。
    int64_t (*dir_of)(const GuestFdResource *file, HostDir *out);
    // 释放 dir_of 或 chdir 得到的目录位置。
    void (*dir_release)(HostDir dir);
} HostFs;
```

`KernelProcess` 增加 `const HostFs *fs;`、`HostDir cwd;`，`umask` 已在阶段 2 加入。

### `core/` 一侧

新增 `core/sys_path.c`。所有按路径的 syscall 共用一个解析函数：

```c
// 把 (dirfd, guest 路径地址, AT_* 标志) 解析成下列三种结果之一：
//   虚拟挂载里的绝对路径；宿主文件系统里的 (HostDir, 相对路径)；错误。
int64_t kernel_path_resolve(KernelTask *task, int dirfd, uint64_t path_address, unsigned at_flags,
                            KernelPath *out);
```

它负责的事情，现在分散在 mac 的 `guest_path`（394-417）、`resolve_abs_guest_path`（621）和 win 的 `path_argument_norm`（851）里：

1. 从 guest 内存拷贝路径，长度上限 `KERNEL_VFS_PATH_MAX`，空路径和 `AT_EMPTY_PATH` 的处理。
2. 确定起点：绝对路径用根；`AT_FDCWD` 用 `process->cwd`；其他 `dirfd` 取文件引用，虚拟目录用 `kernel_vfs_dir_path` 得到字符串前缀，宿主目录用 `fs->dir_of`。
3. 判断目标是否落在虚拟挂载里：需要绝对路径时调用 `fs->describe` 取起点的路径，再用 `kernel_vfs_normalize` 拼接。**macOS 上这是一次额外的 IPC**。只有当路径可能进入虚拟挂载时才需要：给 `KernelVfs` 增加一个便宜的前缀检查，起点不在虚拟挂载之下、且相对路径不含 `..` 时可以跳过。现在的 mac 实现在 `open_guest` 里对每次打开都调用一次 `DESCRIBE`（621），所以这不会比现状更差。

每个 syscall 的语义：

| 函数 | `core/` 负责 | 宿主调用 |
| --- | --- | --- |
| `sys_openat` | `O_PATH` 时屏蔽无关标志；标志合法性校验（取自 mac 645 行，Windows 现在没有校验）；`O_CREAT` 时应用 umask；先 `kernel_vfs_try_open`，再设备节点（`/dev/tty`、`/dev/ptmx`、`/dev/pts/N`，mac 534-599，经一个平台提供的 `open_device` 钩子），再 `fs->open`，`ENOENT` 时 `kernel_vfs_try_etc_fallback_open`；装入 FD 表并设置 `O_CLOEXEC`、`O_NONBLOCK` | `open` |
| `sys_faccessat`、`faccessat2` | 模式和标志校验；先虚拟挂载；用 `stat` 的结果和有效 uid 判断读、写、执行位；只读挂载上请求写返回 `EROFS` | `stat` |
| `sys_newfstatat`、`sys_statx` | 标志校验；`AT_EMPTY_PATH`；先虚拟挂载；按 guest 架构编码 | `stat` |
| `sys_statfs` | 先虚拟挂载 | `statfs`，**针对目标路径**（mac 现在用的是 cwd，891 行） |
| `sys_readlinkat` | `/proc/self/exe`、`/proc/self/fd/N`（后者用文件的 `ops->describe`）；先虚拟挂载；结果截断不加终止符 | `readlink` |
| `sys_mkdirat` | 应用 umask；**先 `kernel_vfs_try_mkdir`**（mac 现在不查虚拟挂载） | `mkdir` |
| `sys_mknodat` | 应用 umask；只支持 FIFO，普通文件模式走 `open(O_CREAT|O_EXCL)`（mac 现在返回 `EPERM`），其余返回 `EPERM` | `mkfifo` |
| `sys_unlinkat` | 标志校验；先 `kernel_vfs_try_unlink` | `unlink` |
| `sys_renameat2` | 标志校验；两端都在虚拟挂载时 `kernel_vfs_try_rename`，一端虚拟一端宿主返回 `EXDEV` | `rename` |
| `sys_linkat` | 标志校验 | `link` |
| `sys_symlinkat` | 先 `kernel_vfs_try_symlink` | `symlink` |
| `sys_fchmodat` | | `chmod` |
| `sys_utimensat` | `UTIME_NOW`、`UTIME_OMIT` 解码；路径为空时走文件的 `ops->utimens` | `utimens` |
| `sys_chdir`、`sys_fchdir` | 目标必须是目录；更新 `process->cwd`，释放旧的；虚拟目录作为 cwd 时记录字符串（Windows 现在支持，mac 不支持） | `stat`、`dir_of` |
| `sys_getcwd` | 长度校验，`ERANGE` | `describe` |
| `sys_umask` | 读写 `process->umask` | 无 |

`kernel_vfs_try_*` 和 `KERNEL_VFS_PASSTHROUGH` 从 `core/vfs.h` 的公开接口移到 `core/` 内部头文件，平台不再可见。

### macOS 的实现

新文件 `macos/host_fs.c`，每个函数是对 `rootfs_at` 的一层包装：

| `HostFs` 函数 | 代理请求 | 说明 |
| --- | --- | --- |
| `open` | `ROOTFS_OPEN` | `KOPEN_*` → Darwin `O_*` 的转换取自 `open_guest` 652-659；按 `reply.directory` 和 `fstat` 的结果选 `ops` 表（文件、目录、流） |
| `stat` | `ROOTFS_STAT`、`ROOTFS_LSTAT` | Darwin `struct stat` → `KernelStat` 的转换取自 `kernel_stat_from_darwin`（682） |
| `statfs` | 待确认：现有代理没有按路径的 `statfs` 请求。可以先 `open(O_PATH)` 再 `fstatfs`，或给代理加一个请求 |
| `readlink` | `ROOTFS_READLINK` | |
| `mkdir`、`mkfifo`、`unlink`、`rename`、`link`、`symlink`、`chmod` | 同名请求 | 取自 `mutate_guest`（448-462）。`link` 的 follow 标志现在借用 `mode` 参数传 `0x400`，保持不变 |
| `utimens` | `rootfs_request_times` | |
| `describe` | `ROOTFS_DESCRIBE` | |
| `dir_of` | 从文件的私有数据里取 `RootfsHandle` | |

`RootfsHandle` 和 `HostDir` 字段一致（fd 加挂载号），可以直接转换。

**umask 的两处注意。** 代理进程只在 `MKDIR` 和带 `O_CREAT` 的 `OPEN` 时清掉自己的 umask（`rootfs_ipc.c:176`）；`MKFIFO` 可能被应用两次 umask（待确认）。`core/` 应用 umask 之后，代理一侧应当对所有创建类请求都清掉自己的 umask。

### Windows 的实现

新文件 `windows/host_fs.c`。Windows 没有目录句柄，`HostDir.handle` 指向一个引用计数的规范化绝对路径字符串：

- `dir_of`：从文件的私有数据里取路径。**这要求宿主挂载的文件和 rootfs 镜像里的目录在打开时记住自己的路径**，现在没有（`worker.c` 里"没有每个 fd 的元数据"）。`host_dir.c` 和 `rootfs.c` 的打开函数各加一个路径字段。
- 每个操作：把 `HostDir` 的路径和相对路径拼成绝对路径，先试宿主挂载（`windows_host_mount_*`），返回 `PASSTHROUGH` 再试 rootfs 镜像。
- `windows_host_mount_open` 现在自己把 fd 装进表（`host_dir.h:27`），改为返回 `GuestFdResource`。
- 宿主挂载上没有的操作（`rename`、`link`、`symlink`、`readlink`、`chmod`、`utimens`）返回 `-EROFS` 或 `-ENOSYS`，与现状一致。补齐它们不在本计划范围内。

**这一步自然消除的 Windows 缺陷。**

- 相对于真实目录 fd 的路径不再返回 `EBADF`。
- `chdir` 可以进入宿主挂载的目录；`fchdir` 可用。
- `umask` 可用。
- `open` 有标志校验。
- `access(X_OK)` 在 rootfs 镜像上不再一律返回 `EACCES`（`worker.c:1150` 的判断是 `args[2] & 3`）。

### 虚拟挂载的启用项

`kernel_vfs_init` 的 `mount_flags` 两个平台不同（mac 没有 tmpfs 和 `/etc` 回退）。这是平台配置，保持不变，仍由平台在初始化时传入。

**完成标准。**

- 18 个枚举项删除。`darwin_guest.c` 里没有 `guest_path`、`open_guest`、`mutate_guest`、`stat_guest_path`、`statx_guest`、`readlink_guest`、`chdir_guest`、`getcwd_guest`、`access_guest_path`、`set_guest_times`。
- `windows/worker.c` 里没有 `path_argument`、`path_argument_norm`、`fill_kernel_stat_path`、`file_status`、`file_statx`、`worker.cwd`。
- `core/vfs.h` 不再导出 `kernel_vfs_try_*`。

**验证用例。** `rootfs.*`、`vfs.install`、`isolation.*`（验证沙箱边界没有被新的路径解析绕过）；`python.*`（大量 `stat`、`openat`）；`app.claude-install-arm64`；gVisor 的 `open`、`open_create`、`stat`、`statfs`、`mkdir`、`unlink`、`rename`、`link`、`symlink`、`readlink`、`chdir`、`getcwd`、`access`、`chmod`、`utimes`、`mknod`。

**性能。** 在 macOS 上用 `ELFRUN_SYSCALL_STATS=1` 统计一次 Python 启动的代理请求数，改动前后对比，不应增加。

**风险。**

- 路径解析是沙箱边界的一部分。`isolation.*` 和 `check_rootfs_boundary`（`suite.py:623`）必须通过；另外手工检查 `..` 越过根、符号链接指向挂载之外这两种情况仍然由代理一侧拒绝。`core/` 的规范化只用于判断是否进入虚拟挂载，**不能**用它的结果替代代理的解析。
- Windows 改用路径字符串当目录位置后，目录被重命名时 cwd 会失效，这与现状一致。

## 4d 管道和 memfd

**`PIPE`。** 按决策 D2 保留两种后端。`core/` 的 `sys_pipe2` 负责标志校验、把两个 fd 装表、写回 guest；创建一对端点交给一个宿主原语：

```c
int64_t (*pipe_create)(unsigned kflags, GuestFdResource ends[2]);   // 加入 HostHal
```

macOS 的实现返回两个宿主管道 fd 包成的流对象（取自 `pipe_guest` 1364）；Windows 两个 worker 的实现调用 `kernel_pipe_create` 的内部部分。`socketpair`（`windows/worker.c:1037-1049` 的 `kernel_socketpair_create`）同样处理。

**`MEMFD_CREATE`。** 现在只有 mac 实现（1284）：在 Darwin 临时目录 `mkstemp`，绕过代理；封印用一张表加扩展属性模拟（1240-1241）。

- `core/` 的 `sys_memfd_create` 负责名字和标志校验。
- 对象的创建交给宿主原语 `memfd_create(GuestFdResource *out)`。mac 的实现取自现有代码；Windows 可以用 `tmp_ops` 的内存文件（`core/vfs.c:726`）实现，使 memfd 在 Windows 上可用。
- 封印状态是对象的属性：在 `KernelFileOps` 增加 `get_seals`、`add_seals`，`sys_fcntl` 调用它们；写、截断、可写共享映射时的检查放在对象自己的 `write`、`ftruncate`、`host_mapping` 实现里。`darwin_guest.c:1240-1241` 的全局封印表改为对象的私有数据。

**完成标准。** `PIPE`、`MEMFD_CREATE` 及 socket 类之外的所有枚举项删除。

## 收尾：删除 `GuestOperation`

阶段 3 和阶段 4 完成后，枚举里只剩 socket 类（`GUEST_SOCKET` 到 `GUEST_RECVMSG`）。它们在两个平台上已经统一交给 `core/socket.c` 的 `guest_socket_operation`（mac 2482，win 1119）。

1. `linux.c` 的分发表直接调用 `core/socket.c` 里按操作拆开的函数。
2. 删除 `GuestOperation` 枚举、`GuestHost.operation`、三个平台的 `operation()`。
3. `GuestHost` 此时只剩 `files` 和 `events`。`files` 已在 `KernelProcess` 里；`events`（`GuestFdEventOps`）移入 `HostHal` 或 `KernelProcess`。删除 `GuestHost`，syscall 入口的签名变为：

```c
GuestSyscallResult linux_aarch64_syscall(KernelTask *task, const GuestSyscall *call);
GuestSyscallResult linux_x86_64_syscall(KernelTask *task, const GuestSyscall *call);
```

**完成标准。** `grep -rn 'GuestOperation\|GuestHost\|GUEST_OPENAT' runtime/` 无结果（归档目录除外）。

## 可选项：统一 epoll 的记账逻辑

不在主线上，主线完成后评估。

现状：Windows 的 epoll 完全在 `core/epoll.c`，宿主只提供"查询这些宿主对象是否就绪"（`windows/fd_events.c:28-80`）；macOS 的 epoll 在 `macos/fd_events.c`（730 行）里用 kqueue 实现全部语义，包括边沿触发和 oneshot 的记账。

方案：macOS 改为与 Windows 相同的结构，kqueue 只用来等待宿主 fd 就绪，记账交给 `core/epoll.c`。`timerfd` 随之统一到 `core/epoll.c` 的 `timerfd_ops`。

评估时需要回答：`macos/fd_events.c` 里有多少逻辑是在弥补 kqueue 与 epoll 的语义差异；改造后 Node 和 Bun 的事件循环性能是否下降。
