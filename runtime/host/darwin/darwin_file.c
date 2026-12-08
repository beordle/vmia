// The macOS worker's host files as guest open files (darwin_file.h).

#include "darwin_file.h"
#include "core/snapshot/snapshot.h"
#include "instance_jobs.h"
#include "process.h"
#include "proxy_fs.h"
#include "tty_mode.h"
#include "host/posix/errno_map.h"
#include "core/fd/files.h"
#include "core/task/sys_process.h"
#include "../posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <termios.h>
#include <unistd.h>

static DarwinFileHost host = {.broker = -1};

void darwin_files_init(const DarwinFileHost *config) { host = *config; }

typedef struct {
    GuestFdResource file; // the host file (host_file.h)
    GuestFileKind kind;
    int listing;          // a directory's snapshot of its entries (rootfs.h, ROOTFS_LIST), -1 until read
    uint32_t terminal;    // the instance's number of a terminal
    int lifetime;         // a terminal master's end of the socket that keeps the terminal, -1
    int standard;         // the worker's standard stream it was opened as, or -1
    uint64_t pipe;        // a guest pipe's identity, shared by both ends
    int write_end;
    unsigned path_flags;  // the open flags of an O_PATH file, which Darwin lacks; 0 for others
    unsigned serial;      // guest serial port, 0 for other files
} DarwinFile;

static int failure(void) { return -linux_errno_from_posix(errno); }

static int host_fd(const DarwinFile *file) { return (int)file->file.handle; }

static const ProxyFs *proxy_of(const DarwinFile *file) { return host_file_owner(&file->file); }

// ---- memfd seals ----------------------------------------------------------------------------------
//
// A memfd is a deleted temporary file. Its name and seals are extended attributes of the file, so
// that they go with it to other descriptors and processes; a table keeps them at hand.

enum { SEAL_SLOTS = 64, F_ADD_SEALS_LINUX = 1033, F_GET_SEALS_LINUX = 1034, SEALS_ALL = 0x3f };

static const char SEALS_ATTRIBUTE[] = "user.vmia.seals", NAME_ATTRIBUTE[] = "user.vmia.mname";

typedef struct {
    dev_t dev;
    ino_t ino;
    uint32_t seals;
    int active;
    char name[256];
} SealEntry;

static SealEntry seal_table[SEAL_SLOTS];
static size_t seal_cursor;

static SealEntry *seal_find(dev_t dev, ino_t ino) {
    for (size_t i = 0; i < SEAL_SLOTS; ++i)
        if (seal_table[i].active && seal_table[i].dev == dev && seal_table[i].ino == ino) return &seal_table[i];
    return NULL;
}

static SealEntry *seal_register(dev_t dev, ino_t ino, uint32_t seals, const char *name) {
    SealEntry *entry = seal_find(dev, ino);
    if (!entry) {
        entry = &seal_table[seal_cursor++ % SEAL_SLOTS];
        *entry = (SealEntry){.dev = dev, .ino = ino, .active = 1};
    }
    entry->seals = seals;
    if (name) snprintf(entry->name, sizeof(entry->name), "%s", name);
    return entry;
}

// The seals and name of memfd `fd`; NULL when it is none.
static SealEntry *memfd_of(int fd) {
    struct stat status;
    if (fstat(fd, &status)) return NULL;
    SealEntry *entry = seal_find(status.st_dev, status.st_ino);
    if (entry) return entry;
    uint32_t seals;
    if (fgetxattr(fd, SEALS_ATTRIBUTE, &seals, sizeof(seals), 0, 0) != (ssize_t)sizeof(seals)) return NULL;
    char name[256] = "";
    ssize_t length = fgetxattr(fd, NAME_ATTRIBUTE, name, sizeof(name) - 1, 0, 0);
    if (length > 0) name[length] = 0;
    return seal_register(status.st_dev, status.st_ino, seals, name);
}

int darwin_file_seals(int fd, uint32_t *seals) {
    const SealEntry *entry = memfd_of(fd);
    if (!entry) return -1;
    *seals = entry->seals;
    return 0;
}

// Whether a write of `length` bytes at `offset` (-1: the file position) may change regular file `fd`.
static int may_write(int fd, int64_t offset, size_t length) {
    const SealEntry *entry = memfd_of(fd);
    if (!entry) return 0;
    if (entry->seals & (DARWIN_SEAL_WRITE | DARWIN_SEAL_FUTURE_WRITE)) return -LINUX_EPERM;
    if (entry->seals & DARWIN_SEAL_GROW) {
        struct stat status;
        off_t at = offset < 0 ? lseek(fd, 0, SEEK_CUR) : (off_t)offset;
        if (!fstat(fd, &status) && at >= 0 && at + (off_t)length > status.st_size) return -LINUX_EPERM;
    }
    return 0;
}

static int64_t add_seals(int fd, uint64_t seals) {
    SealEntry *entry = memfd_of(fd);
    if (!entry) return -LINUX_EINVAL;
    if (seals & ~(uint64_t)SEALS_ALL) return -LINUX_EINVAL;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY || (entry->seals & DARWIN_SEAL_SEAL)) return -LINUX_EPERM;
    entry->seals |= (uint32_t)seals;
    (void)fsetxattr(fd, SEALS_ATTRIBUTE, &entry->seals, sizeof(entry->seals), 0, 0);
    return 0;
}

// ---- The instance's terminals ---------------------------------------------------------------------

static int64_t job_call(JobRequest request, int argument, JobReply *reply, int *received) {
    JobReply local;
    int file = -1;
    if (!reply) reply = &local;
    int error = instance_job_call(host.broker, request, argument, reply, &file);
    if (received) *received = file;
    else if (file >= 0) close(file);
    return error ? -linux_errno_from_posix(error) : reply->value;
}

static int wrap(int fd, const void *owner, GuestFileKind kind, GuestFdResource *out);

static int terminal_file(int fd, uint32_t number, int lifetime, GuestFdResource *out) {
    int error = wrap(fd, NULL, lifetime >= 0 ? GUEST_FILE_PTY_MASTER : GUEST_FILE_PTY_SLAVE, out);
    if (error) {
        if (lifetime >= 0) close(lifetime);
        return error;
    }
    DarwinFile *file = out->metadata;
    file->terminal = number;
    file->lifetime = lifetime;
    return 0;
}

// The guest's open flags of a terminal: access mode, O_NONBLOCK on the host descriptor.
static int terminal_flags(int fd, uint64_t kflags) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, kflags & KOPEN_NONBLOCK ? flags | O_NONBLOCK : flags & ~O_NONBLOCK))
        return failure();
    return 0;
}

// The device names handled here identify terminal nodes directly. They cannot be symbolic links.
static const uint64_t TERMINAL_FLAGS =
    KOPEN_ACCMODE | KOPEN_NOCTTY | KOPEN_NONBLOCK | KOPEN_NOFOLLOW | KOPEN_LARGEFILE | KOPEN_CLOEXEC;

// A new open file of terminal `number`'s slave side.
static int open_peer(uint32_t number, uint64_t kflags, GuestFdResource *out) {
    unsigned access = (unsigned)(kflags & KOPEN_ACCMODE);
    if (access > 2 || (kflags & ~TERMINAL_FLAGS)) return -LINUX_EINVAL;
    int fd;
    int64_t result = job_call((JobRequest){.operation = JOB_TTY_PEER, .terminal = number, .argument = (int32_t)access},
                              -1, NULL, &fd);
    if (result < 0) return (int)result;
    if (fd < 0) return -LINUX_EIO;
    int error = terminal_flags(fd, kflags);
    if (error) {
        close(fd);
        return error;
    }
    // Whether the caller takes it as its controlling terminal is the kernel's (kernel_terminal_opened).
    return terminal_file(fd, number, -1, out);
}

// A new terminal, of which the caller gets the master side.
static int open_master(uint64_t kflags, GuestFdResource *out) {
    if ((kflags & KOPEN_ACCMODE) != KOPEN_RDWR || (kflags & ~TERMINAL_FLAGS)) return -LINUX_EINVAL;
    int lifetime[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lifetime)) return failure();
    int fd;
    int64_t number = job_call((JobRequest){.operation = JOB_TTY_OPEN}, lifetime[0], NULL, &fd);
    close(lifetime[0]);
    int error = number < 0 ? (int)number : fd < 0 ? -LINUX_EIO : terminal_flags(fd, kflags);
    if (error) {
        if (fd >= 0) close(fd);
        close(lifetime[1]);
        return error;
    }
    return terminal_file(fd, (uint32_t)number, lifetime[1], out);
}

// The instance's terminals keep their job control in the process table, by the guest's groups and
// sessions (core/task/sys_process.h, "Terminals"), as a Linux host's do. A terminal's id there is
// the device number Linux gives /dev/pts/N (new_encode_dev), N the instance's number of it.
enum { PTS_MAJOR = 136 };

static uint32_t terminal_id(uint32_t number) {
    return (number & 0xff) | ((uint32_t)PTS_MAJOR << 8) | ((number & ~0xffu) << 12);
}

static uint32_t terminal_number(uint32_t id) { return (id & 0xff) | ((id >> 12) & ~0xffu); }

static uint32_t file_terminal(void *object, int *master) {
    const DarwinFile *file = object;
    *master = file->kind == GUEST_FILE_PTY_MASTER;
    return file->terminal ? terminal_id(file->terminal) : 0;
}

static int64_t terminal_ioctl(DarwinFile *file, uint32_t request, void *argument) {
    int master = file->kind == GUEST_FILE_PTY_MASTER;
    int fd = host_fd(file);
    JobRequest job = {.terminal = file->terminal, .target = master};
    int32_t value;
    switch (request) {
    case KERNEL_TIOCGPTN:
        if (!master) return -LINUX_ENOTTY;
        memcpy(argument, &file->terminal, sizeof(file->terminal));
        return 0;
    case KERNEL_TIOCSPTLCK:
        if (!master) return -LINUX_ENOTTY;
        job.operation = JOB_TTY_LOCK;
        memcpy(&job.argument, argument, sizeof(job.argument));
        return job_call(job, fd, NULL, NULL);
    case KERNEL_TIOCGPTPEER: {
        if (!master) return -LINUX_ENOTTY;
        uint64_t kflags;
        memcpy(&kflags, argument, sizeof(kflags));
        GuestFdResource peer;
        int error = open_peer(file->terminal, kflags, &peer);
        if (error) return error;
        if ((kflags & KOPEN_ACCMODE) != KOPEN_WRONLY && !(kflags & KOPEN_NOCTTY))
            kernel_terminal_opened(kernel_current, &peer);
        // The calling process's table (several guest processes may run in this host process).
        GuestFdTable *table =
            kernel_current && kernel_current->syscall_host ? kernel_current->syscall_host->files : host.table;
        return guest_fd_add(table, peer, kflags & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
    }
    // TIOCSCTTY, TIOCNOTTY, TIOCGPGRP, TIOCSPGRP and TIOCGSID are the process table's
    // (file_terminal).
    case KERNEL_TIOCSWINSZ:
        job.operation = JOB_TTY_SET_SIZE;
        memcpy(job.window, argument, sizeof(job.window));
        return job_call(job, fd, NULL, NULL);
    case KERNEL_TIOCGWINSZ: {
        struct winsize size;
        if (ioctl(fd, TIOCGWINSZ, &size)) return failure();
        memcpy(argument, &size, sizeof(size));
        return 0;
    }
    case KERNEL_TCGETS: {
        job.operation = JOB_TTY_GET_MODE;
        JobReply reply;
        int64_t result = job_call(job, fd, &reply, NULL);
        if (result < 0) return result;
        memcpy(argument, &reply.mode, sizeof(reply.mode));
        return 0;
    }
    case KERNEL_TCSETS:
    case KERNEL_TCSETSW:
    case KERNEL_TCSETSF:
        job.operation = JOB_TTY_SET_MODE;
        memcpy(&job.mode, argument, sizeof(job.mode));
        return job_call(job, fd, NULL, NULL);
    case KERNEL_FIONREAD: {
        job.operation = JOB_TTY_BYTES;
        int64_t result = job_call(job, fd, NULL, NULL);
        if (result < 0) return result;
        value = (int32_t)result;
        memcpy(argument, &value, sizeof(value));
        return 0;
    }
    default:
        return -LINUX_ENOTTY;
    }
}

// Linux's terminal requests on a stream that is a host terminal, such as an inherited standard
// stream.
static int64_t stream_ioctl(DarwinFile *file, uint32_t request, void *argument) {
    int fd = host_fd(file);
    if (file->serial) {
        JobRequest control = {.operation = JOB_SERIAL_CONTROL, .serial_port = file->serial,
                              .argument = (int32_t)request};
        JobReply reply;
        switch (request) {
        case KERNEL_TCGETS: {
            int64_t error = job_call(control, fd, &reply, NULL);
            if (error < 0) return error;
            memcpy(argument, &reply.mode, sizeof(reply.mode));
            return 0;
        }
        case KERNEL_TIOCMGET: case KERNEL_TIOCOUTQ: {
            int64_t error = job_call(control, fd, &reply, NULL);
            if (error < 0) return error;
            memcpy(argument, &reply.value, sizeof(reply.value));
            return 0;
        }
        case KERNEL_TIOCMSET: case KERNEL_TIOCMBIS: case KERNEL_TIOCMBIC:
            memcpy(&control.target, argument, sizeof(control.target));
            break;
        case KERNEL_TCFLSH: {
            uint64_t value;
            memcpy(&value, argument, sizeof(value));
            control.target = (int32_t)value;
            break;
        }
        case KERNEL_TIOCEXCL: case KERNEL_TIOCNXCL: case KERNEL_TIOCSBRK: case KERNEL_TIOCCBRK:
            break;
        default:
            control.operation = 0;
            break;
        }
        if (control.operation) {
            int64_t error = job_call(control, fd, NULL, NULL);
            return error < 0 ? error : 0;
        }
    }
    switch (request) {
    case KERNEL_TCGETS: {
        LinuxTermios mode;
        int error = darwin_tty_get_mode(fd, &mode);
        if (error) return -linux_errno_from_posix(error);
        memcpy(argument, &mode, sizeof(mode));
        return 0;
    }
    case KERNEL_TCSETS:
    case KERNEL_TCSETSW:
    case KERNEL_TCSETSF: {
        if (!file->serial && !isatty(fd)) return -LINUX_ENOTTY;
        LinuxTermios mode;
        memcpy(&mode, argument, sizeof(mode));
        static const int actions[] = {TCSANOW, TCSADRAIN, TCSAFLUSH};
        int action = (int)(request - KERNEL_TCSETS);
        int error = darwin_tty_set_mode(fd, &mode, actions[action]);
        if (error == EPERM || error == EACCES) {
            // The sandbox lets the worker inspect a terminal it was handed, but can deny changing
            // its mode; the launcher changes it on the same open file.
            return job_call((JobRequest){.operation = JOB_TTY_SET_STREAM_MODE, .argument = action, .mode = mode}, fd,
                            NULL, NULL);
        }
        return error ? -linux_errno_from_posix(error) : 0;
    }
    case KERNEL_TIOCGWINSZ:
    case KERNEL_TIOCSWINSZ: {
        struct winsize size;
        int output = request == KERNEL_TIOCGWINSZ;
        if (!output) memcpy(&size, argument, sizeof(size));
        if (ioctl(fd, output ? TIOCGWINSZ : TIOCSWINSZ, &size)) return failure();
        if (output) memcpy(argument, &size, sizeof(size));
        return 0;
    }
    default:
        return host_file_ops.ioctl(file->file.metadata, request, argument);
    }
}

// ---- Operations -----------------------------------------------------------------------------------

//
// An O_PATH file names its file and does nothing else: every operation but stat, statfs and
// F_GETFL is EBADF, as on Linux.

static void *inner(void *object) { return ((DarwinFile *)object)->file.metadata; }

static int path_only(const void *object) { return ((const DarwinFile *)object)->path_flags != 0; }

static int64_t file_read(void *object, void *buffer, size_t length, unsigned flags) {
    if (path_only(object)) return -LINUX_EBADF;
    return host_file_ops.read(inner(object), buffer, length, flags);
}

static int64_t file_write(void *object, const void *buffer, size_t length, unsigned flags) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    if (file->kind == GUEST_FILE_NATIVE) {
        int error = may_write(host_fd(file), -1, length);
        if (error) return error;
    }
    int64_t result = host_file_ops.write(file->file.metadata, buffer, length, flags);
    // The guest's files never raise the host's SIGPIPE (F_SETNOSIGPIPE): Linux's goes to the writer.
    if (result == -LINUX_EPIPE && host.broken_pipe) host.broken_pipe();
    return result;
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    if (path_only(object)) return -LINUX_EBADF;
    return host_file_ops.pread(inner(object), buffer, length, offset);
}

static int64_t file_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    if (file->kind == GUEST_FILE_NATIVE) {
        int error = may_write(host_fd(file), offset, length);
        if (error) return error;
    }
    return host_file_ops.pwrite(file->file.metadata, buffer, length, offset);
}

// A directory's entries, which the launcher lists (proxy_fs.h): offsets are positions in the
// snapshot.
static int directory_listing(DarwinFile *file) {
    if (file->listing >= 0) return file->listing;
    const ProxyFs *fs = proxy_of(file);
    if (!fs) return -LINUX_ENOTDIR;
    int error = proxy_fs_file_list(fs, host_fd(file), &file->listing);
    return error ? error : file->listing;
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    if (file->kind != GUEST_FILE_DIRECTORY) return host_file_ops.lseek(file->file.metadata, offset, whence);
    if (whence > SEEK_END) return -LINUX_EINVAL;
    int listing = directory_listing(file);
    if (listing < 0) return listing;
    off_t result = lseek(listing, (off_t)offset, whence);
    return result < 0 ? failure() : result;
}

static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    if (file->kind != GUEST_FILE_DIRECTORY) return -LINUX_ENOTDIR;
    int listing = directory_listing(file);
    if (listing < 0) return listing;
    off_t offset = lseek(listing, 0, SEEK_CUR);
    if (offset < 0) return failure();
    enum { HEADER = 19 };
    size_t written = 0;
    for (;;) {
        unsigned char header[HEADER];
        ssize_t count = pread(listing, header, HEADER, offset);
        if (!count) break;
        if (count < 0) return failure();
        uint16_t size;
        memcpy(&size, header + 16, sizeof(size));
        if (count != HEADER || size < 24 || (size & 7)) return -LINUX_EIO;
        if (size > capacity - written) {
            if (!written) return -LINUX_EINVAL;
            break;
        }
        if (pread(listing, (unsigned char *)buffer + written, size, offset) != size) return -LINUX_EIO;
        written += size;
        offset += size;
    }
    if (lseek(listing, offset, SEEK_SET) < 0) return failure();
    return (int64_t)written;
}

static int file_ftruncate(void *object, int64_t length) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    int fd = host_fd(file);
    const SealEntry *entry = memfd_of(fd);
    struct stat status;
    if (entry && !fstat(fd, &status)) {
        if (entry->seals & DARWIN_SEAL_WRITE) return -LINUX_EPERM;
        if ((entry->seals & DARWIN_SEAL_SHRINK) && length < status.st_size) return -LINUX_EPERM;
        if ((entry->seals & DARWIN_SEAL_GROW) && length > status.st_size) return -LINUX_EPERM;
    }
    return host_file_ops.ftruncate(file->file.metadata, length);
}

static int64_t file_ioctl(void *object, uint32_t request, void *argument) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    switch (file->kind) {
    case GUEST_FILE_PTY_MASTER:
    case GUEST_FILE_PTY_SLAVE: return terminal_ioctl(file, request, argument);
    case GUEST_FILE_STREAM: return stream_ioctl(file, request, argument);
    default: return host_file_ops.ioctl(file->file.metadata, request, argument);
    }
}

static int file_get_flags(void *object) {
    const DarwinFile *file = object;
    return file->path_flags ? (int)file->path_flags : host_file_ops.get_flags(inner(object));
}

static int file_set_flags(void *object, unsigned flags) {
    if (path_only(object)) return -LINUX_EBADF;
    return host_file_ops.set_flags(inner(object), flags);
}

static int file_stat(void *object, KernelStat *out) {
    const DarwinFile *file = object;
    if (!file->serial) return host_file_ops.stat(inner(object), out);
    kernel_serial_stat(file->serial, out);
    return 0;
}

static int file_statfs(void *object, KernelStatfs *out) { return host_file_ops.statfs(inner(object), out); }

static int64_t file_getxattr(void *object, const char *name, void *out, size_t size) {
    const DarwinFile *file = object;
    const ProxyFs *fs = proxy_of(file);
    return fs ? proxy_fs_file_getxattr(fs, host_fd(file), name, out, size) : -LINUX_EOPNOTSUPP;
}

static int file_fsync(void *object, int data_only) {
    if (path_only(object)) return -LINUX_EBADF;
    return host_file_ops.fsync(inner(object), data_only);
}

static int file_chmod(void *object, uint32_t mode) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    // The sandbox keeps the worker from changing the mode of the guest's files.
    const ProxyFs *fs = proxy_of(file);
    return fs ? proxy_fs_file_chmod(fs, host_fd(file), mode) : host_file_ops.chmod(file->file.metadata, mode);
}

static int file_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    const ProxyFs *fs = proxy_of(file);
    return fs ? proxy_fs_file_chown(fs, host_fd(file), uid, gid, mode)
              : host_file_ops.chown(file->file.metadata, uid, gid, mode);
}

static int file_utimens(void *object, const KernelTimespec times[2]) {
    if (path_only(object)) return -LINUX_EBADF;
    DarwinFile *file = object;
    const ProxyFs *fs = proxy_of(file);
    return fs ? proxy_fs_file_utimens(fs, host_fd(file), times) : host_file_ops.utimens(inner(file), times);
}

static int64_t file_fcntl(void *object, uint32_t command, uint64_t argument) {
    DarwinFile *file = object;
    if (file->path_flags) return -LINUX_EBADF;
    if (file->kind != GUEST_FILE_NATIVE || (command != F_ADD_SEALS_LINUX && command != F_GET_SEALS_LINUX))
        return -LINUX_EINVAL;
    if (command == F_ADD_SEALS_LINUX) return add_seals(host_fd(file), argument);
    uint32_t seals;
    return darwin_file_seals(host_fd(file), &seals) ? -LINUX_EINVAL : (int64_t)seals;
}

static int64_t file_pipe_capacity(void *object, uint32_t size) {
    return host_file_ops.pipe_capacity(inner(object), size);
}

static void file_close(void *object) {
    DarwinFile *file = object;
    if (file->listing >= 0) close(file->listing);
    if (file->lifetime >= 0) close(file->lifetime);
    guest_resource_close(file->file);
    free(file);
}

static int file_poll_description(void *object, int create, KernelObjectId *id) {
    return host_file_ops.poll_description(inner(object), create, id);
}

static int file_fork_prepare(void *object, int32_t child, int undo) {
    return host_file_ops.fork_prepare(inner(object), child, undo);
}

static int file_snapshot(void *object, SnapshotWriter *out) {
    DarwinFile *file = object;
    if (file->pipe) {
        int available = 0;
        if (!file->write_end && ioctl(host_fd(file), FIONREAD, &available)) return failure();
        if (available) return -LINUX_EBUSY;
        int flags = file_get_flags(file);
        if (flags < 0) return flags;
        KernelSnapshotHostPipe pipe = {.pipe = file->pipe, .write_end = file->write_end, .flags = (uint32_t)flags};
        kernel_snapshot_put_host_pipe(out, &pipe);
        return out->error;
    }
    if (file->standard < 0)
        return proxy_of(file) || file->serial || file->terminal || file->lifetime >= 0
                   ? -LINUX_ENOTSUP : host_file_ops.snapshot(inner(file), out);
    int flags = file_get_flags(file);
    if (flags < 0) return flags;
    KernelSnapshotHostStream stream = {.stream = (uint32_t)file->standard, .flags = (uint32_t)flags};
    kernel_snapshot_put_host_stream(out, &stream);
    return out->error;
}

// Regular host files can feed the ELF loader straight from the page cache. In particular,
// do not put a whole executable into a temporary malloc allocation before installing PT_LOAD.
static const unsigned char *file_view(void *object, size_t size) {
    DarwinFile *file = object;
    if (file->kind != GUEST_FILE_NATIVE || path_only(file)) return NULL;
    return host_file_ops.view(inner(file), size);
}

static void file_unview(const unsigned char *view, size_t size) {
    host_file_ops.unview(view, size);
}

// A guest file's bytes are its host file's, for the loader to map them (KernelFileOps.backing).
static int file_backing(void *object, int64_t *host_file, uint64_t *offset, uint64_t *size) {
    DarwinFile *file = object;
    if (file->kind != GUEST_FILE_NATIVE || path_only(file)) return -LINUX_ENODEV;
    return host_file_ops.backing(inner(file), host_file, offset, size);
}

const KernelFileOps darwin_file_ops = {
    .scope = KSCOPE_DESCRIPTION,
    // The stat is the host file's (a serial line's, the one exception, is no regular file).
    .host_identity = 1,
    .read = file_read,
    .write = file_write,
    .pread = file_pread,
    .pwrite = file_pwrite,
    .lseek = file_lseek,
    .getdents = file_getdents,
    .ftruncate = file_ftruncate,
    .ioctl = file_ioctl,
    .terminal = file_terminal,
    .set_flags = file_set_flags,
    .get_flags = file_get_flags,
    .stat = file_stat,
    .statfs = file_statfs,
    .getxattr = file_getxattr,
    .fsync = file_fsync,
    .chmod = file_chmod,
    .chown = file_chown,
    .utimens = file_utimens,
    .fcntl = file_fcntl,
    .pipe_capacity = file_pipe_capacity,
    .poll_description = file_poll_description,
    .fork_prepare = file_fork_prepare,
    .snapshot = file_snapshot,
    .view = file_view,
    .unview = file_unview,
    .backing = file_backing,
    .close = file_close,
};

static int wrap(int fd, const void *owner, GuestFileKind kind, GuestFdResource *out) {
    DarwinFile *file = calloc(1, sizeof(*file));
    if (!file) {
        close(fd);
        return -LINUX_ENOMEM;
    }
    int error = host_file_open(fd, owner, host.block, &file->file);
    if (error) {
        free(file);
        return error;
    }
    file->kind = kind;
    file->listing = file->lifetime = file->standard = -1;
    *out = (GuestFdResource){.handle = (uintptr_t)fd, .metadata = file, .kind = kind, .ops = &darwin_file_ops};
    return 0;
}

int darwin_stream_file(int fd, GuestFdResource *out) {
    // The writer of a pipe gets EPIPE, and SIGPIPE from file_write.
    (void)fcntl(fd, F_SETNOSIGPIPE, 1);
    return wrap(fd, NULL, GUEST_FILE_STREAM, out);
}

int darwin_standard_file(int stream, GuestFdResource *out) {
    int fd = fcntl(stream, F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
    if (fd < 0) return failure();
    int error = darwin_stream_file(fd, out);
    if (!error) ((DarwinFile *)out->metadata)->standard = stream;
    return error;
}

static uint64_t last_pipe;

static int wrap_pipe_end(int fd, uint64_t id, int write_end, GuestFdResource *out) {
    int error = darwin_stream_file(fd, out);
    if (!error) {
        DarwinFile *file = out->metadata;
        file->pipe = id;
        file->write_end = write_end;
    }
    return error;
}

int darwin_pipe_files(const int ends[2], GuestFdResource resources[2]) {
    if (last_pipe == INT64_MAX) { close(ends[0]); close(ends[1]); return -LINUX_EOVERFLOW; }
    uint64_t id = ++last_pipe;
    int error = wrap_pipe_end(ends[0], id, 0, &resources[0]);
    if (error) { close(ends[1]); return error; }
    error = wrap_pipe_end(ends[1], id, 1, &resources[1]);
    if (error) guest_resource_close(resources[0]);
    return error;
}

static int restore_standard(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                            GuestFdResource *out) {
    (void)restore;
    KernelSnapshotHostStream stream;
    int error = kernel_snapshot_get_host_stream(in, version, &stream);
    if (error) return error;
    error = darwin_standard_file((int)stream.stream, out);
    if (!error) {
        error = file_set_flags(out->metadata, stream.flags);
        if (error) guest_resource_close(*out);
    }
    return error;
}

typedef struct { int ends[2]; } RestoredPipe;

static void release_pipe(void *object) {
    RestoredPipe *pipe = object;
    close(pipe->ends[0]);
    close(pipe->ends[1]);
    free(pipe);
}

static int restore_pipe(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    KernelSnapshotHostPipe record;
    int error = kernel_snapshot_get_host_pipe(in, version, &record);
    if (error) return error;
    if (record.size) return -LINUX_ENOTSUP;
    uint64_t id = record.pipe & INT64_MAX;
    if (!id) return -LINUX_EINVAL;
    RestoredPipe *object = kernel_snapshot_object(restore, record.pipe);
    if (!object) {
        object = malloc(sizeof(*object));
        if (!object) return -LINUX_ENOMEM;
        if (pipe(object->ends)) { error = failure(); free(object); return error; }
        error = kernel_snapshot_keep(restore, record.pipe, object, release_pipe);
        if (error) { release_pipe(object); return error; }
    }
    if (id > last_pipe) last_pipe = id;
    int fd = fcntl(object->ends[record.write_end], F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
    if (fd < 0) return failure();
    error = wrap_pipe_end(fd, id, record.write_end, out);
    if (!error) {
        error = file_set_flags(out->metadata, record.flags);
        if (error) guest_resource_close(*out);
    }
    return error;
}

const KernelSnapshotFileKind *darwin_snapshot_files(size_t *count) {
    static const KernelSnapshotFileKind kinds[] = {
        {KERNEL_SNAPSHOT_FILE_HOST_STREAM, KERNEL_SNAPSHOT_HOST_STREAM_VERSION, restore_standard, NULL},
        {KERNEL_SNAPSHOT_FILE_HOST_PIPE, KERNEL_SNAPSHOT_HOST_PIPE_VERSION, restore_pipe, NULL},
    };
    *count = sizeof(kinds) / sizeof(kinds[0]);
    return kinds;
}

int darwin_native_file(int fd, GuestFdResource *out) { return wrap(fd, NULL, GUEST_FILE_NATIVE, out); }

int darwin_proxy_file(int fd, const void *owner, uint64_t kflags, GuestFdResource *out) {
    struct stat status;
    if (fstat(fd, &status)) {
        int error = failure();
        close(fd);
        return error;
    }
    int stream = S_ISFIFO(status.st_mode);
    if (stream) (void)fcntl(fd, F_SETNOSIGPIPE, 1);
    GuestFileKind kind = stream                     ? GUEST_FILE_STREAM
                         : S_ISDIR(status.st_mode) ? GUEST_FILE_DIRECTORY
                                                   : GUEST_FILE_NATIVE;
    int error = wrap(fd, owner, kind, out);
    if (!error && (kflags & KOPEN_PATH))
        ((DarwinFile *)out->metadata)->path_flags = (unsigned)(kflags & ~KOPEN_CLOEXEC);
    return error;
}

static int serial_file(int fd, unsigned port, GuestFdResource *out) {
    int error = darwin_stream_file(fd, out);
    if (!error) ((DarwinFile *)out->metadata)->serial = port;
    return error;
}

static int open_serial_file(const void *context, unsigned port, uint64_t flags, GuestFdResource *out) {
    (void)context;
    int fd = -1;
    int64_t error = job_call((JobRequest){.operation = JOB_SERIAL_OPEN, .serial_port = port,
                                          .argument = (int32_t)(flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK))},
                             -1, NULL, &fd);
    if (error < 0) return (int)error;
    return fd < 0 ? -LINUX_EIO : serial_file(fd, port, out);
}

int darwin_serial_devices(KernelSerialDevices *out) {
    JobReply reply;
    int64_t error = job_call((JobRequest){.operation = JOB_SERIAL_LIST}, -1, &reply, NULL);
    if (error < 0) return (int)error;
    *out = (KernelSerialDevices){.ports = reply.serial_ports, .open = open_serial_file};
    return 0;
}

int darwin_character_file(int fd, GuestFdResource *out) {
    int64_t number = job_call((JobRequest){.operation = JOB_TTY_IDENTIFY}, fd, NULL, NULL);
    if (number > 0) return terminal_file(fd, (uint32_t)number, -1, out);
    int64_t port = job_call((JobRequest){.operation = JOB_SERIAL_IDENTIFY}, fd, NULL, NULL);
    if (port > 0) return serial_file(fd, (unsigned)port, out);
    return darwin_stream_file(fd, out);
}

int darwin_memfd_file(int fd, const char *name, uint32_t seals, GuestFdResource *out) {
    struct stat status;
    if (fstat(fd, &status)) {
        int error = failure();
        close(fd);
        return error;
    }
    seal_register(status.st_dev, status.st_ino, seals, name);
    (void)fsetxattr(fd, SEALS_ATTRIBUTE, &seals, sizeof(seals), 0, 0);
    (void)fsetxattr(fd, NAME_ATTRIBUTE, name, strlen(name), 0, 0);
    return darwin_native_file(fd, out);
}

const void *darwin_file_owner(const GuestFdResource *file) {
    return file->ops == &darwin_file_ops ? proxy_of(file->metadata) : NULL;
}

int darwin_file_poll_fd(const GuestFdResource *file) {
    return file->ops == &darwin_file_ops && !path_only(file->metadata) ? (int)file->handle : host_file_fd(file);
}

int darwin_file_mappable(const GuestFdResource *file) {
    if (file->ops != &darwin_file_ops || path_only(file->metadata)) return -1;
    return file->kind == GUEST_FILE_NATIVE || file->kind == GUEST_FILE_STREAM ? (int)file->handle : -1;
}

int darwin_file_describe(GuestFdResource resource, char *out, size_t cap) {
    if (resource.ops != &darwin_file_ops) return -LINUX_ENOENT;
    const DarwinFile *file = resource.metadata;
    if (file->serial) {
        char name[KERNEL_SERIAL_NAME];
        kernel_serial_name(file->serial, name);
        int length = snprintf(out, cap, "/dev/%s", name);
        return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
    }
    const ProxyFs *fs = proxy_of(file);
    if (fs) return proxy_fs_file_path(fs, host_fd(file), out, cap);
    const SealEntry *memfd = file->kind == GUEST_FILE_NATIVE ? memfd_of(host_fd(file)) : NULL;
    if (!memfd) return -LINUX_ENOENT;
    int length = snprintf(out, cap, "/memfd:%s (deleted)", memfd->name);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

// ---- /dev -----------------------------------------------------------------------------------------

enum DeviceName { NOT_TERMINAL, TERMINAL_CURRENT, TERMINAL_NEW, TERMINALS, TERMINAL_PEER };

static enum DeviceName device_name(const char *path, uint32_t *number) {
    if (!strcmp(path, "tty")) return TERMINAL_CURRENT;
    if (!strcmp(path, "ptmx") || !strcmp(path, "pts/ptmx")) return TERMINAL_NEW;
    if (!strcmp(path, "pts")) return TERMINALS;
    if (strncmp(path, "pts/", 4)) return NOT_TERMINAL;
    path += 4;
    size_t digits = strspn(path, "0123456789");
    if (!digits || path[digits] || digits > 10 || (*path == '0' && digits > 1)) return NOT_TERMINAL;
    unsigned long value = strtoul(path, NULL, 10);
    if (value > INT32_MAX) return NOT_TERMINAL;
    *number = (uint32_t)value;
    return TERMINAL_PEER;
}

// The root file system's own /dev, below the terminals.
static int lower_path(const char *path, char *out, size_t cap) {
    int length = snprintf(out, cap, "dev%s%s", *path ? "/" : "", path);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

static int devices_open(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                        const KernelNewOwner *owner, KernelOpened *out) {
    (void)dir;
    const KernelMount *root = opaque;
    *out = (KernelOpened){0};
    uint32_t number = 0;
    switch (device_name(path, &number)) {
    case TERMINAL_CURRENT: {
        int64_t current = kernel_terminal_controlling(kernel_current);
        return current < 0 ? (int)current : open_peer(terminal_number((uint32_t)current), kflags | KOPEN_NOCTTY,
                                                      &out->resource);
    }
    case TERMINAL_NEW: return open_master(kflags, &out->resource);
    case TERMINAL_PEER: return open_peer(number, kflags, &out->resource);
    case TERMINALS:
    case NOT_TERMINAL: break;
    }
    if (!strcmp(path, "oslog") || !strcmp(path, "oslog_stream")) return -LINUX_ENOENT;
    char lower[KERNEL_PATH_MAX];
    int error = lower_path(path, lower, sizeof(lower));
    if (error || !root || !root->ops->open) return error ? error : -LINUX_ENOENT;
    return root->ops->open(root->fs, root->root, lower, kflags, mode, owner, out);
}

static int devices_stat(void *opaque, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)dir;
    const KernelMount *root = opaque;
    uint32_t number = 0;
    enum DeviceName name = device_name(path, &number);
    if (name != NOT_TERMINAL) {
        // Linux's numbers: 5,0 the current terminal, 5,2 the multiplexer, 136,N the slaves.
        uint32_t major = name == TERMINAL_PEER ? 136 : 5;
        uint32_t minor = name == TERMINAL_PEER ? number : name == TERMINAL_CURRENT ? 0 : 2;
        *out = (KernelStat){.mode = name == TERMINALS ? 040755 : name == TERMINAL_PEER ? 020620 : 020666,
                            .nlink = name == TERMINALS ? 2 : 1, .uid = guest_effective_uid(), .blksize = 4096,
                            .rdev_major = name == TERMINALS ? 0 : major, .rdev_minor = name == TERMINALS ? 0 : minor,
                            .rdev = name == TERMINALS ? 0 : ((uint64_t)major << 8 | minor)};
        return 0;
    }
    if (!strcmp(path, "oslog") || !strcmp(path, "oslog_stream")) return -LINUX_ENOENT;
    char lower[KERNEL_PATH_MAX];
    int error = lower_path(path, lower, sizeof(lower));
    if (error || !root || !root->ops->stat) return error ? error : -LINUX_ENOENT;
    return root->ops->stat(root->fs, root->root, lower, nofollow, out);
}

static int devices_describe_file(void *opaque, const GuestFdResource *resource, char *out, size_t capacity) {
    (void)opaque;
    if (resource->ops != &darwin_file_ops) return -LINUX_ENOENT;
    const DarwinFile *file = resource->metadata;
    int length;
    if (file->kind == GUEST_FILE_PTY_MASTER) length = snprintf(out, capacity, "/ptmx");
    else if (file->kind == GUEST_FILE_PTY_SLAVE) length = snprintf(out, capacity, "/pts/%u", file->terminal);
    else return -LINUX_ENOENT;
    return length < 0 || (size_t)length >= capacity ? -LINUX_ENAMETOOLONG : 0;
}

const KernelFsOps darwin_devices_ops = {
    .open = devices_open,
    .stat = devices_stat,
    .describe_file = devices_describe_file,
};
