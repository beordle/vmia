#include "host/wasm/hostfs.h"

#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/fs/dcache.h"
#include "core/linux_errno.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    HOSTFS_S_IFDIR = 0040000u,
    HOSTFS_S_IFREG = 0100000u,
    HOSTFS_S_IFLNK = 0120000u,
    HOSTFS_DT_DIR = 4u,
    HOSTFS_DT_REG = 8u,
    HOSTFS_DT_LNK = 10u,
};

#define HOSTFS_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))

HOSTFS_IMPORT("hostfs_available")
extern int32_t vmia_hostfs_available(void);
HOSTFS_IMPORT("hostfs_stat")
extern int32_t vmia_hostfs_stat(const char *path, size_t path_len, uint64_t *size_out, int32_t *is_dir_out,
                                int64_t *mtime_out);
HOSTFS_IMPORT("hostfs_open")
extern int32_t vmia_hostfs_open(const char *path, size_t path_len, int32_t create, int32_t truncate);
HOSTFS_IMPORT("hostfs_pread")
extern int32_t vmia_hostfs_pread(const char *path, size_t path_len, uint64_t offset, void *buf, size_t len);
HOSTFS_IMPORT("hostfs_pwrite")
extern int32_t vmia_hostfs_pwrite(const char *path, size_t path_len, uint64_t offset, const void *buf, size_t len);
HOSTFS_IMPORT("hostfs_ftruncate")
extern int32_t vmia_hostfs_ftruncate(const char *path, size_t path_len, uint64_t size);
HOSTFS_IMPORT("hostfs_unlink")
extern int32_t vmia_hostfs_unlink(const char *path, size_t path_len);
HOSTFS_IMPORT("hostfs_mkdir")
extern int32_t vmia_hostfs_mkdir(const char *path, size_t path_len);
HOSTFS_IMPORT("hostfs_readdir")
extern int32_t vmia_hostfs_readdir(const char *path, size_t path_len, void *buf, size_t cap);
HOSTFS_IMPORT("hostfs_symlink")
extern int32_t vmia_hostfs_symlink(const char *target, size_t target_len, const char *path, size_t path_len);
HOSTFS_IMPORT("hostfs_readlink")
extern int32_t vmia_hostfs_readlink(const char *path, size_t path_len, char *out, size_t cap);
HOSTFS_IMPORT("hostfs_rename")
extern int32_t vmia_hostfs_rename(const char *from_path, size_t from_len, const char *to_path, size_t to_len);
HOSTFS_IMPORT("hostfs_chmod")
extern int32_t vmia_hostfs_chmod(const char *path, size_t path_len, uint32_t mode);

enum {
    WASM_HOSTFS_WBUF_CAP = 262144, // 256 KiB write-coalescing buffer
    WASM_HOSTFS_PATH_MAX = 1024,
    WASM_HOSTFS_DIR_BUF = 65536,
};

typedef struct WasmHostFile {
    WasmHostFs *fs;
    char path[WASM_HOSTFS_PATH_MAX];
    size_t path_len;
    unsigned open_flags;
    int is_dir;
    uint64_t offset;
    uint64_t wbuf_offset;
    size_t wbuf_len;
    uint8_t *wbuf;
    int dir_done;
} WasmHostFile;

static uint64_t hostfs_ino(const char *path, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)path[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

typedef struct WasmHostDirNode {
    char path[WASM_HOSTFS_PATH_MAX];
    size_t len;
} WasmHostDirNode;

static int build_host_path(const WasmHostFs *fs, KernelFsNode dir, const char *path, char *out, size_t cap,
                           size_t *len_out) {
    const WasmHostDirNode *dnode = (const WasmHostDirNode *)(uintptr_t)dir.handle;
    const char *drel = (dnode && dnode->len) ? dnode->path : "";
    size_t dlen = dnode ? dnode->len : 0;
    const char *rel = path ? path : "";
    while (*rel == '/') rel++;
    size_t rlen = strlen(rel);
    size_t plen = (fs && fs->prefix_len) ? fs->prefix_len : 0;
    size_t need = plen + (plen && (dlen || rlen) ? 1 : 0) + dlen + (dlen && rlen ? 1 : 0) + rlen;
    if (need >= cap) return -LINUX_ENAMETOOLONG;
    size_t pos = 0;
    if (plen) {
        memcpy(out, fs->prefix, plen);
        pos += plen;
        if (dlen || rlen) out[pos++] = '/';
    }
    if (dlen) {
        memcpy(out + pos, drel, dlen);
        pos += dlen;
        if (rlen) out[pos++] = '/';
    }
    if (rlen) {
        memcpy(out + pos, rel, rlen);
        pos += rlen;
    }
    out[pos] = 0;
    if (len_out) *len_out = pos;
    return 0;
}

static void fill_stat(const WasmHostFs *fs, const char *path, size_t path_len, uint64_t size, int kind_mode,
                      int64_t mtime, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->dev = fs ? fs->dev : 0x564d4846u;
    out->ino = hostfs_ino(path, path_len);
    int kind = kind_mode & 3;
    uint32_t perm = (uint32_t)((kind_mode >> 8) & 07777);
    if (kind == 1) {
        out->mode = HOSTFS_S_IFDIR | (perm ? perm : 0755u);
        out->nlink = 2;
    } else if (kind == 2) {
        out->mode = HOSTFS_S_IFLNK | (perm ? perm : 0777u);
        out->nlink = 1;
    } else {
        out->mode = HOSTFS_S_IFREG | (perm ? perm : 0644u);
        out->nlink = 1;
    }
    out->size = (int64_t)size;
    out->blksize = 4096;
    out->blocks = (int64_t)((size + 511u) / 512u);
    out->atime.sec = mtime;
    out->mtime.sec = mtime;
    out->ctime.sec = mtime;
}

static int flush_wbuf(WasmHostFile *f) {
    if (!f->wbuf || f->wbuf_len == 0) return 0;
    int32_t rc = vmia_hostfs_pwrite(f->path, f->path_len, f->wbuf_offset, f->wbuf, f->wbuf_len);
    if (rc < 0) return -LINUX_EIO;
    f->wbuf_len = 0;
    return 0;
}

static int64_t hostfile_pread(void *obj, void *buf, size_t len, int64_t offset) {
    WasmHostFile *f = obj;
    if (offset < 0) return -LINUX_EINVAL;
    if (f->is_dir) return -LINUX_EISDIR;
    int fl = flush_wbuf(f);
    if (fl < 0) return fl;
    if (len == 0) return 0;
    int32_t n = vmia_hostfs_pread(f->path, f->path_len, (uint64_t)offset, buf, len);
    if (n < 0) return -LINUX_EIO;
    return n;
}

static int64_t hostfile_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    WasmHostFile *f = obj;
    int64_t n = hostfile_pread(obj, buf, len, (int64_t)f->offset);
    if (n > 0) f->offset += (uint64_t)n;
    return n;
}

static int64_t hostfile_pwrite(void *obj, const void *buf, size_t len, int64_t offset) {
    WasmHostFile *f = obj;
    if (offset < 0) return -LINUX_EINVAL;
    if (f->is_dir) return -LINUX_EISDIR;
    if (len == 0) return 0;

    if (!f->wbuf) {
        f->wbuf = malloc(WASM_HOSTFS_WBUF_CAP);
        if (!f->wbuf) {
            int32_t rc = vmia_hostfs_pwrite(f->path, f->path_len, (uint64_t)offset, buf, len);
            return rc < 0 ? -LINUX_EIO : (int64_t)rc;
        }
    }

    // Coalesce contiguous writes up to 256 KiB before synchronous loopback flush.
    if (f->wbuf_len > 0 && (uint64_t)offset == f->wbuf_offset + f->wbuf_len &&
        f->wbuf_len + len <= WASM_HOSTFS_WBUF_CAP) {
        memcpy(f->wbuf + f->wbuf_len, buf, len);
        f->wbuf_len += len;
        return (int64_t)len;
    }

    int fl = flush_wbuf(f);
    if (fl < 0) return fl;

    if (len < WASM_HOSTFS_WBUF_CAP) {
        f->wbuf_offset = (uint64_t)offset;
        memcpy(f->wbuf, buf, len);
        f->wbuf_len = len;
        return (int64_t)len;
    }

    int32_t rc = vmia_hostfs_pwrite(f->path, f->path_len, (uint64_t)offset, buf, len);
    return rc < 0 ? -LINUX_EIO : (int64_t)rc;
}

static int64_t hostfile_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    WasmHostFile *f = obj;
    if (open_flags & KOPEN_APPEND) {
        int fl = flush_wbuf(f);
        if (fl < 0) return fl;
        uint64_t sz = 0;
        int32_t is_dir = 0;
        int64_t mtime = 0;
        if (vmia_hostfs_stat(f->path, f->path_len, &sz, &is_dir, &mtime) == 0) f->offset = sz;
    }
    int64_t n = hostfile_pwrite(obj, buf, len, (int64_t)f->offset);
    if (n > 0) f->offset += (uint64_t)n;
    return n;
}

static int64_t hostfile_lseek(void *obj, int64_t offset, int whence) {
    WasmHostFile *f = obj;
    int fl = flush_wbuf(f);
    if (fl < 0) return fl;
    int64_t base = 0;
    if (whence == 0 /* SEEK_SET */) {
        base = 0;
    } else if (whence == 1 /* SEEK_CUR */) {
        base = (int64_t)f->offset;
    } else if (whence == 2 /* SEEK_END */) {
        uint64_t sz = 0;
        int32_t is_dir = 0;
        int64_t mtime = 0;
        if (vmia_hostfs_stat(f->path, f->path_len, &sz, &is_dir, &mtime) != 0) return -LINUX_EIO;
        base = (int64_t)sz;
    } else {
        return -LINUX_EINVAL;
    }
    if (base + offset < 0) return -LINUX_EINVAL;
    f->offset = (uint64_t)(base + offset);
    if (f->is_dir && f->offset == 0) f->dir_done = 0;
    return (int64_t)f->offset;
}

static int hostfile_ftruncate(void *obj, int64_t length) {
    WasmHostFile *f = obj;
    if (length < 0) return -LINUX_EINVAL;
    int fl = flush_wbuf(f);
    if (fl < 0) return fl;
    return vmia_hostfs_ftruncate(f->path, f->path_len, (uint64_t)length) == 0 ? 0 : -LINUX_EIO;
}

static int hostfile_stat(void *obj, KernelStat *out) {
    WasmHostFile *f = obj;
    int fl = flush_wbuf(f);
    if (fl < 0) return fl;
    uint64_t sz = 0;
    int32_t is_dir = 0;
    int64_t mtime = 0;
    if (vmia_hostfs_stat(f->path, f->path_len, &sz, &is_dir, &mtime) != 0) return -LINUX_ENOENT;
    fill_stat(f->fs, f->path, f->path_len, sz, is_dir, mtime, out);
    return 0;
}

static int hostfile_fsync(void *obj, int data_only) {
    (void)data_only;
    return flush_wbuf(obj);
}

static int64_t hostfile_getdents(void *obj, void *buf, size_t capacity) {
    WasmHostFile *f = obj;
    if (!f->is_dir) return -LINUX_ENOTDIR;
    if (f->dir_done) return 0;

    uint8_t *raw = malloc(WASM_HOSTFS_DIR_BUF);
    if (!raw) return -LINUX_ENOMEM;
    int32_t total = vmia_hostfs_readdir(f->path, f->path_len, raw, WASM_HOSTFS_DIR_BUF);
    if (total < 0) {
        free(raw);
        return -LINUX_EIO;
    }

    size_t pos = 0;
    size_t out_used = 0;
    int64_t idx = 1;
    while (pos < (size_t)total) {
        const char *name = (const char *)(raw + pos);
        size_t nlen = strnlen(name, (size_t)total - pos);
        if (pos + nlen + 2 > (size_t)total) break;
        uint8_t is_dir = raw[pos + nlen + 1];
        pos += nlen + 2;

        uint8_t dtype = is_dir ? HOSTFS_DT_DIR : HOSTFS_DT_REG;
        size_t reclen = (19u + nlen + 1u + 7u) & ~7u;
        if (out_used + reclen > capacity) break;
        uint8_t *dst = (uint8_t *)buf + out_used;
        memset(dst, 0, reclen);
        uint64_t ino = hostfs_ino(name, nlen);
        uint16_t rec16 = (uint16_t)reclen;
        memcpy(dst + 0, &ino, 8);
        memcpy(dst + 8, &idx, 8);
        memcpy(dst + 16, &rec16, 2);
        dst[18] = dtype;
        memcpy(dst + 19, name, nlen);
        dst[19 + nlen] = 0;
        out_used += reclen;
        idx++;
    }
    free(raw);
    f->dir_done = 1;
    return (int64_t)out_used;
}

static void hostfile_close(void *obj) {
    WasmHostFile *f = obj;
    if (!f) return;
    (void)flush_wbuf(f);
    free(f->wbuf);
    free(f);
}

static int hostfile_get_flags(void *obj) {
    WasmHostFile *f = obj;
    return (int)f->open_flags;
}

static int hostfile_set_flags(void *obj, unsigned open_flags) {
    WasmHostFile *f = obj;
    f->open_flags = (f->open_flags & KOPEN_ACCMODE) | (open_flags & ~KOPEN_ACCMODE);
    return 0;
}

static const KernelFileOps wasm_hostfs_file_ops = {
    .scope = KSCOPE_INSTANCE,
    .read = hostfile_read,
    .write = hostfile_write,
    .pread = hostfile_pread,
    .pwrite = hostfile_pwrite,
    .lseek = hostfile_lseek,
    .getdents = hostfile_getdents,
    .ftruncate = hostfile_ftruncate,
    .get_flags = hostfile_get_flags,
    .set_flags = hostfile_set_flags,
    .stat = hostfile_stat,
    .fsync = hostfile_fsync,
    .close = hostfile_close,
};

static int hostfs_open_op(void *fs_ptr, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                          const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner;
    WasmHostFs *fs = fs_ptr;
    char full[WASM_HOSTFS_PATH_MAX];
    size_t flen = 0;
    int prc = build_host_path(fs, dir, path, full, sizeof(full), &flen);
    if (prc != 0) return prc;

    uint64_t sz = 0;
    int32_t kind_mode = 0;
    int64_t mtime = 0;
    int exists = (vmia_hostfs_stat(full, flen, &sz, &kind_mode, &mtime) == 0);
    int is_dir = ((kind_mode & 3) == 1);

    if (!exists) {
        if (!(kflags & KOPEN_CREAT)) return -LINUX_ENOENT;
        if (vmia_hostfs_open(full, flen, 1, (kflags & KOPEN_TRUNC) ? 1 : 0) != 0) return -LINUX_EIO;
        if (mode & 07777u) (void)vmia_hostfs_chmod(full, flen, mode & 07777u);
        is_dir = 0;
    } else {
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        if ((kflags & KOPEN_DIRECTORY) && !is_dir) return -LINUX_ENOTDIR;
        if (!is_dir && (kflags & KOPEN_TRUNC)) {
            if (vmia_hostfs_ftruncate(full, flen, 0) != 0) return -LINUX_EIO;
        }
    }

    WasmHostFile *f = calloc(1, sizeof(*f));
    if (!f) return -LINUX_ENOMEM;
    f->fs = fs;
    memcpy(f->path, full, flen + 1);
    f->path_len = flen;
    f->open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_APPEND | KOPEN_NONBLOCK | KOPEN_PATH));
    f->is_dir = is_dir;

    memset(out, 0, sizeof(*out));
    out->resource.metadata = f;
    out->resource.kind = GUEST_FILE_KERNEL;
    out->resource.ops = &wasm_hostfs_file_ops;
    return 0;
}

static int hostfs_stat_op(void *fs_ptr, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)nofollow;
    WasmHostFs *fs = fs_ptr;
    char full[WASM_HOSTFS_PATH_MAX];
    size_t flen = 0;
    int prc = build_host_path(fs, dir, path, full, sizeof(full), &flen);
    if (prc != 0) return prc;
    uint64_t sz = 0;
    int32_t kind_mode = 0;
    int64_t mtime = 0;
    if (vmia_hostfs_stat(full, flen, &sz, &kind_mode, &mtime) != 0) return -LINUX_ENOENT;
    fill_stat(fs, full, flen, sz, kind_mode, mtime, out);
    return 0;
}

static int hostfs_lookup_op(void *fs_ptr, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    WasmHostFs *fs = fs_ptr;
    char full[WASM_HOSTFS_PATH_MAX];
    size_t flen = 0;
    int prc = build_host_path(fs, dir, name, full, sizeof(full), &flen);
    if (prc != 0) return prc;
    uint64_t sz = 0;
    int32_t kind_mode = 0;
    int64_t mtime = 0;
    if (vmia_hostfs_stat(full, flen, &sz, &kind_mode, &mtime) != 0) return -LINUX_ENOENT;
    if (out) fill_stat(fs, full, flen, sz, kind_mode, mtime, out);
    if (child) {
        child->handle = 0;
        child->aux = 0;
        if ((kind_mode & 3) == 1) {
            WasmHostDirNode *node = calloc(1, sizeof(*node));
            if (!node) return -LINUX_ENOMEM;
            /* Store path relative to fs root (without fs->prefix) */
            const WasmHostDirNode *parent = (const WasmHostDirNode *)(uintptr_t)dir.handle;
            size_t plen = parent ? parent->len : 0;
            size_t nlen = strlen(name ? name : "");
            if (plen + (plen && nlen ? 1 : 0) + nlen < sizeof(node->path)) {
                size_t p = 0;
                if (plen) {
                    memcpy(node->path, parent->path, plen);
                    p += plen;
                    if (nlen) node->path[p++] = '/';
                }
                if (nlen) {
                    memcpy(node->path + p, name, nlen);
                    p += nlen;
                }
                node->path[p] = 0;
                node->len = p;
            }
            child->handle = (uint64_t)(uintptr_t)node;
        }
    }
    return 0;
}

static void hostfs_node_release_op(void *fs_ptr, KernelFsNode node) {
    (void)fs_ptr;
    free((void *)(uintptr_t)node.handle);
}

static int hostfs_mkdir_op(void *fs_ptr, KernelFsNode dir, const char *path, uint32_t mode,
                           const KernelNewOwner *owner) {
    (void)mode;
    (void)owner;
    WasmHostFs *fs = fs_ptr;
    char full[WASM_HOSTFS_PATH_MAX];
    size_t flen = 0;
    int prc = build_host_path(fs, dir, path, full, sizeof(full), &flen);
    if (prc != 0) return prc;
    return vmia_hostfs_mkdir(full, flen) == 0 ? 0 : -LINUX_EIO;
}

static int hostfs_unlink_op(void *fs_ptr, KernelFsNode dir, const char *path, int remove_directory) {
    (void)remove_directory;
    WasmHostFs *fs = fs_ptr;
    char full[WASM_HOSTFS_PATH_MAX];
    size_t flen = 0;
    int prc = build_host_path(fs, dir, path, full, sizeof(full), &flen);
    if (prc != 0) return prc;
    return vmia_hostfs_unlink(full, flen) == 0 ? 0 : -LINUX_ENOENT;
}

static int hostfs_symlink_op(void *fs_ptr, const char *target, KernelFsNode dir, const char *path,
                             const KernelNewOwner *owner) {
    (void)owner;
    WasmHostFs *fs = fs_ptr;
    if (!target) return -LINUX_EINVAL;
    char full[WASM_HOSTFS_PATH_MAX];
    size_t flen = 0;
    int prc = build_host_path(fs, dir, path, full, sizeof(full), &flen);
    if (prc != 0) return prc;
    return vmia_hostfs_symlink(target, strlen(target), full, flen) == 0 ? 0 : -LINUX_EIO;
}

static int64_t hostfs_readlink_op(void *fs_ptr, KernelFsNode dir, const char *path, char *out, size_t cap) {
    WasmHostFs *fs = fs_ptr;
    char full[WASM_HOSTFS_PATH_MAX];
    size_t flen = 0;
    int prc = build_host_path(fs, dir, path, full, sizeof(full), &flen);
    if (prc != 0) return prc;
    int32_t n = vmia_hostfs_readlink(full, flen, out, cap);
    return n < 0 ? -LINUX_ENOENT : (int64_t)n;
}

static int hostfs_rename_op(void *fs_ptr, KernelFsNode from, const char *from_path, KernelFsNode to,
                            const char *to_path, unsigned flags) {
    if (flags & ~(unsigned)KERNEL_RENAME_NOREPLACE) return -LINUX_EINVAL; // no exchange
    WasmHostFs *fs = fs_ptr;
    char src[WASM_HOSTFS_PATH_MAX], dst[WASM_HOSTFS_PATH_MAX];
    size_t slen = 0, dlen = 0;
    int rc = build_host_path(fs, from, from_path, src, sizeof(src), &slen);
    if (rc != 0) return rc;
    rc = build_host_path(fs, to, to_path, dst, sizeof(dst), &dlen);
    if (rc != 0) return rc;
    // The host's rename replaces: asked first. Where the instance runs on several workers
    // (vmia-mt.wasm), another one may take the name in between.
    uint64_t size = 0;
    int32_t kind = 0;
    int64_t mtime = 0;
    if ((flags & KERNEL_RENAME_NOREPLACE) && !vmia_hostfs_stat(dst, dlen, &size, &kind, &mtime)) return -LINUX_EEXIST;
    return vmia_hostfs_rename(src, slen, dst, dlen) == 0 ? 0 : -LINUX_ENOENT;
}

static int hostfs_chmod_op(void *fs_ptr, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    (void)nofollow;
    WasmHostFs *fs = fs_ptr;
    char full[WASM_HOSTFS_PATH_MAX];
    size_t flen = 0;
    int prc = build_host_path(fs, dir, path, full, sizeof(full), &flen);
    if (prc != 0) return prc;
    return vmia_hostfs_chmod(full, flen, mode & 07777u) == 0 ? 0 : -LINUX_ENOENT;
}

static int hostfs_chown_op(void *fs_ptr, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid,
                           uint32_t mode, int nofollow) {
    (void)fs_ptr; (void)dir; (void)path; (void)uid; (void)gid; (void)mode; (void)nofollow;
    return 0;
}

static int hostfs_utimens_op(void *fs_ptr, KernelFsNode dir, const char *path, const KernelTimespec times[2],
                             int nofollow) {
    (void)fs_ptr; (void)dir; (void)path; (void)times; (void)nofollow;
    return 0;
}

int wasm_hostfs_is_available(void) {
    return vmia_hostfs_available() != 0;
}

void wasm_hostfs_init(WasmHostFs *fs) {
    wasm_hostfs_init_prefix(fs, "");
}

void wasm_hostfs_init_prefix(WasmHostFs *fs, const char *prefix) {
    memset(fs, 0, sizeof(*fs));
    fs->dev = (prefix && prefix[0]) ? 0x564d4855u : 0x564d4846u;
    if (prefix && prefix[0]) {
        size_t n = strlen(prefix);
        if (n >= sizeof(fs->prefix)) n = sizeof(fs->prefix) - 1;
        memcpy(fs->prefix, prefix, n);
        fs->prefix[n] = 0;
        fs->prefix_len = n;
    }
}

static int hostfs_cache_policy(void *fs_ptr) {
    const WasmHostFs *fs = fs_ptr;
    // Instance-owned __upper__ overlay layer -> TRUST (enables core/fs/dcache.h positive + negative entries).
    // External /workspace mount -> NONE (always sees live host Finder/IDE edits).
    return (fs && fs->prefix_len > 0) ? KERNEL_FS_CACHE_TRUST : KERNEL_FS_CACHE_NONE;
}

static int hostfs_describe_op(void *fs_ptr, KernelFsNode node, char *out, size_t cap) {
    (void)fs_ptr;
    const WasmHostDirNode *dnode = (const WasmHostDirNode *)(uintptr_t)node.handle;
    const char *rel = (dnode && dnode->len) ? dnode->path : "";
    while (*rel == '/') rel++;
    int n = snprintf(out, cap, "/%s", rel);
    return (n < 0 || (size_t)n >= cap) ? -LINUX_ENAMETOOLONG : 0;
}

static int hostfs_describe_file_op(void *fs_ptr, const GuestFdResource *file, char *out, size_t cap) {
    const WasmHostFs *fs = fs_ptr;
    if (!file || file->ops != &wasm_hostfs_file_ops || !file->metadata) return -LINUX_ENOENT;
    WasmHostFile *f = (WasmHostFile *)file->metadata;
    if (f->fs != fs) return -LINUX_ENOENT;
    (void)flush_wbuf(f);
    const char *rel = f->path;
    if (fs->prefix_len > 0 && strncmp(rel, fs->prefix, fs->prefix_len) == 0) {
        rel += fs->prefix_len;
        if (*rel == '/') rel++;
    }
    while (*rel == '/') rel++;
    int n = snprintf(out, cap, "/%s", rel);
    return (n < 0 || (size_t)n >= cap) ? -LINUX_ENAMETOOLONG : 0;
}

static int hostfs_snapshot_op(void *fs_ptr, KernelFsSnapshot *out) {
    const WasmHostFs *fs = fs_ptr;
    strcpy(out->kind, "dir");
    snprintf(out->identity, sizeof(out->identity), "hostfs:%s",
             (fs && fs->prefix_len > 0) ? fs->prefix : "/");
    out->rebind = 1;
    return 0;
}

const KernelFsOps wasm_hostfs_ops = {
    .open = hostfs_open_op,
    .stat = hostfs_stat_op,
    .lookup = hostfs_lookup_op,
    .cache_policy = hostfs_cache_policy,
    .readlink = hostfs_readlink_op,
    .mkdir = hostfs_mkdir_op,
    .unlink = hostfs_unlink_op,
    .rename = hostfs_rename_op,
    .symlink = hostfs_symlink_op,
    .chmod = hostfs_chmod_op,
    .chown = hostfs_chown_op,
    .utimens = hostfs_utimens_op,
    .describe = hostfs_describe_op,
    .describe_file = hostfs_describe_file_op,
    .node_release = hostfs_node_release_op,
    .snapshot = hostfs_snapshot_op,
    .concurrent = 1,
};
