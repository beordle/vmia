# AF_UNIX sockets in the kernel

Status: implemented on every worker (Linux, Windows, macOS); see section 12, "State".

Every `AF_UNIX` socket of an instance is kernel state in the instance's shared memory
(`KernelInstanceShared`, core/instance.h): its queues, its names, the files in flight in it and
its peer's identity. No host `AF_UNIX` socket carries guest data, no guest name is ever handed
to the host as a socket, and the guest cannot reach the host's Unix sockets. Behaviour is
therefore the same on every host that maps the instance's memory, and a socket can be saved by
a snapshot and moved to another host. An endpoint has a receive queue, and a connected endpoint's send queue is its peer's receive
queue.

The macOS worker used host sockets (`unix_message.c`, `local_namespace.c`, a launcher directory
of their host names) until it had the instance's shared memory; they are gone, and macOS's
`AF_UNIX` is this module's as everywhere else.

## 1. Modules

```
 socket(2) ... recvmsg(2), read/write, poll, epoll, fstat     (core/net/socket.c dispatches AF_UNIX,
        |                                                      core/sys_file.c, core/epoll.c)
        v
 core/net/unix_socket.c   the guest's side: KernelFileOps of an AF_UNIX open file, the socket
        |                 calls with guest memory (addresses, iovecs, control messages), blocking
        |                 and timeouts, SIGPIPE, SCM_RIGHTS transport of each kind of file
        v
 core/net/unix.c          the instance's side of AF_UNIX: names, listen/connect/accept, send and
        |                 receive rules, credentials, in-flight files and their collection
        v
 core/net/transport.c     the instance's local transport (38-loopback.md): endpoints, queues of
        |                 messages in chunks, accounting, holders, release, a dead process
        |                 (pointer-free; the area's lock word, and each endpoint's for the data path)
        +------------------------------+
        v                              v
 core/wake.c              one cross-process wait/wake primitive: wake points in shared memory,
        |                 a doorbell per process, a relay thread per process
        v
 host: KernelWakeHost     Linux: futex on the shared word, a pthread (host/linux/host_wake.c)
                          Windows: a named auto-reset event per process, a thread (windows/wake.c)

 core/broker.{h,c}        HOLD / FETCH / RELEASE: the broker keeps a copy of a host handle
 linux/broker.c,          (13-broker.md); Instance.hold_handle, .fetch_handle, .release_handle,
 windows/broker.c         .open_handle
```

| Module | Holds | Knows nothing of |
| --- | --- | --- |
| `core/wake.{h,c}` | `KernelWakePoint`, `KernelWakeArea` (doorbells), `KernelWake` (a process's view: its doorbell, its relay, its local watches) | sockets, files |
| `core/net/transport.{h,c}` | `KernelTransportArea` and `KernelTransportData` (`KernelUnixArea`, `KernelUnixData` by AF_UNIX's names): endpoints, messages, chunks, holds, the lock and the wakes; `KernelTransport` (`KernelUnix`), a process's view | names, rights, guest memory |
| `core/net/unix.{h,c}` | AF_UNIX on the transport: names, listeners, rights, credentials, the collector | guest memory, descriptors, the broker's wire |
| `core/net/unix_socket.c` | the open file (`UnixFile`), the socket calls, control messages | how queues are stored |
| `core/net/file_right.{h,c}` | a file in flight (`KernelFileRight`): taking a descriptor's file as one and installing one as a descriptor, for every kind of file; shared by `SCM_RIGHTS` and Binder (`core/fs/binder.c`) | what keeps it alive in flight (the carrier's) |
| `core/broker.c`, workers | the broker's hold table and its three operations | sockets |

`core/net/socket.c` keeps internet and netlink sockets. For `AF_UNIX` it calls
`kernel_unix_socket`/`kernel_unix_socketpair` when the process has a `KernelUnix`
(`Instance.unix_sockets`), and answers `EAFNOSUPPORT` otherwise: no host `AF_UNIX` socket is
ever a guest socket. A socket call on an open file whose `KernelFileOps` has the new slot
`socket_call` goes to it whole (guest arguments as they came); netlink keeps the older slots.

`core/pipe.c`'s `UnixPairEnd` and `Instance.local_bind` with the name list of
`core/instance_local.c` are deleted: `socketpair` is two endpoints of this module on every
worker but macOS. (The Windows ARM64 worker used to keep a private area, `kernel_unix_private`;
it is now the same Windows worker as x64, with its instance: refactor/06-hosts.md 6.5.)

## 2. Shared memory layout and capacities

Two members of `KernelInstanceShared`: the records `KernelUnixArea` (before the transient
channel payloads) and the bytes `KernelUnixData` (last). Both are pointer-free; every reference
is an index, and every endpoint reference carries a generation (`index | generation << 16`) so
that a stale reference never reaches a reused slot. Lock words (`kernel_ptable_lock_word`,
recovered from a dead holder) guard it, held while records change and while bytes are copied
between a queue and the caller's memory (a copy is a `memcpy` of at most the socket's buffer),
never across a sleep, a broker call or a notification:

- the area's lock: the structure (endpoints made and freed, names, connect, listen, accept,
  shutdown, holds, files in flight, the collector) and every call but the data path below;
- each endpoint's lock: its receive queue and the messages and chunks on it, its pending error,
  and what a send or a receive checks (state, shutdown, peer, buffer sizes, SO_PASSCRED, the
  SIGIO owner). A send or a receive of bytes alone on a connected stream (the data path,
  `stream_send_one` and `stream_receive_one`, Linux's `unix_stream_sendmsg` and
  `unix_stream_read_generic`) takes no area lock: the sender's lock to check, then the peer's to
  queue; the receiver's own to read. Anything else it meets (files in flight, an error to report,
  a gone peer) it leaves, untouched, to the area's lock. A call under the area's lock takes the
  lock of each endpoint whose queue or error it touches or whose checked fields it changes
  (`kernel_transport_grab`), in any order: only one such call grabs at a time, and the data path,
  which holds one endpoint's lock at a time, waits for nothing but the pool while it does;
- the pool's lock, innermost: the free lists of messages and chunks. Each endpoint keeps up to 4 of
  each its data path freed (its spares) for its queue's next messages, so a stream's ping-pong
  takes no shared lock at all; when a pool runs dry it takes the spares back from every endpoint
  whose lock is free (a try).

A sender's `sent` and `charged` are atomics: its message's receiver uncharges it under the
receiver's lock. A closed sender is freed by whichever of its release and its last message's
receiver sees the other (sequentially consistent: release closes then looks at `charged`, the
receiver uncharges then looks at the state); the data path leaves that to the area's lock at its
end. A name is set once and published with its kind last, so the receiver reads its sender's name
without the sender's lock (`refactor/perf-locks.md`, "AF_UNIX 按端点加锁").

| Record | Count (`core/instance_limits.h`) | Exhausted |
| --- | --- | --- |
| endpoint: type, state, flags, peer, peer credentials, own credentials (listen), name, receive queue (head, tail, bytes, messages), accept queue, backlog, `sndbuf`, `rcvbuf`, bytes in flight it sent, pending error, shutdown bits, holder count, in-flight count, wake point | `KERNEL_UNIX_ENDPOINTS` = 1024 | `socket`, `socketpair`, `accept`: `ENFILE`; `connect` (its server end): `ENOBUFS` |
| message: next, length, read offset, first and last chunk, sender endpoint and its charge, credentials (pid, uid, gid), first right and count | `KERNEL_UNIX_MESSAGES` = 8192 | `ENOBUFS` |
| chunk: 1 KiB of data, chained by an index array | `KERNEL_UNIX_CHUNKS` = 16384 (16 MiB in `KernelUnixData`) | `ENOBUFS` |
| right (a file in flight): kind, open flags, endpoint or broker hold, next | `KERNEL_UNIX_RIGHTS` = 65536 on Linux and macOS (4096 elsewhere; Wine's server has thousands of memfds in flight under Chromium) | `ENOBUFS`; per user beyond `RLIMIT_NOFILE`: `ETOOMANYREFS`; more than 253 in one message: `EINVAL` (`SCM_MAX_FD`) |
| hold: (endpoint, guest pid, count) | `KERNEL_UNIX_HOLDS` = 4096 | `ENFILE`; at fork the child's descriptors of that socket close |
| in-flight count per user (uid) | `KERNEL_UNIX_USERS` = 16 | `ETOOMANYREFS` |
| name index (abstract names, and path names by node identity) | `KERNEL_UNIX_NAME_BUCKETS` = 256 hash heads, chained through the endpoints | none |

The records take about 1.3 MiB, the data 16 MiB. On the Linux worker the struct is
`MAP_SHARED | MAP_ANONYMOUS`, so untouched chunks cost nothing; on Windows the section is
pagefile-backed and its commit is charged once.

Per socket, as Linux: `SO_SNDBUF`/`SO_RCVBUF` default to 212992 and are set to twice the value
given (at least 4608 and 2304, at most twice 212992). A message is charged 256 bytes plus its
chunks (1 KiB each) to its sender's bytes in flight until it is read or dropped.
`SO_SNDBUFFORCE`/`SO_RCVBUFFORCE` set the same sizes past that ceiling (twice the value, at most
`INT32_MAX`) and need `CAP_NET_ADMIN` in the initial user namespace (`kernel_cred_capable`), else
`EPERM`.

The boolean `SOL_SOCKET` options an AF_UNIX socket only keeps and reports back (`SO_DEBUG`,
`SO_REUSEADDR`, `SO_DONTROUTE`, `SO_BROADCAST`, `SO_KEEPALIVE`, `SO_OOBINLINE`, `SO_NO_CHECK`:
`KERNEL_UNIX_SOCK_FLAGS`, option n as bit n) are bits of
`KernelTransportEndpoint.sock_flags`, in the endpoint's shared record, so every process holding
the socket reads what one set. `kernel_unix_sock_flag` reads and sets one under the endpoint's
lock, as every other field of the record. Setting `SO_DEBUG` to nonzero without `CAP_NET_ADMIN`
is `EACCES`, as Linux. `SO_REUSEPORT` and `SO_PRIORITY` are accepted and not kept.

`TIOCOUTQ` reports this send-buffer charge. `FIONREAD` reports all queued payload bytes on stream
and seqpacket sockets, and the next packet's length on datagram sockets. A listening socket
returns `EINVAL` for `FIONREAD`.

- **stream**: a send waits (or `EAGAIN`, or a partial count) while the sender's bytes in flight
  are at least `sndbuf`; it is writable for `poll` when they are at most a quarter of it. A
  send appends to the queue's last message when that has the same credentials and carries no
  files and the call carries none either; otherwise it is a message of its own. A receive
  gathers across messages, but stops before one whose credentials differ from the first one's,
  and after one that carried files. `MSG_WAITALL` waits for the whole length.
- **seqpacket** and **dgram**: one message per send; larger than `sndbuf - 32` is `EMSGSIZE`.
  A send waits (or `EAGAIN`) while the receiver holds more than 10 messages (Linux's
  `max_dgram_qlen`) or the sender's bytes in flight would pass `sndbuf`. A receive takes one
  message; a short buffer truncates it (`MSG_TRUNC`), and the rest is gone.

## 3. Endpoints

States: `UNCONNECTED`, `LISTENING`, `CONNECTED` (with a peer), `EMBRYO` (a server end on a
listener's accept queue), `CLOSED` (no holder and nothing in flight; kept only while messages it
sent still charge it, so that their sender's name and charge stay valid, as a Linux `skb` keeps
its socket).

- `socketpair`: two connected endpoints, each with the other's and its own credentials.
- `listen`: an unbound socket is `EINVAL` (Linux does not autobind on listen); the backlog is
  clamped to 4096 (`somaxconn`); the listener's credentials are captured.
- `connect` (stream, seqpacket): the name is looked up (section 4). A pathname to an incompatible
  socket type returns `EPROTOTYPE`. A missing endpoint or one without a listener returns
  `ECONNREFUSED`. An embryo is made, connected to the
  caller, with the caller's credentials as its peer's, and queued on the listener; the caller
  is connected at once, with the listener's credentials. A full accept queue waits, or
  `EAGAIN` for a non-blocking caller (Linux's answer for `AF_UNIX`).
- `accept`: takes the first embryo, which becomes an ordinary socket; its name is the
  listener's (`getsockname`), its peer credentials the connector's.
- `connect` (dgram): sets the default destination (`AF_UNSPEC` dissolves it). A datagram to a
  socket connected elsewhere is `EPERM`; to a closed one `ECONNREFUSED`.
- `shutdown`: `SHUT_RD`/`SHUT_WR` set the bits on the socket and the matching bits on a
  connected peer, as Linux's `unix_shutdown`.
- Last close: the receive queue is dropped (its files released); a connected peer gets both
  shutdown bits, and `ECONNRESET` as its pending error when the closing socket had unread data
  or was an embryo, so that the peer's next read, once its own queue is empty, fails with
  `ECONNRESET`, and later reads return 0. A listener's embryos close with it. Writes to a
  closed or shut peer are `EPIPE` with `SIGPIPE`, unless `MSG_NOSIGNAL`.
- Readiness follows `unix_poll` and `unix_dgram_poll`: `EPOLLERR` for a pending error,
  `EPOLLHUP` when both directions are shut (and for an unconnected stream socket),
  `EPOLLRDHUP | EPOLLIN` when reading is shut, `EPOLLIN` with data or embryos, `EPOLLOUT` as
  in section 2.

## 4. Names

An ordinary open of a socket through `/proc/PID/fd/N` returns `ENXIO`. A following `O_PATH`
open keeps the inode metadata without keeping the socket endpoint open. With `O_NOFOLLOW`, an
`O_PATH` descriptor names the proc symlink itself; `readlinkat` on it resolves the FD slot.

- **Pathname**: `bind` makes the node with the mount's `mknod(S_IFSOCK | mode & ~umask)` through
  `kernel_path_resolve` (`EEXIST` is `EADDRINUSE`), then records the node's identity (`st_dev`,
  `st_ino` from `stat`) and the path as given in the endpoint, and enters it in the name index.
  `connect` and `sendto` resolve the path (following links), require a socket node
  (`ECONNREFUSED` otherwise; a missing path is `ENOENT`), write permission on it (`EACCES`), and
  look the identity up. On tmpfs and overlay the identity is the inode; on a host directory
  mount it is the host's inode of a socket-type entry made with the host's `mknod`, which is a
  plain file-system entry the host never binds (Linux allows it unprivileged; on a host that
  refuses `mknod(S_IFSOCK)`, `bind` fails with that error). A removed node leaves the socket
  bound but unreachable, as on Linux. The index holds no reference: a closing socket leaves it.
- **Abstract** (leading NUL) names, and **autobind** (`bind` with only the family, and a
  `connect` or `sendto` of an unbound socket with `SO_PASSCRED`): the name bytes are in the
  endpoint. The name index requires both the bytes and socket type to match. Different types can
  bind the same bytes, and lookup without a matching type returns `ECONNREFUSED`. Autobind takes
  the next free five-hex-digit name for the endpoint's type.
- `getsockname` gives the name as bound (`sizeof(sa_family_t)` when unbound); `getpeername`
  the peer's (`ENOTCONN` without one); `recvfrom` of a datagram the sender's name, or a length
  of 0 when it has none.

## 5. Credentials

`kernel_unix_credentials(KernelUnixCredentials *out, int real)` (core/net/unix.c) is the only
place that reads who the caller is: the guest pid from the process (`KernelProcess.pid`), and the
calling thread's credentials (`kernel_cred_current()`, refactor/15-credentials.md): its effective
uid and gid, or with `real` its real ones. `kernel_unix_credentials_allowed` beside it checks what
a sender claims. (Until the credentials work merged, uid and gid were the process's
`guest_effective_uid()`/`gid`; the merge changed only these two functions.)

- Peer credentials (`SO_PEERCRED`) are the effective ids, as Linux's `sk_peer_cred`, captured at
  `socketpair`, `listen` and stream or seqpacket `connect`, and handed over at `accept`.
  Queries on endpoints without a captured peer identity return PID 0 and UID/GID `-1`.
- The queue records whether credentials were captured when the message was sent. The sender's
  real IDs are captured if either endpoint has `SO_PASSCRED` enabled or the receiver is awaiting
  `accept`. A sender can also supply `SCM_CREDENTIALS`: its own pid (else `CAP_SYS_ADMIN`), one
  of its real, effective or saved uids (else `CAP_SETUID`) and gids (else `CAP_SETGID`);
  otherwise `EPERM`, as in Linux's `scm_check_creds`.
- A receiver with `SO_PASSCRED` gets the queued credentials, or PID 0 and overflow IDs for a
  message without credentials. A stream read with `SO_PASSCRED` stops at a credential boundary,
  including a transition between a message without credentials and one with credentials.
- Files in flight are charged to the actual sender's user, independently of the credentials
  attached to the message.
- All ids are guest ids; no host id reaches a queue.

## 6. Files in flight (`SCM_RIGHTS`)

A right is a reference to an open file description, moved into the queue at send and out of it
at receive.

What a right is, and how each kind of file is taken from the sender and installed in the
receiver, is `core/net/file_right.{h,c}` (`KernelFileRight`, `kernel_file_right_take`,
`kernel_file_right_install`), not AF_UNIX's: Binder's `BINDER_TYPE_FD` and `BINDER_TYPE_FDA`
carry the same rights (refactor/43-android-devices.md), as Linux's binder and `SCM_RIGHTS` both
carry a `struct file`. What keeps a right alive while it travels stays the carrier's. Here it is
the queue: the endpoint's in-flight count and the collector, `kernel_object_inflight_take` of the
description at send, the receiver's receipt while it installs (`kernel_unix_right_drop` lets go
of it, and of the broker's hold unless the install's fetch took it). A Binder transaction holds
each right by itself from the send to the delivery (`kernel_file_right_hold`: the endpoint for
`KERNEL_TRANSPORT_OWNER_PID`, the description in flight), installs it while that hold stands and
then lets go (`kernel_file_right_release`, which reaps a description that ended in flight as a
dropped queue does).
An `SCM_RIGHTS` header with fewer bytes than one descriptor contributes an empty list. The
payload is sent normally and an empty list does not end a stream read.

| Kind of file | How it travels |
| --- | --- |
| an `AF_UNIX` socket | by reference: the endpoint's in-flight count rises at send; at receive it becomes a hold of the receiving process, under the lock, so it never drops to zero in between |
| a host file (`GUEST_FILE_NATIVE`: host files, host pipes, host directories) | through the broker: at send the broker takes a copy (`HOLD`) and the right records the hold; at receive the receiver takes its own copy (`FETCH`, with release unless `MSG_PEEK`) and wraps it as an open file (`Instance.open_handle`). The sender may have exited meanwhile. A host directory's position is the host descriptor's, which both copies share: on a Linux host the listing reads no further ahead than the guest asks (`KernelListingSource.tell`, `core/fs/listing.h`), so that it stays the guest's; macOS and Windows still read ahead, and a receiver starts where the host's position is, past what the sender was given |
| a directory of an overlay (the root of `--root PACK`, of `--upper DIR`) or of an index (`--root PACK:ro`, `DIR:immutable`, `-v ...:immutable`) | 它没有宿主描述符（层可能在内存里：包、实例的 tmpfs），节点归各自进程所有：作为共享的打开文件描述传递（`KERNEL_REMADE_BY_MOUNT`，`core/task/shared_file.h`）。第一次共享时，位置和状态标志移入实例 tmpfs 的一段生成文本（`kernel_text_share_directory`，`core/fs/kernfs.h`），文本里写着这个目录：它在文件系统里的路径、最底层的设备号和 inode、O_PATH，以及它当时的 `fstat`（已删除时 nlink 为 0）。之后每次发送（`SCM_RIGHTS`、exec 的移交）发送方都把这段文本就地重写为目录**现在**的路径和状态：overlay 里能移动的目录都有上层，上层知道它现在在哪（`path_now`）：上层的 `describe` 给出它现在的名字（实例 tmpfs 对已删除的给 `ENOENT`，主机目录给最后的名字加宿主的 " (deleted)"），是否已删除则问上层的 `stat`（nlink 为 0），不从名字字符串猜：名字本身以 " (deleted)" 结尾的活目录照常按名字找到。`KernelFsOps.describe` 本身的约定不变：`core/fd/files.c` 从已删除的目录（工作目录、dirfd）解析 ".." 时也用它，已删除的主机目录仍有它最后的路径，".." 照常回到父目录（同 Linux；`rights` 的 `removed-dotdot`）。不必等本进程的目录项缓存听说改名。接收方同一文件系统的挂载（`KernelFsOps.owns`、`.adopt_description`）按路径重新打开并核对身份；找不到时仍然交付一个“已不在原处”的目录：`fstat` 给发送时的状态（nlink 0），`getdents` 和 `*at` 调用给 `ENOENT`（同 Linux 的 `IS_DEADDIR`），位置和标志照常共享；所以 exec 移交过了不归点之后也不会因它失败。已删除的目录这样交付，同 Linux。**在途中被改名的目录不同于 Linux**：发送之后、接收之前（或 exec 移交之后、新程序取用之前）被改名，接收方按发送时的路径找不到，收到的也是这样一个“已删除”的目录，而 Linux 上它仍是那个目录，可以列表和查找（90-known-defects.md，“Directories in flight: what is left”）。位置的含义见下文“目录的位置” |
| regular files on the instance tmpfs, including memfd | the right names the same open description used by fork. It keeps the inode and its original name alive and shares offset and status flags across all holders |
| Internet sockets on macOS | the broker holds the data handle together with a reference to the instance socket description. The receiver reuses its existing wrapper or adopts the handle with that description. Marks, UID/tag bindings and guest names stay shared even if the socket was created after fork |
| TCP listeners, established TCP and UDP on Windows x64 | the right names the instance's socket description. The broker pins a Winsock data socket under that ID and duplicates it for an authenticated receiving worker. UDP control socket pins are separate |
| eventfd, timerfd and tmpfs FIFO ends | the right owns an instance open description reference. The receiver sees the existing counter, timer or pipe end and its readiness |
| epoll with instance-backed watches | the right owns the epoll description. The interest list and edge or one-shot state stay in the instance, so the receiver can wait using the epoll FD alone. An epoll with process-local watches returns `EOPNOTSUPP` |
| generated files and directories (`core/fs/kernfs.c`, "Generated text"): procfs's, sysfs's and tracefs's, `/etc/hosts`, `/etc/resolv.conf` and `/etc/hostname` (`KERNEL_BUILTIN_IDENTITY`), the GPU's manifests | as their open file description (`KERNEL_REMADE_BY_MOUNT`, `core/task/shared_file.h`): the right carries the key of the mount that made the file and its identity, the text moves into the instance the first time a second process holds the description, and the receiver's mount of that key makes the file again around it (`KernelFsOps.adopt_description`), so offset and flags are shared. The identity files and the manifests are files a file mount serves (`core/fs/filemount.h`) through a generator that knows no mount: the mount claims the file at open (`kernel_blob_claim`), so that it answers `owns` and `adopt_description` for it as procfs does for its own. Before that claim `sendmsg` refused them with `EOPNOTSUPP`, and Wine's server killed the process that had opened `/etc/hosts` (`tests/linux/scm_files.c`, check L) |
| `core/pipe.c` pipes, procfs's writable files (the `/proc/sys` settings of `proc_sysctl_ops`: `vm/mmap_rnd_bits`, `net/ipv4/tcp_rmem`, eth0's `disable_ipv6` and the rest of `sysctl_names` in `core/fs/procfs.c`; `/proc/PID/oom_score_adj`; `uid_map`, `gid_map` and `setgroups`), `/dev/fuse` and FUSE files | refused with `EOPNOTSUPP` (the whole message is refused, nothing is sent). signalfd travels as a file of shared status (`core/fd/shared_status.h`), netlink sockets as the instance's records (`core/net/netlink.c`), and inotify's stand-in is an eventfd (`core/sys_misc.c`), which travels as one |

### 目录的位置

一个打开目录的描述被多个进程持有时，位置只有一个（Linux 的 `f_pos`），每次 `getdents` 都在
Linux 的 `f_pos_lock` 下读完再移动它。这里：

- 主机目录：位置就是宿主描述符的偏移，宿主内核串行化；Linux 宿主上列表不超前于 guest 的请求
  （`KernelListingSource.tell`）。macOS 和 Windows 仍一次读一批、超前（`core/fs/listing.c`），
  接收方从宿主位置开始，跳过发送方已预读但未交给 guest 的名字：已知缺陷，见
  90-known-defects.md。
- overlay 和 index 的目录：位置是生成文本的偏移。`getdents` 读出位置、生成记录，再用
  `kernel_text_move`（tmpfs 描述偏移上的比较并交换，`kernel_tmpfs_text_move`）把它从读到的值
  移到新值；期间别的进程动过就从新位置重来。`lseek` 是描述上的一步。这样两个进程同时读，每个
  名字只被其中一个读到一次。
- index 的内容不可变，位置是条目序号，每个进程的列表一样。
- overlay 的合并目录：每个进程各自列表（节点归进程所有，没有共同的内存放 Linux 那样挂在
  struct file 上的 `od->cache`）。所以位置不能是“列表里的第几个”：另一个进程的列表早于或晚于
  一次增删，序号就指向别的名字，未动过的名字会被跳过或读两遍。位置因此是名字的 cookie
  （`name_cookie`：名字的 64 位散列映到 2 到 2^62+1，同 ext4 的散列 `d_off`）：列表按 cookie
  排序，位置 p 表示“cookie 不小于 p 的第一个名字”，条目的 `d_off` 是 cookie + 1。不论两次读
  之间增删了什么，每个进程里同一位置指同一处，未动过的名字只读到一次。两个名字 cookie 相同时，
  一次 `getdents` 不会在它们之间结束，除非这组名字从该次调用的第一条开始且装不下（同 ext4 的
  冲突，概率约 n²/2^63）。
- 倒回：Linux 的 overlayfs 在位置 0 上重新列表（`ovl_iterate`），之后每个持有者读到的都不早于
  这次倒回。这里生成文本的头部有一个倒回计数（`DirectoryHeader.rewinds`，`core/fs/kernfs.c`）：
  任何持有者从位置 0 读都重新列表，它把位置从 0 移走的那一步在实例 tmpfs 的锁下同时把计数加一
  （`kernel_text_move`，`kernel_tmpfs_text_move`）；每个进程记下自己的列表是在哪个计数时取的，
  读时计数不同就先重新列表。`kernel_text_move` 把位置和计数一起比较并交换，所以一次读不会把
  位置移过别人的倒回。几个持有者同时从位置 0 读时，只有一个的移动成功，其余的从它留下的位置
  接着读（同 Linux 的 `f_pos_lock` 下依次读），互不作废：早先每次从 0 读都先把计数加一，同时从
  0 读的持有者互相作废对方的列表，2000 个名字的目录、每个进程 200 次 `lseek(0)` 加一次
  `getdents64`，8 个进程要 26 秒（4 核）；现在随进程数线性增长。于是一个持有者倒回后，另一个持有者不会再从倒回之前的列表
  读出已删除的名字。只是接着另一个持有者留下的位置读时不重新列表（保留的名字仍在原 cookie
  处）：这期间新建的名字可能读不到，POSIX 对 opendir/rewinddir 之后增删的名字不作规定。
  `lseek` 到 0 只丢掉本进程的列表，计数在接下来从 0 读时加。
- 状态标志：`F_GETFL` 给 Linux 的 `f_flags`：打开时的访问方式和标志，去掉 `O_CREAT`、`O_EXCL`、
  `O_NOCTTY`、`O_TRUNC`、`O_CLOEXEC`，加上 64 位 Linux 的 `O_LARGEFILE`；`O_DIRECTORY` 只在
  打开时给了才有；`O_PATH` 打开的只留 `O_PATH`、`O_DIRECTORY`、`O_NOFOLLOW`
  （`kernel_directory_status_flags`，`core/fs/kernfs.c`）。`F_SETFL` 同 Linux 的 `setfl`，只改
  `O_APPEND`、`O_NONBLOCK`、`O_NOATIME`，目录上的 `O_DIRECT` 为 `EINVAL`
  （`kernel_text_directory_set_flags`）；实例 tmpfs 的文件上同样只改这三个
  （`core/fs/tmpfs.c` 的 `file_set_flags`）。`O_ASYNC` 从不设上：Linux 的 `setfl` 把 `FASYNC`
  留给文件的 `->fasync`，目录没有，所以这样的目录（以及生成文件、eventfd、timerfd、signalfd、
  epoll）标 `KernelFileOps.no_fasync`，`F_SETFL` 不设它，`FIOASYNC` 设它为 `ENOTTY`
  （`core/fd/sys_file.c`、`core/fd/fasync.h`）。打开时同 Linux 的 `do_open`、`may_open`、
  `do_dentry_open`：写、`O_TRUNC`（即使 `O_RDONLY`）、`O_CREAT` 为 `EISDIR`，再是 `O_DIRECT` 为
  `EINVAL`（`kernel_directory_open_error`）；只读挂载上目录也先是 `EISDIR`，其余才是 `EROFS`
  （`core/fd/sys_file.c` 的 openat，对所有只读挂载）。check L 在 `--upper`、`:immutable`、包、
  包加 `--upper`、包 `:ro` 下把 `rights` 打印的 `root-flags`（含这些打开方式和 `O_ASYNC`、
  `O_SYNC` 的 `F_SETFL`）、`directory-flags` 行与本机输出逐字比较。主机目录的标志还有不同
  （90-known-defects.md）。

**快照。** 读到中途的 overlay 目录的位置是 cookie，记录的版本为 1（11-snapshot.md，
“打开的文件”）：早先的 vmia 写的版本 0 记录里是序号，恢复时换成同一处的 cookie，换不准就拒绝，
早先的 vmia 拒绝版本 1 的记录。

**macOS。** `KernelFsOps.owns` 现在认出 overlay 和 index 的目录，所以 `personality/darwin/syscall.c`
的 `darwin_file_mount`（`fstat`、`fstatfs`、`fgetattrlist`、`getattrlistbulk` 的设备号、卷和 FSID）对这样的目录
直接找到它的挂载，不再先调 `kernel_files_describe_file_mount`。按代码，两条路找到同一个挂载：
overlay 和 index 对自己的目录的 `describe_file` 总是成功（已删除的给 “… (deleted)”），而且都按
`bind_mount_id` 选挂载；只是 `darwin_file_mount` 跳过已分离（`umount -l`）的挂载，那时调用方仍
回到 `describe_file_mount`，同以前。只编译过，没有在 macOS 上运行。

Receive installs the files in order while `msg_controllen` has room for their descriptors
(after `SCM_CREDENTIALS` when that is delivered); the rest are released and `MSG_CTRUNC` is set.
If the control buffer fits the credential header but only part of the payload, `cmsg_len`
reports the bytes copied. `msg_controllen` includes alignment padding within the available
space. A missing control buffer reports `MSG_CTRUNC` when `SO_PASSCRED` is enabled.
`MSG_PEEK` installs copies and leaves the message's rights in place. `MSG_CMSG_CLOEXEC` makes
the descriptors close-on-exec.
An AF_UNIX `recvmsg` with zero payload capacity still receives the head message's control data.
The stream's bytes stay queued. Datagram and seqpacket receives consume the packet and report
`MSG_TRUNC` if it held data.

`SO_RCVTIMEO` and `SO_SNDTIMEO` live in the endpoint, so every holder sees the same options.
Guest timeval validation, deadline calculation and signal restart rules are shared with
TCP and UDP. AF_UNIX waits on its queue notifications. A negative second gives the queue one
attempt, while a zero timeval gives it an unbounded wait.

`SO_RCVLOWAT` belongs to the endpoint. On a stream, a consuming blocking read waits for the smaller
of the configured value and the requested length, unless EOF, an error, or a control-message
boundary finishes the read. `MSG_WAITALL` uses the requested length. A peek returns at the
currently queued tail and leaves the bytes queued. AF_UNIX readiness reports any queued message.
Datagram and seqpacket reads receive one packet regardless of the stored low-water value.

For core-backed AF_UNIX sockets, `recvmmsg` holds the open file description for the batch and
uses the same single-message receive path for each entry. `MSG_WAITFORONE` switches later entries
to nonblocking mode. Linux checks the monotonic timeout after each successful receive. An error
after partial success becomes the socket's pending `SO_ERROR`, except for `EAGAIN`.

**Lifetimes.** A right is released when the message is read, or dropped with the queue that
holds it (its socket closed, its process gone, a collection). Releasing an endpoint right lowers
its in-flight count, which may close the endpoint; releasing a host right sends `RELEASE` to
the broker. The broker's copy lives from `HOLD` until `FETCH` with release or `RELEASE`; it dies
with the broker, which is the instance. An instance-backed right owns an object reference
while queued. During receive, core takes a temporary reference under the receiver's
PID before releasing the queue reference. The receiver installs an alias of its existing local
description or opens a local wrapper by ID. After the last open, queued or temporary reference
goes, the broker releases a socket's pins, epoll frees the description's interest slots, or
tmpfs reaps a regular description's inode and directory entry references on its next operation.

**Limits.** Per user, as Linux's `too_many_unix_fds`: an unprivileged sender whose user already has
more rights in flight than its soft `RLIMIT_NOFILE` gets `ETOOMANYREFS`. The message's own rights
are counted after the check, so a sender at a soft limit of 0 still sends one message, and one at 1
sends two rights in one message (`attach_rights`). The count is per user within the instance
(`users` of the area), and falls when a message is received (`take_rights`), as Linux's falls in
`recvmsg` (`unix_detach_fds`), not when the receiver closes what it got. Linux's is per user on the
whole machine: every process of the user shares it, and others of the user's (a CI runner's other
jobs, check L's other tests such as `memfd_many`) move it by thousands within a millisecond, so
`tests/linux/nofile_inherit.c` (`rights`) checks the boundary only where the count is its own.
Natively that is as root: a child takes a uid no process has (47731 on, found free in `/proc` once
it has it), and senders at `{0, 0}` and `{1, 1}` must get exactly Linux's answers (at `{0, 0}` one
goes and the next is refused; at `{1, 1}` two go, in one message or two, and the next is refused;
a descriptor another process of the user left in flight before it ended counts against the next
sender; after a message of two is received a sender at `{0, 0}` sends one again), while the
receiver keeps everything it got open. Linux's count is the kernel's uid's, and `/proc` shows only
its PID namespace's processes and those below it, so the uid is proved free only in the initial
PID namespace (`/proc/self/ns/pid` is `PROC_PID_INIT_INO`'s; `NSpid` and `/proc/1/ns/pid` are seen
from the namespace `/proc` was mounted for and do not tell), with `/proc` that namespace's and not
hiding other users' processes. Where the uid cannot be taken (unprivileged, or unmapped in a user
namespace) or proved free (in a container), the native run says that it skipped the boundary and
why (an earlier form measured the user's count and checked relative to it, in up to 8 attempts:
interference comes in bursts of about a millisecond, which fail all 8 together). Under vmia
(`alone`: check L's `shadow-nofile_inherit`, check V) it is checked always, as a uid of its own
where the guest is root (root is not bounded), else as the caller. A count refused at the limit
rather than above it, one refused only one above, one never lowered at receipt, one lowered only
when the receiver closes what it got, one lowered once a message rather than once a descriptor and
one kept per sending process each fail it. The exact boundary is also pinned by
`tests/core/test_unix.c`.

**Cycles.** An endpoint with no holder and rights in flight is a candidate. Whenever an
endpoint's last holder goes while any endpoint right is in flight, the area is collected as
Linux's `unix_gc` does: every candidate's count is its in-flight count; each right sitting in a
candidate's queue (its own, or an embryo's on its accept queue) lowers its target's count; a
candidate with a count left is reachable from outside, and so is everything in its queues,
transitively; the remaining candidates' queues are emptied, which releases their rights and
closes them. All of it is in one area, under one lock: no process needs to take part.

## 7. Blocking, poll and epoll across processes: `core/wake.{h,c}`

A thread sleeping in one process must wake for a change made by another. The primitive:

```c
typedef struct {
    _Atomic uint32_t in, out;   // bumped by every change readers / writers care about
    _Atomic uint64_t watchers[KERNEL_WAKE_DOORBELLS / 64]; // processes that may be waiting
} KernelWakePoint;              // lives in shared state (an endpoint, a channel)

typedef struct {
    _Atomic int32_t pid; uint32_t reserved;
    int64_t host;               // where the host's wake goes
    _Atomic uint32_t ring;      // bumped for each notification to this process
    _Atomic uint32_t sleeping;  // its relay sleeps on `ring`
} KernelWakeDoorbell;           // KERNEL_WAKE_DOORBELLS = 1024 (one per process, as pid slots)
```

- A process's view (`KernelWake`) owns a doorbell, taken at its first arm, and **local
  watches**: a `KernelWakeWatch` per shared object the process has open, with the
  `KernelWaiterQueue` that its blocking calls, `poll` and `epoll` sleep on as on any kernel
  object (`KernelFileOps.wait_queue`).
- **Arm** (`kernel_wake_arm`): a call that finds its object not ready, after its waiter is on
  the local queue, sets its process's bit in the point's watchers. `kernel_file_read`, `poll`
  and `epoll` all look at readiness after subscribing, so arming in `poll_mask` and in the
  failed attempt closes the race.
- **Notify** (`kernel_wake_notify(point, events)`): bumps `in` and/or `out`, then for every
  watcher bit: in its own process it wakes the local watch's queue directly (no hop); for
  another process it bumps that doorbell's `ring` and, when its relay sleeps, calls the host's
  `wake`.
- **Relay**: one host thread per process (started at the first arm, again in a fork child),
  sleeping on its doorbell through the host's `wait`. On each ring it walks the local watches:
  a watch whose point moved since it last looked has its queue notified (`IN|HUP|RDHUP|ERR`
  for `in`, `OUT` for `out`, so that edge-triggered epoll sees the right side); a watch whose
  queue is empty has its bit cleared (a later waiter arms again).
- The ring and the relay's sleep are a Dekker pair on `ring` and `sleeping` (sequentially
  consistent), so a notification between the relay's look and its sleep is never lost, and a
  busy relay costs the notifier no host call.
- **One setup per process.** A process's doorbell is set up once, by whichever thread uses it
  first: two threads can come at once (the Linux worker's main thread registers the signal
  receiver, `kernel_wake_set_receiver`, while its snapshot peer thread arms its first wait), and
  the one that gets the lock second finds it set up and leaves it. Setting it up again cleared
  `sleeping` under the relay the first had started, which by then could be asleep: a ring then
  saw a relay awake, did not wake it, and a signal queued for the process waited forever (a
  SIGKILL that did not kill, in about one host process in fifty under load; `test_wake`
  `check_doorbell_taken_once`).
- **Which host process a doorbell answers for.** A signal sent to another process is queued in
  the process table and rings the doorbell of the host process that runs its receiver
  (`kernel_wake_ring_host`), which is found by the doorbell's `host`. The table says which host
  process runs a process, and the doorbell follows it: when `kernel_ptable_set_host` moves a
  process to another host process, the table's `rehost` (`kernel_wake_rehost`) gives its doorbell
  the new `host` and rings it, so the relay takes what was queued meanwhile; and a doorbell taken
  while the table still named the old host process reads the table again once it is published.
  The case is a vfork child's execve: its new host process can take a doorbell before its parent's
  table entry names it, and the doorbell then stood under the parent's host process, so a SIGKILL
  sent to it was queued and never taken (`vfork-exec-cloexec` in `tests/linux/smoke.c` hung in
  its `waitpid`).

`KernelWakeHost` provides `wait(word, seen, timeout_ms)` for the relay, `wake(host, word)`, and
`thread(run, argument)` (a host thread that takes no guest signals). The host readiness publisher
uses the relay's timeout while it has subscribed host descriptions to check. [Object scope](21-object-scope.md)
describes how those results reach epoll waiters.

| | Linux | Windows | macOS |
| --- | --- | --- | --- |
| wait / wake | `FUTEX_WAIT`/`FUTEX_WAKE` on the doorbell's `ring` (a shared futex) | a named auto-reset event per process (`elfrun-wake-<pid>`); the relay is its only waiter; `wake` opens it once per process and keeps the handle | `os_sync_wait_on_address`/`os_sync_wake_by_address_all`, shared, on the doorbell (`host/darwin/instance_shared.c`, macOS 14.4) |
| thread | `pthread`, every signal blocked | `CreateThread` | |

### 7.1 Direct sleeps: one wake-up, not two

The relay costs every cross-process wake-up a second host wake-up: the notifier wakes the relay,
and the relay wakes the sleeper. A Windows program under Wine pays it twice per call to the Wine
server (a request down a pipe to the server's `epoll_wait`, a reply up another to the caller's
`read`), and makes thousands of such calls a second. So a guest thread that parks for points of
the instance's (core/event/park.c, `direct`) sleeps where the notifier wakes it itself:

- **Slots.** Each doorbell has `KERNEL_WAKE_DIRECT` (4) slots (`KernelWakeDirect`): `key`, `seq`,
  `sleeping`. A key names a point by its offset in the instance's memory plus 1 (the memory is laid
  out alike in every process, `kernel_wake_set_shared`); `KERNEL_WAKE_DIRECT_ANY` is any point.
- **The sleeper** (`kernel_wake_direct_wait`): a park whose queues are watches' queues of one point
  (a blocking `read` or `write` of a pipe, a `recv` of a socket), and maybe queues of its own
  process, claims a free slot with that point's key; one on several points (`epoll_wait`, `poll`,
  `select`) claims one with ANY. Not a park that also waits for host resources (`wait_native` with
  natives), a word (futex), or that runs on a scheduler (M:1, M:N). It sets its blocker's wake
  callback to wake the slot, and sleeps on `seq` through the host's `wait_ns` (Linux: a shared
  `FUTEX_WAIT` through the thread's host call). A kick of the thread (a signal's, a freeze's, the
  engine's for a safe point) ends that futex wait with `EINTR`, `wait_ns` says so, and the direct
  wait ends with it, as a kick ends `kernel_blocker_wait_interruptible`'s: the thread goes back
  through its call's return and the call parks again, instead of sleeping on until the slot's
  4 ms are up. Whatever else ends a park (a notification from its own process, the relay's,
  `kernel_task_interrupt`) signals the blocker, whose callback wakes the slot.
- **The notifier** (`kernel_wake_notify`), for each watcher of another process: a slot of that
  doorbell with the point's key, else one with ANY, is taken with a compare-and-swap to
  `KERNEL_WAKE_DIRECT_TAKEN` and the point's key; `seq` is bumped and, if the sleeper sleeps, the
  host wakes it (`FUTEX_WAKE` on `seq`). The doorbell does not ring: the relay's part for that
  point is handed to the sleeper. Without a slot to take it rings, as before.
- **The handover.** The sleeper gives its slot back (an exchange to 0) and, if a notifier took it,
  does what the relay's pass would have done for that point (`notify_local`): every queue of the
  point in its process hears of it, its own blocker's among them, and another thread's that sleeps
  on its blocker. Its park then ends, or it claims a slot again (a notification for the other
  direction of its pipe, or for another thread's point, does not end its wait).
- **The taker owns the ring's work.** A ring brings the relay's whole pass (`relay_pass`), not only
  the point's fan-out, so whoever takes a hand-off owns the rest of it: the signals and remote
  requests queued for the process have rings of their own (`kernel_wake_ring_pid`), never a point;
  the scheduler's notice has no direct sleeps; and the instance's service (the sampling of the
  host descriptors each process holds, `kernel_host_ready_sample`, section 7 of 07-instance.md),
  whose timer is the relay's own sleep and whose arming rings, is asked for by notifications of
  its point, `events->host_requests` (an `epoll_ctl` of a host descriptor, a process's end). A
  sleeper that takes one of those rings its own doorbell, so that the relay samples. Before this,
  the sleeper did only the point's fan-out, which no queue listens to: a child's `epoll_wait` on a
  host pipe that only its parent still held timed out while the parent polled two of the child's
  pipes with a 2 ms timeout (`pipe_wake host-service`, check L). The hand-off is not refused for
  that point: such notifications are rare, and the taker's ring costs the same as the notifier's.
- **A slot is held 4 ms at most** (`DIRECT_SPAN_NS`); the rest of a longer wait is the blocker's,
  as before, so threads that sleep for long do not keep the slots from the ones in a round trip.
  The callback's context lives in the process's `KernelWake` (`direct_sleeps`), not on the
  sleeper's stack: a signaler may call it just after the sleeper took it off its blocker.
- **Hosts.** A host says it can (`KernelWakeHost.direct`): Linux. Windows' `wake` sets a process's
  event, not a word, and macOS has not been run with it, so both keep the relay.

`--debug syscall-stats` (tracing.md) prints, with each thread's line, its doorbell's rings,
fan-outs and direct wake-ups. On Bambu Connect under Wine (AMD EPYC 9754 build machine) the Wine
server's process took about 70% of its cross-process notifications directly; the rest came while
it was busy, not sleeping, and rang as before.

A guest thread blocked in `recv`, `send`, `accept` or `connect` sleeps on its
`KernelThreadBlocker` with the process locks dropped (`kernel_blocker_wait_interruptible`,
`EINTR` for a signal, `SO_RCVTIMEO`/`SO_SNDTIMEO` as deadlines): one host primitive serves all
of blocking, `poll`, `select` and `epoll`. Where the call may park (refactor/34-wasm.md, section
7), it parks instead: the park's waiter goes on the same watch (or on a borrowed one, kept by the
park), and the call runs again from the start. A stream send parks with what it sent and goes on
from there; a receive with what it took only where it writes guest memory directly (`recvmsg`,
`recvfrom`, and `read` and `readv` through the file's `read_guest`), keeping what the first part
said. A `sendmmsg` or `recvmmsg` parks in the message that waits, with the ones before it done
(`kernel_park_parts`); its run again goes on with that message. Without a host (`KernelWake.host` NULL: the ARM64
worker's private area), only same-process notification exists, which is all a process that
cannot fork needs.

**Death.** `kernel_instance_process_gone` frees the dead process's doorbell; bits left in points
cost a spurious ring at most.

**FUSE** (not done; 90-known-defects.md, FUSE). A channel (core/channel.h) would get a wake
point; `wake_receivers` would notify it, and a `/dev/fuse` description would watch it as a socket
does, so that `poll`/`epoll` on `/dev/fuse` wakes for a request from any process, and the
channel's process-local listener would go away. Today a blocking `read` of `/dev/fuse` wakes
from any process (the channel's event word), a `poll`/`epoll` only for a request from its own.

## 8. Fork, exec and death

Sockets are `KSCOPE_INSTANCE`. A process's open description of an endpoint is a hold
(`endpoint`, pid, count); the endpoint's holder count is the sum.

- `after_fork` gains two phases (`KERNEL_FORK_PREPARE` before the host fork, with the child's
  pid in `kernel_files_fork_child()`, and `KERNEL_FORK_ABORT` when the fork failed), so that
  the child's holds exist **before the child can run**: a child that closes its copy at once
  never races the parent. The child's own call (`KERNEL_FORK_CHILD`) resets its process-local
  state (local watches, the relay). The Windows x64 fork carries each socket as its endpoint
  reference in the fork snapshot (`kernel_unix_inherit`, `kernel_unix_adopt`).
- `execve` closes close-on-exec descriptors as for any file.
- `kernel_instance_process_gone(pid)` drops every hold of the pid (closing what only it held),
  frees its doorbell, and the in-flight files a closed queue held are released by whoever
  reports, the broker included (a broker calls its own hold table).

## 9. The broker's hold (13-broker.md)

Three operations, numbered after `IMPORT`:

| Operation | Request | Broker | Reply |
| --- | --- | --- | --- |
| `HOLD` = 2 | the requester's handle (`process` = the requester) | Linux: the descriptor travels with the request (`SCM_RIGHTS`), so it is the same open file description and needs no `pidfd_getfd`; Windows: `DuplicateHandle` from the requester into the broker | the hold's id (`handle`) |
| `FETCH` = 3 | the hold id; `reserved` bit 0: release too | Linux: a `dup` travels with the reply; Windows: `DuplicateHandle` into the requester | the handle |
| `RELEASE` = 4 | the hold id | closes its copy | 0 |

The hold table is the broker's own (`KERNEL_BROKER_HOLDS` = 32768 handles; `ENOBUFS` beyond; the
Linux broker raises its `RLIMIT_NOFILE` to the hard limit). Ids are never reused within an
instance. Members may fetch any hold of their instance (rule 1 of 13-broker.md: the instance is
the trust boundary).

`Instance` gains `hold_handle`, `fetch_handle`, `release_handle` (NULL without a broker) and
`open_handle` (the worker's host file wrapper, which the FUSE passthrough work added with the
same shape). FUSE's `BACKING_OPEN` holds the daemon's backing file instead of recording the
daemon's descriptor; `BACKING_CLOSE` releases it, and so does the connection's end (the last
`/dev/fuse` holder closes or dies: `sweep_backing` in core/fs/fuse/conn.c takes the holds of every
ended connection out of its record under the lock and releases them after it); a passthrough
open fetches it (`open_backing` in core/fs/fuse/fusefs.c, without release). The daemon may close
its descriptor, or exit, after registering (`tests/linux/fuse.c` closes it at once), which
removes the defect that the daemon's descriptor was the backing file.

### Signal-driven I/O

`F_SETOWN`, `F_SETSIG` and `O_ASYNC` (`fcntl`, or `FIOSETOWN`/`SIOCSPGRP` and `FIOASYNC` through
`ioctl`) are kept in the shared endpoint (`KernelTransportEndpoint.async`, for every domain the
transport carries, AF_UNIX and inet-local alike), changed atomically under the area's lock through
the file's `async_state` (`kernel_transport_async_state`): the record is the one every holder of
the socket reads. The signals go out at the end of the transport operation that caused them
(`kernel_transport_signal` collects, `kernel_transport_end` sends, outside the lock), as Linux's
`sk_wake_async`: `POLL_IN` to a receiver a message is queued to and to a listener a connection
comes to, `POLL_IN` to a peer whose reading side the other end shut, `POLL_HUP` to the peer of a
stream or seqpacket socket that is closed or shut both ways. Not sent: `POLL_OUT` when room comes
back, which Linux sends only to a writer that found none (`SOCK_NOSPACE`), which is not tracked here.

## 10. Snapshot

A single-process snapshot saves each `AF_UNIX` socket the process holds (`unix_snapshot`,
core/net/unix_socket.c, since 274880a9): its endpoint (type, state, shutdown, peer, credentials,
buffer sizes, timeouts, its name, and from record version 1 the `SOL_SOCKET` flags kept in
`KernelTransportEndpoint.sock_flags`) and the messages queued to it, and the restore makes them anew in
the instance's area. The version is in the kind word (`KERNEL_SNAPSHOT_KIND`) and in
`kernel_unix_snapshot_kind`, which the restore checks first; a version 0 record restores with no
flags set. It refuses, with a message naming the descriptor, what it cannot carry: a
message that holds descriptors in flight, a listening socket with connections not yet accepted, and
an endpoint in any other state than unconnected, listening or connected. check L `snapshot-unix`:
a `socketpair` with bytes queued in it, restored under the Linux worker, reads them (run on Linux
6.18 x86-64, 2026-12-11). Record version 2 adds the endpoint's signal-driven I/O state after the
flags (a u8, then `kernel_fasync_snapshot`'s record, `core/fd/fasync.h`, the same one the shared
pipe and the pseudo-terminal write), its owner found again by `kernel_fasync_restore_owner`. Not covered by a check: datagram and seqpacket sockets, a pair whose two
ends are both held, path bindings.

## 11. Tests

- `tests/core/test_wake.c`: arm/notify/relay in one process and across real processes over
  `MAP_SHARED` memory; a dead process's doorbell.
- `tests/core/test_unix.c`: the endpoint API in one process (stream merge rules, seqpacket and
  dgram boundaries, buffers, `ECONNRESET`, listen/connect/accept and backlog, names, autobind,
  credentials, rights and their collection, a dead holder) and across forked processes.
- `tests/core/test_broker.c`: the new operations' form and refusals.
- `tests/linux/unix.c`, run by `tests/linux/run.sh` with both engines and by
  `tools/wine_smoke.sh`: stream, seqpacket, dgram; pathname, abstract, autobind; connect and
  accept across fork; `SCM_RIGHTS` of a host file, a socket and a pipe; the sender exiting
  before the receive; `MSG_CTRUNC`; `SO_PEERCRED`; `SO_PASSCRED`; poll and epoll woken from
  another process; `ECONNRESET` and `EPIPE`; a ping-pong timing.
- `tests/linux/rights.c`, run by `tests/linux/run.sh` natively and under the worker with a host
  directory, a pack, a pack `:ro` (with a host directory `-v`), `--upper` over a host directory
  and over a pack, and an immutable host directory as the root, and by `tests/wasm/run.sh` (check
  V) on vmia.wasm: a child that inherited none of them receives a regular file of the root's own
  file system (twice, over a socketpair and over a pathname socket), a read-only file, a directory
  of the root (and once more with O_PATH), `/` read one entry into, both ends of a pipe, a socket,
  a memfd and an eventfd; reads, writes, `fstat`, `lseek` and `F_SETFL` through them and checks
  that the offset, the directory position and the status flags are one. 第二部分（另一个子进程）
  测在途中变化的目录：两个进程轮流各读几项、每轮之间删多建少（每个保留的名字恰好读到一次，
  所有名字至多一次），两个进程同时从同一位置读到底（并集恰为目录内容、无重复），在接收方和创建方
  各做一次 `F_SETFL` 并打印双方看到的 `F_GETFL`（`directory-flags` 行，与本机逐字比较），删除后
  再发送的目录（`fstat` 的 nlink 为 0、`getdents` 和 `openat` 为 `ENOENT`），接收方第一次收到后
  改名、再次发送的目录（按新位置找到，`fstatat` 其中的文件），读到中途后删掉未读的名字、由另一个
  持有者倒回并读几项、再接着读的目录（`rewound-elsewhere`：读不到已删除的名字），名字以
  " (deleted)" 结尾的活目录（`deleted-in-name`：接收方得到的是它，nlink 不为 0、能查找其中的
  名字），以及 `posix_spawn` 的程序继承一个已删除的目录和一个读到中途的目录（exec 的移交；位置
  相同，并接着移动），最后删掉工作目录（同时用一个 fd 打开着它）再 `chdir("..")`、
  `openat(fd, "..")`、`fstatat(fd, "..")`（`removed-dotdot`：都回到父目录）。两部分之间，
  `root-flags` 行打印以各种方式打开 `/.` 的 `F_GETFL`（写、`O_TRUNC`、`O_CREAT` 的 `EISDIR`，
  `O_DIRECT` 的 `EINVAL`），以及 `F_SETFL` 之后的结果（`O_ASYNC` 不设上）和 `O_DIRECT` 的
  `EINVAL`。`tests/linux/smoke.c` 的 `async-none`：eventfd、epoll 文件和 `/proc/self/status`
  上 `F_SETFL(O_ASYNC)` 不设上，`FIOASYNC` 设它为 `ENOTTY`。
- `tests/linux/pipe_wake.c` (check L, natively and under the shadow engine): direct sleeps (7.1)
  and what must hold whoever wakes the sleeper: nine threads of one process each sleeping for its
  own pipe (more than the slots), epoll and poll over pipes of six writers, a signal that ends a
  sleep with `EINTR` and one that restarts it (`SA_RESTART`), `poll` and `epoll_wait` timeouts, a
  writer later than a slot is held, two readers of one pipe, `SIGSTOP`/`SIGCONT` and `SIGKILL` of
  a sleeper; `host-service`, with stdin a host pipe written half a second later, a child's
  `epoll_wait` on it while only the parent holds it and polls in a direct sleep (the taker's ring,
  7.1); `rt` times round trips (the server in `read`, `epoll_wait`, `poll`, or `epoll_wait`
  with a TCP socket among its pipes). There is no assertion on the time: it is printed.
- A real program: python3 from an Alpine rootfs (`tests/linux/unix_demo.py`, run by
  `tests/linux/run.sh` when `VMIA_TEST_PYROOTFS` names one): a server on a path and a forked
  client, `SO_PEERCRED`, `socket.send_fds`/`recv_fds` of a pipe, and `socketserver`.

## 12. State

| Host | What works |
| --- | --- |
| Linux worker (both engines) | everything in sections 2 to 9: stream, seqpacket and dgram; pathname names on tmpfs, overlay and host directory mounts (the host's `mknod(S_IFSOCK)`), abstract names and autobind; connect and accept across fork; `SCM_RIGHTS` of host files, host pipes and sockets, the sender gone before the receive, and of every kind of file whatever the root is (`tests/linux/rights.c`: an overlay's and an index's directories, a pack's files, memfd, eventfd); `MSG_CTRUNC`, `MSG_PEEK`, `MSG_CMSG_CLOEXEC`; `SO_PEERCRED`, `SO_PASSCRED`/`SCM_CREDENTIALS`; cycles collected; `poll`, `select` and `epoll` woken from another process (`tests/linux/unix.c`; python3's `socket`, `send_fds`/`recv_fds` and `socketserver` with `tests/linux/unix_demo.py`) |
| Windows x64 worker (wine) | the same, but pathname sockets only in a file system that can hold a socket node: the process's own tmpfs (`/tmp`), not a host directory mount (`windows/dir_fs.c` has no `mknod`; `bind` there is `EPERM`). Abstract names work across processes. `wine_smoke.sh` runs `tests/linux/unix.c` with its pathname sockets in `/tmp` and `tests/linux/scope.c --inet-rights` for TCP and UDP socket transfer |
| Windows ARM64 worker | the same worker as x64 (06-hosts.md 6.5): linked only, never run |
| macOS | the same module on the instance's shared memory, its doorbells and its broker holds (`host/darwin/instance_shared.c`); pathname sockets in host directories are hostfs marker files (29-host-files.md 7.4). Compiled only: no Mac has run `tests/linux/unix.c` |

Performance (`tests/linux/unix.c pingpong 20000`, a socketpair stream between two processes,
1-byte round trips, then 64 KiB writes; x86-64 Linux host): native Linux 3.6 µs per round trip
and 13.5 GB/s; the Linux worker 33 µs and 3.1 GB/s with the shadow engine, 44 µs and 2.8 GB/s
with AOT. A round trip was two cross-process wake-ups, each a doorbell ring, a futex wake of the
relay thread and a local queue wake: two more thread hops than Linux's direct wake-up of the
sleeper. Since 7.1 a sleeper is woken directly. Interleaved runs in a container (Intel Xeon
@ 2.30GHz, 4 vCPU, a slow host wake-up): `unix pingpong 5000` native 20.5 µs, before 47.7 µs (2.3
times), after 28.1 µs (1.4 times); `tests/linux/pipe_wake.c rt` (64-byte requests and replies over
two pipes) native 18.9, 19.1 and 19.7 µs with the server in `read`, `epoll_wait` and `poll`,
before 48.5, 49.6 and 50.4 µs (2.6 times), after 22.7, 24.6 and 24.6 µs (1.2 to 1.3 times). On the
AMD EPYC 9754 build machine, idle, three interleaved rounds: native 6.9 to 8.9 µs, before 16 to
25 µs, after 9 to 15 µs; the spread there is the host's.

What is missing is in 90-known-defects.md, "AF_UNIX".

