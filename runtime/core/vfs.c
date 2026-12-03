#include "vfs.h"
#include "abi_wire.h"
#include "errno_map.h"
#include "fd_events.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

enum {
    VFS_DT_DIR = 4,
    VFS_DT_REG = 8,
    VFS_DT_LNK = 10,
    VFS_DT_CHR = 2,
    VFS_DIRENT_HDR = 19,
};

// ============================================================================
// Path normalization & helpers
// ============================================================================

int kernel_vfs_normalize(const char *cwd, const char *path, char *out, size_t cap, int *dir_required) {
    if (!path || !out || cap < 2) return -LINUX_EINVAL;
    if (!*path) return -LINUX_ENOENT;
    size_t plen = strlen(path);
    if (dir_required) *dir_required = (plen > 0 && path[plen - 1] == '/');

    char combined[KERNEL_VFS_PATH_MAX];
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

static int path_matches_mount(const char *abs_path, const char *mount, const char **rest) {
    size_t mlen = strlen(mount);
    if (strncmp(abs_path, mount, mlen) != 0) return 0;
    if (abs_path[mlen] == '\0') {
        if (rest) *rest = "";
        return 1;
    }
    if (abs_path[mlen] == '/') {
        if (rest) *rest = abs_path + mlen + 1;
        return 1;
    }
    return 0;
}

static size_t emit_dirent64(void *buf, size_t cap, uint64_t ino, int64_t next_off,
                            uint8_t dtype, const char *name) {
    size_t nlen = strlen(name);
    size_t reclen = (VFS_DIRENT_HDR + nlen + 1 + 7) & ~(size_t)7;
    if (reclen > cap) return 0;
    uint8_t *p = buf;
    memset(p, 0, reclen);
    uint16_t rl = (uint16_t)reclen;
    memcpy(p + 0, &ino, 8);
    memcpy(p + 8, &next_off, 8);
    memcpy(p + 16, &rl, 2);
    p[18] = dtype;
    memcpy(p + VFS_DIRENT_HDR, name, nlen);
    return reclen;
}

// ============================================================================
// 1. MemBlob: read-only in-memory snapshot file (/proc/*, /sys/*, /etc/*)
// ============================================================================

typedef struct {
    char *data;
    size_t size;
    int64_t offset;
    uint64_t ino;
    uint32_t mode;
    int64_t fs_magic;
    unsigned open_flags;
} MemBlobFile;

static int64_t blob_pread(void *obj, void *buf, size_t len, int64_t offset) {
    MemBlobFile *f = obj;
    if (offset < 0) return -LINUX_EINVAL;
    if ((size_t)offset >= f->size || !len) return 0;
    size_t avail = f->size - (size_t)offset;
    if (len > avail) len = avail;
    memcpy(buf, f->data + offset, len);
    return (int64_t)len;
}

static int64_t blob_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    MemBlobFile *f = obj;
    int64_t n = blob_pread(obj, buf, len, f->offset);
    if (n > 0) f->offset += n;
    return n;
}

static int64_t blob_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)obj; (void)buf; (void)len; (void)open_flags;
    return -LINUX_EACCES;
}

static int64_t blob_lseek(void *obj, int64_t offset, int whence) {
    MemBlobFile *f = obj;
    int64_t base = 0;
    if (whence == 0) base = 0;
    else if (whence == 1) base = f->offset;
    else if (whence == 2) base = (int64_t)f->size;
    else return -LINUX_EINVAL;
    int64_t next;
    if (__builtin_add_overflow(base, offset, &next) || next < 0) return -LINUX_EINVAL;
    f->offset = next;
    return next;
}

static uint32_t blob_poll_mask(void *obj) {
    (void)obj;
    return GUEST_EVENT_IN | GUEST_EVENT_OUT;
}

static int blob_get_flags(void *obj) { return (int)((MemBlobFile *)obj)->open_flags; }
static int blob_set_flags(void *obj, unsigned flags) {
    MemBlobFile *f = obj;
    f->open_flags = (f->open_flags & KOPEN_ACCMODE) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static int blob_stat(void *obj, KernelStat *out) {
    MemBlobFile *f = obj;
    memset(out, 0, sizeof(*out));
    out->ino = f->ino;
    out->mode = f->mode;
    out->nlink = 1;
    out->uid = guest_effective_uid();
    out->gid = guest_effective_gid();
    out->size = (int64_t)f->size;
    out->blksize = 4096;
    out->blocks = (out->size + 511) / 512;
    return 0;
}

static int blob_statfs(void *obj, KernelStatfs *out) {
    MemBlobFile *f = obj;
    memset(out, 0, sizeof(*out));
    out->f_type = f->fs_magic;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
    return 0;
}

static void blob_close(void *obj) {
    MemBlobFile *f = obj;
    free(f->data);
    free(f);
}

static const KernelFileOps blob_ops = {
    .read = blob_read,
    .write = blob_write,
    .pread = blob_pread,
    .lseek = blob_lseek,
    .poll_mask = blob_poll_mask,
    .get_flags = blob_get_flags,
    .set_flags = blob_set_flags,
    .stat = blob_stat,
    .statfs = blob_statfs,
    .close = blob_close,
};

static int64_t open_blob_fd(GuestFdTable *files, char *owned_data, size_t size,
                            uint64_t ino, int64_t fs_magic, uint64_t kflags) {
    if ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY && !(kflags & KOPEN_PATH)) {
        free(owned_data);
        return -LINUX_EACCES;
    }
    if (kflags & KOPEN_DIRECTORY) {
        free(owned_data);
        return -LINUX_ENOTDIR;
    }
    MemBlobFile *f = calloc(1, sizeof(*f));
    if (!f) { free(owned_data); return -LINUX_ENOMEM; }
    *f = (MemBlobFile){
        .data = owned_data,
        .size = size,
        .ino = ino,
        .mode = 0100444u,
        .fs_magic = fs_magic,
        .open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_PATH)),
    };
    return guest_fd_add(files, (GuestFdResource){.metadata = f, .kind = GUEST_FILE_KERNEL, .ops = &blob_ops},
                        (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

// ============================================================================
// 2. Virtual Static Directory Listing (/proc, /proc/self, /proc/self/fd, /dev, /sys)
// ============================================================================

typedef struct {
    char name[64];
    uint64_t ino;
    uint8_t dtype;
} VirtDirEnt;

typedef struct {
    VirtDirEnt *entries;
    size_t count;
    size_t pos;
    uint64_t ino;
    int64_t fs_magic;
    unsigned open_flags;
    char abs_path[128];
} VirtDirFile;

static int64_t vdir_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)obj; (void)buf; (void)len; (void)open_flags;
    return -LINUX_EISDIR;
}

static int64_t vdir_getdents(void *obj, void *buf, size_t capacity) {
    VirtDirFile *d = obj;
    size_t written = 0;
    while (d->pos < d->count) {
        VirtDirEnt *e = &d->entries[d->pos];
        size_t n = emit_dirent64((uint8_t *)buf + written, capacity - written,
                                 e->ino, (int64_t)(d->pos + 1), e->dtype, e->name);
        if (!n) return written ? (int64_t)written : -LINUX_EINVAL;
        written += n;
        ++d->pos;
    }
    return (int64_t)written;
}

static int64_t vdir_lseek(void *obj, int64_t offset, int whence) {
    VirtDirFile *d = obj;
    if (whence == 0 && offset == 0) { d->pos = 0; return 0; }
    if (whence == 1 && offset == 0) return (int64_t)d->pos;
    return -LINUX_EINVAL;
}

static int vdir_stat(void *obj, KernelStat *out) {
    VirtDirFile *d = obj;
    memset(out, 0, sizeof(*out));
    out->ino = d->ino;
    out->mode = 0040555u;
    out->nlink = 2;
    out->uid = guest_effective_uid();
    out->gid = guest_effective_gid();
    out->blksize = 4096;
    return 0;
}

static int vdir_statfs(void *obj, KernelStatfs *out) {
    VirtDirFile *d = obj;
    memset(out, 0, sizeof(*out));
    out->f_type = d->fs_magic;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
    return 0;
}

static int vdir_get_flags(void *obj) { return (int)((VirtDirFile *)obj)->open_flags; }
static void vdir_close(void *obj) {
    VirtDirFile *d = obj;
    free(d->entries);
    free(d);
}

static const KernelFileOps vdir_ops = {
    .read = vdir_read,
    .getdents = vdir_getdents,
    .lseek = vdir_lseek,
    .poll_mask = blob_poll_mask,
    .get_flags = vdir_get_flags,
    .stat = vdir_stat,
    .statfs = vdir_statfs,
    .close = vdir_close,
};

static int64_t open_vdir_fd(GuestFdTable *files, const char *abs_path, VirtDirEnt *owned_entries, size_t count,
                            uint64_t ino, int64_t fs_magic, uint64_t kflags) {
    VirtDirFile *d = calloc(1, sizeof(*d));
    if (!d) { free(owned_entries); return -LINUX_ENOMEM; }
    *d = (VirtDirFile){
        .entries = owned_entries,
        .count = count,
        .ino = ino,
        .fs_magic = fs_magic,
        .open_flags = KOPEN_RDONLY | KOPEN_DIRECTORY | (unsigned)(kflags & (KOPEN_NONBLOCK | KOPEN_PATH)),
    };
    snprintf(d->abs_path, sizeof(d->abs_path), "%s", abs_path ? abs_path : "/");
    return guest_fd_add(files, (GuestFdResource){.metadata = d, .kind = GUEST_FILE_KERNEL, .ops = &vdir_ops},
                        (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

int kernel_vfs_dir_path(GuestFdResource res, char *out, size_t cap) {
    if (res.kind != GUEST_FILE_KERNEL || res.ops != &vdir_ops || !res.metadata) return -1;
    const VirtDirFile *d = res.metadata;
    size_t len = strlen(d->abs_path);
    if (len >= cap) return -1;
    memcpy(out, d->abs_path, len + 1);
    return 0;
}

// ============================================================================
// 3. Pure In-Memory /dev Devices (null, zero, full, urandom, random)
// ============================================================================

typedef enum { DEV_NULL, DEV_ZERO, DEV_FULL, DEV_URANDOM } DevKind;

typedef struct {
    DevKind kind;
    int (*get_random)(void *buf, size_t len);
    unsigned open_flags;
} DevCharFile;

static int64_t dev_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    DevCharFile *d = obj;
    if ((d->open_flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    if (!len) return 0;
    if (d->kind == DEV_NULL) return 0;
    if (d->kind == DEV_ZERO || d->kind == DEV_FULL) {
        memset(buf, 0, len);
        return (int64_t)len;
    }
    if (d->kind == DEV_URANDOM) {
        if (!d->get_random) return -LINUX_EIO;
        size_t chunk = len > 256 * 1024 ? 256 * 1024 : len;
        int err = d->get_random(buf, chunk);
        return err ? err : (int64_t)chunk;
    }
    return -LINUX_EIO;
}

static int64_t dev_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)buf; (void)open_flags;
    DevCharFile *d = obj;
    if ((d->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    if (d->kind == DEV_FULL) return -LINUX_ENOSPC;
    return (int64_t)len;
}

static int64_t dev_lseek(void *obj, int64_t offset, int whence) {
    (void)obj; (void)offset; (void)whence;
    return 0;
}

static int dev_get_flags(void *obj) { return (int)((DevCharFile *)obj)->open_flags; }
static int dev_set_flags(void *obj, unsigned flags) {
    DevCharFile *d = obj;
    d->open_flags = (d->open_flags & KOPEN_ACCMODE) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static int dev_stat(void *obj, KernelStat *out) {
    DevCharFile *d = obj;
    memset(out, 0, sizeof(*out));
    out->ino = 100 + (uint64_t)d->kind;
    out->mode = 0020666u; // S_IFCHR | 0666
    out->nlink = 1;
    out->rdev_major = 1;
    out->rdev_minor = d->kind == DEV_NULL ? 3 : d->kind == DEV_ZERO ? 5 : d->kind == DEV_FULL ? 7 : 9;
    out->rdev = ((uint64_t)out->rdev_major << 8) | out->rdev_minor;
    out->blksize = 4096;
    return 0;
}

static void dev_close(void *obj) { free(obj); }

static const KernelFileOps dev_ops = {
    .read = dev_read,
    .write = dev_write,
    .lseek = dev_lseek,
    .poll_mask = blob_poll_mask,
    .get_flags = dev_get_flags,
    .set_flags = dev_set_flags,
    .stat = dev_stat,
    .close = dev_close,
};

// ============================================================================
// 4. Pure In-Memory MemTmpfs (/tmp & /dev/shm)
// ============================================================================

typedef enum { TMP_REG, TMP_DIR, TMP_LNK } TmpKind;

struct KernelTmpNode {
    TmpKind kind;
    uint64_t ino;
    uint32_t mode;
    int refcount;
    char *name;
    KernelTmpNode *parent;
    KernelTmpNode *children;
    KernelTmpNode *next_sibling;
    uint8_t *data;
    size_t size;
    size_t cap;
    int64_t ctime_sec;
    int64_t mtime_sec;
};

typedef struct {
    KernelVfs *vfs;
    KernelTmpNode *node;
    int64_t offset;
    unsigned open_flags;
} TmpOpenFile;

static KernelTmpNode *tmp_node_new(KernelVfs *vfs, TmpKind kind, const char *name, uint32_t mode) {
    KernelTmpNode *n = calloc(1, sizeof(*n));
    if (!n) return NULL;
    n->kind = kind;
    n->ino = ++vfs->next_ino;
    n->mode = mode;
    n->refcount = 1;
    n->name = strdup(name ? name : "");
    int64_t now = kernel_clock_realtime_ns() / 1000000000LL;
    n->ctime_sec = n->mtime_sec = now;
    if (!n->name) { free(n); return NULL; }
    return n;
}

static void tmp_node_unref(KernelTmpNode *n) {
    if (!n) return;
    if (--n->refcount > 0) return;
    free(n->name);
    free(n->data);
    free(n);
}

static KernelTmpNode *tmp_find_child(KernelTmpNode *dir, const char *name, size_t len) {
    for (KernelTmpNode *c = dir->children; c; c = c->next_sibling)
        if (strlen(c->name) == len && !memcmp(c->name, name, len)) return c;
    return NULL;
}

static void tmp_link_child(KernelTmpNode *dir, KernelTmpNode *child) {
    child->parent = dir;
    child->next_sibling = dir->children;
    dir->children = child;
}

static void tmp_unlink_child(KernelTmpNode *dir, KernelTmpNode *child) {
    KernelTmpNode **link = &dir->children;
    while (*link) {
        if (*link == child) {
            *link = child->next_sibling;
            child->next_sibling = NULL;
            child->parent = NULL;
            return;
        }
        link = &(*link)->next_sibling;
    }
}

static int tmp_resolve_parent(KernelTmpNode *root, const char *rel,
                              KernelTmpNode **out_parent, const char **out_leaf) {
    if (!*rel) {
        *out_parent = root;
        *out_leaf = "";
        return 0;
    }
    KernelTmpNode *cur = root;
    const char *p = rel;
    for (;;) {
        const char *slash = strchr(p, '/');
        if (!slash) {
            *out_parent = cur;
            *out_leaf = p;
            return 0;
        }
        size_t len = (size_t)(slash - p);
        if (cur->kind != TMP_DIR) return -LINUX_ENOTDIR;
        KernelTmpNode *next = tmp_find_child(cur, p, len);
        if (!next) return -LINUX_ENOENT;
        if (next->kind != TMP_DIR) return -LINUX_ENOTDIR;
        cur = next;
        p = slash + 1;
    }
}

static int tmp_lookup(KernelTmpNode *root, const char *rel, KernelTmpNode **out_node) {
    if (!*rel) {
        *out_node = root;
        return 0;
    }
    KernelTmpNode *parent = NULL;
    const char *leaf = NULL;
    int err = tmp_resolve_parent(root, rel, &parent, &leaf);
    if (err) return err;
    KernelTmpNode *child = tmp_find_child(parent, leaf, strlen(leaf));
    if (!child) return -LINUX_ENOENT;
    *out_node = child;
    return 0;
}

static int tmp_fill_stat(const KernelTmpNode *n, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = n->ino;
    out->mode = (n->kind == TMP_DIR ? 0040000u : n->kind == TMP_LNK ? 0120000u : 0100000u) |
                (n->mode & 07777u);
    out->nlink = n->kind == TMP_DIR ? 2 : 1;
    out->uid = guest_effective_uid();
    out->gid = guest_effective_gid();
    out->size = (int64_t)n->size;
    out->blksize = 4096;
    out->blocks = (out->size + 511) / 512;
    out->atime.sec = out->mtime.sec = n->mtime_sec;
    out->ctime.sec = n->ctime_sec;
    return 0;
}

static int tmp_ensure_cap(KernelTmpNode *n, size_t need) {
    if (need <= n->cap) return 0;
    size_t ncap = n->cap ? n->cap * 2 : 4096;
    while (ncap < need) ncap *= 2;
    uint8_t *nb = realloc(n->data, ncap);
    if (!nb) return -LINUX_ENOMEM;
    memset(nb + n->cap, 0, ncap - n->cap);
    n->data = nb;
    n->cap = ncap;
    return 0;
}

static int64_t tmp_pread(void *obj, void *buf, size_t len, int64_t offset) {
    TmpOpenFile *f = obj;
    if ((f->open_flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    kernel_mutex_lock(&f->vfs->lock);
    if (f->node->kind == TMP_DIR) { kernel_mutex_unlock(&f->vfs->lock); return -LINUX_EISDIR; }
    if ((size_t)offset >= f->node->size || !len) { kernel_mutex_unlock(&f->vfs->lock); return 0; }
    size_t avail = f->node->size - (size_t)offset;
    if (len > avail) len = avail;
    memcpy(buf, f->node->data + offset, len);
    kernel_mutex_unlock(&f->vfs->lock);
    return (int64_t)len;
}

static int64_t tmp_pwrite(void *obj, const void *buf, size_t len, int64_t offset) {
    TmpOpenFile *f = obj;
    if ((f->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    if (!len) return 0;
    kernel_mutex_lock(&f->vfs->lock);
    if (f->node->kind == TMP_DIR) { kernel_mutex_unlock(&f->vfs->lock); return -LINUX_EISDIR; }
    size_t end = (size_t)offset + len;
    if (end < len) { kernel_mutex_unlock(&f->vfs->lock); return -LINUX_EFBIG; }
    int err = tmp_ensure_cap(f->node, end);
    if (err) { kernel_mutex_unlock(&f->vfs->lock); return err; }
    if ((size_t)offset > f->node->size)
        memset(f->node->data + f->node->size, 0, (size_t)offset - f->node->size);
    memcpy(f->node->data + offset, buf, len);
    if (end > f->node->size) f->node->size = end;
    f->node->mtime_sec = kernel_clock_realtime_ns() / 1000000000LL;
    kernel_mutex_unlock(&f->vfs->lock);
    return (int64_t)len;
}

static int64_t tmp_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    TmpOpenFile *f = obj;
    int64_t n = tmp_pread(obj, buf, len, f->offset);
    if (n > 0) f->offset += n;
    return n;
}

static int64_t tmp_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    TmpOpenFile *f = obj;
    int64_t pos = f->offset;
    if (f->open_flags & KOPEN_APPEND) {
        kernel_mutex_lock(&f->vfs->lock);
        pos = (int64_t)f->node->size;
        kernel_mutex_unlock(&f->vfs->lock);
    }
    int64_t n = tmp_pwrite(obj, buf, len, pos);
    if (n > 0) f->offset = pos + n;
    return n;
}

static int64_t tmp_lseek(void *obj, int64_t offset, int whence) {
    TmpOpenFile *f = obj;
    kernel_mutex_lock(&f->vfs->lock);
    int64_t base = 0;
    if (whence == 0) base = 0;
    else if (whence == 1) base = f->offset;
    else if (whence == 2) base = (int64_t)f->node->size;
    else { kernel_mutex_unlock(&f->vfs->lock); return -LINUX_EINVAL; }
    int64_t next;
    if (__builtin_add_overflow(base, offset, &next) || next < 0) {
        kernel_mutex_unlock(&f->vfs->lock);
        return -LINUX_EINVAL;
    }
    f->offset = next;
    kernel_mutex_unlock(&f->vfs->lock);
    return next;
}

static int64_t tmp_getdents(void *obj, void *buf, size_t capacity) {
    TmpOpenFile *f = obj;
    kernel_mutex_lock(&f->vfs->lock);
    if (f->node->kind != TMP_DIR) { kernel_mutex_unlock(&f->vfs->lock); return -LINUX_ENOTDIR; }
    size_t written = 0;
    int64_t idx = 0;
    // Entry 0: ".", Entry 1: ".."
    if (f->offset == 0) {
        size_t n = emit_dirent64((uint8_t *)buf + written, capacity - written,
                                 f->node->ino, 1, VFS_DT_DIR, ".");
        if (!n) { kernel_mutex_unlock(&f->vfs->lock); return -LINUX_EINVAL; }
        written += n;
        f->offset = 1;
    }
    if (f->offset == 1) {
        uint64_t pino = f->node->parent ? f->node->parent->ino : f->node->ino;
        size_t n = emit_dirent64((uint8_t *)buf + written, capacity - written,
                                 pino, 2, VFS_DT_DIR, "..");
        if (!n) { kernel_mutex_unlock(&f->vfs->lock); return written ? (int64_t)written : -LINUX_EINVAL; }
        written += n;
        f->offset = 2;
    }
    idx = 2;
    for (KernelTmpNode *c = f->node->children; c; c = c->next_sibling, ++idx) {
        if (idx < f->offset) continue;
        uint8_t dt = c->kind == TMP_DIR ? VFS_DT_DIR : c->kind == TMP_LNK ? VFS_DT_LNK : VFS_DT_REG;
        size_t n = emit_dirent64((uint8_t *)buf + written, capacity - written,
                                 c->ino, idx + 1, dt, c->name);
        if (!n) {
            kernel_mutex_unlock(&f->vfs->lock);
            return written ? (int64_t)written : -LINUX_EINVAL;
        }
        written += n;
        f->offset = idx + 1;
    }
    kernel_mutex_unlock(&f->vfs->lock);
    return (int64_t)written;
}

static int tmp_ftruncate(void *obj, int64_t length) {
    if (length < 0) return -LINUX_EINVAL;
    TmpOpenFile *f = obj;
    if ((f->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EINVAL;
    kernel_mutex_lock(&f->vfs->lock);
    if (f->node->kind == TMP_DIR) { kernel_mutex_unlock(&f->vfs->lock); return -LINUX_EISDIR; }
    size_t nlen = (size_t)length;
    if (nlen > f->node->size) {
        int err = tmp_ensure_cap(f->node, nlen);
        if (err) { kernel_mutex_unlock(&f->vfs->lock); return err; }
        memset(f->node->data + f->node->size, 0, nlen - f->node->size);
    }
    f->node->size = nlen;
    kernel_mutex_unlock(&f->vfs->lock);
    return 0;
}

static int tmp_stat_fd(void *obj, KernelStat *out) {
    TmpOpenFile *f = obj;
    kernel_mutex_lock(&f->vfs->lock);
    tmp_fill_stat(f->node, out);
    kernel_mutex_unlock(&f->vfs->lock);
    return 0;
}

static int tmp_statfs_fd(void *obj, KernelStatfs *out) {
    (void)obj;
    memset(out, 0, sizeof(*out));
    out->f_type = LINUX_TMPFS_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_blocks = 262144;
    out->f_bfree = 262144;
    out->f_bavail = 262144;
    out->f_files = 65536;
    out->f_ffree = 65536;
    out->f_namelen = 255;
    return 0;
}

static int tmp_get_flags(void *obj) { return (int)((TmpOpenFile *)obj)->open_flags; }
static int tmp_set_flags(void *obj, unsigned flags) {
    TmpOpenFile *f = obj;
    f->open_flags = (f->open_flags & (KOPEN_ACCMODE | KOPEN_DIRECTORY)) |
                    (flags & (KOPEN_NONBLOCK | KOPEN_APPEND));
    return 0;
}

static void tmp_close(void *obj) {
    TmpOpenFile *f = obj;
    kernel_mutex_lock(&f->vfs->lock);
    tmp_node_unref(f->node);
    kernel_mutex_unlock(&f->vfs->lock);
    free(f);
}

static const KernelFileOps tmp_ops = {
    .read = tmp_read,
    .write = tmp_write,
    .pread = tmp_pread,
    .pwrite = tmp_pwrite,
    .lseek = tmp_lseek,
    .getdents = tmp_getdents,
    .ftruncate = tmp_ftruncate,
    .poll_mask = blob_poll_mask,
    .get_flags = tmp_get_flags,
    .set_flags = tmp_set_flags,
    .stat = tmp_stat_fd,
    .statfs = tmp_statfs_fd,
    .close = tmp_close,
};

// ============================================================================
// 5. /proc & /sys Generators
// ============================================================================

static char *dup_str(const char *s, size_t *out_len) {
    size_t len = strlen(s);
    char *copy = malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, s, len + 1);
    if (out_len) *out_len = len;
    return copy;
}

static char *gen_proc_maps(const KernelVfs *vfs, size_t *out_len) {
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    buf[0] = '\0';
    if (vfs->memory) {
        for (size_t i = 0; i < vfs->memory->region_count; ++i) {
            GuestRegion r = vfs->memory->regions[i];
            if (len + 128 > cap) {
                cap *= 2;
                char *nb = realloc(buf, cap);
                if (!nb) { free(buf); return NULL; }
                buf = nb;
            }
            len += (size_t)snprintf(buf + len, cap - len, "%012llx-%012llx %c%c%cp 00000000 00:00 0\n",
                                    (unsigned long long)r.start.value,
                                    (unsigned long long)(r.start.value + r.size),
                                    (r.permissions & GUEST_READ) ? 'r' : '-',
                                    (r.permissions & GUEST_WRITE) ? 'w' : '-',
                                    (r.permissions & GUEST_EXEC) ? 'x' : '-');
        }
        if (vfs->memory->stack.size) {
            if (len + 128 > cap) {
                cap *= 2;
                char *nb = realloc(buf, cap);
                if (!nb) { free(buf); return NULL; }
                buf = nb;
            }
            len += (size_t)snprintf(buf + len, cap - len, "%012llx-%012llx rw-p 00000000 00:00 0 [stack]\n",
                                    (unsigned long long)vfs->memory->stack.start.value,
                                    (unsigned long long)(vfs->memory->stack.start.value + vfs->memory->stack.size));
        }
    }
    if (out_len) *out_len = len;
    return buf;
}

static char *gen_proc_status(const KernelVfs *vfs, size_t *out_len) {
    int64_t pid = vfs->get_pid ? vfs->get_pid() : 1;
    int64_t ppid = vfs->get_ppid ? vfs->get_ppid() : 0;
    const char *slash = strrchr(vfs->exe_path, '/');
    const char *comm = slash ? slash + 1 : (vfs->exe_path[0] ? vfs->exe_path : "elfrun");
    char tmp[1024];
    int n = snprintf(tmp, sizeof(tmp),
                     "Name:\t%.15s\n"
                     "State:\tR (running)\n"
                     "Tgid:\t%lld\n"
                     "Pid:\t%lld\n"
                     "PPid:\t%lld\n"
                     "Uid:\t%u\t%u\t%u\t%u\n"
                     "Gid:\t%u\t%u\t%u\t%u\n"
                     "FDSize:\t%d\n"
                     "VmSize:\t65536 kB\n"
                     "VmRSS:\t16384 kB\n"
                     "Threads:\t1\n",
                     comm, (long long)pid, (long long)pid, (long long)ppid,
                     guest_effective_uid(), guest_effective_uid(), guest_effective_uid(), guest_effective_uid(),
                     guest_effective_gid(), guest_effective_gid(), guest_effective_gid(), guest_effective_gid(),
                     GUEST_FD_LIMIT);
    if (n < 0) return NULL;
    return dup_str(tmp, out_len);
}

static int vfs_online_cpus(void) {
#if defined(_WIN32)
    return 4;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 4;
    if (n > 64) n = 64;
    return (int)n;
#endif
}

static char *gen_proc_cpuinfo(const KernelVfs *vfs, size_t *out_len) {
    int ncpu = vfs_online_cpus();
    size_t cap = (size_t)ncpu * 200u + 64u;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    size_t off = 0;
    for (int i = 0; i < ncpu; ++i) {
        int n = vfs->machine == GUEST_AARCH64
            ? snprintf(buf + off, cap - off,
                       "processor\t: %d\nBogoMIPS\t: 48.00\nFeatures\t: fp asimd aes pmull sha1 sha2 crc32\n"
                       "CPU implementer\t: 0x41\nCPU architecture: 8\n\n", i)
            : snprintf(buf + off, cap - off,
                       "processor\t: %d\nvendor_id\t: GenuineIntel\nmodel name\t: VMIA Virtual x86_64 CPU\n"
                       "cpu MHz\t\t: 3000.000\nflags\t\t: fpu sse sse2 ssse3 sse4_1 sse4_2 popcnt avx\n\n", i);
        if (n <= 0 || (size_t)n >= cap - off) break;
        off += (size_t)n;
    }
    *out_len = off;
    return buf;
}

static char *gen_proc_meminfo(size_t *out_len) {
    return dup_str(
        "MemTotal:        8388608 kB\n"
        "MemFree:         6291456 kB\n"
        "MemAvailable:    6291456 kB\n"
        "Buffers:          262144 kB\n"
        "Cached:          1048576 kB\n"
        "SwapTotal:             0 kB\n"
        "SwapFree:              0 kB\n", out_len);
}

static char *gen_proc_uptime(size_t *out_len) {
    int64_t ns = kernel_clock_monotonic_ns();
    double secs = (double)ns / 1e9;
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%.2f %.2f\n", secs, secs * 4.0);
    return dup_str(tmp, out_len);
}

// Match "/proc/self/..." or "/proc/<pid>/..." and return sub-path after "self/" (or "" for dir itself).
static int parse_proc_self(const KernelVfs *vfs, const char *rel, const char **sub) {
    if (!strcmp(rel, "self")) { *sub = ""; return 1; }
    if (!strncmp(rel, "self/", 5)) { *sub = rel + 5; return 1; }
    if (!strcmp(rel, "thread-self")) { *sub = ""; return 1; }
    if (!strncmp(rel, "thread-self/", 12)) { *sub = rel + 12; return 1; }
    int64_t pid = vfs->get_pid ? vfs->get_pid() : 1;
    char pid_str[32];
    int plen = snprintf(pid_str, sizeof(pid_str), "%lld", (long long)pid);
    if (plen > 0 && !strncmp(rel, pid_str, (size_t)plen)) {
        if (rel[plen] == '\0') { *sub = ""; return 1; }
        if (rel[plen] == '/') { *sub = rel + plen + 1; return 1; }
    }
    return 0;
}

static char *generate_proc_file(const KernelVfs *vfs, const char *rel, size_t *out_len, uint64_t *out_ino) {
    if (!strcmp(rel, "cpuinfo"))  { *out_ino = 1001; return gen_proc_cpuinfo(vfs, out_len); }
    if (!strcmp(rel, "meminfo"))  { *out_ino = 1002; return gen_proc_meminfo(out_len); }
    if (!strcmp(rel, "uptime"))   { *out_ino = 1003; return gen_proc_uptime(out_len); }
    if (!strcmp(rel, "version"))  { *out_ino = 1004; return dup_str("Linux version 6.6.0-vmia (gcc 14.2.0) #1 SMP\n", out_len); }
    if (!strcmp(rel, "loadavg"))  { *out_ino = 1005; return dup_str("0.05 0.05 0.05 1/16 1\n", out_len); }
    if (!strcmp(rel, "stat"))     { *out_ino = 1006; return dup_str("cpu  100 0 100 10000 0 0 0 0 0 0\ncpu0 25 0 25 2500 0 0 0 0 0 0\nbtime 1700000000\n", out_len); }
    if (!strcmp(rel, "sys/fs/inotify/max_user_watches"))   { *out_ino = 1007; return dup_str("524288\n", out_len); }
    if (!strcmp(rel, "sys/fs/inotify/max_user_instances")) { *out_ino = 1008; return dup_str("1024\n", out_len); }

    const char *sub = NULL;
    if (parse_proc_self(vfs, rel, &sub)) {
        if (!strcmp(sub, "maps"))    { *out_ino = 1101; return gen_proc_maps(vfs, out_len); }
        if (!strcmp(sub, "status"))  { *out_ino = 1102; return gen_proc_status(vfs, out_len); }
        if (!strcmp(sub, "cmdline")) {
            *out_ino = 1103;
            size_t len = vfs->cmdline_len ? vfs->cmdline_len : 7;
            char *copy = malloc(len + 1);
            if (!copy) return NULL;
            if (vfs->cmdline_len) memcpy(copy, vfs->cmdline, len);
            else memcpy(copy, "elfrun\0", 7);
            copy[len] = '\0';
            if (out_len) *out_len = len;
            return copy;
        }
        if (!strcmp(sub, "environ")) { *out_ino = 1104; return dup_str("", out_len); }
        if (!strcmp(sub, "stat")) {
            *out_ino = 1105;
            int64_t pid = vfs->get_pid ? vfs->get_pid() : 1;
            int64_t ppid = vfs->get_ppid ? vfs->get_ppid() : 0;
            char tmp[256];
            snprintf(tmp, sizeof(tmp), "%lld (elfrun) R %lld %lld %lld 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 1 67108864 4096 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0\n",
                     (long long)pid, (long long)ppid, (long long)pid, (long long)pid);
            return dup_str(tmp, out_len);
        }
        if (!strcmp(sub, "limits")) {
            *out_ino = 1106;
            char tmp[256];
            snprintf(tmp, sizeof(tmp), "Limit                     Soft Limit           Hard Limit           Units\nMax open files            %d                 %d                 files\n",
                     GUEST_FD_LIMIT, GUEST_FD_LIMIT);
            return dup_str(tmp, out_len);
        }
        if (!strcmp(sub, "statm")) {
            *out_ino = 1109;
            return dup_str("16384 4096 1024 512 0 3072 0\n", out_len);
        }
        if (!strcmp(sub, "oom_score_adj")) {
            *out_ino = 1110;
            return dup_str("0\n", out_len);
        }
        if (!strcmp(sub, "auxv")) {
            *out_ino = 1111;
            uint64_t *aux = calloc(4, sizeof(uint64_t));
            if (!aux) return NULL;
            aux[0] = 6; aux[1] = 4096; // AT_PAGESZ
            aux[2] = 0; aux[3] = 0;    // AT_NULL
            if (out_len) *out_len = 4 * sizeof(uint64_t);
            return (char *)aux;
        }
    }
    return NULL;
}

// ============================================================================
// 6. Public VFS API
// ============================================================================

void kernel_vfs_init(KernelVfs *vfs, GuestMachine machine, unsigned mount_flags,
                     const GuestMemory *memory, GuestFdTable *files,
                     int (*get_random)(void *buf, size_t len),
                     int64_t (*get_pid)(void), int64_t (*get_ppid)(void)) {
    memset(vfs, 0, sizeof(*vfs));
    kernel_mutex_init(&vfs->lock);
    vfs->machine = machine;
    vfs->mount_flags = mount_flags;
    vfs->memory = memory;
    vfs->files = files;
    vfs->get_random = get_random;
    vfs->get_pid = get_pid;
    vfs->get_ppid = get_ppid;
    vfs->next_ino = 10000;
    strcpy(vfs->exe_path, "/bin/elfrun");
    if (mount_flags & KERNEL_VFS_MOUNT_TMP) {
        vfs->tmp_root = tmp_node_new(vfs, TMP_DIR, "", 01777);
        vfs->shm_root = tmp_node_new(vfs, TMP_DIR, "", 01777);
    }
}

void kernel_vfs_set_process_info(KernelVfs *vfs, const char *exe_path,
                                 size_t argc, char *const argv[]) {
    if (exe_path && *exe_path) {
        size_t len = strlen(exe_path);
        if (len >= sizeof(vfs->exe_path)) len = sizeof(vfs->exe_path) - 1;
        memcpy(vfs->exe_path, exe_path, len);
        vfs->exe_path[len] = '\0';
    }
    size_t pos = 0;
    for (size_t i = 0; i < argc && argv && argv[i]; ++i) {
        size_t l = strlen(argv[i]) + 1;
        if (pos + l > sizeof(vfs->cmdline)) break;
        memcpy(vfs->cmdline + pos, argv[i], l);
        pos += l;
    }
    vfs->cmdline_len = pos;
}

static KernelTmpNode *select_tmp_root(KernelVfs *vfs, const char *abs_path, const char **rel) {
    if (!(vfs->mount_flags & KERNEL_VFS_MOUNT_TMP)) return NULL;
    if (vfs->tmp_root && path_matches_mount(abs_path, "/tmp", rel)) return vfs->tmp_root;
    if (vfs->shm_root && path_matches_mount(abs_path, "/dev/shm", rel)) return vfs->shm_root;
    return NULL;
}

static int parse_fd_num(const char *s, int *out_fd) {
    if (!s || !*s) return 0;
    unsigned long v = 0;
    for (const char *p = s; *p; ++p) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10 + (unsigned long)(*p - '0');
        if (v >= GUEST_FD_LIMIT) return 0;
    }
    *out_fd = (int)v;
    return 1;
}

int64_t kernel_vfs_try_open(KernelVfs *vfs, const char *abs_path, int dir_required,
                            uint64_t kflags, uint32_t mode) {
    const char *rel = NULL;

    // 1. /tmp & /dev/shm (MemTmpfs)
    KernelTmpNode *troot = select_tmp_root(vfs, abs_path, &rel);
    if (troot) {
        kernel_mutex_lock(&vfs->lock);
        KernelTmpNode *node = NULL;
        int err = tmp_lookup(troot, rel, &node);
        if (err == -LINUX_ENOENT && (kflags & KOPEN_CREAT) && !dir_required && !(kflags & KOPEN_DIRECTORY)) {
            KernelTmpNode *parent = NULL;
            const char *leaf = NULL;
            err = tmp_resolve_parent(troot, rel, &parent, &leaf);
            if (!err && *leaf) {
                node = tmp_node_new(vfs, TMP_REG, leaf, mode ? (mode & 0777u) : 0644u);
                if (!node) err = -LINUX_ENOMEM;
                else tmp_link_child(parent, node);
            }
        } else if (!err && (kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) {
            err = -LINUX_EEXIST;
        }
        if (err) { kernel_mutex_unlock(&vfs->lock); return err; }
        if ((dir_required || (kflags & KOPEN_DIRECTORY)) && node->kind != TMP_DIR) {
            kernel_mutex_unlock(&vfs->lock);
            return -LINUX_ENOTDIR;
        }
        if (node->kind == TMP_DIR && (kflags & KOPEN_ACCMODE) != KOPEN_RDONLY && !(kflags & KOPEN_PATH)) {
            kernel_mutex_unlock(&vfs->lock);
            return -LINUX_EISDIR;
        }
        if (node->kind == TMP_REG && (kflags & KOPEN_TRUNC) && (kflags & KOPEN_ACCMODE) != KOPEN_RDONLY)
            node->size = 0;
        ++node->refcount;
        kernel_mutex_unlock(&vfs->lock);

        TmpOpenFile *of = calloc(1, sizeof(*of));
        if (!of) {
            kernel_mutex_lock(&vfs->lock);
            tmp_node_unref(node);
            kernel_mutex_unlock(&vfs->lock);
            return -LINUX_ENOMEM;
        }
        *of = (TmpOpenFile){
            .vfs = vfs,
            .node = node,
            .open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND | KOPEN_PATH)) |
                          (node->kind == TMP_DIR ? KOPEN_DIRECTORY : 0),
        };
        return guest_fd_add(vfs->files,
                            (GuestFdResource){.metadata = of, .kind = GUEST_FILE_KERNEL, .ops = &tmp_ops},
                            (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
    }

    // 2. /dev/*
    if ((vfs->mount_flags & KERNEL_VFS_MOUNT_DEV) && path_matches_mount(abs_path, "/dev", &rel)) {
        // Leave PTY devices to host/macOS broker.
        if (!strcmp(rel, "tty") || !strcmp(rel, "ptmx") || !strncmp(rel, "pts", 3))
            return KERNEL_VFS_PASSTHROUGH;
        if (!*rel) {
            VirtDirEnt *ents = calloc(8, sizeof(*ents));
            if (!ents) return -LINUX_ENOMEM;
            ents[0] = (VirtDirEnt){".", 10, VFS_DT_DIR};
            ents[1] = (VirtDirEnt){"..", 1, VFS_DT_DIR};
            ents[2] = (VirtDirEnt){"null", 100, VFS_DT_CHR};
            ents[3] = (VirtDirEnt){"zero", 101, VFS_DT_CHR};
            ents[4] = (VirtDirEnt){"full", 102, VFS_DT_CHR};
            ents[5] = (VirtDirEnt){"urandom", 103, VFS_DT_CHR};
            ents[6] = (VirtDirEnt){"random", 104, VFS_DT_CHR};
            ents[7] = (VirtDirEnt){"shm", 105, VFS_DT_DIR};
            return open_vdir_fd(vfs->files, abs_path, ents, 8, 10, LINUX_TMPFS_MAGIC, kflags);
        }
        DevKind dk;
        if (!strcmp(rel, "null")) dk = DEV_NULL;
        else if (!strcmp(rel, "zero")) dk = DEV_ZERO;
        else if (!strcmp(rel, "full")) dk = DEV_FULL;
        else if (!strcmp(rel, "urandom") || !strcmp(rel, "random")) dk = DEV_URANDOM;
        else if (!strcmp(rel, "stdin") || !strcmp(rel, "stdout") || !strcmp(rel, "stderr")) {
            int target = !strcmp(rel, "stdin") ? 0 : !strcmp(rel, "stdout") ? 1 : 2;
            return guest_fd_dup(vfs->files, target, 0, (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
        } else if (!strncmp(rel, "fd/", 3)) {
            int target = -1;
            if (!parse_fd_num(rel + 3, &target)) return -LINUX_ENOENT;
            return guest_fd_dup(vfs->files, target, 0, (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
        } else {
            return KERNEL_VFS_PASSTHROUGH;
        }
        if (dir_required || (kflags & KOPEN_DIRECTORY)) return -LINUX_ENOTDIR;
        DevCharFile *dc = calloc(1, sizeof(*dc));
        if (!dc) return -LINUX_ENOMEM;
        *dc = (DevCharFile){
            .kind = dk,
            .get_random = vfs->get_random,
            .open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK)),
        };
        return guest_fd_add(vfs->files,
                            (GuestFdResource){.metadata = dc, .kind = GUEST_FILE_KERNEL, .ops = &dev_ops},
                            (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
    }

    // 3. /proc/*
    if ((vfs->mount_flags & KERNEL_VFS_MOUNT_PROC) && path_matches_mount(abs_path, "/proc", &rel)) {
        if (!*rel) {
            VirtDirEnt *ents = calloc(9, sizeof(*ents));
            if (!ents) return -LINUX_ENOMEM;
            ents[0] = (VirtDirEnt){".", 1000, VFS_DT_DIR};
            ents[1] = (VirtDirEnt){"..", 1, VFS_DT_DIR};
            ents[2] = (VirtDirEnt){"self", 1100, VFS_DT_LNK};
            ents[3] = (VirtDirEnt){"cpuinfo", 1001, VFS_DT_REG};
            ents[4] = (VirtDirEnt){"meminfo", 1002, VFS_DT_REG};
            ents[5] = (VirtDirEnt){"uptime", 1003, VFS_DT_REG};
            ents[6] = (VirtDirEnt){"version", 1004, VFS_DT_REG};
            ents[7] = (VirtDirEnt){"loadavg", 1005, VFS_DT_REG};
            ents[8] = (VirtDirEnt){"stat", 1006, VFS_DT_REG};
            return open_vdir_fd(vfs->files, abs_path, ents, 9, 1000, LINUX_PROC_SUPER_MAGIC, kflags);
        }
        const char *sub = NULL;
        if (parse_proc_self(vfs, rel, &sub)) {
            if (!*sub) {
                VirtDirEnt *ents = calloc(10, sizeof(*ents));
                if (!ents) return -LINUX_ENOMEM;
                ents[0] = (VirtDirEnt){".", 1100, VFS_DT_DIR};
                ents[1] = (VirtDirEnt){"..", 1000, VFS_DT_DIR};
                ents[2] = (VirtDirEnt){"exe", 1107, VFS_DT_LNK};
                ents[3] = (VirtDirEnt){"fd", 1108, VFS_DT_DIR};
                ents[4] = (VirtDirEnt){"maps", 1101, VFS_DT_REG};
                ents[5] = (VirtDirEnt){"status", 1102, VFS_DT_REG};
                ents[6] = (VirtDirEnt){"cmdline", 1103, VFS_DT_REG};
                ents[7] = (VirtDirEnt){"environ", 1104, VFS_DT_REG};
                ents[8] = (VirtDirEnt){"stat", 1105, VFS_DT_REG};
                ents[9] = (VirtDirEnt){"limits", 1106, VFS_DT_REG};
                return open_vdir_fd(vfs->files, abs_path, ents, 10, 1100, LINUX_PROC_SUPER_MAGIC, kflags);
            }
            if (!strcmp(sub, "fd")) {
                size_t cap = 16, count = 0;
                VirtDirEnt *ents = calloc(cap, sizeof(*ents));
                if (!ents) return -LINUX_ENOMEM;
                ents[count++] = (VirtDirEnt){".", 1108, VFS_DT_DIR};
                ents[count++] = (VirtDirEnt){"..", 1100, VFS_DT_DIR};
                for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
                    if (!guest_fd_get(vfs->files, fd)) continue;
                    if (count == cap) {
                        cap *= 2;
                        VirtDirEnt *ne = realloc(ents, cap * sizeof(*ents));
                        if (!ne) { free(ents); return -LINUX_ENOMEM; }
                        ents = ne;
                    }
                    VirtDirEnt e = {.ino = 2000u + (uint64_t)fd, .dtype = VFS_DT_LNK};
                    snprintf(e.name, sizeof(e.name), "%d", fd);
                    ents[count++] = e;
                }
                return open_vdir_fd(vfs->files, abs_path, ents, count, 1108, LINUX_PROC_SUPER_MAGIC, kflags);
            }
            if (!strcmp(sub, "task")) {
                VirtDirEnt *ents = calloc(3, sizeof(*ents));
                if (!ents) return -LINUX_ENOMEM;
                int64_t pid = vfs->get_pid ? vfs->get_pid() : 1;
                ents[0] = (VirtDirEnt){".", 1112, VFS_DT_DIR};
                ents[1] = (VirtDirEnt){"..", 1100, VFS_DT_DIR};
                ents[2] = (VirtDirEnt){.ino = 1113, .dtype = VFS_DT_DIR};
                snprintf(ents[2].name, sizeof(ents[2].name), "%lld", (long long)pid);
                return open_vdir_fd(vfs->files, abs_path, ents, 3, 1112, LINUX_PROC_SUPER_MAGIC, kflags);
            }
            if (!strncmp(sub, "fd/", 3)) {
                int target = -1;
                if (!parse_fd_num(sub + 3, &target)) return -LINUX_ENOENT;
                return guest_fd_dup(vfs->files, target, 0, (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
            }
        }
        size_t len = 0;
        uint64_t ino = 0;
        char *data = generate_proc_file(vfs, rel, &len, &ino);
        if (data) return open_blob_fd(vfs->files, data, len, ino, LINUX_PROC_SUPER_MAGIC, kflags);
        return -LINUX_ENOENT;
    }

    // 4. /sys/*
    if ((vfs->mount_flags & KERNEL_VFS_MOUNT_SYS) && path_matches_mount(abs_path, "/sys", &rel)) {
        if (!strcmp(rel, "devices/system/cpu/online") ||
            !strcmp(rel, "devices/system/cpu/possible") ||
            !strcmp(rel, "devices/system/cpu/present")) {
            char range[32];
            int ncpu = vfs_online_cpus();
            if (ncpu <= 1) snprintf(range, sizeof(range), "0\n");
            else snprintf(range, sizeof(range), "0-%d\n", ncpu - 1);
            size_t len = 0;
            char *data = dup_str(range, &len);
            if (!data) return -LINUX_ENOMEM;
            return open_blob_fd(vfs->files, data, len, 3001, LINUX_TMPFS_MAGIC, kflags);
        }
        return -LINUX_ENOENT;
    }

    return KERNEL_VFS_PASSTHROUGH;
}

int64_t kernel_vfs_try_stat(KernelVfs *vfs, const char *abs_path, int nofollow, KernelStat *out) {
    (void)nofollow;
    const char *rel = NULL;
    KernelTmpNode *troot = select_tmp_root(vfs, abs_path, &rel);
    if (troot) {
        kernel_mutex_lock(&vfs->lock);
        KernelTmpNode *node = NULL;
        int err = tmp_lookup(troot, rel, &node);
        if (!err) tmp_fill_stat(node, out);
        kernel_mutex_unlock(&vfs->lock);
        return err;
    }
    if ((vfs->mount_flags & KERNEL_VFS_MOUNT_DEV) && path_matches_mount(abs_path, "/dev", &rel)) {
        if (!strcmp(rel, "tty") || !strcmp(rel, "ptmx") || !strncmp(rel, "pts", 3))
            return KERNEL_VFS_PASSTHROUGH;
        memset(out, 0, sizeof(*out));
        out->nlink = 1;
        out->blksize = 4096;
        if (!*rel) { out->ino = 10; out->mode = 0040755u; out->nlink = 2; return 0; }
        if (!strcmp(rel, "null") || !strcmp(rel, "zero") || !strcmp(rel, "full") ||
            !strcmp(rel, "urandom") || !strcmp(rel, "random")) {
            out->ino = 100;
            out->mode = 0020666u;
            return 0;
        }
        return KERNEL_VFS_PASSTHROUGH;
    }
    if ((vfs->mount_flags & KERNEL_VFS_MOUNT_PROC) && path_matches_mount(abs_path, "/proc", &rel)) {
        memset(out, 0, sizeof(*out));
        out->uid = guest_effective_uid();
        out->gid = guest_effective_gid();
        out->blksize = 4096;
        if (!*rel) { out->ino = 1000; out->mode = 0040555u; out->nlink = 2; return 0; }
        const char *sub = NULL;
        if (parse_proc_self(vfs, rel, &sub)) {
            if (!*sub) {
                out->ino = 1100;
                out->mode = (!strcmp(rel, "self") && nofollow) ? 0120777u : 0040555u;
                out->nlink = 2;
                return 0;
            }
            if (!strcmp(sub, "fd")) { out->ino = 1108; out->mode = 0040500u; out->nlink = 2; return 0; }
            if (!strcmp(sub, "task")) { out->ino = 1112; out->mode = 0040555u; out->nlink = 3; return 0; }
            if (!strcmp(sub, "exe")) { out->ino = 1107; out->mode = 0120777u; out->nlink = 1; return 0; }
            if (!strncmp(sub, "fd/", 3)) {
                int target = -1;
                if (!parse_fd_num(sub + 3, &target) || !guest_fd_get(vfs->files, target))
                    return -LINUX_ENOENT;
                out->ino = 2000u + (uint64_t)target;
                out->mode = 0120700u;
                out->nlink = 1;
                return 0;
            }
        }
        size_t len = 0;
        uint64_t ino = 0;
        char *data = generate_proc_file(vfs, rel, &len, &ino);
        if (data) {
            free(data);
            out->ino = ino;
            out->mode = 0100444u;
            out->nlink = 1;
            out->size = (int64_t)len;
            return 0;
        }
        return -LINUX_ENOENT;
    }
    if ((vfs->mount_flags & KERNEL_VFS_MOUNT_SYS) && path_matches_mount(abs_path, "/sys", &rel)) {
        memset(out, 0, sizeof(*out));
        out->blksize = 4096;
        if (!*rel || !strcmp(rel, "devices") || !strcmp(rel, "devices/system") || !strcmp(rel, "devices/system/cpu")) {
            out->ino = 3000; out->mode = 0040555u; out->nlink = 2; return 0;
        }
        if (!strcmp(rel, "devices/system/cpu/online") ||
            !strcmp(rel, "devices/system/cpu/possible") ||
            !strcmp(rel, "devices/system/cpu/present")) {
            out->ino = 3001; out->mode = 0100444u; out->nlink = 1; out->size = 4; return 0;
        }
        return -LINUX_ENOENT;
    }
    return KERNEL_VFS_PASSTHROUGH;
}

int64_t kernel_vfs_try_readlink(KernelVfs *vfs, const char *abs_path, char *out, size_t cap) {
    const char *rel = NULL;
    KernelTmpNode *troot = select_tmp_root(vfs, abs_path, &rel);
    if (troot) {
        kernel_mutex_lock(&vfs->lock);
        KernelTmpNode *node = NULL;
        int err = tmp_lookup(troot, rel, &node);
        if (!err && node->kind != TMP_LNK) err = -LINUX_EINVAL;
        size_t n = 0;
        if (!err) {
            n = node->size < cap ? node->size : cap;
            if (n) memcpy(out, node->data, n);
        }
        kernel_mutex_unlock(&vfs->lock);
        return err ? err : (int64_t)n;
    }
    if ((vfs->mount_flags & KERNEL_VFS_MOUNT_PROC) && path_matches_mount(abs_path, "/proc", &rel)) {
        if (!strcmp(rel, "self")) {
            int64_t pid = vfs->get_pid ? vfs->get_pid() : 1;
            char tmp[32];
            int len = snprintf(tmp, sizeof(tmp), "%lld", (long long)pid);
            size_t n = (size_t)len < cap ? (size_t)len : cap;
            memcpy(out, tmp, n);
            return (int64_t)n;
        }
        const char *sub = NULL;
        if (parse_proc_self(vfs, rel, &sub)) {
            if (!strcmp(sub, "exe")) {
                size_t len = strlen(vfs->exe_path);
                size_t n = len < cap ? len : cap;
                memcpy(out, vfs->exe_path, n);
                return (int64_t)n;
            }
            if (!strncmp(sub, "fd/", 3)) {
                int target = -1;
                if (!parse_fd_num(sub + 3, &target)) return -LINUX_ENOENT;
                const GuestFdResource *res = guest_fd_get(vfs->files, target);
                if (!res) return -LINUX_ENOENT;
                char desc[256];
                if (vfs->describe_host_fd && vfs->describe_host_fd(*res, desc, sizeof(desc)) == 0) {
                    size_t len = strlen(desc);
                    size_t n = len < cap ? len : cap;
                    memcpy(out, desc, n);
                    return (int64_t)n;
                }
                int len = snprintf(desc, sizeof(desc), "anon_inode:[fd-%d]", target);
                size_t n = (size_t)len < cap ? (size_t)len : cap;
                memcpy(out, desc, n);
                return (int64_t)n;
            }
        }
        return -LINUX_ENOENT;
    }
    return KERNEL_VFS_PASSTHROUGH;
}

int64_t kernel_vfs_try_mkdir(KernelVfs *vfs, const char *abs_path, uint32_t mode) {
    const char *rel = NULL;
    KernelTmpNode *troot = select_tmp_root(vfs, abs_path, &rel);
    if (!troot) return KERNEL_VFS_PASSTHROUGH;
    if (!*rel) return -LINUX_EEXIST;
    kernel_mutex_lock(&vfs->lock);
    KernelTmpNode *parent = NULL;
    const char *leaf = NULL;
    int err = tmp_resolve_parent(troot, rel, &parent, &leaf);
    if (!err) {
        if (tmp_find_child(parent, leaf, strlen(leaf))) err = -LINUX_EEXIST;
        else {
            KernelTmpNode *dir = tmp_node_new(vfs, TMP_DIR, leaf, mode ? (mode & 0777u) : 0755u);
            if (!dir) err = -LINUX_ENOMEM;
            else tmp_link_child(parent, dir);
        }
    }
    kernel_mutex_unlock(&vfs->lock);
    return err;
}

int64_t kernel_vfs_try_unlink(KernelVfs *vfs, const char *abs_path, int rmdir_only) {
    const char *rel = NULL;
    KernelTmpNode *troot = select_tmp_root(vfs, abs_path, &rel);
    if (!troot) return KERNEL_VFS_PASSTHROUGH;
    if (!*rel) return -LINUX_EBUSY;
    kernel_mutex_lock(&vfs->lock);
    KernelTmpNode *parent = NULL;
    const char *leaf = NULL;
    int err = tmp_resolve_parent(troot, rel, &parent, &leaf);
    if (!err) {
        KernelTmpNode *child = tmp_find_child(parent, leaf, strlen(leaf));
        if (!child) err = -LINUX_ENOENT;
        else if (rmdir_only && child->kind != TMP_DIR) err = -LINUX_ENOTDIR;
        else if (!rmdir_only && child->kind == TMP_DIR) err = -LINUX_EISDIR;
        else if (rmdir_only && child->children) err = -LINUX_ENOTEMPTY;
        else {
            tmp_unlink_child(parent, child);
            tmp_node_unref(child);
        }
    }
    kernel_mutex_unlock(&vfs->lock);
    return err;
}

int64_t kernel_vfs_try_rename(KernelVfs *vfs, const char *old_abs, const char *new_abs) {
    const char *rel1 = NULL, *rel2 = NULL;
    KernelTmpNode *r1 = select_tmp_root(vfs, old_abs, &rel1);
    KernelTmpNode *r2 = select_tmp_root(vfs, new_abs, &rel2);
    if (!r1 && !r2) return KERNEL_VFS_PASSTHROUGH;
    if (r1 != r2) return -LINUX_EXDEV;
    if (!*rel1 || !*rel2) return -LINUX_EBUSY;
    kernel_mutex_lock(&vfs->lock);
    KernelTmpNode *p1 = NULL, *p2 = NULL;
    const char *l1 = NULL, *l2 = NULL;
    int err = tmp_resolve_parent(r1, rel1, &p1, &l1);
    if (!err) err = tmp_resolve_parent(r2, rel2, &p2, &l2);
    if (!err) {
        KernelTmpNode *src = tmp_find_child(p1, l1, strlen(l1));
        if (!src) err = -LINUX_ENOENT;
        else {
            KernelTmpNode *dst = tmp_find_child(p2, l2, strlen(l2));
            if (dst && dst != src) {
                if (dst->kind == TMP_DIR && dst->children) err = -LINUX_ENOTEMPTY;
                else { tmp_unlink_child(p2, dst); tmp_node_unref(dst); }
            }
            if (!err && dst != src) {
                char *nname = strdup(l2);
                if (!nname) err = -LINUX_ENOMEM;
                else {
                    tmp_unlink_child(p1, src);
                    free(src->name);
                    src->name = nname;
                    tmp_link_child(p2, src);
                }
            }
        }
    }
    kernel_mutex_unlock(&vfs->lock);
    return err;
}

int64_t kernel_vfs_try_symlink(KernelVfs *vfs, const char *target, const char *link_abs) {
    const char *rel = NULL;
    KernelTmpNode *troot = select_tmp_root(vfs, link_abs, &rel);
    if (!troot) return KERNEL_VFS_PASSTHROUGH;
    if (!*rel) return -LINUX_EEXIST;
    kernel_mutex_lock(&vfs->lock);
    KernelTmpNode *parent = NULL;
    const char *leaf = NULL;
    int err = tmp_resolve_parent(troot, rel, &parent, &leaf);
    if (!err) {
        if (tmp_find_child(parent, leaf, strlen(leaf))) err = -LINUX_EEXIST;
        else {
            KernelTmpNode *lnk = tmp_node_new(vfs, TMP_LNK, leaf, 0777);
            size_t tlen = strlen(target);
            if (!lnk) err = -LINUX_ENOMEM;
            else if (tmp_ensure_cap(lnk, tlen + 1) < 0) { tmp_node_unref(lnk); err = -LINUX_ENOMEM; }
            else {
                memcpy(lnk->data, target, tlen + 1);
                lnk->size = tlen;
                tmp_link_child(parent, lnk);
            }
        }
    }
    kernel_mutex_unlock(&vfs->lock);
    return err;
}

int64_t kernel_vfs_try_access(KernelVfs *vfs, const char *abs_path, uint32_t mode) {
    (void)mode;
    KernelStat st;
    int64_t rc = kernel_vfs_try_stat(vfs, abs_path, 0, &st);
    return rc == KERNEL_VFS_PASSTHROUGH ? KERNEL_VFS_PASSTHROUGH : rc;
}

int64_t kernel_vfs_try_statfs(KernelVfs *vfs, const char *abs_path, KernelStatfs *out) {
    const char *rel = NULL;
    if (select_tmp_root(vfs, abs_path, &rel)) {
        memset(out, 0, sizeof(*out));
        out->f_type = LINUX_TMPFS_MAGIC;
        out->f_bsize = 4096;
        out->f_frsize = 4096;
        out->f_blocks = 262144;
        out->f_bfree = 262144;
        out->f_bavail = 262144;
        out->f_files = 65536;
        out->f_ffree = 65536;
        out->f_namelen = 255;
        return 0;
    }
    if ((vfs->mount_flags & KERNEL_VFS_MOUNT_PROC) && path_matches_mount(abs_path, "/proc", &rel)) {
        memset(out, 0, sizeof(*out));
        out->f_type = LINUX_PROC_SUPER_MAGIC;
        out->f_bsize = 4096;
        out->f_frsize = 4096;
        out->f_namelen = 255;
        return 0;
    }
    return KERNEL_VFS_PASSTHROUGH;
}

int64_t kernel_vfs_try_etc_fallback_open(KernelVfs *vfs, const char *abs_path, uint64_t kflags) {
    if (!(vfs->mount_flags & KERNEL_VFS_ETC_FALLBACK)) return KERNEL_VFS_PASSTHROUGH;
    size_t len = 0;
    if (!strcmp(abs_path, "/etc/resolv.conf")) {
        char *data = dup_str("nameserver 8.8.8.8\nnameserver 1.1.1.1\n", &len);
        return data ? open_blob_fd(vfs->files, data, len, 4001, LINUX_TMPFS_MAGIC, kflags) : -LINUX_ENOMEM;
    }
    if (!strcmp(abs_path, "/etc/hosts")) {
        char *data = dup_str("127.0.0.1\tlocalhost\n::1\tlocalhost\n", &len);
        return data ? open_blob_fd(vfs->files, data, len, 4002, LINUX_TMPFS_MAGIC, kflags) : -LINUX_ENOMEM;
    }
    return KERNEL_VFS_PASSTHROUGH;
}

int64_t kernel_vfs_try_etc_fallback_stat(KernelVfs *vfs, const char *abs_path, KernelStat *out) {
    if (!(vfs->mount_flags & KERNEL_VFS_ETC_FALLBACK)) return KERNEL_VFS_PASSTHROUGH;
    if (!strcmp(abs_path, "/etc/resolv.conf") || !strcmp(abs_path, "/etc/hosts")) {
        memset(out, 0, sizeof(*out));
        out->ino = !strcmp(abs_path, "/etc/resolv.conf") ? 4001 : 4002;
        out->mode = 0100644u;
        out->nlink = 1;
        out->size = !strcmp(abs_path, "/etc/resolv.conf") ? 38 : 34;
        out->blksize = 4096;
        return 0;
    }
    return KERNEL_VFS_PASSTHROUGH;
}
