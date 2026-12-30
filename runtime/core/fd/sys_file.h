#ifndef ELF_RUNTIME_CORE_SYS_FILE_H
#define ELF_RUNTIME_CORE_SYS_FILE_H

// The file system calls of a process whose files are on the mount table (refactor/03-files.md,
// 3b and 3c): every operation by path or on an open file, answered from KernelFiles, the file
// systems mounted in it and the KernelFileOps of its open files.
//
// core/syscall.c calls them on the process's KernelFiles (KernelProcess.files), with the arguments
// as it normalizes them (below).

#include "core/fd/file_lock.h"
#include "core/fd/files.h"
#include "core/guest.h"
#include "core/task/cred.h"

// The calls, by what kernel_files_operation does.
typedef enum {
    KFILE_OPENAT, KFILE_FSTAT, KFILE_STATAT, KFILE_STATX, KFILE_STATFS, KFILE_FSTATFS,
    KFILE_PREAD, KFILE_PWRITE, KFILE_FCHMOD, KFILE_LSEEK, KFILE_FCNTL, KFILE_IOCTL,
    KFILE_FCHOWN, KFILE_FCHOWNAT, KFILE_GETCWD, KFILE_CHDIR, KFILE_GETDENTS, KFILE_ACCESSAT,
    KFILE_FTRUNCATE, KFILE_FALLOCATE, KFILE_FLOCK, KFILE_UNLINKAT, KFILE_MKDIRAT, KFILE_MKNODAT,
    KFILE_UMASK, KFILE_RENAMEAT, KFILE_LINKAT, KFILE_SYMLINKAT, KFILE_READLINKAT, KFILE_FCHMODAT,
    KFILE_UTIMENSAT, KFILE_FSYNC, KFILE_FCHDIR, KFILE_TRUNCATE,
    // mount(2) and umount2(2), with Linux's arguments.
    KFILE_MOUNT, KFILE_UMOUNT,
    // setxattr, getxattr, listxattr and removexattr with Linux's arguments, and in args[5] how
    // the file is named (KFILE_XATTR_*): their l* and f* forms are the same operations.
    KFILE_SETXATTR, KFILE_GETXATTR, KFILE_LISTXATTR, KFILE_REMOVEXATTR,
    // sendfile(2), copy_file_range(2) and fadvise64(2), with Linux's arguments.
    KFILE_SENDFILE, KFILE_COPY_FILE_RANGE, KFILE_FADVISE,
    // openat2(2), with Linux's arguments: struct open_how in the guest's encoding of O_* flags.
    KFILE_OPENAT2,
    // splice(2) and tee(2), with Linux's arguments.
    KFILE_SPLICE, KFILE_TEE,
    // readahead(2), with Linux's arguments.
    KFILE_READAHEAD,
} KernelFileCall;

enum { KFILE_XATTR_PATH, KFILE_XATTR_LINK, KFILE_XATTR_FD, KFILE_XATTR_FORM_MASK = 0xf, KFILE_XATTR_UNPREFIXED = 0x10 };

// Where the arguments differ from the system call's own:
//   KFILE_UTIMENSAT  args[4] is how `times` is laid out: utimensat's timespecs, utimes's timevals
//                    or utime's utimbuf (KERNEL_TIMES_*); utimes and utime come with AT_FDCWD
//                    and flags 0
//   KFILE_GETDENTS   args[3] nonzero asks for the old getdents's linux_dirent records
//   KFILE_FCHMODAT   args[3] is fchmodat2's flags, 0 for fchmodat and chmod
enum { KERNEL_TIMES_TIMESPEC = 0, KERNEL_TIMES_TIMEVAL = 1, KERNEL_TIMES_UTIMBUF = 2 };

int64_t kernel_files_operation(KernelFiles *files, const GuestMemory *memory, KernelFileCall op,
                               const uint64_t args[6]);

// openat can prohibit symbolic links and can open a directory with search access alone.
enum { KERNEL_OPEN_SEARCH = 0x100 };
int64_t kernel_files_openat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                            unsigned path_flags);
int64_t kernel_files_openat_guarded(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                                    unsigned path_flags, uint64_t guard, unsigned guard_flags);
int64_t kernel_files_unlinkat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                              unsigned path_flags);

// Checks the guest's policy before making a new executable mapping of an open file.
int kernel_files_check_exec_map(const KernelFiles *files, int fd);
// What mmap(2) asks of the open file `fd` before it maps it, as Linux's do_mmap: EBADF; EACCES for
// a file not open for reading, or for writing where a shared mapping may write; EINVAL for an
// unknown mapping type. 1 where the mapping is anonymous memory instead (KernelFileOps.
// maps_anonymous: /dev/zero), else 0: the host maps the file, or answers ENODEV.
int kernel_files_map_check(const KernelFiles *files, int fd, uint64_t prot, uint64_t flags);
// Checks execution of the retained program or a script's retained interpreter.
int kernel_files_check_exec(const KernelFiles *files, const GuestFileDescription *file, int interpreter,
                            uint16_t *release_policy);

// Update the named entry, or the open file if address is zero. NULL times means now.
int64_t kernel_files_set_times(KernelFiles *files, const GuestMemory *memory, int fd, uint64_t address,
                               uint64_t flags, const KernelTimespec times[2]);

// Creates an instance-shared pipe owned by the caller's filesystem credentials.
struct Instance;
int kernel_files_pipe(struct Instance *instance, GuestFdTable *files, const GuestMemory *memory,
                      uint64_t output, uint64_t flags);

// read, write, readv and writev of open file `file`, which the caller holds a reference to: guest
// memory `vectors` (already checked) through a staging buffer, at the file's position, under its
// position lock where the file asks for one (KernelFileOps.atomic_position). The process locks are
// dropped while the file waits (KernelFiles.block).
int64_t kernel_files_transfer(KernelFiles *files, GuestFileDescription *file, const GuestMemory *memory,
                              const GuestIOVec *vectors, size_t count, int writing, int scalar);
// The open file a system call on descriptor `fd` works on (a reference given back with
// guest_file_release). A call that parked (core/event/park.h) runs again on the file its first run
// found, as Linux's fdget holds that file for the whole call: a close or dup2 of the descriptor
// while the call waits changes nothing for it. `which` tells a call's files apart: 0 for its only
// one or a copy's source, 1 for a copy's target.
struct KernelTask;
// Without taking it: what the park of the task's call keeps as its file `which`, or NULL.
GuestFileDescription *kernel_call_file_kept(const struct KernelTask *task, unsigned which);
int kernel_call_file_use(struct KernelTask *task, GuestFdTable *table, int fd, unsigned which,
                         GuestFileDescription **out);
// Has the park keep `file` as the call's file `which`, for its run again.
int kernel_call_file_keep(struct KernelTask *task, unsigned which, GuestFileDescription *file);
// After the call ran on its one `file` with the park open since `was_open` (kernel_park_open): a
// call that parks keeps `file`; `result` back, or an errno if it cannot.
int64_t kernel_call_file_park(struct KernelTask *task, int was_open, GuestFileDescription *file, int64_t result);

// pread, pwrite, preadv, pwritev and their v2 forms at an offset: the same, at file offset
// `offset` (not negative), the file's own offset untouched. Check the description before the buffers.
int kernel_file_positioned_error(GuestFileDescription *file, int writing);
int64_t kernel_files_transfer_at(GuestFileDescription *file, const GuestMemory *memory, const GuestIOVec *vectors,
                                 size_t count, int writing, int64_t offset);

// The advisory locks a snapshot saves for open file `file` of `process`: the flock and OFD locks
// it holds, and the process's POSIX locks on its file that the instance's table keeps or the host
// lists through this file (KernelFileOps.held_locks). Fills up to `capacity` of `held` and
// returns how many there are, or a negative errno. A host that cannot list its locks lists none.
struct KernelProcess;
int kernel_files_locks_held(KernelFiles *files, struct KernelProcess *process, const GuestFileDescription *file,
                            KernelHeldLock *held, size_t capacity);
// Takes `lock` again for `process` through `file`, as a restore does, without waiting:
// 0, -LINUX_EAGAIN when another holds a lock in the way, or another negative errno.
int kernel_files_lock_retake(KernelFiles *files, struct KernelProcess *process, GuestFileDescription *file,
                             const KernelHeldLock *lock);

// POSIX / OFD byte-range lock on open `fd` using a host-memory LinuxFlock struct (for Darwin ABI translation).
int64_t kernel_files_fcntl_lock(KernelFiles *files, int fd, int command, LinuxFlock *lock);

// chdir to `path`, a host string: for setting a process's first working directory.
int kernel_files_chdir(KernelFiles *files, const char *path);
int64_t kernel_files_chroot(KernelFiles *files, const GuestMemory *memory, uint64_t address);
int kernel_files_chroot_path(KernelFiles *files, const char *name);

// Create a special inode at an already resolved entry, applying the guest's permissions and owner.
// `mode` is as the call asked; `umask` is taken off it, or by a file system that keeps POSIX ACLs
// only where the directory has no default ACL (vfs_prepare_mode).
int kernel_files_mknod(const KernelPath *path, uint32_t mode, uint64_t device, uint32_t umask);
// A directory at an already resolved entry, of permissions `mode` less `umask` as for mknod,
// owned as mkdir(2) makes it.
int kernel_files_mkdir(const KernelPath *path, uint32_t mode, uint32_t umask);
// Create a directory and any missing parent directories at host-string guest path `path`.
int kernel_files_mkdir_path(KernelFiles *files, const char *path, uint32_t mode);

// Opens guest path `path` (a host string) for the host itself, with open flags `kflags`: the open
// file, with a reference, in *file. Returns 0 or a negative errno.
int kernel_files_open(KernelFiles *files, const char *path, uint64_t kflags, GuestFileDescription **file);
int kernel_files_open_action(KernelFiles *files, const char *path, uint64_t kflags, GuestFileDescription **file);

// The whole contents of a file that execve loads: a view the host mapped (KernelFileOps.view),
// or a copy. Read-only either way. With what the file was before any of it was read: its stat,
// and the host's wall clock taken just before that stat, by which core/task/image.h tells whether
// the bytes are still the file's.
typedef struct {
    const unsigned char *data;
    size_t size;
    void (*unview)(const unsigned char *view, size_t size); // NULL for a copy (malloc'ed)
    KernelStat status;
    int64_t read_ns; // kernel_clock_realtime_ns
} KernelFileBytes;

// The whole contents of the regular file at guest path `path`, which the guest may execute, for
// loading programs and their interpreters; with `file`, *file is the open file it was read from,
// with a reference (for /proc/self/exe). Returns 0 or a negative errno. Release the bytes with
// kernel_file_bytes_release.
int kernel_files_load(KernelFiles *files, const char *path, KernelFileBytes *bytes, GuestFileDescription **file);
// The same of an open file: a program a host was handed open rather than by path.
int kernel_file_load(GuestFileDescription *file, KernelFileBytes *bytes);
void kernel_file_bytes_release(KernelFileBytes *bytes);
// The contents of the regular file at guest path `path` (links followed), for the kernel's own
// reading of the guest's configuration: its first `limit` bytes at most, and a 0 byte after them,
// in *data (malloc'ed), their count in *size. Returns 0 or a negative errno.
int kernel_files_read(KernelFiles *files, const char *path, size_t limit, unsigned char **data, size_t *size);
// Whether guest path `path` names a file (links followed).
int kernel_files_exists(KernelFiles *files, const char *path);
// The stat of an open file, as fstat reports it.
int kernel_file_stat(const GuestFileDescription *file, KernelStat *out);
// The file capabilities of `file` (security.capability, core/task/cred.h) as its file system keeps
// them: their size in `value`, or a negative Linux errno (-LINUX_ENODATA: none, -LINUX_ERANGE: a
// value larger than any revision).
int64_t kernel_file_caps_value(const GuestFileDescription *file, unsigned char value[KERNEL_FCAPS_MAX]);
// As stat_at, with a writable path buffer for whole-path retries. Optionally return
// the absolute name reached by the same walk (including symlink resolution).
int kernel_files_stat_named(KernelFiles *files, int dirfd, char name[KERNEL_PATH_MAX], unsigned flags,
                            KernelStat *out, const KernelMount **mount, char *absolute, size_t capacity);
int kernel_files_stat_at(KernelFiles *files, const GuestMemory *memory, int dirfd, uint64_t address,
                         unsigned flags, KernelStat *out, const KernelMount **mount);

// BSD/Darwin sendfile(fd, s, offset, len, hdtr, flags): sends optional headers, bytes from regular
// file `fd` at `offset`, and optional trailers to stream socket `s`, writing total bytes sent to
// `*len` in guest memory and returning 0 or a negative Linux errno.
int64_t kernel_files_sendfile_bsd(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]);

// Flags for kernel_files_clonefileat (matching Darwin CLONE_* bits).
enum {
    KERNEL_CLONE_NOFOLLOW = 0x0001,
    KERNEL_CLONE_NOOWNERCOPY = 0x0002,
    KERNEL_CLONE_ACL = 0x0004,
    KERNEL_CLONE_NOFOLLOW_ANY = 0x0008,
    KERNEL_CLONE_RESOLVE_BENEATH = 0x0010,
};

// Clone `src` (by path when `src_path != 0`, or open `src_fd` when `src_path == 0`) to a new
// non-existing entry `dst` under `dst_dirfd`. Regular files and symlinks are cloned; directories
// and non-cloneable types return -LINUX_EOPNOTSUPP.
int64_t kernel_files_clonefileat(KernelFiles *files, const GuestMemory *memory,
                                 int src_dirfd, uint64_t src_path,
                                 int dst_dirfd, uint64_t dst_path, uint32_t flags);

#endif
