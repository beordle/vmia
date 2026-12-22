# The instance broker

Status: implemented on Linux (`linux/broker.c`) and Windows x64 (`windows/broker.c`), with the
wire format and its checks in `core/broker.{h,c}`; macOS has only the shared `host/posix/ipc.c`.
Section 12 says what was built and how it is tested, section 11 what is left for later. Section 13
makes the broker a role with one implementation in core, run as a process or, where every guest
process lives in one host process (window mode, iOS), as a thread of that process.

The broker is one host process per instance that is not a guest process. It outlives every
guest process of the instance, holds the host's proof of who belongs to the instance, and
performs on behalf of a guest process the host operations that one guest process cannot perform
on another. The macOS supervisor already is such a process. Linux and Windows get one, under the
same model, and its first service is **handle import**: a process obtains a host handle that is
open in another process of its instance, without that process's guest threads taking part. FUSE
passthrough (12-fuse.md, section 9) is the first user; `SCM_RIGHTS` for `AF_UNIX` sockets on the
Linux worker is the second.

## 1. The model

| Term | Meaning |
| --- | --- |
| Broker | The instance's one non-guest host process. It starts before the first guest process and ends after the last one. It runs no guest code and holds no guest state (section 9). |
| Membership | Which host processes belong to the instance, as the **host kernel** attests it, not as any guest process says. The broker reads it; it never takes a guest process's word for it. |
| Channel | How a guest process reaches the broker. Inherited from the process that started it, never found by name from outside the instance where the host allows that. |
| Request | One fixed-size message on the channel (section 5). The broker authenticates every request by what the host kernel reports about its sender, and checks every host process a request names against the membership. |
| Service | What the broker does for a request. First: `IMPORT`. |

Three rules follow, and every host meets them:

1. **The instance is the trust boundary.** Every process of an instance maps
   `KernelInstanceShared` writable, so a compromised worker can already rewrite the process
   table, the loopback table and every lock word of its instance: there is no isolation between
   the processes of one instance to protect. The broker therefore enforces exactly one thing: a
   request never reaches a host process outside the instance. Within the instance, any member
   may import from any member (as `pidfd_getfd` between processes of one user without Yama).
2. **The broker trusts no shared memory.** Because members can write the shared tables, the
   broker never resolves *who may be touched* through them. A request names host processes; the
   broker checks each against membership as the host kernel reports it.
3. **Broker death is instance death.** Every member dies when the broker does, by a host
   mechanism that needs no cooperation of the member's guest threads (section 7).

## 2. What the broker is on each host

| | Linux | Windows | macOS |
| --- | --- | --- | --- |
| Process | `elfrun-linux` itself: `main` forks before anything guest-related; the parent stays the broker (keeping the pid the caller started and waits for), the child becomes guest pid 1 | the launcher (`elfrun run`), which already lives for the instance; in the engine-test build too, which today runs the first worker inside the launcher and will start it as a child process instead | the launcher of a single run, or the instance supervisor (`macos/instance.c`, `instance_serve`) |
| Membership | host descendancy: the broker is the host's child subreaper (`PR_SET_CHILD_SUBREAPER`), so every process the instance ever forks stays a descendant of it, orphans included | a job object: the first worker is assigned to it before it runs (created suspended); every process a member creates joins it, and no breakaway is allowed; `IsProcessInJob` | the members' process groups and their lifetime sockets (`Member` in `macos/instance.c`) |
| Channel | an inherited `AF_UNIX` `SOCK_SEQPACKET` socketpair end, shared by all members; each request carries its own reply socket (`SCM_RIGHTS`) | a named pipe that each member opens for itself; its name (128 random bits) comes to the worker in its options and to a fork child in the fork snapshot; the pipe's DACL grants the instance's AppContainer SID, label low integrity | an inherited `SOCK_DGRAM` socketpair end (`BROKER_FD`), with a reply socket per request (`ipc_call_fds`) |
| Sender authentication | `SO_PASSCRED` on the broker's end: the kernel attaches each message's sender pid (`SCM_CREDENTIALS`), which the sender cannot forge; then the descendancy check | `GetNamedPipeClientProcessId` on the member's own pipe instance, then `IsProcessInJob` | the channel is the capability (Darwin attaches no credentials to datagrams); `getpeereid` on the supervisor's control socket |
| Lifetime | each member holds the read end of a pipe only the broker writes to, with `O_ASYNC` and `F_SETSIG` `SIGKILL`: the host kills the member when the broker's end closes | the job is created with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` and only the broker holds its handle: the host kills every member when the broker goes | the lifetime socketpair (`WORKER_LIFETIME_FD`) |
| Services now | none (new) | none (new) | the guest's host directories (`rootfs_serve`), process groups, sessions and terminals (`instance_jobs_serve`) |

So macOS needs no second concept: its supervisor is the broker, its rootfs channel is the
broker channel, and Linux uses the same channel shape (an inherited socket end plus a reply
socket per request). The POSIX message helpers in `macos/ipc.c` (`ipc_send`, `ipc_receive`,
`ipc_call_fds`) are not Darwin-specific; they move to `host/posix/ipc.c` and both the Linux
broker and macOS use them. The Linux channel is `SOCK_SEQPACKET` rather than `SOCK_DGRAM` only so
that a closed broker reads as `POLLHUP` on every member's end.

### Why a dedicated process on Linux, not a thread

Guest pid 1 is an ordinary guest process: it can `execve` (replacing the worker's state), be
killed, crash in the engine, or be parked during a snapshot. A broker thread in it would share
all of that; it would run in the guest's address space, so guest code of pid 1 could forge the
membership answers that rule 2 keeps away from guest-writable memory; and it would die with
pid 1 while the instance's other processes live on. A process forked before the first
guest process has none of these problems, costs one host process per instance, and is the
natural owner of what pid 1's worker does today only because it happens to be first: being the
host subreaper.

Windows has the same argument and the launcher is already that process. macOS already does it.

### Linux: the broker and pid 1

- `main` creates the channel and maps and formats `KernelInstanceShared` (section 8), sets
  itself the host subreaper, and forks. The child closes the broker's end and continues as today's
  worker (guest pid 1), but no longer sets `PR_SET_CHILD_SUBREAPER` itself.
- The broker ignores the terminal's signals (`SIGINT`, `SIGQUIT`, `SIGTSTP`, `SIGTTIN`,
  `SIGTTOU`, `SIGWINCH`): they reach the whole foreground process group, guest pid 1 included.
  It forwards `SIGTERM` and `SIGHUP` sent to it (`kill <elfrun pid>`, `timeout`) to pid 1. When
  pid 1 stops (`WUNTRACED` on its own child), the broker stops itself, so that the shell that
  started it sees the job stop, and it continues when the shell continues the group.
- When pid 1 ends, the instance ends, as a pid namespace does when its init ends: the broker
  sends `SIGKILL` to each remaining member (through a pidfd checked as in section 6), reaps until
  it has no children, and exits with pid 1's status (raising pid 1's signal on itself when pid 1
  was killed by one). Today orphans of the Linux worker outlive pid 1; that changes.
- `--restore` forks the broker first in the same way.

### Windows: the launcher as broker

- The launcher creates the job (with a completion port, and kill on close), the instance's
  shared section (formatted, as `windows_process_table_open` does today for the first worker),
  and the pipe, then starts the first worker suspended, assigns it to the job, and resumes it.
  Both builds do this; the engine-test build differs only in not using an AppContainer, as
  `fork_worker` already does. The worker receives the section and the pipe name in its options
  (`WindowsWorkerOptions`); a fork child receives them in the fork snapshot, as it receives the
  section today.
- The Windows ARM64 worker has no instance yet. It runs under the same broker and ignores it.

## 3. The core-facing interface

One member of `Instance` (core/instance.h):

```c
// Opens in this process the host handle `handle` that process `from` of the instance holds: a
// file descriptor on POSIX hosts, a HANDLE value on Windows. The new handle belongs to the
// caller (close-on-exec, not inheritable) and refers to the same open file (offset and status
// flags shared, as after dup or DuplicateHandle), but for the Linux fallback of section 6, which
// opens the same file anew. `from` is a guest pid. The handle must stay
// open in `from` until the call returns; a caller that registers a handle for later imports
// (FUSE_DEV_IOC_BACKING_OPEN) keeps a duplicate of its own for that purpose.
// 0, or -ESRCH (`from` is not a live process of the instance), -EBADF (no such handle in it),
// -EPERM (the broker refused), -EIO (no broker reachable).
// NULL where the host cannot do it: macOS (section 10), and hosts without a broker.
int (*import_handle)(Instance *instance, int32_t from, int64_t handle, int64_t *out);
```

Agreement with the FUSE design (12-fuse.md, section 9): it proposed a host primitive
`import(context, host_process, handle)` in `KernelProcessTableHost`. This replaces it. Importing
is not a process-table operation, and the process table's host part runs in every member, while
import has to run in the broker. The FUSE backing table keeps what it planned (`{id, owner guest
pid, owner host process, host handle}`); fusefs calls `instance->import_handle(instance, owner,
handle, &out)` and treats NULL like a failed import: `FUSE_DEV_IOC_BACKING_OPEN` answers
`EOPNOTSUPP`, and libfuse serves the file without passthrough.

**Holding a handle** (added with AF_UNIX, 14-unix-sockets.md, section 9). A host file in flight
in an `AF_UNIX` socket must outlive its sender, and a FUSE backing file the daemon's descriptor,
so import from the owner's process is not enough. Three more operations: `HOLD` (2) gives the
broker a copy of the requester's handle (Linux: the descriptor travels with the request in
`SCM_RIGHTS`; Windows: `DuplicateHandle` from the requester) and answers its id; `FETCH` (3)
gives the requester a copy of a hold (bit 0 of `reserved`: release it too); `RELEASE` (4) closes
the broker's copy. The table is `KernelBrokerHolds` in core/broker.c (`KERNEL_BROKER_HOLDS` =
32768 handles, `ENOBUFS` beyond; ids never reused within an instance); the members are
`Instance.hold_handle`, `.fetch_handle` and `.release_handle`, and the broker's own `Instance`
releases into its table directly (a dead process's in-flight files are released by whoever
reports the death, the broker included). FUSE `BACKING_OPEN`/`BACKING_CLOSE` and `SCM_RIGHTS`
use the same hold.

**Memory objects.** The bytes of the instance's tmpfs files (`/dev/shm`, and Windows' `/tmp` and
root tmpfs; core/fs/tmpfs.h, 03-files.md "tmpfs") are host memory objects (core/host_memory.h): a
memfd on Linux (a deleted temporary file where there is none), a pagefile-backed section made with
`SEC_RESERVE` on Windows, a deleted temporary file on macOS. They must outlive the process that
made them, and every member must be able to open them, so they are holds: the member that makes
one (`host_memory_create`) gives the broker a copy with `HOLD`, and the node's record in the shared
tmpfs store (`KernelInstanceShared.tmpfs`) names the object by the hold's id; another member
`FETCH`es it once (without releasing) and keeps the handle and a view until the store says the
object was dropped; the member that drops it (the file deleted and closed, or moved to a larger
object) `RELEASE`s the hold (members' handles and mappings keep the object alive, as an unlinked
file's mapping does on Linux). So every tmpfs file with bytes takes one hold, which is why the
table is as large as it is. A worker without a broker (macOS, Windows ARM64) keeps a store of its
own and its objects itself.

The member's implementation is host code in the calling member, beside the process table's host
part: it translates `from` to a host process through the process table (`kernel_ptable_get`;
-ESRCH for an unknown pid, a zombie or a record whose host process is gone), sends one request
and waits for the reply. Translating in the caller keeps guest ids out of the broker, and it is
safe because of rule 2: whatever host process the caller names, the broker checks it.

The call waits in the host for one broker round trip. The broker never waits on a guest process
to answer, so the wait is short and bounded; a caller that holds its own process's kernel locks
may keep them (but not a lock word of the instance the broker waits for: section 3.1), and
one in a system call that may block for other reasons brackets the whole operation with
`kernel_block_begin`/`kernel_block_end` as usual.

### 3.1 Lock words and requests: who may wait for whom

"The broker never waits on a guest process" has one exception, and it decides what a member may
hold while it asks. The broker's process maps the instance's memory and takes its lock words
(section 8): the process table's as it serves a request (which guest process is the sender), the
objects' for a socket request, and, as it takes in the end of a process (section 7), the word of
everything that process could hold something under (`release_process` and `reap_released` in
core/instance/instance_local.c: file locks, System V IPC, channels, leases, FUSE, Binder, AF_UNIX,
shared futexes, objects, perf, the mount space, pipes, epoll, terminals, UDP). A lock word is a
spin lock: its holder is expected to let go in a moment. On Linux the broker is one thread, which
reaps between two requests (`serve`, host/linux/broker.c). So:

> **A thread that holds a lock word the broker's process may wait for asks the broker nothing.**

Otherwise the member waits for an answer while the broker waits for the word the member holds,
and neither goes on: every other process of the instance then stops at its next request, and
`vmia stop` never returns. It needs a process to end at that moment, so it shows once in a great
while. It was found in Binder (43-android-devices.md, "在途文件与 broker"): a transaction's
descriptors were taken, installed and let go of under the Binder lock, each a request (a host
file is the broker's hold of its handle), and the broker reaped pid 1 at `vmia stop` while
another process received a descriptor.

Why the rule is the member's and not the broker's. The broker could instead reap on a thread of
its own, as the Windows broker does in effect (the job's port and each connection have their
threads), and that would have ended this hang too. It was not chosen as the rule because the
words are spin locks whatever the broker does: a holder that waits for a round trip to another
process keeps every other process of the instance spinning for it, and stalls its own host
process's exit (`kernel_ptable_exit_begin` waits for its threads to leave their words); and
because the requests the broker serves take words themselves, so "ask under a word" has to be
ruled out for those in any case. One rule for all of them is the one that can be checked.
core/instance/process_table.h has said it since the words were introduced ("never across a host
call"); nothing checked it.

Two kinds of words, so that it can be checked (core/instance/process_table.h):

- An **ordinary word** (`kernel_ptable_lock_word`): the broker's process may wait for it, and its
  holder asks nothing. This is every word but the two below.
- A **member's word** (`kernel_ptable_lock_member_word`): state that is kept by asking the broker
  under it, so its holder may ask, and the broker's process never waits for it. There are two:
  a tmpfs store's lock (a file's bytes are an object the broker holds: made, fetched and let go
  of under the store's lock, core/fs/tmpfs.c) and a socket description's status lock (the pin and
  the export of the host socket, core/net/socket.c; only a process that has the socket open takes
  it). The broker may *try* a member's word and leave its work for the word's next holder.

The two kinds meet where mounts go. A mount leaves its last namespace under the mount space's
lock (core/fs/mount_space.c), an ordinary word: by `umount`, by a process leaving its namespace,
and by the broker as it reaps the last process of one. A tmpfs mount, or a bind of a tmpfs
directory, then lets go of files, whose objects are the broker's holds, under the store's lock,
a member's word. So there (`lock_to_release` in core/fs/tmpfs.c) a member does not take the
store's lock at all (it holds an ordinary word: no request, and whoever takes the store's lock
first does the others' pending work, which asks), and the broker only tries it. What is not done
is left in the store (`KernelTmpStore.deferred` for a bind's hold, `unmounts` for a mount, by its
name: the slot may be another mount's by then) and done by the lock's next holder
(`drain_deferred`), before anything that holder looks at.

Both halves are asserted, at every request and not only when the two would collide, so a path
that breaks the rule fails the first time a worker that keeps its assertions runs it, instead of
hanging one run in thousands. That is a worker built with clang or gcc (check K's two, and
`WORKER_CC=clang sh tests/linux/run.sh`), and the core unit tests; `zig cc` defines `NDEBUG` for
an optimized build, so the worker check L runs and the released one have no assertions. (In a
member a failed assertion ends the process without its message: glibc's `abort` path makes a
system call the worker's seccomp filter kills. The test fails with status 159.)

- a member's request to the Linux broker asserts `kernel_ptable_may_ask_broker()`: the thread
  holds no ordinary word (`asking` in host/linux/broker.c: the handle and socket requests, a dial,
  an import, and the file requests of a caged worker);
- the Linux broker's view of the process table says that it is the broker's
  (`KernelProcessTable.broker`, set once the process only serves), and
  `kernel_ptable_lock_member_word` asserts that the view is not that one.

Not checked: the Windows broker (its requests are served on threads of their own, so a reaping
that waits does not hold up an answer; the rule still holds for the words a request is served
under, and nothing asserts it there), the in-process transport (a request is a call in the
asking thread: there is no second party), and macOS (members report the deaths, the supervisor
takes only the process table's own lock and the clipboard's, the launch database's and the
scanout's words, and the code that holds those was read: no request under them; none of it was
run). One breach is left, when the tmpfs store has no room for what is left in it (64 holds of
binds, 16 mounts): the lock is then waited for (`kernel_ptable_wait_member_word`) by the broker,
or taken by a member under the mount space's lock (90-known-defects.md).

Audit of 2026-12 (what was looked at when the rule was written down). Three breaches were found
and fixed:

1. Binder took, installed and let go of a transaction's files under its lock (the hang that
   started this; 43-android-devices.md, "在途文件与 broker").
2. The broker waited for a tmpfs store's lock as it unmounted the tmpfs mounts of a mount
   namespace whose last process it reaped (`tmp_type_unmount`; the bind's hold beside it already
   only tried the lock).
3. A member let go of a tmpfs mount's files, asking the broker, under the mount space's lock:
   `umount` of a tmpfs, or a process leaving its namespace.

2 and 3 were found by the assertions, in check L's guests run on a clang-built worker
(`shadow-mount-namespace-exit` aborted in the broker, `shadow-cred-filecaps` ended with status
159 at its umount); neither had been seen to hang.

Read and found to keep the rule: core/net/file_right.c's callers (AF_UNIX takes a file before
its queue's lock and installs it after, the receipt keeping the description live; a hold dropped
under the lock is left in `KernelTransportArea.release` and let go of after it,
core/net/transport.c), FUSE's passthrough backing ("the hold is taken first, with no lock held",
core/fs/fuse/conn.c), perf's rings (made before the lock, released after it), shared images
(core/task/image.c: looked up under the lock, fetched outside it), the dials and pins of
core/net/socket.c (under the description's status lock at most, a member's word), and tmpfs's
own operations (under its store's lock, a member's word). A worker built to log every request
made with a word held, and every word the broker's process took, ran a ReDroid boot and stop:
the requests under a word were tmpfs's (the store's lock), the export of a socket for
SCM_RIGHTS (the status lock) and Binder's three, and the broker took neither of the first two
words there.

Run with the fixes: check L's guests on a clang-built worker, assertions live, with no assertion
failing (`shadow-overlay` and `shadow-immutable-overlay` fail on such a worker, with and without
this change: `overlay-path-chmod`, EBADF); check L on the zig-built worker; ReDroid boots with
`vmia stop` on the zig-built worker (43-android-devices.md). A ReDroid boot on the clang-built
worker told nothing: the script that drives it waited on its first `vmia exec` (the descriptors
of 90-known-defects.md, "The streams of `vmia exec`").

Not looked into: `fuse_type_unmount` sends FUSE_DESTROY to the daemon from under the mount
space's lock (core/fs/fuse/conn.c, `kernel_fuse_conn_unmount`), which is no request to the broker
but may be a wait under a lock word.

## 4. How a member reaches the broker

| Host | At start | After fork |
| --- | --- | --- |
| Linux | the first worker inherits the socket end across the broker's `fork` | a fork child inherits the same end; nothing to do. A vfork child runs in its parent's worker and uses the parent's. Each request makes its own reply `socketpair`, so concurrent requests from any threads of any members never mix replies. |
| Windows | the worker opens the pipe by the name in its options, once, and keeps the handle; requests from its threads are serialized by a lock in the worker (a request is one write and one read) | a fork child opens its own pipe instance by the name in its snapshot; it does not inherit the parent's connection (the fork's handle list does not include it), because the pipe's client process id must be the child's own |
| macOS | `BROKER_FD` (unchanged) | inherited (unchanged) |

## 5. Wire protocol

Host-neutral, little-endian, fixed size; defined once in `core/broker.h` with the dispatch that
validates it (`core/broker.c`), so that every broker decodes and checks requests the same way and
the decoding is unit-tested in core:

```c
enum {
    KERNEL_BROKER_MAGIC = 0x52424d56, // "VMBR"
    KERNEL_BROKER_VERSION = 1,
    KERNEL_BROKER_IMPORT = 1,         // operations; numbers are never reused
};

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t operation;
    int64_t process;   // IMPORT: the source's host process (Linux pid, Windows process id)
    int64_t handle;    // IMPORT: the handle in the source (fd number, HANDLE value)
    uint64_t reserved; // zero
} KernelBrokerRequest;  // 32 bytes

typedef struct {
    int32_t error;     // 0 or a negative Linux errno
    uint32_t flags;    // KERNEL_BROKER_REOPENED: a new open of the same file, not the same open
                       // file description (section 6, the Linux fallback)
    int64_t handle;    // IMPORT on Windows: the new handle's value in the requester; -1 on Linux,
                       // where the descriptor itself travels with the reply (SCM_RIGHTS)
} KernelBrokerReply;    // 16 bytes
```

`kernel_broker_serve(const KernelBrokerHost *host, void *context, int64_t requester, const void
*message, size_t size, KernelBrokerReply *reply, int64_t *handle)` checks the size, magic, version,
operation and reserved fields (-EINVAL), checks the requester (`host->member`), checks the named
process (`host->member`) and calls `host->import`. The host part of a broker is then only its
transport, its membership test and its import primitive. A request with an unknown operation is
answered -ENOSYS, so newer members can probe older brokers.

| Host | Request travels as | Reply travels as |
| --- | --- | --- |
| Linux | one `SOCK_SEQPACKET` message on the shared channel: the request, `SCM_RIGHTS` with the reply socket's end, and the kernel's `SCM_CREDENTIALS` | the reply on the reply socket, with `SCM_RIGHTS` carrying the descriptor (`ipc_call_fds`) |
| Windows | one message-mode write on the member's pipe instance | one message-mode read on the same instance; the broker has already duplicated the handle into the requester |
| macOS | (later) the same request in the existing `rootfs_serve` demultiplexer, which already tells requests apart by their magic number | as its other replies |

## 6. Obtaining the handle without the source's cooperation

### Linux

1. `requester = SCM_CREDENTIALS.pid` of the message. The broker checks it is a member.
2. `pidfd = pidfd_open(source)`, then the membership check of `source`, then `pidfd_send_signal(pidfd,
   0)` succeeds: the process the check read was the one the pidfd holds, since a pid is not reused
   while its process exists. A source that died in between fails here or in step 3 with `ESRCH`.
3. `fd = pidfd_getfd(pidfd, handle, 0)` (Linux 5.6), sent to the requester; the broker closes
   its copies.

**Membership check.** A host process is a member when the broker is among its host ancestors:
the broker follows `PPid` in `/proc/<pid>/stat` up to itself (a member) or to 0 or 1 (not a
member). Reparenting only ever moves a member's parent closer to the broker (the broker is the
nearest subreaper of every member), so a member stays a member, and nothing outside the broker's
tree can enter it. The broker does not rely on the kernel's own `ptrace` checks for this: with
Yama's `ptrace_scope` 0 the kernel would let the broker take a descriptor from any process of the
same user, including another instance's.

**The kernel allows it under Yama scope 1** (verified against the kernel source; the test machine
has no Yama, and there `pidfd_getfd` from a subreaper of an orphaned grandchild works):
`pidfd_getfd` takes the target's file through `__pidfd_fget`, which requires
`ptrace_may_access(task, PTRACE_MODE_ATTACH_REALCREDS)`. That calls the LSM hook, and Yama's
`yama_ptrace_access_check`, for an `ATTACH` mode under `YAMA_SCOPE_RELATIONAL`, allows it when
`task_is_descendant(current, child)`, which walks the target's `real_parent` chain (thread group
leaders) looking for the caller's thread group leader. A subreaper adoption sets `real_parent`
to the subreaper, so every member, orphans included, has the broker in that chain. The other
conditions of `__ptrace_may_access` hold as well: same real, effective and saved uid (the broker
and its descendants never change credentials), and the workers stay dumpable (no worker calls
`PR_SET_DUMPABLE`, and none executes a set-id program: the Linux worker never calls host
`execve`). Scope 2 (admin only) and 3 (none) refuse without `CAP_SYS_PTRACE`; there, and on
kernels before 5.6 (`ENOSYS`), the broker falls back to opening `/proc/<pid>/fd/<handle>`.
Following that link needs only `PTRACE_MODE_READ_FSCREDS` (`proc_fd_access_allowed`), which
Yama does not restrict (it checks `ATTACH` modes only), so the fallback works under every scope;
it cannot reopen sockets or anonymous inodes, and those answer -EPERM, where the caller's fallback applies (FUSE serves without passthrough). The
fallback opens the file anew instead of sharing the open file description (its own offset and
status flags), which suits passthrough's positioned I/O; the reply says so
(`KERNEL_BROKER_REOPENED`), and a caller that needs the shared description (`SCM_RIGHTS`) refuses
it.

### Windows

1. `requester` = `GetNamedPipeClientProcessId` of the member's pipe instance, recorded when the
   member connected. The broker opens it (`PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION |
   SYNCHRONIZE`) and checks `IsProcessInJob` against the instance's job, once per connection. A
   process cannot be another while the broker holds its handle, so the check stays true for the
   connection's life.
2. The broker keeps a handle of every member: it opens each process the job's completion port
   announces (`JOB_OBJECT_MSG_NEW_PROCESS`) and checks `IsProcessInJob` after opening (closing the
   race of a pid reused between the message and the open). `source` is looked up there: a source
   not in the table is not a member (-ESRCH). Holding the handles also keeps the ids from being
   reused while the broker may still name them.
3. `DuplicateHandle(source, handle, requester, &out, 0, FALSE, DUPLICATE_SAME_ACCESS)` puts the
   handle straight into the requester; the reply carries `out`.

The launcher runs at medium integrity and the members in an AppContainer at low integrity, as the
same user: the AppContainer token's default DACL grants the user, and integrity rules do not stop
a higher level from opening a lower one, so the broker gets `PROCESS_DUP_HANDLE` on every member.
Members get nothing on the broker or on each other.

Verified under wine 9.0 (the `S` and `N` checks' wine): a job's completion port reports
`NEW_PROCESS` for a child and for a grandchild that the child created (members join the job
without being assigned), `EXIT_PROCESS` and `ACTIVE_PROCESS_ZERO`; `GetNamedPipeClientProcessId`
names the grandchild; `DuplicateHandle` from the grandchild into itself through the broker gives
a handle it can read from; closing the job's last handle kills a surviving grandchild. One wine
difference: `IsProcessInJob` fails with `PROCESS_QUERY_LIMITED_INFORMATION` and needs
`PROCESS_QUERY_INFORMATION`, which is why step 1 asks for the latter.

## 7. Lifetime, and who reports a dead process

**Broker death is instance death.** Linux: every member holds the read end of a pipe whose only
writer is the broker (`linux_broker_watch`). Each member opens its own description of it
(through `/proc/self/fd`, since the `O_ASYNC` owner is per description) with `O_ASYNC`,
`F_SETOWN` its own pid and `F_SETSIG` `SIGKILL`: when the broker's end closes, the host kernel
sends the member `SIGKILL` itself, so no thread of the worker waits for it and a fork costs no
thread start. A member that forks re-arms the watch for its child, and one that finds the pipe
already hung up ends at once. Where the host refuses (no `/proc`), a thread blocked in `poll`
does the same, ending the process with `_exit`, status 128 + `SIGKILL`. A member stopped by a
host `SIGSTOP` goes when continued.
Windows kills the members when the job closes.

On macOS each member has a separate lifetime socket pair. The supervisor keeps its end
until the entire member group has closed the other end. A standalone worker starts one
signal-masked host thread before guest execution. It blocks on `WORKER_LIFETIME_FD` without
polling. A native fork inherits the socket and starts its own watcher. Guest processes that
share a worker share its watcher. Embedded guests do not start one. EOF or reset means the
supervisor is gone. The worker records the loss if recording is available and ends only its
own host process with `_exit(125)`, without taking guest locks or waiting for broker replies.
A stopped host process observes the loss when it resumes. For an intentional shutdown the
supervisor still terminates member groups and waits for their lifetime endpoints to close.

**Who reports a dead host process.** The FUSE design introduces one fan-out,
`kernel_instance_process_gone`, which ends the process in the table and drops what it held in
instance memory (channel holds, waiting messages; later `AF_UNIX` and SysV state). The shape this
design proposes for it, so that every reporter passes what the host told it:

```c
// The host process `host` ended with host wait status `status` and the given CPU times: what the
// host tells whoever reaps or watches it. Ends its guest process in the table if it did not end
// through kernel_ptable_exit, takes its CPU times, and releases everything instance-scoped that
// it held. Returns its pid, or 0 when the instance does not know `host` (reported twice).
int32_t kernel_instance_process_gone(Instance *instance, int64_t host, int32_t status, uint64_t user_ns,
                                     uint64_t system_ns);
```

It replaces direct calls of `kernel_ptable_host_exited`: the FUSE work defines it
(core/instance_local.c, returning nothing: the process table, then the channels, then FUSE's open
file holds), and every reporter below, the brokers included, calls it.

**Released before it is waitable.** The table claims the death first (`KERNEL_PID_HOST_GONE`), then,
with the table unlocked and before the process becomes a zombie its parent can wait for, the
instance lets go of all it held (`release_before_exit` in core/instance/instance_local.c: file locks
and SEM_UNDO, channels, FUSE, binder, AF_UNIX, futex waiters, object holds, perf, doorbell; then the
reaps: pipe ends, epoll, sockets, terminals, OFD locks nobody holds any more), as Linux's `do_exit`
does before `exit_notify`. Only the wake-ups of pollers come after. It used to be the other way
round, and that lost holds: the reporter is usually the reaper thread of the *parent's* host
process, and a parent whose wait returned could end, killing that thread between the two. A pipe
whose write end the dead child held then kept a writer for ever, and its reader never saw end of
file (`tests/linux/inprocess.c`'s `many_children`: a third of `shadow-inprocess` runs hung on Linux
6.18; `check_objects_released_before_exit_notice` in tests/core/test_instance.c). A process that
ended itself (`kernel_process_exit`: a vfork child or one of a window's processes) was a zombie
before its host process went; its holds still go when the death is reported. Not covered: a parent
killed (SIGKILL) while its reaper is in the release itself loses the rest of it.

The reporters are whoever the host kernel reports a death to, and the broker is the reporter of
last resort:

| Host | Reports | Why |
| --- | --- | --- |
| Linux | the host parent's reaper thread (`reap_host_children`), as today, for its own children; the **broker** for its children: pid 1 and every orphan adopted as subreaper | Only the host parent receives a child's wait status, its stops and continues (`WUNTRACED`, `WCONTINUED`) and its `SIGCHLD`. Moving all of them to the broker would need every worker forked as the broker's child (`CLONE_PARENT`), which bypasses the C library's `fork` and loses the host `SIGCHLD` to the guest parent. `PIDFD_INFO_EXIT` (Linux 6.15) gives non-parents the exit status but not stops, so it does not change this. |
| Windows | the **broker alone**, from the job's completion port (`EXIT_PROCESS`, `ABNORMAL_EXIT_PROCESS`), with the exit code and times from the handle it holds | Windows has no parent relation that carries the status: today the worker that created a child holds its handle (`windows/children.c`), so a child that dies after that worker died is never reported (90-known-defects.md, "Orphans after their handle owner died on Windows"). The broker sees every member's death, so that defect goes, and `windows_child_add` with it. |
| macOS | the supervisor (`instance_jobs_reap`), as today | |

So the cleanest ownership is: **membership and the last word on deaths belong to the broker**;
on Linux the host parent keeps the first word for its own children because that is where the
host delivers it. Every reporter calls the same core entry, which is idempotent.

One consequence on Linux: before the broker, pid 1 was the host subreaper, so a guest orphan
adopted by pid 1 sent pid 1 a host `SIGCHLD` when it died. With the broker as host subreaper, the
host parent of an adopted orphan is the broker, so the `SIGCHLD` to the guest parent comes from
the table's notice instead, the remedy 90-known-defects.md named for guest subreapers. The
table queues the notice's signal for the guest parent with the guest's `CLD_*` siginfo
(`kernel_ptable_queue_signal`, as every signal between processes goes) and rings the doorbell of
the parent's host process, whose relay posts it (`kernel_signal_receive`); whoever reports, on
every host.

A zombie becomes waitable only once its parent's `SIGCHLD` has gone out
(`KERNEL_PID_NOTICE_PENDING`, core/process_table.h), and a wait that returns a child first takes
what the table queued for its process (`kernel_signal_receive`, after `kernel_ptable_wait`), so
the signal is pending by the time the wait returns, as on Linux.

On Linux, a reporter reaps a member that ended only once the member's keeper has walked the
robust futex lists it left (`linux_reap_child`, `kernel_instance_process_ending`;
linux/host_process.h). The keeper is a host process in the worker's address space (clone with
`CLONE_VM`), so the worker's memory outlives a `SIGKILL`. Only a worker whose guest has a
shared mapping starts one (`keep_shared_memory` in linux/worker.c: as it maps one, as it forks
with one, as it is restored), since a robust mutex in private memory has no waiter left once its
process is gone; a reporter with no keeper registered reaps at once. A zombie's memory is gone even to a
parent that waits with `WNOWAIT`, so `process_vm_readv` from the broker cannot stand in. The
broker adopts and reaps the keepers as it does any orphan; their deaths change nothing in the
table.

## 8. The broker's view of instance memory

On Linux and Windows the broker creates and formats `KernelInstanceShared` before the first
member exists, and maps it, because it reports deaths into the process table (section 7) and
will write instance-scoped snapshot sections (section 9). It takes the table's lock words with
`self = 0`, which `holder_token` turns into `KERNEL_PID_MAX`: a holder that is never taken over
for being dead, which is right, since the instance ends with the broker. The broker's
`KernelProcessTableHost` is the worker's (`alive`, `notify`, `yield`), without `wait`: the broker
never waits for a child through the table.

The broker reads the shared memory only as a reporter; per rule 2 it never decides membership or
a request's target from it.

## 9. Snapshots

**The broker holds no guest state.** Everything it holds is a host fact or a host endpoint: the
membership (descendancy or the job, and on Windows the table of member handles, rebuilt from the
job), the channel, pid 1's host process. None of it goes into a snapshot, and a restored
instance simply gets a new broker. The shared instance memory it maps is instance state, but it
is the instance's, saved as the `PROCESS_TABLE` section already is (11-snapshot.md), not the
broker's.

**Later: the broker coordinates snapshots of a whole instance.** Today a snapshot holds one
process and is taken by that worker's control thread, which reads the control FIFO
(`ELFRUN_CONTROL`) itself (11-snapshot.md). With several processes:

- **Who holds the control channel:** the broker. An instance has one control endpoint, not one per
  process: `ELFRUN_CONTROL` is opened by the broker (on Windows a launcher option), and the
  per-worker control thread goes away. A command names the instance, never a member.
- **Who drives the freeze:** the broker, in two phases, because a member must not be saved while
  another still runs and can change shared state or the host pipes between them:
  1. *Freeze.* The broker asks every member to freeze (`kernel_signal_freeze` and
     `kernel_signal_wait_parked`, as `take_snapshot` does today) and waits until all have
     answered parked, or refuses the snapshot (a member that cannot freeze, a vfork in
     progress, the refusals of 11-snapshot.md). A member blocked in a request to the broker
     is not waited for by the broker, since the broker answers requests in between.
  2. *Write.* With every member parked, the broker writes the instance-scoped sections itself
     (the process table and, as they appear, the loopback table, the channel area and the mount
     space of 12-fuse.md: the bytes of `KernelInstanceShared`, lock words cleared) and has each
     member write its process sections into the same stream, in process-table order. Then it
     thaws every member, or ends them for `snapshot-exit`.
- **Restore:** the broker formats `KernelInstanceShared` from the instance sections and starts
  one worker per saved process with `--restore` and that process's part of the stream, parents
  before children. Every restored worker is then a host child of the broker whatever its guest
  parent, so restored processes depend on the table-sent `SIGCHLD` of section 7; that is one more
  reason to make it the rule rather than the exception.
- **What the broker needs for it:** a way to address one member, which the shared Linux channel
  does not give. Each member will register at start: it sends the broker one end of a socketpair
  of its own over the shared channel (authenticated as any request) and keeps a broker thread
  serving it; on Windows the member's pipe instance already is that. This registration is not
  needed for import and is not built now.

## 10. macOS

The supervisor already is this broker (section 2): it is the instance's non-guest process, it
holds membership by process group and lifetime socket, it serves the channel every member
inherits, and broker death ends members. What it lacks:

- **Import.** Darwin has no `pidfd_getfd`: taking a descriptor out of another process needs its
  task port (`task_for_pid`), which an unentitled process does not get. So macOS's
  `import_handle` stays NULL. It could become an *export* model (the source's kernel sends the
  descriptor to the broker when it registers it, e.g. at `FUSE_DEV_IOC_BACKING_OPEN`, and the
  broker hands copies to importers). macOS's `AF_UNIX` sockets are the instance's now, and their
  `SCM_RIGHTS` go through the broker's holds as on Linux; passthrough's backing files are what
  still need an export model there; this is recorded as a gap.
- **Request authentication.** Darwin datagrams carry no credentials; the channel is the
  capability. Acceptable under rule 1.
- **The shared wire.** Phase 2 moves `macos/ipc.c` to `host/posix/ipc.c` (shared with the Linux
  broker). Routing the rootfs and job requests through `KernelBrokerRequest` operations is later
  work, done when the macOS instance moves to `KernelInstanceShared` (07-instance.md, "macOS
  remaining steps").

## 11. What moves into the broker later

In order of value; none of it is in this work:

| Service | Now | In the broker |
| --- | --- | --- |
| Snapshot coordination | one process, the worker's own control thread | section 9 |
| Egress credentials | in every worker's memory (90-known-defects.md, "Credentials in the worker's memory") | the broker relays the SOCKS5 handshake, or hands members connected sockets: the credentials never enter a member |
| Published ports | the first process applies `ELFRUN_PUBLISH` before its first fork | the broker, which formats the loopback table, applies them, as launcher configuration of the instance |
| The guest's root and mounts | each worker opens host directories itself (Linux, Windows) | as on macOS, the broker serves them, so that members need no host file system access at all (the sandbox direction of 06-hosts.md) |
| Terminals and job control | Linux: host terminals see host process groups (90-known-defects.md) | the broker owns the host terminal and maps guest foreground groups onto it, as macOS's `instance_jobs.c` does |

## 12. Scope of the implementation (phase 2)

- `core/broker.{h,c}`: the wire structs, `KernelBrokerHost` (`member`, `import`) and
  `kernel_broker_serve`; `Instance.import_handle`.
- `host/posix/ipc.{c,h}`: moved from `macos/ipc.{c,h}`; the macOS sections of `sources.txt` point
  at it.
- Linux: `linux/broker.c`, the broker (fork in `main`, subreaper, channel loop, membership by
  ancestry, `pidfd_getfd` with the `/proc` fallback, reaping its children, pid 1's end ends the
  instance, signal forwarding) and the member's side (`import_handle`, the broker thread). pid 1
  no longer sets `PR_SET_CHILD_SUBREAPER`; the table sends `SIGCHLD` when the reporter is not the
  guest parent's host process (section 7).
- Windows x64: `windows/broker.c`, the broker in the launcher (job with completion port and kill
  on close, the shared section, the pipe and its DACL, a thread per member connection, the
  member handle table, death reports) and the member's side (`import_handle`); the engine-test
  build starts its first worker as a child process; `windows/children.c` loses `windows_child_add`
  and keeps the table's host part.
- macOS: only the `ipc.c` move; `import_handle` NULL, documented above.
- Tests: `tests/core/test_broker.c` (decoding and every refusal of `kernel_broker_serve` with a
  fake host); end to end on the Linux worker and under wine: a guest process imports a host
  handle open in a sibling process and reads from it, through a test-only operation of the
  worker until the FUSE path exists; refusal across instances (a member of one instance asks for
  a process of another: -ESRCH or -EPERM, never a handle); and the broker's death ending the
  instance.

### What was built

- **The Windows broker learns its members from the job's completion port**, as section 6 says:
  `JOB_OBJECT_MSG_NEW_PROCESS` makes it open and hold the process (after `IsProcessInJob`), and
  `JOB_OBJECT_MSG_EXIT_PROCESS` or `ABNORMAL_EXIT_PROCESS` makes it report the death with the
  exit code and times of the handle it held, then close it. A request that names a member the
  port has not announced yet opens it the same way, so the table of held members is only a cache
  of what the job attests. A fork child starts suspended and runs once its parent has written
  its host process into the table, so its death always finds its guest process; a member that
  ended, and whose last handle was closed, before the broker read the port's message of its start
  is reported killed by `SIGKILL`.
  Nothing tells the broker of a member: there is no request for it.
- **The launcher passes the worker the settings core/ reads from its own environment**
  (`ELFRUN_TRACE`; the identity is now in the options, refactor/15-credentials.md) and nothing else: the first worker is now a child process
  in both builds, and the engine-test build used to run it in the launcher, environment included.
- **The test-only operation** (`GUEST_TEST_HANDLE`, core/guest.h) reaches the broker from a guest
  before a system call does: `ioctl(fd, GUEST_TEST_IOCTL_HOST_HANDLE)` answers a descriptor's host
  handle and `ioctl(any, GUEST_TEST_IOCTL_IMPORT, &{pid, handle})` imports one as a new
  descriptor. The Linux worker answers it with `ELFRUN_TEST_HOOKS=1`, the Windows x64 worker in
  its engine-test build; otherwise the requests are ordinary ioctls of the file.
- **The member keeps the FUSE work's shape** (four arguments). The reply's
  `KERNEL_BROKER_REOPENED` travels on the wire, but the member does not pass it on: passthrough's
  positioned I/O does not mind a new open; `SCM_RIGHTS`, which does, adds it when it comes.
- **FUSE passthrough works** on both workers (12-fuse.md, section 9): a daemon's backing files
  register, and a passthrough open imports the backing file into the client's process and does
  its reads, writes and mappings there (`tests/linux/fuse.c` counts the daemon's READ and WRITE
  requests). The imported handle becomes an open file through a second member,
  `Instance.open_handle`, which the test-only import uses too.
- **Tests:** `tests/core/test_broker.c` (the form, the membership rules, what reaches the host);
  `tests/linux/broker.c` with `tests/linux/run.sh` (import from a sibling, an unknown pid, a closed
  descriptor, an ended process, a forged table entry in a second instance refused, the second
  instance's members ending with its broker, and the members still running when pid 1 ends
  ending with the instance); `tests/windows/test_broker.c` under wine (import within an
  instance, the same open file; a forged table entry in a second instance refused by its broker,
  and by the first instance's broker asked directly); the smoke test's `broker-import` (a guest process imports a
  sibling's host handle and reads from the sibling's offset; an unknown pid is refused) and
  `broker-orphan` (an orphan that kills itself after its host creator is gone is reported to the
  subreaper that adopted it), on the Linux worker and under wine.

## 13. The broker as a role: one implementation, a process or a thread

A host that runs every guest process of an instance in one host process (window mode with
in-process fork and execve, refactor/22-single-process.md, sections 13 to 15; iOS, which cannot
create a process at all) still ran the broker as a second host process on Linux: two host
processes for one instance. iOS has no second process to give it. So the broker becomes a
**role**: one implementation in core, which a host runs either as a process of its own (today's
transport, unchanged) or as a thread of the one host process (the in-process transport).

### 13.1 Audit: what was host-specific in form but not in substance

Both brokers (`host/linux/broker.c`, `host/win32/broker.c`) carried the same logic in two
spellings. It moves into core, once, as `KernelBroker` (core/instance/broker_role.{h,c}):

| Logic | Linux broker | Windows broker | In core |
| --- | --- | --- | --- |
| The held handles, socket pins and exported sockets | `broker.holds`, `.sockets` | the same | `KernelBroker.holds`, `.sockets` |
| The proxy: the egress setting read, the dialer made | `linux_broker_start` | `windows_broker_set_egress` | `kernel_broker_set_egress` |
| A dial ended: its socket installed as the description's data or control socket, the end published | `dial_done` | `dial_done` (identical) | `kernel_broker_dial_done` |
| A DIAL request: the sender a member, the description held by its guest process, the dial started | `serve_dial` | `serve_dial`, under a lock | `kernel_broker_dial` (under the role's own lock) |
| The socket requests: PIN and EXPORT (which role), FETCH (a copy for a holder), REAP | `serve_request` | `serve_connection` | `kernel_broker_socket` |
| Reaping: the sockets no description holds, the dials no description needs | `reap_sockets` | `reap_sockets` | `kernel_broker_reap` |
| The broker's own view lets go of a hold (a dead process's queued message) | `release_own` | `release_own` | `kernel_broker_release_own` |
| A member's death reported; the first process's ends the instance | `reap_children`, `end_instance` | (the launcher waits for the first worker) | `kernel_broker_gone` answers whether the instance ends |
| The instance ends: every member the table knows is ended | `end_instance`'s loop | `TerminateJobObject` | `kernel_broker_end_members` (the host ends each) |
| Following pid 1's terminal stop, once per stop | `follow_first` | none (no job control) | `kernel_broker_follow` |

What stays the host's: the transport (a socket with `SCM_RIGHTS` and `SCM_CREDENTIALS`, a named
pipe), the membership test (ancestry, the job), moving a handle between host processes
(`pidfd_getfd`, `DuplicateHandle`), the loop that waits (poll, a thread per pipe connection, the
job's completion port), the control endpoint's transport, and Windows' host devices (serial ports,
audio), which only that host has. These are `KernelBrokerHost` (`member`, `import`, `take`,
`give`, `drop`), the socket close, and a wake.

### 13.2 The two transports

| | Process transport (today) | In-process transport |
| --- | --- | --- |
| How it runs | Linux: forked by `main` before the first guest process, then the host's subreaper; Windows: the launcher; macOS: the supervisor | a thread of the host process, started before the first guest process (`linux_broker_start_inprocess`; iOS: the same, with the host's thread and wait) |
| Membership | ancestry, the job, the supervisor's process groups | the host process itself: `member(p)` is `p == own host id`; there is nobody else |
| Moving a handle | `pidfd_getfd`, `SCM_RIGHTS`, `DuplicateHandle` | nothing: a member's descriptor is already the broker's. IMPORT and FETCH duplicate it (`dup`), HOLD keeps a duplicate, RELEASE closes it |
| A request | a message on the channel, decoded by `kernel_broker_serve` | the same `KernelBrokerRequest`, built and served by `kernel_broker_serve` in the calling thread: the same checks, no copy, no system call but the `dup` |
| Waiting and waking | poll on the channel, the signals, the clock, the control clients and the dials | the broker thread polls an eventfd (a dial started, pid 1 stopped or continued), the dials' sockets and the clock's timerfd |
| Control endpoint | the broker listens; `stop` it carries out, the rest it hands to pid 1's control thread over a socket pair | pid 1's control thread listens itself and serves each client with `kernel_control_serve_command`; `stop` is `ControlHost.stop` |
| Watching members, lifetime | the watch pipe (`SIGKILL` on the broker's end), the job's kill on close | none: the host process ending is the instance ending, and nothing outlives it |
| Keepers (section 7) | a worker with a shared mapping starts one | none: no process survives the host process to wait on a robust futex it left |

The in-process members are `Instance.import_handle`, `.hold_handle`, `.fetch_handle`,
`.release_handle`, `.pin_socket`, `.export_socket`, `.fetch_socket`, `.dial` and `.reap_sockets`
from core (`kernel_broker_inprocess_*`), over the `KernelBroker` that `Instance.broker` names. A
host gives only its `KernelBrokerHost` with `dup` and `close`, and a wake for the dial loop.

**Chosen at run time.** The Linux worker uses the in-process transport when every member lives in
its host process: window mode with in-process fork (`multi`: `--debug window` without
`--debug window-fork=host`, and not a restore, which still runs with host forks). Every other run
keeps the process broker as it was: normal mode does not change in behaviour or cost (the choice is
one test in `instance_run`). iOS has only the in-process transport.

### 13.3 The instance's lifetime, signals and the caller's terminal

- **Guest pid 1's end is the instance's end**, as before. In-process, pid 1 is the process set's
  root (core/task/process_set.h): when it ends, the host process ends (`exit_process`, or the
  default action of the signal that killed it), and that is the instance's end. The exit status is
  pid 1's, as it was. The control name is removed as the process exits normally, at `stop` and at
  `snapshot-exit`; a host process killed by a signal leaves its socket, which the next
  `posix_control_listen` and `vmia ps` remove, as they did a crashed broker's.
- **Signals from outside.** The broker ignored the terminal's signals and forwarded `SIGTERM` and
  `SIGHUP` to pid 1. In-process the host process takes them itself, and window mode already routes
  them (22-single-process.md, section 15.3): the terminal's to the guest foreground group, the rest
  from outside to the root.
- **^Z and fg.** The shell that started vmia waits for the host process it started. The process
  broker stopped itself when pid 1 stopped on a terminal stop (`follow_first`). In-process the host
  process must stop: pid 1's `HostProc.job_stopped` wakes the broker thread, which asks
  `kernel_broker_follow` (the same rule: a stop by `SIGTSTP`, `SIGTTIN` or `SIGTTOU`, once per
  stop) and stops the host process with `SIGTSTP` at its default action, raised at the broker
  thread with only that thread taking it (`linux_signals_stop_host`): the shell sees its job stop.
  `fg` sends `SIGCONT` to the host process group; in window mode a `SIGCONT` from outside the
  instance goes, like the terminal's signals, to every guest process of the host terminal's
  foreground group (`kernel_process_set_terminal`), so that each process the ^Z stopped goes on, as
  each worker took the shell's `SIGCONT` itself with the process broker; without a host terminal
  it goes to the root, as before. The host drops the `SIGTSTP` when the host process group is
  orphaned, as it dropped the broker's.
  iOS needs nothing here: there is no shell and no terminal; `job_stopped` has no host to stop.
- **`vmia ps`, `stop`, `snapshot`.** The name's socket is the host process's, so `vmia ps` shows
  its pid. `stop` answers, removes the name and ends the host process with `SIGKILL`, as the
  broker ended pid 1 and then raised its status on itself. `snapshot` is served by pid 1's control
  thread as before, and refused while the process set holds more than one guest process.
- **The system call filter** (`--debug no-seccomp`), which the broker installed before it forked,
  the host process installs itself (`SECCOMP_FILTER_FLAG_TSYNC`, before the guest's threads); and it
  raises its descriptor limit for the holds as the broker did.
- **Egress credentials.** The broker thread reads the egress setting before the worker wipes it.
  The proxy's credentials are then in the one host process, which is the whole instance: there is
  no member to keep them from (90-known-defects.md, "Credentials in the worker's memory").

### 13.4 Tests

`tests/linux/run.sh`, the window-mode cases: a busybox sh with a pipeline and background jobs runs
as exactly one host process (the process tree of the launched pid, walked through
`/proc/PID/stat`'s parent links; two before, the broker and the worker); `vmia ps`, `vmia stop`
and a single-process `vmia snapshot` against a named in-process instance; `--egress deny` and the
SOCKS5 fixture of the net tests; loopback, `AF_UNIX` and `SCM_RIGHTS` between guest processes of
the one host process; the exit status, by `exit` and by a signal; ^Z and `fg` on a terminal
(`pty_expect.py`). `tests/core/test_broker_role.c`: the in-process transport over a fake host.

### 13.5 What was built

- core: `core/instance/broker_role.{h,c}` (`KernelBroker`, the table of 13.1, and
  `kernel_broker_inprocess_install`); `Instance.broker`. The role's dial lock is a spin lock of
  its own (each hold is a few nonblocking socket calls), in place of Windows' SRW lock.
- Linux: the broker process takes the role; `linux_broker_start_inprocess` runs it on a thread
  in window mode with in-process fork. `HostProc.job_stopped` calls `linux_broker_first_stopped`
  (the broker process's `SIGCHLD`, or the thread's eventfd). In window mode the first process's
  control thread answers at the name with a thread per client, so a client that says nothing is
  in nobody's way (it is let go after 30 seconds).
- Windows x64: the broker takes the role (compiled: checks C, D, W).
- Measured: the busybox sh of 13.4 ran as 2 host processes in window mode before (the broker and
  the worker), 1 after; 5 in normal mode, before and after.
- Not changed: the macOS supervisor (it has no `KernelInstanceShared` yet, section 10) and the
  Windows launcher's lifetime (it waits for its first worker). iOS has no worker yet: what it
  needs is the in-process transport as built here (its `KernelBrokerHost` is `dup` and `close`,
  its thread waits with `poll` or kqueue), no shell or terminal to follow, and no control name
  unless the app gives one.
- Known: in window mode five tests/net cases about internet sockets shared within one host
  process fail, as they did with the broker process (90-known-defects.md).
