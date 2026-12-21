// Linux binfmt_misc registry and virtual filesystem (core/task/binfmt_misc.h).

#include "core/fs/binfmt_misc.h"
#include "core/fd/fd_events.h"
#include "core/fd/fd_table.h"
#include "core/fs/kernfs.h"
#include "core/fs/mount_space.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    BINFMTFS_MAGIC = 0x42494e46, // Linux BINFMTFS_MAGIC ("BINF")
    INO_ROOT = 1,
    INO_STATUS = 2,
    INO_REGISTER = 3,
    INO_RULE_BASE = 16,
};

static void bm_lock(KernelBinfmtMisc *bm) {
    uint32_t expected = 0;
    while (!atomic_compare_exchange_weak_explicit(&bm->lock, &expected, 1, memory_order_acquire, memory_order_relaxed))
        expected = 0;
}

static void bm_unlock(KernelBinfmtMisc *bm) {
    atomic_store_explicit(&bm->lock, 0, memory_order_release);
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Decodes a binfmt_misc magic/mask field (supports \xHH hex escapes).
static int decode_magic(const char *src, size_t len, unsigned char *dst, size_t cap, size_t *out_len) {
    size_t n = 0;
    for (size_t i = 0; i < len;) {
        if (n >= cap) return -LINUX_EINVAL;
        if (src[i] == '\\') {
            if (i + 3 >= len || src[i + 1] != 'x') return -LINUX_EINVAL;
            int hi = hex_val(src[i + 2]), lo = hex_val(src[i + 3]);
            if (hi < 0 || lo < 0) return -LINUX_EINVAL;
            dst[n++] = (unsigned char)((hi << 4) | lo);
            i += 4;
        } else {
            dst[n++] = (unsigned char)src[i++];
        }
    }
    *out_len = n;
    return 0;
}

static int valid_rule_name(const char *name) {
    if (!name[0]) return 0;
    if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, "register") || !strcmp(name, "status"))
        return 0;
    for (const char *p = name; *p; ++p)
        if (*p == '/' || (unsigned char)*p < 0x20) return 0;
    return 1;
}

static int parse_control_cmd(const char *buf, size_t len, int *cmd_out) {
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ' || buf[len - 1] == '\t'))
        --len;
    if (len == 1 && buf[0] == '0') { *cmd_out = 0; return 0; }
    if (len == 1 && buf[0] == '1') { *cmd_out = 1; return 0; }
    if (len == 2 && buf[0] == '-' && buf[1] == '1') { *cmd_out = -1; return 0; }
    return -LINUX_EINVAL;
}

int kernel_binfmt_register(KernelBinfmtMisc *bm, const char *buf, size_t len) {
    if (!bm || !buf || len < 11) return -LINUX_EINVAL;
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) --len;
    if (len < 11) return -LINUX_EINVAL;
    char sep = buf[0];
    if ((unsigned char)sep < 0x20 || sep == '/') return -LINUX_EINVAL;

    // Split into 7 fields: name, type, offset, magic, mask, interpreter, flags.
    const char *fields[7];
    size_t flens[7];
    size_t pos = 1;
    for (int i = 0; i < 6; ++i) {
        fields[i] = buf + pos;
        const char *next = memchr(buf + pos, (unsigned char)sep, len - pos);
        if (!next) return -LINUX_EINVAL;
        flens[i] = (size_t)(next - (buf + pos));
        pos = (size_t)(next - buf) + 1;
    }
    fields[6] = buf + pos;
    flens[6] = len - pos;

    KernelBinfmtRule rule;
    memset(&rule, 0, sizeof(rule));
    rule.used = 1;
    rule.enabled = 1;

    if (!flens[0] || flens[0] >= sizeof(rule.name)) return -LINUX_EINVAL;
    memcpy(rule.name, fields[0], flens[0]);
    rule.name[flens[0]] = '\0';
    if (!valid_rule_name(rule.name)) return -LINUX_EINVAL;

    if (flens[1] != 1 || (fields[1][0] != 'M' && fields[1][0] != 'E')) return -LINUX_EINVAL;
    rule.type = (uint8_t)fields[1][0];

    if (rule.type == 'M') {
        if (flens[2] > 0) {
            uint64_t off = 0;
            for (size_t i = 0; i < flens[2]; ++i) {
                if (fields[2][i] < '0' || fields[2][i] > '9') return -LINUX_EINVAL;
                off = off * 10 + (uint64_t)(fields[2][i] - '0');
                if (off > 1024 * 1024) return -LINUX_EINVAL;
            }
            rule.offset = (uint32_t)off;
        }
        size_t mlen = 0;
        if (decode_magic(fields[3], flens[3], rule.magic, sizeof(rule.magic), &mlen) || mlen == 0)
            return -LINUX_EINVAL;
        rule.magic_len = (uint8_t)mlen;
        if (flens[4] > 0) {
            size_t klen = 0;
            if (decode_magic(fields[4], flens[4], rule.mask, sizeof(rule.mask), &klen) || klen != mlen)
                return -LINUX_EINVAL;
            rule.has_mask = 1;
        } else {
            memset(rule.mask, 0xff, mlen);
        }
    } else {
        // Extension rule: offset and mask must be empty; magic holds extension (without leading '.').
        if (flens[2] != 0 || flens[4] != 0 || !flens[3] || flens[3] >= sizeof(rule.magic))
            return -LINUX_EINVAL;
        if (memchr(fields[3], '/', flens[3])) return -LINUX_EINVAL;
        memcpy(rule.magic, fields[3], flens[3]);
        rule.magic_len = (uint8_t)flens[3];
    }

    if (!flens[5] || flens[5] >= sizeof(rule.interpreter) || fields[5][0] != '/') return -LINUX_EINVAL;
    memcpy(rule.interpreter, fields[5], flens[5]);
    rule.interpreter[flens[5]] = '\0';

    for (size_t i = 0; i < flens[6]; ++i) {
        switch (fields[6][i]) {
        case 'P': rule.flags |= KERNEL_BINFMT_PRESERVE_ARGV0; break;
        case 'O': rule.flags |= KERNEL_BINFMT_OPEN_BINARY; break;
        case 'C': rule.flags |= KERNEL_BINFMT_CREDENTIALS; break;
        case 'F': rule.flags |= KERNEL_BINFMT_FIX_BINARY; break;
        default: return -LINUX_EINVAL;
        }
    }

    bm_lock(bm);
    int free_slot = -1;
    for (int i = 0; i < KERNEL_BINFMT_MAX; ++i) {
        if (bm->rules[i].used) {
            if (!strcmp(bm->rules[i].name, rule.name)) {
                bm_unlock(bm);
                return -LINUX_EEXIST;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        bm_unlock(bm);
        return -LINUX_ENOSPC;
    }
    bm->rules[free_slot] = rule;
    bm_unlock(bm);
    return 0;
}

static int rule_matches(const KernelBinfmtRule *r, const char *path, const unsigned char *head, size_t head_len) {
    if (!r->used || !r->enabled) return 0;
    if (r->type == 'M') {
        if ((uint64_t)r->offset + r->magic_len > head_len) return 0;
        const unsigned char *p = head + r->offset;
        for (size_t i = 0; i < r->magic_len; ++i)
            if ((p[i] & r->mask[i]) != (r->magic[i] & r->mask[i])) return 0;
        return 1;
    }
    // Type 'E': match filename extension after last '.' in basename.
    if (!path) return 0;
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    if (!dot || dot == base) return 0;
    const char *ext = dot + 1;
    return strlen(ext) == r->magic_len && memcmp(ext, r->magic, r->magic_len) == 0;
}

int kernel_binfmt_match(KernelBinfmtMisc *bm, const char *path, const unsigned char *head, size_t head_len,
                        char interpreter[KERNEL_BINFMT_INTERP_MAX], uint32_t *flags_out) {
    if (!bm) return 0;
    bm_lock(bm);
    if (bm->disabled) {
        bm_unlock(bm);
        return 0;
    }
    for (int i = 0; i < KERNEL_BINFMT_MAX; ++i) {
        if (rule_matches(&bm->rules[i], path, head, head_len)) {
            strcpy(interpreter, bm->rules[i].interpreter);
            if (flags_out) *flags_out = bm->rules[i].flags;
            bm_unlock(bm);
            return 1;
        }
    }
    bm_unlock(bm);
    return 0;
}

size_t kernel_binfmt_format_status(KernelBinfmtMisc *bm, char *out, size_t cap) {
    bm_lock(bm);
    int dis = bm->disabled;
    bm_unlock(bm);
    const char *s = dis ? "disabled\n" : "enabled\n";
    size_t n = strlen(s);
    if (n >= cap) n = cap ? cap - 1 : 0;
    if (n) memcpy(out, s, n);
    if (cap) out[n] = '\0';
    return n;
}

int kernel_binfmt_write_status(KernelBinfmtMisc *bm, const char *buf, size_t len) {
    int cmd;
    int err = parse_control_cmd(buf, len, &cmd);
    if (err) return err;
    bm_lock(bm);
    if (cmd == 0) bm->disabled = 1;
    else if (cmd == 1) bm->disabled = 0;
    else memset(bm->rules, 0, sizeof(bm->rules));
    bm_unlock(bm);
    return 0;
}

int kernel_binfmt_format_rule(KernelBinfmtMisc *bm, const char *name, char *out, size_t cap, size_t *out_len) {
    if (!bm || !name || !out || !cap) return -LINUX_EINVAL;
    bm_lock(bm);
    const KernelBinfmtRule *found = NULL;
    for (int i = 0; i < KERNEL_BINFMT_MAX; ++i)
        if (bm->rules[i].used && !strcmp(bm->rules[i].name, name)) { found = &bm->rules[i]; break; }
    if (!found) {
        bm_unlock(bm);
        return -LINUX_ENOENT;
    }
    KernelBinfmtRule r = *found;
    bm_unlock(bm);

    char fstr[8];
    size_t fi = 0;
    if (r.flags & KERNEL_BINFMT_PRESERVE_ARGV0) fstr[fi++] = 'P';
    if (r.flags & KERNEL_BINFMT_OPEN_BINARY) fstr[fi++] = 'O';
    if (r.flags & KERNEL_BINFMT_CREDENTIALS) fstr[fi++] = 'C';
    if (r.flags & KERNEL_BINFMT_FIX_BINARY) fstr[fi++] = 'F';
    fstr[fi] = '\0';

    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, cap - pos, "%s\ninterpreter %s\nflags: %s\n",
                            r.enabled ? "enabled" : "disabled", r.interpreter, fstr);
    if (r.type == 'M') {
        pos += (size_t)snprintf(out + pos, cap - pos, "offset %u\nmagic ", r.offset);
        for (size_t i = 0; i < r.magic_len && pos + 3 < cap; ++i)
            pos += (size_t)snprintf(out + pos, cap - pos, "%02x", r.magic[i]);
        if (pos + 1 < cap) out[pos++] = '\n';
        if (r.has_mask) {
            pos += (size_t)snprintf(out + pos, cap - pos, "mask ");
            for (size_t i = 0; i < r.magic_len && pos + 3 < cap; ++i)
                pos += (size_t)snprintf(out + pos, cap - pos, "%02x", r.mask[i]);
            if (pos + 1 < cap) out[pos++] = '\n';
        }
    } else {
        pos += (size_t)snprintf(out + pos, cap - pos, "extension .%.*s\n", (int)r.magic_len, (const char *)r.magic);
    }
    if (pos >= cap) pos = cap - 1;
    out[pos] = '\0';
    if (out_len) *out_len = pos;
    return 0;
}

int kernel_binfmt_write_rule(KernelBinfmtMisc *bm, const char *name, const char *buf, size_t len) {
    int cmd;
    int err = parse_control_cmd(buf, len, &cmd);
    if (err) return err;
    bm_lock(bm);
    for (int i = 0; i < KERNEL_BINFMT_MAX; ++i) {
        if (bm->rules[i].used && !strcmp(bm->rules[i].name, name)) {
            if (cmd == 0) bm->rules[i].enabled = 0;
            else if (cmd == 1) bm->rules[i].enabled = 1;
            else memset(&bm->rules[i], 0, sizeof(bm->rules[i]));
            bm_unlock(bm);
            return 0;
        }
    }
    bm_unlock(bm);
    return -LINUX_ENOENT;
}

// ---- Virtual filesystem (/proc/sys/fs/binfmt_misc) ----------------------------------------------

typedef enum {
    BM_FILE_DIR = 0,
    BM_FILE_STATUS = 1,
    BM_FILE_REGISTER = 2,
    BM_FILE_RULE = 3,
} BinfmtFileKind;

typedef struct {
    KernelBinfmtMisc *bm;
    BinfmtFileKind kind;
    uint64_t ino;
    int64_t offset;
    char name[KERNEL_BINFMT_NAME_MAX];
} BinfmtFile;

static uint32_t bm_poll(void *obj) {
    (void)obj;
    return GUEST_EVENT_DEFAULT_POLL;
}

static int bm_fstat(void *obj, KernelStat *out) {
    BinfmtFile *f = obj;
    memset(out, 0, sizeof(*out));
    out->ino = f->ino;
    out->blksize = 4096;
    if (f->kind == BM_FILE_DIR) {
        out->mode = 0040755u;
        out->nlink = 2;
    } else if (f->kind == BM_FILE_REGISTER) {
        out->mode = 0100200u;
        out->nlink = 1;
    } else {
        out->mode = 0100644u;
        out->nlink = 1;
    }
    return 0;
}

static int bm_fstatfs(void *obj, KernelStatfs *out) {
    (void)obj;
    memset(out, 0, sizeof(*out));
    out->f_type = BINFMTFS_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
    return 0;
}

static int64_t bm_pread(void *obj, void *buf, size_t len, int64_t offset) {
    BinfmtFile *f = obj;
    if (offset < 0) return -LINUX_EINVAL;
    if (f->kind == BM_FILE_DIR) return -LINUX_EISDIR;
    if (f->kind == BM_FILE_REGISTER) return -LINUX_EPERM;
    char text[1024];
    size_t tlen = 0;
    if (f->kind == BM_FILE_STATUS) {
        tlen = kernel_binfmt_format_status(f->bm, text, sizeof(text));
    } else {
        int err = kernel_binfmt_format_rule(f->bm, f->name, text, sizeof(text), &tlen);
        if (err) return err;
    }
    if ((size_t)offset >= tlen || !len) return 0;
    size_t avail = tlen - (size_t)offset;
    if (len > avail) len = avail;
    memcpy(buf, text + offset, len);
    return (int64_t)len;
}

static int64_t bm_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    BinfmtFile *f = obj;
    int64_t n = bm_pread(obj, buf, len, f->offset);
    if (n > 0) f->offset += n;
    return n;
}

static int64_t bm_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    BinfmtFile *f = obj;
    if (f->kind == BM_FILE_DIR) return -LINUX_EISDIR;
    int err = 0;
    if (f->kind == BM_FILE_REGISTER) err = kernel_binfmt_register(f->bm, (const char *)buf, len);
    else if (f->kind == BM_FILE_STATUS) err = kernel_binfmt_write_status(f->bm, (const char *)buf, len);
    else err = kernel_binfmt_write_rule(f->bm, f->name, (const char *)buf, len);
    return err ? err : (int64_t)len;
}

static int64_t bm_lseek(void *obj, int64_t offset, int whence) {
    BinfmtFile *f = obj;
    int64_t base = whence == 0 ? 0 : whence == 1 ? f->offset : -1;
    if (base < 0 || base + offset < 0) return -LINUX_EINVAL;
    f->offset = base + offset;
    return f->offset;
}

static int64_t bm_getdents(void *obj, void *buf, size_t cap) {
    BinfmtFile *f = obj;
    if (f->kind != BM_FILE_DIR) return -LINUX_ENOTDIR;
    char names[KERNEL_BINFMT_MAX + 4][KERNEL_BINFMT_NAME_MAX];
    uint64_t inos[KERNEL_BINFMT_MAX + 4];
    uint8_t types[KERNEL_BINFMT_MAX + 4];
    size_t count = 0;

    strcpy(names[count], "."); inos[count] = INO_ROOT; types[count++] = 4;
    strcpy(names[count], ".."); inos[count] = INO_ROOT; types[count++] = 4;
    strcpy(names[count], "register"); inos[count] = INO_REGISTER; types[count++] = 8;
    strcpy(names[count], "status"); inos[count] = INO_STATUS; types[count++] = 8;

    bm_lock(f->bm);
    for (int i = 0; i < KERNEL_BINFMT_MAX; ++i) {
        if (f->bm->rules[i].used) {
            strcpy(names[count], f->bm->rules[i].name);
            inos[count] = (uint64_t)(INO_RULE_BASE + i);
            types[count++] = 8;
        }
    }
    bm_unlock(f->bm);

    size_t written = 0;
    while ((size_t)f->offset < count) {
        size_t i = (size_t)f->offset;
        size_t n = kernel_dirent64((unsigned char *)buf + written, cap - written, inos[i],
                                   (int64_t)(i + 1), types[i], names[i]);
        if (!n) return written ? (int64_t)written : -LINUX_EINVAL;
        written += n;
        f->offset++;
    }
    return (int64_t)written;
}

static int bm_ftruncate(void *obj, int64_t length) {
    (void)obj; (void)length;
    return 0;
}

static void bm_close(void *obj) { free(obj); }

static const KernelFileOps binfmt_file_ops = {
    .scope = KSCOPE_INSTANCE,
    .concurrent = 1,
    .read = bm_read,
    .write = bm_write,
    .pread = bm_pread,
    .lseek = bm_lseek,
    .getdents = bm_getdents,
    .ftruncate = bm_ftruncate,
    .stat = bm_fstat,
    .statfs = bm_fstatfs,
    .poll_mask = bm_poll,
    .close = bm_close,
};

static int bm_resolve(KernelBinfmtMisc *bm, const char *path, BinfmtFileKind *kind, uint64_t *ino) {
    if (!path || !path[0] || !strcmp(path, ".")) {
        *kind = BM_FILE_DIR;
        *ino = INO_ROOT;
        return 0;
    }
    if (strchr(path, '/')) return -LINUX_ENOENT;
    if (!strcmp(path, "status")) { *kind = BM_FILE_STATUS; *ino = INO_STATUS; return 0; }
    if (!strcmp(path, "register")) { *kind = BM_FILE_REGISTER; *ino = INO_REGISTER; return 0; }
    bm_lock(bm);
    for (int i = 0; i < KERNEL_BINFMT_MAX; ++i) {
        if (bm->rules[i].used && !strcmp(bm->rules[i].name, path)) {
            *kind = BM_FILE_RULE;
            *ino = (uint64_t)(INO_RULE_BASE + i);
            bm_unlock(bm);
            return 0;
        }
    }
    bm_unlock(bm);
    return -LINUX_ENOENT;
}

static int binfmt_fs_open(void *fs, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                          const KernelNewOwner *owner, KernelOpened *out) {
    (void)dir; (void)mode; (void)owner;
    KernelBinfmtMisc *bm = fs;
    if (!bm) return -LINUX_ENODEV;
    BinfmtFileKind kind;
    uint64_t ino;
    int err = bm_resolve(bm, path, &kind, &ino);
    if (err) return err;
    unsigned acc = (unsigned)(flags & 3u);
    if (kind == BM_FILE_DIR && acc != 0) return -LINUX_EISDIR;
    if (kind == BM_FILE_REGISTER && acc == 0) return -LINUX_EACCES;
    BinfmtFile *f = calloc(1, sizeof(*f));
    if (!f) return -LINUX_ENOMEM;
    f->bm = bm;
    f->kind = kind;
    f->ino = ino;
    if (kind == BM_FILE_RULE) {
        strncpy(f->name, path, sizeof(f->name) - 1);
        f->name[sizeof(f->name) - 1] = '\0';
    }
    *out = (KernelOpened){.resource = {.ops = &binfmt_file_ops, .metadata = f}};
    return 0;
}

static int binfmt_fs_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)dir; (void)nofollow;
    KernelBinfmtMisc *bm = fs;
    if (!bm) return -LINUX_ENODEV;
    BinfmtFileKind kind;
    uint64_t ino;
    int err = bm_resolve(bm, path, &kind, &ino);
    if (err) return err;
    memset(out, 0, sizeof(*out));
    out->ino = ino;
    out->blksize = 4096;
    if (kind == BM_FILE_DIR) { out->mode = 0040755u; out->nlink = 2; }
    else if (kind == BM_FILE_REGISTER) { out->mode = 0100200u; out->nlink = 1; }
    else { out->mode = 0100644u; out->nlink = 1; }
    return 0;
}

static int binfmt_fs_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)fs; (void)dir; (void)path;
    memset(out, 0, sizeof(*out));
    out->f_type = BINFMTFS_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
    return 0;
}

static int binfmt_fs_owns(void *fs, const GuestFdResource *file) {
    if (!file || file->ops != &binfmt_file_ops) return 0;
    return ((const BinfmtFile *)file->metadata)->bm == fs;
}

static int binfmt_fs_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap) {
    if (!binfmt_fs_owns(fs, file)) return -LINUX_ENOENT;
    const BinfmtFile *entry = file->metadata;
    const char *name = entry->kind == BM_FILE_STATUS ? "status" :
                       entry->kind == BM_FILE_REGISTER ? "register" : entry->name;
    int length = snprintf(out, cap, "/%s", name);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

static int binfmt_fs_snapshot(void *fs, KernelFsSnapshot *out) {
    (void)fs;
    strcpy(out->kind, "binfmt_misc");
    return 0;
}

const KernelFsOps kernel_binfmt_fs_ops = {
    .owns = binfmt_fs_owns,
    .describe_file = binfmt_fs_describe_file,
    .open = binfmt_fs_open,
    .stat = binfmt_fs_stat,
    .statfs = binfmt_fs_statfs,
    .snapshot = binfmt_fs_snapshot,
    .concurrent = 1,
};

static int bm_type_mount(struct Instance *instance, GuestFdTable *files, const char *source, const char *data,
                         KernelMountRecord *record) {
    (void)files; (void)source; (void)data; (void)record;
    return instance && instance->binfmt ? 0 : -LINUX_ENODEV;
}

static void bm_type_unmount(struct Instance *instance, const KernelMountRecord *record, int force) {
    (void)instance; (void)record; (void)force;
}

static int bm_type_attach(struct Instance *instance, const KernelMountRecord *record, void **fs,
                          const KernelFsOps **ops, KernelFsNode *root, const struct KernelFiles *files) {
    (void)files;
    (void)record;
    if (!instance || !instance->binfmt) return -LINUX_ENODEV;
    *fs = instance->binfmt;
    *ops = &kernel_binfmt_fs_ops;
    *root = (KernelFsNode){0};
    return 0;
}

static void bm_type_detach(void *fs) { (void)fs; }

const KernelFsType kernel_binfmt_fs_type = {
    .name = "binfmt_misc",
    .nodev = 1,
    .user_mountable = 0,
    .mount = bm_type_mount,
    .unmount = bm_type_unmount,
    .attach = bm_type_attach,
    .detach = bm_type_detach,
};
