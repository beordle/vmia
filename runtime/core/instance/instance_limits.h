#ifndef ELF_RUNTIME_CORE_INSTANCE_LIMITS_H
#define ELF_RUNTIME_CORE_INSTANCE_LIMITS_H

// The fixed capacities of the instance's shared state (core/instance/instance.h, KernelInstanceShared):
// every table in it is a fixed array, so that the struct holds no pointers and maps at any
// address in any process. Each limit, when reached, fails with the errno Linux gives when the
// matching resource of its own runs out (refactor/12-fuse.md, "Capacities").
//
// The pools of bytes (pipes, AF_UNIX and loopback TCP data, the shadow engine's shared index) and the
// process table are the host's to size, by what memory the instance costs it: host_instance_limits.h, found through
// the include path (-I runtime/host/<name>), as host_sync_host.h is.

#include "host_instance_limits.h"

// How many files, pipes, sockets, events, locks and waiters the instance has at once is Linux's
// behaviour, so it is said here, once, and is the same on every host. Linux has no such count short
// of fs.file-max, and one Windows program under Wine has thousands: its server holds each file and
// section the program opens and sends it with SCM_RIGHTS, each a shared description, an object, a
// hold for each process that has it and a right while it is in flight (refactor/14-unix-sockets.md,
// "Capacities"). A record is 24 to a few hundred bytes, and every host gives the instance memory that
// costs nothing before it is touched, which the tables are only as far as they are used. A host whose
// whole memory is smaller than the tables (ESP32's 8 MiB) says less in host_instance_limits.h.
#ifndef HOST_OBJECTS
#define HOST_OBJECTS 65536
#endif
#ifndef HOST_OBJECT_HOLDS
#define HOST_OBJECT_HOLDS 262144
#endif
#ifndef HOST_TMPFS_DESCRIPTIONS
#define HOST_TMPFS_DESCRIPTIONS 65536
#endif
#ifndef HOST_UNIX_RIGHTS
#define HOST_UNIX_RIGHTS 65536
#endif
#ifndef HOST_PIPE_ENDS
#define HOST_PIPE_ENDS 4096
#endif
#ifndef HOST_PIPES
#define HOST_PIPES 2048
#endif
#ifndef HOST_EVENTS
#define HOST_EVENTS 4096
#endif
#ifndef HOST_INET_SOCKETS
#define HOST_INET_SOCKETS 1024
#endif
#ifndef HOST_BROKER_SOCKETS
#define HOST_BROKER_SOCKETS 1024
#endif
#ifndef HOST_PTY_ENDS
#define HOST_PTY_ENDS 256
#endif
#ifndef HOST_NETLINK_SOCKETS
#define HOST_NETLINK_SOCKETS 128
#endif
#ifndef HOST_INSTANCE_FILE_LOCKS
#define HOST_INSTANCE_FILE_LOCKS 4096
#endif
#ifndef HOST_INSTANCE_POSIX_LOCK_WAITERS
#define HOST_INSTANCE_POSIX_LOCK_WAITERS 1024
#endif
#ifndef HOST_INSTANCE_EPOLL_WAITERS
#define HOST_INSTANCE_EPOLL_WAITERS 1024
#endif
#ifndef HOST_SHARED_FUTEX_WAITERS
#define HOST_SHARED_FUTEX_WAITERS 1024
#endif

#ifndef HOST_CHANNELS
#define HOST_CHANNELS 2048
#endif
#ifndef HOST_CHANNEL_SLOTS
#define HOST_CHANNEL_SLOTS 1024
#endif
#ifndef HOST_CHANNEL_OBJECTS
#define HOST_CHANNEL_OBJECTS 16
#endif
#ifndef HOST_CHANNEL_DATA
#define HOST_CHANNEL_DATA (128 * 1024)
#endif
#ifndef HOST_FUSE_FILES
#define HOST_FUSE_FILES 256
#endif
#ifndef HOST_WAKE_DOORBELLS
#define HOST_WAKE_DOORBELLS 1024
#endif
#ifndef HOST_UNIX_ENDPOINTS
#define HOST_UNIX_ENDPOINTS 4096
#endif
#ifndef HOST_UNIX_MESSAGES
#define HOST_UNIX_MESSAGES 8192
#endif
#ifndef HOST_UNIX_HOLDS
#define HOST_UNIX_HOLDS 4096
#endif
#ifndef HOST_UNIX_NAME_BUCKETS
#define HOST_UNIX_NAME_BUCKETS 256
#endif
#ifndef HOST_INSTANCE_EPOLL_WATCHES
#define HOST_INSTANCE_EPOLL_WATCHES 8192
#endif

enum {
    // Shared message channels (core/instance/channel.h) for FUSE connections and exported Mach
    // receive ports. Darwin boot publishes system services and opens several reply and logging
    // ports per active process.
    KERNEL_CHANNEL_USER_SLOTS = HOST_CHANNELS < 16 ? HOST_CHANNELS : 16,
    KERNEL_CHANNELS = HOST_CHANNELS,
    // Messages in flight across all channels. Darwin boot starts many services concurrently,
    // and their Mach requests, notifications, and replies share this pool.
    KERNEL_CHANNEL_SLOTS = HOST_CHANNEL_SLOTS,
    // Non-urgent one-way sends on a channel with a claimed receiver.
    KERNEL_CHANNEL_QUEUE_LIMIT = KERNEL_CHANNEL_SLOTS >= 2048 ? 256 : 64,
    KERNEL_CHANNEL_OBJECTS = HOST_CHANNEL_OBJECTS,
    // Processes holding one channel's receiving end (/dev/fuse descriptions, which fork passes on):
    // ENFILE beyond.
    KERNEL_CHANNEL_HOLDERS = 16,
    // Processes waiting for a free message slot at one time; more wait by yielding.
    KERNEL_CHANNEL_SLOT_WAITERS = 16,
    // The largest message: 128 KiB of data and 4 KiB of headers and names. FUSE negotiates
    // max_write and max_read to the data part (Linux's default of 32 pages).
    KERNEL_CHANNEL_DATA = HOST_CHANNEL_DATA,
    KERNEL_CHANNEL_PAYLOAD = KERNEL_CHANNEL_DATA + 4096,
    // Bytes a channel's user (core/fs/fuse/conn.h) keeps with it in shared memory.
    KERNEL_CHANNEL_USER = 1024,
    // FUSE open files (fh, offset, holders) shared by the processes that hold them: ENFILE beyond.
    KERNEL_FUSE_FILES = HOST_FUSE_FILES,
    // Processes holding one FUSE open file (fork passes it on): beyond, the fork child's
    // descriptors of it are closed (KernelFileOps.after_fork fails with ENFILE).
    KERNEL_FUSE_FILE_HOLDERS = 8,
    // Passthrough backing files of one FUSE connection: ENOMEM beyond, as Linux's id allocator.
    KERNEL_FUSE_BACKING = 16,
    // Control group hierarchies (core/fs/cgroup.h): a thread's cgroup in each is in its record.
    KERNEL_CGROUP_HIERARCHIES = 8,
    // Mounts made at run time (mount(2)) in each mount namespace: ENOSPC beyond, as Linux's
    // fs.mount-max. Android's init, vold and Zygote leave about 31 in each app's namespace.
    KERNEL_RUNTIME_MOUNTS = 64,
    // Processes that may wait for another's wake-up at once (core/event/wake.h): one doorbell each, as
    // many as the process table has records. Beyond, a process is woken only by its own.
    KERNEL_WAKE_DOORBELLS = HOST_WAKE_DOORBELLS,
    // AF_UNIX sockets (core/net/unix.h, refactor/14-unix-sockets.md): socket, socketpair and
    // accept fail with ENFILE beyond, connect with ENOBUFS (its server end).
    KERNEL_UNIX_ENDPOINTS = HOST_UNIX_ENDPOINTS,
    // Messages queued in all of them: a send fails with ENOBUFS beyond.
    KERNEL_UNIX_MESSAGES = HOST_UNIX_MESSAGES,
    // Their bytes, in chunks (16 MiB where the host has it). A send fails with ENOBUFS beyond (a
    // stream's sends part).
    KERNEL_UNIX_CHUNK = 1024,
    KERNEL_UNIX_CHUNKS = HOST_UNIX_CHUNKS,
    // The bytes of the instance's loopback TCP (core/net/inet_local.h), a pool of their own (64 MiB
    // where the host has it). A send beyond waits for room, as for a full receiver
    // (refactor/38-loopback.md, section 2).
    KERNEL_INET_CHUNKS = HOST_INET_CHUNKS,
    // Files in flight (SCM_RIGHTS): a send fails with ENOBUFS beyond.
    KERNEL_UNIX_RIGHTS = HOST_UNIX_RIGHTS,
    // (socket, process) pairs: open file descriptions of a socket in each process that has one.
    // ENFILE beyond; at fork, the child's descriptors of a socket beyond are closed.
    KERNEL_UNIX_HOLDS = HOST_UNIX_HOLDS,
    // Users with files in flight at once: ETOOMANYREFS beyond.
    KERNEL_UNIX_USERS = 16,
    // The index of bound names.
    KERNEL_UNIX_NAME_BUCKETS = HOST_UNIX_NAME_BUCKETS,
    // Objects with an identity across processes (core/instance/object.h), one less (record 0 is "none"):
    // shared anonymous mappings, and the tmpfs files and host files mapped shared. A shared mmap
    // fails with ENFILE beyond, as Linux's when its file table is full.
    KERNEL_OBJECTS = HOST_OBJECTS,
    // (object, process) pairs: a process that maps an object holds it once. A shared mmap fails
    // with ENOMEM beyond, and so does a fork whose child would hold one more.
    KERNEL_OBJECT_HOLDS = HOST_OBJECT_HOLDS,
    KERNEL_INSTANCE_FILE_LOCKS = HOST_INSTANCE_FILE_LOCKS,
    KERNEL_INSTANCE_POSIX_LOCK_WAITERS = HOST_INSTANCE_POSIX_LOCK_WAITERS,
    KERNEL_INSTANCE_EPOLL_WATCHES = HOST_INSTANCE_EPOLL_WATCHES,
    // Blocking shared epoll waits used to select an exclusive destination.
    // At capacity, notify all matching registrations so untracked waiters can proceed.
    KERNEL_INSTANCE_EPOLL_WAITERS = HOST_INSTANCE_EPOLL_WAITERS,
    // Pipe open-end records and pipe queues (core/event/shared_pipe.h), decoupled from KERNEL_OBJECTS.
    KERNEL_PIPE_ENDS = HOST_PIPE_ENDS,
    KERNEL_INSTANCE_FIFOS = HOST_PIPES,
    // Eventfd, timerfd, and epoll records (core/event/shared_events.h), decoupled from KERNEL_OBJECTS.
    KERNEL_EVENTS = HOST_EVENTS,
    // PTY open-end records (core/tty/pty.h) and netlink sockets (core/net/uevent.h), decoupled from KERNEL_OBJECTS.
    KERNEL_PTY_ENDS = HOST_PTY_ENDS,
    KERNEL_NETLINK_SOCKETS = HOST_NETLINK_SOCKETS,
    KERNEL_TMPFS_DESCRIPTIONS = HOST_TMPFS_DESCRIPTIONS,
    KERNEL_INET_SOCKETS = HOST_INET_SOCKETS,
    KERNEL_BROKER_SOCKETS = HOST_BROKER_SOCKETS,
    // Threads waiting on futexes of shared memory at once, across the instance (core/event/futex.h).
    // Beyond, a waiter wakes up every millisecond to look at its word again: a spurious wake-up,
    // which callers of FUTEX_WAIT handle.
    KERNEL_SHARED_FUTEX_WAITERS = HOST_SHARED_FUTEX_WAITERS,
};

#endif
