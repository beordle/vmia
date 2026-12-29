# 阶段 3：文件、挂载表和设备

目的：路径解析、标志校验、`stat` 编码、`fcntl` 语义等只在 `core/` 实现一次。所有文件系统（虚拟的和宿主的）实现同一个 `KernelFsOps` 接口，登记在挂载表里；所有打开的文件对象实现 `KernelFileOps`；设备节点登记在设备表里。

前置：阶段 2 完成。本阶段排在阶段 4 之前，因为阶段 4 的 `mmap`（映射文件）和 `execve`（按路径打开可执行文件）需要本阶段的接口。行号是阶段 1 之前的，按函数名定位。下文 "mac" 指 `macos/darwin_guest.c`，"win" 指 `windows/worker.c`。

本阶段分四步，顺序固定：3a 给宿主文件补 `ops` 表 → 3b 收回按 fd 的操作 → 3c 建立挂载表并收回按路径的操作 → 3d 管道和 memfd。

> **进度。** 3b、3c 的 syscall 层已完成：`core/sys_file.c` 实现上面列出的全部按 fd 和按路径的操作，宿主设置 `GuestHost.kernel_files` 后 `core/linux.c` 把它们（以及 `read`、`write`、`readv`、`writev`）交给它。Linux worker 已全部改走这条路，宿主的目录文件系统和宿主文件是 `host/posix/dir_fs.c`、`host/posix/host_file.c`（06-hosts.md 6.3）。mac、win 仍走 `GuestHost.operation`，各自改用 `KernelFsOps` 后删掉它们的文件分支。与下文的差别：文件锁的槽位是 `KernelFileOps.flock` 和 `.lock`（宿主文件交给宿主的 `flock` 和 `fcntl` 锁，OFD 锁在有 `F_OFD_SETLK` 的宿主上），没有这两个槽位的文件由 `core/file_lock.c` 在进程内记账；`fallocate` 返回 `EOPNOTSUPP`（90-known-defects.md）。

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
| `blob_ops`、`listing_ops`、`device_ops`、tmpfs 的 `file_ops` | `core/fs/kernfs.c`、`devfs.c`、`tmpfs.c` |
| `eventfd_ops`、`timerfd_ops`、`epoll_ops` | `core/epoll.c:100`、`222`、`353` |
| `pipe_ops`、`pair_ops` | `core/pipe.c:245`、`384` |
| `signalfd_ops` | `core/task/signal.c:284` |
| `netlink_ops` | `core/net/netlink.c:423` |
| `host_dir_file_ops` | `windows/host_dir.c:311`，没有 `getdents` |

**没有 `ops` 表、靠 `kind` 分支处理的对象：** `GUEST_FILE_NATIVE`、`STREAM`、`DIRECTORY`、`PTY_MASTER`、`PTY_SLAVE`、`EVENT`、`ROOTFS`、`SOCKET`。

`KernelFileOps`（`core/fd_table.h:23-49`）现在没有这些槽位：`fsync`、文件锁、`fallocate`、`fchmod`、`futimens`、"描述路径"、"取可映射的宿主句柄"。

平台代码里按 `kind` 分支的位置：

- mac：187、301、312、321、325、337、345、362、364、404、413、602、610、741、796、897、908、916、921、923、939、985、998、1039、1083、1124、1131、1321、1325、1344、1360、1602、1662、1683、1846、2539、2558、2562、2591、2624；另有 `macos/fd_events.c:64`、`199-213`、`333` 和 `macos/unix_message.c:56-61`。
- win：419-424、446-450、456-469、869-881、1105-1117、1203、1248、1263-1274、1291、1302、1318-1323、1329、1066、752；另有 `windows/rootfs.c:130`、`windows/fd_events.c:39`、`64`、`93`、`windows/win_hal.c:144`、`152`。
- ARM64：323-325、421、427。

## 3a 给所有文件对象补齐 `ops` 表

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
int (*host_mapping)(void *obj, HostMapSource *out);         // 阶段 4e 的 mem_map_file 使用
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
| socket | `core/net/socket.c` | 现有函数，包装成 `KernelFileOps` 加 `KernelSocketOps` |

4. 每张表里读写函数的缓冲区是**宿主内存**。guest 内存的校验和分块拷贝由 `core/` 负责（`core/file_io.c:8-69` 已有分块，上限 64 KiB）。分块是中转缓冲区的事，不是 guest 看到的短读写：普通文件、阻塞的 pipe 写，以及声明
   `KernelFileOps.whole_transfers` 的文件（`/dev/zero`、`/dev/null`、`/dev/urandom`，Linux 的 `read_iter_zero`、
   `write_null` 一次读写完，只因信号提前停）在一块满了之后接着下一块（`core/fd/sys_file.c`，
   `transfer_at_position`；`tests/linux/rw_whole.c` 对照原生）。

**不改行为。** `operation()` 里的 `case` 这一步还在，只是函数体改为调用新表里的函数。

**完成标准。** 每个 `GuestFileKind` 的对象都有非空的 `ops`；`KernelFileOps` 里没有 socket 槽位。

## 3b 收回按 fd 的操作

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
| `sys_fcntl` | 在现有 `fcntl_guest` 的基础上，把锁命令（`F_GETLK` 等及 OFD 版本）的 `struct flock` 解码放进 `core/`，调用 `ops->setlk`；`F_ADD_SEALS`、`F_GET_SEALS` 调用对象上的封印槽位（3d 定义） | 锁：返回 0（Windows 现在的行为）；其他未知命令 `EINVAL` |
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

### 接收共享文件描述时的锁顺序

同一宿主进程中的多个客体进程共享 `GuestDescriptionFiles`。接收文件和释放最后一个包装时，`adopting` 保护本地查找、创建和最后一份进程持有的交接。它位于系统调用锁之内。Binder 在接收方文件表中安装事务携带的描述符时，还持有 Binder 锁。此时若为等 `adopting` 而释放文件表锁，同进程的另一个 ioctl 就能取得文件表并等待 Binder。第一个线程再取文件表就会死锁。

因此这段互斥区保持外层锁，不能跨越 `kernel_block_begin` 与 `kernel_block_end`。只保护共享描述的操作，不改变事务的描述符回滚或 `CLOEXEC` 规则。`tests/core/test_fd_table.c` 用并发接收和文件表读锁探测复现反向取锁条件。

### 描述符表有多大

**Linux 的样子。** 每个进程的描述符表按需增长（`expand_files`），上限是 `RLIMIT_NOFILE` 的软限制，而软限制最多到硬限制，硬限制最多到 `fs.nr_open`（默认 `1 << 20`）。systemd 下登录会话的默认值是软 1024、硬 524288；子进程继承父进程的。Wine 的 wineserver 和每个 Wine 进程启动时都把软限制提到硬限制：wineserver 为每个客户端的每个节（section）留一个 memfd（"wine-mapping"），再经 `SCM_RIGHTS` 发给客户端，Chromium 装一页时同时开着几千个。

**原先。** `GuestFdTable` 是定长的 `entries[4096]`，`RLIMIT_NOFILE` 软硬都是 4096，提不上去。Bambu Connect（Electron 33）在 Wine 下装欢迎页时，wineserver 在 4096 处 `EMFILE`（日志 "Too many open files"），渲染进程收不到节的描述符，窗口一直停在转圈的那一帧；只把上限改成 65536 的诊断构建就画出了欢迎页。原生在同一台机器上渲染进程的描述符峰值约 3100、wineserver 约 3700（其中约 2950 个是 memfd），几十秒后降下来；在 vmia 里它们在 4096 处卡住，此后的请求一直失败，所以计数不再下降。

**现在**（`core/fd/fd_table.h`）：

- 表分块，每块 1024 项（`GuestFdChunk`：项和这块的占用位图）。第一块在表里，其余的指针在 `more[]` 里，第一次装入那一段时 `calloc`（锁外分配，锁内发布，竞争输了就释放），以后不缩，到 `guest_fd_table_close_all` 才释放。最多 `GUEST_FD_LIMIT = 1 << 20` 项，即 `fs.nr_open`。找空位时没分配的块整块算空的；遍历用 `guest_fd_next`，只走已分配的块。fork（`guest_fd_table_copy`）只复制有占用的块；复制要分配，失败时 fork、vfork、`unshare(CLONE_FILES)` 返回 `ENOMEM`。与父进程共用表的 vfork 子进程再 fork 时，复制在宿主的 fork 之前做（`kernel_vfork_unshare_files`，Linux worker 的 `fork_process`、Darwin guest 的 `fork_inline_exec`），失败时 fork 返回 `ENOMEM`；原先在 fork 出的子进程里复制，失败时子进程带着空表继续。
- `RLIMIT_NOFILE`：Linux worker 在 broker 把它自己的宿主限制提到硬限制（`host/linux/broker.c` 的 `raise_file_limit`）之前读调用者的（`worker/linux_x86_64.c` 的 `caller_nofile`），存进进程表（`kernel_ptable_set_nofile`），实例的每个进程从它开始，与原生子进程继承父进程的一样；`RLIM_INFINITY` 和超过 `1 << 20` 的都记成 `1 << 20`。进程的限制在进程表它的记录里（`rlimits`、`rlimits_set`，设过的才有，否则是实例的），这是唯一的来源（`kernel_ptable_process_nofile`）；描述符表的软限制（`soft_limit`，原子地读写）是它的副本，由 `kernel_process_sync_nofile` 按记录重设。fork 照抄父进程的；execve 不改限制（Linux 的 `rlimit` 在 `signal_struct` 里，exec 不碰），所以经 exec 记录换程序的进程（vfork 或 `posix_spawn` 之后在 zygote 里 exec，`kernel_exec_record_adopt`）也按记录重设——原先这里用的是新表的默认值，`getrlimit` 说 8192 而 `open` 在 1024 处 `EMFILE`。`prlimit` 改别的进程时先改记录，再给那个进程的每个线程的工作字（进程表记录里的 `work`，每个宿主进程都映射着）加 `KERNEL_WORK_REFRESH`（`kernel_ptable_observe`），并在记录上标记 `KERNEL_PID_NOFILE_CHANGED`；第一个在下一次系统调用进入时看到标记的线程按记录重设表的软限制（`kernel_observe_refresh` 调 `kernel_process_take_nofile`，33-task-observe.md 第 2.2 节），所以 `prlimit` 返回之后目标的下一次 `open` 就用新限制，与 Linux 一样，每个宿主都走这一条路。原先只改了记录，目标在旧的软限制处 `EMFILE`；上一版改成经目标宿主进程的中继请求它重读，可 WebAssembly 的 M:1 worker 没有中继请求要的传输块，请求失败、结果被丢掉，那里照旧。`prlimit` 的 pid 可以是任何线程的 tid，指它所在的进程（Linux 的 `find_task_by_vpid`），调用者自己的别的线程也一样；原先只认进程的 pid，别的都是 `ESRCH`（`kernel_ptable_thread_group`）。已经结束、还没被等待的子进程（僵尸）的限制也读得到、改得了（Linux 的 `do_prlimit` 读写它的 `signal_struct`，等待之前一直在），等待之后才是 `ESRCH`；原先读是 `ESRCH`，改是 `EPERM` 或 `ESRCH`。还没取走标记的进程被拍摄时，写快照前自己先取走（11-snapshot.md“进程表和身份”）。没做的：在一次调用里已经等着的线程（`accept` 阻塞中），这次调用醒来分配描述符时仍用旧的软限制，下一次调用才换；Linux 的在分配时读新限制。标记一个进程只取一次，取走它的线程重设的是它自己的表：用 `unshare(CLONE_FILES)` 有了自己的表的别的线程不跟着变。测试：`tests/linux/nofile_inherit.c`（check L，`nofile_inherit-native`、`shadow-nofile_inherit`、`shadow-nofile_inherit-window`；check V 在 Node 里的 `vmia.wasm` 上也跑它），软限制 64 和 4096 各经 fork、vfork+exec、`posix_spawn` 传给子进程，和 `prlimit` 设给另一个进程、另一个进程的第二个线程、自己的第二个线程，那边都开到软限制减一；`prlimit` 读、改一个僵尸子进程，等待之后是 `ESRCH`。没有调用者限制的宿主（Windows、WebAssembly、ESP32）用 Linux 的默认值，软 1024、硬 524288（`GUEST_FD_DEFAULT_*`）。macOS 的 Darwin guest 仍是 4096（`DARWIN_FD_LIMIT`，`host/darwin/darwin_guest.c`），它的 spawn 文件动作也以此为界。
- `setrlimit`/`prlimit64` 按 Linux 的 `do_prlimit`：软大于硬是 `EINVAL`，然后硬大于 `nr_open` 是 `EPERM`；非特权进程提高硬限制是 `EPERM`。降低软限制不关已开的高号描述符，只是此后 `dup2` 到它以上 `EBADF`、`F_DUPFD` 以上 `EINVAL`、新开 `EMFILE`。软限制 0 也是限制（OpenSSH 沙箱里的 preauth 子进程设 `{0, 0}`）：`open`、`dup`、`pipe` 是 `EMFILE`（`alloc_fd` 在 0 以下找不到空位），`F_DUPFD` 是 `EINVAL`，`dup2` 是 `EBADF`，已开的照旧可用；硬限制大于 0 时软限制还能提回去。表里的 `soft_limit` 就是软限制本身，范围 0 到 `GUEST_FD_LIMIT`，“没有限制”不另用 0 表示（表到 `GUEST_FD_LIMIT` 为止，再高也给不出）；新表由 `guest_fd_table_init` 给默认值。实例的 `RLIMIT_NOFILE`（`KernelPidTable.nofile`）有没有给过另记在 `nofile_given`，所以调用者的 `{0, 0}` 也照样传下去。原先软限制 0 被当成“没有限制”（`effective_limit` 返回 `1 << 20`），`{0, 0}` 的进程照样开得出描述符；`dup` 和 `F_DUPFD` 共用的检查让 `dup` 在软限制 0 时返回 `EINVAL`，现在这个检查只在 `F_DUPFD`（`f_dupfd`）。测试：`tests/linux/nofile_inherit.c` 的 `zero`（`{0, 0}` 和 `{0, 5}` 各一个子进程）。
- 用到上限的地方改为读表：`poll` 的 `nfds` 超过软限制是 `EINVAL`（`do_sys_poll`）；`select` 把 `nfds` 截到表现在的大小（`fdt->max_fds`），集合按 `nfds` 分配，不再是栈上的 4096 位；`epoll_wait` 一次最多收 4096 个事件（少于要的是任何一次等待都可能的结果）；`close_range` 只走开着的描述符；`SCM_RIGHTS` 在途数以发送者的软限制为界（`ETOOMANYREFS`）：按 Linux 的 `too_many_unix_fds`，非特权发送者的用户已经在途的数**超过**软限制才拒绝，这条消息自己带的在检查之后才计入，所以软限制 0 的进程（OpenSSH 的 `{0, 0}`）还能发出一条带描述符的消息，下一条才拒绝，软限制 1 时一条消息带两个也能发。原先按“已在途加这条的数超过软限制”拒绝，软限制 0 时一个也发不出，软限制 1 时一条带两个的也被拒（`core/net/unix.c` 的 `attach_rights`；测试：`tests/linux/nofile_inherit.c` 的 `rights`）。实例的在途数在收下时就减（`take_rights`），与 Linux 在 `recvmsg` 里减（`unix_detach_fds`）一样，不等接收者关掉收到的描述符。Linux 的在途数是每个用户一份（`user_struct` 的 `unix_inflight`），整台机器上这个用户的所有进程共用：CI 机器上同一用户的别的作业、check L 的别的测试（如 `memfd_many`）一毫秒内就能让它变动几千，从外面量出的数在测试发送时已经不准，试多少次也补不回来（上一版先找最低软限制再相对检查、原生最多试 8 次：干扰是约 1 毫秒的一阵，8 次一起落空）。所以测试只在计数归它自己时查这个边界：原生以 root 运行时，子进程换到一个没有进程在用的 uid（从 47731 起，换过去之后查 `/proc` 确认没有别的进程有它，同时跑的两次也不会共用；不用别的测试用的 65534），发送者分别在 `{0, 0}` 和 `{1, 1}` 下必须得到 Linux 的确切结果（`{0, 0}` 发得出一个、下一个被拒；`{1, 1}` 两个能发，一条带两个或分两条都行，下一个被拒；同一用户的另一个进程发出、结束后仍在途的一个算在下一个发送者头上；一条带两个的收下之后 `{0, 0}` 又发得出一个），接收者把收到的一直开着，所以只在关闭时才减的计数也会被查出。Linux 的计数按内核的 uid 算，而 `/proc` 只显示它所属 PID 命名空间及其下层的进程，所以只在初始 PID 命名空间里（`/proc/self/ns/pid` 是 `PROC_PID_INIT_INO` 那个；`NSpid` 和 `/proc/1/ns/pid` 都从 `/proc` 挂载时的命名空间看，分不出来）、`/proc` 属于这个命名空间且不藏别的用户的进程（hidepid）时才算证明了 uid 没人用。uid 换不过去（非特权，或用户命名空间里没映射）或证明不了（容器里）时，原生运行打印 `nofile_inherit: SCM_RIGHTS boundary skipped natively (...)` 和原因，check L 和 check V 都显示出来，RLIMIT_NOFILE 的其余检查照常跑。vmia 下（check L 的 `shadow-nofile_inherit`、check V）带 `alone`，总是检查：guest 是 root 时同样换到那个 uid（root 不受限），否则就以调用者的身份。“达到软限制就拒”“超过一个才拒”“收下时不减”“关闭时才减”“每条消息减一而不是每个描述符减一”“按发送进程而不是按用户计”六种错误的计数各自都让它失败。核心单元测试 `tests/core/test_unix.c` 也钉住软限制 0 和 1 的边界。
- 别的进程的 `/proc/PID/fd` 经它的宿主进程的中继列出（`core/task/remote.c` 的 `KERNEL_REMOTE_FD_LIST`），一次最多一个传输块（`KERNEL_TRANSFER_BLOCK`，4096 个号）；原先只问一次，列到 4096 个就停了。现在从上一批最后一个号的下一个接着问，直到一批没装满（`procfs.c` 的 `descriptor_entries`）。
- `/proc/PID/status` 的 `FDSize` 是表现在的大小，`/proc/PID/limits` 的 "Max open files" 是进程的限制（它设过的，否则实例的）。`/proc/PID` 下的 inode 号由 `pid << 16 | what` 改为 `pid << 32 | what`，因为描述符链接和 fdinfo 的号要放得下 `1 << 20` 个描述符。
- 快照：进程表一节的第 13 版带着每个记录的资源限制（`rlimits`，`rlimits_set` 的每一位一对软、硬）和实例的 `RLIMIT_NOFILE`（`snapshot_process_table.c`）；没有进程设过限制的快照仍写更早的版本（最多第 12 版，看别的内容）。恢复时实例的和每个进程的 `RLIMIT_NOFILE` 都截到恢复者的调用者的硬限制（`snapshot.c` 的 `clamp_nofile`）：客体不能借快照把硬限制提过 worker 自己的。描述符表的软限制（快照里本来就有）不超过记录的硬限制，表按记录重设（`finish_nofile`）。第 12 版及更早的快照没有这些，限制是恢复者的调用者的（软限制来自描述符表，不低于它）。原先恢复后硬限制是 524288（`GUEST_FD_DEFAULT_HARD`），而不是进程原来的。硬限制 0 和软限制 0 都照原样恢复：LIMITS 一节的 0 是限制，不是“没有这一节”（`RestoreState.has_limits`）；原先 `{0, 0}` 的快照恢复时被当作损坏拒绝，`{0, 5}` 恢复成 `{5, 5}`（测试：`snapshot.c` 的 `limits-zero`，`shadow-snapshot-limits-zero`）。测试：`tests/linux/snapshot.c` 的 `limits`（check L，`snapshot-limits-native`、`shadow-snapshot-limits`、`shadow-snapshot-limits-lower`：在 `ulimit -n 200` 下恢复），`tests/core/test_snapshot_process_table.c` 的 `check_limits`。快照的写入和预检（`session_format.c`、`preflight.c`）不再有按 `GUEST_FD_LIMIT` 定长的栈数组：每个成员的描述符引用按记录的顺序增长，重复的描述符号用一个位图拒绝。

**宿主描述符。** Linux worker 里一个开着宿主文件的客体描述符占一个宿主描述符，宿主进程的上限是 broker 提到的硬限制；`--debug window=` 让几个客体进程共一个宿主进程时，它们共用这个上限，所以单个客体进程未必能开到自己的软限制，这时是 `EMFILE` 或 `ENFILE`。实例共享的表（tmpfs 描述、对象、broker 的持有）另有容量，见 `instance_limits.h`。

**实例的容量。** 进程的表放得下之后，限制落到实例共享的表上：Wine 的 server 把 memfd 经 `SCM_RIGHTS` 发出去时，这个 tmpfs 文件成为共享描述（`tmpfs.c` 的 `promote_file`：一个 `KERNEL_TMPFS_DESCRIPTIONS` 槽和一个实例对象），每个拿着它的进程一个对象持有，在途时一个 right。Linux 只有 `fs.file-max`（几乎不限）。原先 Linux 和 macOS 上描述 4096、对象 16384、持有 65536、right 4096：放开进程的表后，Bambu Connect 的 server 在发 memfd 时得到 `ENFILE`（"sendmsg: Too many open files in system"）。现在是描述 65536、对象 65536、持有 262144、right 65536；这些表是按需提交的共享内存，用多少占多少，扫描只到用过的高水位。原先这句话不成立：`kernel_object_table_format` 把整个对象表清零（`memset`，65536 个对象约 10 MB 全都提交了），`kernel_local_instance_init` 用整个结构的复合字面量赋值（栈帧约 529 KB）；宿主给的实例内存本来就是零（`core/instance/instance.h`："zeroed is empty"），现在格式化只写计数，初始化只清表之前的字段、逐个赋值（栈帧 0x198 字节）。在这台机器上 Alpine 根下 `busybox sleep 3` 一个实例（5 个宿主进程）的 PSS 从约 22 MB 降到约 10.4 MB（其中共享内存 12.6 MB → 2.7 MB，三次取值，`/proc/PID/smaps_rollup` 求和）；放大容量之前的构建是约 13.4 MB。**这些数目是 Linux 的行为，不是宿主的**，所以只在 `core/instance/instance_limits.h` 写一次，每个宿主相同。起初只改了 `host/posix/host_instance_limits.h`，Windows 和 WebAssembly 仍是 1024 个描述，网页里的 Wine 游戏开到第一千个文件时 server 又得到 `ENFILE`，客户端静默退出。宿主只决定字节池和进程表多大（`host_instance_limits.h`）；整个内存比这些表还小的 ESP32 另给小的。WebAssembly 的实例状态从 42.6 MB 变成 66.3 MB 地址，都是模块刚长出来、没碰过的页：Node 里启动后的最大 RSS 前后都是 91 MB。测试：`tests/linux/memfd_many.c`（check L，`memfd_many-native`、`shadow-memfd_many`、`shadow-memfd_many-window`；check V 的 "thousands of shared files" 在 `vmia.wasm` 里；Windows 上只编译）：做 `min(10000, 硬限制/3)` 个各 4096 字节的 memfd，200 个一批经 `SCM_RIGHTS` 发给 fork 出的子进程，子进程逐个共享映射、核对、写回，父进程读回；原先在第一批 `ENFILE`，只放开描述后在 4000 个处 `ENOBUFS`（right 满）。

**没做的。** 表只在 `close_all` 时缩；Darwin guest 没改；Windows x64、WebAssembly 的默认值变成了软 1024（原先 4096），只编译，Windows 未在本机运行。测试：`tests/linux/nofile_many.c`（check L，`nofile_many-native`、`shadow-nofile_many`、`shadow-nofile_many-window`，取本脚本的 `ulimit -Sn`、`ulimit -Hn`；硬限制小于 8448 时说跳过）：限制与调用者的相同，软提到硬后开到 2 万个描述符、`/proc/self/fd` 的数目、`dup2` 到 `nr_open - 1` 以下最高处成功而再高 `EBADF`、`F_DUPFD` 在最高处 `EMFILE`、fork 子进程看得到全部、降低软限制后 `EMFILE` 而高号仍开着、`close_range` 清空、之后最低空位。

## 3c 挂载表，收回按路径的操作

**涉及的操作。** `OPENAT`、`ACCESSAT`、`STATAT`、`STATX`、`STATFS`、`READLINKAT`、`MKDIRAT`、`MKNODAT`、`UNLINKAT`、`RENAMEAT`、`LINKAT`、`SYMLINKAT`、`FCHMODAT`、`UTIMENSAT`、`CHDIR`、`FCHDIR`、`GETCWD`、`UMASK`。

### 现在的结构和它的问题

现在按路径的操作有两层约定，都写在调用方的控制流里：

1. 先调用 `kernel_vfs_try_xxx`。它覆盖 `/proc`、`/sys`、`/dev`，以及 Windows 上的 tmpfs 和 `/etc` 回退。返回 `KERNEL_VFS_PASSTHROUGH` 表示"不归我管"。
2. 再问宿主。Windows 上宿主又分两层：先试宿主目录挂载（`windows_host_mount_*`），它也返回 `PASSTHROUGH`，再试 rootfs 镜像。

这种写法的后果：每个操作都要记得按顺序问一遍，漏问就是缺陷（macOS 的 `mkdir`、`unlink`、`rename`、`symlink` 不查虚拟挂载，`darwin_guest.c:448-462`；Windows 的宿主挂载被 `rename`、`getdents`、`chdir` 忽略）。增加一种文件系统要改每一个操作。

### 接口

`KernelFsOps`、`KernelFsNode`、`KernelMount` 的定义见 [ARCHITECTURE.md](ARCHITECTURE.md)。要点：

- `KernelFsNode { uint64_t handle; uint32_t aux; }` 是某个文件系统里的一个目录位置，内容由该文件系统解释。句柄在每个宿主上都是 64 位（32 位的 wasm32 也是）：文件系统放进去的数（tmpfs 的"代数 << 32 | 下标"）不能先经过 `uintptr_t`（34-wasm.md 第 12 节）。
- 每个操作的参数是"目录位置加相对路径"。这个粒度与 macOS 代理的请求一一对应，保证一次 syscall 仍然只有一次 IPC。
- `open` 成功时返回带 `KernelFileOps` 的资源，尚未装入 FD 表。传入的 `mode` 已经应用过 umask。
- 某个文件系统不支持的操作，函数指针留空，`core/` 统一返回 `-EROFS`（只读挂载上的修改类操作）或 `-EPERM`。

`KernelProcess` 增加：

```c
KernelMount mounts[KERNEL_MOUNT_MAX];   // 按前缀长度从长到短排序
unsigned mount_count;
KernelCwd cwd;                          // { const KernelMount *mount; KernelFsNode node; }
```

### 文件系统的实现

| 文件系统 | 位置 | 来源 |
| --- | --- | --- |
| 公共部件 | `core/fs/kernfs.c` | 生成文件（blob）、目录列表、以路径为节点的目录节点操作，procfs、devfs、sysfs、etc 默认文件共用。**已完成** |
| procfs | `core/fs/procfs.c` | 原 `core/vfs.c` 里 `/proc` 的部分。**已完成** |
| sysfs、etc 默认文件 | `core/fs/sysfs.c` | 原 `/sys` 部分和 `kernel_vfs_try_etc_fallback_*`；两者都是固定条目表。**已完成**（etc 目前只有 `resolv.conf`、`hosts`） |
| devfs | `core/fs/devfs.c` | 原 `/dev` 部分，设备表带各自的 inode 和次设备号；`stdin`、`fd/N` 是魔法链接，打开得到已有的打开文件。**已完成** |
| tmpfs | `core/fs/tmpfs.c` | 原 `tmp_ops` 和目录树；目录节点就是树节点，可作 dirfd、可 rename 后仍有效。**已完成** |
| overlayfs | `core/fs/overlayfs.c` | 新增：任意文件系统叠成一个，见下文"overlayfs"。**已完成** |
| Darwin 代理文件系统 | `macos/proxy_fs.c` | `darwin_guest.c` 里对 `rootfs_at` 的调用 |
| Windows 镜像文件系统 | `windows/image_fs.c` | `windows/rootfs.c` |
| Windows 目录文件系统 | `windows/dir_fs.c` | `windows/host_dir.c` |

拆分 `core/vfs.c` 分两次提交：第一次只搬代码，四个新文件各自仍然导出原来的 `kernel_vfs_try_*` 分支；第二次改成 `KernelFsOps`。

**叠加。** `/etc` 回退的语义是"根文件系统里没有这个文件时，用内置的默认内容"。挂载表的一个表项可以带一个 `fallback` 指针，指向另一个文件系统；`open` 和 `stat` 在主文件系统返回 `-ENOENT` 时再问它。这是一个最小的叠加机制，只支持只读的下层。完整的 overlay 文件系统是独立的 `KernelFsOps` 实现（`core/fs/overlayfs.c`，见下文），没有改挂载表。

**设备表。** `core/fs/devfs.c` 持有一张表：

```c
typedef struct KernelDevice {
    const char *name;                    // "null"、"zero"、"tty"、"ptmx"、"pts/%u"
    uint32_t major, minor;
    uint32_t mode;
    int64_t (*open)(KernelTask *task, const char *name, uint64_t kflags, GuestFdResource *out);
} KernelDevice;

int kernel_device_register(KernelProcess *process, const KernelDevice *device);
```

`null`、`zero`、`full`、`random`、`urandom` 由 `core/` 登记。终端设备（`tty`、`ptmx`、`pts/N`）由宿主在初始化时登记：macOS 的实现取自 `darwin_guest.c:534-599`。`sys_openat` 里不再有任何针对 `/dev/` 路径的分支。

### 路径解析

新增 `core/sys_path.c`。所有按路径的 syscall 共用一个解析函数：

```c
typedef struct KernelPath {
    const KernelMount *mount;
    KernelFsNode node;        // 起点目录，属于 mount
    const char *rest;         // 相对 node 的路径，指向 buffer 内部
    char buffer[KERNEL_VFS_PATH_MAX];
    int node_owned;           // 为真时调用方用完要 node_release
} KernelPath;

int64_t kernel_path_resolve(KernelTask *task, int dirfd, uint64_t path_address, unsigned at_flags,
                            KernelPath *out);
```

它负责的事情，现在分散在 mac 的 `guest_path`（394-417）、`resolve_abs_guest_path`（621）和 win 的 `path_argument_norm`（851）里：

1. 从 guest 内存拷贝路径，长度上限 `KERNEL_VFS_PATH_MAX`，空路径和 `AT_EMPTY_PATH` 的处理。
2. 确定起点。绝对路径：规范化之后按最长前缀选挂载，起点是该挂载的根，`rest` 是去掉前缀后的部分。相对路径：起点是 `process->cwd` 或 `dirfd` 对应的 `(mount, node)`，后者用该文件系统的 `node_of` 从打开的目录对象取得。
3. **相对路径是否会离开起点所在的挂载。** 只有两种情况会：路径里有 `..` 分量；或者起点所在的挂载之下还嵌着别的挂载，并且路径的第一个分量正好是通往某个嵌套挂载点的下一级目录名。这两种情况下调用起点文件系统的 `describe` 取得起点的绝对路径，拼接、规范化，再按绝对路径处理。其他情况直接把相对路径交给起点所在的文件系统。

第 3 条的规则决定了 macOS 上的 IPC 次数。`describe` 是一次代理请求。按上面的规则，`open("lib/x.py")`、`stat("./foo")` 这类相对路径不需要它。现在的 mac 实现在 `open_guest` 里对每次打开都调用一次 `DESCRIBE`（621 行），所以新规则只会减少请求数。

**符号链接（已完成）。** 实际的实现在 `core/fs.c` 的 `kernel_path_resolve`，与上面的草案不同：core 逐个分量解析路径，自己跟随符号链接，文件系统只会收到不含符号链接的中间分量。

- 每个分量先看它是不是挂载点（挂载点盖住同名目录，父目录里没有这个名字也一样），再问所在文件系统的 `stat`（不跟随）。是符号链接就 `readlink`，相对目标接在链接所在目录之后，绝对目标从挂载表的根重新开始，所以链接可以指向别的挂载（rootfs 里指向 `/proc/...`、`/dev/...` 的链接，tmpfs 和目录文件系统之间的链接）。一次解析最多跟随 40 个链接（`KERNEL_LINKS_MAX`，Linux 的 MAXSYMLINKS），超过是 `ELOOP`。
- 跟随链接之后的 `..` 从链接指向的目录往上走，与 Linux 相同；在挂载的根上 `..` 回到挂载点的父目录，在 `/` 上停在 `/`。起点不是挂载根的目录（cwd、dirfd）往上走时用 `describe` 取得它的路径。
- 最后一个分量是否跟随由调用决定（`KERNEL_PATH_FOLLOW`、`KERNEL_PATH_ENTRY`）：`open` 跟随，除非 `O_NOFOLLOW` 或 `O_CREAT|O_EXCL`（悬空链接上的 `O_CREAT` 创建目标）；`stat`、`utimensat`、`linkat` 看 `AT_SYMLINK_NOFOLLOW`/`AT_SYMLINK_FOLLOW`；`mkdir`、`mknod`、`unlink`、`rmdir`、`symlink`、`rename` 的名字本身从不跟随。尾部斜杠要求目标是目录，指向目录的链接加斜杠就是那个目录（`unlink("link/")` 是 `ENOTDIR`）。`O_PATH|O_NOFOLLOW` 打开链接本身。
- 魔法链接（`/proc/self/fd/N`、`/dev/stdin`）：文件系统的 `stat` 返回 `KERNEL_FS_STAT_OPENED`，core 保留这个名字交给 `open`，指向魔法链接的普通链接也一样。
- 中间分量出错时，只有挂载带 `fallback`、或者路径通往一个更深的挂载时，才把剩下的部分按字面交下去；否则返回错误，中间分量不是目录时是 `ENOTDIR`。

代价：每个分量一次 `stat`。macOS 的代理文件系统上这是每个分量一次 IPC（90-known-defects.md）。

**沙箱边界。** `core/` 的规范化只用来选挂载。宿主文件系统收到的 `rest` 仍然可能包含 `..` 和符号链接，**必须由宿主文件系统自己保证解析不越过它的根**：Darwin 的代理进程现在已经这样做，Windows 的镜像文件系统和目录文件系统也各自负责。不能因为 `core/` 做过规范化就放松宿主一侧的检查。

### 每个 syscall 的语义

下表里"文件系统调用"一列是 `kernel_path_resolve` 之后调用的 `KernelFsOps` 函数。

| 函数 | `core/` 负责 | 文件系统调用 |
| --- | --- | --- |
| `sys_openat` | `O_PATH` 时屏蔽无关标志；标志合法性校验（取自 mac 645 行，Windows 现在没有校验）；`O_CREAT` 时应用 umask；取了路径名、解析路径之前先问 FD 表有没有空位（`guest_fd_can_add`，见下）；装入 FD 表并设置 `O_CLOEXEC`、`O_NONBLOCK` | `open` |
| `sys_faccessat`、`faccessat2` | 模式和标志校验；用 `stat` 的结果和有效 uid 判断读、写、执行位；只读挂载上请求写返回 `EROFS` | `stat` |
| `sys_newfstatat`、`sys_statx` | 标志校验；`AT_EMPTY_PATH`；经 `abi->encode_stat` 按 guest 架构编码 | `stat` |
| `sys_statfs` | 经 `abi->encode_statfs` 编码 | `statfs`，**针对目标路径**（mac 现在用的是 cwd，891 行） |
| `sys_readlinkat` | 结果截断不加终止符。`/proc/self/exe`、`/proc/self/fd/N` 由 procfs 自己实现，后者用文件的 `ops->describe` | `readlink` |
| `sys_mkdirat` | 应用 umask | `mkdir` |
| `sys_mknodat` | 普通文件模式改走 `open(O_CREAT|O_EXCL)`；FIFO、套接字交给文件系统；字符设备和块设备要 `CAP_MKNOD`（0:0 的字符设备是 overlayfs 的 whiteout，不要），文件系统能存设备号时成功（tmpfs，第 15 节），否则 `EPERM`。umask 由 core 扣掉，或交给记 ACL 的文件系统（`KernelFsOps.posix_acl`） | `mknod` |
| `sys_unlinkat` | 标志校验 | `unlink` |
| `sys_renameat2` | 标志校验；两端不在同一个挂载返回 `EXDEV` | `rename` |
| `sys_linkat` | 标志校验；两端不在同一个挂载返回 `EXDEV` | `link` |
| `sys_symlinkat` | | `symlink` |
| `sys_fchmodat` | | `chmod` |
| `sys_utimensat` | `UTIME_NOW`、`UTIME_OMIT` 解码；路径为空时走文件的 `ops->utimens` | `utimens` |
| `sys_chdir`、`sys_fchdir` | 目标必须是目录；更新 `process->cwd`，释放旧的 | `stat`、`node_of` |
| `sys_getcwd` | 长度校验，`ERANGE` | `describe` |
| `sys_umask` | 读写 `process->umask` | 无 |

**描述符在路径之前。** Linux 的 `do_sys_openat2` 依次做标志校验（`build_open_flags`，`O_TMPFILE` 的组合不对是 `EINVAL`）、取路径名（`getname`，`EFAULT`、`ENAMETOOLONG`）、占一个描述符（`get_unused_fd_flags`），最后才 `do_filp_open`。所以进程开着 `RLIMIT_NOFILE` 个描述符时，标志和名字没错的 `open` 都是 `EMFILE`：`O_CREAT` 不建文件，不存在的名字也是 `EMFILE` 而不是 `ENOENT`。`kernel_files_openat_guarded` 和 `open_tmpfile` 按同样的次序在解析路径之前调 `guest_fd_can_add`（`core/fd/fd_table.h`）。原先描述符要到文件打开之后、装入时才找，表满时文件已经建了：Wine 的 wineserver 给每个匿名映射用 `mkstemps`（`O_CREAT|O_EXCL`）建临时文件、打开后删掉名字，表满时每次失败都留下一个空文件。没做的：空位只是问过，不预留，同进程另一个线程在这之间拿走最后一个空位时，这次 `open` 仍在装入时 `EMFILE` 而文件已建（Linux 的描述符是先占下的）。测试：`tests/linux/emfile_create.c`（check L，`emfile_create-native`、`shadow-emfile_create`、`shadow-emfile_create-window`）。

`kernel_vfs_try_*` 和 `KERNEL_VFS_PASSTHROUGH` 删除。

### macOS 的实现

新文件 `macos/proxy_fs.c`，每个函数是对 `rootfs_at` 的一层包装：

| `KernelFsOps` 函数 | 代理请求 | 说明 |
| --- | --- | --- |
| `open` | `ROOTFS_OPEN` | `KOPEN_*` → Darwin `O_*` 的转换取自 `open_guest` 652-659；按 `reply.directory` 和 `fstat` 的结果选 `ops` 表（文件、目录、流） |
| `stat` | `ROOTFS_STAT`、`ROOTFS_LSTAT` | Darwin `struct stat` → `KernelStat` 的转换取自 `kernel_stat_from_darwin`（682） |
| `statfs` | 待确认：现有代理没有按路径的 `statfs` 请求。可以先 `open(O_PATH)` 再 `fstatfs`，或给代理加一个请求 |
| `readlink` | `ROOTFS_READLINK` | |
| `mkdir`、`mknod`（只支持 FIFO）、`unlink`、`rename`、`link`、`symlink`、`chmod` | 同名请求 | 取自 `mutate_guest`（448-462）。`link` 的 follow 标志现在借用 `mode` 参数传 `0x400`，保持不变 |
| `utimens` | `rootfs_request_times` | |
| `describe` | `ROOTFS_DESCRIBE` | |
| `node_of` | 从文件的私有数据里取 `RootfsHandle` | |

`RootfsHandle` 和 `KernelFsNode` 字段一致（fd 加一个 32 位的号），可以直接转换。`RootfsHandle` 里的"挂载号"是代理进程一侧的卷挂载，对 `core/` 的挂载表不可见：在 `core/` 看来，整个代理是一个挂在 `/` 的文件系统。

**umask 的两处注意。** 代理进程只在 `MKDIR` 和带 `O_CREAT` 的 `OPEN` 时清掉自己的 umask（`rootfs_ipc.c:176`）；`MKFIFO` 可能被应用两次 umask（待确认）。`core/` 应用 umask 之后，代理一侧应当对所有创建类请求都清掉自己的 umask。

#### Darwin 启动卷和挂载点

CoreServices 获取卷信息时，先单独请求 `ATTR_VOL_CAPABILITIES`，再把设备号、
对象类型、完整路径和 `ATTR_DIR_MOUNTSTATUS` 合并查询。macOS 25A362 接受没有
`ATTR_VOL_INFO` 的卷能力请求。路径和描述符入口共用属性筛选规则。卷属性与
目录或文件属性不能混在同一请求中，`FSOPT_PACK_INVAL_ATTRS` 要求同时请求
`ATTR_CMN_RETURNED_ATTRS`。

Foundation 原子写入前用 `FSOPT_NOFOLLOW` 查询对象类型、访问位、完整路径和
`ATTR_FILE_LINKCOUNT`。路径与描述符入口都从 `KernelStat.nlink` 返回 32 位链接数，
放在固定的通用字段之后、变长路径之前。目录不占用这个字段，返回属性集也不含此位。
同一选择器查询尚未创建的文件时返回 ENOENT。先前在查找路径前就拒绝所有文件属性，
iOS 26.1 的原子写入因此得到 ENOTSUP 和 NSCocoaErrorDomain 512。
检查 I 的 `darwin_volume_attrs.c` 对照原生 macOS，分别验证新文件、已有文件、
单独请求链接数的文件描述符、返回字段掩码以及目录布局。

合并目录在 `KernelStat` 中另存最下层的设备号和完整 inode。Darwin 的
`stat`、目录枚举、属性和卷标识使用这对值，普通文件仍用其所在层的标识。
Linux 和内部目录缓存继续使用 overlay 匿名设备及带层号的 inode。
这样即便根目录和下层的嵌套卷都经由同一个 overlay 打开，CarbonCore 的
FileIDTree 也能按设备号区分两者。卷能力和标识查询不需要读取剩余空间，
只有请求容量、块大小或文件计数时才额外调用文件系统的 `statfs`。

Darwin 的 `getattrlistbulk` 在一次调用内只查询一次打开目录的设备号和文件系统
标识，在目录位置锁之外按 `fgetattrlist` 的字段顺序打包。即使目录项下面另挂了
一个卷，批量枚举仍描述父卷上的目录项。文件编号使用 Darwin 目录枚举的底层
inode，避免泄漏 overlay 的层号。首项放不下时回到该项之前再返回 ERANGE。
检查 I 的 `--bulk-ids` 在原生、只读根和合并根分别检查 `/System` 及
`/System/Volumes`、小缓冲区重试和 Library 的文件编号。未扩展时间戳等其他
批量字段，也没有测量并发修改目录的情形。

Darwin 的卷容量按 `statvfs` 的 `f_frsize` 计算，`f_bsize` 是建议传输大小。
这两者依次对应 Darwin `statfs` 的 `f_bsize` 和 `f_iosize`。在 4 KiB 分配单元和
1 MiB 传输大小的原生 APFS 对照中，交换二者会把卷容量放大 256 倍。
`getattrlist` 与 `fgetattrlist` 使用相同的分配单元，后者接受已打开描述符上的
`FSOPT_NOFOLLOW`。卷访问模式和标志取自挂载点，允许以卷内普通文件发起查询。

CoreServices 的旧式卷查询还包含对象类型、对象与父对象编号、文字编码和卷签名。
在 macOS 26.0.1 的 APFS 对照中，前三项在传统记录中占用零值槽，文字编码是
Mac Unicode，签名为 `0x4244`。请求 `ATTR_CMN_RETURNED_ATTRS` 时，对象槽、
`ATTR_VOL_INFO` 和 `ATTR_VOL_ENCODINGSUSED` 不在返回掩码内。是否指定
`FSOPT_PACK_INVAL_ATTRS` 决定后续字段是否前移，报告总长仍包含保留空间。
这没有给普通文件增加父对象编号支持，也没有声明新的持久标识能力。

检查 I 的 `--bookmark-volume` 核对记录、位图、偏移和块计数，`--measure-bookmarks`
使用系统 Finder 的 Info.plist 创建并回读文件书签。每轮使用新 URL，排除第一次预热，
只计创建时间，路径须相同且书签不能过期。调度负载会影响中位数，耗时不用于判断成败。

部分虚拟文件系统在内部使用设备号零。Darwin 通过挂载点路径得到与
`statfs` 一致的合成设备号，先赋值再对 `getfsstat` 去重，避免 `/dev`、
`/proc` 等互相覆盖。路径查询在同一次解析中带回挂载点。描述符查询根据资源的
`owns` 或 `describe_file` 确认挂载点，`binfmt_misc` 能描述目录、控制文件和规则。
`ATTR_CMN_FSID` 的第二个字与挂载类型一致。这个转换仅用于 Darwin 返回值。

检查 I 的 `--mount-ids` 分别在只读根和叠加层上核对挂载表、设备号与卷标识。
`--storage` 用 `IOBSDNameMatching` 的顶层 `BSD Name` 属性查询虚拟磁盘，
比较 IOMedia 注册表 ID，并排除不存在的名称。虚拟根卷的 `ATTR_VOL_UUID` 和
IOMedia 的 UUID 使用同一个标识。其余卷沿用各自的设备标识。检查不依赖宿主磁盘编号。

虚拟块设备在 IOService 平面提供 `IOMediaIcon`、`Protocol Characteristics` 和
`Device Characteristics` 三组字典，介质可以沿父级查到图标。
`IORegistryEntryCreateIterator` 按平面和方向返回直接或递归的邻接项。注册表固定且最多
32 项，每个迭代器独立保存起点、平面、遍历选项和剩余位图。每次取下一项时按深度优先
顺序重新走树，标记已见节点防止回环，成功回复后再清除该位。重置不改变其他迭代器。
普通匹配迭代器仍按原来的匹配位图返回。没有增加快照字段，未实现动态设备变化通知或
手动进入、退出子树的迭代操作。检查 I 验证直接和递归父级、从提供者返回介质以及重置。
由于公开的 `IOIteratorReset` 没有返回值，虚拟设备测试另外核对 MIG 复位回复的状态。
完整来宾的存储检查支持 `--disk-description` 和更严格的 `--volume`，后者还要求
挂载路径、卷类型和卷 UUID，详见 `runtime/DARWIN_HANDOFF.md`。

虚拟 `IOResources` 发布 `com_apple_filesystems_lifs`，其客户端类为 `AppleLIFSUserClient`。
连接沿用 IOKit 的打开检查。默认域通过结构方法 1 选择，输入为 40 字节，域名为空。
随后 `IOConnectSetNotificationPort` 将本任务的接收端口登记在该连接上。
各连接独立，只有回复成功才更新状态，关闭时清除。未实现命名域、向用户态文件系统
发起挂载请求或传递块设备。根卷仍由来宾 VFS 提供。没有借用宿主 LiveFS 连接。

连接状态与迭代器复用相同的两字存储。
检查 I 的 IOKit 子进程检查服务父级、注册顺序、请求长度和连接隔离。
原生对照只读取注册表，端口注册仅在虚拟设备上测试，未验证旧快照的完整启动恢复。

虚拟根卷的 IOService 父链为 `AppleAPFSVolume → AppleAPFSContainer → VMIAVirtIOBlock`。
卷和容器分别匹配，卷不再声明为 `AppleAPFSMedia`。在 macOS 26.0.1 上，APFS 框架
从卷的 BSD 名称找到直接父级，检查容器类，再以类型 0 打开用户客户端。
虚拟容器仅有一个未加密的卷。结构方法 55 对索引 0 返回 8 字节的零值，表示没有解锁记录。
输入必须是 4 字节索引，不能传入标量或使用带外缓冲区。其他索引和方法均返回错误。
不接触宿主密钥或物理设备，没有实现加密、解锁和写入操作。检查 I 在虚拟块设备上验证
父级、直接匹配、错误参数和框架返回的空数组。系统缺少该私有接口时明确跳过框架调用。

注册表和迭代器继续使用 32 位位图。编号 0、1 对应主端口和普通迭代器，不是注册表节点，
可用空位表示编号 32、33。遍历和单个匹配都按节点编号取首项，不能直接用最低置位当作编号。
快照编解码分别交换 LiveFS 与 IOSurface、APFS 容器与帧缓冲客户端的内部编号，
保留此前客户端、节点和迭代位图的磁盘布局。未用历史快照实测。

Darwin 的 `getfsstat` 先列出显式挂载，再通过来宾 VFS 枚举 `/System/Volumes` 下的
直接子目录。只有根挂载内、具有独立设备号的可见目录才补入表中。忽略符号链接、白化项、
已列出的设备和其他显式挂载。这样 DesktopServices 通过目录和挂载表得到同一个卷。
同一 overlay 的容量统计取自上层，复用本次根挂载的值。卷列表最多返回
`2 * KERNEL_MOUNT_MAX` 项，调用者提供的缓冲区较小时仅写入可容纳的完整项。

对没有更换根目录的 overlay，进程可以为 `MNT_NOWAIT` 复用最近一次完整扫描的
辅助卷路径和设备号。缓存最多 16 条，路径含结尾零字节最多 64 字节。超长、超量、
截断或并发扫描均不要求等待缓存。检查挂载命名空间版本、挂载编号、目录缓存代数、
根设备号以及文件系统用户和组。宿主侧挂载变化最多缓存 200 毫秒，`MNT_WAIT` 始终重新查询。
缓存不保存文件描述符或空间统计，也不获取 Mach ABI 锁。

检查 I 覆盖短缓冲区、计数和取表、白化的辅助卷、路径与描述符 UUID。
`darwin_volume_attrs.c --measure-mounts` 在挂载表固定的叠加层上重复 100 次
`MNT_NOWAIT` 计数加取表，核对条数并打印中位数和 p95，不设置耗时门槛。
完整系统检查（`runtime/DARWIN_HANDOFF.md`，不在公开导出里）另行使用 DesktopServices 转换路径，
可加测 Disk Arbitration 的磁盘描述。这两项依赖系统服务，检查 I 仅做编译检查。
这些用例未覆盖外部磁盘热插拔或任意目录下的嵌套挂载。

显式挂载使用来宾挂载表。根挂载内的对象若与根设备不同，沿解析后的来宾
路径向上找设备号变化的位置，供 `statfs`、`fstatfs` 和卷属性共用。卷根返回
`DIR_MNTSTATUS_MNTPOINT`，普通目录返回零。非目录不占用目录字段。固定大小的
挂载状态放在通用字段之后、可变长路径之前，`attrreference_t` 的偏移以引用
自身为起点。尚未枚举根挂载内部所有下层卷，也未实现自动挂载触发标志或
全部无效属性的占位字段。嵌套卷的容量仍按覆盖层上层统计。

仅请求对象属性的 `getattrlist` 通过 `kernel_files_stat_named` 同时取得状态和解析后的
来宾路径。请求卷属性时仍打开对象，供宿主卷查询使用。普通 `stat` 和不需要返回
路径的查询保留整条路径交给文件系统的优化。如果逐分量遍历时需要检查最后的
符号链接，且所在文件系统不缓存或要求重验，就在本次遍历中直接取一次最新状态。
仅普通文件和目录可复用该结果。符号链接继续解析，挂载、回退路径、容器权限、
尾斜杠检查照常执行。不同调用之间不复用这个结果。

已打开的 overlay 目录在复制上提前后保留底层标识。只读标识或卷属性时，
`fgetattrlist` 直接取打开时的设备号和 inode。路径仍查当前节点，权限、时间、
所有者、标志等可变字段仍读取当前状态。

嵌套卷的根目录由来宾路径各级父目录的设备号决定。查父目录时优先复用路径解析
返回的属性，未返回属性时再单独查询。每一级保留原有的挂载和可见性检查。
`darwin_volume_attrs --descendant <路径> <卷根>` 对照路径和已打开描述符的卷名、
设备号和 fsid，检查 I 在存在 Cryptexes 的机器上用 Preboot 子目录覆盖这一分支。

检查 I 的 `darwin_volume_attrs.c` 覆盖原生 macOS、Shadow 只读根和带写入层的根。
检查目录枚举、嵌套挂载、路径与描述符、符号链接、无效组合和 CoreFoundation
文件标识。写入层还验证来宾桌面目录，以及目录改名后原路径被重建、旧描述符
仍然有效和权限变更可见。性能对照见 `tests/perf/darwin_metadata.py`。
在 Apple Silicon 上单独跑了上述用例及六项路径和缓存单元测试，未跑完整检查 I
和 Linux 宿主套件。

#### Darwin 用户数据目录的存储标签

打开目录后，`kernel_files_set_dir_attribute` 在同一个目录节点上取得路径和属性，
将两者交给调用方做权限检查。Darwin 用户服务在 `/private/var/folders/<分组>/<用户>/0/`
下建立自己的数据目录。对于非 root 调用，目录必须属于当前有效用户，已验证的平台
进程的 DER 权利中必须有对应的 `com.apple.rootless.storage.<标签>` 布尔授权。
标签可与目录名不同。进程表无法提供可信签名时拒绝操作。

`fchflags` 的调用参数没有标签。成功设置标签后，进程暂存最近一次操作的设备号、
目录 inode、属主和标签。后续设置标志时，若上述目录信息一致，按暂存标签重新验证
授权，否则继续按目录名验证。成功设置标志、fork 子进程及 exec 会清除暂存项，
快照不保存它。交错设置多个不同名标签时只保留最近一项。

`setattrlist`、`fsetattrlist` 和 `setattrlistat` 在只请求 `ATTR_CMN_FLAGS` 时共用
`fchflags` 的检查和目录写入。路径调用按 `FSOPT_NOFOLLOW` 处理最后一个分量。
`getattrlist` 按照 `stat` 的映射返回 Darwin 标志位。标志与时间戳混合的写入请求
仍返回不支持，避免只完成部分操作。

存储标签及 `UF_DATAVAULT` 各自仍受文件沙箱检查。该路径不允许设置或清除
`SF_NOUNLINK`，也不允许普通用户设置 `folders` 标签。元数据写入实例的 upper 层。

范围限于上述目录结构，未实现完整的 Darwin 存储策略。
`test_darwin_sandbox.c` 覆盖目录层级、独立标签和长度边界。检查 I 的
`darwin_vault_owner.c` 覆盖目录属主缺少签名授权的情况。Apple Silicon 上的完整系统
启动另行验证了已授权的用户服务创建目录及保存数据库。未跑完整检查 I 或跨平台测试。

### Windows 的实现

两个文件系统各自实现 `KernelFsOps`：`windows/image_fs.c`（只读的打包 rootfs）和 `windows/dir_fs.c`（宿主目录）。Windows 没有目录句柄，两者的 `KernelFsNode.handle` 都指向一个引用计数的、相对本文件系统根的规范化路径字符串。

- `node_of`：从文件的私有数据里取路径。**这要求目录在打开时记住自己的路径**，现在没有（`worker.c` 里"没有每个 fd 的元数据"）。两个文件系统的打开函数各加一个路径字段。
- `windows_host_mount_open` 现在自己把 fd 装进表（`host_dir.h:27`），改为返回 `GuestFdResource`。
- 现在"先试宿主挂载，返回 `PASSTHROUGH` 再试镜像"的顺序变成挂载表里的表项：每个宿主目录挂载是一个表项，镜像挂在 `/`。
- 镜像文件系统是只读的，修改类的函数指针留空。目录文件系统上现在没有的操作（`rename`、`link`、`symlink`、`readlink`、`chmod`、`utimens`）也先留空，与现状一致，补齐它们是独立的功能工作。

**这一步自然消除的 Windows 缺陷。**

- 相对于真实目录 fd 的路径不再返回 `EBADF`。
- `chdir` 可以进入宿主挂载的目录；`fchdir` 可用。
- `umask` 可用。
- `open` 有标志校验。
- `access(X_OK)` 在 rootfs 镜像上不再一律返回 `EACCES`（`worker.c:1150` 的判断是 `args[2] & 3`）。

### 挂载表的初始内容

由 worker 在启动时按配置建立。现在两个平台 `kernel_vfs_init` 的 `mount_flags` 不同，改成挂载表之后就是下面这张表：

| 挂载点 | macOS | Windows |
| --- | --- | --- |
| `/` | 代理文件系统 | 镜像文件系统，带 etc 回退 |
| `/proc`、`/sys`、`/dev` | procfs、sysfs、devfs | 同左 |
| `/tmp` | 不单独挂载，落在代理文件系统里 | tmpfs（根是宿主目录时由那个目录提供） |
| `/dev/shm` | tmpfs | tmpfs |
| 用户指定的卷 | 由代理进程处理，`core/` 不可见 | 每个卷一个目录文件系统的表项 |

`/tmp` 的差异是历史原因：macOS 的 `/tmp` 由代理文件系统提供。

**根**的组装现在是 core 的一份（`core/fs/root.h`，`kernel_root_mount`），Linux 和 Windows 的 worker 都用它：宿主只打开宿主目录、映射 rootfs 包、打开 `--upper` 的目录，挂什么、怎么叠由 core 决定——目录照原样或叠上 `--upper`；包叠上 `--upper` 或一层内存 tmpfs，`:ro` 时就是包本身；空根是 tmpfs。`/tmp` 只在根是宿主目录时是目录自己的（`kernel_root_builtins`）。规则和设计见 `31-cli.md` 第 3 步的"根的种类"。macOS 的根仍由 `proxy_fs_mount` 叠，规则相同。

### tmpfs

`core/fs/tmpfs.h`。`/dev/shm` 在所有 worker 上都是 tmpfs，由 core 的 `kernel_vfs_init`/`kernel_vfs_mount`
在挂 `/dev` 时一起挂（`KERNEL_VFS_MOUNT_DEV`），不由各 worker 各自配置；Windows 另在 `/tmp`
（`KERNEL_VFS_MOUNT_TMP`，根不是宿主目录时）和没有 pack 的根、`--rootfs-writable` 的 overlay 上层用它。

**两半。** 记录（`KernelTmpStore`：节点即 inode、目录项即 dentry、各挂载的根）不含指针，放在实例的
共享内存里（`KernelInstanceShared.tmpfs`），所以实例的每个进程（`fork` 的子进程和各自启动的进程）看到
同一棵树，作用域是 `INSTANCE`。一个实例的所有 tmpfs 是同一个 store 里按名字区分的挂载（`kernel_tmpfs_attach`：
`/dev/shm`、`/tmp`、`/`），每个挂载有自己的设备号。一把锁字（`kernel_ptable_lock_word`，持有者死掉不会卡住
实例）保护整个 store。没有实例共享内存的进程（单元测试、macOS、Windows ARM64）用进程自己的 store。
worker 先挂进程自己的 tmpfs，加入实例后换成实例的（`kernel_vfs_join`，Windows 是 `windows_mounts_join`）。

**内容。** 普通文件的字节和符号链接的目标放在节点的宿主内存对象里（`core/host_memory.h`：Linux 是 memfd，
Windows 是 `SEC_RESERVE` 的页文件 section，macOS 是删掉的临时文件），对象按 key 由实例 broker 创建和保管
（13-broker.md"Memory objects"），各进程第一次用到时打开并映射一次（`KernelTmpFs.cache`），`read`、`write`、
`ftruncate` 都经这个视图，在锁内 `memcpy`，没有额外的系统调用。增长按 1.5 倍预留（Linux `ftruncate` 对象，
Windows 提交页），缩小时 Linux 把多出的部分还给宿主。Windows 的 section 容量创建时固定（首次至少 1 MiB，按需要的两倍），
超过时换一个更大的对象并拷贝。WebAssembly 的对象是模块内存里的一块，容量在创建时整块占下
（wasm 内存没有只预留不提交的页），所以那里按需要的大小建（`host_memory_capacity_committed`），
靠 1.5 倍增长让追加很少搬家；否则每个小文件占 2 MiB，`apk add vim`（约 1900 个文件）在 4 GiB
的模块内存里写到一半就 `ENOSPC`。

**稀疏文件。** 文件的大小不是对象持有的字节数，对象持有的也不是一段前缀，而是**一组页**，由宿主记着、tmpfs
去问（`core/host_memory.h` 的 `host_memory_extent`：从某个偏移起、全持有或全不持有的一段，到哪里结束）：

- Linux 和 macOS：memfd 或删掉的临时文件本身有空洞，`lseek(SEEK_DATA/SEEK_HOLE)` 说哪里是数据，不碰任何页；
  文件系统不支持时整段都算持有（退回旧的行为）。
- Windows：`SEC_RESERVE` section 的页逐页提交，`VirtualQuery` 在本进程的视图上说哪些是 `MEM_COMMIT`（提交是
  section 的，各视图、各进程看到的一样）。
- WebAssembly（`host/nommu`）：对象整块占内存（wasm 的内存没有只预留不提交的页），但也按页记一张位图，
  `host_memory_grow` 标上；所以读、存快照、`SEEK_HOLE` 也按写过的页算，内存仍是对象的容量。

`host_memory_grow(from, to)` 只让 `[from, to)` 可用：Windows 只提交这些页，WebAssembly 只标这些页，POSIX 让文件
至少这么长（页写了才算持有）。tmpfs 不另记哪些页被持有（不让两份记录对不上），节点上只有三样：`reach` 是
tmpfs 让对象长到的地方，过了它所在的页对象什么也不持有，不必问宿主（追加写不额外问宿主）；`charged` 是挂载
（`statfs`、`size=` 限额）为它记的字节，即 tmpfs 让对象持有的页；`holes` 为 0 时文件大小以内的页全被持有，
读写不问宿主（普通文件的读写没有额外的系统调用），文件变大而中间有页没写（`ftruncate`、写到末尾之后、快照
恢复）时置 1；一次写（`pwrite` 或共享映射缺页时的持有）让 `charged` 够到文件大小时，tmpfs 走一遍宿主的区段，确实没有空洞就置回 0（`settle_holes`），所以先 `ftruncate` 到全长再写满的文件（安装器写 APK、dex 就这样）此后读写也不再问宿主的 `lseek`。宿主不知道的那一面：guest 经 `MAP_SHARED` 映射写进 POSIX 对象的空洞，宿主知道（`st_blocks`、
`SEEK_DATA` 看得到），但挂载的计数不知道，`size=` 限额不拦它（Linux 会在缺页时计入并 `SIGBUS`）；缩小时
还给宿主的字节从 `charged` 里减，不超过它。

用到它的地方（`core/fs/tmpfs.c`，`run_at` 一段一段地走）：

- 写（`pwrite`、符号链接的目标、快照恢复的每段数据、`kernel_tmpfs_segment_write`）经 `hold` 只持有所写的页：
  Windows 上在 1 TiB 文件末尾前写一个字节只提交那一页，挂载只记那一页。没持有的页按需要换一个更大的对象
  （Windows 的 section 和 WebAssembly 的块容量固定）时只拷旧对象持有的页（`new_object`）。
- 读（`pread`，以及走它的 `sendfile`、`splice`、`copy_file_range`）经 `read_bytes` 只经视图拷持有的页，其余填
  零，不碰没持有的页（Windows 上碰了会出错）。
- 变大（`resize`、写到末尾之后）只清零旧末尾和新末尾之间**持有的**页（`zero_tail`：缩小时宿主没收回的部分，
  或 `MAP_SHARED` 写到文件末尾之后的字节）；对象不跟着长，除了宿主让对象白白变长的地方（`grows_free`，POSIX：
  `ftruncate` 不花内存，guest 的 `MAP_SHARED` 映射的就是对象本身，文件在映射之下变大、或映射被 `mremap` 拉长而
  不再问 tmpfs 时，映射必须够得着大小以内的每个字节）和被映射过的文件（`node->mapped`：WebAssembly 上新长出的页
  随即持有；Windows 上只让对象的容量够到新大小，页在碰到时才持有，见下）。
- 映射（`memory_object_locked`，`mmap`、System V `shmat`、快照恢复的映射都走它）：POSIX 上对象够到文件大小；
  Windows 上共享映射只让 section 的容量够到映射和文件（`held_on_touch`），**什么也不提交**；WebAssembly 没有缺页，
  映射够得着的页（文件末尾之后的也算）这时全部标上，Windows 的私有映射也是（fork 按内容拷贝私有区域、快照把它们
  当进程自己的页读，都要求页已提交）。
- 快照保存（`put_node`）只扫描持有的页找非零页，格式不变（大小照旧单独记录，其余是空洞）：1 TiB 只写了一页的
  文件，保存的是那一页，花的时间也是那一页的（Linux 也是：以前对象持有整个大小，要逐页扫描整个文件，
  2 GiB 的空文件约 1.8 s）。
- `lseek` 的 `SEEK_DATA`/`SEEK_HOLE` 按页报告空洞，和 Linux 的 tmpfs 一样；`st_blocks` 是大小以内持有的页
  （宿主的回答，映射写进去的也算）；`ashmem` 的 purge 只清零持有的页。

以前 `resize` 先把对象预留到新大小，再把增长的每个字节都 `memset` 一遍：guest 的 `truncate -s 1T` 要写 1 TiB
宿主内存，快照里一个自称 6 TiB 的文件也一样（检查 F 的超时，54-fuzzing.md 第 4 节）；后来对象持有一段前缀，
Windows 上写到 1 TiB 处要提交前面的整个 TiB。

验证：`tests/linux/sparse.c`（检查 L 的 `shadow-sparse`，与宿主内核的输出逐行比对）在 1 TiB 的 memfd 和 `/dev/shm`
文件末尾前 1 MiB 写一个字节，比对从 0、在那一页里、在它之后的 `SEEK_DATA`/`SEEK_HOLE`，`st_blocks`，以及
前后的零；`tests/core/test_tmpfs_memory.c`（检查 E）的 `test_sparse` 断言同样的空洞，快照只有那一页那么大
（按写出的字节断言，不按时间），恢复后空洞还在，缩小把页还回去；WebAssembly 上 `tests/wasm/shared_memory.c`
的稀疏 memfd 部分（检查 V，在 Node 里真正运行 `vmia.wasm`，与原生输出比对）。

Windows：`tests/linux/smoke.c` 的 `memfd-sparse-seek`、`memfd-sparse-blocks`、`memfd-sparse-read`（1 GiB 的
memfd，末尾前 1 MiB 写一个字节；`st_blocks` 是宿主说的提交页数，所以它为 8 就是只提交了那一页）在 Linux 上与
原生一样通过，CI 的 Windows 机器（`tests/windows/native_smoke.py`）会跑它们。用 1 GiB 而不是 1 TiB：section 的
容量要盖过写的偏移，分页文件 section 很可能按容量预先分配原型页表项（1 TiB 的约 2 GiB 换页池），没有验证。

**Windows：碰到时才提交。** guest 共享映射 tmpfs 文件（`MAP_SHARED`、`shmat`、快照恢复的映射）得到 section 到
其容量为止的视图，文件没持有的页在视图里只是预留的：`host/win32/memory.c` 的 `set_protection` 遇到视图里只预留的页就
跳过（提交它就是让文件持有它，这是 core 的决定，不是 `mmap`/`mprotect` 的），所以 `mmap` 一个 1 GiB 的稀疏
memfd 什么也不提交。guest 第一次访问这样的页时出访问违例，worker 的向量异常处理（`shadow_x86_64.c` 的
`touch_page`，`shadow_aarch64.c` 同样）在 `VirtualQuery` 说它是 `MEM_MAPPED` 且 `MEM_RESERVE` 时调
`windows_memory_touch`，后者问 core 的 `kernel_tmpfs_touch`（`core/fs/tmpfs.c`）：

- core 按地址找到区域（`GuestRegion`），按它映射的对象的身份（`GuestRegion.object`：挂载的设备号、inode）在实例的
  tmpfs 里找到文件；不是 tmpfs 文件的共享映射，或区域不允许这种访问（写要 `PROT_WRITE`，取指要 `PROT_EXEC`），就不是
  它的事，照常 `SIGSEGV`。
- 页在文件末尾（向上取整到页）或之后、或在对象容量之外：`SIGBUS`（`BUS_ADRERR`，同 Linux）。否则像写一样经
  `hold` 持有那一页：挂载记上它（`charged`、`size=` 限额），满了是 `ENOSPC`，也是 `SIGBUS`，同 Linux 的 tmpfs。
  提交经 tmpfs 自己的视图（`host_memory_grow`），是 section 的，各视图、各进程都看得到；然后宿主给 guest 视图里
  这一页区域的保护，指令重新执行。`VirtualProtect` 不成（这个视图看不到那次提交：它映射
  的对象已经被文件换掉）时在自己的视图上 `VirtualAlloc(MEM_COMMIT)`。
- 和 Linux 的不同：读也提交那一页（Linux 读一个空洞映射的是零页，`st_blocks` 不变，写时才分配）。私有映射仍在
  `mmap` 时提交它够得着的页（Linux 读空洞是零页、写是匿名页，都不动文件）。
- 锁：处理程序在出错的线程上运行。它拿进程 `mm` 的读锁，除非这个线程已经拿着（系统调用的 `KERNEL_HELD_MEMORY`，
  或引擎翻译代码时经 `lock_memory` 拿的，`engine_holds_memory` 记着），再拿 tmpfs 的锁。tmpfs 拿着自己的锁时
  从不碰 guest 内存（`kernel_ashmem_ioctl` 在拿锁前、放锁后拷贝），经视图只碰持有的页（`read_bytes`、`zero_held`、
  `new_object` 先问 `run_at`），所以这里的缺页只来自 guest 代码、系统调用在锁外对 guest 内存的拷贝、引擎读要翻译
  的代码，不会遇到本线程拿着的 tmpfs 锁。
- 文件在映射之下变大（`ftruncate`）：`resize` 让容量够到新大小（被映射的 memfd 换不了对象时照旧 `EBUSY`），
  新大小以下的页碰到时持有。`mremap` 在 Windows 上不能让共享映射变大（`host/win32/memory.h`），缩小照常。

验证：`tests/linux/smoke.c` 的 `memfd-sparse-map-blocks`（1 GiB memfd 整个 `MAP_SHARED` 映射，经映射写一个字节，
`st_blocks` 为 8、`SEEK_DATA` 找到那一页：`mmap` 没提交别的）、`memfd-sparse-map-read`（没写的页经映射读为零，
`pread` 读到映射写的字节）、`memfd-sparse-map-sigbus`（文件末尾之后的页是 `SIGBUS`、`BUS_ADRERR`、地址对）、
`memfd-sparse-map-grow`（映射着 `ftruncate` 变大，碰新长出的页）；原生 Linux 和 Linux worker 上通过（那里映射的
是 memfd 本身，走的是宿主内核的缺页），CI 的 Windows 机器（`tests/windows/native_smoke.py`）会跑它们。

- 保护不能因别处的提交而变宽。一页在这个视图里只预留时，别的视图（`write()`、别的进程）提交了它，这个视图碰到它时
  没有自己的保护：`VirtualProtect` 只能设已提交的页（文档：“You can set the access protection value on committed
  pages only”），视图的页随 `MapViewOfFile` 的访问（文档：它 “determines the page protection of the pages”，即
  section 允许的最多的，`AllocationProtect`）。所以只预留的页只留在 guest 的访问不少于视图的地方（读写两项，执行
  不算：guest 代码由引擎翻译，不在宿主上执行）：`kernel_tmpfs_object_map` 只在映射给了打开的文件允许的全部（可读，
  文件以写方式打开时还要可写）时才不提交，`PROT_READ` 映射一个 `O_RDWR` 的 memfd 照旧在 `mmap` 时持有它够得着的
  页；`set_protection` 给视图里只预留的页设比视图少的保护时（`mprotect` 降低、`munmap` 留在同一粒度里的页、映射
  起点之前的页、fork 的子进程和 `host_share` 里区域之外的页）就地提交它。以 `O_RDONLY` 打开的文件，视图本身就是
  只读的，`mprotect(PROT_WRITE)` 是 `EACCES`（同 Linux）。宿主这样提交的页 tmpfs 读得到（对象的 `reach` 盖过整个
  映射），但不记入挂载的 `charged`（和 POSIX 上映射写进空洞一样）。
- 系统调用的拷贝碰到文件末尾之后：`core/mm/guest_memory.c` 的 `accessible` 不把**共享**映射文件的区域在文件末尾（向上
  取整到页）之后的部分算作可访问（文件的大小由做映射的文件层给的 `GuestMapping.end` 回答，mm 不认识文件；只问共享
  映射，因为只有它映射的是文件自己的对象，宿主在末尾之后会出错或替文件持有页；私有映射不问，系统调用从映射的库
  里拷贝不多一次 `stat`），`guest_memory_prefix` 等在那里停下，系统调用得到 `EFAULT`（同 Linux），不去碰宿主的
  内存。这是 core 的，各宿主都一样：以前 Linux worker 上 `write()` 从这样的页读会让 worker 收到宿主的 `SIGBUS` 而
  结束。`smoke.c` 的 `memfd-sparse-map-efault` 验证（原生、Linux worker 上通过）。拷贝跨过末尾的，Linux 的管道写
  整个返回 `EFAULT`，这里写出末尾之前的部分。只看映射记着的打开文件（`GuestRegion.mapping.file`）：System V 段和
  快照恢复的映射没有，仍可能在宿主代码里出错（Windows 上 worker 结束）。

没做的、没跑的：Windows 只编译过，这里没有运行（没有 wine），上面的缺页路径一次也没在 Windows 上跑过；
`VirtualQuery` 看得到别的视图、别的进程提交的页，一个视图里预留的页被别处提交后这个视图直接可用、带视图的保护，
是按文档推断的，没在 Windows 上验证。读写之外，执行权限按视图（见上）。非 guest 线程（宿主自己的线程）碰到只预留的
页不经这条路径。Windows ARM64 的处理程序只编译过。`mprotect` 降低一个共享映射的保护会提交其中只预留的页
（1 GiB 的稀疏映射整个 `PROT_NONE` 会提交 1 GiB；Linux 不会）。
Windows 上私有映射一个稀疏文件仍在 `mmap` 时提交它够得着的页（见上）。
macOS 只编译过（规则和 Linux 相同，`SEEK_DATA` 在 APFS 上有，粒度可能不是页）。
WebAssembly 上被映射的文件，映射够得着的页在 `mmap` 时就全部标上（`memory_object_locked`），对象容量就是内存，
写到 1 TiB 处要 1 TiB 的容量，仍是 `ENOSPC`（可以接受：wasm 没有 MMU，内存不能只预留）。
POSIX 上映射写进空洞的页不计入挂载的 `size=`（见上）。

**`mmap(MAP_SHARED)`。** `KernelFileOps.memory_object` 给出对象在本进程的句柄：Linux worker 直接 `mmap` 这个 memfd，
Windows 把 section 的句柄复制一份做视图（`MmSource.object`，`windows/memory.c` 的 `open_section`），macOS 映射那个临时文件。
映射和 `read`/`write` 看到同一份字节，跨 `fork`（Linux 的宿主 fork 本来就共享；Windows 的 fork 快照让子进程按继承的 section
句柄重新映射）、跨进程（另一个进程按名字打开同一个文件，得到同一个对象）。区域记录（`GuestRegion.object`、`offset`）
记下映射的是哪个文件的哪一段，快照靠它。

**引用。** 打开的文件持有节点和目录项的引用，记在每个 `KernelTmpFs` 的进程内链表上；`fork` 的子进程在
`after_fork` 里为链表上的每个文件各加一份（子进程有它们的副本）；Linux worker 退出时不关 fd，用 `kernel_vfs_exit`
先放掉。Windows 的 `fork` 子进程按 inode 重新打开父进程的 tmpfs 描述符（`PART_TMPFS_FILES`）。目录句柄
（`KernelFsNode`）不持有引用：带着节点的代数，节点没了就失效（`ENOENT`）。

Darwin 的 `darwin_abi_smoke.sh` 在 `shm` 模式下使用只读系统根和独立写入层。
检查 I 在有 Zig 时运行这个用例。父进程保留 24 个各两页的 POSIX 共享对象映射，
每次映射后关闭描述符。子进程反序只读重开，核对页首附近和第二页末端的标记，
通过继承的可写映射更新第二页。父进程等待退出后解除名字并检查每个映射的独立内容。
这项检查不模拟完整启动期间所有系统服务的并发访问。

测试：`tests/core/test_tmpfs.c`（语义）、`tests/core/test_tmpfs_memory.c`（映射与读写一致、增长读为零、快照往返）、
`tests/linux/shm.c`（`shm_open`、`O_EXCL`、`MAP_SHARED` 跨 `fork`、按名字打开、`exec` 后共享、映射着删除；
`tests/linux/run.sh` 两个引擎各跑，`tools/wine_smoke.sh` 在 wine 下的 Windows worker 上跑）。

### overlayfs

`core/fs/overlayfs.c` 把几个文件系统叠成一个，语义取 Linux 的 overlayfs（`Documentation/filesystems/overlayfs.rst`），接口和细节见 `core/fs/overlayfs.h`。

- **层。** 一个可写的上层（tmpfs 或宿主目录）和一到七个只读的下层（rootfs 镜像、宿主目录，任何 `KernelFsOps`），每层的根就是 overlay 的根，同一路径在各层里是同一个文件。名字取有它的最上一层；几层都有的目录合并，`getdents` 列出各层名字的并集（上层优先，每个名字一次，去掉白化的名字）。
- **复制上提（copy-up）。** 改动下层的文件前先把它连同上面的目录复制到上层：以写方式或 `O_TRUNC` 打开普通文件（`O_TRUNC` 不复制数据）、`truncate`、`chmod`、`utimensat`、`link`、`rename`。复制写到同目录下的隐藏名字 `.wh..wh..copy.N`，复制完再 `rename(NOREPLACE)` 到位，所以没人看到半个文件；另一个进程先复制完的话用它的。数据、权限位和时间随文件复制，属主不复制（运行时没有 `chown`）。复制之前按下层文件的权限检查写权限。设备和 FIFO 不复制，在原层打开。
- **白化和不透明目录。** 用保留名字表示，任何文件系统都能存（OCI 镜像层的格式）：`.wh.NAME` 隐藏下层的 `NAME`，`.wh..wh..opq` 使所在目录不透明（不再合并下层）。也认 Linux overlayfs 写的 0:0 字符设备白化。删除下层有的名字时在上层留白化；在白化处新建的目录是不透明的。以 `.wh.` 开头的名字不显示，也不能创建（`EINVAL`）。`rmdir` 要求合并后的目录为空，删除时一并清掉上层目录里的标记文件。
- **rename。** 只有上层有的目录可以改名；下层有的目录改名是 `EXDEV`（Linux 不开 `redirect_dir` 时也是这样），`mv` 之类的程序随后改为复制再删除。文件改名先复制上提，源名字下层还有时留白化。目录改名到下层有的名字上时给它加不透明标记。
- **inode。** 目录的 `st_dev` 是 overlay 自己的匿名设备，`st_ino` 取它合并的最下一层的 inode（高 8 位是层号），复制上提前后不变。其他文件的 `st_dev`/`st_ino` 是所在层的，与打开后的 `fstat` 一致，复制上提后改变。
- **打开的文件。** 普通文件打开后就是所在层自己的打开文件（mmap 因此照旧：Linux worker 要宿主 fd，Windows 读镜像的字节），目录打开后是 overlay 的对象，列合并后的名字。复制上提不移动已打开的文件：之前以只读打开的描述符继续读下层的旧数据，同 Linux 4.19 之前。
- **锁。** overlay 不持有自己的锁。路径调用都在进程的 FD 锁下进行（`core/kernel_lock.h`），而目录文件系统阻塞时会释放这把锁，overlay 若在调用各层时持锁就会死锁。

宿主的接入：

| 宿主 | 选项 | 下层 | 上层 |
| --- | --- | --- | --- |
| Linux worker | `ELFRUN_ROOT_UPPER=DIR` | `ELFRUN_ROOT`（宿主目录） | `DIR`（宿主目录），改动留到下次运行，`fork` 的子进程共享 |
| Windows | `elfrun run --rootfs PACK --rootfs-writable` | rootfs 镜像（imagefs） | tmpfs，改动在内存里，guest 退出就没有了 |

镜像下层经 `core/fs/indexfs.h` 挂载（imagefs 是索引的一个源）；Linux worker 加 `ELFRUN_ROOT_CACHE=immutable` 时 `ELFRUN_ROOT` 也经索引成为下层，名字和 stat 从内存回答，上层照旧（`18-path-resolution.md` 第 9 节）。

不加这些选项时根文件系统和以前一样（Linux 是宿主目录，Windows 是只读镜像）。Linux worker 不接 imagefs 和 tmpfs 上层：它的 `mmap` 要宿主 fd（`linux/worker.c` 的 `map`），镜像里的文件没有（tmpfs 的文件有，见上面的 tmpfs）。Windows 的 tmpfs 上层是实例的（名字 `/`），`fork` 的子进程看得到父进程的改动。

测试：`tests/core/test_overlayfs.c`（tmpfs 上层、tmpfs 中层、imagefs 下层，覆盖合并列目录、复制上提、白化、不透明目录、`EXDEV`、复制上提前后的描述符、硬链接、`statfs`、目录 inode、非 root 的权限）；`tests/linux/smoke.c` 的 `overlay` 模式在 Linux worker（`tests/linux/run.sh`）和 wine 下的 Windows worker（`tools/wine_smoke.sh`，`--rootfs-writable`）各跑一遍；有 `VMIA_TEST_ROOTFS` 时 `tests/linux/run.sh` 还在 Alpine rootfs 上跑 `echo x > /etc/hosts; rm /bin/ls; ls /bin`、`apk --no-network del`、`mv` 一个下层目录，并检查下一次运行看得到改动、rootfs 本身没变。

**完成标准。**

- 18 个枚举项删除。`darwin_guest.c` 里没有 `guest_path`、`open_guest`、`mutate_guest`、`stat_guest_path`、`statx_guest`、`readlink_guest`、`chdir_guest`、`getcwd_guest`、`access_guest_path`、`set_guest_times`。
- `windows/worker.c` 里没有 `path_argument`、`path_argument_norm`、`fill_kernel_stat_path`、`file_status`、`file_statx`、`worker.cwd`。
- `kernel_vfs_try_*`、`KERNEL_VFS_PASSTHROUGH`、`windows_host_mount_*` 不再存在；`core/vfs.c` 拆成 `core/fs/` 下的文件。
- `sys_openat` 里没有以 `/dev/`、`/proc/` 开头的字符串比较。
- 单元测试 `tests/core/test_path.c`：用内存里的假文件系统建一张三层嵌套的挂载表，覆盖 `..` 越过挂载点、越过根、重复斜杠、尾部斜杠、`AT_EMPTY_PATH`、相对于嵌套挂载点父目录的路径、跨挂载的 `rename` 返回 `EXDEV`。
- 单元测试 `tests/core/test_stat_layout.c`：`stat`、`statfs`、`dirent64` 在两个 guest 架构下的编码，逐字段对照 Linux 头文件里的偏移。

**验证用例。** `rootfs.*`、`vfs.install`、`isolation.*`（验证沙箱边界没有被新的路径解析绕过）；`python.*`（大量 `stat`、`openat`）；`app.claude-install-arm64`；gVisor 的 `open`、`open_create`、`stat`、`statfs`、`mkdir`、`unlink`、`rename`、`link`、`symlink`、`readlink`、`chdir`、`getcwd`、`access`、`chmod`、`utimes`、`mknod`。

**性能。** 在 macOS 上用 `ELFRUN_SYSCALL_STATS=1`（已删除；今天的 `--debug shadow-stats` 只打印系统调用的总数）统计一次 Python 启动的代理请求数，改动前后对比，不应增加。

**风险。**

- 路径解析是沙箱边界的一部分。`isolation.*` 和 `check_rootfs_boundary`（`suite.py:623`）必须通过；另外手工检查 `..` 越过根、符号链接指向挂载之外这两种情况仍然由代理一侧拒绝。`core/` 的规范化只用于选挂载，**不能**用它的结果替代宿主文件系统自己的解析。
- Windows 改用路径字符串当目录位置后，目录被重命名时 cwd 会失效，这与现状一致。

## 3d 管道和 memfd

**`PIPE`。** 按决策 D2 保留两种后端。`core/` 的 `sys_pipe2` 负责标志校验、把两个 fd 装表、写回 guest；创建一对端点交给一个宿主原语：

```c
int64_t (*pipe_create)(unsigned kflags, GuestFdResource ends[2]);   // HostIpc 的成员
```

macOS 的实现返回两个宿主管道 fd 包成的流对象（取自 `pipe_guest` 1364）；Windows 两个 worker 的实现调用 `kernel_pipe_create` 的内部部分。`socketpair`（`windows/worker.c:1037-1049` 的 `kernel_socketpair_create`）同样处理。

**`MEMFD_CREATE`。** 现在只有 mac 实现（1284）：在 Darwin 临时目录 `mkstemp`，绕过代理；封印用一张表加扩展属性模拟（1240-1241）。

- `core/` 的 `sys_memfd_create` 负责名字和标志校验。
- 对象的创建交给 `HostIpc.anon_file_create(GuestFdResource *out)`：一个没有名字、可以映射、`fork` 后共享的文件。mac 的实现取自现有代码；Windows 用 tmpfs 的内存文件实现，使 memfd 在 Windows 上可用。
- 封印状态是对象的属性：在 `KernelFileOps` 增加 `get_seals`、`add_seals`，`sys_fcntl` 调用它们；写、截断、可写共享映射时的检查放在对象自己的 `write`、`ftruncate`、`host_mapping` 实现里。`darwin_guest.c:1240-1241` 的全局封印表改为对象的私有数据。

**完成标准。** `PIPE`、`MEMFD_CREATE` 及 socket 类之外的所有枚举项删除。

### `splice` 和 `tee`

`core/fd/sys_file.c` 的 `sys_splice`、`sys_tee`，每个宿主共用，和 `sendfile`、`copy_file_range` 用同一个拷贝引擎 `copy_between`（`copy_parking` 在写管道、终端要等空间时停下，`copy_positions` 持有没有偏移的一端的位置锁）。管道不再是"一读一写"之外的东西，而是多了三个文件操作（`KernelFileOps.pipe_peek`、`pipe_drop`、`pipe_room`，`core/fd/fd_table.h`），两种管道实现各一份：实例共享的管道（`core/event/shared_pipe.c`，在实例的 FIFO 锁下）和进程内的管道（`core/event/pipe.c`，在环的锁下）；它们都调 `KernelPipeData` 一层的 `kernel_pipe_peek`、`kernel_pipe_room`。有这三个操作的文件就是 splice 意义上的管道（Linux 的 `get_pipe_info`）。

拷贝的两端（`CopyEnd`）多了两件事：

- `take`：源是管道时，字节先看（peek）、写出去以后才从管道取走（`COPY_PEEK_DROP`），写短了，没写出去的仍在管道里，和 Linux 搬动管道缓冲区的结果相同；`tee` 只看不取（`COPY_PEEK`），后续的块从已拷的字节之后看。源不是管道又不能退回（套接字、终端）而目标是管道时，每块先问管道的空间（`copy_bound`），只读这么多，与 Linux 读进管道空闲缓冲区一样，读出来的字节总能放下。
- `wait`：管道一端只在还没拷任何东西时等一次数据或空间（`COPY_WAITS_FIRST`），`SPLICE_F_NONBLOCK` 或管道自己的 `O_NONBLOCK` 时不等（`COPY_NO_WAIT`；两个管道之间任一端的 `O_NONBLOCK` 都算，同 Linux 的 `do_splice`）；另一端照它自己的读写那样等（`COPY_WAITS`）。

等待复用 `core/event/pipe.c` 的阻塞传输：`kernel_file_transfer` 把读、写、看、问空间四种操作（`KernelFileTransfer`）放进同一个"试一次，`EAGAIN` 就挂在文件的等待队列上，能停下（park）就停下、否则放开进程锁睡"的循环里，`kernel_file_read`、`kernel_file_write` 只是它的两个特例。停下时调用保留两端的文件（等的可能是源管道的队列）。

锁：`splice`、`tee` 和 `sendfile` 一样是 `FILE` 类、`BLOCK`（`core/syscall_table.c`），睡眠时经 `KernelBlockHooks` 放开进程锁。

两个同类管道之间（`tee` 总是如此，`splice` 两端都是管道时）不走"看、写、取"三步，而是像 Linux 的 `link_pipe`、`splice_pipe_to_pipe`：先像管道端那样等源里有数据、再等目标有空间（`copy_linked`），然后一次 `KernelFileOps.pipe_link` 在两个管道的锁下按缓冲区复制（`tee`）或搬走（`splice`），数据层是 `kernel_pipe_link`。这样源的另一个读者、目标的另一个写者插不到"看到"和"搬走"之间：之前 `tee` 的第二块从"已拷字节之后"看，读者在两块之间取走数据时，目标里就缺了一段（`tests/linux/copy.c` 的 `tee beside a reader`，旧 worker 每次都有一百多处断口）。等完以后被别人抢先（`EAGAIN`）就再等一轮，与 Linux 在 prep 之后再 prep 相同。锁：实例共享的管道全在实例的 FIFO 锁下，一次拿到两个；进程内的环按地址顺序拿两把环锁（第 5 级，别的路径不会同时持两把）。两类管道之间（进程内的 FIFO 和共享管道）没有共同的锁序，仍走三步；客体 `pipe()` 建的都是共享管道。

管道的一次 `read`、`write` 不再被 64 KiB 的流分块截短：`guest_stream_limit` 取管道当前容量（`pipe_capacity(obj, 0)`）和分块中较大的，`F_SETPIPE_SZ` 扩大的管道一次读能拿走全部（Linux 的 `pipe_read`；`copy.c` 的 `large pipe`）。

检查和错误按 Linux：`len` 为 0 返回 0；未知标志 `EINVAL`；管道一端给了偏移 `ESPIPE`；读端只写、写端只读 `EBADF`；两端都不是管道、同一个管道两端、目录、没有 `pread`/`pwrite` 的文件给了偏移、`O_APPEND` 的目标、偏移加长度越过 `INT64_MAX`（`rw_verify_area`）都是 `EINVAL`。检查 U 的 gVisor `splice_test`。

没有做的：

- 管道和普通文件、套接字之间的 `splice` 仍是"看、写出、再取走"：写普通文件可能要停下（park），不能在管道锁里做。同一个管道另有读者并发读时，两边可能读到同样的字节（Linux 在整个 splice 中持睡眠锁 `pipe_lock`）。问空间和写入之间另有写者时，从套接字读出而管道放不下的字节会丢。两类管道之间同样。
- `vmsplice` 没有做；`RLIMIT_FSIZE` 没有实施（`SpliceTest.FromPipeMaxFileSize` 期待 `EFBIG`，worker 下写了进去；`write`、`truncate`、`fallocate` 同样）。
- 只在 Linux x86-64 worker 上跑过 gVisor 的用例；其他宿主编译通过，没有运行。

### `sendfile` 读到文件末尾

`sendfile` 的源是普通文件时，读短了不算结束：`copy_between` 一直读到某次读不到东西，和 Linux 的
`splice_direct_to_actor` 一样（同一个文件拷给自己时，它边读边长，gVisor 的 `SendFileToSelf`）。源是
管道、套接字、终端时，短读仍然结束拷贝，免得在已经拷了东西之后再等。负的长度是 `EINVAL`
（`rw_verify_area`），目录作源是 `EINVAL`（它没有 `splice_read`），不是读目录的 `EISDIR`。

### 停下的调用拿着它的文件（`kernel_call_file_*`，`core/fd/sys_file.h`）

可以停下（`KERNEL_PARK`，`core/event/park.h`）再从头运行的调用，第二次运行用的是第一次找到的打开文件，
不再按描述符号找：中间另一个线程 `close` 了这个号、甚至把号给了别的文件，都不改变这次调用作用的对象，
和 Linux 的 `fdget` 在整个调用期间持有 `struct file` 一样。`kernel_call_file_use(task, table, fd, which, &file)`
取文件（`which` 0 是唯一的或拷贝的源，1 是拷贝的目标），停下时 `kernel_call_file_park`／`kernel_call_file_keep`
把引用交给停车（`kernel_park_keep`，按 `which` 的标签），再运行时 `kernel_park_reclaim` 拿回来；调用结束、
信号打断或进程退出时停车放掉引用。`read`、`write`、`readv`、`writev`（`core/syscall.c`）、`ioctl`、
`sendfile`、`copy_file_range`、`splice`、`tee` 都走它，原来各自的 `park_close_file`、`ioctl_park_tag` 删掉了。

### 写和改长度去掉特权位（`removes_privs`）

普通文件被写、或长度被改（`truncate`、`ftruncate`、让文件变长的 `fallocate`）时，调用者没有 `CAP_FSETID`，
set-user-ID 位去掉，有组执行位时 set-group-ID 位也去掉（`kernel_mode_without_privs`，`core/task/cred.h`；
`chown` 用同一条规则），按 Linux 的 `file_remove_privs` 和 `ATTR_KILL_SUID`。

谁来做，看文件系统（`KernelFileOps.removes_privs`）：
- **文件系统自己做**（tmpfs）：在写和改长度的同一次修改里、持着 `chmod` 也要拿的锁改模式，相当于 Linux 在
  inode 锁下做。这样旁边的 `chmod` 不会被覆盖或丢掉；之前是 core 先 `stat` 再 `chmod`，中间的 `chmod` 会被
  旧模式写回。调用者取自 `kernel_cred_current()`；core 自己发起、没有调用者的修改（恢复快照等）保留这些位。
- **core 做**（宿主的文件）：改长度成功后从 `stat` 算出新模式，经 `chmod` 写回（`sys_file.c` 的
  `remove_privs`）。宿主的模式由宿主排序，core 没法在同一步改；文件系统拒绝这次 `chmod` 时位留着。写不去：
  每次写多一次 `stat`（宿主文件还要读属主记录）太贵；宿主进程没有 `CAP_FSETID` 时宿主自己会去掉宿主上的位，
  但这是 worker 在宿主上的身份，不是客体调用者的，有 `CAP_FSETID` 的客体也会被去掉。

检查：`tests/linux/cred.c` 的 `remove-privs`（宿主目录，改长度）和 `remove-privs-tmpfs`（`/dev/shm`，加上写），
本机与 worker 一致；改之前 worker 在 tmpfs 的写上失败。

### `statx` 的挂载号和 `STATX_ATTR_MOUNT_ROOT`

路径解析在 `KernelPath.mount_root` 记下走到的是不是所在挂载的根（剩余路径为空），`statx` 按路径查时报
`STATX_MNT_ID`（`KernelMount.mountinfo_id`，和 `/proc/self/mountinfo` 的编号相同）和
`STATX_ATTR_MOUNT_ROOT`。它跟着挂载走，不跟着文件：bind 挂载的源在原处不是根。按描述符查见下一节。

### 打开的文件记得它的挂载（`GuestFdResource.mount_id`）

Linux 的 `struct file` 带着 `f_path`（挂载和目录项），打开时定下，之后不变：`statx(fd, "", AT_EMPTY_PATH)`
的 `stx_mnt_id`、`/proc/PID/fdinfo` 的 `mnt_id:`、`RESOLVE_NO_XDEV` 对魔术链接的判断都读它，懒卸载
（`MNT_DETACH`）后的挂载也因为文件还引用它而留着。

这里打开的文件描述（`GuestFdResource`）记下 `mount_id`（经过的挂载的 `KernelMount.mountinfo_id`）和
`mount_root`（是不是该挂载的根）。规则：

- **只在一处定下。** 凡是走路径的打开（`open_resolved_link` 的三条路：逐级、整条路径、`open_tree`；
  `O_TMPFILE`）成功后调用 `kernel_path_stamp`，记下 `KernelPath` 的挂载身份。下层（overlay 的
  `KernelMount.fallback`）打开的文件记上层的挂载，和 Linux 的 overlayfs 一样；魔术链接（`KernelPath.magic`）
  打开的是它指向的文件，不改写；procfs 经 `/proc/PID/fd/N` 重新打开（`KernelFileOps.reopen`）得到的新描述
  沿用原文件的。别的进程经 `SCM_RIGHTS` 送来、在这里按挂载重新接手的文件（`kernel_files_adopt*`）记接手
  的挂载；快照自己重建的文件记它所在的文件系统的挂载（tmpfs 文件记该 tmpfs 的挂载，映像文件记根挂载）。
  单元测试里模拟打开的辅助函数也同样调用 `kernel_path_stamp`。
- **只在一处查。** `kernel_files_file_mount` 按 `mount_id` 找挂载表项（同号时取没有卸下的那个，和
  `kernel_path_mount` 一样）；`mount_id` 为 0 的文件才按 `KernelFsOps.owns` 问哪个挂上的文件系统认领它。
  这类文件有两种：没有文件系统的（管道、socket、匿名文件，没人认领），和不经本进程的路径打开的文件
  系统文件：别的进程经 `SCM_RIGHTS` 送来、经实例的存储视图接手的 tmpfs 文件（Linux 的文件带着发送方
  的挂载，它可能不在接收方的命名空间里）、`TIOCGPTPEER` 打开的伪终端副本。所以 `owns` 的范围和
  `describe_file` 一致：tmpfs 认领它自己的文件（同一存储、同一挂载），devfs 认领设备、伪终端和它的存储
  （`/dev/shm`）里的文件。认领不靠探测（不去试 `node_of`）。目录描述符取节点（`directory_of`）、`/proc/PID/fd` 的
  路径（`kernel_files_describe_file_mount`）、跨进程传文件的挂载键（`kernel_files_mount_key`）、`execve`
  的 `nosuid`（`kernel_files_mount_flags`）、Darwin 的卷信息都经它，先问该挂载的文件系统，再问它的下层。
  之前这些地方各自扫一遍挂载表、逐个问 `owns`，并且只有经 bind 挂载打开时才记一个 `bind_mount_id`。
- **挂载跟着文件活。** 卸下的挂载在工作目录、根或任何打开的文件还引用它时留在表里
  （`purge_detached`，`kernel_files_has_mount_fd`），不再只限 bind 挂载；`fork` 把这样的实例挂载一并带给子
  进程（启动时的挂载表项本来就整份复制）。不带 `MNT_DETACH` 的卸载在本进程有文件引用时是 `EBUSY`（bind
  挂载；其他类型由 `KernelFsType.busy` 在实例范围判断）。

`statx` 经魔术链接（`/proc/self/fd/N`）查时报它指向的文件的位置，不是 procfs 的。

检查：`tests/linux/file_mount.c`（L，`shadow-file-mount`）：根文件系统、tmpfs 和它的 bind 挂载上的文件，
描述符和路径的 `stx_mnt_id` 一致、bind 的不是源的、挂载根的 `STATX_ATTR_MOUNT_ROOT`、`fdinfo` 的
`mnt_id:`、魔术链接，以及 bind 和 tmpfs 各自懒卸载之后（含 `fork` 出的子进程）仍是原来的挂载。本机与
worker 一致；改之前 worker 按描述符查时不报挂载号。

没有做：文件只记挂载，不记目录项。文件的名字仍由各文件系统自己记（`KernelFsOps.describe_file`：宿主
文件系统记宿主路径，tmpfs 的节点记父节点），所以 `rename` 之后 `/proc/self/fd` 的路径对不对取决于文件系
统；inotify 需要的"文件在哪个目录、叫什么名字"仍要在这之上建。快照不记 `mount_id`：按路径保存的文件恢复
时重新打开，自然得到挂载；经 bind 挂载打开的 tmpfs 文件恢复后记成该 tmpfs 自己的挂载。路径解析里对缺失目录的
字面回退（`fallback_may_hold`）是挂载点下没有目录时的需要，与文件的挂载无关，没有动。

### 魔术链接打开新的打开描述（`open_link_target`，`core/fs/procfs.c`）

Linux 里打开 `/proc/PID/exe`、`/proc/PID/fd/N` 是沿链接走到它的 `struct path`，再 `do_dentry_open` 一个
**新的** `struct file`：文件位置、状态标志各自独立。原来这里把链接指向的打开描述本身（`.existing`）交回
去，于是两次打开 `/proc/self/exe` 共用一个文件位置：第二次读从第一次读完的地方开始（复制自己的程序
读到 0 字节，再 `execve` 它得 `ENOEXEC`），`/proc/self/fd/N` 打开的宿主文件也一样。

现在 procfs 的 `open_link_target` 先问文件自己的 `KernelFileOps.reopen`（从同一个对象打开一个新的打开描
述，带新的标志），挂载号和是否挂载根照抄；socket 没有新的打开可言，仍得 `O_PATH` 一样的描述；没有
`reopen` 的文件退回原来的共用。`/proc/PID/exe` 带 `O_NOFOLLOW` 打开得到链接本身，仍是共用。

宿主文件的 `reopen`（`host/posix/host_file.c` 的 `reopen_file`，原来只给无名管道用）对普通文件和管道都打开
宿主的 `/proc/self/fd/<fd>`：宿主内核做的正是 Linux 自己的那一步，权限也照它的规则（只读打开的文件不能
借此以写方式打开）。属主记录、`read_owner`、挂载前缀随新描述复制；普通文件去掉 `O_CREAT`、`O_EXCL`。
worker 被关进笼子而自己不开路径时（没有 Landlock，45-sandbox.md），这一步由 broker 做（`BIO_REOPEN`）。
目录、设备和其它类型答 `ENOSYS`，退回共用。macOS 和 Windows 没有 `reopen`，仍共用（与以前相同）。

check L 的 `shadow-file-mount` 测 `exe-new-description`、`fd-link-new-description`。

### 目录的 `getdents`、procfs 的 `lseek`

`getdents` 的长度按 `unsigned int` 读，超过 `INT32_MAX` 是 `EINVAL`；缓冲区可写的前缀为 0 是 `EFAULT`，放不下
一个条目而缓冲区本来更大（只是后面不可写）也是 `EFAULT`，和 Linux 的 `filldir` 一样。procfs 的生成文件
`SEEK_END` 是 `EINVAL`（`seq_lseek`），目录的 `SEEK_END` 按大小 0 算（`generic_file_llseek`）。

### 描述符关闭时的 `flush`

`KernelFileOps.flush` 对应 Linux 的 `f_op->flush`：每关掉一个描述符就调用一次，不论这个打开描述还有没有别的描述符或进程引用它（`close` 只在最后一个引用走时调用）。`fd_table.c` 里关描述符的三处（`close`、`dup2` 覆盖、`exec` 的 `CLOEXEC`）都经过 `descriptor_closed`，它先放掉这个进程在该文件上的记录锁（POSIX 锁在任何一次关闭时都放，原来就是这样），再调 `flush`。目前只有 POSIX 消息队列用它：登记了 `mq_notify` 的进程关掉队列的任何一个描述符，登记就撤销（28-sysv-ipc.md 5.3）。

## 收尾：删除 `GuestOperation`（阶段 4 之后）

3a 到 3d 完成后，文件类的枚举项全部删除；阶段 4 完成后，枚举里只剩 socket 类（`GUEST_SOCKET` 到 `GUEST_RECVMSG`）。它们在两个平台上已经统一交给 `core/net/socket.c` 的 `guest_socket_operation`（mac 2482，win 1119）。

1. `linux.c` 的分发表直接调用 `core/net/socket.c` 里按操作拆开的函数。
2. 删除 `GuestOperation` 枚举、`GuestHost.operation`、三个平台的 `operation()`。
3. `GuestHost` 此时只剩 `files` 和 `events`。`files` 已在 `KernelProcess` 里；`events`（`GuestFdEventOps`）改为 `Host.events`。删除 `GuestHost`。

**已完成。** socket 调用以 `KernelSocketCall`（`core/net/socket.h`）、文件调用以 `KernelFileCall`（`core/fd/sys_file.h`）在 core 内部分发；`events` 是 `Host.events`，描述符表和 sockets 是 `KernelProcess.files`、`KernelProcess.sockets`；内存、clone、fork、execve 等剩下的宿主动作进了 `Host.mem`、`Host.task`。

**完成标准。** `grep -rn 'GuestOperation\|GuestHost\|GUEST_OPENAT' runtime/` 无结果（归档目录除外）。

## 可选项：统一 epoll 的记账逻辑

不在主线上，主线完成后评估。

现状：Windows 的 epoll 完全在 `core/epoll.c`，宿主只提供"查询这些宿主对象是否就绪"（`windows/fd_events.c:28-80`）；macOS 的 epoll 在 `macos/fd_events.c`（730 行）里用 kqueue 实现全部语义，包括边沿触发和 oneshot 的记账。

方案：macOS 改为与 Windows 相同的结构，kqueue 只用来等待宿主 fd 就绪，记账交给 `core/epoll.c`。`timerfd` 随之统一到 `core/epoll.c` 的 `timerfd_ops`。

评估时需要回答：`macos/fd_events.c` 里有多少逻辑是在弥补 kqueue 与 epoll 的语义差异；改造后 Node 和 Bun 的事件循环性能是否下降。

### 过渡：`kernel_vfs_try_*`（已删除）

所有宿主都已用 `kernel_vfs_mount` 把内核文件系统挂进自己的 `KernelFiles`，`kernel_vfs_try_*`、`KERNEL_VFS_PASSTHROUGH` 和它们内部的那张挂载表已删除。`core/vfs.c` 只剩容器 `KernelVfs`（各内核文件系统实例）、`kernel_vfs_init` 和 `kernel_vfs_mount`。`/dev` 下 devfs 不定义的名字（终端等）由挂载的 `fallback`（宿主的 `/dev`）回答。

`stat` 跟随魔法链接时，文件系统不知道目标打开文件是什么，返回 `KERNEL_FS_STAT_OPENED`，由调用方对打开结果做 `fstat`。
