#define _GNU_SOURCE
#include "filesystem.h"
#include "network.h"
#include "../core/dns.h"
#include "../core/socket.h"
#include "../core/abi_wire.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fs.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

LinuxFiles vmia_linux_files;

typedef struct {
    const VmTar *tar;
    const VmTarEntry *entry;
    _Atomic int64_t position;
    _Atomic unsigned flags;
    int upper_dir;
} TarFile;

static int64_t native_result(int64_t result) {
    return result == -1 ? -errno : result;
}

static int span(const LinuxFiles *fs, uint64_t address, size_t size, unsigned perms) {
    return guest_memory_access_prefix(fs->vfs.memory, (GuestAddress){address}, size, perms) == size;
}

int linux_native_fd(const GuestFdResource *file) {
    return file && file->kind == GUEST_FILE_NATIVE ? (int)file->handle : -1;
}

static void close_native(GuestFdResource file) {
    close((int)file.handle);
    free(file.metadata);
}

static GuestFdResource native_file(int fd) {
    return (GuestFdResource){.handle = (uintptr_t)fd, .kind = GUEST_FILE_NATIVE, .close = close_native};
}

int linux_files_install_native(int slot, int host, unsigned flags, const char *path) {
    int fd = fcntl(host, F_DUPFD_CLOEXEC, 3);
    if (fd < 0) return -errno;
    GuestFdResource resource = native_file(fd);
    if (path) {
        resource.metadata = strdup(path);
        if (!resource.metadata) { close(fd); return -ENOMEM; }
    }
    return guest_fd_install(&vmia_linux_files.table, slot, resource, flags);
}

int linux_files_adopt(int fd, int close_on_exec) {
    if (fd < 0) return -errno;
    return guest_fd_add(&vmia_linux_files.table, native_file(fd), close_on_exec ? GUEST_FD_CLOEXEC : 0);
}

static int adopt_path(LinuxFiles *fs, int fd, const char *path, uint64_t flags) {
    if (fd < 0) return fd;
    GuestFdResource resource = native_file(fd);
    if (path) {
        resource.metadata = strdup(path);
        if (!resource.metadata) { close(fd); return -ENOMEM; }
    }
    return guest_fd_add(&fs->table, resource, (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

static unsigned fd_flags(uint64_t flags) {
    return (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0;
}

static uint8_t tar_dirent_type(const VmTarEntry *entry) {
    if (entry->type == VM_TAR_DIR) return DT_DIR;
    if (entry->type == VM_TAR_SYMLINK) return DT_LNK;
    return DT_REG;
}

static void tar_stat(const VmTar *tar, const VmTarEntry *entry, KernelStat *out) {
    uint32_t type = entry->type == VM_TAR_DIR ? S_IFDIR :
                    entry->type == VM_TAR_SYMLINK ? S_IFLNK : S_IFREG;
    size_t size = entry->link ? strlen(entry->link) : entry->size;
    *out = (KernelStat){.dev = 1, .ino = (uint64_t)(entry - tar->entries) + 1,
        .mode = type | entry->mode, .nlink = entry->type == VM_TAR_DIR ? 2 : 1,
        .uid = entry->uid, .gid = entry->gid, .size = (int64_t)size, .blksize = 4096,
        .blocks = (int64_t)((size + 511) / 512), .mtime = {(int64_t)entry->mtime, 0},
        .atime = {(int64_t)entry->mtime, 0}, .ctime = {(int64_t)entry->mtime, 0}};
}

static int tar_file_stat(void *object, KernelStat *out) {
    TarFile *file = object;
    tar_stat(file->tar, file->entry, out);
    return 0;
}

static int64_t tar_pread(void *object, void *buf, size_t len, int64_t offset) {
    TarFile *file = object;
    const VmTarEntry *entry = file->entry;
    if (file->flags & KOPEN_PATH) return -EBADF;
    if (entry->type == VM_TAR_DIR) return -EISDIR;
    if (offset < 0) return -EINVAL;
    if ((uint64_t)offset >= entry->size) return 0;
    size_t avail = entry->size - (size_t)offset;
    if (len > avail) len = avail;
    if (len) memcpy(buf, entry->data + offset, len);
    return (int64_t)len;
}

static int64_t tar_read(void *object, void *buf, size_t len, unsigned flags) {
    (void)flags;
    TarFile *file = object;
    int64_t pos = file->position;
    for (;;) {
        int64_t result = tar_pread(file, buf, len, pos);
        if (result <= 0 || atomic_compare_exchange_weak(&file->position, &pos, pos + result)) return result;
    }
}

static int64_t tar_seek(void *object, int64_t offset, int whence) {
    TarFile *file = object;
    if (file->flags & KOPEN_PATH) return -EBADF;
    if (file->entry->type == VM_TAR_DIR && whence != SEEK_SET) return -EINVAL;
    if (file->upper_dir >= 0 && offset == 0) {
        if (lseek(file->upper_dir, 0, SEEK_SET) < 0) return -errno;
        file->position = -1;
        return 0;
    }
    int64_t old = file->position;
    for (;;) {
        int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? old : (int64_t)file->entry->size;
        int64_t next;
        if (whence < SEEK_SET || whence > SEEK_END ||
            __builtin_add_overflow(base, offset, &next) || next < 0) return -EINVAL;
        if (atomic_compare_exchange_weak(&file->position, &old, next)) return next;
    }
}

static int64_t tar_getdents(void *object, void *buf, size_t capacity) {
    TarFile *file = object;
    if (file->flags & KOPEN_PATH) return -EBADF;
    if (file->entry->type != VM_TAR_DIR) return -ENOTDIR;
    const VmTarEntry *entries = file->tar->entries;
    size_t written = 0;
    int64_t cursor = file->position;
    LinuxState *state = &vmia_linux_files.state;
    int whiteouts = linux_state_has_whiteouts(state);
    if (whiteouts < 0) return whiteouts;
    if (cursor == -1) {
        int64_t count = native_result(syscall(SYS_getdents64, file->upper_dir, buf, capacity));
        if (count) return count;
        cursor = 2 + (int64_t)file->entry->first_child;
        file->position = cursor;
    }
    for (;;) {
        uint64_t index;
        const char *name;
        if (cursor == 0) {
            index = (uint64_t)(file->entry - entries);
            name = ".";
        } else if (cursor == 1) {
            index = file->entry->parent;
            name = "..";
        } else {
            if ((uint64_t)(cursor - 2) >= file->tar->count) break;
            index = (uint64_t)(cursor - 2);
            if (!index || &entries[entries[index].parent] != file->entry) break;
            const char *slash = strrchr(entries[index].path, '/');
            name = slash ? slash + 1 : entries[index].path;
        }
        if (cursor >= 2) {
            int hidden = 0;
            if (file->upper_dir >= 0) {
                struct stat st;
                if (!fstatat(file->upper_dir, name, &st, AT_SYMLINK_NOFOLLOW)) hidden = 1;
                else if (errno != ENOENT) return written ? (int64_t)written : -errno;
            }
            if (!hidden && whiteouts) {
                char path[KERNEL_VFS_PATH_MAX];
                snprintf(path, sizeof(path), "/%s", entries[index].path);
                hidden = linux_state_hidden(state, path);
                if (hidden < 0) return written ? (int64_t)written : hidden;
            }
            if (hidden) {
                int64_t next = 2 + (int64_t)entries[index].next;
                if (atomic_compare_exchange_weak(&file->position, &cursor, next)) cursor = next;
                continue;
            }
        }
        size_t length = strlen(name);
        uint16_t size = (uint16_t)((19 + length + 1 + 7) & ~(size_t)7);
        if (size > capacity - written) return written ? (int64_t)written : -EINVAL;
        uint64_t inode = index + 1;
        int64_t next = cursor == 0 ? 1 : 2 + (int64_t)(cursor == 1 ? file->entry->first_child : entries[index].next);
        if (!atomic_compare_exchange_weak(&file->position, &cursor, next)) continue;
        unsigned char *record = (unsigned char *)buf + written;
        memset(record, 0, size);
        memcpy(record, &inode, sizeof(inode));
        memcpy(record + 8, &next, sizeof(next));
        memcpy(record + 16, &size, sizeof(size));
        record[18] = tar_dirent_type(&entries[index]);
        memcpy(record + 19, name, length);
        cursor = next;
        written += size;
    }
    return (int64_t)written;
}

static int tar_get_flags(void *object) {
    return (int)((TarFile *)object)->flags;
}

static int tar_set_flags(void *object, unsigned flags) {
    TarFile *file = object;
    if (file->flags & KOPEN_PATH) return -EBADF;
    file->flags = (file->flags & ~KOPEN_NONBLOCK) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static void close_tar(void *object) {
    TarFile *file = object;
    if (file->upper_dir >= 0) close(file->upper_dir);
    munmap(object, sizeof(TarFile));
}

static const KernelFileOps tar_ops = {
    .read = tar_read, .pread = tar_pread, .lseek = tar_seek, .getdents = tar_getdents,
    .stat = tar_file_stat, .get_flags = tar_get_flags, .set_flags = tar_set_flags, .close = close_tar,
};

const VmTarEntry *linux_tar_file(const GuestFdResource *file) {
    if (!file || file->ops != &tar_ops) return NULL;
    return ((TarFile *)file->metadata)->entry;
}

static int64_t open_tar(LinuxFiles *fs, const VmTarEntry *entry, int dir_required, uint64_t flags, int upper_dir) {
    if (dir_required && entry->type != VM_TAR_DIR) return -ENOTDIR;
    if (!(flags & KOPEN_PATH)) {
        if ((flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -EEXIST;
        if (entry->type == VM_TAR_SYMLINK) return -ELOOP;
        if ((flags & KOPEN_ACCMODE) || (flags & (KOPEN_TRUNC | KOPEN_TMPFILE_BIT))) return -EROFS;
    }
    // This is the open file description. Its offset is shared by dup and fork.
    TarFile *file = mmap(NULL, sizeof(*file), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (file == MAP_FAILED) {
        int error = -errno;
        if (upper_dir >= 0) close(upper_dir);
        return error;
    }
    file->upper_dir = upper_dir;
    file->tar = fs->tar;
    file->entry = entry;
    atomic_init(&file->position, upper_dir >= 0 ? -1 : 0);
    unsigned status = (unsigned)(flags & KOPEN_PATH ? flags & KOPEN_PATH_STATUS :
                                                       flags & (KOPEN_NONBLOCK | KOPEN_DIRECTORY));
    atomic_init(&file->flags, status);
    return guest_fd_add(&fs->table,
        (GuestFdResource){.kind = GUEST_FILE_ROOTFS, .metadata = file, .ops = &tar_ops}, fd_flags(flags));
}

static int describe_fd(GuestFdResource file, char *out, size_t capacity) {
    const VmTarEntry *entry = linux_tar_file(&file);
    if (entry) {
        int n = snprintf(out, capacity, "/%s", entry->path);
        return n >= 0 && (size_t)n < capacity ? 0 : -ENAMETOOLONG;
    }
    if (linux_native_fd(&file) < 0) return -EINVAL;
    if (file.metadata) {
        const char *guest = file.metadata;
        if (strlen(guest) >= capacity) return -ENAMETOOLONG;
        strcpy(out, guest);
        return 0;
    }
    char path[48];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", (int)file.handle);
    ssize_t n = readlink(path, out, capacity);
    if (n < 0) return -errno;
    if ((size_t)n >= capacity) return -ENAMETOOLONG;
    out[n] = 0;
    return 0;
}

static int64_t reopen_fd(GuestFdResource source, int dir_required, uint64_t flags) {
    // The callback contract returns a guest descriptor. The running worker owns a single table.
    const VmTarEntry *entry = linux_tar_file(&source);
    if (entry) return open_tar(&vmia_linux_files, entry, dir_required, flags, -1);
    int host = linux_native_fd(&source);
    if (host < 0) return KERNEL_VFS_PASSTHROUGH;
    char path[48];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", host);
    int raw = (int)kernel_open_flags_to_arch(vmia_linux_files.vfs.machine, flags);
    int fd = open(path, raw | O_CLOEXEC | (dir_required ? O_DIRECTORY : 0));
    return adopt_path(&vmia_linux_files, fd < 0 ? -errno : fd, source.metadata, flags);
}

int linux_files_init(const VmTar *tar, GuestMachine machine,
                      const GuestMemory *memory, int (*random_bytes)(void *, size_t),
                      int64_t (*pid)(void), int64_t (*ppid)(void)) {
    LinuxFiles *fs = &vmia_linux_files;
    fs->tar = tar;
    int error = linux_state_init(&fs->state);
    if (error) return error;
    strcpy(fs->cwd, vmia_tar_resolve(tar, "root") ? "/root" : "/");
    guest_fd_table_init(&fs->table);
    kernel_vfs_init(&fs->vfs, machine, KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV |
                    KERNEL_VFS_MOUNT_SYS | KERNEL_VFS_MOUNT_TMP | KERNEL_VFS_ETC_FALLBACK,
                    memory, &fs->table, random_bytes, pid, ppid);
    linux_sockets_init(memory);
    fs->vfs.describe_host_fd = describe_fd;
    if (vmia_dns_port()) {
        fs->vfs.strict_dns = 1;
        fs->vfs.resolv_conf = VMIA_DNS_RESOLV_CONF;
    }
    fs->vfs.reopen_host_fd = reopen_fd;
    fs->state.vfs = &fs->vfs;
    for (int fd = 0; fd < 3; ++fd) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (copy >= 0) guest_fd_install(&fs->table, fd, native_file(copy), 0);
    }
    return 0;
}

static int normalize_guest_path(LinuxFiles *fs, uint64_t dir, const char *raw, LinuxPathMode mode,
                                char *out, int *dir_required, int *dot_leaf) {
    char directory[KERNEL_VFS_PATH_MAX];
    if (!raw[0]) return -ENOENT;
    const char *cwd = fs->cwd;
    if (raw[0] != '/' && (int32_t)dir != KERNEL_AT_FDCWD) {
        const GuestFdResource *resource = guest_fd_get(&fs->table, (int32_t)dir);
        if (!resource) return -EBADF;
        const VmTarEntry *entry = linux_tar_file(resource);
        if (entry && entry->type == VM_TAR_DIR) {
            snprintf(directory, sizeof(directory), "/%s", entry->path);
        } else if (linux_native_fd(resource) >= 0 && resource->metadata) {
            struct stat st;
            if (fstat(linux_native_fd(resource), &st)) return -errno;
            if (!S_ISDIR(st.st_mode)) return -ENOTDIR;
            strcpy(directory, resource->metadata);
        } else if (kernel_vfs_dir_path(*resource, directory, sizeof(directory))) {
            return -ENOTDIR;
        }
        cwd = directory;
    }
    if (dot_leaf) *dot_leaf = kernel_vfs_dot_leaf(raw);
    return linux_state_normalize_path(&fs->state, fs->tar, cwd, raw, mode, out, dir_required);
}

static int linux_path_argument(LinuxFiles *fs, uint64_t dir, uint64_t address, LinuxPathMode mode,
                                char *out, int *dir_required, int *dot_leaf) {
    char raw[KERNEL_VFS_PATH_MAX];
    if (guest_copy_string(fs->vfs.memory, address, raw, sizeof(raw))) return -EFAULT;
    return normalize_guest_path(fs, dir, raw, mode, out, dir_required, dot_leaf);
}

int linux_path(LinuxFiles *fs, uint64_t dir, uint64_t address, char *out, int *dir_required) {
    return linux_path_argument(fs, dir, address, LINUX_PATH_NORMAL, out, dir_required, NULL);
}

static int64_t stat_native(int native, KernelStat *out) {
    struct stat st;
    if (fstat(native, &st)) return -errno;
    *out = (KernelStat){.dev = st.st_dev, .ino = st.st_ino, .nlink = st.st_nlink, .mode = st.st_mode,
        .uid = st.st_uid, .gid = st.st_gid, .rdev = st.st_rdev,
        .size = st.st_size, .blksize = st.st_blksize, .blocks = st.st_blocks,
        .atime = {st.st_atim.tv_sec, st.st_atim.tv_nsec}, .mtime = {st.st_mtim.tv_sec, st.st_mtim.tv_nsec},
        .ctime = {st.st_ctim.tv_sec, st.st_ctim.tv_nsec}, .dev_major = major(st.st_dev),
        .dev_minor = minor(st.st_dev), .rdev_major = major(st.st_rdev), .rdev_minor = minor(st.st_rdev)};
    return 0;
}

static int64_t stat_fd(LinuxFiles *fs, int fd, KernelStat *out) {
    const GuestFdResource *file = guest_fd_get(&fs->table, fd);
    if (!file) return -EBADF;
    if (file->ops && file->ops->stat) return file->ops->stat(file->metadata, out);
    int native = guest_socket_resource(*file) ? (int)guest_socket_handle(*file) : linux_native_fd(file);
    if (native < 0) return -EBADF;
    int64_t result = stat_native(native, out);
    if (!result && file->metadata) { out->uid = guest_effective_uid(); out->gid = guest_effective_gid(); }
    return result;
}

static int follow_link_retry(LinuxFiles *fs, const char *path, int nofollow, char *resolved,
                             int *target_directory) {
    int error = linux_state_follow_links(&fs->state, fs->tar, path, nofollow, resolved, target_directory);
    if (error) return error;
    return strcmp(path, resolved) ? 0 : -ELOOP;
}

static int64_t stat_path_once(LinuxFiles *fs, const char *path, int nofollow, KernelStat *out) {
    int64_t result = kernel_vfs_try_stat(&fs->vfs, path, nofollow, out);
    if (result != KERNEL_VFS_PASSTHROUGH) return result;
    LinuxPath resolved;
    result = linux_state_resolve(&fs->state, fs->tar, path, nofollow, &resolved);
    if (result && result != -ENOENT) return result;
    if (!result && strcmp(path, resolved.path)) {
        int64_t virtual = kernel_vfs_try_stat(&fs->vfs, resolved.path, nofollow, out);
        if (virtual != KERNEL_VFS_PASSTHROUGH) return virtual;
    }
    if (!result && resolved.upper) {
        int fd = linux_state_open(&fs->state, resolved.path, O_PATH | O_NOFOLLOW, 0);
        if (fd < 0) return fd;
        result = stat_native(fd, out);
        close(fd);
        if (!result) { out->uid = guest_effective_uid(); out->gid = guest_effective_gid(); }
        return result;
    }
    if (!result && resolved.lower) {
        tar_stat(fs->tar, resolved.lower, out);
        return 0;
    }
    if (!result && resolved.masked) return -ENOENT;
    result = kernel_vfs_try_etc_fallback_stat(&fs->vfs, path, out);
    return result == KERNEL_VFS_PASSTHROUGH ? -ENOENT : result;
}

static int64_t stat_path(LinuxFiles *fs, const char *path, int nofollow, KernelStat *out) {
    int64_t result = stat_path_once(fs, path, nofollow, out);
    if (result != -ELOOP) return result;
    char resolved[KERNEL_VFS_PATH_MAX];
    int directory;
    int error = follow_link_retry(fs, path, nofollow, resolved, &directory);
    if (error) return error;
    result = stat_path_once(fs, resolved, nofollow, out);
    return !result && directory && !S_ISDIR(out->mode) ? -ENOTDIR : result;
}

static int64_t file_stat(LinuxFiles *fs, GuestOperation op, const uint64_t args[6]) {
    uint64_t address = op == GUEST_FSTAT ? args[1] : op == GUEST_STATAT ? args[2] : args[4];
    uint64_t flags = op == GUEST_STATX ? args[2] : op == GUEST_STATAT ? args[3] : 0;
    size_t len = op == GUEST_STATX ? sizeof(LinuxStatx) : fs->vfs.machine == GUEST_AARCH64
                                ? sizeof(LinuxStatAArch64) : sizeof(LinuxStatX86_64);
    if (!span(fs, address, len, GUEST_WRITE)) return -EFAULT;
    char path[KERNEL_VFS_PATH_MAX];
    KernelStat st;
    int64_t result;
    if (op == GUEST_FSTAT) {
        result = stat_fd(fs, (int32_t)args[0], &st);
    } else {
        int empty = (flags & KERNEL_AT_EMPTY_PATH) && (!args[1] ||
            (span(fs, args[1], 1, GUEST_READ) && !*(const char *)(uintptr_t)args[1]));
        if (empty && (int32_t)args[0] != KERNEL_AT_FDCWD) {
            result = stat_fd(fs, (int32_t)args[0], &st);
        } else {
            int dir_required = 0;
            if (!empty && (result = linux_path(fs, args[0], args[1], path, &dir_required))) return result;
            result = stat_path(fs, empty ? fs->cwd : path, !dir_required && (flags & KERNEL_AT_SYMLINK_NOFOLLOW), &st);
            if (!result && dir_required && !S_ISDIR(st.mode)) return -ENOTDIR;
        }
    }
    if (result) return result;
    union { LinuxStatAArch64 arm; LinuxStatX86_64 x86; LinuxStatx statx; } wire;
    if (op == GUEST_STATX) abi_encode_statx(&st, &wire.statx);
    else if (fs->vfs.machine == GUEST_AARCH64) abi_encode_stat_aarch64(&st, &wire.arm);
    else abi_encode_stat_x86_64(&st, &wire.x86);
    memcpy((void *)(uintptr_t)address, &wire, len);
    return 0;
}

int64_t linux_file_rw(GuestFdResource file, GuestAddress start, size_t size, int writing) {
    void *buf = (void *)(uintptr_t)start.value;
    if (file.ops) {
        unsigned flags = file.ops->get_flags ? (unsigned)file.ops->get_flags(file.metadata) : 0;
        if (writing && file.ops->write) return file.ops->write(file.metadata, buf, size, flags);
        if (!writing && file.ops->read) return file.ops->read(file.metadata, buf, size, flags);
        return -EBADF;
    }
    int fd = linux_native_fd(&file);
    if (fd < 0) return -EBADF;
    return native_result(writing ? write(fd, buf, size) : read(fd, buf, size));
}

int64_t linux_files_pipe(LinuxFiles *fs, uint64_t address, uint64_t flags) {
    if (!span(fs, address, 2 * sizeof(int), GUEST_WRITE)) return -EFAULT;
    if (flags & ~(uint64_t)(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;
    int fds[2];
    if (pipe2(fds, (int)flags | O_CLOEXEC)) return -errno;
    int first = guest_fd_add(&fs->table, native_file(fds[0]), fd_flags(flags));
    if (first < 0) { close(fds[1]); return first; }
    int second = guest_fd_add(&fs->table, native_file(fds[1]), fd_flags(flags));
    if (second < 0) { guest_fd_close(&fs->table, first); return second; }
    int pair[] = {first, second};
    memcpy((void *)(uintptr_t)address, pair, sizeof(pair));
    return 0;
}

int64_t linux_files_memfd(LinuxFiles *fs, uint64_t address, uint64_t flags) {
    char name[250];
    if (guest_copy_string(fs->vfs.memory, address, name, sizeof(name))) return -EFAULT;
    int fd = memfd_create(name, (unsigned)flags);
    return fd < 0 ? -errno : guest_fd_add(&fs->table, native_file(fd), (flags & 1) ? GUEST_FD_CLOEXEC : 0);
}

static int64_t open_path_once(LinuxFiles *fs, const char *path, int dir_required, uint64_t flags, unsigned mode) {
    int64_t result = kernel_vfs_try_open(&fs->vfs, path, dir_required, flags, mode);
    if (result != KERNEL_VFS_PASSTHROUGH) return result;
    int exclusive = (flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL);
    int directory = dir_required || (flags & KOPEN_DIRECTORY);
    LinuxPath file;
    result = linux_state_resolve(&fs->state, fs->tar, path,
                                 !dir_required && (exclusive || (flags & KOPEN_NOFOLLOW)), &file);
    if (result) return result;
    if (strcmp(path, file.path)) {
        result = kernel_vfs_try_open(&fs->vfs, file.path, dir_required, flags, mode);
        if (result != KERNEL_VFS_PASSTHROUGH) return result;
    }
    if (file.mode && exclusive) return -EEXIST;
    if (file.mode && directory && !S_ISDIR(file.mode)) return -ENOTDIR;
    int change = !(flags & KOPEN_PATH) &&
                 (flags & (KOPEN_ACCMODE | KOPEN_TRUNC | KOPEN_TMPFILE_BIT | KOPEN_CREAT));
    if (change) {
        if (S_ISDIR(file.mode) && !(flags & KOPEN_TMPFILE_BIT) &&
            (flags & (KOPEN_ACCMODE | KOPEN_TRUNC | KOPEN_CREAT))) return -EISDIR;
        if (!file.mode && !(flags & KOPEN_CREAT)) return -ENOENT;
        if (S_ISLNK(file.mode)) return -ELOOP;
        result = linux_state_prepare(&fs->state, fs->tar, &file, (flags & KOPEN_TRUNC) != 0);
        if (result) return result;
    }
    if (file.upper || change) {
        int native = (int)kernel_open_flags_to_arch(fs->vfs.machine, flags);
        if (!(flags & KOPEN_PATH)) native |= O_NOFOLLOW | (directory ? O_DIRECTORY : 0);
        int fd = linux_state_open(&fs->state, file.path, native,
                                  (flags & (KOPEN_CREAT | KOPEN_TMPFILE_BIT)) ? mode & 0777u : 0);
        if (fd < 0) return fd;
        if (dir_required && (flags & KOPEN_PATH) && !(flags & KOPEN_DIRECTORY)) {
            // A trailing slash requires a directory without adding a status flag.
            struct stat st;
            int error = fstat(fd, &st) ? -errno : S_ISDIR(st.st_mode) ? 0 : -ENOTDIR;
            if (error) { close(fd); return error; }
        }
        if (!change && !(flags & KOPEN_PATH) && S_ISDIR(file.mode) &&
            file.lower && file.lower->type == VM_TAR_DIR)
            return open_tar(fs, file.lower, directory, flags, fd);
        return adopt_path(fs, fd, file.path, flags);
    }
    if (file.lower) return open_tar(fs, file.lower, directory, flags, -1);
    if (file.masked) return -ENOENT;
    result = kernel_vfs_try_etc_fallback_open(&fs->vfs, path, flags);
    return result == KERNEL_VFS_PASSTHROUGH ? -ENOENT : result;
}

static int64_t open_path(LinuxFiles *fs, const char *path, int dir_required, uint64_t flags, unsigned mode) {
    flags = kernel_open_request_flags(flags);
    int64_t result = open_path_once(fs, path, dir_required, flags, mode);
    if (result != -ELOOP) return result;

    // Tmpfs reports a link before opening it so the normal resolver can cross mounts.
    int exclusive = (flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL);
    int nofollow = !dir_required && (exclusive || (flags & KOPEN_NOFOLLOW));
    char resolved[KERNEL_VFS_PATH_MAX];
    int target_directory;
    int error = follow_link_retry(fs, path, nofollow, resolved, &target_directory);
    if (error) return error;
    return open_path_once(fs, resolved, dir_required || target_directory, flags, mode);
}

static int64_t file_getdents(const GuestFdResource *file, void *buf, size_t size) {
    if (file->ops && file->ops->getdents) return file->ops->getdents(file->metadata, buf, size);
    int fd = linux_native_fd(file);
    return fd < 0 ? -ENOTDIR : native_result(syscall(SYS_getdents64, fd, buf, size));
}

static int directory_empty(LinuxFiles *fs, const char *path) {
    int64_t fd = open_path(fs, path, 1, KOPEN_DIRECTORY, 0);
    if (fd < 0) return (int)fd;
    const GuestFdResource *file = guest_fd_get(&fs->table, (int)fd);
    char records[1024];
    int result = 0;
    while (!result) {
        int64_t count = file_getdents(file, records, sizeof(records));
        if (count <= 0) { result = (int)count; break; }
        for (size_t pos = 0; pos < (size_t)count;) {
            uint16_t size;
            memcpy(&size, records + pos + 16, sizeof(size));
            const char *name = records + pos + 19;
            if (strcmp(name, ".") && strcmp(name, "..")) { result = -ENOTEMPTY; break; }
            pos += size;
        }
    }
    guest_fd_close(&fs->table, (int)fd);
    return result;
}

static int64_t remove_resolved(LinuxFiles *fs, const LinuxPath *file, uint64_t flags) {
    if (!file->mode) return -ENOENT;
    int directory = (flags & AT_REMOVEDIR) != 0;
    if (directory && !S_ISDIR(file->mode)) return -ENOTDIR;
    if (!directory && S_ISDIR(file->mode)) return -EISDIR;
    if (file->lower && directory) {
        int error = directory_empty(fs, file->path);
        if (error) return error;
    }
    int marker = file->lower ? linux_state_whiteout(&fs->state, file->path) : 0;
    if (marker < 0) return marker;
    if (!file->upper) return marker ? 0 : -ENOENT;
    const char *leaf;
    int parent = linux_state_parent(&fs->state, fs->tar, file->path, 0, &leaf);
    int64_t result = parent;
    if (parent >= 0) {
        result = native_result(unlinkat(parent, leaf, (int)flags));
        close(parent);
    }
    if (result && marker > 0) linux_state_cancel_whiteout(&fs->state, file->path);
    return result;
}

static int64_t remove_path(LinuxFiles *fs, const LinuxPath *file, uint64_t flags) {
    if (flags & ~(uint64_t)AT_REMOVEDIR) return -EINVAL;
    if (!strcmp(file->path, "/") || !strcmp(file->path, "/root")) return -EBUSY;
    if (!file->lower) return remove_resolved(fs, file, flags);
    int lock = linux_state_lock_whiteouts(&fs->state);
    if (lock < 0) return lock;
    LinuxPath current;
    int64_t result = linux_state_resolve(&fs->state, fs->tar, file->path, 1, &current);
    if (!result) result = remove_resolved(fs, &current, flags);
    close(lock);
    return result;
}

static int64_t readlink_fd(LinuxFiles *fs, int fd, char *target, size_t capacity) {
    if (fd == KERNEL_AT_FDCWD) return -ENOENT;
    const GuestFdResource *file = guest_fd_get(&fs->table, fd);
    if (!file) return -EBADF;
    int native = linux_native_fd(file);
    if (native >= 0) return native_result(readlinkat(native, "", target, capacity));
    int64_t virtual = kernel_vfs_try_readlink_fd(*file, target, capacity);
    if (virtual != KERNEL_VFS_PASSTHROUGH) return virtual;
    const VmTarEntry *entry = linux_tar_file(file);
    if (!entry || entry->type != VM_TAR_SYMLINK) return -ENOENT;
    size_t length = strlen(entry->link);
    if (length > capacity) length = capacity;
    memcpy(target, entry->link, length);
    return (int64_t)length;
}

static int64_t readlink_path_once(LinuxFiles *fs, const char *path, char *target, size_t capacity) {
    int64_t result = kernel_vfs_try_readlink(&fs->vfs, path, target, capacity);
    if (result != KERNEL_VFS_PASSTHROUGH) return result;
    LinuxPath file;
    result = linux_state_resolve(&fs->state, fs->tar, path, 1, &file);
    if (result) return result;
    if (strcmp(path, file.path)) {
        result = kernel_vfs_try_readlink(&fs->vfs, file.path, target, capacity);
        if (result != KERNEL_VFS_PASSTHROUGH) return result;
    }
    if (!file.mode) return -ENOENT;
    if (!S_ISLNK(file.mode)) return -EINVAL;
    if (file.upper) {
        int fd = linux_state_open(&fs->state, file.path, O_PATH | O_NOFOLLOW, 0);
        if (fd < 0) return fd;
        result = native_result(readlinkat(fd, "", target, capacity));
        close(fd);
        return result;
    }
    size_t size = strlen(file.lower->link);
    if (size > capacity) size = capacity;
    memcpy(target, file.lower->link, size);
    return (int64_t)size;
}

static int64_t readlink_path(LinuxFiles *fs, const char *path, int dir_required, char *target, size_t capacity) {
    if (dir_required) {
        // A trailing slash resolves the final link as a directory lookup.
        KernelStat st;
        int64_t result = stat_path(fs, path, 0, &st);
        return result ? result : S_ISDIR(st.mode) ? -EINVAL : -ENOTDIR;
    }
    int64_t result = readlink_path_once(fs, path, target, capacity);
    if (result != -ELOOP) return result;
    char resolved[KERNEL_VFS_PATH_MAX];
    int error = follow_link_retry(fs, path, 1, resolved, NULL);
    if (error) return error;
    return readlink_path_once(fs, resolved, target, capacity);
}

static int64_t readlink_operation(LinuxFiles *fs, const uint64_t args[6]) {
    int32_t capacity = (int32_t)args[3];
    if (capacity <= 0) return -EINVAL;
    char raw[KERNEL_VFS_PATH_MAX], target[KERNEL_VFS_PATH_MAX];
    int error = guest_copy_string(fs->vfs.memory, args[1], raw, sizeof(raw));
    if (error) return error;
    int64_t result;
    if (!raw[0]) {
        result = readlink_fd(fs, (int32_t)args[0], target, sizeof(target));
    } else {
        char path[KERNEL_VFS_PATH_MAX];
        int dir_required;
        error = normalize_guest_path(fs, args[0], raw, LINUX_PATH_NORMAL, path, &dir_required, NULL);
        if (error) return error;
        result = readlink_path(fs, path, dir_required, target, sizeof(target));
    }
    if (result < 0) return result;
    size_t length = result < capacity ? (size_t)result : (size_t)capacity;
    if (!span(fs, args[2], length, GUEST_WRITE)) return -EFAULT;
    memcpy((void *)(uintptr_t)args[2], target, length);
    return (int64_t)length;
}

static int64_t path_operation(LinuxFiles *fs, GuestOperation op, const uint64_t args[6]) {
    char path[KERNEL_VFS_PATH_MAX];
    int dir_required;
    int dot_leaf = 0;
    LinuxPathMode mode = op == GUEST_MKDIRAT || op == GUEST_UNLINKAT ? LINUX_PATH_PARENTS : LINUX_PATH_NORMAL;
    int64_t result = linux_path_argument(fs, args[0], args[1], mode, path, &dir_required,
                                         op == GUEST_UNLINKAT ? &dot_leaf : NULL);
    if (result) return result;
    if (dot_leaf) return kernel_vfs_unlink_dot(dot_leaf, (args[2] & KERNEL_AT_REMOVEDIR) != 0);
    switch (op) {
    case GUEST_OPENAT:
        return open_path(fs, path, dir_required, args[2], (unsigned)args[3]);
    case GUEST_ACCESSAT: {
        KernelStat st;
        if (args[2] & ~UINT64_C(7)) return -EINVAL;
        result = stat_path(fs, path, !dir_required && (args[3] & KERNEL_AT_SYMLINK_NOFOLLOW), &st);
        if (result) return result;
        if (dir_required && !S_ISDIR(st.mode)) return -ENOTDIR;
        return kernel_vfs_check_access(&st, (unsigned)args[2]);
    }
    case GUEST_CHDIR: {
        KernelStat st;
        result = stat_path(fs, path, 0, &st);
        if (result) return result;
        if (!S_ISDIR(st.mode)) return -ENOTDIR;
        LinuxPath directory;
        result = linux_state_resolve(&fs->state, fs->tar, path, 0, &directory);
        strcpy(fs->cwd, result || !directory.mode ? path : directory.path);
        return 0;
    }
    case GUEST_MKDIRAT:
        result = kernel_vfs_try_mkdir(&fs->vfs, path, (uint32_t)args[2]);
        break;
    case GUEST_UNLINKAT:
        result = kernel_vfs_try_unlink(&fs->vfs, path, (args[2] & KERNEL_AT_REMOVEDIR) != 0, dir_required);
        break;
    default:
        result = KERNEL_VFS_PASSTHROUGH;
        break;
    }
    if (result != KERNEL_VFS_PASSTHROUGH) return result;
    LinuxPath file;
    int nofollow = op == GUEST_MKDIRAT || op == GUEST_UNLINKAT ||
                   (op == GUEST_UTIMENSAT && (args[3] & AT_SYMLINK_NOFOLLOW));
    result = linux_state_resolve(&fs->state, fs->tar, path, nofollow, &file);
    if (result) return result;
    if (op == GUEST_UNLINKAT) {
        if (dir_required && file.mode && !S_ISDIR(file.mode)) return -ENOTDIR;
        return remove_path(fs, &file, args[2]);
    }
    if (op == GUEST_MKDIRAT) {
        if (file.mode) return -EEXIST;
        const char *leaf;
        int parent = linux_state_parent(&fs->state, fs->tar, file.path, 1, &leaf);
        if (parent < 0) return parent;
        result = native_result(mkdirat(parent, leaf, (mode_t)args[2] & 0777u));
        close(parent);
        return result;
    }
    if (!file.mode) return -ENOENT;
    if (op == GUEST_FCHMODAT || op == GUEST_UTIMENSAT) {
        const struct timespec *times = (const void *)(uintptr_t)args[2];
        if (op == GUEST_UTIMENSAT && times && !span(fs, args[2], 2 * sizeof(*times), GUEST_READ)) return -EFAULT;
        result = linux_state_prepare(&fs->state, fs->tar, &file, 0);
        if (result) return result;
        if (op == GUEST_FCHMODAT) {
            int fd = linux_state_open(&fs->state, file.path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW, 0);
            if (fd < 0) return fd;
            result = native_result(fchmod(fd, (mode_t)args[2] & 0777u));
            close(fd);
            return result;
        }
        const char *leaf;
        int parent = linux_state_parent(&fs->state, fs->tar, file.path, 0, &leaf);
        if (parent < 0) return parent;
        result = native_result(utimensat(parent, leaf, times, AT_SYMLINK_NOFOLLOW));
        close(parent);
        return result;
    }
    return -ENOSYS;
}

static int64_t rename_at(int src, const char *old_leaf, int dst, const char *leaf, KernelRename request) {
    char old_directory[NAME_MAX + 2], new_directory[NAME_MAX + 2];
    if (request.source_directory) {
        if ((size_t)snprintf(old_directory, sizeof(old_directory), "%s/", old_leaf) >= sizeof(old_directory))
            return -ENAMETOOLONG;
        old_leaf = old_directory;
    }
    if (request.target_directory) {
        if ((size_t)snprintf(new_directory, sizeof(new_directory), "%s/", leaf) >= sizeof(new_directory))
            return -ENAMETOOLONG;
        leaf = new_directory;
    }
    return native_result(syscall(SYS_renameat2, src, old_leaf, dst, leaf, request.flags));
}

static int64_t rename_resolved(LinuxFiles *fs, const LinuxPath *from, const LinuxPath *to, KernelRename request) {
    uint64_t flags = request.flags;
    int64_t result = kernel_vfs_check_rename(request, from->mode, to->mode);
    if (result) return result;
    if (!strcmp(from->path, to->path)) return 0;
    if (!strcmp(from->path, "/") || !strcmp(from->path, "/root") ||
        !strcmp(to->path, "/") || !strcmp(to->path, "/root")) return -EBUSY;
    int source_dir = S_ISDIR(from->mode), target_dir = S_ISDIR(to->mode);
    if (source_dir && from->lower) return -EXDEV;
    if (flags & RENAME_EXCHANGE) {
        if (from->lower || to->lower) return -EXDEV;
    } else if (to->mode && source_dir != target_dir) {
        return source_dir ? -ENOTDIR : -EISDIR;
    }
    int mask_target = source_dir && to->lower;
    int old_marker = 0, new_marker = 0;
    result = mask_target ? directory_empty(fs, to->path) : 0;
    if (!result && mask_target) result = linux_state_prepare(&fs->state, fs->tar, to, 0);
    if (result) goto done;
    const char *old_leaf, *leaf;
    result = linux_state_prepare(&fs->state, fs->tar, from, 0);
    if (result) goto done;
    int src = linux_state_parent(&fs->state, fs->tar, from->path, 0, &old_leaf);
    if (src < 0) { result = src; goto done; }
    int dst = linux_state_parent(&fs->state, fs->tar, to->path, 1, &leaf);
    result = dst < 0 ? dst : 0;
    // Record both masks before rename. Existing upper entries win, so a
    // restart between the two steps still resolves the old name correctly.
    if (!result && from->lower) {
        old_marker = linux_state_whiteout(&fs->state, from->path);
        if (old_marker < 0) result = old_marker;
    }
    if (!result && mask_target) {
        new_marker = linux_state_whiteout(&fs->state, to->path);
        if (new_marker < 0) result = new_marker;
    }
    if (!result) result = rename_at(src, old_leaf, dst, leaf, request);
    if (dst >= 0) close(dst);
    close(src);
done:
    if (result && old_marker > 0) linux_state_cancel_whiteout(&fs->state, from->path);
    if (result && new_marker > 0) linux_state_cancel_whiteout(&fs->state, to->path);
    return result;
}

static int64_t rename_paths(LinuxFiles *fs, const LinuxPath *from, const LinuxPath *to, KernelRename request) {
    if (!from->lower && (!S_ISDIR(from->mode) || !to->lower))
        return rename_resolved(fs, from, to, request);
    int lock = linux_state_lock_whiteouts(&fs->state);
    if (lock < 0) return lock;
    LinuxPath current_from, current_to;
    int64_t result = linux_state_resolve(&fs->state, fs->tar, from->path, 1, &current_from);
    if (!result) result = linux_state_resolve(&fs->state, fs->tar, to->path, 1, &current_to);
    if (!result) result = rename_resolved(fs, &current_from, &current_to, request);
    close(lock);
    return result;
}

static int64_t two_paths(LinuxFiles *fs, GuestOperation op, const uint64_t args[6]) {
    char destination[KERNEL_VFS_PATH_MAX];
    uint64_t dir = op == GUEST_SYMLINKAT ? args[1] : args[2];
    uint64_t addr = op == GUEST_SYMLINKAT ? args[2] : args[3];
    KernelRename rename = {.flags = args[4]};
    int target_dot = 0, source_dot = 0;
    int renaming = op == GUEST_RENAMEAT;
    if (renaming && !kernel_vfs_valid_rename_flags(rename.flags)) return -EINVAL;
    if (op == GUEST_LINKAT && (args[4] & ~((uint64_t)KERNEL_AT_SYMLINK_FOLLOW))) return -EINVAL;
    int error = linux_path_argument(fs, dir, addr, LINUX_PATH_PARENTS, destination, &rename.target_directory,
                                     renaming ? &target_dot : NULL);
    if (error) return error;
    char source[KERNEL_VFS_PATH_MAX];
    if (op == GUEST_SYMLINKAT)
        error = guest_copy_string(fs->vfs.memory, args[0], source, sizeof(source));
    else {
        LinuxPathMode mode = renaming ? LINUX_PATH_PARENTS :
            (args[4] & KERNEL_AT_SYMLINK_FOLLOW) ? LINUX_PATH_FOLLOW : LINUX_PATH_LINK_SOURCE;
        error = linux_path_argument(fs, args[0], args[1], mode, source, &rename.source_directory,
                                     renaming ? &source_dot : NULL);
    }
    if (error) return error;
    if (source_dot || target_dot) return -EBUSY;
    int64_t result;
    if (renaming) result = kernel_vfs_try_rename(&fs->vfs, source, destination, rename);
    else if (op == GUEST_SYMLINKAT)
        result = kernel_vfs_try_symlink(&fs->vfs, source, destination, rename.target_directory);
    else result = kernel_vfs_try_link(&fs->vfs, source, destination, rename.source_directory, rename.target_directory);
    if (result != KERNEL_VFS_PASSTHROUGH) return result;
    LinuxPath to, from;
    error = linux_state_resolve(&fs->state, fs->tar, destination, 1, &to);
    if (error) return error;
    if (to.mode && op != GUEST_RENAMEAT) return -EEXIST;
    int src = -1;
    const char *old_leaf;
    if (op != GUEST_SYMLINKAT) {
        error = linux_state_resolve(&fs->state, fs->tar, source, 1, &from);
        if (error) return error;
        if (renaming) return rename_paths(fs, &from, &to, rename);
        if (!from.mode) return -ENOENT;
        if (rename.source_directory && !S_ISDIR(from.mode)) return -ENOTDIR;
        if (rename.target_directory) return -ENOENT;
        if (S_ISDIR(from.mode)) return -EPERM;
        error = linux_state_prepare(&fs->state, fs->tar, &from, 0);
        if (error) return error;
        src = linux_state_parent(&fs->state, fs->tar, from.path, 0, &old_leaf);
        if (src < 0) return src;
    } else if (!source[0] || rename.target_directory) return -ENOENT;
    const char *leaf;
    int dst = linux_state_parent(&fs->state, fs->tar, to.path, 1, &leaf);
    result = dst;
    if (dst >= 0) {
        if (op == GUEST_SYMLINKAT) result = native_result(symlinkat(source, dst, leaf));
        else result = native_result(linkat(src, old_leaf, dst, leaf, 0));
        close(dst);
    }
    if (src >= 0) close(src);
    return result;
}

static int64_t filesystem_status(LinuxFiles *fs, GuestOperation op, const uint64_t args[6]) {
    LinuxStatfs wire;
    if (!span(fs, args[1], sizeof(wire), GUEST_WRITE)) return -EFAULT;
    int fd = -1;
    KernelStatfs info;
    int64_t result = KERNEL_VFS_PASSTHROUGH;
    if (op == GUEST_FSTATFS) {
        const GuestFdResource *file = guest_fd_get(&fs->table, (int32_t)args[0]);
        if (!file) return -EBADF;
        if (file->ops && file->ops->statfs) result = file->ops->statfs(file->metadata, &info);
        else fd = linux_native_fd(file);
    } else {
        char path[KERNEL_VFS_PATH_MAX];
        int error = linux_path(fs, KERNEL_AT_FDCWD, args[0], path, NULL);
        if (error) return error;
        result = kernel_vfs_try_statfs(&fs->vfs, path, &info);
        if (result == KERNEL_VFS_PASSTHROUGH) {
            KernelStat entry;
            error = (int)stat_path(fs, path, 0, &entry);
            if (error) return error;
        }
    }
    if (result == KERNEL_VFS_PASSTHROUGH) {
        struct statfs native;
        if (fd >= 0 ? fstatfs(fd, &native) : statfs("/proc/self/exe", &native)) return -errno;
        info = (KernelStatfs){.f_type = native.f_type, .f_bsize = native.f_bsize, .f_blocks = native.f_blocks,
            .f_bfree = native.f_bfree, .f_bavail = native.f_bavail, .f_files = native.f_files,
            .f_ffree = native.f_ffree, .f_namelen = native.f_namelen, .f_frsize = native.f_frsize,
            .f_flags = native.f_flags};
        memcpy(info.f_fsid, &native.f_fsid, sizeof(info.f_fsid));
    } else if (result) return result;
    abi_encode_statfs(&info, &wire);
    memcpy((void *)(uintptr_t)args[1], &wire, sizeof(wire));
    return 0;
}

int64_t linux_file_operation(LinuxFiles *fs, GuestOperation op, const uint64_t args[6]) {
    switch (op) {
    case GUEST_STATFS: case GUEST_FSTATFS:
        return filesystem_status(fs, op, args);
    case GUEST_STATAT: case GUEST_FSTAT: case GUEST_STATX:
        return file_stat(fs, op, args);
    case GUEST_CHDIR:
        return path_operation(fs, op, (uint64_t[6]){(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0]});
    case GUEST_READLINKAT: return readlink_operation(fs, args);
    case GUEST_OPENAT: case GUEST_ACCESSAT: case GUEST_MKDIRAT: case GUEST_UNLINKAT:
    case GUEST_FCHMODAT: case GUEST_UTIMENSAT:
        return path_operation(fs, op, args);
    case GUEST_RENAMEAT: case GUEST_SYMLINKAT: case GUEST_LINKAT:
        return two_paths(fs, op, args);
    case GUEST_GETCWD: {
        size_t len = strlen(fs->cwd) + 1;
        if (args[1] < len) return -ERANGE;
        if (!span(fs, args[0], len, GUEST_WRITE)) return -EFAULT;
        memcpy((void *)(uintptr_t)args[0], fs->cwd, len);
        return (int64_t)len;
    }
    default: break;
    }
    const GuestFdResource *file = guest_fd_get(&fs->table, (int32_t)args[0]);
    if (!file) return -EBADF;
    const KernelFileOps *ops = file->ops;
    void *object = file->metadata;
    int fd = linux_native_fd(file);
    void *buf = (void *)(uintptr_t)args[1];
    switch (op) {
    case GUEST_PREAD:
        if (ops && ops->pread) return ops->pread(object, buf, (size_t)args[2], (int64_t)args[3]);
        return fd < 0 ? -ESPIPE : native_result(pread(fd, buf, (size_t)args[2], (off_t)args[3]));
    case GUEST_PWRITE:
        if (ops && ops->pwrite) return ops->pwrite(object, buf, (size_t)args[2], (int64_t)args[3]);
        return fd < 0 ? -EBADF : native_result(pwrite(fd, buf, (size_t)args[2], (off_t)args[3]));
    case GUEST_LSEEK:
        if (ops && ops->lseek) return ops->lseek(object, (int64_t)args[1], (int)args[2]);
        return fd < 0 ? -ESPIPE : native_result(lseek(fd, (off_t)args[1], (int)args[2]));
    case GUEST_GETDENTS:
        if (!span(fs, args[1], (size_t)args[2], GUEST_WRITE)) return -EFAULT;
        return file_getdents(file, buf, (size_t)args[2]);
    case GUEST_FCNTL:
        if (guest_socket_resource(*file))
            return guest_socket_fcntl(*file, (unsigned)args[1], args[2]);
        if (args[1] == F_GETFL && ops && ops->get_flags) return ops->get_flags(object);
        if (args[1] == F_SETFL && ops && ops->set_flags) return ops->set_flags(object, (unsigned)args[2]);
        if (fd < 0) return -EINVAL;
        if (args[1] == F_GETFL) {
            int flags = fcntl(fd, F_GETFL);
            return flags < 0 ? -errno : (int64_t)kernel_open_flags_from_arch(fs->vfs.machine, (unsigned)flags);
        }
        if (args[1] == F_SETFL)
            return native_result(fcntl(fd, F_SETFL, (int)kernel_open_flags_to_arch(fs->vfs.machine, args[2])));
        if (args[1] == F_GET_SEALS || args[1] == F_ADD_SEALS)
            return native_result(fcntl(fd, (int)args[1], (int)args[2]));
        return -EINVAL;
    case GUEST_IOCTL: {
        size_t size;
        unsigned permissions;
        switch (args[1]) {
        case TIOCGWINSZ: size = sizeof(struct winsize); permissions = GUEST_WRITE; break;
        case TCGETS: size = 36; permissions = GUEST_WRITE; break;
        case TCSETS: case TCSETSW: case TCSETSF: size = 36; permissions = GUEST_READ; break;
        case FIONREAD: size = sizeof(int); permissions = GUEST_WRITE; break;
        case FIONBIO: size = sizeof(int); permissions = GUEST_READ; break;
        default: return -ENOTTY;
        }
        if (!span(fs, args[2], size, permissions)) return -EFAULT;
        buf = (void *)(uintptr_t)args[2];
        if (guest_socket_resource(*file)) {
            if (args[1] == FIONBIO) return guest_socket_fcntl(*file, F_SETFL, *(const int *)buf ? O_NONBLOCK : 0);
            if (args[1] == FIONREAD) {
                *(int *)buf = 0;
                if (guest_socket_connect_events(*file)) return 0;
                fd = (int)guest_socket_handle(*file);
            }
        }
        if (ops && ops->ioctl) return ops->ioctl(object, (uint32_t)args[1], buf);
        return fd < 0 ? -ENOTTY : native_result(syscall(SYS_ioctl, fd, args[1], buf));
    }
    case GUEST_FCHDIR: {
        KernelStat st;
        int64_t status = stat_fd(fs, (int32_t)args[0], &st);
        if (status) return status;
        if (!S_ISDIR(st.mode)) return -ENOTDIR;
        const VmTarEntry *entry = linux_tar_file(file);
        if (entry) snprintf(fs->cwd, sizeof(fs->cwd), "/%s", entry->path);
        else if (fd >= 0 && object) strcpy(fs->cwd, object);
        else if (kernel_vfs_dir_path(*file, fs->cwd, sizeof(fs->cwd))) return -ENOTDIR;
        return 0;
    }
    case GUEST_FSYNC:
        return fd < 0 ? 0 : native_result(fsync(fd));
    case GUEST_FLOCK:
        return fd < 0 ? -EBADF : native_result(flock(fd, (int)args[1]));
    case GUEST_FCHMOD:
        return fd < 0 ? -EBADF : native_result(fchmod(fd, (mode_t)args[1] & 0777u));
    case GUEST_FTRUNCATE:
        if (ops && ops->ftruncate) return ops->ftruncate(object, (int64_t)args[1]);
        return fd < 0 ? -EINVAL : native_result(ftruncate(fd, (off_t)args[1]));
    default:
        return -ENOSYS;
    }
}
