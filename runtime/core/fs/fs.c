// Helpers used by virtual and host-backed file systems.

#include "fs.h"
#include "core/fs/dcache.h"
#include "core/linux_errno.h"
#include "core/fs/posix_acl.h"
#include "core/task/sys_cred.h"

#include <stdio.h>
#include <string.h>

int kernel_path_normalize(const char *cwd, const char *path, char *out, size_t cap, int *dir_required) {
    if (!path || !out || cap < 2) return -LINUX_EINVAL;
    if (!*path) return -LINUX_ENOENT;
    size_t plen = strlen(path);
    if (dir_required) *dir_required = (plen > 0 && path[plen - 1] == '/');

    char combined[KERNEL_PATH_MAX];
    if (path[0] == '/') {
        if (plen >= sizeof(combined)) return -LINUX_ENAMETOOLONG;
        memcpy(combined, path, plen + 1);
    } else {
        const char *base = (cwd && cwd[0] == '/') ? cwd : "/";
        int n = snprintf(combined, sizeof(combined), "%s%s%s",
                         base, strcmp(base, "/") ? "/" : "", path);
        if (n < 0 || (size_t)n >= sizeof(combined)) return -LINUX_ENAMETOOLONG;
    }

    char *dst = out;
    const char *p = combined;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') ++p;
        size_t slen = (size_t)(p - seg);
        if (slen == 1 && seg[0] == '.') continue;
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
            while (dst > out && *--dst != '/') {}
            continue;
        }
        if ((size_t)(dst - out) + 1 + slen >= cap) return -LINUX_ENAMETOOLONG;
        *dst++ = '/';
        memcpy(dst, seg, slen);
        dst += slen;
    }
    if (dst == out) *dst++ = '/';
    *dst = '\0';
    return 0;
}

const char *kernel_path_below(const char *path, const char *prefix) {
    if (!strcmp(prefix, "/")) return path + 1;
    size_t length = strlen(prefix);
    if (strncmp(path, prefix, length)) return NULL;
    if (!path[length]) return path + length;
    return path[length] == '/' ? path + length + 1 : NULL;
}

const GuestFdResource *kernel_opened_resource(const KernelOpened *opened) {
    return opened->existing ? guest_file_resource(opened->existing) : &opened->resource;
}

void kernel_opened_release(KernelOpened *opened) {
    if (opened->existing) guest_file_release(opened->existing);
    else guest_resource_close(opened->resource);
    *opened = (KernelOpened){0};
}

KernelNodeId kernel_node_id_on(uint64_t dev, uint64_t ino, uint64_t backing_dev, uint64_t backing_ino) {
    // `dev` is one of a few small numbers and `ino` has nearly all of backing_ino; the products spread
    // the rest over the word.
    uint64_t mixed = (backing_dev + 1) * UINT64_C(0x9e3779b97f4a7c15);
    mixed = (mixed ^ mixed >> 32 ^ backing_ino >> 56) * UINT64_C(0xff51afd7ed558ccd);
    return (KernelNodeId){mixed ^ mixed >> 32 ^ dev, ino};
}

KernelNodeId kernel_node_id(const KernelStat *status) {
    return status->file_flags & KERNEL_FILE_BACKING_ID
               ? kernel_node_id_on(status->dev, status->ino, status->backing_dev, status->backing_ino)
               : (KernelNodeId){status->dev, status->ino};
}

void kernel_files_file_changed(const KernelStat *status) {
    kernel_dcache_changed_inode(kernel_dcache_current_journal(), kernel_node_id(status));
}

void kernel_files_entry_changed(KernelNodeId dir, const char *name) { kernel_dcache_changed(kernel_dcache_current_journal(), NULL, dir, name); }

void kernel_files_node_changed(KernelNodeId dir) { kernel_dcache_changed_node(kernel_dcache_current_journal(), dir); }

void kernel_files_file_changing(const KernelStat *status, KernelChange *change) {
    kernel_dcache_changing(kernel_dcache_current_journal(), KERNEL_CHANGE_FILE,
                           kernel_node_id(status), NULL, change);
}

void kernel_files_entry_changing(KernelNodeId dir, const char *name, KernelChange *change) {
    kernel_dcache_changing(kernel_dcache_current_journal(), KERNEL_CHANGE_NAME, dir, name, change);
}

void kernel_files_node_changing(KernelNodeId dir, KernelChange *change) {
    kernel_dcache_changing(kernel_dcache_current_journal(), KERNEL_CHANGE_NODE, dir, NULL, change);
}

// ---- Helpers for file systems -----------------------------------------------------------------

int kernel_fs_permitted(uint32_t mode, uint32_t uid, uint32_t gid, unsigned access) {
    return kernel_cred_permission(kernel_cred_current(), mode, uid, gid, access);
}

int kernel_fs_permission(const KernelCredentials *cred, const KernelFsOps *ops, void *fs, KernelFsNode dir,
                         const char *path, int nofollow, const KernelStat *status, unsigned access) {
    KernelAcl acl = {0};
    if ((status->file_flags & KERNEL_FILE_ACL) && ops->getxattr && (status->mode & 070)) {
        unsigned char value[KERNEL_ACL_MAX_BYTES];
        int64_t size = ops->getxattr(fs, dir, path, nofollow, KERNEL_ACL_ACCESS, value, sizeof(value));
        // One changed since the stat: it is read as it is now; one gone is none.
        if (size <= 0 || kernel_acl_decode(value, (size_t)size, &acl) || kernel_acl_valid(&acl)) acl.count = 0;
    }
    return kernel_cred_permission_acl(cred, status->mode, status->uid, status->gid, &acl, access);
}

int kernel_walk_init(KernelWalk *walk, const char *path) {
    size_t length = strlen(path);
    if (length >= sizeof(walk->pending)) return -LINUX_ENAMETOOLONG;
    memcpy(walk->pending, path, length + 1);
    walk->cursor = walk->pending;
    walk->links = 0;
    walk->name[0] = 0;
    walk->length = 0;
    walk->last = 0;
    walk->trailing_slash = 0;
    return 0;
}

int kernel_walk_next(KernelWalk *walk) {
    const char *start = walk->cursor;
    while (*walk->cursor == '/') ++walk->cursor;
    if (!*walk->cursor) {
        // Slashes after a component, not the slash an absolute target starts with.
        walk->trailing_slash = walk->cursor != start && start != walk->pending;
        walk->last = 1;
        return KERNEL_WALK_END;
    }
    const char *name = walk->cursor;
    size_t length = strcspn(name, "/");
    if (length > KERNEL_NAME_MAX) return -LINUX_ENAMETOOLONG;
    memcpy(walk->name, name, length);
    walk->name[length] = 0;
    walk->length = length;
    walk->cursor = name + length;
    walk->last = !walk->cursor[strspn(walk->cursor, "/")];
    walk->trailing_slash = 0;
    if (length == 1 && name[0] == '.') return KERNEL_WALK_DOT;
    if (length == 2 && name[0] == '.' && name[1] == '.') return KERNEL_WALK_DOTDOT;
    return KERNEL_WALK_NAME;
}

int kernel_walk_follow(KernelWalk *walk, const char *target, size_t length) {
    if (++walk->links > KERNEL_LINKS_MAX) return -LINUX_ELOOP;
    if (!length) return -LINUX_ENOENT;
    size_t rest = strlen(walk->cursor);
    if (length + rest >= sizeof(walk->pending)) return -LINUX_ENAMETOOLONG;
    // What is left can overlap where the target goes: move it first.
    memmove(walk->pending + length, walk->cursor, rest + 1);
    memcpy(walk->pending, target, length);
    walk->cursor = walk->pending;
    return target[0] == '/';
}
