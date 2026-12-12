// Native mount diagnostics. A successful check says nothing about resuming an instance.
#include "preflight.h"
#include "core/host_preflight.h"
#include "core/snapshot/preflight.h"
#include "core/util/sha256.h"

#include <stdio.h>
#include <string.h>

// Never print source host identities or terminal control sequences from the snapshot.
static void name(const char *s) {
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c < 32 || c == 127 || c == '\\') printf("\\x%02x", c);
        else putchar(c);
    }
}

static int inventory(const SnapshotSource *source, void *out) {
    SnapshotInventory **result = out;
    *result = snapshot_inventory(source);
    return *result ? 0 : -1;
}

typedef struct {
    char full[65], index[65];
} Digests;

static void finish(Sha256 *ctx, char *out) {
    unsigned char hash[SHA256_DIGEST_BYTES];
    sha256_final(ctx, hash);
    for (size_t i = 0; i < sizeof(hash); ++i) snprintf(out + 2 * i, 3, "%02x", hash[i]);
}

// Large streaming imagefs sources may have recorded only size + index/pool. That match
// can explain a mismatch, but can never establish that the payload is the same.
static int pack_digest(const SnapshotSource *source, void *out) {
    Digests *digests = out;
    unsigned char buf[65536];
    Sha256 full, index;
    sha256_init(&full);
    sha256_init(&index);
    uint64_t pool = 0;
    for (uint64_t pos = 0; pos < source->size;) {
        size_t n = source->size - pos > sizeof(buf) ? sizeof(buf) : (size_t)(source->size - pos);
        if (source->read(source->context, pos, n, buf)) return -1;
        if (!pos) {
            if (n < 24 || memcmp(buf, "ELFROOT", 7) || buf[7] < '1' || buf[7] > '3') return -1;
            if (source->size > (16u << 20)) {
                SnapshotReader header = {.data = buf, .size = n, .position = 16};
                pool = snapshot_get_u64(&header);
                if (pool > source->size) return -1;
                sha256_update(&index, &source->size, sizeof(source->size));
            }
        }
        sha256_update(&full, buf, n);
        if (pos < pool) sha256_update(&index, buf, pool - pos < n ? (size_t)(pool - pos) : n);
        pos += n;
    }
    if (!source->size) return -1;
    finish(&full, digests->full);
    if (pool) finish(&index, digests->index);
    return 0;
}

static int builtin(const char *kind) {
    const char *const known[] = {"tmpfs", "devfs", "procfs", "sysfs", "tracefs", "etc-identity", "binfmt_misc"};
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        if (!strcmp(kind, known[i])) return 1;
    return 0;
}

static void print_use(const SnapshotUse *u) {
    printf("    pid=%u %s", u->pid, u->kind);
    if (u->fd >= 0) printf("=%d", u->fd);
    if (u->object) printf(" object=%u", u->object);
    if (u->locks) printf(" locks=%u", u->locks);
    putchar(' ');
    name(u->path);
    putchar('\n');
}

static int check_mount(const SnapshotMount *mount, const RunMount *target) {
    const char *kind = mount->fs.kind, *id = mount->fs.identity;
    int ro = !!(mount->flags & KERNEL_MOUNT_READ_ONLY);
    name(mount->prefix);
    putchar(' ');
    name(kind);
    printf(" %s ", ro ? "ro" : "rw");
    if (builtin(kind)) {
        if (!target) { puts("INTERNAL"); return 0; }
        puts("BLOCKED unexpected external binding");
        return 1;
    }
    int dir = !strcmp(kind, "dir"), overlay = !strcmp(kind, "overlay");
    const char lower[] = "tmpfs:/,imagefs:";
    int pack = !strcmp(kind, "imagefs") || (overlay && !strncmp(id, lower, sizeof(lower) - 1));
    if (!dir && !pack) {
        puts(overlay ? "UNVERIFIED external or unknown overlay layers" : "UNVERIFIED unknown mount kind");
        return 1;
    }
    if (!target) { puts("BLOCKED missing target binding"); return 1; }
    if (target->read_only != ro) {
        printf("BLOCKED target mode is %s\n", target->read_only ? "ro" : "rw");
        return 1;
    }
    if (pack) {
        if (overlay) id += sizeof(lower) - 1;
        Digests hash = {0};
        if (strcmp(mount->prefix, "/") || ro == overlay || preflight_read_file(target->host, pack_digest, &hash)) {
            puts("BLOCKED expected a readable local root pack");
            return 1;
        }
        if (strcmp(hash.full, id)) {
            puts(*hash.index && !strcmp(hash.index, id) ? "UNVERIFIED only the pack index matches" :
                                                        "BLOCKED full SHA-256 does not match recorded identity");
            return 1;
        }
        puts(overlay ? "MATCH lower pack SHA-256, internal tmpfs upper" : "MATCH pack SHA-256");
        return 0;
    }
    DirectoryCase behavior;
    if (preflight_directory(target->host, &behavior)) {
        puts("BLOCKED target directory unavailable");
        return 1;
    }
    const SnapshotUse *a, *b;
    int collision = snapshot_case_collision(mount, &a, &b);
    if (collision > 0 && behavior == CASE_INSENSITIVE) {
        printf("BLOCKED native case collision between ");
        name(a->path);
        printf(" and ");
        name(b->path);
        putchar('\n');
    } else {
        printf("UNVERIFIED no pinned content version, native case=%s",
               behavior == CASE_SENSITIVE ? "sensitive" : behavior == CASE_INSENSITIVE ? "insensitive" : "unknown");
        if (collision > 0 && behavior == CASE_UNKNOWN) printf(", possible case collision");
        if (collision < 0) printf(", collision check incomplete");
        putchar('\n');
    }
    return 1;
}

int vmia_preflight(const char *path, const RunSpec *spec) {
    const RunMount *targets[KERNEL_MOUNT_MAX] = {0};
    size_t count = 0;
    if (spec->root.host) targets[count++] = &spec->root;
    for (size_t i = 0; i < spec->mount_count; ++i) {
        const RunMount *v = &spec->mounts[i];
        if (count == KERNEL_MOUNT_MAX || !strcmp(v->guest, "/")) {
            fputs("vmia: too many mounts or -v at / (use --root)\n", stderr);
            return 2;
        }
        for (size_t j = 0; j < count; ++j) {
            if (!strcmp(targets[j]->guest, v->guest)) {
                fputs("vmia: duplicate preflight target\n", stderr);
                return 2;
            }
        }
        targets[count++] = v;
    }
    SnapshotInventory *inv = NULL;
    if (preflight_read_file(path, inventory, &inv)) {
        fputs("vmia: cannot inspect local snapshot (unreadable, damaged or unsupported metadata)\n", stderr);
        return 2;
    }
    printf("Mount preflight: %u process(es), %u mount(s)\n", inv->members, inv->count);
    int failed = 0;
    for (unsigned i = 0; i < inv->count; ++i) {
        SnapshotMount *mount = &inv->mounts[i];
        const RunMount *target = NULL;
        for (size_t j = 0; j < count; ++j) {
            if (targets[j] && !strcmp(targets[j]->guest, mount->prefix)) {
                target = targets[j];
                targets[j] = NULL;
                break;
            }
        }
        failed |= check_mount(mount, target);
        for (const SnapshotUse *u = mount->uses; u; u = u->next) print_use(u);
    }
    for (size_t j = 0; j < count; ++j) {
        if (!targets[j]) continue;
        name(targets[j]->guest);
        puts(" BLOCKED target absent from snapshot");
        failed = 1;
    }
    snapshot_inventory_free(inv);
    puts(failed ? "Mount preflight failed. No restore attempted." :
                  "Mount preflight passed. Mounts only, no restore attempted.");
    return failed;
}
