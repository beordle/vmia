// HostFS inspection (refactor/47-hostfs-handoff.md). Walk section ranges, never restore them.
#include "preflight.h"
#include "format.h"
#include "lazy.h"
#include "core/util/sha256.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *path;
    uint64_t dev, ino;
    unsigned locks, object;
    int seen, used, image;
} Description;

typedef struct {
    SnapshotInventory *inventory;
    const SnapshotSession *session;
    unsigned pid, mounts; // mounts: how many of the inventory's this member listed
    bool mount_seen[KERNEL_MOUNT_MAX];
    int process;
    // The member's open file descriptions by index, as many as it named, and a bit for each
    // descriptor it named (GUEST_FD_LIMIT of them).
    Description *files;
    unsigned file_count, file_capacity;
    uint64_t *descriptors;
    SnapshotUse *pending; // regions precede the process and mounts
} Member;

static int string(SnapshotReader *in, char *out, size_t cap) {
    size_t start = in->position;
    snapshot_get_string(in, out, cap);
    return !in->error && in->position - start == 4 + strlen(out);
}

static int use(Member *m, const char *kind, const char *path, int fd, const Description *file) {
    size_t size = sizeof(SnapshotUse) + strlen(path) + 1;
    if (path[0] != '/' || (m->inventory->bytes += size) > (64u << 20)) return 0;
    SnapshotUse *u = malloc(size);
    if (!u) return 0;
    *u = (SnapshotUse){.kind = kind, .fd = fd, .next = m->pending};
    if (file) {
        u->dev = file->dev;
        u->ino = file->ino;
        u->locks = file->locks;
        u->object = file->object;
        u->image = file->image;
    }
    strcpy(u->path, path);
    m->pending = u;
    return 1;
}

// Description `index`, made (zeroed) when `grow` and it is new: NULL past GUEST_FD_LIMIT, or not there.
static Description *file_at(Member *m, unsigned index, int grow) {
    if (index >= GUEST_FD_LIMIT) return NULL;
    if (index >= m->file_count) {
        if (!grow) return NULL;
        if (index >= m->file_capacity) {
            unsigned capacity = m->file_capacity ? m->file_capacity : 64;
            while (capacity <= index) capacity *= 2;
            Description *grown = realloc(m->files, (size_t)capacity * sizeof(*grown));
            if (!grown) return NULL;
            m->files = grown;
            m->file_capacity = capacity;
        }
        memset(m->files + m->file_count, 0, (size_t)(index + 1 - m->file_count) * sizeof(*m->files));
        m->file_count = index + 1;
    }
    return &m->files[index];
}

static int process(Member *m, SnapshotReader in) {
    unsigned pid = snapshot_get_u32(&in);
    if (m->process || !pid || pid > INT32_MAX || (m->pid && m->pid != pid)) return 0;
    m->pid = pid;
    m->process = 1;
    snapshot_get_view(&in, 8 + 64 * 4 * 8); // vdso_sigreturn and 64 sigactions
    unsigned count = snapshot_get_u32(&in);
    if (count > 64 + KERNEL_SIGNAL_QUEUE_EXTRA) return 0;
    snapshot_get_view(&in, count * (8 + 128) + 4); // order + signalfd_siginfo, then umask
    char path[KERNEL_PATH_MAX];
    if (!string(&in, path, sizeof(path)) || !use(m, "cwd", path, -1, NULL)) return 0;
    snapshot_get_view(&in, 16); // brk bounds
    // Two reads of the stream, comm then exe, not one expression twice.
    if (!string(&in, path, sizeof(path)) || !string(&in, path, sizeof(path))) return 0; // NOLINT(misc-redundant-expression)
    if (*path && !use(m, "exe", path, -1, NULL)) return 0;
    uint32_t length = snapshot_get_u32(&in);
    snapshot_get_view(&in, length);
    snapshot_get_u32(&in); // fd limit
    if (snapshot_more(&in)) snapshot_get_view(&in, 12); // vdso
    if (snapshot_more(&in)) snapshot_get_u32(&in); // default flags
    if (snapshot_more(&in) && (!string(&in, path, sizeof(path)) || (*path && !use(m, "root", path, -1, NULL))))
        return 0;
    if (snapshot_more(&in)) snapshot_get_u32(&in); // what it registered for with membarrier
    return !in.error && !snapshot_more(&in);
}

static int region(Member *m, SnapshotReader in) {
    snapshot_get_view(&in, 21); // start, size, permissions, stack
    unsigned kind = snapshot_more(&in) ? snapshot_get_u8(&in) : REGION_MEMORY;
    char path[KERNEL_PATH_MAX];
    Description file = {0};
    switch (kind) {
    case REGION_PATH_FILE:
    case REGION_RO_FILE:
    case REGION_RO_FILE_REBASED:
    case REGION_RW_FILE_REBASED:
        if (!string(&in, path, sizeof(path))) return 0;
        snapshot_get_u64(&in);
        if (kind == REGION_PATH_FILE) {
            file.dev = snapshot_get_u64(&in);
            file.ino = snapshot_get_u64(&in);
            snapshot_get_view(&in, 8 + 32); // size and digest
        }
        if (!use(m, "mmap", path, -1, &file)) return 0;
        if (kind == REGION_RW_FILE_REBASED || kind == REGION_RO_FILE_REBASED) {
            if (!string(&in, path, sizeof(path)) || !use(m, "slide", path, -1, NULL)) return 0;
            snapshot_get_view(&in, 5 * 8);
        }
        break;
    case REGION_TMPFS_FILE:
        if (!string(&in, path, sizeof(path))) return 0;
        snapshot_get_view(&in, 16);
        break;
    case REGION_PERSONALITY_OBJECT: snapshot_get_view(&in, 16); break;
    case REGION_GPU_BACKING: snapshot_get_view(&in, 12); break;
    case REGION_SYSV_SHM:
    case REGION_MEMORY: break;
    default: return 0;
    }
    return !in.error && !snapshot_more(&in);
}

int snapshot_read_mount(SnapshotReader *in, unsigned version, char *prefix, size_t capacity,
                        unsigned *flags, KernelFsSnapshot *fs) {
    char normalized[sizeof(((KernelMount *)0)->prefix)];
    if (version != 1 || !string(in, prefix, capacity) ||
        kernel_path_normalize("/", prefix, normalized, sizeof(normalized), NULL) ||
        strcmp(normalized, prefix)) return 0;
    *flags = snapshot_get_u32(in);
    if (!string(in, fs->kind, sizeof(fs->kind)) || !fs->kind[0] ||
        !string(in, fs->identity, sizeof(fs->identity))) return 0;
    // Bit 0: it may be bound anew; bit 1: the runtime supplies it with a device
    // (KernelFsSnapshot.supplied). A reader that knows only bit 0 refuses 2 and 3.
    unsigned how = snapshot_get_u8(in);
    fs->rebind = how & 1;
    fs->supplied = (how >> 1) & 1;
    fs->pack = snapshot_get_u8(in);
    return !in->error && !snapshot_more(in) && how <= 3 && fs->pack <= KERNEL_PACK_PINNED_SHA256;
}

static int mount_record(Member *m, SnapshotReader in, unsigned version) {
    SnapshotInventory *inv = m->inventory;
    SnapshotMount entry = {0};
    if (!snapshot_read_mount(&in, version, entry.prefix, sizeof(entry.prefix), &entry.flags, &entry.fs)) return 0;
    unsigned i = 0;
    while (i < inv->count && strcmp(inv->mounts[i].prefix, entry.prefix)) ++i;
    if (i == KERNEL_MOUNT_MAX || m->mount_seen[i]) return 0;
    m->mount_seen[i] = true;
    ++m->mounts;
    if (i == inv->count) {
        if (inv->members) return 0;
        inv->mounts[inv->count++] = entry;
        return 1;
    }
    SnapshotMount *first = &inv->mounts[i];
    return first->flags == entry.flags && first->fs.pack == entry.fs.pack && !strcmp(first->fs.kind, entry.fs.kind) &&
           !strcmp(first->fs.identity, entry.fs.identity) && first->fs.rebind == entry.fs.rebind;
}

static int description(Member *m, SnapshotReader in, int reference) {
    unsigned index = snapshot_get_u32(&in);
    Description *file = file_at(m, index, 1);
    if (!file || file->seen) return 0;
    file->seen = 1;
    if (reference) {
        unsigned id = snapshot_get_u32(&in);
        if (in.error || !id || id > m->session->objects || snapshot_more(&in) ||
            m->session->object[id - 1].type != SNAPSHOT_FILE) return 0;
        file->object = id;
        in = m->session->object[id - 1].record;
    } else {
        snapshot_get_u64(&in); // shared description key
    }
    unsigned kind = snapshot_get_u32(&in);
    file->image = kind == KERNEL_SNAPSHOT_FILE_IMAGE;
    if (!file->image && kernel_snapshot_kind_id(kind) != KERNEL_SNAPSHOT_FILE_PATH) return !in.error && kind != 0;
    // A path's record: version 0, or 1, whose fields are the same (core/snapshot/snapshot.c, path_kind).
    char path[KERNEL_PATH_MAX];
    if ((!file->image && kernel_snapshot_kind_version(kind) > 1) || !string(&in, path, sizeof(path))) return 0;
    snapshot_get_view(&in, 20); // flags, offset, mode
    file->dev = snapshot_get_u64(&in);
    file->ino = snapshot_get_u64(&in);
    if (file->image) snapshot_get_u64(&in);
    if (in.error || snapshot_more(&in)) return 0;
    file->path = malloc(strlen(path) + 1);
    if (!file->path) return 0;
    strcpy(file->path, path);
    return 1;
}

static int inspect(Member *m, unsigned type, unsigned version, SnapshotReader in, uint64_t length) {
    switch (type) {
    case SNAPSHOT_HEADER: {
        unsigned machine = snapshot_get_u16(&in);
        unsigned page = snapshot_get_u32(&in);
        snapshot_get_view(&in, 8);
        unsigned words = version ? snapshot_get_u32(&in) : 6;
        return !in.error && (machine == GUEST_X86_64 || machine == GUEST_AARCH64) &&
               page && !(page & (page - 1)) && (uint64_t)words * 8 < in.size - in.position;
    }
    case SNAPSHOT_PROCESS: return process(m, in);
    case SNAPSHOT_REGION: return region(m, in);
    case SNAPSHOT_MOUNT: return mount_record(m, in, version);
    case SNAPSHOT_ROOT_SOURCE: {
        // Only the root's is kept; any other is read and passed over. A URL is printable ASCII.
        char prefix[sizeof(((KernelMount *)0)->prefix)], url[sizeof(m->inventory->root_source)];
        if (!string(&in, prefix, sizeof(prefix)) || !string(&in, url, sizeof(url))) return 0;
        for (const char *c = url; *c; ++c)
            if (*c <= ' ' || *c > '~') return 0;
        if (!strcmp(prefix, "/")) strcpy(m->inventory->root_source, url);
        return 1;
    }
    case SNAPSHOT_FILE:
    case SNAPSHOT_FILE_REFERENCE: return description(m, in, type == SNAPSHOT_FILE_REFERENCE);
    case SNAPSHOT_FILE_LOCK: {
        unsigned index = snapshot_get_u32(&in), count = snapshot_get_u32(&in);
        Description *file = file_at(m, index, 0);
        if (!count || length != 8 + (uint64_t)count * 18 || !file || !file->seen || file->used || file->locks)
            return 0;
        file->locks = count;
        return 1;
    }
    case SNAPSHOT_DESCRIPTOR: {
        unsigned fd = snapshot_get_u32(&in), index = snapshot_get_u32(&in);
        Description *file = file_at(m, index, 0);
        if (length != (version ? 24u : 12u) || !file || fd >= GUEST_FD_LIMIT ||
            (m->descriptors[fd / 64] & (UINT64_C(1) << (fd % 64))) || !file->seen) return 0;
        m->descriptors[fd / 64] |= UINT64_C(1) << (fd % 64);
        file->used = 1;
        return !file->path || use(m, "fd", file->path, (int)fd, file);
    }
    default: return 1;
    }
}

static int walk(Member *m, const SnapshotSource *src) {
    unsigned char header[16];
    SnapshotReader in;
    if (src->size < 16 || src->read(src->context, 0, 16, header) ||
        snapshot_reader_init(&in, header, sizeof(header))) return 0;
    uint64_t pos = 16;
    while (src->size - pos >= 16) {
        if (src->read(src->context, pos, 16, header)) return 0;
        in = (SnapshotReader){.data = header, .size = sizeof(header)};
        unsigned type = snapshot_get_u32(&in), flags = snapshot_get_u32(&in);
        uint64_t length = snapshot_get_u64(&in);
        if ((pos == 16) != (type == SNAPSHOT_HEADER)) return 0;
        pos += 16;
        if (length > src->size - pos) return 0;
        if (type == SNAPSHOT_END) return !length && pos == src->size && m->process && m->mounts &&
                                         m->mounts == m->inventory->count;
        if (!snapshot_section_supported(type, flags)) return 0;
        uint64_t take = length;
        switch (type) {
        case SNAPSHOT_BASE_REF:
        case SNAPSHOT_PAGE_REF:
            m->inventory->external_pages = 1;
            pos += length;
            continue;
        case SNAPSHOT_FILE:
            // Non-path descriptions may include entire unlinked files.
            if (take < 16 || src->read(src->context, pos, 16, header)) return 0;
            in.position = 12;
            unsigned kind = snapshot_get_u32(&in);
            if (kernel_snapshot_kind_id(kind) != KERNEL_SNAPSHOT_FILE_PATH && kind != KERNEL_SNAPSHOT_FILE_IMAGE) take = 16;
            break;
        case SNAPSHOT_FILE_LOCK: take = 8; break;
        case SNAPSHOT_PROCESS:
        case SNAPSHOT_HEADER:
        case SNAPSHOT_REGION:
        case SNAPSHOT_MOUNT:
        case SNAPSHOT_ROOT_SOURCE:
        case SNAPSHOT_FILE_REFERENCE:
        case SNAPSHOT_DESCRIPTOR: break;
        default: pos += length; continue; // includes all page runs and cold blobs
        }
        if (!take || take > length || take > (type == SNAPSHOT_PROCESS ? 4u << 20 : 3u * KERNEL_PATH_MAX)) return 0;
        unsigned char *buf = malloc((size_t)take);
        if (!buf) return 0;
        in = (SnapshotReader){.data = buf, .size = (size_t)take};
        int ok = !src->read(src->context, pos, in.size, buf) &&
                 inspect(m, type, snapshot_version_of(flags), in, length);
        free(buf);
        if (!ok) return 0;
        pos += length;
    }
    return 0;
}

static void free_uses(SnapshotUse *u) {
    while (u) {
        SnapshotUse *next = u->next;
        free(u);
        u = next;
    }
}

void snapshot_inventory_free(SnapshotInventory *inv) {
    if (!inv) return;
    for (unsigned i = 0; i < inv->count; ++i) free_uses(inv->mounts[i].uses);
    free(inv);
}

static int collect(SnapshotInventory *inv, const SnapshotSession *session, unsigned pid, const SnapshotSource *src) {
    Member *m = calloc(1, sizeof(*m));
    if (!m) return 0;
    m->inventory = inv;
    m->session = session;
    m->pid = pid;
    m->descriptors = calloc(GUEST_FD_BITMAP_WORDS, sizeof(*m->descriptors));
    int ok = m->descriptors && walk(m, src);
    for (unsigned i = 0; i < m->file_count; ++i) {
        if (m->files[i].seen && !m->files[i].used) ok = 0;
        free(m->files[i].path);
    }
    free(m->files);
    free(m->descriptors);
    while (ok && m->pending) {
        SnapshotUse *u = m->pending;
        SnapshotMount *best = NULL;
        size_t longest = 0;
        for (unsigned i = 0; i < inv->count; ++i) {
            SnapshotMount *mount = &inv->mounts[i];
            size_t n = strlen(mount->prefix);
            if (n > longest && !strncmp(mount->prefix, u->path, n) &&
                (n == 1 || !u->path[n] || u->path[n] == '/')) {
                best = mount;
                longest = n;
            }
        }
        if (!best) { ok = 0; break; }
        m->pending = u->next;
        u->pid = m->pid;
        u->next = best->uses;
        best->uses = u;
    }
    free_uses(m->pending);
    free(m);
    if (ok) ++inv->members;
    return ok;
}

SnapshotInventory *snapshot_inventory(const SnapshotSource *source) {
    SnapshotSessionSource *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    int session = snapshot_session_read_metadata(source, s);
    SnapshotInventory *inv = session < 0 ? NULL : calloc(1, sizeof(*inv));
    int ok = inv && (session || collect(inv, &s->session, 0, source));
    for (unsigned i = 0; ok && i < s->session.members; ++i) {
        const SnapshotSessionMemberSpan *span = &s->member_span[i];
        SnapshotSubSource backing;
        SnapshotSource sub;
        snapshot_source_sub_init(&sub, &backing, source, span->offset, span->size);
        ok = collect(inv, &s->session, span->pid, &sub);
    }
    snapshot_session_source_release(s);
    free(s);
    if (ok) return inv;
    snapshot_inventory_free(inv);
    return NULL;
}

int snapshot_root_pack(const SnapshotInventory *inventory, char sha256[65], int *read_only) {
    const char lower[] = "tmpfs:/,imagefs:";
    for (unsigned i = 0; i < inventory->count; ++i) {
        const SnapshotMount *mount = &inventory->mounts[i];
        if (strcmp(mount->prefix, "/")) continue;
        const char *id = mount->fs.identity;
        int image = !strcmp(mount->fs.kind, "imagefs");
        if (!image && !(!strcmp(mount->fs.kind, "overlay") && !strncmp(id, lower, sizeof(lower) - 1))) return 0;
        if (!image) id += sizeof(lower) - 1;
        if (mount->fs.pack != KERNEL_PACK_SHA256 && mount->fs.pack != KERNEL_PACK_PINNED_SHA256) return 0;
        if (strlen(id) != 64 || strspn(id, "0123456789abcdef") != 64) return 0;
        memcpy(sha256, id, 65);
        *read_only = image;
        return 1;
    }
    return 0;
}

int snapshot_internal_fs(const char *kind) {
    const char *const known[] = {"tmpfs", "devfs", "procfs", "sysfs", "tracefs", "etc-identity", "binfmt_misc"};
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        if (!strcmp(kind, known[i])) return 1;
    return 0;
}

static int source_digest(const SnapshotSource *source, char hex[65], int pack) {
    if (source->size < 24) return -1;
    Sha256 full;
    unsigned char buf[65536], hash[SHA256_DIGEST_BYTES];
    sha256_init(&full);
    for (uint64_t pos = 0; pos < source->size;) {
        size_t n = source->size - pos > sizeof(buf) ? sizeof(buf) : (size_t)(source->size - pos);
        if (source->read(source->context, pos, n, buf)) return -1;
        if (pack && !pos && (memcmp(buf, "ELFROOT", 7) || buf[7] < '1' || buf[7] > '3')) return -1;
        sha256_update(&full, buf, n);
        pos += n;
    }
    sha256_final(&full, hash);
    const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(hash); ++i) {
        hex[2 * i] = digits[hash[i] >> 4];
        hex[2 * i + 1] = digits[hash[i] & 15];
    }
    hex[64] = 0;
    return 0;
}

int snapshot_pack_digest(const SnapshotSource *source, char hex[65]) {
    return source_digest(source, hex, 1);
}

static int by_inode(const void *left, const void *right) {
    const SnapshotUse *a = *(const SnapshotUse *const *)left, *b = *(const SnapshotUse *const *)right;
    if (a->dev != b->dev) return a->dev < b->dev ? -1 : 1;
    if (a->ino != b->ino) return a->ino < b->ino ? -1 : 1;
    return 0;
}

// Image descriptions carry a session object and pack record. For remaining path-only
// resources we cannot infer independent cursors from different session ids.
static const char *check_cursors(const SnapshotInventory *inv) {
    size_t count = 0;
    for (unsigned i = 0; i < inv->count; ++i) {
        for (const SnapshotUse *u = inv->mounts[i].uses; u; u = u->next) {
            if (u->locks) return "cannot transfer locks on named files";
            if (u->image || inv->members < 2 || u->fd < 0) continue;
            if (!u->ino) return "unidentified open file in session";
            ++count;
        }
    }
    if (count < 2) return NULL;
    const SnapshotUse **files = malloc(count * sizeof(*files));
    if (!files) return "out of memory checking open files";
    count = 0;
    for (unsigned i = 0; i < inv->count; ++i)
        for (const SnapshotUse *u = inv->mounts[i].uses; u; u = u->next)
            if (!u->image && u->fd >= 0) files[count++] = u;
    qsort(files, count, sizeof(*files), by_inode);
    const char *error = NULL;
    for (size_t i = 1; i < count; ++i) {
        if (files[i - 1]->pid != files[i]->pid && !by_inode(files + i - 1, files + i)) {
            error = "cannot prove independent file offsets across session members";
            break;
        }
    }
    free(files);
    return error;
}

static const char *bind_pack(const SnapshotInventory *inv, const char *hash, int ro) {
    const SnapshotMount *root = NULL;
    if (inv->external_pages) return "snapshot references an external page source";
    for (unsigned i = 0; i < inv->count; ++i) {
        const SnapshotMount *mount = &inv->mounts[i];
        if (!strcmp(mount->prefix, "/")) root = mount;
        else if (!snapshot_internal_fs(mount->fs.kind) || mount->fs.pack || mount->fs.rebind)
            return "snapshot requires an unverified external mount";
    }
    if (!root || root->fs.rebind || root->fs.pack != KERNEL_PACK_PINNED_SHA256)
        return "source pack was not pinned (start with run --handoff)";
    if (root->flags != (ro ? KERNEL_MOUNT_READ_ONLY : 0) ||
        strcmp(root->fs.kind, ro ? "imagefs" : "overlay"))
        return "pack mount mode differs (check :ro)";
    const char lower[] = "tmpfs:/,imagefs:";
    const char *id = root->fs.identity;
    if (!ro) {
        if (strncmp(id, lower, sizeof(lower) - 1)) return "unsupported overlay";
        id += sizeof(lower) - 1;
    }
    const char *error = check_cursors(inv);
    if (error) return error;
    if (!hash || strlen(hash) != 64) return "missing pinned pack digest";
    return strcmp(hash, id) ? "full SHA-256 does not match recorded identity" : NULL;
}

const char *snapshot_handoff_check(const SnapshotSource *snapshot, const char pack_sha256[65], int read_only,
                                   const char *expected_sha256) {
    char actual[65];
    if (expected_sha256 && (source_digest(snapshot, actual, 0) || strcmp(actual, expected_sha256)))
        return "snapshot SHA-256 does not match the transfer";
    SnapshotInventory *inv = snapshot_inventory(snapshot);
    if (!inv) return "invalid snapshot metadata or inconsistent session mounts";
    const char *error = bind_pack(inv, pack_sha256, read_only);
    snapshot_inventory_free(inv);
    return error;
}

static unsigned fold(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int compare_paths(const void *left, const void *right) {
    const char *a = (*(const SnapshotUse *const *)left)->path, *b = (*(const SnapshotUse *const *)right)->path;
    while (*a && fold(*a) == fold(*b)) { ++a; ++b; }
    return (int)fold(*a) - (int)fold(*b);
}

int snapshot_case_collision(const SnapshotMount *mount, const SnapshotUse **a, const SnapshotUse **b) {
    size_t n = strlen(mount->prefix), count = 0;
    for (const SnapshotUse *u = mount->uses; u; u = u->next) ++count;
    if (count < 2) return 0;
    const SnapshotUse **files = malloc(count * sizeof(*files));
    if (!files) return -1;
    count = 0;
    for (const SnapshotUse *u = mount->uses; u; u = u->next) {
        const char *child = u->path + n;
        if (n > 1 && *child == '/') ++child;
        if (u->ino && *child && !strchr(child, '/')) files[count++] = u;
    }
    qsort(files, count, sizeof(*files), compare_paths);
    int found = 0;
    for (size_t i = 1; i < count; ++i) {
        const SnapshotUse *x = files[i - 1], *y = files[i];
        if (!compare_paths(&x, &y) && strcmp(x->path, y->path) && (x->dev != y->dev || x->ino != y->ino)) {
            *a = x;
            *b = y;
            found = 1;
            break;
        }
    }
    free(files);
    return found;
}
