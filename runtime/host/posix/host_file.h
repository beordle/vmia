#ifndef ELF_RUNTIME_HOST_POSIX_HOST_FILE_H
#define ELF_RUNTIME_HOST_POSIX_HOST_FILE_H

// An open file, directory or stream of a POSIX host as a guest open file (core/fd/fd_table.h): a
// GuestFdResource of kind GUEST_FILE_NATIVE whose handle is the host descriptor, which is what a
// host maps or polls, and whose KernelFileOps do everything else core/ asks of it.
//
// Calls that can wait in the host (read and write of streams, fsync) drop the process locks
// through the KernelBlockHooks the file was opened with.

#include "core/util/debug_options.h"
#include "core/fd/fd_events.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/fd/owner.h"
#include "core/fs/hostfs.h"
#include "core/snapshot/snapshot.h"
#include "core/event/waiter.h"
#include "host/posix/serial.h"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>

extern const KernelFileOps host_file_ops;

// How a restore makes the host files no mount names again (core/snapshot/snapshot.h): the worker's standard
// streams (KERNEL_SNAPSHOT_FILE_HOST_STREAM: the restoring worker's) and pipes, with what they held
// (KERNEL_SNAPSHOT_FILE_HOST_PIPE; Linux hosts only take snapshots of a pipe that holds bytes).
// For KernelSnapshotRestore.host_kinds; they open files with KernelSnapshotRestore.block.
extern const KernelSnapshotFileKind host_file_snapshot_kinds[2];

// Makes `fd` a guest open file; takes `fd` in every case. `owner` is the file system that opened
// it (host/posix/dir_fs.h), NULL for standard streams and pipes. Returns 0 or a negative Linux
// errno.
int host_file_open(int fd, const void *owner, const KernelBlockHooks *block, GuestFdResource *out);
void host_file_set_owner_reader(GuestFdResource *resource, int (*read)(const void *, int, KernelOwner *));

typedef struct {
    int fd;
    uint64_t inode;
    int64_t offset;
    uint64_t length;
    int wait;      // `begin_read` may wait; else it says -LINUX_EAGAIN
    uint64_t seen; // the guard's own
} HostFileRead;

// Who hears of every change to the files of a file system before it is made, and may refuse it: for
// one that keeps an account of them, and has some of their bytes elsewhere (host/linux/cloudfs.h). What changes them by path is the file
// system's own to tell; an open file's changes are told here.
typedef enum {
    HOST_FILE_WRITE,      // `length` bytes at `offset`, or fewer: `begin` may make it less
    HOST_FILE_RESIZE,     // to `offset` bytes
    HOST_FILE_ATTRIBUTES, // its mode, owner, times or extended attributes
} HostFileChangeKind;

typedef struct {
    HostFileChangeKind kind;
    int fd;
    int64_t offset; // a write's; -1: where the file's position is, or its end for O_APPEND, filled in by `begin`
    uint64_t length;
    int synchronous; // a write's file is open with O_SYNC or O_DSYNC: `sync` follows it (`begin` says)
    uint64_t size, reserved; // the guard's own, from `begin` to `end`
    int again;               // the guard's own, from one attempt to the next; 0 for the first
} HostFileChange;

typedef struct {
    void *context;
    // 0, after which no other change to the file system is made until `end`; or a negative Linux errno, and
    // the change is not made.
    int (*begin)(void *context, HostFileChange *change);
    // `result`: the bytes written, 0, or an error. Whether a write is to be attempted once more, from `begin` on.
    int (*end)(void *context, HostFileChange *change, int64_t result);
    // Around a read: 0 once the bytes are in the file. Then, whether they may have gone from it meanwhile, and are to
    // be read again.
    int (*begin_read)(void *context, HostFileRead *read);
    int (*end_read)(void *context, const HostFileRead *read);
    // Before the file is mapped, or its descriptor given to a loader that maps it: its bytes are there from now on.
    // `writable`: they may change through the mapping, unseen.
    int (*map)(void *context, int fd, int writable);
    int (*sync)(void *context, int fd); // fsync, in place of the host's
    void (*stat)(void *context, KernelStat *status); // corrects what the host said
    uint64_t (*number)(void *context, uint64_t inode); // what the guest knows the host's inode number by, in a listing
    void (*statfs)(void *context, KernelStatfs *status);
} HostFileGuard;

// Every file opened for `owner` from now on has `guard` (host_file_open). Set before the first; `guard`
// lives as long as the process.
void host_file_set_guard(const void *owner, const HostFileGuard *guard);
// `resource`, a host file, is about to be mapped, `writable` when shared and writable: 0, or why it cannot be.
int host_file_prepare_mapping(const GuestFdResource *resource, int writable);

// The owner and the host descriptor of a host file; NULL and -1 when `resource` is not one.
// A host directory's open file: the hostfs over that directory (core/fs/hostfs.h), which its listing
// asks before it reads records. NULL: none.
void host_file_set_hostfs(GuestFdResource *resource, KernelHostfs *hostfs);
const void *host_file_owner(const GuestFdResource *resource);
int host_file_fd(const GuestFdResource *resource);
// How coarse the file system of `fd` keeps change times (KernelFileOps.time_granularity).
int64_t host_file_fd_time_granularity(int fd);
// Performs get/set/list/remove extended attribute operations on host descriptor `fd`,
// hiding VMIA's internal `user.vmia.*` attributes from the guest.
int64_t host_file_fd_xattr(int fd, KernelXattrOperation op, const char *name, void *value, size_t size, unsigned flags);

// Unified POSIX multi-process snapshot description key & cross-host-process share_file helpers
// (backed by Instance.snapshot_coord->shared_files[] and Instance.hold_handle/fetch_handle).
uint64_t posix_snapshot_description_key(const GuestFdResource *file);
int posix_snapshot_share_file(KernelSnapshotRestore *restore, unsigned id, GuestFileDescription **file);
void posix_snapshot_release_shared_files(struct Instance *inst);

// A host file that may be unnamed (core/host_unnamed.h): one open(O_TMPFILE) made in directory
// `origin` (its path in its file system), or one another process sent (`origin` NULL: what it was
// is the host's to say). While it keeps a staging name, its link count leaves that name out, its
// magic link reads "ORIGIN/#INO (deleted)" as Linux's (host_file_unnamed_describe: 1 with that, 0
// for a file that is no such one now), and the description's last reference removes the name.
void host_file_note_unnamed(GuestFdResource *resource, const char *origin);
int host_file_unnamed_describe(const GuestFdResource *resource, char *out, size_t cap);

// Serial ports (host/posix/serial.h). host_serial_file makes `fd`, which host_serial_open gave, guest
// port `port`'s open file: it is the guest's device of that name (stat, its terminal number), its
// requests the host's. Takes `fd` in every case. host_file_set_serials names the ports of the
// instance, by which a serial port that comes from another process (host_file_handoff) is one
// again; set before any is handed over, and never changed.
int host_serial_file(int fd, unsigned port, const KernelBlockHooks *block, GuestFdResource *out);
void host_file_set_serials(const HostSerialConfig *config);

// What an exec record's descriptors (core/task/exec_record.h) need of host files: the descriptor, which
// travels in SCM_RIGHTS (as many as one message takes beside a reply socket: host/posix/ipc.h),
// and the owner, by the prefix of the mount that is its file system (the
// new worker has the same mounts). A file whose file system is no mount of the process's stays.
struct KernelHandoffFiles;
extern const struct KernelHandoffFiles host_file_handoff;

// A host `struct stat` as Linux reports it. Files the host user owns belong to the standard user
// (refactor/15-credentials.md, section 4), others to root; host_owner_apply_at adds the owner the
// guest gave the file.
void host_stat_to_kernel(const struct stat *host, KernelStat *out);

// Owners the guest gave host files (core/fd/owner.h), which a file records in an extended attribute:
// for the file `name` in directory `dir` (not following a symbolic link with `nofollow`), or for
// the open file `dir` itself with name ".".
//   host_owner_apply_at: what *status, the host's stat of the file, says once its record applies.
//   host_owner_chown_at: the file's owner, group and mode (07777) become these (KernelFsOps.chown).
//   host_owner_chmod_at: the file's mode becomes `mode` (07777): its record first, then the host
//   file's permission bits. 0, or a negative Linux errno: EPERM for a set-ID or sticky bit where
//   the file can have no record (a host that keeps none, a FIFO, socket or device of the host's).
// The host file holds the permission bits alone (HOST_FILE_PERMISSIONS): set-user-ID, set-group-ID
// and sticky are the guest's, in the record (refactor/15-credentials.md, section 4). A file made
// before that may still carry them on the host and have no record: its stat shows them
// (kernel_owner_apply), and its next chmod or chown moves them into the record.
// --debug test-owner-unsupported makes the host keep no records, as a file system without
// extended attributes.
enum { HOST_FILE_PERMISSIONS = 0777 };
extern const DebugOptionInfo host_file_debug_options[];
void host_owner_apply_at(int dir, const char *name, int nofollow, KernelStat *status);
int host_owner_chown_at(int dir, const char *name, int nofollow, uint32_t uid, uint32_t gid, uint32_t mode);
int host_owner_chmod_at(int dir, const char *name, int nofollow, uint32_t mode);
// The calls behind a record, on the file `name` in `dir` (".": `dir` itself): its stat (into `value`,
// a struct stat), or its attribute read (up to `size` bytes), written or removed. host_owner_attribute
// makes them itself, lending the owner's permission bit where the host refuses a file its user owns;
// a caged worker, which has no attribute calls (nor path calls without Landlock), has the broker
// make them for it (host/linux/broker.c, BIO_OWNER). Return the size of what was read (0 for a write
// or a removal), or -1 with errno. HOST_OWNER_PROBE changes nothing: 0 when this process may write
// the record (the host's own check, made by removing an attribute no file has, HOST_OWNER_PROBE_XATTR,
// and the owner's lent permission as a write would lend it), or -1 with the host's errno.
typedef enum { HOST_OWNER_STAT, HOST_OWNER_GET, HOST_OWNER_SET, HOST_OWNER_REMOVE, HOST_OWNER_PROBE } HostOwnerOp;
#define HOST_OWNER_PROBE_XATTR "user.vmia.probe" // never written: what HOST_OWNER_PROBE removes
typedef ssize_t (*HostOwnerBroker)(int dir, const char *name, int nofollow, HostOwnerOp op, void *value, size_t size);
ssize_t host_owner_attribute(int dir, const char *name, int nofollow, HostOwnerOp op, void *value, size_t size);
// Marks the worker as seccomp-caged: its owner calls go to the owner broker (none: it keeps no
// records), and the /proc/self/fd pipe reopen is refused. A chown's chmod goes to the fchmod broker
// and the fchmodat broker; an open file's times (futimens) go to the futimens
// broker, which, as fchmod's, refuses a file on a read-only mount.
void host_file_set_caged(int caged);
int host_file_is_caged(void);
// The worker opens no host path itself: its broker does (Linux without Landlock), and opens a
// descriptor's file again for a magic link's reopen (KernelFileOps.reopen): `fn` takes the
// descriptor and the host's open flags and returns a new descriptor, or -1 with errno.
void host_file_set_reopen_broker(int (*fn)(int fd, int host_flags));
void host_file_set_owner_broker(HostOwnerBroker broker);
void host_file_set_fchmod_broker(int (*fn)(int fd, unsigned mode));
void host_file_set_fchmodat_broker(int (*fn)(int dir, const char *name, unsigned mode));
// fchmod of a descriptor that may be O_PATH, as a directory of a root is: Linux refuses that one
// (EBADF) and takes its /proc/self/fd name, which musl's fchmod does by itself and glibc's does not.
int host_file_fchmod(int fd, unsigned mode);
// A resolved path component. The broker never follows a final symlink. Returns -1 with errno on failure.
int host_file_fchmodat(int dir, const char *name, unsigned mode, int nofollow);
void host_file_set_futimens_broker(int (*fn)(int fd, const struct timespec times[2]));
// A guest's extended attribute `attribute` (KXATTR_SET, _GET, _REMOVE; KXATTR_LIST lists the names,
// `attribute` unused) of the file `name` in `dir`, as Linux's calls take value, size and flags
// (KXATTR_CREATE, KXATTR_REPLACE). `name` NULL is the open file `dir` itself, by the f* calls alone
// (EBADF for an O_PATH descriptor, as Linux's); "." is the file `dir` names, through its path where
// it is an O_PATH descriptor. `name` is not followed when `nofollow`. host_xattr_at makes the call
// itself; a caged worker, which has no attribute calls, has the broker make it (host/linux/broker.c,
// BIO_XATTR), which never follows a name (the worker's walk has resolved its links) and refuses
// vmia's own attributes (user.vmia.*). Return the size read or listed (0 for a write or a removal),
// or -1 with errno.
// vmia's own attributes (the owner record, the probe, Darwin's directory flags and storage labels)
// are under this prefix: the guest never sees, sets or removes one.
#define HOST_INTERNAL_XATTR_PREFIX "user.vmia."
int host_xattr_is_internal(const char *name);
typedef ssize_t (*HostXattrBroker)(int dir, const char *name, int nofollow, KernelXattrOperation op,
                                   const char *attribute, void *value, size_t size, unsigned flags);
ssize_t host_xattr_at(int dir, const char *name, int nofollow, KernelXattrOperation op, const char *attribute,
                      void *value, size_t size, unsigned flags);
void host_file_set_xattr_broker(HostXattrBroker broker);
// host_xattr_at where this process may make it, or the broker: the size, or a negative Linux errno
// (EOPNOTSUPP for a caged worker without the broker).
int64_t host_file_xattr_at(int dir, const char *name, int nofollow, KernelXattrOperation op, const char *attribute,
                           void *value, size_t size, unsigned flags);
// Internal VMIA directory/storage attributes (user.vmia.dirflags, user.vmia.rootless) on a held fd
// (regular or O_PATH): routed through a dedicated broker when caged so BIO_XATTR still blocks all
// user.vmia.* names from guest xattr syscalls. Return size read (0 for set/remove) or -1 with errno.
typedef ssize_t (*HostInternalXattrBroker)(int fd, KernelXattrOperation op, const char *attribute, void *value,
                                           size_t size);
void host_file_set_internal_xattr_broker(HostInternalXattrBroker broker);
ssize_t host_file_internal_xattr(int fd, KernelXattrOperation op, const char *attribute, void *value, size_t size);
ssize_t host_file_internal_xattr_opath(int fd, KernelXattrOperation op, const char *attribute, void *value,
                                       size_t size);
// The locks a caged worker holds on an open file (a snapshot's list) come from the broker, which
// reads the worker's /proc fdinfo: the cage opens no /proc path.
void host_file_set_fd_locks_broker(ssize_t (*fn)(int fd, char *out, size_t cap));
// The record itself, for core/fs/hostfs.h: read (1 with *out, 0 when the file has none, or a negative
// Linux errno) and written (NULL removes it; -LINUX_EPERM where the host keeps none). Never follows
// `name`.
int host_owner_read_at(int dir, const char *name, KernelOwner *out);
int host_owner_write_at(int dir, const char *name, const KernelOwner *record);
// The record of open file `fd` written (core/fs/hostfs.h, a file made with its record).
int host_owner_write_fd(int fd, const KernelOwner *record);
// The record of `name` in `dir`, a file this process has just made and nothing knows yet: in one call
// where the host has setxattrat, else as host_owner_write_at.
int host_owner_write_new(int dir, const char *name, const KernelOwner *record);
// security.capability (core/task/cred.h) of `name` in `dir` ("." with an open file's descriptor):
// kept in the file's owner record (core/fd/owner.h, version 3), never in the host's own attribute
// of that name, which the host's kernel would act on. As an attribute call: KXATTR_GET, KXATTR_SET
// (with KXATTR_CREATE or KXATTR_REPLACE) and KXATTR_REMOVE. host_owner_has_fcaps_at says whether
// a list shows the name.
int64_t host_owner_fcaps_at(int dir, const char *name, int nofollow, KernelXattrOperation op, void *value, size_t size,
                            unsigned flags);
int host_owner_has_fcaps_at(int dir, const char *name, int nofollow);
// Whether this process may write the record of `name` in `dir` (core/fs/hostfs.h, may_record),
// writing nothing: 0, or -LINUX_EACCES or -LINUX_EPERM where the host refuses this user,
// -LINUX_EROFS on a read-only host mount, -LINUX_EOPNOTSUPP where it keeps no records, another
// negative errno. Never follows `name`.
int host_owner_may_write_at(int dir, const char *name);

// A host `struct statvfs` as Linux's statfs reports it.
void host_statfs_to_kernel(const struct statvfs *host, KernelStatfs *out);

// Times as KernelFsOps.utimens takes them, as the host's utimensat and futimens take them.
void host_times_from_kernel(const KernelTimespec times[2], struct timespec out[2]);

// KOPEN_* open flags as the host's O_* flags; O_CLOEXEC is always set, the guest's close-on-exec
// flag lives in its descriptor table. -1 for flags the host cannot express (O_TMPFILE).
int host_open_flags(uint64_t kflags);

#endif
