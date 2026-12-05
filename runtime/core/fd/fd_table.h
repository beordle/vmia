#ifndef ELF_RUNTIME_FD_TABLE_H
#define ELF_RUNTIME_FD_TABLE_H

#include <stddef.h>
#include <stdint.h>
#include "../scope.h"
#include "../types.h"

enum {
    GUEST_FD_LIMIT = 4096,
    GUEST_FD_BITMAP_WORDS = GUEST_FD_LIMIT / 64,
    GUEST_FD_CLOEXEC = 1,
};

typedef enum {
    GUEST_FILE_NATIVE, GUEST_FILE_STREAM, GUEST_FILE_DIRECTORY, GUEST_FILE_ROOTFS,
    GUEST_FILE_SOCKET, GUEST_FILE_EVENT, GUEST_FILE_PTY_MASTER, GUEST_FILE_PTY_SLAVE,
    GUEST_FILE_KERNEL,
} GuestFileKind;

struct KernelWaiter;
struct KernelWaiterQueue;
struct SnapshotWriter;
struct GuestSockets;
struct KernelDescriptions;
struct KernelObjectKey;
typedef struct GuestFdTable GuestFdTable;
typedef struct GuestFileDescription GuestFileDescription;

// What an open file description keeps that fork and SCM_RIGHTS share (core/fd/description.h): its
// offset and its open flags (KOPEN_*: the access mode and the status flags). A file that keeps
// them reads and writes them where KernelFileOps.share last said: in the file itself at first,
// in the instance's record of the description once a second process holds it.
typedef struct KernelFileState {
    int64_t offset;
    uint32_t flags;
    uint32_t reserved;
} KernelFileState;

typedef struct KernelFileOps {
    // Who shares the object (core/scope.h). Every table sets it.
    KernelScope scope;
    // Called once for each open file description in a process's table after fork: in the parent
    // (in_child 0) once the child exists, and in the child (in_child 1) once it is a guest process
    // of its own (its pid known to the process table) and before it runs guest code, for what
    // fork does not carry by itself, such as a host object that the child must make
    // again. A child's call that fails (a negative Linux errno) leaves the object unusable there:
    // core/ closes the child's descriptors of it. Optional; a table of scope KSCOPE_PROCESS
    // without one is on tests/core/test_scope.c's list of exemptions, with the reason.
    int (*after_fork)(void *obj, int in_child);
    // Before the host's fork, in the parent, with the child's guest pid: for an object the
    // instance counts the holders of (an AF_UNIX socket), so that the child's references exist
    // before it can run. With `undo`, the fork failed: the references go again. Optional.
    int (*fork_prepare)(void *obj, int32_t child, int undo);
    // The open file description's offset and status flags are at `state` from now on: a record
    // in memory every process of the instance maps (core/fd/description.h), as a second process
    // comes to hold the description. `adopt` 0: the file's own state moves there first, and
    // *underlying says what another process opens to have the description again
    // (KERNEL_OBJECT_NONE, as it comes zeroed, when only fork passes the file on: a host file);
    // `adopt` 1 (underlying NULL): a process that has the description again takes what the
    // record says. A host file whose offset the host shares keeps only its status flags there.
    // The file reads `state` until it closes; the record outlives it. 0, or a negative errno with
    // the file's state where it was (-LINUX_EOPNOTSUPP: this file stays its process's). Optional:
    // a file without it has its state, if any, in each process (21-object-scope.md, section 5.2).
    int (*share)(void *obj, KernelFileState *state, int adopt, struct KernelObjectKey *underlying);
    // The most one read(2) or write(2) of the file moves (core/fd/file_io.h); 0 is GUEST_STREAM_CHUNK.
    // A file whose messages must arrive whole and may be larger, such as /dev/fuse's, sets it.
    uint32_t transfer_limit;
    // Nonzero: read and write wait themselves where the open file is blocking (an AF_UNIX
    // socket's, with SO_RCVTIMEO and SO_SNDTIMEO): their -EAGAIN is final, and
    // kernel_file_read and kernel_file_write do not wait again.
    uint8_t waits;
    // Nonzero: what KSYS_LOCK_PATH calls do with the open file (fstat, fstatfs, getdents under the
    // position lock, a path resolved from it as a directory) may run beside each other, as
    // KernelFsOps.concurrent says of a file system. Without it, such a call runs again holding
    // the tables alone (KERNEL_RESTART_EXCLUSIVE).
    uint8_t concurrent;
    // Snapshots (core/snapshot.h): records the object so that a restore can make it again, first
    // its kind's id (KERNEL_SNAPSHOT_FILE_*) and then what that kind's restore reads. Returns 0 or
    // a negative Linux errno; -LINUX_ENOTSUP when this object cannot be recorded. Optional: a file
    // a mount names is recorded by its path, a socket as closed, and anything else fails the
    // snapshot.
    int (*snapshot)(void *obj, struct SnapshotWriter *out);
    int64_t (*read)(void *obj, void *buf, size_t len, unsigned open_flags);
    int64_t (*write)(void *obj, const void *buf, size_t len, unsigned open_flags);
    int64_t (*pread)(void *obj, void *buf, size_t len, int64_t offset);
    int64_t (*pwrite)(void *obj, const void *buf, size_t len, int64_t offset);
    int64_t (*lseek)(void *obj, int64_t offset, int whence);
    int64_t (*getdents)(void *obj, void *buf, size_t capacity);
    int (*ftruncate)(void *obj, int64_t length);
    int64_t (*ioctl)(void *obj, uint32_t req, void *arg);
    // A terminal whose job control the process table keeps (core/sys_process.h, "Terminals"): its
    // id there, the same in every process that opens it and never 0, and whether this end is a
    // pseudo-terminal's master (*master). 0 for any other file, and for a terminal that answers
    // the job control ioctls itself (macOS's). Optional.
    uint32_t (*terminal)(void *obj, int *master);
    uint32_t (*poll_mask)(void *obj);
    struct KernelWaiterQueue *(*wait_queue)(void *obj, int for_write);
    int64_t (*next_deadline_ns)(void *obj); // >= 0 for active timerfd, -1 otherwise
    int (*set_flags)(void *obj, unsigned open_flags);
    int (*get_flags)(void *obj);
    int (*stat)(void *obj, KernelStat *out);
    int (*statfs)(void *obj, KernelStatfs *out);
    int (*fsync)(void *obj, int data_only);
    int (*chmod)(void *obj, uint32_t mode);
    // As KernelFsOps.chown, of the open file.
    int (*chown)(void *obj, uint32_t uid, uint32_t gid, uint32_t mode);
    // As KernelFsOps.utimens: UTIME_NOW already replaced, KERNEL_UTIME_OMIT kept.
    int (*utimens)(void *obj, const KernelTimespec times[2]);
    // Advisory locks that the file takes in the host, so that other processes see them: flock(2)
    // with LINUX_LOCK_* `operation`, and the fcntl lock commands LINUX_F_GETLK .. LINUX_F_OFD_SETLKW
    // with a Linux struct flock (core/fd/file_lock.h), which a GETLK command fills in. A wait drops
    // the process locks and ends with EINTR for a signal. -LINUX_ENOSYS means core/ keeps the
    // lock itself (core/fd/file_lock.h), as it does for files without these slots.
    int (*flock)(void *obj, int operation);
    int (*lock)(void *obj, int command, void *flock);
    // An fcntl command that core/ does not answer itself, such as F_ADD_SEALS, with its argument
    // as the guest passed it; NULL makes every such command EINVAL. Returns what fcntl returns.
    int64_t (*fcntl)(void *obj, uint32_t command, uint64_t argument);
    int (*shutdown)(void *obj, int how);
    int (*sendto)(void *obj, const void *buf, size_t len, uint32_t flags,
                  const void *addr, uint32_t addrlen);
    int64_t (*recvfrom)(void *obj, void *buf, size_t len, uint32_t flags,
                        void *addr, uint32_t *addrlen);
    int (*bind)(void *obj, const void *addr, uint32_t addrlen);
    int (*getsockname)(void *obj, void *addr, uint32_t *addrlen);
    int (*listen)(void *obj, int backlog);
    int (*connect)(void *obj, const void *addr, uint32_t addrlen);
    int (*accept)(void *obj, GuestFdTable *files, unsigned flags, void *addr, uint32_t *addrlen);
    // Every socket call on the file, with the guest's arguments as they came (core/socket.h,
    // guest_socket_operation; `operation` is a GuestOperation): a socket that core/ keeps whole
    // (AF_UNIX, core/net/unix_socket.c). When set, the slots above are not used.
    int64_t (*socket_call)(void *obj, const struct GuestSockets *sockets, unsigned operation, const uint64_t args[6]);
    // The name readlink("/proc/self/fd/N") shows for an open file that no file system names
    // (KernelFsOps.describe_file names the others): Linux's "pipe:[ino]", "socket:[ino]" or
    // "anon_inode:[eventfd]", written NUL-terminated (kernel_file_inode_name,
    // kernel_file_anon_name). Returns 0 or a negative Linux errno; NULL or an error leaves the
    // file without a name of its own.
    int (*describe)(void *obj, char *out, size_t cap);
    // The host file that does this file's I/O, for a kernel file that keeps one (a FUSE
    // passthrough open, core/fs/fuse/fusefs.c): what a mapping of the file maps
    // (guest_resource_host_file). Optional: NULL, or NULL returned, when there is none.
    const struct GuestFdResource *(*host_file)(void *obj);
    // The file's first `size` bytes, read-only, for the loader of execve (kernel_file_load): a
    // host file maps them, so the loader reads the page cache instead of a copy, and only the
    // pages it looks at. NULL, or NULL returned: core/ reads the file instead. `unview` ends a
    // view. Optional.
    const unsigned char *(*view)(void *obj, size_t size);
    void (*unview)(const unsigned char *view, size_t size);
    // The host memory object that holds the file's bytes (core/host_memory.h), for a mapping of
    // its first `end` bytes: a handle of it in this process, which stays valid while the open file
    // does (*handle), the object's size (*capacity: what a view of it may cover), and the inode the
    // mapping is of, which a snapshot records (GuestRegion.object, *inode, never 0). What a tmpfs
    // file maps (core/fs/tmpfs.h). Optional: NULL, or -LINUX_ENODEV, for a file without one.
    int (*memory_object)(void *obj, uint64_t end, int64_t *handle, uint64_t *capacity, uint64_t *inode);
    void (*close)(void *obj);
} KernelFileOps;

typedef struct GuestFdResource GuestFdResource;
struct GuestFdResource {
    uintptr_t handle;
    void *metadata;
    GuestFileKind kind;
    void (*close)(GuestFdResource resource);
    const KernelFileOps *ops;
};

// An open file description's record in the instance (core/fd/description.h), once it has one: its
// number there, and its place in the list of this process's descriptions that have one. Under
// the KernelDescriptions' lock.
typedef struct {
    KernelObjectId id;
    struct KernelDescriptions *view; // NULL: the description is its process's alone
    GuestFileDescription *previous, *next;
} GuestFileShare;

// What fcntl's signal-driven I/O commands keep with an open file description (core/fd/fasync.h).
typedef struct {
    int32_t owner_type; // LINUX_F_OWNER_TID, _PID or _PGRP
    int32_t owner;      // its id, 0 for no owner
    int32_t signal;     // F_SETSIG: 0 sends SIGIO without the file's siginfo
    int32_t fd;         // the descriptor O_ASYNC was last set through, which the siginfo names
    int32_t async;      // O_ASYNC
} GuestFileAsync;

typedef struct {
    GuestFileDescription *file;
    unsigned flags;
} GuestFdEntry;

// Locking. The table's contents (which open file a descriptor names) are under the process's
// KernelLocks.files. A call that holds it for writing (KSYS_LOCK_FD: dup2, read, execve) has the
// table to itself. Those that hold it for reading (KSYS_LOCK_PATH: open, stat, getdents, close
// and the descriptor commands of fcntl) run beside each other, and `lock`, a spin lock held for a
// few loads and stores, orders what they change: a descriptor is filled in whole, then published
// (its entry's file, by an atomic store), so that a reader sees either nothing or all of it; one
// is taken away with its flags. Such a call may close a descriptor another of them is using, so
// one that uses an open file, not only looks whether it is there, holds a reference
// (guest_fd_acquire, which takes the lock) and gives it back with guest_file_release; the last
// reference may then go in that call. Only an open file whose KernelFileOps.concurrent says so
// is closed under the read side (guest_fd_close_concurrent); any other is closed holding the
// table alone.
struct GuestFdTable {
    GuestFdEntry entries[GUEST_FD_LIMIT];
    uint64_t used_bitmap[GUEST_FD_BITMAP_WORDS];
    uint32_t lock;
    int soft_limit; // RLIMIT_NOFILE soft cap (0 or > GUEST_FD_LIMIT means GUEST_FD_LIMIT)
    // Set by the event subsystem before installing the first descriptor.
    void (*on_file_destroy)(const GuestFileDescription *file);
    // The instance's open file descriptions (core/fd/description.h): what fork and SCM_RIGHTS
    // share an open file description through. NULL where the instance has no shared memory.
    struct KernelDescriptions *descriptions;
};

// See "Locking" above; references to an open file are atomic.
void guest_fd_table_init(GuestFdTable *table);
// In a fork child whose memory the host's fork copied: the position locks its open files' copies
// may have been held with (guest_file_position_lock).
void guest_fd_table_forked(GuestFdTable *table);
void guest_fd_set_limit(GuestFdTable *table, int limit);
GuestFileDescription *guest_fd_file(const GuestFdTable *table, int fd);
const GuestFdResource *guest_fd_get(const GuestFdTable *table, int fd);
// Take an owned reference before dropping the lock. Release it after reacquiring the lock.
GuestFileDescription *guest_fd_acquire(const GuestFdTable *table, int fd);
const GuestFdResource *guest_file_resource(const GuestFileDescription *file);
// Its signal-driven I/O state, zero at first. Under the process's FD lock.
GuestFileAsync *guest_file_async(GuestFileDescription *file);
// The lock of a directory's position, which getdents holds while it reads on from it, as Linux's
// f_pos_lock: two calls under KSYS_LOCK_PATH may run on one open directory at once. One that
// finds it held waits with the process's locks let go (kernel_block_begin), so that nobody waits
// for it while holding them.
void guest_file_position_lock(GuestFileDescription *file);
void guest_file_position_unlock(GuestFileDescription *file);
// A read (`writing` 0) or write of the file that found it not ready (EAGAIN): the end of a
// readiness that epoll's edge-triggered watches of a host file cannot see in the host's level
// readiness (core/event/epoll.c). guest_file_drained counts them. Atomic: under no lock.
void guest_file_note_drained(GuestFileDescription *file, int writing);
uint32_t guest_file_drained(const GuestFileDescription *file, int writing);
// An open file that is in no descriptor yet, with one reference; takes over `resource` even on
// failure (NULL).
GuestFileDescription *guest_file_create(GuestFdTable *table, GuestFdResource resource);
GuestFileDescription *guest_file_retain(GuestFileDescription *file);
// A new reference to `file` unless its last one is already gone (it is being closed): NULL then.
GuestFileDescription *guest_file_retain_live(GuestFileDescription *file);
void guest_file_release(GuestFileDescription *file);
// Its record in the instance, if any (core/fd/description.h).
GuestFileShare *guest_file_share(GuestFileDescription *file);
// Linux's name for an open file that no path names, from what `stat` (its KernelFileOps.stat)
// says of `obj`: "pipe:[ino]" for a FIFO, "socket:[ino]" for a socket. -LINUX_ENOENT for any
// other type, -LINUX_ENAMETOOLONG when the name does not fit in `cap` bytes.
int kernel_file_inode_name(int (*stat)(void *obj, KernelStat *out), void *obj, char *out, size_t cap);
// Linux's name for an object on its anonymous inode: "anon_inode:[name]".
int kernel_file_anon_name(const char *name, char *out, size_t cap);
// Closes a resource that is not (or no longer) in an open file.
void guest_resource_close(GuestFdResource resource);
// The resource whose host file does `resource`'s I/O: its KernelFileOps.host_file, else itself.
const GuestFdResource *guest_resource_host_file(const GuestFdResource *resource);
// Install and add take ownership even on failure.
int guest_fd_install(GuestFdTable *table, int fd, GuestFdResource resource, unsigned flags);
int guest_fd_add(GuestFdTable *table, GuestFdResource resource, unsigned flags);
// Gives the lowest free descriptor to an open file that already exists; takes over the caller's
// reference, and releases it on failure.
int guest_fd_add_file(GuestFdTable *table, GuestFileDescription *file, unsigned flags);
// The same at descriptor `fd`, closing what it held.
int guest_fd_install_file(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags);
int guest_fd_close(GuestFdTable *table, int fd);
// The same for a call that holds the table only for reading (see "Locking"): 1, having done
// nothing, when the open file is not KernelFileOps.concurrent.
int guest_fd_close_concurrent(GuestFdTable *table, int fd);
void guest_fd_close_on_exec(GuestFdTable *table);
// The lowest descriptor in use that is `fd` or above; -1 when there is none.
int guest_fd_next(const GuestFdTable *table, int fd);
// `copy`, an empty (zeroed) table, gets the descriptors of `table`, each with a reference of its
// own: what a new process started with vfork has, until it calls execve or exits.
void guest_fd_table_copy(const GuestFdTable *table, GuestFdTable *copy);
// Closes every descriptor of `table`.
void guest_fd_table_close_all(GuestFdTable *table);
// Closes every descriptor of `table` and moves `saved` (a copy) into it.
void guest_fd_table_restore(GuestFdTable *table, GuestFdTable *saved);
int guest_fd_get_flags(const GuestFdTable *table, int fd);
int guest_fd_set_flags(GuestFdTable *table, int fd, unsigned flags);
int guest_fd_dup(GuestFdTable *table, int fd, int first, unsigned flags);
int guest_fd_dup_exact(GuestFdTable *table, int fd, int target, unsigned flags);

#endif
