# FUSE inside the guest

Status: implemented on the Linux, Windows x64, and macOS ARM64 workers, with the amendments below;
what is still missing is listed in 90-known-defects.md ("FUSE"). Tests: `tests/core/test_channel.c`,
`tests/core/test_fuse_conn.c`, and the guest end-to-end test `tests/linux/fuse.c` (run by
`tests/linux/run.sh` and `tools/wine_smoke.sh`; the ARM64 guest test also passes under macOS HV and shadow).

The macOS `mmap` paths resolve `KernelFileOps.host_file` before asking for a native file
descriptor. A FUSE passthrough open therefore maps its backing file for both `MAP_PRIVATE` and
`MAP_SHARED`; mapping the FUSE descriptor itself has no host file and returns `ENODEV`. The
end-to-end test maps and checks both forms of the passthrough open.

`/proc/filesystems` enumerates the types in the guest's `mount(2)` registry, using each type's
`nodev` bit; internal bind records are excluded, including the named FUSE bind record. Thus it reports `fuse`,
`binfmt_misc`, and `tmpfs`, with no `sdcardfs` entry. Android's sdcard daemon reads this file to
choose its FUSE path. It is a view of the guest's registered capabilities, independent of the
host's filesystem list or the current mount table. The generic Linux smoke test checks that the
file exists and lists `tmpfs`.

Amendments made while implementing (they override the sections below where they differ):

1. **Handle import is an `Instance` member**, `int (*import_handle)(Instance *, int32_t
   from_guest_pid, int64_t handle, int64_t *out)`, which the instance broker (13-broker.md)
   serves. No worker reopens `/proc/<pid>/fd/<n>`, calls `pidfd_getfd` or `DuplicateHandle` for
   FUSE. While the member is NULL (macOS, Windows ARM64) INIT does not offer `FUSE_PASSTHROUGH` and
   `FUSE_DEV_IOC_BACKING_OPEN` answers `EOPNOTSUPP`, so libfuse serves the I/O itself (section 9).
   What an imported handle becomes is an `Instance` member too, `int (*open_handle)(Instance *,
   int64_t handle, uint64_t kflags, GuestFdResource *out)`: a host file of the worker's own kind,
   so fusefs stays host-neutral.
2. **The payload pool is transient.** The message bytes are a type of their own
   (`KernelChannelPayloads`), attached beside the records and kept last in `KernelInstanceShared`.
   No snapshot ever saves them (section 10).
3. **Readiness across processes is the channel's**, not FUSE's: the hook is `wake_receivers` in
   `core/channel.c` (section 4, "Readiness").
4. **Capacities** are named constants in `core/instance_limits.h`, each failing with Linux's errno
   for that resource (section 4, "Capacities").
5. **One fan-out for a dead process**: `kernel_instance_process_gone(Instance *, int64_t host, int
   status, uint64_t user_ns, uint64_t system_ns)` (core/instance.h) ends the process in the table,
   then lets the channels drop its holds and messages, then the FUSE open files it held. Workers
   call it instead of `kernel_ptable_host_exited`.
6. **Snapshots refuse** while the instance has a runtime mount, with a message that names it
   (section 10).

Goal: an unmodified Linux FUSE daemon (libfuse3 high-level or low-level, go-fuse, rclone, sshfs,
s3fs) runs as an ordinary guest process, opens `/dev/fuse`, mounts with `mount(2)`, and serves a
mount that the instance's other guest processes use. The host's FUSE (fusermount, macFUSE,
WinFsp) is never involved. Because the daemon is only a guest process, the behaviour is the same
on every host. All FUSE code lives in `core/`; the workers (`linux/`, `windows/`, `macos/`) gain
only generic instance plumbing (shared memory, one host-death call), no FUSE code.

## 1. The fact that shapes everything

A guest process is a host process (ARCHITECTURE.md, "Ownership and scope"). The Linux worker
forks host processes; a Windows x64 fork child is a new host process restored from a snapshot.
The FUSE daemon and its clients are therefore in different host processes:

- no pointer, in-process queue, `KernelCond` or `KernelWaiterQueue` can carry a request from a
  client to the daemon;
- a mount the daemon makes after its clients were forked is invisible to them today, because
  `KernelFiles.mounts` is a per-process copy;
- a client never inherited anything from the daemon, so it cannot be given a host channel by
  fork either.

`core/process_table.*` already solves the same problem for process identity, and the loopback
port table (`core/net/loopback.h`) for socket names: pointer-free records in memory that every
host process of the instance maps, a lock word that is recovered from a dead holder, event
counters, and host wait/notify. FUSE follows the same pattern, through one generic primitive
(section 4) rather than a FUSE-specific transport.

## 2. Module map

```
 syscalls (core/fs/sys_mount.c: mount, umount2)        /dev/fuse (core/fs/devfs.c table entry)
        |                                                    |
        v                                                    v
 core/mount_space.{c,h}  <------------------  core/fs/fuse/dev.c   (daemon side: read, write,
 (instance mount namespace,                          |               poll, ioctl CLONE / BACKING)
  KernelFsType registry)                             |
        |  attach(record)                            |
        v                                            |
 core/fs/fuse/fusefs.c  (KernelFsOps + KernelFileOps for FUSE files; client side)
        |                                            |
        +-----------------> core/fs/fuse/conn.{c,h} <+
                            (connection: INIT, unique ids, ENOSYS cache, INTERRUPT,
                             abort, holders, backing ids)
                                     |
                                     v
                            core/channel.{c,h}   (generic instance-scoped call/receive/reply
                                     |            message channels, payloads in shared memory)
                                     v
                 KernelInstanceShared (core/instance.h): the one struct every process of the
                 instance maps; lock words kernel_ptable_lock_word / kernel_ptable_unlock_word
                 (core/process_table.h); KernelProcessTableHost wait/notify/alive
                                     |
                                     v
                 host: the existing mapping (Linux MAP_SHARED, Windows x64 inheritable section in
                 windows/children.c), futex / named event. No new mapping mechanism.

 core/fs/fuse/wire.h: the FUSE ABI (opcodes, structs, flags). Included by conn, fusefs and dev.
```

Arrows point at what a module uses. Nothing below `conn` knows FUSE; nothing in `conn` knows
paths, `KernelFsOps`, devfs or the descriptor table.

| Module | Holds | Knows nothing of |
| --- | --- | --- |
| `core/fs/fuse/wire.h` | `FUSE_*` opcodes, `struct fuse_in_header` etc. as Linux's `<linux/fuse.h>` ABI (7.40), fixed-width types | state, logic |
| `core/channel.{c,h}` | Instance-scoped message channels: open, reference counts per holder process, call (send and wait for the reply), send (no reply), receive, reply, withdraw, abort, readiness | FUSE, files |
| `core/fs/fuse/conn.{c,h}` | The FUSE connection on top of one channel: INIT negotiation, unique ids, ENOSYS cache, INTERRUPT protocol, abort and `ENOTCONN`, unmounted state (`ENODEV` for the daemon), notifications (`unique == 0`), passthrough backing ids | paths, `KernelFsOps`, devfs, fd table |
| `core/fs/fuse/fusefs.c` | `KernelFsOps` for a FUSE mount and `KernelFileOps` for its open files: nodeid table, nlookup counts and FORGET, entry and attr caches, file handles | how requests travel |
| `core/fs/fuse/dev.c` | `KernelFileOps` of a `/dev/fuse` description: a connection reference plus the daemon-side calls of `conn` | paths |
| `core/fs/devfs.c` | one more device row: `fuse`, char 10:229, open = `kernel_fuse_dev_open` (the row gains a major number; today every row is major 1) | FUSE |
| `core/mount_space.{c,h}` | The instance's mount namespace (section 5) and the file-system type registry | FUSE |
| `core/fs/sys_mount.c` | `mount(2)`, `umount2(2)`: flags, option strings, mountpoint checks, the fusermount policy (section 7) | protocol |

## 3. Ownership and lifetimes

Scopes are those of `core/scope.h`.

| Object | Scope | Where it lives | Created | Ends |
| --- | --- | --- | --- | --- |
| Channel area (all channels and message slots) | INSTANCE | a member of `KernelInstanceShared` (core/instance.h) | formatted with the shared struct, before the first fork | with the instance |
| FUSE connection record (per channel: negotiated INIT values, ENOSYS bits, invalidation generation, mounted/aborted state, backing table) | INSTANCE | inside its channel's user area in the channel area | first `open("/dev/fuse")` | the channel's last reference goes |
| `/dev/fuse` open file description | DESCRIPTION | process memory: the channel id; the reference is counted in shared memory per holder pid | `open`, `FUSE_DEV_IOC_CLONE` | last close; or its holder's host death |
| Mount record | INSTANCE | the mount namespace table (section 5): prefix, type, channel id, options | `mount(2)` | `umount2(2)`; or abort |
| Attached FUSE file system (`KernelFuseFs`) | PROCESS | process memory, built from the mount record | first path lookup after the namespace generation changed | detach after umount, once its last open file closes (refcount) |
| Nodeid table, nlookup, entry and attr caches | PROCESS | inside `KernelFuseFs` | per LOOKUP | FORGET when evicted or at detach |
| FUSE open file (fh, open flags, offset, passthrough backing id) | DESCRIPTION | a small "file record" in the connection's shared area: fh, flags, offset, number of processes that hold it | OPEN/CREATE/OPENDIR reply | RELEASE/RELEASEDIR, sent by the process that drops the last hold |

Reference counts that span processes live in shared memory and are kept per holder pid, so a
holder whose host process died can be subtracted without its cooperation:

- A channel has `holders[]` = `{guest pid, count}` for the daemon side (`/dev/fuse` descriptions)
  and a separate count of mounts. `after_fork(in_child=1)` of a `/dev/fuse` description adds the
  child's pid (libfuse's `fuse_daemonize` forks after mounting: the parent exits, the child
  serves); `close` subtracts.
- **Daemon death** is "the daemon-side holder count reaches zero". It is reached either by the
  last close, or by the generic host-death report: where a worker learns that a guest process's
  host process is gone (the reaper on Linux, `windows/children.c` on Windows), it calls the core
  entry `kernel_instance_process_gone(instance, host, status, user_ns, system_ns)` instead of the
  bare table call. That entry ends the process in the table, drops every channel hold and every
  waiting message of that pid, and gives back its holds of FUSE open files (RELEASE when it held
  the last). This is the only worker change for death, and it is not FUSE code: AF_UNIX and SysV
  queues get the same cleanup for free.
- **Abort** marks the channel aborted, completes every queued and in-flight call with
  `-ENOTCONN`, and wakes every waiter. Afterwards every FUSE operation on the mount answers
  `ENOTCONN` (Linux's behaviour), until `umount`.
- **umount** sends DESTROY (when INIT succeeded and the connection is not aborted) and waits for
  its reply, removes the mount record (generation bump), marks the connection unmounted so that the
  daemon's next `read` returns `ENODEV` (libfuse's clean exit), and drops the mount's reference.
  `MNT_DETACH` (libfuse's `umount2(mnt, 2)`) is accepted: open files keep their attached file
  system and connection until they close, as a lazy unmount does.

## 4. The cross-process transport: `core/channel.{c,h}`

A general instance facility, named for what it is: request/reply message channels between
processes of one instance. FUSE is its first user; an AF_UNIX implementation for the Linux worker
and SysV message queues can be built on the same area later (they need one-way messages and a
readiness word, which it has).

### Layout (pointer-free; the bytes are the snapshot format)

```c
enum {
    KERNEL_CHANNELS = 16,           // open channels per instance
    KERNEL_CHANNEL_SLOTS = 64,      // messages in flight, all channels together
    KERNEL_CHANNEL_HOLDERS = 16,    // processes holding one channel
    KERNEL_CHANNEL_PAYLOAD = 132 * 1024, // 128 KiB of data + 4 KiB of headers
    KERNEL_CHANNEL_USER = 4096,     // the user's (conn's) per-channel record
};

typedef struct {               // one message
    uint32_t state;            // FREE, QUEUED, TAKEN, REPLIED, WITHDRAWN
    uint32_t channel;          // index + generation
    uint64_t id;               // the caller's id (FUSE unique)
    uint32_t priority;         // receive takes higher first (FUSE: INTERRUPT > FORGET > rest)
    uint32_t one_way;          // no reply: the slot is freed when received
    int32_t sender;            // guest pid of the waiting caller; 0 for one-way
    int64_t sender_host;       // its host process, for notify
    _Atomic uint32_t event;    // the caller sleeps on it
    uint32_t length;           // request bytes, then reply bytes
    int32_t error;             // the channel's own result (-ENOTCONN on abort)
    uint32_t next;             // queue link: a slot index, not a pointer
} KernelChannelSlot;

typedef struct {
    uint32_t state;            // FREE, OPEN, ABORTED
    uint32_t generation;
    _Atomic uint32_t event;    // receivers sleep on it; bumped on enqueue, abort, unmount
    uint32_t head, tail;       // queued slots
    struct { int32_t pid; int64_t host; uint32_t count; } holders[KERNEL_CHANNEL_HOLDERS];
    uint32_t references;       // non-process holders (mounts)
    unsigned char user[KERNEL_CHANNEL_USER];  // conn's record
} KernelChannel;

typedef struct {
    uint32_t magic, version, size, reserved;
    _Atomic uint32_t lock;       // a lock word for kernel_ptable_lock_word / _unlock_word
    _Atomic uint32_t free_event; // callers waiting for a free slot sleep on it
    KernelChannel channels[KERNEL_CHANNELS];
    KernelChannelSlot slots[KERNEL_CHANNEL_SLOTS];
    unsigned char payload[KERNEL_CHANNEL_SLOTS][KERNEL_CHANNEL_PAYLOAD]; // ~8.3 MiB
} KernelChannelArea;
```

### Operations

- `kernel_channel_call(area, channel, request, length, reply, capacity, KernelChannelWait *how)`:
  takes a free slot (sleeping on `free_event` if none), copies the request in, queues it, bumps
  the channel's `event` and notifies its receivers, then sleeps on the slot's `event`. The reply
  overwrites the request in the same payload buffer. On `-EINTR` from the wait it calls
  `how->interrupted(slot state)`: conn withdraws a slot still QUEUED (the call returns `-EINTR`) and,
  for a TAKEN one, sends FUSE_INTERRUPT and continues with an uninterruptible wait (section 6).
- `kernel_channel_send`: a one-way message (FORGET, BATCH_FORGET, INTERRUPT).
- `kernel_channel_receive(area, channel, buffer, capacity, task)`: sleeps on the channel's
  `event` until a slot is QUEUED (or the channel is aborted or unmounted), copies it out (TAKEN,
  or FREE for one-way). Non-blocking descriptions get `-EAGAIN`.
- `kernel_channel_reply(area, channel, id, data, length)`: finds the TAKEN slot with that id,
  copies the reply in, marks it REPLIED, notifies the sender. An unknown id (withdrawn or
  answered) is `-ENOENT`, as Linux.
- `kernel_channel_ready(area, channel)`: readiness for `poll`.
- `kernel_channel_hold / release(pid)`, `kernel_channel_abort`, `kernel_channel_process_gone(pid)`.

The area lock is held only while records change, never across a copy of a large payload into
guest memory and never across a wait. Payload copies happen with the slot owned (TAKEN by the
receiver or not yet QUEUED by the caller), outside the lock.

### Readiness

A blocking receive sleeps on the channel's event word, so a request from any process wakes it.
Every change a receiver waits for goes through `wake_receivers` (core/channel.c): it bumps the
word and notifies the host process of every holder. That is the hook for `poll`/`epoll` across
processes: a poller sleeps on its own process's `KernelThreadBlocker`, which only that process can
signal, so a host must also carry the notification to the holder's pollers (a thread per process
that waits on the words of the channels it holds and calls the channel's listener, or a poll that
also waits on the word through `futex_waitv`). Until then the listener (`kernel_channel_listen`)
wakes pollers for requests from the receiver's own process only; FUSE daemons read with blocking
reads.

### Capacities

All in `core/instance_limits.h`; each limit fails with the errno Linux gives when its own resource
of that kind runs out:

| Constant | Value | When reached |
| --- | --- | --- |
| `KERNEL_CHANNELS` | 16 | `open("/dev/fuse")`'s mount: `ENFILE` |
| `KERNEL_CHANNEL_SLOTS` | 64 | callers wait for a free slot (never an error) |
| `KERNEL_CHANNEL_HOLDERS` | 16 | fork or CLONE of a `/dev/fuse` description: `ENFILE` |
| `KERNEL_CHANNEL_SLOT_WAITERS` | 16 | more waiting processes yield instead of sleeping |
| `KERNEL_CHANNEL_DATA`, `KERNEL_CHANNEL_PAYLOAD` | 128 KiB, + 4 KiB | `max_write`, `max_read`; a larger message: `EMSGSIZE` |
| `KERNEL_CHANNEL_USER` | 1 KiB | the connection record (a static assertion) |
| `KERNEL_FUSE_FILES` | 256 | open of a FUSE file: `ENFILE` |
| `KERNEL_FUSE_FILE_HOLDERS` | 8 | processes sharing one open file through fork: the child's descriptor closes, `ENFILE` |
| `KERNEL_FUSE_BACKING` | 16 | `FUSE_DEV_IOC_BACKING_OPEN`: `ENOMEM` |
| `KERNEL_RUNTIME_MOUNTS` | 8 | `mount(2)`: `ENOSPC` |

The open files of FUSE mounts are not in the connection record but in `KernelFuseShared` beside
the channel area (fh, offset, holders per process), so that fork shares them as Linux shares an
open file description and RELEASE goes once, posted without a waiter
(`kernel_channel_post`).

### Size limits

One message carries at most 128 KiB of data plus 4 KiB of headers and names. conn therefore
negotiates `max_write = 128 KiB` and offers `max_pages = 32` (no `FUSE_MAX_PAGES` beyond that),
and READ, READDIR and xattr replies are requested in at most 128 KiB. These are the Linux
defaults (FUSE_DEFAULT_MAX_PAGES_PER_REQ = 32), so daemons need no change; a larger write from
the guest is split by fusefs into 128 KiB requests (Linux does the same at `max_write`). 64 slots
bound the instance's concurrent FUSE requests; a caller waits for a free slot. The 8.3 MiB area is
reserved, not committed: pages are touched only by messages that use them.

### Where it lives, and what it costs

`KernelChannelArea` and the mount space (section 5) are members of `KernelInstanceShared`, the
one pointer-free struct every process of the instance already maps (the loopback merge: process
table records, loopback table, their lock words). No new mapping mechanism. The area's lock is a
lock word of its own taken with `kernel_ptable_lock_word` / `kernel_ptable_unlock_word`, the
recoverable lock held under the guest pid and taken over when the holder's host process dies;
the mount space has its own word too, so FUSE traffic never contends with process-table
operations.

Growth of `KernelInstanceShared`:

| Part | Size |
| --- | --- |
| 16 channels: state, event, queue ends, 16 holders, 4 KiB connection record (INIT values, ENOSYS bits, invalidation generation, 32 file records, 16 backing ids) | about 68 KiB |
| 64 message slot headers | about 4 KiB |
| Mount space: 8 records of 272 bytes, generation, lock | about 2.2 KiB |
| **Records subtotal** | **about 75 KiB** |
| Payload buffers: 64 x 132 KiB | 8.25 MiB |

Large payloads do **not** need a separate channel: they sit in the same struct, in a payload
array after all the records. On the Linux worker the struct is `MAP_SHARED | MAP_ANONYMOUS`, so
untouched payload pages cost nothing; on Windows the section is pagefile-backed, so the 8.25 MiB
is charged against commit once, but pages are only materialized when a slot is used. If that
commit charge turns out to matter, the payload array is the one part that can move to a section
of its own later without changing any record (slots address payloads by index). For the
snapshot, only the payloads of QUEUED and TAKEN slots carry information; the rest of the array
need not be saved. Tests and single-process hosts can format the struct in private memory.

### Per-host needs

| Need | Linux worker | Windows x64 worker (and ARM64, the same worker) | macOS |
| --- | --- | --- | --- |
| Shared memory | none new: `KernelInstanceShared` grows | none new: the section in `windows/children.c` grows | none new: the instance's memory the launcher shares (`host/darwin/instance_shared.c`) grows |
| Sleep until a 32-bit word changes, interruptibly | `KernelProcessTableHost.wait` (shared futex) | same member (per-process named event, re-check of the word) | `KernelProcessTableHost.wait` (`os_sync_wait_on_address`, shared) |
| Uninterruptible variant | `wait` with `task == NULL` (a kick still returns early; the caller re-checks and sleeps again) | same | same |
| Wake the process sleeping on a word | `KernelProcessTableHost.notify` with `signal = 0` | same (opens the waiter's named event) | `notify` (`os_sync_wake_by_address_all`, shared) |
| Liveness of a holder | `KernelProcessTableHost.alive` | same | `alive` |
| Report a dead process | reaper calls `kernel_instance_process_gone` | `windows/children.c` calls it | the supervisor calls it (`darwin_instance_shared_exited`) |

So the host gains no new primitive: the process table's host interface already is "sleep on a
shared word, wake a process, is a process alive". The design names it as such (a comment in
`process_table.h`, and `Instance` passes the same `KernelProcessTableHost` to the channel area);
it is not renamed now, to keep the change small.

Rejected alternatives: host pipes or sockets per connection (a client process that exists before
the mount, or was not forked from the daemon, cannot be handed one, and Windows named pipes would
need a broker); a supervisor process (macOS-style; adds an IPC hop per request on hosts that do
not need it).

## 5. The mount namespace

Linux semantics: a mount made by any process is seen by every process of the namespace, now and
after. Today `KernelFiles.mounts` (core/fs.h) is a per-process array copied at fork, filled by
the worker at start (root, `/proc`, `/dev`, `/sys`, host directories, tmpfs on Windows). Those
start-up mounts are identical in every process of an instance and stay as they are.

Change, kept small and isolated:

1. New `core/mount_space.{c,h}`: `KernelMountSpace`, an instance-scoped, pointer-free table of
   **runtime mounts**, a member of `KernelInstanceShared` next to the channel area:
   ```c
   typedef struct {
       uint32_t id;          // 0: free
       uint32_t type;        // index in the KernelFsType registry (by name: "fuse")
       uint32_t flags;       // MS_RDONLY, MS_NOSUID, ... as given
       uint32_t channel;     // the fuse connection (type-specific key)
       char prefix[64];      // as KernelMount.prefix
       unsigned char options[192]; // type-specific, parsed (rootmode, user_id, group_id, max_read,
                                   // allow_other, default_permissions, subtype)
   } KernelMountRecord;
   typedef struct {
       _Atomic uint32_t lock;      // kernel_ptable_lock_word / _unlock_word
       _Atomic uint32_t generation;
       KernelMountRecord records[KERNEL_RUNTIME_MOUNTS]; // 8
   } KernelMountSpace;
   ```
2. `KernelFsType { const char *name; int (*attach)(const KernelMountRecord *, Instance *, void **fs,
   const KernelFsOps **ops, KernelFsNode *root); void (*detach)(void *fs); }` and a static registry
   in `mount_space.c` with one entry, `fuse` (and `fuse.*` subtypes map to it). `fuseblk` answers
   `ENODEV`.
3. `KernelFiles` (core/fs.h) gains three members: `KernelMountSpace *space`, `uint32_t
   space_seen`, and, in `KernelMount`, `uint32_t runtime_id` (0 for a start-up mount).
   `KERNEL_MOUNT_MAX` grows from 16 to 24 for the runtime mounts.
4. One synchronization point: `kernel_files_sync(files)`, called at the top of
   `kernel_path_resolve`, `kernel_files_find_mount` and `kernel_files_describe_file` (the three
   functions every path and every mount lookup goes through). When `space->generation !=
   space_seen`, it attaches the new records (`type->attach` makes the process-local
   `KernelFuseFs`), detaches removed ones (the file system object is reference counted, so open
   files keep it), and re-sorts. With no space (macOS, ARM64) it does nothing. This is one compare
   of an atomic word per lookup.
5. `mount(2)` and `umount2(2)` change only the shared table (under its lock) and bump the
   generation; the calling process syncs at once like any other.

What is not changed: `KernelCwd`, per-process root (there is no `chroot` yet), `KernelMount.fallback`,
and the start-up mounts. Bind mounts, mount propagation flags, `MS_MOVE`, remount and mount
namespaces (`CLONE_NEWNS`) are out of scope; `/proc/self/mounts` lists the runtime mounts as
`fuse.<subtype>` lines (libfuse reads it in `fuse_mnt_check_fuseblk` and `fusermount -u`).

Snapshot: the table is pointer-free; process-local attached file systems are rebuilt from it by
the first sync after restore. Coordination with the overlayfs change: the only shared edit is
the three members in `fs.h` and a call at the top of three functions in `fs.c`; overlay itself is
a start-up mount and does not need the space.

## 6. The protocol (conn and fusefs)

**INIT.** The first request on a new connection, sent by `mount(2)` once the mount record exists
(Linux sends it asynchronously; we send it from `mount` but do not wait for the reply: `mount`
returns, libfuse then reads INIT). Every other request waits until INIT is answered. We offer
major 7, minor 40 (`FUSE_KERNEL_MINOR_VERSION` of Linux 6.9) with flags `ASYNC_READ`,
`ATOMIC_O_TRUNC`, `EXPORT_SUPPORT`, `BIG_WRITES`, `DONT_MASK`, `DO_READDIRPLUS`,
`READDIRPLUS_AUTO`, `PARALLEL_DIROPS`, `HANDLE_KILLPRIV`, `ABORT_ERROR`, `INIT_EXT`,
`PASSTHROUGH`, `CACHE_SYMLINKS`, `NO_OPENDIR_SUPPORT`, `NO_OPEN_SUPPORT`, `EXPLICIT_INVAL_DATA`,
`SETXATTR_EXT`. Not offered: `POSIX_LOCKS`, `FLOCK_LOCKS` (locks stay in `core/file_lock.c`),
`WRITEBACK_CACHE`, `SPLICE_*`, `MAP_ALIGNMENT`, `DAX`, `SECURITY_CTX`, `HAS_INODE_DAX`,
`AUTO_INVAL_DATA` (no page cache). An INIT reply with major != 7 or minor < 12 aborts the
connection, as Linux does; for minor < 23 the older reply layouts (`FUSE_COMPAT_*_SIZE`) are
accepted.

**Operations.** LOOKUP, FORGET, BATCH_FORGET, GETATTR, SETATTR (chmod, ftruncate, utimens; chown
answers through it once chown is routed), OPEN, OPENDIR, READ, WRITE, RELEASE, RELEASEDIR, READDIR,
READDIRPLUS, CREATE, MKNOD, MKDIR, UNLINK, RMDIR, RENAME, RENAME2, LINK, SYMLINK, READLINK,
STATFS, FLUSH, FSYNC, FSYNCDIR, ACCESS, GETXATTR, SETXATTR, LISTXATTR, REMOVEXATTR, INTERRUPT,
DESTROY. Notifications from the daemon (`unique == 0`): INVAL_INODE, INVAL_ENTRY, DELETE bump the
connection's invalidation generation (below); STORE, RETRIEVE answer `-ENOSYS` (no page cache);
POLL is ignored. Every other opcode the kernel would send is simply never sent.

**ENOSYS cache** (shared, one bit per opcode in the connection record), with Linux's fallbacks:
OPEN/OPENDIR → success with fh 0 and no RELEASE (`no_open`, `no_opendir`); FLUSH, FSYNC,
FSYNCDIR → 0; ACCESS → 0; xattr ops → `EOPNOTSUPP`; CREATE → MKNOD then OPEN; RENAME2 with
flags 0 → RENAME (other flags `EINVAL`); READDIRPLUS → READDIR; INTERRUPT → no more interrupts;
SETATTR → `ENOSYS` to the guest.

**Walk.** `KernelFsOps` hands fusefs "directory node + relative path without `.` or `..`".
fusefs walks it component by component with the shared walker (`kernel_walk_*`, core/fs.h),
LOOKUP per component unless the entry cache holds an unexpired answer, READLINK to follow links
(`kernel_walk_follow`; an absolute target restarts at the mount's root, until the
cross-mount symlink work lands, then it goes through core's resolution). `KernelFsNode.handle` is
a pointer to a process-local node `{nodeid, generation, nlookup, attr, attr_expiry, parent,
name}`; `node_of`/`node_release` keep nodes alive for `openat(dirfd)` and `fchdir`.

**Caches** (process-local, in `KernelFuseFs`): entries `(parent nodeid, name) → nodeid` with
`entry_valid`, negative entries (nodeid 0) likewise; attributes with `attr_valid`, both on the
monotonic clock. An entry or attribute recorded under an older connection invalidation generation
is stale. A page cache, added later, would be instance-scoped (keyed by nodeid in a shared area
like the channel's, invalidated by the same generation and by mtime/size changes); the attr cache
already records `mtime` and `size` at fetch so that the page cache can validate against them.
nlookup counts are per process; each process FORGETs what it looked up (when a node is evicted,
and all of them at detach). A process that dies without forgetting leaks lookups in the daemon
until umount, which is harmless (DESTROY or the daemon's exit frees them).

**Open files.** OPEN/CREATE return `fh` and `open_flags` (`FOPEN_DIRECT_IO`, `KEEP_CACHE`,
`NONSEEKABLE`, `PASSTHROUGH`); the file record (fh, flags, offset, holders) is in the connection's
shared area, so after fork parent and child share the offset and RELEASE is sent exactly once,
by whoever drops the last hold. FLUSH is sent when a description is closed (Linux sends it on
every `close` of a descriptor; our `KernelFileOps.close` only sees the last close of a
description in one process; documented gap). Reads and writes go to the daemon (all
I/O behaves as `FOPEN_DIRECT_IO`); `getdents` is READDIR(PLUS) with the daemon's offsets,
re-encoded as `linux_dirent64`.

**INTERRUPT.** A call whose wait ends with `-EINTR`: still QUEUED → withdrawn, the call fails
with `-EINTR`, and `restart_kind` restarts it under `SA_RESTART` as any syscall; already TAKEN
→ one FUSE_INTERRUPT (unique = the call's unique | 1, as Linux numbers it) is queued at the
highest priority, and the caller waits uninterruptibly for the reply. A daemon that answers the
INTERRUPT with `EAGAIN` gets it again; one that answers `ENOSYS` gets no more interrupts.

**Abort and errors.** After abort every call returns `-ENOTCONN`; the daemon's `read` returns
`-ENODEV`. A reply with a positive or out-of-range error, or a short reply where a fixed struct is
required, is `-EIO` to the caller, as Linux. `/sys/fs/fuse/connections/N/abort` is out of scope.

**mmap of FUSE files today.** Of a FUSE file, only a passthrough open is mapped (else
`ENODEV`): both workers find its backing file through `KernelFileOps.host_file`
(`guest_resource_host_file`). The Linux worker maps that file's descriptor, private or shared;
the Windows worker copies the bytes for a private mapping (read from the backing file) and maps
a shared one as a view of the backing file's section (windows/image.c `map_shared_file`,
04-kernel.md "Windows 的共享文件映射"), so a write through the fd shows in the mapping and a
store into it is what the fd reads (`tests/linux/fuse.c`, both workers). The design adds, in core's mmap path and for every file
without a host mapping (tmpfs too, not FUSE-specific): `MAP_PRIVATE` and read-only `MAP_SHARED`
are served by reading the file into an anonymous mapping (a snapshot of the contents at mmap
time); writable `MAP_SHARED` answers `ENODEV`. With a page cache, shared mappings become
possible; with passthrough, a mapping can use the backing host file directly (Linux 6.9 maps
the backing file too).

## 7. mount(2) and fusermount

`mount(source, target, "fuse" | "fuse.SUBTYPE", flags, "fd=N,rootmode=M,user_id=U,group_id=G[,
default_permissions][,allow_other][,max_read=R][,blksize=B]")`, as libfuse's `fuse_mount_sys`
passes it: `fd` must be a `/dev/fuse` description of the caller whose connection is not mounted
yet; `rootmode`, `user_id`, `group_id` are required (`EINVAL` otherwise, as Linux); the target
must be an existing directory. Unknown options are `EINVAL`. MS_RDONLY, MS_NOSUID, MS_NODEV,
MS_NOEXEC, MS_NOATIME are kept in the record; MS_BIND, MS_MOVE, MS_REMOUNT and propagation flags
answer `EINVAL` for FUSE (and every other type answers `ENODEV`).

**fusermount3.** libfuse calls `mount(2)` first and only falls back to `fusermount3` (a setuid
helper that receives the fd over a socket) on `EPERM`. The instance has no setuid binaries and
one user namespace, so the honest minimal choice is that `mount(2)` itself applies fusermount's
policy for an unprivileged caller: the mountpoint must be a directory the caller owns or may
write, `user_id` must be the caller's uid, and `allow_other` needs root (fusermount's
`user_allow_other` is treated as absent). Root may mount anything. Hence libfuse never reaches
the fallback; a `fusermount3` in the rootfs (Alpine's `fuse3` package) also works, because it ends
in the same `mount(2)`. `umount2` is allowed to root and to the uid that mounted (fusermount
`-u`'s rule). No `fusermount3` binary is provided by the runtime.

## 8. Locks and blocking

| Syscall | Class | Flags | Why |
| --- | --- | --- | --- |
| `mount` (x86-64 165, aarch64 40) | FD | BLOCK | changes the mount namespace and resolves paths; sends INIT (does not wait) |
| `umount2` (166, 39) | FD | BLOCK | waits for DESTROY's reply |
| path calls (`openat`, `newfstatat`, `statx`, `mkdirat`, `unlinkat`, `renameat2`, `linkat`, `symlinkat`, `readlinkat`, `fchmodat`, `faccessat*`, `utimensat`, `statfs`, `chdir`, `truncate`, `getdents64`, `fstat`, `fstatfs`, `ftruncate`, `fsync`, `fdatasync`, `fchmod`, `lseek`, `*xattr`, `close`, `dup2`/`dup3` (replacing a descriptor closes) ) | unchanged | gain BLOCK | any of them can reach a FUSE mount or file and wait for the daemon |
| xattr calls (now NONE, answered ENOTSUP) | FD | BLOCK | routed to `KernelFsOps` xattr slots (new, see below) |

**Rule: no kernel lock is held while a requester waits for the daemon.** Every wait in
`core/channel.c` goes through the host `wait`, which the caller brackets with
`kernel_block_begin` / `kernel_block_end` (the file system's `KernelBlockHooks`, `files->block`,
as `dir_fs` and tmpfs use). The daemon's `read` on `/dev/fuse` is already a BLOCK call. A
consequence that must be handled (it is already listed for `dir_fs` in 90-known-defects.md):
while unlocked, another thread may `chdir`, close the dirfd or unmount. fusefs therefore takes a
reference on its node and on its file system before it sleeps, and core's `KernelPath` does not
use its mount pointer after the call returns.

Interfaces extended (properly, not special-cased): `KernelFsOps` gains `getxattr`, `setxattr`,
`listxattr`, `removexattr` (path-based) and `KernelFileOps` the same four for `f*xattr`; NULL keeps
today's answer. The xattr syscalls move from `linux.c`'s fixed answer to `core/sys_file.c`.
`KernelFileOps.flush` (called by `guest_fd_close` for every close of a descriptor) is added so
FLUSH matches Linux; files without it are unaffected.

## 9. FUSE_PASSTHROUGH

Negotiated when the daemon's INIT reply sets `FUSE_PASSTHROUGH` (with `max_stack_depth`). The
daemon registers a backing file with `ioctl(FUSE_DEV_IOC_BACKING_OPEN, {fd})` and gets an id; an
OPEN or CREATE reply with `FOPEN_PASSTHROUGH` and `backing_id` makes the kernel do the file's
read, write and mmap on the backing file itself.

The backing file is open in the daemon's process; the client is another host process. So the
connection's backing table records `{id, owner guest pid, owner host process, host handle}`, and
a client that opens with passthrough imports the handle once into its own process, then wraps it
as an ordinary host file (`host/posix/host_file.c` or `windows/host_file.c`) behind the FUSE
file's `KernelFileOps`: read, write, `pread`, `pwrite` and mmap go straight to the host,
with no daemon round trip and no copy through the channel. The import is the instance's, not a
host primitive of each worker: `Instance.import_handle(instance, from_guest_pid, handle, &out)`,
served by the instance broker (13-broker.md), which is also what SCM_RIGHTS will need. Workers do
not reopen `/proc/<pid>/fd/<n>`, call `pidfd_getfd` or `DuplicateHandle` themselves. Only a
backing file that is a host file can be registered (a descriptor of kind `GUEST_FILE_NATIVE`); a
kernel object (tmpfs, pipe) answers `EOPNOTSUPP` from BACKING_OPEN, as Linux answers for a file
without `read_iter`; a connection whose daemon did not take passthrough up answers `EPERM`.

State: the brokers of the Linux and Windows x64 workers serve the member (13-broker.md), so INIT
offers `FUSE_PASSTHROUGH` there and a daemon that takes it up registers backing files
(`tests/linux/fuse.c` checks it on both workers); where the member is NULL (macOS, Windows ARM64)
BACKING_OPEN answers `EOPNOTSUPP` and libfuse serves the file's I/O itself. The connection side
(offer, backing table, ids, `ENOMEM` past `KERNEL_FUSE_BACKING`) is tested with a stub import
too (`tests/core/test_fuse_conn.c`).

Since the AF_UNIX work (14-unix-sockets.md, section 9) BACKING_OPEN does not record the daemon's
handle: the instance's broker takes a copy of it (`Instance.hold_handle`), which the backing
table records as `hold`, until BACKING_CLOSE or the connection's end releases it
(`Instance.release_handle`; `sweep_backing` in `core/fs/fuse/conn.c`). Passthrough is offered
only where the instance has the three hold members.

A passthrough open (an OPEN or CREATE reply with `FOPEN_PASSTHROUGH`) fetches the backing handle
into the client's process when the reply arrives (`open_backing` in `core/fs/fuse/fusefs.c`:
`kernel_fuse_backing_get`, `Instance.fetch_handle` of the hold, then `Instance.open_handle`, which
makes it a host file of the worker's kind; the test-only import of 13-broker.md uses the same
member).
Each process imports its own copy: a fork child on the Linux worker inherits its parent's, which
`after_fork` passes on to the host file. The FUSE file keeps its record (fh, the shared offset,
the holders) and does its I/O on the backing file: `pread`/`pwrite` at the given offset, `read`
and `write` at the record's offset, never the host file's own, which it shares with the daemon's
descriptor. `O_APPEND`, `SEEK_END` and `fstat`'s size and blocks take the backing file's size, as
Linux's inode does after a passthrough write. A mapping maps the backing file
(`KernelFileOps.host_file`). Closing the description in a process closes that process's copy;
RELEASE still goes to the daemon after the last hold; BACKING_CLOSE drops only the daemon's
record, not the copies the clients hold. An unknown `backing_id` fails the open with `EIO`, and a
failed fetch with its error. `tests/linux/fuse.c` reads, writes and maps a passthrough file in
two processes on both workers and checks that no READ or WRITE reached the daemon and that the
bytes are in the host file; its daemon closes its descriptor of the backing file right after
BACKING_OPEN, as Linux allows.

## 10. Snapshot

Implemented: `core/snapshot/snapshot.c` refuses while the instance's mount space holds a record ("a fuse
file system is mounted at PATH: mounts made at run time, and the daemons that serve them, are not
saved; unmount it first"), and a FUSE file system's `KernelFsOps.snapshot` refuses as tmpfs's
does; a `/dev/fuse` descriptor has no snapshot either. `tests/linux/run.sh` checks the refusal.
What follows is the plan for saving a connection.

Everything shared is pointer-free: the channel area, the connection records inside it, the
mount space. Process-local state (attached file systems, nodes, caches) is rebuilt after
restore, with empty caches; nlookup counts held by a process are lost on restore, so the
restored process must not FORGET what it no longer knows (harmless leak in the daemon).

At freeze time a FUSE connection needs:

1. **Drain** before freezing when possible: stop admitting new calls (a `frozen` state in the
   channel), wait a bounded time for TAKEN slots to be answered, since the daemon is frozen too
   and its in-progress work would be lost.
2. Anything still **QUEUED** is saved as is and is re-read by the daemon after restore.
3. Anything still **TAKEN** (the daemon read it but has not answered) cannot be resumed: the
   daemon's own memory holds the half-done work only if the daemon is in the same snapshot. If
   it is, keep the slot TAKEN (its reply will come). If not, requeue it as QUEUED (the daemon
   re-executes it; acceptable for idempotent opcodes) or complete it with `-EIO`; requeue for
   LOOKUP, GETATTR, READ, READDIR, STATFS, xattr reads, ACCESS, and `-EIO` for the rest.
4. Waiters' `sender_host` and holders' host ids are host identities and must be re-mapped through
   the restored process table; passthrough backing handles must be re-imported.

## 11. Tests

Done: `tests/core/test_channel.c` (the list's first item, with real processes for a holder's
death), `tests/core/test_fuse_conn.c` (INIT, requests, ENOSYS cache, notifications, open file
records and a dead holder, umount, abort, passthrough with and without `import_handle`, and the
mount table), and `tests/linux/fuse.c` (read, write, list, stat, rename, links, a client in another
process, daemon kill → `ENOTCONN`, umount → `ENODEV`, and the snapshot refusal), on the Linux worker
with both engines and under wine. The plan as it was written:

- `tests/core/test_channel.c`: call/receive/reply, priorities, one-way, withdraw on EINTR, abort
  completes calls with ENOTCONN, a dead holder's death, slot exhaustion; with real forked
  processes over a `MAP_SHARED` `KernelInstanceShared` and futex waits, as
  `test_process_table.c` does.
- `tests/core/test_fuse_conn.c`: INIT negotiation (old minors, bad major), unique ids, ENOSYS
  cache and fallbacks, INTERRUPT (EAGAIN, ENOSYS), notifications, DESTROY at umount.
- `tests/core/test_fusefs.c`: an in-process fake daemon thread on the channel: walk and caches
  with timeouts, FORGET accounting, readdir encoding, file records across a simulated fork.
- `tests/core/test_mount_space.c`: generation sync, attach/detach, lazy unmount with open files.
- End to end (`tests/linux` and the wine smoke test): `fusehello.c`, a raw-protocol daemon
  without libfuse, serving a small tree; a client process (forked before the mount, to prove the
  namespace is shared) reads, writes, lists, stats, renames, unlinks; then `umount` (daemon sees
  ENODEV and exits 0); a second run kills the daemon with SIGKILL and checks ENOTCONN on the
  mount. Under wine it runs if the Windows x64 fork carries the channel section (section 4).
- libfuse: Alpine's `fuse3` package (`libfuse3.so`, `fusermount3`) and `fuse3-examples` are
  small; if the test rootfs can add them cheaply, `hello_ll` and `passthrough` run in the same
  test; otherwise this is noted as a gap.

## 12. Out of scope

- Host FUSE of any kind; `fuseblk`; CUSE (`/dev/cuse`); virtiofs.
- Page cache, writeback cache, `KEEP_CACHE`, `AUTO_INVAL_DATA`, shared writable mmap.
- POSIX and flock locks through the daemon (`GETLK`/`SETLK`): locks stay in `core/file_lock.c`.
- `IOCTL`, `POLL`, `BMAP`, `FALLOCATE`, `LSEEK` (SEEK_DATA/HOLE), `COPY_FILE_RANGE`, `SETUPMAPPING`,
  `SYNCFS`, `TMPFILE`, `STATX` opcodes: never sent (the guest's operation falls back as it would
  for a daemon that answered ENOSYS: `fallocate` → `EOPNOTSUPP`, `copy_file_range` → read/write).
- `/sys/fs/fuse/connections` (abort and waiting counts), `FUSE_DEV_IOC_CLONE` across instances.
- Mount namespaces, bind mounts, remount, propagation. FUSE on macOS and Windows ARM64 is compiled
  (linked) only: neither has run `tests/linux/fuse.c`.
- Blocking `poll`/`epoll` on `/dev/fuse` across processes: readiness (`poll_mask`) is exact, but a
  daemon sleeping in `epoll_wait` is woken by a request only when the client is in the same
  process; libfuse, go-fuse and rclone read `/dev/fuse` with blocking reads on worker threads.
  The hook is in the channel (section 4, "Readiness").
