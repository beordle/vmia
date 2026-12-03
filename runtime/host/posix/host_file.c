// Host files of a POSIX host as guest open files (host_file.h).

#include "host_file.h"
#include "../../core/errno_map.h"
#include "../../core/file_lock.h"
#include "../../core/fs/kernfs.h"
#include "../../core/guest.h"
#include "../../core/sys_signal.h"
#include "../../core/task.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif

typedef struct {
    int fd;
    const void *owner;
    const KernelBlockHooks *block;
    // A directory's listing, opened at the first getdents; positions are telldir cookies. An
    // entry read but not yet returned (it did not fit) waits in `pending`.
    DIR *listing;
    struct dirent pending;
    long pending_next;
    int has_pending;
} HostFile;

static int64_t result_of(int64_t value) { return value < 0 ? -(int64_t)linux_errno_from_posix(errno) : value; }

static void block_begin(const HostFile *file) {
    if (file->block && file->block->unlock_before_sleep) file->block->unlock_before_sleep(file->block->ctx);
}

static void block_end(const HostFile *file) {
    if (file->block && file->block->lock_after_sleep) file->block->lock_after_sleep(file->block->ctx);
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    HostFile *file = object;
    block_begin(file);
    ssize_t count = read(file->fd, buffer, length);
    int64_t result = result_of(count);
    block_end(file);
    return result;
}

static int64_t file_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    HostFile *file = object;
    block_begin(file);
    ssize_t count = write(file->fd, buffer, length);
    int64_t result = result_of(count);
    block_end(file);
    return result;
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    return result_of(pread(((HostFile *)object)->fd, buffer, length, (off_t)offset));
}

static int64_t file_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    return result_of(pwrite(((HostFile *)object)->fd, buffer, length, (off_t)offset));
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    HostFile *file = object;
    if (file->listing) {
        // A directory: positions are those getdents gave out.
        if (whence != SEEK_SET || offset < 0) return -LINUX_EINVAL;
        file->has_pending = 0;
        if (offset == 0) rewinddir(file->listing);
        else seekdir(file->listing, (long)offset);
        return offset;
    }
    if (whence > SEEK_END) return -LINUX_EINVAL; // SEEK_DATA and SEEK_HOLE
    return result_of(lseek(file->fd, (off_t)offset, whence));
}

static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    HostFile *file = object;
    if (!file->listing) {
        struct stat status;
        if (fstat(file->fd, &status)) return result_of(-1);
        if (!S_ISDIR(status.st_mode)) return -LINUX_ENOTDIR;
        int copy = dup(file->fd);
        if (copy < 0) return result_of(-1);
        file->listing = fdopendir(copy);
        if (!file->listing) {
            int error = errno;
            close(copy);
            return -linux_errno_from_posix(error);
        }
        rewinddir(file->listing);
    }
    size_t used = 0;
    for (;;) {
        if (!file->has_pending) {
            errno = 0;
            struct dirent *entry = readdir(file->listing);
            if (!entry) {
                if (errno) return used ? (int64_t)used : result_of(-1);
                break;
            }
            file->pending = *entry;
            file->pending_next = telldir(file->listing);
            file->has_pending = 1;
        }
        size_t size = kernel_dirent64((unsigned char *)buffer + used, capacity - used, (uint64_t)file->pending.d_ino,
                                      file->pending_next, file->pending.d_type, file->pending.d_name);
        if (!size) {
            if (!used) return -LINUX_EINVAL; // the buffer cannot hold one record
            break;
        }
        used += size;
        file->has_pending = 0;
    }
    return (int64_t)used;
}

static int file_ftruncate(void *object, int64_t length) {
    return (int)result_of(ftruncate(((HostFile *)object)->fd, (off_t)length));
}

// Terminal requests: Linux's own on a Linux host, where the argument layouts are the same. Other
// hosts translate termios in their terminal objects instead.
static int64_t file_ioctl(void *object, uint32_t request, void *argument) {
    HostFile *file = object;
    if (request == KERNEL_FIONREAD) {
        int available = 0;
        if (ioctl(file->fd, FIONREAD, &available)) return result_of(-1);
        memcpy(argument, &available, sizeof(available));
        return 0;
    }
#ifdef __linux__
    return result_of(ioctl(file->fd, request, argument));
#else
    return -LINUX_ENOTTY;
#endif
}

static int file_get_flags(void *object) {
    int flags = fcntl(((HostFile *)object)->fd, F_GETFL);
    if (flags < 0) return (int)result_of(-1);
    int access = flags & O_ACCMODE;
    return (access == O_WRONLY ? KOPEN_WRONLY : access == O_RDWR ? KOPEN_RDWR : KOPEN_RDONLY) |
           (flags & O_APPEND ? KOPEN_APPEND : 0) | (flags & O_NONBLOCK ? KOPEN_NONBLOCK : 0);
}

static int file_set_flags(void *object, unsigned open_flags) {
    HostFile *file = object;
    int flags = fcntl(file->fd, F_GETFL);
    if (flags < 0) return (int)result_of(-1);
    flags &= ~(O_APPEND | O_NONBLOCK);
    flags |= (open_flags & KOPEN_APPEND ? O_APPEND : 0) | (open_flags & KOPEN_NONBLOCK ? O_NONBLOCK : 0);
    return (int)result_of(fcntl(file->fd, F_SETFL, flags));
}

static KernelTimespec timespec_of(time_t sec, long nsec) { return (KernelTimespec){(int64_t)sec, nsec}; }

void host_stat_to_kernel(const struct stat *host, KernelStat *out) {
    *out = (KernelStat){
        .dev = (uint64_t)host->st_dev,
        .ino = (uint64_t)host->st_ino,
        .nlink = (uint64_t)host->st_nlink,
        .mode = (uint32_t)host->st_mode,
        .uid = host->st_uid == getuid() ? guest_effective_uid() : 0,
        .gid = host->st_gid == getgid() ? guest_effective_gid() : 0,
        .rdev = (uint64_t)host->st_rdev,
        .size = (int64_t)host->st_size,
        .blksize = (int64_t)host->st_blksize,
        .blocks = (int64_t)host->st_blocks,
#ifdef __APPLE__
        .atime = timespec_of(host->st_atimespec.tv_sec, host->st_atimespec.tv_nsec),
        .mtime = timespec_of(host->st_mtimespec.tv_sec, host->st_mtimespec.tv_nsec),
        .ctime = timespec_of(host->st_ctimespec.tv_sec, host->st_ctimespec.tv_nsec),
        .btime = timespec_of(host->st_birthtimespec.tv_sec, host->st_birthtimespec.tv_nsec),
        .has_btime = 1,
#else
        .atime = timespec_of(host->st_atim.tv_sec, host->st_atim.tv_nsec),
        .mtime = timespec_of(host->st_mtim.tv_sec, host->st_mtim.tv_nsec),
        .ctime = timespec_of(host->st_ctim.tv_sec, host->st_ctim.tv_nsec),
#endif
        .dev_major = (uint32_t)major(host->st_dev),
        .dev_minor = (uint32_t)minor(host->st_dev),
        .rdev_major = (uint32_t)major(host->st_rdev),
        .rdev_minor = (uint32_t)minor(host->st_rdev),
    };
}

static int file_stat(void *object, KernelStat *out) {
    struct stat host;
    if (fstat(((HostFile *)object)->fd, &host)) return (int)result_of(-1);
    host_stat_to_kernel(&host, out);
    return 0;
}

void host_statfs_to_kernel(const struct statvfs *host, KernelStatfs *out) {
    *out = (KernelStatfs){
        .f_type = 0xef53, // ext4: what programs expect of an ordinary disk file system
        .f_bsize = (int64_t)host->f_bsize,
        .f_blocks = (uint64_t)host->f_blocks,
        .f_bfree = (uint64_t)host->f_bfree,
        .f_bavail = (uint64_t)host->f_bavail,
        .f_files = (uint64_t)host->f_files,
        .f_ffree = (uint64_t)host->f_ffree,
        .f_namelen = (int64_t)host->f_namemax,
        .f_frsize = (int64_t)host->f_frsize,
    };
}

static int file_statfs(void *object, KernelStatfs *out) {
    struct statvfs host;
    if (fstatvfs(((HostFile *)object)->fd, &host)) return (int)result_of(-1);
    host_statfs_to_kernel(&host, out);
    return 0;
}

static int file_fsync(void *object, int data_only) {
    HostFile *file = object;
    block_begin(file);
#if defined(__linux__)
    int result = data_only ? fdatasync(file->fd) : fsync(file->fd);
#else
    (void)data_only;
    int result = fsync(file->fd);
#endif
    int64_t value = result_of(result);
    block_end(file);
    return (int)value;
}

static int file_chmod(void *object, uint32_t mode) {
    return (int)result_of(fchmod(((HostFile *)object)->fd, (mode_t)(mode & 07777)));
}

void host_times_from_kernel(const KernelTimespec times[2], struct timespec out[2]) {
    for (int i = 0; i < 2; ++i)
        out[i] = (struct timespec){.tv_sec = (time_t)times[i].sec,
                                   .tv_nsec = times[i].nsec == KERNEL_UTIME_OMIT ? UTIME_OMIT : (long)times[i].nsec};
}

static int file_utimens(void *object, const KernelTimespec times[2]) {
    struct timespec host[2];
    host_times_from_kernel(times, host);
    return (int)result_of(futimens(((HostFile *)object)->fd, host));
}

// A lock that may wait: not begun when the calling thread can take a signal already, and ended by
// one that comes meanwhile, whose host handler interrupts the host call (EINTR).
static int may_wait(void) { return !(kernel_current && kernel_signal_deliverable(kernel_current)); }

// flock(2) of the host, on the host's open file description, which a forked process shares.
static int file_flock(void *object, int operation) {
    HostFile *file = object;
    int kind = operation & ~LINUX_LOCK_NB;
    int host = (kind == LINUX_LOCK_SH ? LOCK_SH : kind == LINUX_LOCK_EX ? LOCK_EX : LOCK_UN) |
               (operation & LINUX_LOCK_NB ? LOCK_NB : 0);
    int waits = kind != LINUX_LOCK_UN && !(operation & LINUX_LOCK_NB);
    if (waits && !may_wait()) return -LINUX_EINTR;
    if (waits) block_begin(file);
    int result = (int)result_of(flock(file->fd, host));
    if (waits) block_end(file);
    return result;
}

// fcntl record locks of the host: F_SETLK and the like belong to the host process, which is the
// guest process, and the F_OFD_ forms to the host's open file description. A host without OFD
// locks leaves those to core/ (-LINUX_ENOSYS).
static int file_lock(void *object, int command, void *argument) {
    HostFile *file = object;
    LinuxFlock *request = argument;
    int host_command;
    switch (command) {
    case LINUX_F_GETLK: host_command = F_GETLK; break;
    case LINUX_F_SETLK: host_command = F_SETLK; break;
    case LINUX_F_SETLKW: host_command = F_SETLKW; break;
#ifdef F_OFD_SETLK
    case LINUX_F_OFD_GETLK: host_command = F_OFD_GETLK; break;
    case LINUX_F_OFD_SETLK: host_command = F_OFD_SETLK; break;
    case LINUX_F_OFD_SETLKW: host_command = F_OFD_SETLKW; break;
#endif
    default: return -LINUX_ENOSYS;
    }
    struct flock host = {
        .l_type = (short)(request->type == LINUX_F_RDLCK ? F_RDLCK : request->type == LINUX_F_WRLCK ? F_WRLCK : F_UNLCK),
        .l_whence = (short)request->whence, // SEEK_SET, SEEK_CUR and SEEK_END are 0, 1 and 2 everywhere
        .l_start = (off_t)request->start,
        .l_len = (off_t)request->len,
        .l_pid = (pid_t)request->pid,
    };
    int waits = command == LINUX_F_SETLKW || command == LINUX_F_OFD_SETLKW;
    if (waits && !may_wait()) return -LINUX_EINTR;
    if (waits) block_begin(file);
    int result = (int)result_of(fcntl(file->fd, host_command, &host));
    if (waits) block_end(file);
    if (!result && (command == LINUX_F_GETLK || command == LINUX_F_OFD_GETLK)) {
        *request = (LinuxFlock){
            .type = (int16_t)(host.l_type == F_RDLCK ? LINUX_F_RDLCK : host.l_type == F_WRLCK ? LINUX_F_WRLCK : LINUX_F_UNLCK),
            .whence = host.l_whence, .start = host.l_start, .len = host.l_len, .pid = host.l_pid};
    }
    return result;
}

static void file_close(void *object) {
    HostFile *file = object;
    if (file->listing) closedir(file->listing);
    close(file->fd);
    free(file);
}

static int file_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(file_stat, obj, out, cap);
}

const KernelFileOps host_file_ops = {
    .scope = KSCOPE_DESCRIPTION,
    .read = file_read,
    .write = file_write,
    .pread = file_pread,
    .pwrite = file_pwrite,
    .lseek = file_lseek,
    .getdents = file_getdents,
    .ftruncate = file_ftruncate,
    .ioctl = file_ioctl,
    .set_flags = file_set_flags,
    .get_flags = file_get_flags,
    .stat = file_stat,
    .statfs = file_statfs,
    .fsync = file_fsync,
    .chmod = file_chmod,
    .utimens = file_utimens,
    .flock = file_flock,
    .lock = file_lock,
    .describe = file_describe,
    .close = file_close,
};

static void close_resource(GuestFdResource resource) { file_close(resource.metadata); }

int host_file_open(int fd, const void *owner, const KernelBlockHooks *block, GuestFdResource *out) {
    HostFile *file = calloc(1, sizeof(*file));
    if (!file) {
        close(fd);
        return -LINUX_ENOMEM;
    }
    *file = (HostFile){.fd = fd, .owner = owner, .block = block};
    *out = (GuestFdResource){
        .handle = (uintptr_t)fd,
        .metadata = file,
        .kind = GUEST_FILE_NATIVE,
        .close = close_resource,
        .ops = &host_file_ops,
    };
    return 0;
}

const void *host_file_owner(const GuestFdResource *resource) {
    return resource->ops == &host_file_ops ? ((const HostFile *)resource->metadata)->owner : NULL;
}

int host_file_fd(const GuestFdResource *resource) {
    return resource->ops == &host_file_ops ? ((const HostFile *)resource->metadata)->fd : -1;
}

int host_open_flags(uint64_t kflags) {
    if ((kflags & KOPEN_TMPFILE) == KOPEN_TMPFILE) return -1;
    uint64_t access = kflags & KOPEN_ACCMODE;
    int flags = (access == KOPEN_WRONLY ? O_WRONLY : access == KOPEN_RDWR ? O_RDWR : O_RDONLY) | O_CLOEXEC;
    if (kflags & KOPEN_CREAT) flags |= O_CREAT;
    if (kflags & KOPEN_EXCL) flags |= O_EXCL;
    if (kflags & KOPEN_NOCTTY) flags |= O_NOCTTY;
    if (kflags & KOPEN_TRUNC) flags |= O_TRUNC;
    if (kflags & KOPEN_APPEND) flags |= O_APPEND;
    if (kflags & KOPEN_NONBLOCK) flags |= O_NONBLOCK;
    if (kflags & KOPEN_DIRECTORY) flags |= O_DIRECTORY;
    if (kflags & KOPEN_NOFOLLOW) flags |= O_NOFOLLOW;
    if ((kflags & KOPEN_SYNC) == KOPEN_SYNC) flags |= O_SYNC;
    else if (kflags & KOPEN_DSYNC) flags |= O_DSYNC;
#ifdef O_PATH
    if (kflags & KOPEN_PATH) flags = O_PATH | O_CLOEXEC | (flags & (O_DIRECTORY | O_NOFOLLOW));
#endif
    return flags;
}
