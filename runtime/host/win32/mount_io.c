// A directory granted to an instance. The launcher opens names below the
// grant and sends the worker ordinary handles for the lifetime of each file.
#include "mount_io.h"
#include "host_file.h"
#include "nt.h"
#include "core/task/cred.h"
#include "host/win32/errno_map.h"

#include <string.h>

// ---- Launcher ---------------------------------------------------------------------------------

// A name is always relative to the launcher's root. Pin each intermediate
// directory without following Windows reparse points. The existing directory
// operations receive only the last component, never a multi-component NT path.
typedef struct {
    KernelFsNode dir;
    const char *leaf;
} Parent;

static int ordinary(HANDLE handle) {
    DWORD attributes;
    int error = nt_attributes(handle, &attributes);
    if (error) return error;
    return attributes & FILE_ATTRIBUTE_REPARSE_POINT ? -LINUX_ELOOP : 0;
}

static int parent_of(WindowsDirFs *fs, const char *path, Parent *out) {
    *out = (Parent){windows_dir_fs_root(fs), path};
    if (!memchr(path, 0, KERNEL_PATH_MAX)) return -LINUX_ENAMETOOLONG;
    while (*path) {
        size_t n = strcspn(path, "/");
        if (!n || (n == 1 && path[0] == '.') || (n == 2 && !memcmp(path, "..", 2))) return -LINUX_EINVAL;
        if (n > 255) return -LINUX_ENAMETOOLONG;
        if (!path[n]) break;
        if (!path[n + 1]) return -LINUX_EINVAL;
        NtDirectory current = {(HANDLE)out->dir.handle, fs->project};
        HANDLE next;
        wchar_t name[NT_NAME_MAX];
        int length = nt_host_name(current, path, n, NT_EXISTING, name);
        if (length < 0) return length;
        NtStatus status = nt_open(current, name, (size_t)length, FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
                                  0, NT_FILE_OPEN, NT_FILE_DIRECTORY_FILE, &next);
        if (status < 0) return -nt_errno(status);
        windows_dir_fs_ops.node_release(fs, out->dir);
        path += n + 1;
        *out = (Parent){{.handle = (uintptr_t)next}, path};
        int error = ordinary(next);
        if (error) return error;
    }
    return 0;
}

static int transfer(HANDLE member, HANDLE file, WindowsMountReply *reply) {
    int error = ordinary(file);
    if (error) return error;
    if (!DuplicateHandle(GetCurrentProcess(), file, member, &reply->handle, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return -linux_errno_from_win32(GetLastError());
    return 0;
}

static int serve_at(WindowsDirFs *fs, HANDLE member, const WindowsMountRequest *r, WindowsMountReply *reply,
                    KernelFsNode dir, const char *name) {
    const KernelFsOps *ops = &windows_dir_fs_ops;
    const KernelHostfsLower *lower = &windows_dir_fs_hostfs;
    switch (r->operation) {
    case MOUNT_LOOKUP: {
        KernelFsNode child = {0};
        if (!*name) return ops->stat(fs, dir, name, 1, &reply->status);
        int error = ops->lookup(fs, dir, name, &reply->status, r->flags ? &child : NULL);
        if (!error && child.handle) {
            error = transfer(member, (HANDLE)child.handle, reply);
            ops->node_release(fs, child);
        }
        return error;
    }
    case MOUNT_STATFS:
        return ops->statfs(fs, dir, name, &reply->volume);
    case MOUNT_READLINK:
        return (int)ops->readlink(fs, dir, name, reply->target, sizeof(reply->target));
    case MOUNT_READ_RECORD:
        return lower->read_record(fs, dir, name, &reply->owner);
    case MOUNT_OPEN:
    case MOUNT_CREATE: {
        if (fs->read_only && (r->operation == MOUNT_CREATE ||
            (r->flags & (KOPEN_ACCMODE | KOPEN_CREAT | KOPEN_TRUNC | KOPEN_TMPFILE_BIT)))) return -LINUX_EROFS;
        KernelOpened opened = {0};
        int error;
        if (r->operation == MOUNT_OPEN) {
            error = ops->open(fs, dir, name, r->flags, r->mode, NULL, &opened);
        } else {
            if (r->want_file && (r->mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR) return -LINUX_EINVAL;
            error = lower->create(fs, dir, name, r->mode, r->flags, &r->owner, r->want_file ? &opened : NULL, 0);
            if (!r->want_file) return error;
        }
        if (error) return error;
        error = transfer(member, windows_file_handle(&opened.resource), reply);
        kernel_opened_release(&opened);
        return error;
    }
    }
    if (fs->read_only) return -LINUX_EROFS;
    switch (r->operation) {
    case MOUNT_WRITE_RECORD:
        return lower->write_record(fs, dir, name, r->flags ? &r->owner : NULL);
    case MOUNT_MKDIR:
        return ops->mkdir(fs, dir, name, r->mode, NULL);
    case MOUNT_UNLINK:
        return ops->unlink(fs, dir, name, (int)r->flags);
    case MOUNT_SYMLINK: {
        if (!memchr(r->other, 0, sizeof(r->other))) return -LINUX_ENAMETOOLONG;
        KernelNewOwner owner = {r->owner.uid, r->owner.gid};
        return ops->symlink(fs, r->other, dir, name, &owner);
    }
    case MOUNT_RENAME:
    case MOUNT_LINK: {
        Parent to;
        int error = parent_of(fs, r->other, &to);
        if (!error && (!*name || !*to.leaf)) error = -LINUX_EBUSY;
        if (!error && r->operation == MOUNT_RENAME)
            error = ops->rename(fs, dir, name, to.dir, to.leaf, (unsigned)r->flags);
        else if (!error)
            error = ops->link(fs, dir, name, to.dir, to.leaf, (int)r->flags);
        ops->node_release(fs, to.dir);
        return error;
    }
    case MOUNT_CHMOD:
        return ops->chmod(fs, dir, name, r->mode, 1);
    case MOUNT_CHOWN:
        return ops->chown(fs, dir, name, r->owner.uid, r->owner.gid, r->mode, 1);
    case MOUNT_UTIMENS:
        return ops->utimens(fs, dir, name, r->times, 1);
    default:
        return -LINUX_EINVAL;
    }
}

void windows_mount_serve(const WindowsMountGrant grants[WINDOWS_WORKER_MOUNTS], HANDLE member,
                         const WindowsMountRequest *r, WindowsMountReply *reply) {
    *reply = (WindowsMountReply){.result = -LINUX_EPERM};
    if (!member || r->magic != WINDOWS_MOUNT_MAGIC || !r->slot || r->slot > WINDOWS_WORKER_MOUNTS) return;
    const WindowsMountGrant *grant = &grants[r->slot - 1];
    if (!grant->root) return;
    WindowsDirFs fs = {.root = grant->root, .project = 1, .read_only = grant->read_only};
    Parent p;
    int error = parent_of(&fs, r->path, &p);
    reply->result = error ? error : serve_at(&fs, member, r, reply, p.dir, p.leaf);
    windows_dir_fs_ops.node_release(&fs, p.dir);
}

// ---- Worker -----------------------------------------------------------------------------------

static int relative(WindowsDirFs *fs, KernelFsNode dir, const char *path, char out[KERNEL_PATH_MAX]) {
    size_t used = 0;
    if ((HANDLE)dir.handle != fs->root) {
        int error = windows_dir_fs_ops.describe(fs, dir, out, KERNEL_PATH_MAX);
        if (error) return error;
        if (*out != '/') return -LINUX_EINVAL;
        used = strlen(out) - 1;
        memmove(out, out + 1, used);
        if (used && *path) out[used++] = '/';
    }
    size_t n = strlen(path);
    if (n >= KERNEL_PATH_MAX - used) return -LINUX_ENAMETOOLONG;
    memcpy(out + used, path, n + 1);
    return 0;
}

static int call(WindowsDirFs *fs, KernelFsNode dir, const char *name, WindowsMountRequest *r,
                WindowsMountReply *reply) {
    int error = relative(fs, dir, name, r->path);
    if (error) return error;
    r->magic = WINDOWS_MOUNT_MAGIC;
    r->slot = fs->slot;
    return windows_mount_call(r, reply);
}

static int lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    WindowsMountRequest r = {.operation = MOUNT_LOOKUP, .flags = child != NULL};
    WindowsMountReply reply;
    int error = call(fs, dir, name, &r, &reply);
    if (!error) {
        *out = reply.status;
        if (child && reply.handle) *child = (KernelFsNode){.handle = (uintptr_t)reply.handle};
    }
    return error;
}

static int file_stat(void *fs, KernelFsNode dir, const char *name, int nofollow, KernelStat *out) {
    (void)nofollow;
    return lookup(fs, dir, name, out, NULL);
}

static int volume(void *fs, KernelFsNode dir, const char *name, KernelStatfs *out) {
    WindowsMountRequest r = {.operation = MOUNT_STATFS};
    WindowsMountReply reply;
    int error = call(fs, dir, name, &r, &reply);
    if (!error) *out = reply.volume;
    return error;
}

static int64_t read_link(void *fs, KernelFsNode dir, const char *name, char *out, size_t cap) {
    WindowsMountRequest r = {.operation = MOUNT_READLINK};
    WindowsMountReply reply;
    int count = call(fs, dir, name, &r, &reply);
    if (count < 0) return count;
    if ((size_t)count > sizeof(reply.target)) return -LINUX_EIO;
    if ((size_t)count > cap) count = (int)cap;
    memcpy(out, reply.target, (size_t)count);
    return count;
}

static int read_record(void *fs, KernelFsNode dir, const char *name, KernelOwner *out) {
    WindowsMountRequest r = {.operation = MOUNT_READ_RECORD};
    WindowsMountReply reply;
    int has = call(fs, dir, name, &r, &reply);
    if (has > 0) *out = reply.owner;
    return has;
}

static int write_record(void *fs, KernelFsNode dir, const char *name, const KernelOwner *record) {
    WindowsMountRequest r = {.operation = MOUNT_WRITE_RECORD, .flags = record != NULL};
    if (record) r.owner = *record;
    WindowsMountReply reply;
    return call(fs, dir, name, &r, &reply);
}

static int open_at(void *fs, KernelFsNode dir, const char *name, WindowsMountRequest *r, KernelOpened *out) {
    if (out) *out = (KernelOpened){0};
    r->want_file = out != NULL;
    WindowsMountReply reply;
    int error = call(fs, dir, name, r, &reply);
    if (error || !out) return error;
    if (!reply.handle) return -LINUX_EIO;
    return windows_dir_fs_ops.adopt(fs, (int64_t)(intptr_t)reply.handle, r->flags, &out->resource);
}

static int open_file(void *fs, KernelFsNode dir, const char *name, uint64_t flags, uint32_t mode,
                     const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner;
    WindowsMountRequest r = {.operation = MOUNT_OPEN, .flags = flags, .mode = mode};
    return open_at(fs, dir, name, &r, out);
}

static int create(void *fs, KernelFsNode dir, const char *name, uint32_t mode, uint64_t flags,
                  const KernelOwner *owner, KernelOpened *out, int stage) {
    (void)stage;
    WindowsMountRequest r = {.operation = MOUNT_CREATE, .flags = flags, .mode = mode, .owner = *owner};
    return open_at(fs, dir, name, &r, out);
}

static int make_dir(void *fs, KernelFsNode dir, const char *name, uint32_t mode, const KernelNewOwner *owner) {
    (void)owner;
    WindowsMountRequest r = {.operation = MOUNT_MKDIR, .mode = mode};
    WindowsMountReply reply;
    return call(fs, dir, name, &r, &reply);
}

static int remove_entry(void *fs, KernelFsNode dir, const char *name, int directory) {
    WindowsMountRequest r = {.operation = MOUNT_UNLINK, .flags = directory};
    WindowsMountReply reply;
    return call(fs, dir, name, &r, &reply);
}

static int pair(void *fs, KernelFsNode from, const char *name, KernelFsNode to, const char *other,
                unsigned op, unsigned flags) {
    WindowsMountRequest r = {.operation = op, .flags = flags};
    WindowsMountReply reply;
    int error = relative(fs, to, other, r.other);
    return error ? error : call(fs, from, name, &r, &reply);
}

static int move(void *fs, KernelFsNode from, const char *name, KernelFsNode to, const char *other, unsigned flags) {
    return pair(fs, from, name, to, other, MOUNT_RENAME, flags);
}

static int hard_link(void *fs, KernelFsNode from, const char *name, KernelFsNode to, const char *other, int follow) {
    return pair(fs, from, name, to, other, MOUNT_LINK, (unsigned)follow);
}

static int sym_link(void *fs, const char *target, KernelFsNode dir, const char *name, const KernelNewOwner *owner) {
    WindowsMountRequest r = {.operation = MOUNT_SYMLINK};
    WindowsMountReply reply;
    r.owner.uid = owner ? owner->uid : kernel_identity()->uid;
    r.owner.gid = owner ? owner->gid : kernel_identity()->gid;
    if (strlen(target) >= sizeof(r.other)) return -LINUX_ENAMETOOLONG;
    strcpy(r.other, target);
    return call(fs, dir, name, &r, &reply);
}

static int change_mode(void *fs, KernelFsNode dir, const char *name, uint32_t mode, int nofollow) {
    (void)nofollow;
    WindowsMountRequest r = {.operation = MOUNT_CHMOD, .mode = mode};
    WindowsMountReply reply;
    return call(fs, dir, name, &r, &reply);
}

static int change_owner(void *fs, KernelFsNode dir, const char *name, uint32_t uid, uint32_t gid, uint32_t mode,
                        int nofollow) {
    (void)nofollow;
    WindowsMountRequest r = {.operation = MOUNT_CHOWN, .mode = mode, .owner = {.uid = uid, .gid = gid}};
    WindowsMountReply reply;
    return call(fs, dir, name, &r, &reply);
}

static int change_times(void *fs, KernelFsNode dir, const char *name, const KernelTimespec times[2], int nofollow) {
    (void)nofollow;
    WindowsMountRequest r = {.operation = MOUNT_UTIMENS, .times = {times[0], times[1]}};
    WindowsMountReply reply;
    return call(fs, dir, name, &r, &reply);
}

const KernelHostfsLower *windows_mount_proxy(WindowsMountProxy *proxy) {
    const KernelFsOps *local = &windows_dir_fs_ops;
    // Only handle operations can run locally. In particular, do not inherit
    // the whole-path or link-by-handle shortcuts from an unrestricted DirFs.
    proxy->ops = (KernelFsOps){
        .concurrent = 1, .open = open_file, .stat = file_stat, .lookup = lookup, .statfs = volume,
        .readlink = read_link, .mkdir = make_dir, .unlink = remove_entry, .rename = move,
        .link = hard_link, .symlink = sym_link, .chmod = change_mode, .chown = change_owner,
        .utimens = change_times, .describe = local->describe, .describe_file = local->describe_file,
        .node_of = local->node_of, .node_release = local->node_release, .owns = local->owns,
        .adopt = local->adopt, .snapshot = local->snapshot,
    };
    proxy->lower = windows_dir_fs_hostfs;
    proxy->lower.ops = &proxy->ops;
    proxy->lower.read_record = read_record;
    proxy->lower.write_record = write_record;
    proxy->lower.create = create;
    return &proxy->lower;
}
