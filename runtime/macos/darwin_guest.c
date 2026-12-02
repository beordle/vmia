#include "darwin_guest.h"
#include "fd_events.h"
#include "guest_code.h"
#include "guest_futex.h"
#include "guest_jit.h"
#include "instance_jobs.h"
#include "rootfs.h"
#include "unix_message.h"
#include "../core/file_io.h"
#include "../core/socket.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    LINUX_AT_FDCWD = -100, LINUX_AT_SYMLINK_NOFOLLOW = 0x100, LINUX_AT_EMPTY_PATH = 0x1000,
    LINUX_AT_REMOVEDIR = 0x200, LINUX_AT_EACCESS = 0x200,
    LINUX_O_CREAT = 00000100, LINUX_O_EXCL = 00000200, LINUX_O_NOCTTY = 00000400,
    LINUX_O_TRUNC = 00001000, LINUX_O_APPEND = 00002000, LINUX_O_NONBLOCK = 00004000,
    LINUX_O_DIRECTORY = 00040000, LINUX_O_NOFOLLOW = 00100000,
    LINUX_O_LARGEFILE = 00400000, LINUX_O_CLOEXEC = 02000000, LINUX_O_PATH = 010000000,
    LINUX_MAP_PRIVATE_ANONYMOUS = 0x22, LINUX_MAP_NORESERVE = 0x4000, LINUX_MAP_STACK = 0x20000,
};

typedef struct {
    int mount;
    int listing;
    unsigned path_flags;
} GuestVfsFile;

static struct {
    GuestMemory *memory;
    GuestFdTable files;
    int rootfs;
    int in_instance;
    mode_t file_mask;
    uint64_t brk;
    RootfsHandle cwd, executable;
    uint64_t image_base;
    size_t image_size;
    DarwinGuestExec exec;
    pthread_mutex_t *lock;
    LinuxSigAction signals[65];
    pid_t initial_pid;
} task;
static _Thread_local uint64_t signal_mask;
static _Thread_local uint64_t pending_signals;
static GuestSockets sockets;
static void unlock_sockets(void) {
    guest_code_host_block();
    pthread_mutex_unlock(task.lock);
}
static void lock_sockets(void) {
    pthread_mutex_lock(task.lock);
    guest_code_host_unblock();
}
static int local_socket_path(enum GuestLocalOperation op, int socket, const char *path, char *name);

int darwin_linux_errno(int error) {
    switch (error) {
    case EPERM: return 1;
    case ENOENT: return 2;
    case ESRCH: return 3;
    case ENXIO: return 6;
    case EINTR: return 4;
    case ENOEXEC: return 8;
    case EBADF: return 9;
    case ECHILD: return 10;
    case EAGAIN: return 11;
    case ENOMEM: return 12;
    case EACCES: return 13;
    case EFAULT: return 14;
    case EBUSY: return 16;
    case EEXIST: return 17;
    case EXDEV: return 18;
    case ENOTDIR: return 20;
    case EISDIR: return 21;
    case EINVAL: return 22;
    case ENFILE: return 23;
    case EMFILE: return 24;
    case ENOTTY: return 25;
    case EFBIG: return 27;
    case ENOSPC: return 28;
    case ESPIPE: return 29;
    case EROFS: return 30;
    case EPIPE: return 32;
    case ERANGE: return 34;
    case ENAMETOOLONG: return 36;
    case ENOSYS: return 38;
    case ENOTEMPTY: return 39;
    case ELOOP: return 40;
    default: return 5;
    }
}

static void close_native_file(GuestFdResource resource) {
    close((int)resource.handle);
    if (resource.kind == GUEST_FILE_DIRECTORY) {
        GuestVfsFile *file = resource.metadata;
        if (file->listing >= 0) close(file->listing);
    }
    free(resource.metadata);
}

GuestFdResource darwin_native_file(int fd) {
    return (GuestFdResource){.handle = (uintptr_t)fd, .close = close_native_file};
}

GuestFdResource darwin_stream_file(int fd) {
    GuestFdResource resource = darwin_native_file(fd);
    resource.kind = GUEST_FILE_STREAM;
    return resource;
}

int darwin_guest_init(GuestMemory *memory, int rootfs, int in_instance, DarwinGuestExec exec,
                      pthread_mutex_t *process_lock) {
    task.memory = memory;
    task.rootfs = rootfs;
    task.in_instance = in_instance;
    task.file_mask = 022;
    task.exec = exec;
    task.lock = process_lock;
    task.initial_pid = getpid();
    task.cwd = ROOTFS_ROOT;
    task.executable = ROOTFS_ROOT;
    guest_fd_table_init(&task.files);
    sockets = (GuestSockets){.memory = memory, .files = &task.files, .unlock = unlock_sockets, .lock = lock_sockets,
                             .local_path = in_instance ? local_socket_path : NULL};
    darwin_fd_events_init(&task.files, memory, process_lock);
    for (int fd = 0; fd < 3; ++fd)
        if (fcntl(fd, F_GETFD) >= 0 && guest_fd_install(&task.files, fd, darwin_stream_file(fd), 0) < 0)
            return -1;
    return 0;
}

static void install_executable(RootfsHandle executable) {
    if (task.executable.fd >= 0) close(task.executable.fd);
    task.executable = executable;
}

int darwin_guest_set_executable(int fd, int mount) {
    int reference = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (reference < 0) return errno;
    install_executable((RootfsHandle){reference, mount});
    return 0;
}

void darwin_guest_image(uint64_t base, size_t size, uint64_t brk) {
    task.brk = brk;
    task.image_base = base;
    task.image_size = size;
}

static int64_t job_call(JobRequest request, int argument, int *output) {
    JobReply reply;
    int file;
    int error = instance_job_call(task.rootfs, request, argument, &reply, &file);
    if (output) *output = file;
    else if (file >= 0) close(file);
    return error ? -darwin_linux_errno(error) : reply.value;
}

void darwin_guest_on_exec(void) {
    if (task.in_instance) job_call((JobRequest){.operation = JOB_EXEC}, -1, NULL);
    guest_fd_close_on_exec(&task.files);
    for (size_t index = 0; index < sizeof(task.signals) / sizeof(task.signals[0]); ++index)
        if (task.signals[index].handler != 1) task.signals[index] = (LinuxSigAction){0};
}

static int64_t stream_transfer(const void *context, GuestFdResource resource, void *buffer, size_t count, int writing) {
    (void)context;
    int fd = (int)resource.handle;
    guest_code_host_block();
    pthread_mutex_unlock(task.lock);
    ssize_t result = writing ? write(fd, buffer, count) : read(fd, buffer, count);
    int error = errno;
    pthread_mutex_lock(task.lock);
    guest_code_host_unblock();
    return result < 0 ? -darwin_linux_errno(error) : result;
}

static unsigned path_flags(GuestFdResource resource) {
    const GuestVfsFile *file = resource.metadata;
    return file && (resource.kind == GUEST_FILE_NATIVE || resource.kind == GUEST_FILE_DIRECTORY)
        ? file->path_flags : 0;
}

int darwin_path_only(GuestFdResource resource) {
    return path_flags(resource) != 0;
}

static int64_t rw(GuestFdResource resource, GuestAddress address, size_t count, int writing) {
    if (guest_socket_resource(resource)) return guest_socket_rw(&sockets, resource, address, count, writing);
    if (darwin_event_resource(resource)) return darwin_event_io(resource, address, count, writing);
    if (darwin_path_only(resource)) return -9;
    if (!count) return 0;
    if (resource.kind == GUEST_FILE_DIRECTORY) return -21;
    void *data = guest_memory_data(task.memory, address.value);
    int fd = (int)resource.handle;
    if (writing && guest_jit_backing_fd(fd)) return -9;
    if (resource.kind == GUEST_FILE_STREAM || resource.kind == GUEST_FILE_PTY_MASTER ||
        resource.kind == GUEST_FILE_PTY_SLAVE)
        return guest_stream_rw(task.memory, resource, address, count, writing, stream_transfer, NULL);
    ssize_t result = writing ? write(fd, data, count) : read(fd, data, count);
    return result < 0 ? -darwin_linux_errno(errno) : result;
}

static int64_t io_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count, int writing) {
    if (guest_socket_resource(resource)) return writing ? guest_socket_writev(&sockets, resource, vectors, count)
                                                       : guest_socket_readv(&sockets, resource, vectors, count);
    if (darwin_event_resource(resource)) return -22;
    if (darwin_path_only(resource)) return -9;
    if (resource.kind == GUEST_FILE_DIRECTORY) return -21;
    if (writing && guest_jit_backing_fd((int)resource.handle)) return -9;
    if (resource.kind == GUEST_FILE_STREAM || resource.kind == GUEST_FILE_PTY_MASTER ||
        resource.kind == GUEST_FILE_PTY_SLAVE)
        return writing ? guest_stream_writev(task.memory, resource, vectors, count, stream_transfer, NULL)
                       : guest_stream_readv(task.memory, resource, vectors, count, stream_transfer, NULL);
    struct iovec native[1024];
    for (size_t index = 0; index < count; ++index)
        native[index] = (struct iovec){guest_memory_data(task.memory, vectors[index].base.value),
                                      (size_t)vectors[index].length};
    int fd = (int)resource.handle;
    ssize_t result = writing ? writev(fd, native, (int)count) : readv(fd, native, (int)count);
    return result < 0 ? -darwin_linux_errno(errno) : result;
}

static int64_t write_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    return io_vectors(resource, vectors, count, 1);
}

static int64_t read_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    return io_vectors(resource, vectors, count, 0);
}

typedef struct {
    RootfsHandle start;
    char name[ROOTFS_PATH_MAX];
} GuestPath;

static RootfsHandle path_handle(const GuestFdResource *resource) {
    return (RootfsHandle){(int)resource->handle, ((const GuestVfsFile *)resource->metadata)->mount};
}

static int guest_path(int dir, uint64_t address, GuestPath *path) {
    path->start = ROOTFS_ROOT;
    int error = guest_copy_string(task.memory, address, path->name, sizeof(path->name));
    if (error || path->name[0] == '/' || !path->name[0]) return error;
    if (dir == LINUX_AT_FDCWD) {
        path->start = task.cwd;
    } else {
        const GuestFdResource *resource = guest_fd_get(&task.files, dir);
        if (!resource) return -9;
        if (resource->kind != GUEST_FILE_DIRECTORY) return -20;
        path->start = path_handle(resource);
    }
    return 0;
}

static int describe_path(RootfsHandle object, RootfsReply *reply) {
    if (object.fd < 0) {
        strcpy(reply->path, "/");
        return 0;
    }
    int unused;
    return rootfs_at(task.rootfs, ROOTFS_DESCRIBE, object, "", ROOTFS_ROOT, "", 0, 0, reply, &unused)
        ? -darwin_linux_errno(errno) : 0;
}

static int local_socket_path(enum GuestLocalOperation op, int socket, const char *path, char *name) {
    RootfsReply reply;
    if (op == GUEST_LOCAL_NAME) {
        if (rootfs_request_socket(task.rootfs, ROOTFS_SOCKET_NAME, path, -1, &reply)) return errno;
        if (strlen(reply.path) >= GUEST_UNIX_PATH) return ENAMETOOLONG;
        strcpy(name, reply.path);
        return 0;
    }
    char resolved[ROOTFS_PATH_MAX];
    if (path[0] != '/') {
        if (describe_path(task.cwd, &reply)) return ENOENT;
        int size = snprintf(resolved, sizeof(resolved), "%s/%s", reply.path, path);
        if (size < 0 || size >= (int)sizeof(resolved)) return ENAMETOOLONG;
        path = resolved;
    }
    enum RootfsQuery query = op == GUEST_LOCAL_BIND ? ROOTFS_SOCKET_BIND : ROOTFS_SOCKET_CONNECT;
    return rootfs_request_socket(task.rootfs, query, path, socket, &reply) ? errno : 0;
}

static int mutate_guest(enum RootfsQuery query, int dir, uint64_t address, mode_t mode,
                        int second_dir, uint64_t second_address) {
    GuestPath path, second = {.start = ROOTFS_ROOT};
    int error = guest_path(dir, address, &path);
    if (error) return error;
    if (query == ROOTFS_RENAME)
        error = guest_path(second_dir, second_address, &second);
    if (query == ROOTFS_SYMLINK)
        error = guest_copy_string(task.memory, second_address, second.name, sizeof(second.name));
    if (error) return error;
    RootfsReply reply;
    int file;
    return rootfs_at(task.rootfs, query, path.start, path.name, second.start, second.name, 0, mode, &reply, &file)
        ? -darwin_linux_errno(errno) : 0;
}

static int register_opened(GuestFdResource resource, uint64_t guest_flags) {
    int fd = (int)resource.handle;
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) {
        int updated = guest_flags & LINUX_O_NONBLOCK ? flags | O_NONBLOCK : flags & ~O_NONBLOCK;
        if (updated == flags || !fcntl(fd, F_SETFL, updated)) {
            unsigned descriptor_flags = guest_flags & LINUX_O_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
            return guest_fd_add(&task.files, resource, descriptor_flags);
        }
    }
    int error = errno;
    resource.close(resource);
    return -darwin_linux_errno(error);
}

typedef struct { uint32_t number; int lifetime; } GuestPty;

static void close_pty_file(GuestFdResource resource) {
    const GuestPty *pty = resource.metadata;
    int lifetime = pty->lifetime;
    close_native_file(resource);
    if (lifetime >= 0) close(lifetime);
}

static int pty_file(int file, uint32_t number, int lifetime, GuestFdResource *resource) {
    GuestPty *pty = malloc(sizeof(*pty));
    if (!pty) return -12;
    *pty = (GuestPty){number, lifetime};
    *resource = (GuestFdResource){
        .handle = (uintptr_t)file, .metadata = pty, .close = close_pty_file,
        .kind = lifetime >= 0 ? GUEST_FILE_PTY_MASTER : GUEST_FILE_PTY_SLAVE,
    };
    return 0;
}

int darwin_import_character_file(int fd, GuestFdResource *resource) {
    if (task.in_instance) {
        int64_t number = job_call((JobRequest){.operation = JOB_TTY_IDENTIFY}, fd, NULL);
        if (number > 0) return pty_file(fd, (uint32_t)number, -1, resource);
    }
    *resource = darwin_stream_file(fd);
    return 0;
}

static int64_t register_pty(int file, uint32_t number, int lifetime, uint64_t flags) {
    GuestFdResource resource;
    int error = pty_file(file, number, lifetime, &resource);
    if (error) {
        close(file);
        if (lifetime >= 0) close(lifetime);
        return error;
    }
    return register_opened(resource, flags);
}

static int64_t open_pty_peer(uint32_t number, uint64_t flags) {
    unsigned access = flags & 3;
    if (access > 2 || (flags & ~(UINT64_C(3) | LINUX_O_NOCTTY | LINUX_O_NONBLOCK |
                                 LINUX_O_LARGEFILE | LINUX_O_CLOEXEC))) return -22;
    int file;
    int64_t result = job_call((JobRequest){.operation = JOB_TTY_PEER, .terminal = number, .argument = access},
                              -1, &file);
    if (result < 0) return result;
    if (file < 0) return -5;
    result = register_pty(file, number, -1, flags);
    if (result >= 0 && access != 1 && !(flags & LINUX_O_NOCTTY))
        job_call((JobRequest){.operation = JOB_TTY_ATTACH, .terminal = number}, -1, NULL);
    return result;
}

static int64_t open_device(const char *path, uint64_t flags) {
    while (*path == '/') ++path;
    if (!strcmp(path, "dev/urandom")) {
        if (flags & ~(LINUX_O_NOCTTY | LINUX_O_NONBLOCK | LINUX_O_LARGEFILE |
                      LINUX_O_CLOEXEC | LINUX_O_NOFOLLOW)) return -13;
        RootfsReply reply;
        int fd;
        if (rootfs_request(task.rootfs, ROOTFS_DEV_URANDOM, "", &reply, &fd))
            return -darwin_linux_errno(errno);
        return fd < 0 ? -5 : register_opened(darwin_native_file(fd), flags);
    }
    if (!task.in_instance) return INT64_MIN;
    if (!strcmp(path, "dev/null")) {
        unsigned access = flags & 3;
        if (access > 2 || (flags & ~(UINT64_C(3) | LINUX_O_NOCTTY | LINUX_O_NONBLOCK |
                                     LINUX_O_LARGEFILE | LINUX_O_CLOEXEC | LINUX_O_CREAT |
                                     LINUX_O_EXCL | LINUX_O_TRUNC | LINUX_O_APPEND | LINUX_O_NOFOLLOW))) return -22;
        if ((flags & (LINUX_O_CREAT | LINUX_O_EXCL)) == (LINUX_O_CREAT | LINUX_O_EXCL)) return -17;
        char mode[] = {(char)('0' + access), 0};
        RootfsReply reply;
        int fd;
        if (rootfs_request(task.rootfs, ROOTFS_DEV_NULL, mode, &reply, &fd))
            return -darwin_linux_errno(errno);
        return fd < 0 ? -5 : register_opened(darwin_native_file(fd), flags);
    }
    if (!strcmp(path, "dev/tty")) {
        int64_t number = job_call((JobRequest){.operation = JOB_TTY_CURRENT}, -1, NULL);
        return number < 0 ? number : open_pty_peer((uint32_t)number, flags | LINUX_O_NOCTTY);
    }
    if (!strcmp(path, "dev/ptmx") || !strcmp(path, "dev/pts/ptmx")) {
        if ((flags & 3) != 2 || (flags & ~(UINT64_C(3) | LINUX_O_NOCTTY | LINUX_O_NONBLOCK |
                                           LINUX_O_LARGEFILE | LINUX_O_CLOEXEC))) return -22;
        int lifetime[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, lifetime)) return -darwin_linux_errno(errno);
        int file;
        int64_t number = job_call((JobRequest){.operation = JOB_TTY_OPEN}, lifetime[0], &file);
        close(lifetime[0]);
        if (number < 0 || file < 0) {
            close(lifetime[1]);
            return number < 0 ? number : -5;
        }
        return register_pty(file, (uint32_t)number, lifetime[1], flags);
    }
    if (strncmp(path, "dev/pts/", 8)) return INT64_MIN;
    path += 8;
    size_t digits = strspn(path, "0123456789");
    if (!digits || path[digits] || digits > 10 || (*path == '0' && digits > 1)) return -2;
    unsigned long number = strtoul(path, NULL, 10);
    if (number > INT32_MAX) return -2;
    return open_pty_peer((uint32_t)number, flags);
}

static int64_t open_path_device(const GuestPath *path, uint64_t flags) {
    if (path->name[0] == '/' || path->start.fd < 0) return open_device(path->name, flags);
    const char *leaf = strrchr(path->name, '/');
    leaf = leaf ? leaf + 1 : path->name;
    if (!task.in_instance && strcmp(leaf, "urandom")) return INT64_MIN;
    if (!*leaf || (strcmp(leaf, "null") && strcmp(leaf, "urandom") && strcmp(leaf, "tty") && strcmp(leaf, "ptmx") &&
                   leaf[strspn(leaf, "0123456789")])) return INT64_MIN;
    RootfsReply cwd;
    if (describe_path(path->start, &cwd)) return INT64_MIN;
    char absolute[ROOTFS_PATH_MAX];
    int size = snprintf(absolute, sizeof(absolute), "%s%s%s", cwd.path, strcmp(cwd.path, "/") ? "/" : "", path->name);
    if (size < 0 || size >= (int)sizeof(absolute)) return -36;
    return open_device(absolute, flags);
}

static int64_t open_guest(int dir, uint64_t address, uint64_t flags, mode_t mode) {
    GuestPath path;
    int error = guest_path(dir, address, &path);
    if (error) return error;
    if (flags & LINUX_O_PATH)
        flags &= LINUX_O_PATH | LINUX_O_DIRECTORY | LINUX_O_NOFOLLOW | LINUX_O_CLOEXEC;
    if (task.rootfs >= 0 && !(flags & LINUX_O_PATH)) {
        int64_t device = open_path_device(&path, flags);
        if (device != INT64_MIN) return device;
    }
    if ((flags & 3) == 3 ||
        (flags & ~(UINT64_C(3) | LINUX_O_CREAT | LINUX_O_EXCL | LINUX_O_NOCTTY | LINUX_O_TRUNC |
                   LINUX_O_APPEND | LINUX_O_NONBLOCK | LINUX_O_DIRECTORY | LINUX_O_NOFOLLOW |
                   LINUX_O_LARGEFILE | LINUX_O_CLOEXEC | LINUX_O_PATH))) return -22;
    if ((flags & (LINUX_O_DIRECTORY | LINUX_O_CREAT)) == (LINUX_O_DIRECTORY | LINUX_O_CREAT)) return -22;
    int native = (int)(flags & 3);
    if (flags & LINUX_O_CREAT) native |= O_CREAT;
    if (flags & LINUX_O_EXCL) native |= O_EXCL;
    if (flags & LINUX_O_TRUNC) native |= O_TRUNC;
    if (flags & LINUX_O_APPEND) native |= O_APPEND;
    if (flags & LINUX_O_NONBLOCK) native |= O_NONBLOCK;
    if (flags & LINUX_O_DIRECTORY) native |= O_DIRECTORY;
    if (flags & LINUX_O_NOFOLLOW) native |= O_NOFOLLOW;
    RootfsReply reply;
    int file;
    if (rootfs_at(task.rootfs, ROOTFS_OPEN, path.start, path.name, ROOTFS_ROOT, "", native, mode & ~task.file_mask, &reply, &file))
        return -darwin_linux_errno(errno);
    if (file < 0) return -5;
    GuestVfsFile *metadata = malloc(sizeof(*metadata));
    if (!metadata) {
        close(file);
        return -12;
    }
    *metadata = (GuestVfsFile){.mount = reply.mount, .listing = -1,
                              .path_flags = flags & LINUX_O_PATH ? (unsigned)(flags & ~LINUX_O_CLOEXEC) : 0};
    GuestFdResource resource = darwin_native_file(file);
    if (reply.directory) resource.kind = GUEST_FILE_DIRECTORY;
    resource.metadata = metadata;
    return register_opened(resource, flags);
}

typedef struct {
    uint64_t dev, ino;
    uint32_t mode, nlink, uid, gid;
    uint64_t rdev, pad1;
    int64_t size;
    int32_t blksize, pad2;
    int64_t blocks;
    int64_t atime_sec, atime_nsec, mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
    uint32_t unused[2];
} LinuxStat;

_Static_assert(sizeof(LinuxStat) == 128, "Linux AArch64 stat layout");

static int emit_stat(struct stat info, uint64_t address) {
    GuestAddress out = {address};
    if (guest_memory_prefix(task.memory, out, sizeof(LinuxStat), GUEST_WRITE) != sizeof(LinuxStat))
        return -14;
    LinuxStat value = {
        .dev = (uint32_t)info.st_dev, .ino = info.st_ino,
        .mode = info.st_mode, .nlink = info.st_nlink, .uid = GUEST_DEFAULT_UID, .gid = GUEST_DEFAULT_GID,
        .rdev = (uint32_t)info.st_rdev, .size = info.st_size,
        .blksize = info.st_blksize, .blocks = info.st_blocks,
        .atime_sec = info.st_atimespec.tv_sec, .atime_nsec = info.st_atimespec.tv_nsec,
        .mtime_sec = info.st_mtimespec.tv_sec, .mtime_nsec = info.st_mtimespec.tv_nsec,
        .ctime_sec = info.st_ctimespec.tv_sec, .ctime_nsec = info.st_ctimespec.tv_nsec,
    };
    memcpy(guest_memory_data(task.memory, address), &value, sizeof(value));
    return 0;
}

static int fd_status(int fd, struct stat *info) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -9;
    if (darwin_event_resource(*resource)) {
        *info = (struct stat){.st_mode = 0600, .st_nlink = 1, .st_blksize = 4096};
        return 0;
    }
    int native = guest_socket_resource(*resource) ? (int)guest_socket_handle(*resource) : (int)resource->handle;
    return fstat(native, info) ? -darwin_linux_errno(errno) : 0;
}

static int stat_guest_fd(int fd, uint64_t address) {
    struct stat info;
    int error = fd_status(fd, &info);
    return error ? error : emit_stat(info, address);
}

static int path_status(int dir, uint64_t address, uint64_t flags, struct stat *info) {
    GuestPath path;
    int error = guest_path(dir, address, &path);
    if (error) return error;
    if (!path.name[0] && (flags & LINUX_AT_EMPTY_PATH)) {
        if (dir != LINUX_AT_FDCWD) return fd_status(dir, info);
        path.start = task.cwd;
        strcpy(path.name, ".");
    }
    RootfsReply reply;
    int file;
    enum RootfsQuery query = flags & LINUX_AT_SYMLINK_NOFOLLOW ? ROOTFS_LSTAT : ROOTFS_STAT;
    if (rootfs_at(task.rootfs, query, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    *info = reply.info;
    return 0;
}

static int stat_guest_path(int dir, uint64_t address, uint64_t out, uint64_t flags) {
    if (flags & ~(LINUX_AT_EMPTY_PATH | LINUX_AT_SYMLINK_NOFOLLOW)) return -22;
    struct stat info;
    int error = path_status(dir, address, flags, &info);
    return error ? error : emit_stat(info, out);
}

typedef struct { int64_t sec; uint32_t nsec, reserved; } LinuxStatxTime;
typedef struct {
    uint32_t mask, block_size;
    uint64_t attributes;
    uint32_t links, uid, gid;
    uint16_t mode, reserved;
    uint64_t inode, size, blocks, attributes_mask;
    LinuxStatxTime access, birth, change, modify;
    uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
    uint64_t reserved_tail[14];
} LinuxStatx;

_Static_assert(sizeof(LinuxStatx) == 256, "Linux statx layout");

static LinuxStatxTime statx_time(struct timespec value) {
    return (LinuxStatxTime){.sec = value.tv_sec, .nsec = (uint32_t)value.tv_nsec};
}

static int statx_guest(int dir, uint64_t address, uint64_t flags, uint64_t mask, uint64_t output) {
    enum { AT_NO_AUTOMOUNT = 0x800, STATX_SYNC_FLAGS = 0x6000, STATX_BASIC = 0x7ff, STATX_BTIME = 0x800 };
    if ((flags & ~(LINUX_AT_EMPTY_PATH | LINUX_AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | STATX_SYNC_FLAGS)) ||
        (flags & STATX_SYNC_FLAGS) == STATX_SYNC_FLAGS || (mask & UINT64_C(0x80000000))) return -22;
    struct stat info;
    int error = path_status(dir, address, flags, &info);
    if (error) return error;
    if (guest_memory_prefix(task.memory, (GuestAddress){output}, sizeof(LinuxStatx), GUEST_WRITE) != sizeof(LinuxStatx))
        return -14;
    LinuxStatx value = {
        .mask = STATX_BASIC, .block_size = (uint32_t)info.st_blksize,
        .links = info.st_nlink, .uid = GUEST_DEFAULT_UID, .gid = GUEST_DEFAULT_GID, .mode = info.st_mode,
        .inode = info.st_ino, .size = info.st_size, .blocks = info.st_blocks,
        .access = statx_time(info.st_atimespec), .change = statx_time(info.st_ctimespec),
        .modify = statx_time(info.st_mtimespec),
        .rdev_major = major(info.st_rdev), .rdev_minor = minor(info.st_rdev),
        .dev_major = major(info.st_dev), .dev_minor = minor(info.st_dev),
    };
    if (info.st_birthtimespec.tv_sec || info.st_birthtimespec.tv_nsec) {
        value.mask |= STATX_BTIME;
        value.birth = statx_time(info.st_birthtimespec);
    }
    memcpy(guest_memory_data(task.memory, output), &value, sizeof(value));
    return 0;
}

static int chmod_guest_fd(int fd, mode_t mode) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -9;
    if (darwin_path_only(*resource)) return -9;
    if ((resource->kind != GUEST_FILE_NATIVE && resource->kind != GUEST_FILE_DIRECTORY) || !resource->metadata)
        return -13;
    RootfsReply reply;
    int unused;
    return rootfs_at(task.rootfs, ROOTFS_CHMOD_FD, path_handle(resource), "", ROOTFS_ROOT, "", 0, mode, &reply, &unused)
        ? -darwin_linux_errno(errno) : 0;
}

static int set_guest_times(int dir, uint64_t address, uint64_t values, uint64_t flags) {
    if (flags & ~LINUX_AT_SYMLINK_NOFOLLOW) return -22;
    GuestPath path = {0};
    if (address) {
        int error = guest_path(dir, address, &path);
        if (error) return error;
        if (!path.name[0]) return -2;
    } else {
        const GuestFdResource *resource = guest_fd_get(&task.files, dir);
        if (!resource || darwin_path_only(*resource)) return -9;
        if (!resource->metadata || (resource->kind != GUEST_FILE_NATIVE && resource->kind != GUEST_FILE_DIRECTORY))
            return -22;
        path.start = path_handle(resource);
    }
    struct timespec times[2] = {{.tv_nsec = UTIME_NOW}, {.tv_nsec = UTIME_NOW}};
    if (values) {
        int64_t linux[2][2];
        if (guest_memory_prefix(task.memory, (GuestAddress){values}, sizeof(linux), GUEST_READ) != sizeof(linux))
            return -14;
        memcpy(linux, guest_memory_data(task.memory, values), sizeof(linux));
        for (size_t i = 0; i < 2; ++i) {
            int64_t ns = linux[i][1];
            if (ns == 1073741823) ns = UTIME_NOW;
            else if (ns == 1073741822) ns = UTIME_OMIT;
            else if (ns < 0 || ns >= 1000000000) return -22;
            times[i] = (struct timespec){linux[i][0], ns};
        }
    }
    int native_flags = flags & LINUX_AT_SYMLINK_NOFOLLOW ? AT_SYMLINK_NOFOLLOW : 0;
    return rootfs_request_times(task.rootfs, path.start, path.name, native_flags, times)
        ? -darwin_linux_errno(errno) : 0;
}

static int access_guest_path(int dir, uint64_t address, uint64_t mode, uint64_t flags) {
    if ((mode & ~UINT64_C(7)) || (flags & ~(LINUX_AT_EACCESS | LINUX_AT_SYMLINK_NOFOLLOW))) return -22;
    GuestPath path;
    int error = guest_path(dir, address, &path);
    if (error) return error;
    RootfsReply reply;
    int file;
    enum RootfsQuery query = flags & LINUX_AT_SYMLINK_NOFOLLOW ? ROOTFS_LSTAT : ROOTFS_STAT;
    if (rootfs_at(task.rootfs, query, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    if ((mode & 2) && !reply.writable) return -30;
    if (((mode & 1) && !(reply.info.st_mode & 0111)) || ((mode & 2) && !(reply.info.st_mode & 0222)) ||
        ((mode & 4) && !(reply.info.st_mode & 0444))) return -13;
    return 0;
}

static int chdir_guest(int dir, uint64_t address) {
    GuestPath path;
    if (address) {
        int error = guest_path(LINUX_AT_FDCWD, address, &path);
        if (error) return error;
    } else {
        const GuestFdResource *resource = guest_fd_get(&task.files, dir);
        if (!resource) return -9;
        if (resource->kind != GUEST_FILE_DIRECTORY) return -20;
        path.start = path_handle(resource);
        strcpy(path.name, ".");
    }
    RootfsReply reply;
    int file;
    if (rootfs_at(task.rootfs, ROOTFS_CWD, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    if (file < 0) return -5;
    if (task.cwd.fd >= 0) close(task.cwd.fd);
    task.cwd = (RootfsHandle){file, reply.mount};
    return 0;
}

static int64_t getcwd_guest(uint64_t address, uint64_t capacity) {
    RootfsReply reply;
    int error = describe_path(task.cwd, &reply);
    if (error) return error;
    size_t length = strlen(reply.path) + 1;
    if (length > capacity) return -34;
    if (guest_memory_prefix(task.memory, (GuestAddress){address}, length, GUEST_WRITE) != length)
        return -14;
    memcpy(guest_memory_data(task.memory, address), reply.path, length);
    return (int64_t)length;
}

static int readlink_guest(int dir, uint64_t address, uint64_t buffer, uint64_t capacity) {
    if (!capacity) return -22;
    GuestPath path;
    int error = guest_path(dir, address, &path);
    if (error) return error;
    RootfsReply reply;
    int file;
    const char prefix[] = "/proc/self/fd/";
    if (!strcmp(path.name, "/proc/self/exe")) {
        if (task.executable.fd < 0) return -2;
        error = describe_path(task.executable, &reply);
        if (error) return error;
    } else if (!strncmp(path.name, prefix, sizeof(prefix) - 1)) {
        const char *number = path.name + sizeof(prefix) - 1;
        if (!*number || strspn(number, "0123456789") != strlen(number)) return -2;
        unsigned long fd = strtoul(number, NULL, 10);
        if (fd >= GUEST_FD_LIMIT) return -2;
        const GuestFdResource *resource = guest_fd_get(&task.files, (int)fd);
        if (!resource || (resource->kind != GUEST_FILE_DIRECTORY && resource->kind != GUEST_FILE_NATIVE) ||
            !resource->metadata) return -2;
        error = describe_path(path_handle(resource), &reply);
        if (error) return error;
    } else if (rootfs_at(task.rootfs, ROOTFS_READLINK, path.start, path.name, ROOTFS_ROOT, "", 0, 0, &reply, &file)) {
        return -darwin_linux_errno(errno);
    }
    size_t bytes = strlen(reply.path);
    if (capacity < bytes) bytes = (size_t)capacity;
    if (guest_memory_prefix(task.memory, (GuestAddress){buffer}, bytes, GUEST_WRITE) != bytes) return -14;
    if (bytes) memcpy(guest_memory_data(task.memory, buffer), reply.path, bytes);
    return (int)bytes;
}

static int directory_listing(const GuestFdResource *resource) {
    GuestVfsFile *file = resource->metadata;
    if (file->listing >= 0) return file->listing;
    RootfsReply reply;
    if (rootfs_at(task.rootfs, ROOTFS_LIST, path_handle(resource), ".", ROOTFS_ROOT, "", 0, 0, &reply, &file->listing))
        return -darwin_linux_errno(errno);
    return file->listing < 0 ? -5 : file->listing;
}

static int64_t getdents_guest(int fd, uint64_t address, uint64_t capacity) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -9;
    if (darwin_path_only(*resource)) return -9;
    if (resource->kind != GUEST_FILE_DIRECTORY) return -20;
    size_t wanted = capacity > INT32_MAX ? INT32_MAX : (size_t)capacity;
    size_t available = guest_memory_prefix(task.memory, (GuestAddress){address}, wanted, GUEST_WRITE);
    if (wanted && !available) return -14;
    int native = directory_listing(resource);
    if (native < 0) return native;
    off_t offset = lseek(native, 0, SEEK_CUR);
    if (offset < 0) return -darwin_linux_errno(errno);
    size_t written = 0;
    unsigned char record[288];
    for (;;) {
        ssize_t first = pread(native, record, 19, offset);
        if (!first) break;
        if (first < 0) return -darwin_linux_errno(errno);
        if (first != 19) return -5;
        uint16_t size;
        memcpy(&size, record + 16, sizeof(size));
        if (size < 24 || size > sizeof(record) || (size & 7)) return -5;
        if (size > available - written) {
            if (!written) return available < wanted ? -14 : -22;
            break;
        }
        if (pread(native, record, size, offset) != size) return -5;
        memcpy((unsigned char *)guest_memory_data(task.memory, address) + written, record, size);
        written += size;
        offset += size;
    }
    if (lseek(native, offset, SEEK_SET) < 0) return -darwin_linux_errno(errno);
    return (int64_t)written;
}

static int fcntl_guest(int fd, uint64_t command, uint64_t argument) {
    const GuestFdResource *resource = guest_fd_get(&task.files, fd);
    if (!resource) return -9;
    unsigned special = path_flags(*resource);
    if (special) return command == 3 ? (int)special : -9;
    if (command != 3 && command != 4) return -22; // F_GETFL and F_SETFL
    if (guest_socket_resource(*resource)) return guest_socket_fcntl(*resource, command, argument);
    if (darwin_event_resource(*resource)) return command == 3 ? darwin_event_flags(*resource) : -22;
    int native = (int)resource->handle;
    int flags = fcntl(native, F_GETFL);
    if (flags < 0) return -darwin_linux_errno(errno);
    if (command == 4) {
        int updated = (flags & ~(O_NONBLOCK | O_APPEND)) |
                      ((argument & LINUX_O_NONBLOCK) ? O_NONBLOCK : 0) |
                      ((argument & LINUX_O_APPEND) ? O_APPEND : 0);
        if (updated == flags || !fcntl(native, F_SETFL, updated)) return 0;
        return -darwin_linux_errno(errno);
    }
    int access = resource->kind == GUEST_FILE_DIRECTORY ? LINUX_O_DIRECTORY : flags & O_ACCMODE;
    return access | ((flags & O_NONBLOCK) ? LINUX_O_NONBLOCK : 0) | ((flags & O_APPEND) ? LINUX_O_APPEND : 0);
}

static int pipe_guest(uint64_t address, uint64_t flags) {
    if (flags & ~(LINUX_O_NONBLOCK | LINUX_O_CLOEXEC)) return -22;
    int fds[2];
    if (guest_memory_prefix(task.memory, (GuestAddress){address}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
        return -14;
    int pipes[2];
    if (pipe(pipes)) return -darwin_linux_errno(errno);
    for (size_t index = 0; index < 2; ++index) {
        if (fcntl(pipes[index], F_SETFD, FD_CLOEXEC) ||
            ((flags & LINUX_O_NONBLOCK) && fcntl(pipes[index], F_SETFL, O_NONBLOCK))) {
            int error = errno;
            close(pipes[0]);
            close(pipes[1]);
            return -darwin_linux_errno(error);
        }
    }
    unsigned descriptor_flags = flags & LINUX_O_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    fds[0] = guest_fd_add(&task.files, darwin_stream_file(pipes[0]), descriptor_flags);
    if (fds[0] < 0) { close(pipes[1]); return fds[0]; }
    fds[1] = guest_fd_add(&task.files, darwin_stream_file(pipes[1]), descriptor_flags);
    if (fds[1] < 0) { guest_fd_close(&task.files, fds[0]); return fds[1]; }
    memcpy(guest_memory_data(task.memory, address), fds, sizeof(fds));
    return 0;
}

static int exec_guest(const uint64_t args[6]) {
    GuestPath path;
    int error = guest_path(LINUX_AT_FDCWD, args[0], &path);
    if (error) return error;
    RootfsReply reply;
    int file;
    if (rootfs_at(task.rootfs, ROOTFS_OPEN, path.start, path.name, ROOTFS_ROOT, "", O_RDONLY, 0, &reply, &file))
        return -darwin_linux_errno(errno);
    if (file < 0) return -5;
    if (reply.directory) { close(file); return -13; }
    size_t remaining = 128 * 1024;
    char *storage = malloc(remaining);
    if (!storage) { close(file); return -12; }
    char *cursor = storage;
    char *argv[256], *envp[256];
    size_t argc, envc;
    error = guest_copy_string_vector(task.memory, args[1], argv, sizeof(argv) / sizeof(argv[0]),
                                     &cursor, &remaining, &argc);
    if (!error)
        error = guest_copy_string_vector(task.memory, args[2], envp, sizeof(envp) / sizeof(envp[0]),
                                         &cursor, &remaining, &envc);
    int reference = -1;
    if (!error) {
        reference = fcntl(file, F_DUPFD_CLOEXEC, 0);
        if (reference < 0) error = -darwin_linux_errno(errno);
    }
    if (!error) {
        if (!argc) argv[argc++] = "";
        error = task.exec(file, path.name, argc, argv, envc, envp);
        if (!error) install_executable((RootfsHandle){reference, reply.mount});
        else close(reference);
    } else {
        close(file);
    }
    free(storage);
    return error;
}

static int wait_guest(int pid, uint64_t address, uint64_t options, uint64_t usage) {
    if (options & ~UINT64_C(11) || usage || pid == 0 || pid < -1) return -22;
    int status;
    if (address && guest_memory_prefix(task.memory, (GuestAddress){address}, sizeof(status), GUEST_WRITE)
                   != sizeof(status))
        return -14;
    int flags = 0;
    if (options & 1) flags |= WNOHANG;
    if (options & 2) flags |= WUNTRACED;
    if (options & 8) flags |= WCONTINUED;
    pid_t result = waitpid(pid, &status, flags);
    if (result < 0) return -darwin_linux_errno(errno);
    if (result && address) {
        int guest_status = 0;
        if (WIFEXITED(status)) guest_status = WEXITSTATUS(status) << 8;
        else if (WIFSIGNALED(status)) {
            int signal = WTERMSIG(status);
            guest_status = signal == SIGBUS ? 7 : signal;
        } else if (WIFSTOPPED(status)) {
            int signal = WSTOPSIG(status);
            if (signal == SIGSTOP) signal = 19;
            if (signal == SIGTSTP) signal = 20;
            guest_status = (signal << 8) | 0x7f;
        } else if (WIFCONTINUED(status)) guest_status = 0xffff;
        memcpy(guest_memory_data(task.memory, address), &guest_status, sizeof(guest_status));
    }
    return result;
}

static int copy_guest_value(uint64_t address, void *value, size_t size, int writing) {
    if (guest_memory_prefix(task.memory, (GuestAddress){address}, size, writing ? GUEST_WRITE : GUEST_READ) != size)
        return -14;
    void *guest = guest_memory_data(task.memory, address);
    if (writing) memcpy(guest, value, size);
    else memcpy(value, guest, size);
    return 0;
}

static int64_t guest_ioctl(int fd, uint32_t request, uint64_t argument) {
    const GuestFdResource *file = guest_fd_get(&task.files, fd);
    if (!file || darwin_path_only(*file)) return -9;
    int master = file->kind == GUEST_FILE_PTY_MASTER;
    if (master || file->kind == GUEST_FILE_PTY_SLAVE) {
        const GuestPty *pty = file->metadata;
        JobRequest job = {.terminal = pty->number, .target = master};
        if (master && request == 0x80045430) {
            uint32_t number = pty->number;
            return copy_guest_value(argument, &number, sizeof(number), 1);
        }
        if (master && request == 0x40045431) {
            job.operation = JOB_TTY_LOCK;
            if (copy_guest_value(argument, &job.argument, sizeof(job.argument), 0)) return -14;
            return job_call(job, (int)file->handle, NULL);
        }
        if (master && request == 0x5441) return open_pty_peer(pty->number, argument);
        switch (request) {
        case 0x540e: // TIOCSCTTY
            if (master) return -25;
            if ((fcntl((int)file->handle, F_GETFL) & O_ACCMODE) == O_WRONLY) return -1;
            job.operation = JOB_TTY_ATTACH;
            return job_call(job, -1, NULL);
        case 0x5422: // TIOCNOTTY
            if (master) return -25;
            job.operation = JOB_TTY_DETACH;
            return job_call(job, -1, NULL);
        case 0x540f: case 0x5429: { // TIOCGPGRP, TIOCGSID
            job.operation = request == 0x540f ? JOB_TTY_GET_GROUP : JOB_TTY_GET_SESSION;
            int64_t result = job_call(job, -1, NULL);
            int32_t value = (int32_t)result;
            return result < 0 ? result : copy_guest_value(argument, &value, sizeof(value), 1);
        }
        case 0x5410: // TIOCSPGRP
            if (master) return -25;
            job.operation = JOB_TTY_SET_GROUP;
            if (copy_guest_value(argument, &job.argument, sizeof(job.argument), 0)) return -14;
            return job_call(job, -1, NULL);
        case 0x5414: // TIOCSWINSZ
            job.operation = JOB_TTY_SET_SIZE;
            if (copy_guest_value(argument, job.window, sizeof(job.window), 0)) return -14;
            return job_call(job, (int)file->handle, NULL);
        case 0x5401: { // TCGETS
            job.operation = JOB_TTY_GET_MODE;
            JobReply reply;
            int received;
            int error = instance_job_call(task.rootfs, job, (int)file->handle, &reply, &received);
            if (received >= 0) close(received);
            return error ? -darwin_linux_errno(error) :
                copy_guest_value(argument, &reply.mode, sizeof(reply.mode), 1);
        }
        case 0x5402: // TCSETS
            job.operation = JOB_TTY_SET_MODE;
            if (copy_guest_value(argument, &job.mode, sizeof(job.mode), 0)) return -14;
            return job_call(job, (int)file->handle, NULL);
        case 0x541b: { // FIONREAD
            job.operation = JOB_TTY_BYTES;
            int64_t result = job_call(job, (int)file->handle, NULL);
            int32_t bytes = (int32_t)result;
            return result < 0 ? result : copy_guest_value(argument, &bytes, sizeof(bytes), 1);
        }
        }
    }
    if (file->kind == GUEST_FILE_STREAM && request >= 0x5401 && request <= 0x5404) {
        LinuxTermios mode;
        int native = (int)file->handle;
        if (request == 0x5401) { // TCGETS on an inherited terminal.
            int error = darwin_tty_get_mode(native, &mode);
            return error ? -darwin_linux_errno(error) : copy_guest_value(argument, &mode, sizeof(mode), 1);
        }
        if (!isatty(native)) return -25;
        if (copy_guest_value(argument, &mode, sizeof(mode), 0)) return -14;
        static const int actions[] = {TCSANOW, TCSADRAIN, TCSAFLUSH};
        int action = (int)(request - 0x5402);
        int error = darwin_tty_set_mode(native, &mode, actions[action]);
        if ((error == EPERM || error == EACCES) && task.rootfs >= 0) {
            // A sandboxed worker can inspect a delegated terminal but Darwin
            // can deny changing its mode. The broker works on that same fd.
            return job_call((JobRequest){.operation = JOB_TTY_SET_STREAM_MODE, .argument = action, .mode = mode},
                            native, NULL);
        }
        return error ? -darwin_linux_errno(error) : 0;
    }
    if ((request == 0x5413 || request == 0x5414) &&
        (file->kind == GUEST_FILE_STREAM || master || file->kind == GUEST_FILE_PTY_SLAVE)) {
        struct winsize size;
        int output = request == 0x5413;
        if (!output && copy_guest_value(argument, &size, sizeof(size), 0)) return -14;
        if (ioctl((int)file->handle, output ? TIOCGWINSZ : TIOCSWINSZ, &size)) return -darwin_linux_errno(errno);
        return output ? copy_guest_value(argument, &size, sizeof(size), 1) : 0;
    }
    if (request != 0x5421 || darwin_event_resource(*file)) return -25; // Linux FIONBIO
    int32_t enabled;
    if (copy_guest_value(argument, &enabled, sizeof(enabled), 0)) return -14;
    if (guest_socket_resource(*file)) return guest_socket_fcntl(*file, 4, enabled ? LINUX_O_NONBLOCK : 0);
    int native = (int)file->handle;
    int flags = fcntl(native, F_GETFL);
    if (flags < 0 || fcntl(native, F_SETFL, enabled ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) < 0)
        return -darwin_linux_errno(errno);
    return 0;
}

static int guest_sigaction(uint64_t number, uint64_t input, uint64_t output, uint64_t size) {
    if (!number || number > 64 || size != sizeof(uint64_t) || (input && (number == 9 || number == 19)))
        return -22;
    LinuxSigAction action;
    if (input && copy_guest_value(input, &action, sizeof(action), 0)) return -14;
    if (output && copy_guest_value(output, &task.signals[number], sizeof(action), 1)) return -14;
    if (input) task.signals[number] = action;
    return 0;
}

static int guest_sigmask(uint64_t how, uint64_t input, uint64_t output, uint64_t size) {
    if (size != sizeof(uint64_t) || (input && how > 2)) return -22;
    uint64_t mask;
    if (input && copy_guest_value(input, &mask, sizeof(mask), 0)) return -14;
    if (output && copy_guest_value(output, &signal_mask, sizeof(mask), 1)) return -14;
    if (input) {
        mask &= ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18));
        if (how == 0) signal_mask |= mask;
        else if (how == 1) signal_mask &= ~mask;
        else signal_mask = mask;
    }
    return 0;
}

uint64_t darwin_guest_signal_mask(void) {
    return signal_mask;
}

void darwin_guest_inherit_signal_mask(uint64_t mask) {
    signal_mask = mask & ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18));
}

int darwin_guest_queue_self_signal(int pid, int number) {
    if (number < 0 || number > 64) return -22;
    if (pid != getpid()) return -38;
    if (number && task.signals[number].handler != 1)
        pending_signals |= UINT64_C(1) << (number - 1);
    return 0;
}

int darwin_guest_next_signal(LinuxSigAction *action, uint64_t *previous_mask) {
    uint64_t ready = pending_signals & ~signal_mask;
    while (ready) {
        unsigned index = (unsigned)__builtin_ctzll(ready);
        uint64_t bit = UINT64_C(1) << index;
        pending_signals &= ~bit;
        ready &= ~bit;
        unsigned number = index + 1;
        *action = task.signals[number];
        if (action->handler == 1) continue;
        *previous_mask = signal_mask;
        if (action->handler > 1) {
            if (action->flags & 0x80000000) task.signals[number] = (LinuxSigAction){0}; // SA_RESETHAND
            darwin_guest_inherit_signal_mask(signal_mask | action->mask |
                (action->flags & 0x40000000 ? 0 : bit)); // SA_NODEFER
        }
        return (int)number;
    }
    return 0;
}

static int darwin_protection(uint64_t protection) {
    int result = 0;
    if ((protection & 1) || ((protection & 4) && task.memory->fixed_backing)) result |= PROT_READ;
    if (protection & 2) result |= PROT_WRITE;
    return result;
}

static unsigned guest_permissions(uint64_t protection) {
    return ((protection & 1) ? GUEST_READ : 0) | ((protection & 2) ? GUEST_WRITE : 0) |
           ((protection & 4) ? GUEST_EXEC | (task.memory->fixed_backing ? 0 : GUEST_SHADOW_EXEC) : 0);
}

static int can_protect(uint64_t protection) {
    return !(protection & ~UINT64_C(7)) &&
           (!(protection & 4) || task.memory->fixed_backing || ((protection & 1) && guest_code_available()));
}

enum MemoryChange { MEMORY_PROTECT, MEMORY_UNMAP, MEMORY_REPLACE };
static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   int file, uint64_t offset);

int darwin_guest_file(int fd) {
    const GuestFdResource *file = guest_fd_get(&task.files, fd);
    return file && !darwin_path_only(*file) && !darwin_event_resource(*file) && !guest_socket_resource(*file) ? (int)file->handle : -1;
}

static int64_t map_guest(const uint64_t args[6]) {
    int fd = -1;
    int flags = MAP_PRIVATE | MAP_ANON;
    size_t mask = task.memory->page_size - 1;
    if (!args[1] || args[1] > SIZE_MAX - mask) return -22;
    size_t size = (args[1] + mask) & ~mask;
    // The translated loader can install executable file mappings without
    // granting host execution. musl reserves the image before its fixed remaps.
    int translated_file = task.memory->fixed_backing && (args[3] == 2 || args[3] == 0x12);
    if (args[3] == 1 || (args[3] == 2 && args[2] == 1) || translated_file) {
        fd = darwin_guest_file((int)(uint32_t)args[4]);
        if (fd < 0) return -9;
        if (args[3] == 1 && guest_jit_backing_fd(fd)) return guest_jit_map(task.memory, fd, args);
        if (!translated_file && args[2] != 1) return -13;
        if (!can_protect(args[2])) return -13;
        if ((args[5] & mask) || args[5] > INT64_MAX) return -22;
        struct stat info;
        if (fstat(fd, &info)) return -darwin_linux_errno(errno);
        if (!S_ISREG(info.st_mode)) return -13;
        if (info.st_size <= 0 || args[5] >= (uint64_t)info.st_size ||
            (!translated_file && size > (((uint64_t)info.st_size - args[5] + mask) & ~mask))) return -22;
        if (args[3] == 0x12) {
            int64_t result = change_guest_memory(args[0], size, args[2], MEMORY_REPLACE, fd, args[5]);
            return result ? result : (int64_t)args[0];
        }
        flags = args[3] == 1 ? MAP_SHARED : MAP_PRIVATE;
    } else {
        uint64_t guest_flags = args[3] & ~(LINUX_MAP_STACK | LINUX_MAP_NORESERVE);
        if (guest_flags == (LINUX_MAP_PRIVATE_ANONYMOUS | 0x10) && !args[5]) {
            if (((args[2] & 4) && !task.memory->fixed_backing) || guest_jit_overlaps(args[0], size)) return -13;
            int64_t result = change_guest_memory(args[0], size, args[2], MEMORY_REPLACE, -1, 0);
            return result ? result : (int64_t)args[0];
        }
        if (!can_protect(args[2])) return -13;
        if (guest_flags != LINUX_MAP_PRIVATE_ANONYMOUS || args[5]) return -38;
    }
    if (task.memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -12;
    GuestRegion *regions = realloc(task.memory->regions, (task.memory->region_count + 1) * sizeof(*regions));
    if (!regions) return -12;
    task.memory->regions = regions;
    // Anonymous translated mappings may request a usable address as a hint.
    void *hint = task.memory->fixed_backing && fd < 0 ? (void *)(uintptr_t)args[0] : NULL;
    void *address = mmap(hint, size, darwin_protection(args[2]), flags, fd, (off_t)args[5]);
    if (address == MAP_FAILED) return -darwin_linux_errno(errno);
    unsigned permissions = guest_permissions(args[2]) | (fd < 0 ? GUEST_ANONYMOUS : 0);
    regions[task.memory->region_count++] = (GuestRegion){{(uintptr_t)address}, size, permissions};
    return (intptr_t)address;
}

static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   int file, uint64_t offset) {
    size_t mask = task.memory->page_size - 1;
    if ((start & mask) || size > SIZE_MAX - mask) return -22;
    if (!size) return change == MEMORY_PROTECT ? 0 : -22;
    if (!can_protect(protection)) return -13;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    uint64_t end = start + size;
    if (start < task.image_base + task.image_size && task.image_base < end) {
        if (change != MEMORY_PROTECT) return -22;
        if (guest_jit_active()) return -13;
    }
    GuestMemory without_stack = *task.memory;
    without_stack.stack.size = 0;
    unsigned required = change == MEMORY_REPLACE && !task.memory->fixed_backing ? GUEST_ANONYMOUS : 0;
    if (guest_memory_prefix(&without_stack, (GuestAddress){start}, size, required) != size)
        return -12;
    size_t count = task.memory->region_count;
    if (count >= SIZE_MAX / sizeof(GuestRegion) - 2) return -12;
    GuestRegion *updated = malloc((count + 2) * sizeof(*updated));
    if (!updated) return -12;
    size_t used = 0;
    for (size_t index = 0; index < count; ++index) {
        GuestRegion region = task.memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) {
            updated[used++] = region;
            continue;
        }
        // Shadow code is admitted from the current logical mapping. Published
        // versions stay intact for calls already in flight during replacement.
        if ((!task.memory->fixed_backing && (region.permissions & GUEST_EXEC) &&
             !(region.permissions & GUEST_SHADOW_EXEC)) ||
            (!task.memory->fixed_backing && (protection & 4) && !(region.permissions & GUEST_ANONYMOUS))) {
            free(updated);
            return -13;
        }
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        if (low < from) updated[used++] = (GuestRegion){{low}, from - low, region.permissions};
        if (change != MEMORY_UNMAP) {
            unsigned anonymous = change == MEMORY_REPLACE ? (file < 0 ? GUEST_ANONYMOUS : 0)
                : region.permissions & GUEST_ANONYMOUS;
            updated[used++] = (GuestRegion){{from}, to - from, guest_permissions(protection) | anonymous};
        }
        if (high > to) updated[used++] = (GuestRegion){{to}, high - to, region.permissions};
    }
    void *address = guest_memory_data(task.memory, start);
    guest_code_invalidate(start, size);
    int result;
    if (change == MEMORY_REPLACE)
        result = mmap(address, (size_t)size, darwin_protection(protection), MAP_FIXED | MAP_PRIVATE |
                      (file < 0 ? MAP_ANON : 0), file, (off_t)offset) == MAP_FAILED ? -1 : 0;
    else if (change == MEMORY_UNMAP)
        result = munmap(address, (size_t)size);
    else
        result = mprotect(address, (size_t)size, darwin_protection(protection));
    if (result) {
        int error = errno;
        free(updated);
        return -darwin_linux_errno(error);
    }
    free(task.memory->regions);
    task.memory->regions = updated;
    task.memory->region_count = used;
    return 0;
}

static int64_t guest_madvise(uint64_t start, uint64_t size, uint64_t advice) {
    if (advice != 4) return -38; // MADV_DONTNEED
    size_t mask = task.memory->page_size - 1;
    if ((start & mask) || size > SIZE_MAX - mask) return -22;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    if (guest_memory_prefix(task.memory, (GuestAddress){start}, size, GUEST_ANONYMOUS) != size)
        return -12;
    uint64_t end = start + size;
    for (size_t index = 0; index < task.memory->region_count; ++index) {
        GuestRegion region = task.memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) continue;
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        unsigned read = GUEST_READ | (task.memory->fixed_backing ? GUEST_EXEC : 0);
        int protection = (region.permissions & read ? PROT_READ : 0) |
                         (region.permissions & GUEST_WRITE ? PROT_WRITE : 0);
        // The range is private anonymous memory owned by this worker. Replace
        // it with zero-fill pages while preserving its existing access rights.
        guest_code_invalidate(from, to - from);
        if (mmap(guest_memory_data(task.memory, from), to - from, protection,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
            return -darwin_linux_errno(errno);
    }
    return 0;
}

static int64_t guest_random(const uint64_t args[6]) {
    if ((args[2] & ~UINT64_C(7)) || (args[2] & 6) == 6) return -22;
    if (!args[1]) return 0;
    size_t limit = INT32_MAX & ~(task.memory->page_size - 1);
    size_t request = args[1] < limit ? (size_t)args[1] : limit;
    size_t size = guest_memory_prefix(task.memory, (GuestAddress){args[0]}, request, GUEST_WRITE);
    if (!size) return -14;
    arc4random_buf(guest_memory_data(task.memory, args[0]), size);
    return (int64_t)size;
}

static int sample_clock(uint32_t id, int resolution, int64_t output[2]) {
    static const clockid_t clocks[] = {
        CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID,
        CLOCK_UPTIME_RAW, CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_MONOTONIC,
    };
    if (id >= sizeof(clocks) / sizeof(clocks[0])) return -22;
    int coarse = id == 5 || id == 6;
    struct timespec value;
    if (coarse && resolution) {
        value = (struct timespec){.tv_nsec = 1000000};
    } else {
        int error = resolution ? clock_getres(clocks[id], &value) : clock_gettime(clocks[id], &value);
        if (error) return -darwin_linux_errno(errno);
        if (coarse) value.tv_nsec -= value.tv_nsec % 1000000;
    }
    output[0] = value.tv_sec;
    output[1] = value.tv_nsec;
    return 0;
}

static int64_t guest_nanosleep(uint64_t request, uint64_t remainder) {
    int64_t time[2];
    if (copy_guest_value(request, time, sizeof(time), 0)) return -14;
    if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000000) return -22;
    struct timespec delay = {time[0], time[1]}, left;
    guest_code_host_block();
    pthread_mutex_unlock(task.lock);
    int status = nanosleep(&delay, &left);
    int error = errno;
    pthread_mutex_lock(task.lock);
    guest_code_host_unblock();
    if (!status) return 0;
    if (error == EINTR && remainder) {
        int64_t output[] = {left.tv_sec, left.tv_nsec};
        if (copy_guest_value(remainder, output, sizeof(output), 1)) return -14;
    }
    return -darwin_linux_errno(error);
}

static int64_t fork_guest(void) {
    if (!task.in_instance) {
        pid_t child = fork();
        if (!child) pending_signals = 0;
        return child < 0 ? -darwin_linux_errno(errno) : child;
    }
    int ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ready)) return -darwin_linux_errno(errno);
    pid_t child = fork();
    if (!child) {
        close(ready[1]);
        char byte;
        ssize_t result;
        do { result = read(ready[0], &byte, sizeof(byte)); } while (result < 0 && errno == EINTR);
        close(ready[0]);
        if (result != sizeof(byte)) _exit(125);
        pending_signals = 0;
        return 0;
    }
    int error = errno;
    close(ready[0]);
    int64_t result = child < 0 ? -darwin_linux_errno(error) :
        job_call((JobRequest){.operation = JOB_FORK, .target = child}, -1, NULL);
    if (!result) {
        char byte = 0;
        ssize_t written;
        do { written = send(ready[1], &byte, sizeof(byte), MSG_NOSIGNAL); } while (written < 0 && errno == EINTR);
        if (written != sizeof(byte)) result = -darwin_linux_errno(errno);
    }
    close(ready[1]);
    if (child > 0 && result < 0)
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    return result < 0 ? result : child;
}

static int64_t operation(GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SENDMSG || op == GUEST_RECVMSG) {
        const GuestFdResource *resource = guest_fd_get(&task.files, (int)(uint32_t)args[0]);
        if (resource && guest_socket_is_local(*resource)) return darwin_unix_message(&sockets, op, args);
    }
    if (op >= GUEST_SOCKET && op <= GUEST_RECVMSG) return guest_socket_operation(&sockets, op, args);
    int fd = (int)(uint32_t)args[0];
    switch (op) {
    case GUEST_TIMERFD_CREATE: return darwin_timerfd_create(args[0], args[1]);
    case GUEST_TIMERFD_SET: return darwin_timerfd_set(fd, args[1], args[2], args[3]);
    case GUEST_TIMERFD_GET: return darwin_timerfd_get(fd, args[1]);
    case GUEST_GETRANDOM: return guest_random(args);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY:
        return linux_clock_operation(task.memory, op, args, sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP:
        if (args[0] > 1 || args[1]) return -38;
        return guest_nanosleep(args[2], args[3]);
    case GUEST_FUTEX: return darwin_futex(task.memory, task.lock, args);
    case GUEST_YIELD:
        guest_code_host_block();
        pthread_mutex_unlock(task.lock);
        sched_yield();
        pthread_mutex_lock(task.lock);
        guest_code_host_unblock();
        return 0;
    case GUEST_PIPE: return pipe_guest(args[0], args[1]);
    case GUEST_OPENAT: return open_guest(fd, args[1], args[2], (mode_t)args[3]);
    case GUEST_UMASK: {
        mode_t previous = task.file_mask;
        task.file_mask = (mode_t)(args[0] & 0777);
        return previous;
    }
    case GUEST_MKDIRAT:
        return mutate_guest(ROOTFS_MKDIR, fd, args[1], (mode_t)args[2] & ~task.file_mask, 0, 0);
    case GUEST_UNLINKAT:
        if (args[2] && args[2] != LINUX_AT_REMOVEDIR) return -22;
        return mutate_guest(args[2] ? ROOTFS_RMDIR : ROOTFS_UNLINK, fd, args[1], 0, 0, 0);
    case GUEST_RENAMEAT:
        if (args[4]) return -22;
        return mutate_guest(ROOTFS_RENAME, fd, args[1], 0, (int)args[2], args[3]);
    case GUEST_SYMLINKAT:
        return mutate_guest(ROOTFS_SYMLINK, (int)args[1], args[2], 0, 0, args[0]);
    case GUEST_READLINKAT: return readlink_guest(fd, args[1], args[2], args[3]);
    case GUEST_FCHMOD: return chmod_guest_fd(fd, (mode_t)args[1]);
    case GUEST_FCHMODAT:
        return mutate_guest(ROOTFS_CHMOD, fd, args[1], (mode_t)args[2], 0, 0);
    case GUEST_UTIMENSAT: return set_guest_times(fd, args[1], args[2], args[3]);
    case GUEST_FSYNC: {
        const GuestFdResource *resource = guest_fd_get(&task.files, fd);
        if (!resource || darwin_path_only(*resource)) return -9;
        if (resource->kind != GUEST_FILE_NATIVE && resource->kind != GUEST_FILE_DIRECTORY) return -22;
        return fsync((int)resource->handle) ? -darwin_linux_errno(errno) : 0;
    }
    case GUEST_FSTAT: return stat_guest_fd(fd, args[1]);
    case GUEST_STATAT: return stat_guest_path(fd, args[1], args[2], args[3]);
    case GUEST_STATX: return statx_guest(fd, args[1], args[2], args[3], args[4]);
    case GUEST_ACCESSAT: return access_guest_path(fd, args[1], args[2], args[3]);
    case GUEST_CHDIR: return args[0] ? chdir_guest(-1, args[0]) : -14;
    case GUEST_FCHDIR: return chdir_guest(fd, 0);
    case GUEST_GETCWD: return getcwd_guest(args[0], args[1]);
    case GUEST_GETDENTS: return getdents_guest(fd, args[1], args[2]);
    case GUEST_LSEEK: {
        const GuestFdResource *resource = guest_fd_get(&task.files, fd);
        if (!resource || darwin_path_only(*resource)) return -9;
        if (args[2] > 2) return -22;
        if (guest_socket_resource(*resource)) return -29;
        if (darwin_event_resource(*resource)) return 0; // Linux anonymous event inodes use noop_llseek.
        int native = resource->kind == GUEST_FILE_DIRECTORY ? directory_listing(resource) : (int)resource->handle;
        if (native < 0) return native;
        off_t result = lseek(native, (off_t)args[1], (int)args[2]);
        return result < 0 ? -darwin_linux_errno(errno) : result;
    }
    case GUEST_FCNTL: return fcntl_guest(fd, args[1], args[2]);
    case GUEST_IOCTL: return guest_ioctl(fd, args[1], args[2]);
    case GUEST_MMAP: return map_guest(args);
    case GUEST_MADVISE: return guest_madvise(args[0], args[1], args[2]);
    case GUEST_MPROTECT:
        if (guest_jit_overlaps(args[0], args[1])) return -13;
        return change_guest_memory(args[0], args[1], args[2], MEMORY_PROTECT, -1, 0);
    case GUEST_MUNMAP:
        if (guest_jit_overlaps(args[0], args[1])) return guest_jit_unmap(task.memory, args[0], args[1]);
        return change_guest_memory(args[0], args[1], 0, MEMORY_UNMAP, -1, 0);
    case GUEST_MEMFD_CREATE: return guest_jit_memfd(&task.files, task.memory, args[0], args[1]);
    case GUEST_FTRUNCATE: {
        int native = darwin_guest_file(fd);
        return native >= 0 ? guest_jit_truncate(native, args[1]) : -9;
    }
    case GUEST_GETPID: return getpid();
    case GUEST_GETPPID:
        if (!task.in_instance) return getpid() == task.initial_pid ? 1 : getppid();
        return job_call((JobRequest){.operation = JOB_GET_PARENT}, -1, NULL);
    case GUEST_SETPGID: case GUEST_GETPGID: case GUEST_GETSID: case GUEST_SETSID: {
        if (!task.in_instance) return -38;
        enum GuestJobOperation operation = op == GUEST_SETPGID ? JOB_SET_GROUP :
            op == GUEST_GETPGID ? JOB_GET_GROUP : op == GUEST_GETSID ? JOB_GET_SESSION : JOB_SET_SESSION;
        return job_call((JobRequest){.operation = operation, .target = fd, .argument = (int32_t)args[1]}, -1, NULL);
    }
    case GUEST_BRK: return (int64_t)task.brk;
    case GUEST_FORK: {
        if (args[0] != 17 || args[1]) return -38; // fork-style clone with SIGCHLD
        if (darwin_event_fds_active()) return -38;
        return fork_guest();
    }
    case GUEST_EXECVE: return exec_guest(args);
    case GUEST_WAIT: return wait_guest(fd, args[1], args[2], args[3]);
    case GUEST_SIGACTION: return guest_sigaction(args[0], args[1], args[2], args[3]);
    case GUEST_SIGMASK: return guest_sigmask(args[0], args[1], args[2], args[3]);
    default: return -38;
    }
}

static uint64_t exchange_signal_mask(uint64_t mask) {
    uint64_t previous = darwin_guest_signal_mask();
    darwin_guest_inherit_signal_mask(mask);
    return previous;
}

const GuestHost darwin_guest_host = {
    .files = &task.files, .rw = rw, .writev = write_vectors, .readv = read_vectors,
    .operation = operation, .events = &darwin_fd_events, .exchange_signal_mask = exchange_signal_mask,
};
