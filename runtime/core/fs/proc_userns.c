#include "core/fs/proc_userns.h"
#include "core/abi_wire.h"
#include "core/linux_errno.h"
#include "core/instance/process_table.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_task.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAP_TEXT_CAPACITY = 34 * KERNEL_ID_MAP_EXTENTS + 1 };

typedef struct {
    KernelProcessTable *table;
    GuestFdTable *files;
    uint32_t id;
    // A map or setgroups file: the procfs that made it and the path it was opened by there
    // (kernel_proc_userns_name), or NULL and "".
    const void *named_by;
    char path[96];
} NamespaceFile;

static const KernelFileOps userns_file_ops;

static int namespace_handle(KernelUserNsFileKind kind) {
    return kind == KERNEL_USERNS_HANDLE || kind == KERNEL_PIDNS_HANDLE || kind == KERNEL_MOUNTNS_HANDLE ||
           kind == KERNEL_INITNS_HANDLE;
}

static KernelUserNamespaces *lock_store(const NamespaceFile *file) {
    kernel_ptable_lock_word(file->table, &file->table->records->lock);
    return &file->table->records->user_namespaces;
}

static void unlock_store(const NamespaceFile *file) {
    kernel_ptable_unlock_word(&file->table->records->lock);
}

static const char *space(const char *p, const char *end) {
    while (p < end && isspace((unsigned char)*p)) ++p;
    return p;
}

static int number(const char **at, const char *end, uint32_t *value) {
    const char *p = *at;
    if (p == end || *p < '0' || *p > '9') return -LINUX_EINVAL;
    uint32_t result = 0;
    for (; p < end && *p >= '0' && *p <= '9'; ++p) {
        unsigned digit = (unsigned)(*p - '0');
        if (result > (UINT32_MAX - digit) / 10) return -LINUX_EINVAL;
        result = result * 10 + digit;
    }
    *at = p;
    *value = result;
    return 0;
}

static int parse_map(const char *text, size_t size, KernelIdMap *map) {
    const char *end = text + size;
    while (text < end) {
        const char *line = memchr(text, '\n', (size_t)(end - text));
        if (!line) line = end;
        if (map->count == KERNEL_ID_MAP_EXTENTS) return -LINUX_EINVAL;
        KernelIdExtent *entry = &map->extents[map->count++];
        const char *word = space(text, line);
        if (number(&word, line, &entry->inside) || word == line || !isspace((unsigned char)*word))
            return -LINUX_EINVAL;
        word = space(word, line);
        if (number(&word, line, &entry->parent) || word == line || !isspace((unsigned char)*word))
            return -LINUX_EINVAL;
        word = space(word, line);
        if (number(&word, line, &entry->length) || space(word, line) != line) return -LINUX_EINVAL;
        text = line < end ? line + 1 : end;
    }
    return map->count ? 0 : -LINUX_EINVAL;
}

static int parse_setgroups(const char *text, size_t size) {
    const char *end = text + size;
    if (size >= 5 && !memcmp(text, "allow", 5) && space(text + 5, end) == end) return 1;
    if (size >= 4 && !memcmp(text, "deny", 4) && space(text + 4, end) == end) return 0;
    return -LINUX_EINVAL;
}

// proc_dointvec_minmax from 0 to INT_MAX: a decimal number, blanks around it.
static int parse_limit(const char *text, size_t size, int32_t *limit) {
    const char *end = text + size, *at = space(text, end);
    uint32_t value;
    if (number(&at, end, &value) || value > INT32_MAX || space(at, end) != end) return -LINUX_EINVAL;
    *limit = (int32_t)value;
    return 0;
}

static size_t render(const KernelUserNamespaces *store, const KernelUserNsFile *file, char text[MAP_TEXT_CAPACITY]) {
    if (file->kind == KERNEL_USERNS_MAX_USER_NAMESPACES)
        return (size_t)snprintf(text, MAP_TEXT_CAPACITY, "%d\n", kernel_userns_max_user_namespaces(store, file->target));
    const KernelUserNamespace *ns = kernel_userns_find(store, file->target);
    if (file->kind == KERNEL_USERNS_SETGROUPS)
        return (size_t)snprintf(text, MAP_TEXT_CAPACITY, "%s\n", !ns || ns->setgroups_allowed ? "allow" : "deny");
    KernelIdType type = file->kind == KERNEL_USERNS_UID ? KERNEL_UID_MAP : KERNEL_GID_MAP;
    KernelUserNamespaceId view = file->opener.user_namespace;
    if (file->target == view && ns) view = ns->parent;
    KernelIdExtent initial = {0, 0, UINT32_MAX};
    const KernelIdMap *map = ns ? (type == KERNEL_UID_MAP ? &ns->uid_map : &ns->gid_map) : NULL;
    size_t size = 0;
    uint32_t count = map ? map->count : 1;
    for (uint32_t i = 0; i < count; ++i) {
        KernelIdExtent extent = map ? map->extents[i] : initial;
        uint32_t canonical = kernel_userns_to_canonical(store, ns ? ns->parent : 0, type, extent.parent);
        uint32_t lower = kernel_userns_from_canonical(store, view, type, canonical);
        size += (size_t)snprintf(text + size, MAP_TEXT_CAPACITY - size, "%10u %10u %10u\n",
                                 extent.inside, lower, extent.length);
    }
    return size;
}

static int64_t read_at(NamespaceFile *handle, void *data, size_t count, int64_t offset, int positioned) {
    KernelUserNamespaces *store = lock_store(handle);
    KernelUserNsFile *file = kernel_userns_file(store, handle->id);
    if (!file || (file->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) {
        unlock_store(handle);
        return -LINUX_EBADF;
    }
    if (namespace_handle(file->kind)) { unlock_store(handle); return -LINUX_EINVAL; }
    char text[MAP_TEXT_CAPACITY];
    size_t length = render(store, file, text);
    if (!positioned) offset = file->position;
    if (offset < 0) { unlock_store(handle); return -LINUX_EINVAL; }
    size_t left = (uint64_t)offset < length ? length - (size_t)offset : 0;
    if (count > left) count = left;
    if (count) memcpy(data, text + offset, count);
    if (!positioned) file->position += (int64_t)count;
    unlock_store(handle);
    return (int64_t)count;
}

static int64_t write_at(NamespaceFile *handle, const void *data, size_t count, int64_t offset, int positioned) {
    KernelUserNamespaces *store = lock_store(handle);
    KernelUserNsFile *file = kernel_userns_file(store, handle->id);
    int error = -LINUX_EBADF;
    if (file && !namespace_handle(file->kind) && (file->flags & KOPEN_ACCMODE) != KOPEN_RDONLY) {
        size_t limit = kernel_current && kernel_current->process->memory ? kernel_current->process->memory->page_size : 4096;
        if (!positioned) offset = file->position;
        error = -LINUX_EINVAL;
        if (!offset && count && count < limit) {
            // What was written is a C string, as Linux reads it (memdup_user_nul): a NUL ends it.
            size_t text = strnlen(data, count);
            if (file->kind == KERNEL_USERNS_MAX_USER_NAMESPACES) {
                int32_t limit = 0;
                error = parse_limit(data, text, &limit);
                if (!error) kernel_userns_set_max_user_namespaces(store, file->target, limit);
            } else if (file->kind == KERNEL_USERNS_SETGROUPS) {
                int allow = count < 8 ? parse_setgroups(data, text) : -LINUX_EINVAL;
                error = allow < 0 ? allow : kernel_userns_setgroups(store, file->target, allow);
            } else {
                KernelIdMap map = {0};
                error = parse_map(data, text, &map);
                if (!error) error = kernel_userns_write_map(store, file->target,
                    file->kind == KERNEL_USERNS_UID ? KERNEL_UID_MAP : KERNEL_GID_MAP,
                    &file->opener, kernel_cred_current(), &map);
            }
        }
        if (!error && !positioned) file->position = (int64_t)count;
    }
    unlock_store(handle);
    return error ? error : (int64_t)count;
}

static int64_t file_read(void *handle, void *data, size_t count, unsigned flags) {
    (void)flags;
    return read_at(handle, data, count, 0, 0);
}

static int64_t file_write(void *handle, const void *data, size_t count, unsigned flags) {
    (void)flags;
    return write_at(handle, data, count, 0, 0);
}

static int64_t file_pread(void *handle, void *data, size_t count, int64_t offset) {
    return read_at(handle, data, count, offset, 1);
}

static int64_t file_pwrite(void *handle, const void *data, size_t count, int64_t offset) {
    return write_at(handle, data, count, offset, 1);
}

static int64_t file_seek(void *object, int64_t offset, int whence) {
    NamespaceFile *handle = object;
    KernelUserNamespaces *store = lock_store(handle);
    KernelUserNsFile *file = kernel_userns_file(store, handle->id);
    int64_t result = -LINUX_EBADF;
    if (file) {
        result = -LINUX_EINVAL;
        if (whence == SEEK_SET && offset >= 0) result = file->position = offset;
        if (whence == SEEK_CUR && offset >= -file->position && offset <= INT64_MAX - file->position)
            result = file->position += offset;
    }
    unlock_store(handle);
    return result;
}

static int file_stat(void *object, KernelStat *out) {
    NamespaceFile *handle = object;
    KernelUserNamespaces *store = lock_store(handle);
    KernelUserNsFile *file = kernel_userns_file(store, handle->id);
    if (file) *out = (KernelStat){.ino = file->ino, .uid = file->uid, .gid = file->gid,
                                  .mode = namespace_handle(file->kind) ? 0100444u : 0100644u,
                                  .nlink = 1, .blksize = 4096};
    int result = file ? 0 : -LINUX_EBADF;
    unlock_store(handle);
    return result;
}

static int file_statfs(void *object, KernelStatfs *out) {
    NamespaceFile *handle = object;
    KernelUserNamespaces *store = lock_store(handle);
    KernelUserNsFile *file = kernel_userns_file(store, handle->id);
    int result = file ? 0 : -LINUX_EBADF;
    if (file) *out = (KernelStatfs){.f_type = namespace_handle(file->kind) ? LINUX_NSFS_MAGIC : LINUX_PROC_SUPER_MAGIC,
                                    .f_bsize = 4096, .f_frsize = 4096, .f_namelen = 255};
    unlock_store(handle);
    return result;
}

static int file_flags(void *object) {
    NamespaceFile *handle = object;
    KernelUserNamespaces *store = lock_store(handle);
    KernelUserNsFile *file = kernel_userns_file(store, handle->id);
    int flags = file ? (int)(file->flags & (KOPEN_ACCMODE | KOPEN_APPEND | KOPEN_NONBLOCK | KOPEN_PATH)) : -LINUX_EBADF;
    unlock_store(handle);
    return flags;
}

static int file_set_flags(void *object, unsigned flags) {
    NamespaceFile *handle = object;
    KernelUserNamespaces *store = lock_store(handle);
    KernelUserNsFile *file = kernel_userns_file(store, handle->id);
    unsigned mutable = KOPEN_APPEND | KOPEN_NONBLOCK;
    int result = file ? 0 : -LINUX_EBADF;
    if (file) file->flags = (file->flags & ~mutable) | (flags & mutable);
    unlock_store(handle);
    return result;
}

static GuestFdResource file_resource(NamespaceFile *handle) {
    return (GuestFdResource){.kind = GUEST_FILE_KERNEL, .metadata = handle, .ops = &userns_file_ops};
}

static int64_t file_ioctl(void *object, uint32_t request, void *arg) {
    NamespaceFile *handle = object;
    KernelUserNamespaces *store = lock_store(handle);
    KernelUserNsFile *file = kernel_userns_file(store, handle->id);
    if (!file || !namespace_handle(file->kind)) { unlock_store(handle); return -LINUX_ENOTTY; }
    const KernelUserNamespace *target = kernel_userns_find(store, file->target);
    int64_t result = -LINUX_ENOTTY;
    NamespaceFile *relative = NULL;
    switch (request) {
    case KERNEL_NS_GET_NSTYPE:
        result = file->kind == KERNEL_PIDNS_HANDLE ? KERNEL_CLONE_NEWPID
               : file->kind == KERNEL_MOUNTNS_HANDLE ? KERNEL_CLONE_NEWNS
               : file->kind == KERNEL_INITNS_HANDLE ? (int64_t)file->nstype : KERNEL_CLONE_NEWUSER;
        break;
    case KERNEL_NS_GET_OWNER_UID: {
        if (file->kind != KERNEL_USERNS_HANDLE) { result = -LINUX_EINVAL; break; }
        KernelUserNamespaceId view = kernel_cred_current()->user_namespace;
        uint32_t uid = kernel_userns_from_canonical(store, view, KERNEL_UID_MAP, target ? target->owner : 0);
        if (uid == UINT32_MAX) uid = KERNEL_OVERFLOW_ID;
        memcpy(arg, &uid, sizeof(uid));
        result = 0;
        break;
    }
    case KERNEL_NS_GET_USERNS: case KERNEL_NS_GET_PARENT:
        relative = malloc(sizeof(*relative));
        if (!relative) { result = -LINUX_ENOMEM; break; }
        *relative = (NamespaceFile){.table = handle->table, .files = handle->files};
        result = kernel_ptable_ns_file_relative_locked(handle->table, file, kernel_cred_current(),
                                                       request == KERNEL_NS_GET_PARENT, &relative->id);
        break;
    }
    unlock_store(handle);
    if (relative && !result) return guest_fd_add(handle->files, file_resource(relative), GUEST_FD_CLOEXEC);
    free(relative);
    return result;
}

static int file_fork(void *object, int32_t child, int undo) {
    NamespaceFile *handle = object;
    KernelUserNamespaces *store = lock_store(handle);
    int error = 0;
    if (undo) kernel_ptable_ns_file_close_locked(handle->table, child, handle->id);
    else error = kernel_userns_file_inherit(store, child, handle->id);
    unlock_store(handle);
    return error;
}

static void file_close(void *object) {
    NamespaceFile *handle = object;
    lock_store(handle);
    kernel_ptable_ns_file_close_locked(handle->table, handle->table->self, handle->id);
    unlock_store(handle);
    free(handle);
}

static int file_snapshot(void *object, struct SnapshotWriter *out) {
    (void)object;
    (void)out;
    // Restoring this by path would grant the restorer's credentials to the old descriptor.
    return -LINUX_ENOTSUP;
}

static const KernelFileOps userns_file_ops = {
    .scope = KSCOPE_INSTANCE, .fork_prepare = file_fork, .close = file_close, .snapshot = file_snapshot,
    .check_empty_write = 1, .read = file_read, .write = file_write, .pread = file_pread, .pwrite = file_pwrite,
    .lseek = file_seek, .get_flags = file_flags, .set_flags = file_set_flags, .stat = file_stat, .statfs = file_statfs,
    .ioctl = file_ioctl,
};

int kernel_proc_initns_open(GuestFdTable *files, int32_t pid, uint32_t nstype, uint64_t ino, unsigned flags,
                            KernelOpened *out) {
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if (flags & KOPEN_NOFOLLOW) return -LINUX_ELOOP;
    if (flags & (KOPEN_ACCMODE | KOPEN_TRUNC)) return -LINUX_EACCES;
    KernelProcessTable *table = kernel_current ? kernel_process_table(kernel_current->process) : NULL;
    if (!table) return -LINUX_ENOENT;
    NamespaceFile *handle = malloc(sizeof(*handle));
    if (!handle) return -LINUX_ENOMEM;
    *handle = (NamespaceFile){.table = table, .files = files};
    KernelUserNsFile request = {.ino = ino, .kind = KERNEL_INITNS_HANDLE, .nstype = nstype, .flags = flags,
                                .opener = *kernel_cred_current()};
    int error = kernel_ptable_open_userns_file(table, pid, &request, &handle->id);
    if (error) { free(handle); return error; }
    *out = (KernelOpened){.resource = file_resource(handle)};
    return 0;
}

int kernel_proc_userns_open(GuestFdTable *files, int32_t pid, uint64_t ino, KernelUserNsFileKind kind,
                           unsigned flags, KernelOpened *out) {
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if (namespace_handle(kind) && (flags & KOPEN_NOFOLLOW)) return -LINUX_ELOOP;
    if (namespace_handle(kind) && (flags & (KOPEN_ACCMODE | KOPEN_TRUNC))) return -LINUX_EACCES;
    KernelProcessTable *table = kernel_current ? kernel_process_table(kernel_current->process) : NULL;
    if (!table) return -LINUX_ENOENT;
    NamespaceFile *handle = malloc(sizeof(*handle));
    if (!handle) return -LINUX_ENOMEM;
    *handle = (NamespaceFile){.table = table, .files = files};
    KernelUserNsFile request = {.ino = ino, .kind = kind, .flags = flags, .opener = *kernel_cred_current()};
    int error = kernel_ptable_open_userns_file(table, pid, &request, &handle->id);
    if (error) { free(handle); return error; }
    *out = (KernelOpened){.resource = file_resource(handle)};
    return 0;
}

void kernel_proc_userns_name(KernelOpened *opened, const void *fs, const char *path) {
    GuestFdResource *file = &opened->resource;
    if (file->ops != &userns_file_ops) return;
    NamespaceFile *handle = file->metadata;
    snprintf(handle->path, sizeof(handle->path), "%s", path);
    handle->named_by = fs;
}

int kernel_proc_userns_describe(const void *fs, const GuestFdResource *file, char *out, size_t cap) {
    if (file->ops != &userns_file_ops) return -LINUX_ENOENT;
    const NamespaceFile *handle = file->metadata;
    if (!handle->named_by || handle->named_by != fs) return -LINUX_ENOENT;
    int length = snprintf(out, cap, "/%s", handle->path);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}
