#ifndef ELF_RUNTIME_FD_TABLE_H
#define ELF_RUNTIME_FD_TABLE_H

#include <stddef.h>
#include <stdint.h>
#include "core/host_sync.h"
#include "core/scope.h"
#include "core/types.h"

enum {
    // The most descriptors a table holds: Linux's fs.nr_open (1 << 20 unless the administrator
    // changes it), above which no RLIMIT_NOFILE reaches (setrlimit: EPERM) and dup2 is EBADF.
    // A table keeps them in chunks of GUEST_FD_CHUNK, the first in the table itself and the rest
    // made as descriptors in them are first used, so that it costs what its process opens
    // (refactor/03-files.md, "描述符表有多大").
    GUEST_FD_LIMIT = 1 << 20,
    GUEST_FD_CHUNK_SHIFT = 10,
    GUEST_FD_CHUNK = 1 << GUEST_FD_CHUNK_SHIFT,
    GUEST_FD_CHUNKS = GUEST_FD_LIMIT / GUEST_FD_CHUNK,
    GUEST_FD_CHUNK_WORDS = GUEST_FD_CHUNK / 64,
    GUEST_FD_BITMAP_WORDS = GUEST_FD_LIMIT / 64,
    // RLIMIT_NOFILE of an instance whose host has none to give (kernel_ptable_set_nofile): what
    // Linux systems give a login since systemd 240, the kernel's INR_OPEN_CUR as the soft limit.
    GUEST_FD_DEFAULT_SOFT = 1024,
    GUEST_FD_DEFAULT_HARD = 524288,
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
struct KernelEpollRegistry;
struct KernelProcess;
struct GuestFdResource;
struct GuestMemory;
struct GuestIOVec;
struct Instance;
typedef struct GuestFdTable GuestFdTable;
typedef struct GuestFileDescription GuestFileDescription;
typedef struct GuestFdResource GuestFdResource;
typedef struct GuestFileAsync GuestFileAsync;

typedef enum {
    KERNEL_LOCK_NAMESPACE_INODE, // stat device and inode; description IDs come from KernelObjects
    KERNEL_LOCK_NAMESPACE_UNIX,  // the socket inode and description both follow the Unix endpoint
} KernelLockNamespace;

typedef enum {
    KERNEL_LOCK_POSIX, // fcntl F_SETLK: owned by a process
    KERNEL_LOCK_OFD,   // fcntl F_OFD_SETLK: owned by an open file description
    KERNEL_LOCK_FLOCK, // flock(2): owned by an open file description, apart from fcntl's locks
} KernelLockKind;

// An advisory lock held, as a snapshot saves it (core/fd/sys_file.h, kernel_files_locks_held):
// its kind (KernelLockKind), whether it is a write lock, and its inclusive byte range, `end`
// INT64_MAX for "to the end of the file".
typedef struct {
    uint8_t kind;
    uint8_t write;
    int64_t start, end;
} KernelHeldLock;

enum {
    GUEST_ASYNC_OWNER = 1,
    GUEST_ASYNC_SIGNAL = 2,
    GUEST_ASYNC_ENABLE = 4,
};

struct MmSource;
typedef int64_t (*KernelFileMap)(void *context, const uint64_t args[6], const struct MmSource *source);

typedef enum { KXATTR_SET, KXATTR_GET, KXATTR_LIST, KXATTR_REMOVE } KernelXattrOperation;
enum { KXATTR_NAME_MAX = 255, KXATTR_VALUE_MAX = 65536, KXATTR_CREATE = 1, KXATTR_REPLACE = 2 };

typedef struct KernelFileOps {
    // Who shares the object (core/scope.h). Every table sets it.
    KernelScope scope;
    // Registers the process-local wrapper, if the object can be reopened by its instance ID.
    void (*description_created)(void *obj, GuestFileDescription *file);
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
    // The most one read(2) or write(2) of the file moves (core/fd/file_io.h); 0 is GUEST_STREAM_CHUNK.
    // A file whose messages must arrive whole and may be larger, such as /dev/fuse's, sets it.
    uint32_t transfer_limit;
    // If nonzero, a scalar write must request exactly this many bytes and copy them all.
    uint32_t fixed_write_size;
    // Use scalar writes for each iovec instead of gathering the vectors into one transfer.
    uint8_t write_each_iovec : 1;
    // Run the file's operation for scalar I/O with a byte count of zero.
    uint8_t check_empty_read : 1;
    uint8_t check_empty_write : 1;
    // No stream-write operation even on an O_RDWR description. As with Linux FMODE_CAN_WRITE
    // clear, write and writev fail with EINVAL before looking at the caller's buffers.
    uint8_t no_stream_write : 1;
    // A read or write that moved the whole staging limit (core/fd/file_io.h) goes on, as a regular
    // file's does: the file moves all it is asked for, so the limit is not a short result. For a
    // device that never waits (/dev/zero, /dev/null, /dev/urandom): Linux's read_iter_zero and
    // write_null move it all, stopping early only for a signal.
    uint8_t whole_transfers : 1;
    // Nonzero: read and write use their own open-file flags and handle blocking.
    // kernel_file_read and kernel_file_write pass no extra flags and return -EAGAIN as given.
    uint8_t waits;
    // Nonzero: what KSYS_LOCK_PATH and KSYS_LOCK_FILE calls do with the open file (fstat, fstatfs,
    // getdents under the position lock, a path resolved from it as a directory; read, write, their
    // vector and positioned forms, lseek, send and receive) may run beside each other, as
    // KernelFsOps.concurrent says of a file system: threads of one process then call these
    // operations at once, on this object or another, and the object keeps its own state under locks
    // of its own, as a Linux file does. Its release (close, the last reference) may then come in
    // any of these calls. Without it, such a call runs again holding the tables alone
    // (KERNEL_RESTART_EXCLUSIVE).
    uint8_t concurrent;
    // The same promise for the file's own ioctls (ioctl_guest; the GPU's), as Linux's unlocked_ioctl:
    // they run beside the process's other calls, and beside each other, on this object too. For a
    // device whose requests take long or are many (a GPU's submissions, a sound card's writes). The
    // requests the core answers for every file (FIONBIO and its like) still hold the tables alone.
    uint8_t concurrent_ioctl;
    // Nonzero: the file's stat names its bytes in any instance, not only this one (dev, ino, size,
    // mtime and ctime are the host's, as a host file's are; a tmpfs's or an image file system's are
    // the instance's own). What may key translations kept for later instances
    // (refactor/30-persistent-translations.md).
    uint8_t host_identity;
    // Which calls on one open file description core/ runs one at a time, under its position lock
    // (guest_file_position_lock), as Linux's f_pos_lock does for the files it marks
    // FMODE_ATOMIC_POS (regular files and directories): KERNEL_POSITION_* bits, asked once, at
    // the first call that needs to know (guest_file_atomic_position). For a file whose calls
    // move a position of its own in more than one step (a read in chunks, a listing kept in the
    // object). A stream without a position (a pipe, a socket, a terminal) returns 0, so that two
    // of its reads may wait at once, as on Linux. Optional: NULL is 0.
    unsigned (*atomic_position)(void *obj);
    // Snapshots (core/snapshot/snapshot.h): records the object so that a restore can make it again, first
    // its kind's id (KERNEL_SNAPSHOT_FILE_*) and then what that kind's restore reads. Returns 0 or
    // a negative Linux errno; -LINUX_ENOTSUP when this object cannot be recorded. Optional: a file
    // a mount names is recorded by its path, a socket as closed, and anything else fails the
    // snapshot.
    int (*snapshot)(void *obj, struct SnapshotWriter *out);
    int64_t (*read)(void *obj, void *buf, size_t len, unsigned open_flags);
    // Optional read/readv path for a description that owns its blocking and guest
    // copy. Return nonzero with the syscall result, or zero to use the staged read.
    int (*read_guest)(void *obj, const struct GuestMemory *memory, const struct GuestIOVec *vectors,
                      size_t count, int64_t *result);
    int64_t (*write)(void *obj, const void *buf, size_t len, unsigned open_flags);
    int64_t (*pread)(void *obj, void *buf, size_t len, int64_t offset);
    // A read (offset < 0, at the file's position) or pread (offset) that does not let the
    // caller's locks go while it runs, so that it may be handed guest memory as it is
    // (core/fd/file_io.c, guest_read_held): for a file whose reads do not wait for long, as a
    // regular file's. Where the host cannot write the buffer, it returns what it read before
    // that, or -EFAULT having taken nothing. Returns 0 to decline (this file's reads may wait),
    // else 1 with the call's result in *result. Optional.
    int (*read_held)(void *obj, void *buf, size_t len, int64_t offset, int64_t *result);
    int64_t (*pwrite)(void *obj, const void *buf, size_t len, int64_t offset);
    // Symmetric zero-copy write (offset < 0) or pwrite (offset >= 0) directly from guest memory
    // while the caller holds its locks (regular files whose writes do not wait for long). Optional.
    int (*write_held)(void *obj, const void *buf, size_t len, int64_t offset, int64_t *result);
    // Copies up to `len` bytes from this file to `out`, an open file of the same ops, in the host
    // (core/fd/sys_file.c, "Copies between open files"): from *in_offset and to *out_offset, moved
    // on by what was copied, or at the files' positions where they are NULL. The bytes copied, or
    // a negative Linux errno; -EXDEV when the host does not copy between these two (core/ then
    // reads and writes itself). core/ has checked what Linux checks. Optional.
    int64_t (*copy_range)(void *obj, int64_t *in_offset, void *out, int64_t *out_offset, size_t len);
    // A file table that also wraps streams can report -ESPIPE for those instances.
    // Called before checking the access direction or reading any guest buffers.
    int (*positioned_io)(void *obj);
    int64_t (*lseek)(void *obj, int64_t offset, int whence);
    int64_t (*getdents)(void *obj, void *buf, size_t capacity);
    int (*ftruncate)(void *obj, int64_t length);
    int64_t (*ioctl)(void *obj, uint32_t req, void *arg);
    // Device ioctls whose arguments are immediate values or refer to other guest addresses.
    int64_t (*ioctl_guest)(void *obj, const struct GuestMemory *memory, uint32_t request, uint64_t argument);
    // A device mapping that needs to validate protections or retain a view of the backing.
    int64_t (*mmap)(void *obj, const uint64_t args[6], KernelFileMap map, void *context);
    // A terminal whose job control the process table keeps (core/task/sys_process.h, "Terminals"): its
    // id there, the same in every process that opens it and never 0, and whether this end is a
    // pseudo-terminal's master (*master). 0 for any other file. Optional.
    uint32_t (*terminal)(void *obj, int *master);
    // Exact guest readiness bits, including RDNORM and WRNORM when the file reports them.
    // Kernel files without this operation use poll(2)'s default ready mask and cannot be added to epoll.
    uint32_t (*poll_mask)(void *obj);
    struct KernelWaiterQueue *(*wait_queue)(void *obj, int for_write);
    // An instance identity for a pollable host description. A lookup never creates it.
    int (*poll_description)(void *obj, int create, KernelObjectId *id);
    // A file that another process makes again from its instance description and what it is (core/
    // fd/shared_status.h: a device of /dev, a signalfd; core/fs/kernfs.c: a generated file): the
    // description, made when it has none and `create` is set (1 with *id, 0 without one, or a
    // negative errno), what the file is where its description does not say (*identity: a generated
    // file's inode number; 0 for the others), and what makes the file again in a process the
    // description goes to (KERNEL_REMADE_BY_*). Optional: such a file stays its process's own.
    int (*share)(void *obj, int create, KernelObjectId *id, uint64_t *identity);
    uint8_t remade_by;
    // A host file travels in SCM_RIGHTS as its host handle (core/net/unix_socket.c) and, where its
    // open file description is the instance's (core/instance/object.h: what fork shares, flags and
    // readiness that every holder sees, an unnamed file's last reference), with that description, so
    // that the receiver's file is that description again. `description` gives it, made with
    // `create` when the file keeps one (1 with *id; 0 for a file whose description stays its
    // process's; or a negative errno); `join_description` makes the file the receiver made of the
    // handle this process's file of description `id`, which the process holds now (0, or a negative
    // errno with nothing changed). Optional, together.
    int (*description)(void *obj, int create, KernelObjectId *id);
    int (*join_description)(void *obj, struct Instance *instance, KernelObjectId id);
    // Next time the requested readiness can change, in monotonic nanoseconds, or -1.
    int64_t (*next_deadline_ns)(void *obj, uint32_t interest);
    int (*set_flags)(void *obj, unsigned open_flags);
    int (*get_flags)(void *obj);
    // Open a new description of the same inode through a procfs descriptor link.
    int (*reopen)(void *obj, uint64_t flags, GuestFdResource *out);
    // The file has no fasync operation (Linux's file_operations.fasync is NULL: a directory, a
    // generated file, an eventfd, a timerfd, an epoll file): signal-driven I/O is never set on it.
    // F_SETFL leaves O_ASYNC clear and F_GETFL never shows it, FIOASYNC to set it fails with
    // ENOTTY (core/fd/sys_file.c), as Linux's setfl and ioctl_fioasync, which leave FASYNC to
    // ->fasync. 0: the file may be signal-driven (a pipe, a socket, a terminal, a host file the
    // host watches, core/fd/fasync.h).
    uint8_t no_fasync;
    // For shared descriptions, atomically apply the selected fields and return the current state.
    // An enable only records the fd when it changes from off to on.
    void (*async_state)(void *obj, GuestFileAsync *state, unsigned fields);
    // A file that may send its own signal-driven I/O (a TCP socket of the instance's loopback,
    // core/net/inet_local.h): told of its open file's owner, signal and O_ASYNC as fcntl changes them
    // (`state`; NULL only asks), it returns 1 while it signals for itself, and the host does not
    // watch it (core/fd/fasync.c). Optional.
    int (*async_changed)(void *obj, const GuestFileAsync *state);
    int (*stat)(void *obj, KernelStat *out);
    // The file's size in bytes, as stat's st_size, without what else stat finds (a sparse file's
    // blocks may take the host a walk to count): for a caller that asks often, as a mapping asks
    // where its file ends (guest_file_end). A negative Linux errno to have the caller use stat.
    // Optional: NULL uses stat.
    int64_t (*size)(void *obj);
    // The inode held by the description, including after rename or unlink.
    int64_t (*xattr)(void *obj, KernelXattrOperation op, const char *name, void *value, size_t size, unsigned flags);
    // How coarse the file's change and modification times are, in nanoseconds: a write that comes
    // that long after the last change gets a later time (what core/task/image.h relies on to know a
    // file unchanged by its stat). 0 for a file whose bytes never change. Optional: NULL, or a
    // negative result, where the file system does not say.
    int64_t (*time_granularity)(void *obj);
    // Read the target of a symlink itself when opened with O_PATH | O_NOFOLLOW.
    int64_t (*readlink)(void *obj, char *out, size_t cap);
    int (*statfs)(void *obj, KernelStatfs *out);
    int (*fsync)(void *obj, int data_only);
    // Whether the file system takes the privileges from a regular file itself, under the lock its
    // mode changes take, in each write and change of size by a caller without CAP_FSETID (Linux's
    // file_remove_privs in write_iter, setattr's ATTR_KILL_SUID: kernel_mode_without_privs), as
    // tmpfs does. Otherwise core/ does it after a truncate, ftruncate or fallocate that grows the
    // file, from its stat and through chmod (core/fd/sys_file.c, remove_privs): a host's file,
    // whose host drops its own bits on write. The privileges include the file's capabilities
    // (security.capability, core/task/cred.h), which go for any caller; core/ takes them through
    // xattr's KXATTR_REMOVE, after the change and not in each write (core/task/cred.h's
    // KernelFileCaps names what that leaves open).
    unsigned removes_privs;
    // Change the inode's mode. The caller of fchmod filters O_PATH; pathname operations can
    // reach the inode through a magic link or with fchmodat2(AT_EMPTY_PATH).
    int (*chmod)(void *obj, uint32_t mode);
    // As KernelFsOps.chown, of the open file.
    int (*chown)(void *obj, uint32_t uid, uint32_t gid, uint32_t mode);
    // As KernelFsOps.utimens: UTIME_NOW already replaced, KERNEL_UTIME_OMIT kept.
    int (*utimens)(void *obj, const KernelTimespec times[2]);
    // Read the attribute of this open file. Size zero queries the value's length.
    int64_t (*getxattr)(void *obj, const char *name, void *out, size_t size);
    // Advisory locks that the file takes in the host, so that other processes see them: flock(2)
    // with LINUX_LOCK_* `operation`, and the fcntl lock commands LINUX_F_GETLK .. LINUX_F_OFD_SETLKW
    // with a Linux struct flock (core/fd/file_lock.h), which a GETLK command fills in. A wait drops
    // the process locks and ends with EINTR for a signal. -LINUX_ENOSYS means core/ keeps the
    // lock itself (core/fd/file_lock.h), as it does for files without these slots.
    int (*flock)(void *obj, int operation);
    int (*lock)(void *obj, int command, void *flock);
    // The locks of `flock` and `lock` the host holds for this open file: its own flock and OFD
    // locks, and the process's POSIX locks taken through it. Fills up to `capacity` of `held` and
    // returns how many there are, which may be more; -LINUX_ENOSYS when the host cannot tell.
    int (*held_locks)(void *obj, KernelHeldLock *held, size_t capacity);
    // Instance identity for core-managed advisory locks. A NULL id asks only whether this
    // file uses the instance table, without promoting its open description.
    int (*lock_description)(void *obj, KernelObjectId *id);
    KernelLockNamespace lock_namespace;
    // An fcntl command that core/ does not answer itself, such as F_ADD_SEALS, with its argument
    // as the guest passed it; NULL makes every such command EINVAL. Returns what fcntl returns.
    int64_t (*fcntl)(void *obj, uint32_t command, uint64_t argument);
    // A pipe's queue capacity. Zero queries it; a nonzero value requests that rounded size.
    // Returns the resulting capacity or a negative Linux errno.
    int64_t (*pipe_capacity)(void *obj, uint32_t size);
    // A pipe's queue as splice and tee use it (core/fd/sys_file.c), each a try that does not wait:
    // pipe_peek copies up to `size` bytes from `skip` bytes into it and leaves them there (-EAGAIN
    // while it has writers and no more, 0 at its end); pipe_drop takes `size` bytes from its front,
    // as a read that keeps none; pipe_room is how many bytes a write may put in it now (-EAGAIN
    // while it is full, -EPIPE, with SIGPIPE, without readers). A file that has them is a pipe.
    // Whether mmap(2) of the file makes anonymous memory, private or shared as asked, rather than a
    // view of the file: /dev/zero's (Linux's mmap_zero). NULL: it does not.
    int (*maps_anonymous)(void *obj);
    int64_t (*pipe_peek)(void *obj, void *out, size_t size, size_t skip);
    int64_t (*pipe_drop)(void *obj, size_t size);
    // Linux's link_pipe (tee) and splice_pipe_to_pipe (splice): up to `size` bytes from the front
    // of this pipe (a read end) to the back of `to`, a write end of a pipe with the same
    // KernelFileOps, copied, and taken from this one too where `move`, under both pipes' locks at
    // once, so that no reader or writer of either comes between (kernel_pipe_link). Does not wait:
    // -EAGAIN while this one is empty or `to` full, 0 at this one's end, -EPIPE (with SIGPIPE)
    // without readers of `to`. Optional: pipes of two kinds copy as other files do.
    int64_t (*pipe_link)(void *obj, void *to, size_t size, int move);
    int64_t (*pipe_room)(void *obj);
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
    // Every socket call on the file, with the guest's arguments as they came (core/net/socket.h,
    // guest_socket_operation; `operation` is a KernelSocketCall): a socket that core/ keeps whole
    // (AF_UNIX, core/net/unix_socket.c). When set, the slots above are not used.
    int64_t (*socket_call)(void *obj, const struct GuestSockets *sockets, unsigned operation, const uint64_t args[6]);
    // Single sendmsg on a socket that takes socket calls whole, with optional short-send status.
    int64_t (*socket_sendmsg)(void *obj, const struct GuestSockets *sockets, uint64_t address, uint32_t flags,
                              int *short_send);
    // Pending SO_ERROR for batched receives. Zero takes and clears it. A positive Linux errno
    // stores it and returns 0. A negative result means the operation itself failed.
    int (*socket_error)(void *obj, int error);
    // The name readlink("/proc/self/fd/N") shows for an open file that no file system names
    // (KernelFsOps.describe_file names the others): Linux's "pipe:[ino]", "socket:[ino]" or
    // "anon_inode:[eventfd]", written NUL-terminated (kernel_file_inode_name,
    // kernel_file_anon_name). Returns 0 or a negative Linux errno; NULL or an error leaves the
    // file without a name of its own.
    int (*describe)(void *obj, char *out, size_t cap);
    // The lines of its own that /proc/PID/fdinfo/N shows for the file after Linux's common ones (a
    // pidfd's "Pid:" and "NSpid:"), as process `observer` (canonical) sees them: written
    // NUL-terminated, each line ending in a newline. Returns 0 or a negative Linux errno. Optional.
    int (*fdinfo)(void *obj, int32_t observer, char *out, size_t cap);
    // The host file that does this file's I/O, for a kernel file that keeps one (a FUSE
    // passthrough open, core/fs/fuse/fusefs.c): what a mapping of the file maps
    // (guest_resource_host_file). Optional: NULL, or NULL returned, when there is none.
    const struct GuestFdResource *(*host_file)(void *obj);
    // The file's first `size` bytes, read-only, for the loader of execve (kernel_file_load): a
    // host file maps them, so the loader reads the page cache instead of a copy, and only the
    // pages it looks at; an image in memory (core/fs/imagefs.h) gives its own bytes. NULL, or
    // NULL returned: core/ reads the file instead. `unview` ends a
    // view. Optional.
    const unsigned char *(*view)(void *obj, size_t size);
    void (*unview)(const unsigned char *view, size_t size);
    // The host memory object that holds the file's bytes (core/host_memory.h), for a mapping of
    // [*offset, end) of the file: a handle of it in this process, which stays valid while the open
    // file does (*handle), where *offset of the file is in the object (*offset: unchanged where the
    // file's bytes are the object's, as a tmpfs file's; a device's mapping offset may name one of
    // several objects, as a DRM buffer's does, core/gpu/virtgpu.h), the object's size (*capacity:
    // what a view of it may cover), and the inode the mapping is of, which a snapshot records
    // (GuestRegion.object, *inode, never 0). What a tmpfs file maps (core/fs/tmpfs.h). Optional:
    // NULL, or -LINUX_ENODEV, for a file without one.
    int (*memory_object)(void *obj, uint64_t end, uint64_t *offset, int64_t *handle, uint64_t *capacity,
                         uint64_t *inode);
    // The host file whose bytes from *offset on are this file's, the same for as long as it is open
    // and they do not change (a host file's own, from 0; an image file system's pack, from the file's
    // data), and how many bytes it has in all (*size): a private mapping of this file may map that
    // file's pages instead of copying them (the loader, core/task/image.h, kernel_image_fill). A handle
    // MmSource.host_file takes, valid while the open file is. Optional: NULL, or -LINUX_ENODEV.
    int (*backing)(void *obj, int64_t *host_file, uint64_t *offset, uint64_t *size);
    // Each descriptor of it that a process closes or replaces, before the description goes if it
    // was the last (Linux's f_op->flush): what the closing process keeps of it, it lets go of.
    // Called in the closing process, without the table's lock. Optional.
    void (*flush)(void *obj);
    void (*close)(void *obj);
} KernelFileOps;

struct GuestFdResource {
    uintptr_t handle;
    void *metadata;
    GuestFileKind kind;
    void (*close)(GuestFdResource resource);
    const KernelFileOps *ops;
    // The mount the file was opened through (KernelMount.mountinfo_id), as Linux's struct file
    // keeps f_path.mnt: a bind mount's own, not its source's, and the same once a lazy unmount
    // took it out of the tree. Set where an open walks a path (kernel_path_stamp); 0 for a file of
    // no path (a pipe, a socket, an anonymous file), whose mount is the one whose file system
    // claims it, if any (kernel_files_file_mount). mount_root: the file is that mount's root
    // (statx's STATX_ATTR_MOUNT_ROOT of a descriptor).
    uint32_t mount_id;
    unsigned mount_root;
    unsigned immutable_data;
};

// What fcntl's signal-driven I/O commands keep with an open file description (core/fd/fasync.h).
struct GuestFileAsync {
    int32_t owner_type; // LINUX_F_OWNER_TID, _PID or _PGRP
    int32_t owner;      // its id, 0 for no owner
    int32_t signal;     // F_SETSIG: 0 sends SIGIO without the file's siginfo
    int32_t fd;         // the descriptor O_ASYNC was last set through, which the siginfo names
    int32_t async;      // O_ASYNC
    uint32_t owner_uid, owner_euid; // Credentials at F_SETOWN.
    uint64_t owner_identity; // the recipient's lifetime in the instance process table
};

typedef struct {
    GuestFileDescription *file;
    unsigned flags;
} GuestFdEntry;

// Locking. The table's contents (which open file a descriptor names) are under the process's
// KernelLocks.files. A call that holds it for writing (KSYS_LOCK_FD: dup2, epoll_ctl, execve) has
// the table to itself. Those that hold it for reading (KSYS_LOCK_PATH: open, stat, getdents, close,
// the descriptor commands of fcntl; KSYS_LOCK_FILE: read, write, send, receive) run beside each
// other, and `lock`, a spin lock held for a few loads and stores, orders what they change: a
// descriptor is filled in whole, then published (its entry's file, by an atomic store), so that a
// reader sees either nothing or all of it; one is taken away with its flags. Such a call may close
// a descriptor another of them is using, so one that uses an open file, not only looks whether it
// is there, holds a reference (guest_fd_acquire, which takes the lock) and gives it back with
// guest_file_release; the last reference may then go in that call. Only an open file whose
// KernelFileOps.concurrent says so is closed under the read side (guest_fd_close_concurrent); any
// other is closed holding the table alone.
//
// Descriptors are in chunks of GUEST_FD_CHUNK (fd_table.c): `first` holds 0 to GUEST_FD_CHUNK - 1,
// `more[c]` the c-th chunk once a descriptor in it was used. A chunk is made outside `lock` and
// published under it, and stays until the table is emptied (guest_fd_table_close_all), so that a
// reader that loads its pointer (an acquire) may use it without the lock as it uses the entries.
typedef struct {
    GuestFdEntry entries[GUEST_FD_CHUNK];
    uint64_t used[GUEST_FD_CHUNK_WORDS]; // which entries are in use; readers load the words alone
} GuestFdChunk;

struct GuestFdTable {
    GuestFdChunk first;
    GuestFdChunk *more[GUEST_FD_CHUNKS]; // [0] is never set: `first` is chunk 0
    uint32_t chunks_end; // 1 + the highest chunk made (atomic): no descriptor lies above it
    uint32_t lock;
    int soft_limit; // RLIMIT_NOFILE's soft limit, 0 to GUEST_FD_LIMIT (no more than a table holds): 0 gives none
    int32_t posix_lock_pid; // the table owner, when POSIX locks may exist through this table
    int32_t shared_owner_pid; // the process retaining the table for synchronous CLONE_FILES children
    struct KernelEpollRegistry *epolls;
    // Set by the event subsystem before installing the first descriptor.
    void (*on_file_destroy)(const GuestFileDescription *file);
};

// lseek's SEEK_DATA (3) and SEEK_HOLE (4) for a regular file of `size` bytes whose file system
// keeps no holes (Linux's generic_file_llseek_size): every byte is data, and the only hole is at
// the end. The position they move to, -LINUX_ENXIO at or past the end, -LINUX_EINVAL before the
// start; -LINUX_EINVAL for any other `whence`. A file system that knows its holes (a host file on
// a host that reports them) answers them itself.
enum { KERNEL_SEEK_DATA = 3, KERNEL_SEEK_HOLE = 4 };
int64_t kernel_seek_data_hole(int64_t size, int64_t offset, int whence);

static inline int32_t guest_fd_lock_owner(const GuestFdTable *table, int32_t caller) {
    return table->shared_owner_pid ? table->shared_owner_pid : caller;
}

// See "Locking" above; references to an open file are atomic.
void guest_fd_table_init(GuestFdTable *table);
// In a fork child whose memory the host's fork copied: the position locks its open files' copies
// may have been held with (guest_file_position_lock).
void guest_fd_table_forked(GuestFdTable *table);
// In a native fork's private copy, the new process starts without its parent's POSIX locks.
void guest_fd_table_after_fork(GuestFdTable *table);
// Sets RLIMIT_NOFILE's soft limit, brought within [0, GUEST_FD_LIMIT]: 0 is a limit (no descriptor
// is given), not its absence.
void guest_fd_set_limit(GuestFdTable *table, int limit);
// RLIMIT_NOFILE's soft limit as the table keeps it: no descriptor is given at or above it.
int guest_fd_soft_limit(const GuestFdTable *table);
GuestFileDescription *guest_fd_file(const GuestFdTable *table, int fd);
const GuestFdResource *guest_fd_get(const GuestFdTable *table, int fd);
// Take an owned reference before dropping the lock. Release it after reacquiring the lock.
GuestFileDescription *guest_fd_acquire(const GuestFdTable *table, int fd);
// Open file `fd` for a system call that uses it, as Linux's fdget: a reference the caller gives
// back with guest_file_release, so that a close beside the call (see "Locking") cannot let the
// file go while the call uses it. 0, -LINUX_EBADF, or KERNEL_RESTART_EXCLUSIVE when the call holds
// the process's tables only for reading (KSYS_LOCK_PATH, KSYS_LOCK_FILE) and the file does not
// allow that (KernelFileOps.concurrent): the call has done nothing yet and runs again holding
// them alone.
int guest_fd_use(const GuestFdTable *table, int fd, GuestFileDescription **out);
const GuestFdResource *guest_file_resource(const GuestFileDescription *file);
// The size of `file` as its stat says, UINT64_MAX where it cannot say (GuestMapping.end).
uint64_t guest_file_end(const GuestFileDescription *file);
// KernelFileOps.atomic_position: what runs under the position lock.
enum {
    KERNEL_POSITION_ATOMIC = 1, // read, write, readv, writev, lseek
    KERNEL_POSITION_PREAD = 2,  // pread, pwrite and their vector forms too: a host whose transfer at
                                // an offset moves the file's own position meanwhile (Windows)
};
// The open file's KernelFileOps.atomic_position, asked once and kept with the description.
unsigned guest_file_atomic_position(GuestFileDescription *file);
// Its access mode (KOPEN_ACCMODE) and KOPEN_PATH, which a description never changes (Linux's
// f_mode): asked of the resource once and kept with it, so a call that checks them asks the host
// nothing. The flags that do change (O_APPEND, O_NONBLOCK) are guest_resource_open_flags'.
int guest_file_access(GuestFileDescription *file);
// Its signal-driven I/O state, zero at first. Under the process's FD lock.
GuestFileAsync *guest_file_async(GuestFileDescription *file);
// Whether the first write through the description has removed the file's set-ID bits and
// capabilities already (core/fd/sys_file.c, file_remove_privs), marking it so: 0 the first time.
int guest_file_privileges_removed(GuestFileDescription *file);
// The process that set a lease on it last (core/instance/lease.h), whose lease goes with it; NULL
// while none did. A host fork child's copy names the process at the same address: the child's own.
const struct KernelProcess *guest_file_lease_holder(const GuestFileDescription *file);
void guest_file_set_lease_holder(GuestFileDescription *file, const struct KernelProcess *process);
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
void guest_file_release(GuestFileDescription *file);

// ---- A process's wrappers of the instance's open file descriptions ------------------------------
//
// An open file description the instance shares (an eventfd, a FIFO end, a socket, a tmpfs file:
// one SCM_RIGHTS or fork carries between processes) is one GuestFileDescription in each process
// that holds it, however many descriptors name it there: the process's wrapper, which owns the
// process's one hold of the description (core/instance/object.h). The process finds it by the
// description's object index, to share it when the description comes back to it. An entry is
// weak: the wrapper's object publishes it when the wrapper is made (description_created) and
// forgets it as the wrapper's last reference goes (close).
//
// Threads of a process use these beside each other (KSYS_LOCK_FILE: a receive that installs a
// right, the last reference of a wrapper going in a read), so the entries are under `lock`, a spin
// lock held for a load or a store; a finder takes a reference only of a wrapper whose count has
// not yet reached zero (guest_file_try_retain). Finding a description's wrapper or else making
// one is one step under `adopting` (guest_description_adopt_lock): two receivers of one
// description would otherwise make two wrappers, the first of which would let go of the
// process's one hold while the second still needs it. For the same reason a wrapper lets go of the
// hold under it too (guest_description_put). "The process" here is the host process: where it
// runs several guest processes (refactor/22-single-process.md, section 15), the wrappers, the
// entries and the hold are its, and the guest processes have locks of their own.
typedef struct {
    GuestFileDescription **entries; // `capacity` of them, by object index
    uint32_t capacity;
    uint32_t lock;
    KernelMutex adopting;
} GuestDescriptionFiles;

void guest_description_files_init(GuestDescriptionFiles *files, GuestFileDescription **entries, uint32_t capacity);
// In a fork child: the locks another thread of the parent may have held.
void guest_description_files_forked(GuestDescriptionFiles *files);
void guest_description_files_destroy(GuestDescriptionFiles *files);
// `wrapper` is the process's wrapper of description `index` from now on.
void guest_description_publish(GuestDescriptionFiles *files, uint32_t index, GuestFileDescription *wrapper);
// `wrapper`, whose last reference has gone, is no longer the wrapper of `index`, if it still was.
void guest_description_forget(GuestDescriptionFiles *files, uint32_t index, const GuestFileDescription *wrapper);
// The process's wrapper of `index` with a reference for the caller, or NULL when it has none or its
// wrapper is on its way out.
GuestFileDescription *guest_description_find(GuestDescriptionFiles *files, uint32_t index);
// The wrapper of `index` without a reference, or NULL, for a caller that holds the process's files
// for writing (KSYS_LOCK_FD): no thread of the process is in a call that could let it go.
GuestFileDescription *guest_description_peek(const GuestDescriptionFiles *files, uint32_t index);
// Around a find and the making of a wrapper when there is none. Acquire inside
// the syscall locks. No dropping and reacquiring them in this critical section.
void guest_description_adopt_lock(GuestDescriptionFiles *files);
void guest_description_adopt_unlock(GuestDescriptionFiles *files);
struct KernelObjects;
// `wrapper`, whose last reference has gone, was the process's wrapper of description `id`: it is
// not any more, and the process lets go of its one hold of the description (kernel_object_put),
// unless it has made another wrapper of it meanwhile. A finder does not take a wrapper on its way
// out (guest_file_try_retain), so a right received while the last descriptor of the description
// closes in another thread makes a new wrapper, which holds the description by the process's same
// one hold: the old wrapper must not let go of it then. Under `adopting` (or in the thread that
// holds it, while making a wrapper): either the new wrapper is published by now, or it is made
// after the hold went, and takes it again. Without `files`, the hold goes. Whether it went.
int guest_description_put(GuestDescriptionFiles *files, struct KernelObjects *objects, KernelObjectId id,
                          const GuestFileDescription *wrapper);
// A reference to `file` unless its last one has gone already: `file`, or NULL. For a finder that
// keeps `file` from being freed by other means (a lock its release takes).
GuestFileDescription *guest_file_try_retain(GuestFileDescription *file);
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
// The file's open flags (KOPEN_*). Resources without a flags callback default to read/write.
int guest_resource_open_flags(const GuestFdResource *resource);
// Install and add take ownership even on failure.
int guest_fd_install(GuestFdTable *table, int fd, GuestFdResource resource, unsigned flags);
int guest_fd_add(GuestFdTable *table, GuestFdResource resource, unsigned flags);
// 0 when guest_fd_add has a descriptor to give now, else -LINUX_EMFILE: what open asks before it
// looks at its path, as Linux takes the descriptor first (get_unused_fd_flags), so that an open at
// RLIMIT_NOFILE makes no file. A descriptor another thread takes meanwhile is not held for it.
int guest_fd_can_add(GuestFdTable *table);
// Gives the lowest free descriptor to an open file that already exists; takes over the caller's
// reference, and releases it on failure.
int guest_fd_add_file(GuestFdTable *table, GuestFileDescription *file, unsigned flags);
// The same at descriptor `fd`, closing what it held.
int guest_fd_install_file(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags);
int guest_fd_close(GuestFdTable *table, int fd);
int guest_fd_close_user(GuestFdTable *table, int fd, const uint64_t *guard);
void guest_fd_close_on_fork(GuestFdTable *table);
// The same for a call that holds the table only for reading (see "Locking"): 1, having done
// nothing, when the open file is not KernelFileOps.concurrent.
int guest_fd_close_concurrent(GuestFdTable *table, int fd);
// Detaches the descriptor before final_close can block. Used for an explicit socket close.
int guest_fd_close_with(GuestFdTable *table, int fd, void (*final_close)(GuestFdResource));
void guest_fd_close_on_exec(GuestFdTable *table);
// The lowest descriptor in use that is `fd` or above; -1 when there is none.
int guest_fd_next(const GuestFdTable *table, int fd);
// The number above every descriptor `table` may hold now: what a walk of every number needs to
// look at (select's nfds, close_range), as Linux's fdt->max_fds.
int guest_fd_table_end(const GuestFdTable *table);
// `copy`, an empty (zeroed or new) table, gets the descriptors of `table`, each with a reference
// of its own: what a new process started with vfork has, until it calls execve or exits. 0, or
// -LINUX_ENOMEM when a chunk could not be made, and `copy` is empty again.
int guest_fd_table_copy(const GuestFdTable *table, GuestFdTable *copy);
// Consume a descriptor-table copy after applying changes while the process's
// file table is exclusively owned. Keep locks on descriptors that stay open. `replaced` has a bit
// for each of GUEST_FD_LIMIT descriptors (GUEST_FD_BITMAP_WORDS words). `copy` is empty after.
void guest_fd_table_commit_copy(GuestFdTable *table, GuestFdTable *copy, const uint64_t *replaced);
// Closes every descriptor of `table`, and frees the chunks it made: it is as new after. Only
// where no other thread uses the table.
void guest_fd_table_close_all(GuestFdTable *table);
// Closes every descriptor of `table` and moves `saved` (a copy) into it.
void guest_fd_table_restore(GuestFdTable *table, GuestFdTable *saved);
int guest_fd_get_flags(const GuestFdTable *table, int fd);
int guest_fd_set_flags(GuestFdTable *table, int fd, unsigned flags);
enum {
    GUEST_FD_GUARD_CLOSE = 1, GUEST_FD_GUARD_DUP = 2, GUEST_FD_GUARD_SOCKET = 4,
    GUEST_FD_GUARD_FILEPORT = 8, GUEST_FD_GUARD_WRITE = 16,
    GUEST_FD_GUARD_ALL = 31,
};
unsigned guest_file_guard_flags(const GuestFileDescription *file);
uint64_t guest_file_guard(const GuestFileDescription *file);
void guest_file_set_guard(GuestFileDescription *file, uint64_t guard, unsigned flags);
int guest_fd_change_guard(GuestFdTable *table, int fd,
                          int has_old, uint64_t old_guard, unsigned old_flags,
                          int has_new, uint64_t new_guard, unsigned new_flags,
                          int has_fdflags, int *fdflags);
int guest_file_nosigpipe(const GuestFileDescription *file);
void guest_file_set_nosigpipe(GuestFileDescription *file, int enabled);
void guest_file_mark_epoll_watched(GuestFileDescription *file);
int guest_file_epoll_watched(const GuestFileDescription *file);
void guest_file_mark_locked(GuestFileDescription *file);
enum {
    GUEST_FILE_OBSERVER_OWNER = 1u << 0,  // descriptor owns event registrations (e.g. kqueue fd)
    GUEST_FILE_OBSERVER_TARGET = 1u << 1, // descriptor is watched by an observer (e.g. kevent fd)
};
void guest_file_mark_observer(GuestFileDescription *file, unsigned bits);
unsigned guest_file_observer_flags(const GuestFileDescription *file);
int guest_fd_add_guarded(GuestFdTable *table, GuestFdResource resource, uint64_t guard, unsigned guard_flags);
int guest_fd_replace(GuestFdTable *table, int fd, GuestFdResource resource);
// The lowest free descriptor `first` or above, below RLIMIT_NOFILE, made to name what `fd` names:
// -LINUX_EMFILE where there is none, as dup's alloc_fd (F_DUPFD's EINVAL for a `first` at or above
// the limit is its caller's: Linux's f_dupfd).
int guest_fd_dup(GuestFdTable *table, int fd, int first, unsigned flags);
int guest_fd_dup_exact(GuestFdTable *table, int fd, int target, unsigned flags);

#endif
