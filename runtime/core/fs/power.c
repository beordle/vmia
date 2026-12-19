// User wakeup sources shared by all mounts in an instance. Guest monotonic
// time drives expiration. No host suspend or autosleep is requested.
#include "core/fs/kernfs.h"
#include "core/fs/mount_space.h"
#include "core/fs/power.h"
#include "core/fs/trace.h"
#include "core/instance/instance.h"
#include "core/task/task.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/abi_wire.h"
#include "core/linux_errno.h"
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum { POWER_ROOT = 3020, LOCK, UNLOCK, DEBUG_MAGIC = 0x64626720, TRACEFS_MAGIC = 0x74726163, MS = 1000000 };
static const KernelFsOps debug_ops;

static Instance *current(void) {
    return kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
}

static void finish(KernelWakeSource *s, uint64_t when) {
    uint64_t delta = when - s->changed;
    if (delta > s->longest) s->longest = delta;
    s->total += delta;
    s->changed = when;
    s->active = 0;
    s->deadline = 0;
}

static void expire(KernelWakeSource *s, uint64_t now) {
    if (s->deadline && now >= s->deadline) {
        finish(s, s->deadline);
        s->expirations++;
    }
}

static int parse(char *name, int release, uint64_t *timeout) {
    size_t len = strlen(name);
    if (len && name[len - 1] == '\n') name[--len] = 0;
    if (!release) {
        char *p = name;
        while (*p && !isspace((unsigned char)*p)) ++p;
        if (*p) {
            *p++ = 0;
            while (isspace((unsigned char)*p)) ++p;
            if (*p == '+') ++p;
            if (!*p) return -LINUX_EINVAL;
            uint64_t n = 0;
            while (*p) {
                unsigned d = (unsigned)(*p++ - '0');
                if (d > 9 || n > (UINT64_MAX - d) / 10) return -LINUX_EINVAL;
                n = n * 10 + d;
            }
            *timeout = (n / MS + !!(n % MS)) * MS;
            if (*timeout < n) return -LINUX_EINVAL;
        }
    }
    return !*name || strlen(name) >= KERNEL_WAKE_NAME ? -LINUX_EINVAL : 0;
}

typedef struct {
    Instance *instance;
    unsigned flags, release;
    size_t position, size;
    char text[4096];
} WakeFile;

static int64_t wake_write(void *object, const void *buffer, size_t length, unsigned flags) {
    (void)flags;
    WakeFile *f = object;
    Instance *i = f->instance;
    KernelPower *p = i->power;
    const KernelCredentials *cred = kernel_cred_current();
    if (cred->user_namespace || !kernel_cred_capable(cred, KERNEL_CAP_BLOCK_SUSPEND)) return -LINUX_EPERM;
    char name[KERNEL_WAKE_NAME + 32];
    if (!length || length >= sizeof(name)) return -LINUX_EINVAL;
    memcpy(name, buffer, length);
    name[length] = 0;
    uint64_t timeout = 0;
    int error = parse(name, f->release, &timeout);
    if (error) return error;
    kernel_ptable_lock_word(i->processes, &p->lock);
    uint64_t now = kernel_clock_monotonic_ns();
    unsigned n = 0;
    while (n < p->count && strcmp(p->sources[n].name, name)) ++n;
    if (timeout > UINT64_MAX - now) error = -LINUX_EINVAL;
    else if (n == p->count && f->release) error = -LINUX_EINVAL;
    else if (n == KERNEL_WAKE_SOURCES) {
        error = -LINUX_ENOSPC;
        record_limit(kernel_current, POOL_WAKE_SOURCES, n, KERNEL_WAKE_SOURCES, 1, error);
    } else {
        KernelWakeSource *s = &p->sources[n];
        if (n == p->count) {
            strcpy(s->name, name);
            ++p->count;
        }
        expire(s, now);
        if (f->release) {
            if (s->active) finish(s, now);
        } else {
            ++s->events;
            if (!s->active) {
                ++s->activations;
                s->active = 1;
                s->changed = now;
            }
            if (!timeout) s->deadline = 0;
            else if (now + timeout > s->deadline) s->deadline = now + timeout;
        }
    }
    kernel_ptable_unlock_word(&p->lock);
    if (kernel_current && kernel_current->record.log)
        record_ipc(kernel_current, f->release ? REC_WAKE_UNLOCK : REC_WAKE_LOCK,
                   error ? 0 : n + 1, 0, timeout, 0, 0, 0, error, 0);
    return error ? error : (int64_t)length;
}

static int compare_names(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int64_t wake_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    WakeFile *f = object;
    KernelPower *p = f->instance->power;
    if (!f->position) {
        const char *names[KERNEL_WAKE_SOURCES];
        unsigned count = 0;
        kernel_ptable_lock_word(f->instance->processes, &p->lock);
        uint64_t now = kernel_clock_monotonic_ns();
        for (unsigned j = 0; j < p->count; ++j) {
            KernelWakeSource *s = &p->sources[j];
            expire(s, now);
            if (s->active != (int)f->release) names[count++] = s->name;
        }
        kernel_ptable_unlock_word(&p->lock);
        // Names remain immutable until the instance exits.
        qsort(names, count, sizeof(*names), compare_names);
        f->size = 0;
        for (unsigned j = 0; j < count; ++j) {
            size_t len = strlen(names[j]);
            if (f->size + len + 2 > sizeof(f->text)) break;
            if (f->size) f->text[f->size++] = ' ';
            memcpy(f->text + f->size, names[j], len);
            f->size += len;
        }
        f->text[f->size++] = '\n';
    }
    if (f->position >= f->size) return 0;
    if (length > f->size - f->position) length = f->size - f->position;
    memcpy(buffer, f->text + f->position, length);
    f->position += length;
    return (int64_t)length;
}

static int64_t wake_seek(void *object, int64_t offset, int whence) {
    WakeFile *f = object;
    int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->position : whence == 2 ? 4096 : -1;
    if (base < 0 || offset < -base || offset > INT64_MAX - base) return -LINUX_EINVAL;
    f->position = (size_t)(base + offset);
    return base + offset;
}

static int wake_flags(void *object) { return (int)((WakeFile *)object)->flags; }
static int wake_stat(void *object, KernelStat *out) {
    WakeFile *f = object;
    KernelPower *p = f->instance->power;
    kernel_ptable_lock_word(f->instance->processes, &p->lock);
    KernelAttribute a = p->attributes[f->release];
    kernel_ptable_unlock_word(&p->lock);
    *out = (KernelStat){.ino = LOCK + f->release, .mode = 0100000 | (a.changed ? a.mode : 0644),
                        .uid = a.uid, .gid = a.gid, .size = 4096, .blksize = 4096, .nlink = 1};
    return 0;
}

static int attr(const char *path) {
    return !strcmp(path, "power/wake_lock") ? 0 : !strcmp(path, "power/wake_unlock") ? 1 : -1;
}

int kernel_power_chown(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid,
                       uint32_t mode, int nofollow) {
    (void)fs; (void)nofollow;
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    Instance *i = current();
    int n = attr(full);
    if (!i || !i->power || n < 0) return -LINUX_EPERM;
    kernel_ptable_lock_word(i->processes, &i->power->lock);
    KernelAttribute *a = &i->power->attributes[n];
    if (uid != UINT32_MAX) a->uid = uid;
    if (gid != UINT32_MAX) a->gid = gid;
    a->mode = mode & 07777;
    a->changed = 1;
    kernel_ptable_unlock_word(&i->power->lock);
    return 0;
}
int kernel_power_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    return kernel_power_chown(fs, dir, path, UINT32_MAX, UINT32_MAX, mode, nofollow);
}

int kernel_power_stat(const char *path, KernelStat *out) {
    Instance *i = current();
    if (!i || !i->power) return -LINUX_ENOENT;
    if (!strcmp(path, "power")) {
        *out = (KernelStat){.ino = POWER_ROOT, .mode = 0040555, .nlink = 2, .blksize = 4096};
        return 0;
    }
    int release = attr(path);
    if (release < 0) return -LINUX_ENOENT;
    return wake_stat(&(WakeFile){.instance = i, .release = (unsigned)release}, out);
}

static int wake_chmod(void *object, uint32_t mode) {
    WakeFile *f = object;
    return kernel_power_chmod(NULL, (KernelFsNode){0}, f->release ? "power/wake_unlock" : "power/wake_lock", mode, 0);
}

int kernel_power_open(const void *nodes, const char *path, uint64_t flags, KernelOpened *out) {
    Instance *i = current();
    if (!i || !i->power) return -LINUX_ENOENT;
    if (!strcmp(path, "power")) {
        const KernelDirEntry entries[] = {{".", POWER_ROOT, KERNEL_DT_DIR}, {"..", 3000, KERNEL_DT_DIR},
            {"wake_lock", LOCK, KERNEL_DT_REG}, {"wake_unlock", UNLOCK, KERNEL_DT_REG}};
        KernelDirEntry *copy = malloc(sizeof(entries));
        if (!copy) return -LINUX_ENOMEM;
        memcpy(copy, entries, sizeof(entries));
        return kernel_listing_open(&kernel_sysfs_ops, nodes, path, copy, 4, POWER_ROOT, LINUX_SYSFS_MAGIC, flags, out);
    }
    static const KernelFileOps wake_ops = {
        .scope = KSCOPE_PROCESS, .stat = wake_stat, .chmod = wake_chmod, .get_flags = wake_flags,
        .read = wake_read, .write = wake_write, .lseek = wake_seek, .close = free,
    };
    int release = attr(path);
    if (release < 0) return -LINUX_ENOENT;
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    WakeFile *f = calloc(1, sizeof(*f));
    if (!f) return -LINUX_ENOMEM;
    f->instance = i;
    f->flags = (unsigned)flags;
    f->release = (unsigned)release;
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &wake_ops, .metadata = f}};
    return 0;
}

// debugfs's "tracing" is tracefs, as Linux's tracing_init_dentry makes it (an automount of tracefs
// on the directory): what is below it, the path inside tracefs, or NULL for debugfs's own files.
// Linux mounts tracefs there at the first lookup, and /proc/PID/mountinfo then shows the mount;
// here the directory is tracefs's without a mount of its own.
static const char *debug_tracing(const char *full) {
    static const char name[] = "tracing";
    if (strncmp(full, name, sizeof(name) - 1)) return NULL;
    const char *rest = full + sizeof(name) - 1;
    return !*rest ? rest : *rest == '/' ? rest + 1 : NULL;
}

static int debug_open(void *fs, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                      const KernelNewOwner *owner, KernelOpened *out) {
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    const char *tracing = debug_tracing(full);
    (void)mode; (void)owner;
    if (tracing) return kernel_tracefs_open_below(&debug_ops, fs, "tracing", tracing, flags, out);
    if (!*full) {
        const KernelDirEntry entries[] = {{".", 1, KERNEL_DT_DIR}, {"..", 1, KERNEL_DT_DIR},
                                          {"tracing", 3500, KERNEL_DT_DIR}, {"wakeup_sources", 2, KERNEL_DT_REG}};
        KernelDirEntry *copy = malloc(sizeof(entries));
        if (!copy) return -LINUX_ENOMEM;
        memcpy(copy, entries, sizeof(entries));
        return kernel_listing_open(&debug_ops, fs, full, copy, 4, 1, DEBUG_MAGIC, flags, out);
    }
    if (strcmp(full, "wakeup_sources")) return -LINUX_ENOENT;
    Instance *i = fs;
    KernelPower *p = i->power;
    KernelWakeSource *copy = malloc(sizeof(p->sources));
    if (!copy) return -LINUX_ENOMEM;
    kernel_ptable_lock_word(i->processes, &p->lock);
    unsigned count = p->count;
    uint64_t now = kernel_clock_monotonic_ns();
    for (unsigned j = 0; j < count; ++j) expire(&p->sources[j], now);
    memcpy(copy, p->sources, count * sizeof(*copy));
    kernel_ptable_unlock_word(&p->lock);

    size_t size = 256 + count * (KERNEL_WAKE_NAME + 256);
    char *text = malloc(size);
    if (!text) { free(copy); return -LINUX_ENOMEM; }
    size_t n = (size_t)snprintf(text, size, "name\t\tactive_count\tevent_count\twakeup_count\t"
                                "expire_count\tactive_since\ttotal_time\tmax_time\tlast_change\tprevent_suspend_time\n");
    for (unsigned j = 0; j < count; ++j) {
        KernelWakeSource *s = &copy[j];
        uint64_t elapsed = s->active ? now - s->changed : 0;
        uint64_t longest = elapsed > s->longest ? elapsed : s->longest;
        n += (size_t)snprintf(text + n, size - n,
            "%-12s\t%llu\t\t%llu\t\t0\t\t%llu\t\t%llu\t\t%llu\t\t%llu\t\t%llu\t\t0\n",
            s->name, (unsigned long long)s->activations, (unsigned long long)s->events,
            (unsigned long long)s->expirations, (unsigned long long)(elapsed / MS),
            (unsigned long long)((s->total + elapsed) / MS), (unsigned long long)(longest / MS),
            (unsigned long long)(s->changed / MS));
    }
    free(copy);
    if (kernel_current && kernel_current->record.log)
        record_ipc(kernel_current, REC_WAKE_STATS, 0, 0, 0, 0, 0, count, 0, 0);
    return kernel_blob_open(&debug_ops, fs, text, n, 2, DEBUG_MAGIC, flags, out);
}

static int debug_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)fs;
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    const char *tracing = debug_tracing(full);
    if (tracing) return kernel_tracefs_ops.stat(NULL, (KernelFsNode){0}, tracing, nofollow, out);
    if (!*full) *out = (KernelStat){.ino = 1, .mode = 0040755, .nlink = 2, .blksize = 4096};
    else if (!strcmp(full, "wakeup_sources"))
        *out = (KernelStat){.ino = 2, .mode = 0100444, .nlink = 1, .blksize = 4096};
    else return -LINUX_ENOENT;
    return 0;
}

static int debug_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)fs;
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    const char *tracing = debug_tracing(full);
    if (tracing) return kernel_tracefs_ops.statfs(NULL, (KernelFsNode){0}, tracing, out);
    *out = (KernelStatfs){.f_type = DEBUG_MAGIC, .f_bsize = 4096, .f_frsize = 4096, .f_namelen = 255};
    return 0;
}
// chmod and chown below "tracing" are tracefs's (init's "chmod 0755 /sys/kernel/debug/tracing",
// atrace.rc's of trace_marker); debugfs's own files keep theirs.
static int debug_chown(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                       int nofollow) {
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    const char *tracing = debug_tracing(full);
    if (!tracing) return -LINUX_EPERM;
    return kernel_tracefs_ops.chown(fs, (KernelFsNode){0}, tracing, uid, gid, mode, nofollow);
}
static int debug_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    const char *tracing = debug_tracing(full);
    if (!tracing) return -LINUX_EPERM;
    return kernel_tracefs_ops.chmod(fs, (KernelFsNode){0}, tracing, mode, nofollow);
}
static int debug_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap) {
    int error = kernel_generated_describe_file(fs, file, out, cap);
    return error == -LINUX_ENOENT ? kernel_trace_describe(file, 1, out, cap) : error;
}
static int debug_owns(void *fs, const GuestFdResource *file) { return kernel_generated_owns(&debug_ops, fs, file); }
static int debug_adopt(void *fs, Instance *i, KernelObjectId id, uint64_t ino, GuestFdResource *out) {
    enum { OWN_LAST = 2 }; // debugfs's own inode numbers are 1 and 2; those above, its "tracing"'s
    int64_t magic = (ino & 0xffffffffu) > OWN_LAST ? TRACEFS_MAGIC : DEBUG_MAGIC;
    return kernel_generated_adopt(&debug_ops, fs, i, id, ino, magic, out);
}
static const KernelFsOps debug_ops = {
    .concurrent = 1, .open = debug_open, .stat = debug_stat, .statfs = debug_statfs,
    .chmod = debug_chmod, .chown = debug_chown,
    .owns = debug_owns, .adopt_description = debug_adopt, .describe = kernel_generated_describe,
    .describe_file = debug_describe_file,
    .node_of = kernel_generated_node_of, .node_release = kernel_generated_node_release,
};

static int debug_mount(Instance *i, GuestFdTable *files, const char *source,
                       const char *data, KernelMountRecord *record) {
    (void)files; (void)source; (void)data; (void)record;
    return i && i->power ? 0 : -LINUX_ENODEV;
}
static void debug_unmount(Instance *i, const KernelMountRecord *record, int force) {
    (void)i; (void)record; (void)force;
}
static int debug_attach(Instance *i, const KernelMountRecord *record, void **fs,
                        const KernelFsOps **ops, KernelFsNode *root, const struct KernelFiles *files) {
    (void)files;
    (void)record;
    *fs = i;
    *ops = &debug_ops;
    *root = (KernelFsNode){0};
    return 0;
}
static void debug_detach(void *fs) { (void)fs; }
const KernelFsType kernel_debugfs_type = {
    .name = "debugfs", .nodev = 1, .mount = debug_mount, .unmount = debug_unmount,
    .attach = debug_attach, .detach = debug_detach,
};
