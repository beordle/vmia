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
| right (a file in flight): kind, open flags, endpoint or broker hold, next | `KERNEL_UNIX_RIGHTS` = 4096 | `ENOBUFS`; per user beyond `RLIMIT_NOFILE`: `ETOOMANYREFS`; more than 253 in one message: `EINVAL` (`SCM_MAX_FD`) |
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
| a host file (`GUEST_FILE_NATIVE`: host files, host pipes, host directories) | through the broker: at send the broker takes a copy (`HOLD`) and the right records the hold; at receive the receiver takes its own copy (`FETCH`, with release unless `MSG_PEEK`) and wraps it as an open file (`Instance.open_handle`). The sender may have exited meanwhile |
| regular files on the instance tmpfs, including memfd | the right names the same open description used by fork. It keeps the inode and its original name alive and shares offset and status flags across all holders |
| Internet sockets on macOS | the broker holds the data handle together with a reference to the instance socket description. The receiver reuses its existing wrapper or adopts the handle with that description. Marks, UID/tag bindings and guest names stay shared even if the socket was created after fork |
| TCP listeners, established TCP and UDP on Windows x64 | the right names the instance's socket description. The broker pins a Winsock data socket under that ID and duplicates it for an authenticated receiving worker. UDP control socket pins are separate |
| eventfd, timerfd and tmpfs FIFO ends | the right owns an instance open description reference. The receiver sees the existing counter, timer or pipe end and its readiness |
| epoll with instance-backed watches | the right owns the epoll description. The interest list and edge or one-shot state stay in the instance, so the receiver can wait using the epoll FD alone. An epoll with process-local watches returns `EOPNOTSUPP` |
| signalfd, inotify, `core/pipe.c` pipes, procfs and sysfs files, `/dev/fuse`, FUSE files and netlink sockets | refused with `EOPNOTSUPP` (the whole message is refused, nothing is sent) |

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

**Limits.** Per user, as Linux: rights in flight beyond the sender's `RLIMIT_NOFILE` are
`ETOOMANYREFS`.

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
- A real program: python3 from an Alpine rootfs (`tests/linux/unix_demo.py`, run by
  `tests/linux/run.sh` when `VMIA_TEST_PYROOTFS` names one): a server on a path and a forked
  client, `SO_PEERCRED`, `socket.send_fds`/`recv_fds` of a pipe, and `socketserver`.

## 12. State

| Host | What works |
| --- | --- |
| Linux worker (both engines) | everything in sections 2 to 9: stream, seqpacket and dgram; pathname names on tmpfs, overlay and host directory mounts (the host's `mknod(S_IFSOCK)`), abstract names and autobind; connect and accept across fork; `SCM_RIGHTS` of host files, host pipes and sockets, the sender gone before the receive; `MSG_CTRUNC`, `MSG_PEEK`, `MSG_CMSG_CLOEXEC`; `SO_PEERCRED`, `SO_PASSCRED`/`SCM_CREDENTIALS`; cycles collected; `poll`, `select` and `epoll` woken from another process (`tests/linux/unix.c`; python3's `socket`, `send_fds`/`recv_fds` and `socketserver` with `tests/linux/unix_demo.py`) |
| Windows x64 worker (wine) | the same, but pathname sockets only in a file system that can hold a socket node: the process's own tmpfs (`/tmp`), not a host directory mount (`windows/dir_fs.c` has no `mknod`; `bind` there is `EPERM`). Abstract names work across processes. `wine_smoke.sh` runs `tests/linux/unix.c` with its pathname sockets in `/tmp` and `tests/linux/scope.c --inet-rights` for TCP and UDP socket transfer |
| Windows ARM64 worker | the same worker as x64 (06-hosts.md 6.5): linked only, never run |
| macOS | the same module on the instance's shared memory, its doorbells and its broker holds (`host/darwin/instance_shared.c`); pathname sockets in host directories are hostfs marker files (29-host-files.md 7.4). Compiled only: no Mac has run `tests/linux/unix.c` |

Performance (`tests/linux/unix.c pingpong 20000`, a socketpair stream between two processes,
1-byte round trips, then 64 KiB writes; x86-64 Linux host): native Linux 3.6 µs per round trip
and 13.5 GB/s; the Linux worker 33 µs and 3.1 GB/s with the shadow engine, 44 µs and 2.8 GB/s
with AOT. A round trip is two cross-process wake-ups, each a doorbell ring, a futex wake of the
relay thread and a local queue wake: two more thread hops than Linux's direct wake-up of the
sleeper.

What is missing is in 90-known-defects.md, "AF_UNIX".

