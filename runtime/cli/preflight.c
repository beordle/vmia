// Native mount diagnostics. A successful check says nothing about resuming an instance.
#include "preflight.h"
#include "core/host_preflight.h"
#include "core/snapshot/preflight.h"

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

static int wasm32_header(const SnapshotSource *source, void *out) {
    unsigned char head[12];
    if (source->size < sizeof(head)) return -1;
    if (source->read(source->context, 0, sizeof(head), head) != 0) return -1;
    if (memcmp(head, "VMIAWASM", 8) != 0) return -1;
    uint32_t ver = (uint32_t)head[8] | ((uint32_t)head[9] << 8) | ((uint32_t)head[10] << 16) | ((uint32_t)head[11] << 24);
    if (ver < 1u || ver > 4u) return -1;
    *(uint32_t *)out = ver;
    return 0;
}

static int inventory(const SnapshotSource *source, void *out) {
    SnapshotInventory **result = out;
    *result = snapshot_inventory(source);
    return *result ? 0 : -1;
}

static int pack_digest(const SnapshotSource *source, void *out) {
    return snapshot_pack_digest(source, out);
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
    if (snapshot_internal_fs(kind)) {
        if (!target) { puts("INTERNAL"); return 0; }
        puts("BLOCKED unexpected external binding");
        return 1;
    }
    int dir = !strcmp(kind, "dir"), overlay = !strcmp(kind, "overlay");
    const char lower[] = "tmpfs:/,imagefs:";
    int pack = !strcmp(kind, "imagefs") || (overlay && !strncmp(id, lower, sizeof(lower) - 1));
    if (!strcmp(kind, "cloudfs")) {
        printf("UNVERIFIED a new session begins as %s\n", id);
        return 1;
    }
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
        if (mount->fs.pack == KERNEL_PACK_INDEX) {
            puts("UNVERIFIED only the pack index was recorded");
            return 1;
        }
        char hash[65];
        if (strcmp(mount->prefix, "/") || ro == overlay || preflight_read_file(target->host, pack_digest, hash)) {
            puts("BLOCKED expected a readable local root pack");
            return 1;
        }
        if (!mount->fs.pack || strcmp(hash, id)) {
            puts("BLOCKED full SHA-256 does not match recorded identity");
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
    uint32_t wasm_ver = 0;
    if (preflight_read_file(path, wasm32_header, &wasm_ver) == 0) {
        printf("Mount preflight: VMIAWASM v%u portable wasm32 snapshot (architecture-independent)\n", wasm_ver);
        puts("Mount preflight passed. Mounts only, no restore attempted.");
        return 0;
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
