// sysfs and the default /etc files (core/kernfs.h): small generated file systems without state.

#include "kernfs.h"
#include "../abi_wire.h"
#include "../errno_map.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

// A generated file system that is a fixed set of directories and files whose contents a function
// produces.
typedef struct {
    const char *path;
    uint64_t ino;
    char *(*generate)(size_t *length); // NULL for a directory
} Entry;

static int find(const Entry *entries, size_t count, KernelFsNode dir, const char *relative, char *path,
                const Entry **out) {
    int error = kernel_generated_path(dir, relative, path, KERNEL_PATH_MAX);
    if (error) return error;
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(path, entries[i].path)) {
            *out = &entries[i];
            return 0;
        }
    return -LINUX_ENOENT;
}

static int open_entry(const Entry *entries, size_t count, int64_t fs_magic, KernelFsNode dir, const char *relative,
                      uint64_t kflags, KernelOpened *out) {
    char path[KERNEL_PATH_MAX];
    const Entry *entry;
    int error = find(entries, count, dir, relative, path, &entry);
    if (error) return error;
    if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
    if (!entry->generate) {
        // Directories are only stat'ed and used as a dirfd; their listing is empty.
        KernelDirEntry *listing = calloc(2, sizeof(*listing));
        if (!listing) return -LINUX_ENOMEM;
        listing[0] = (KernelDirEntry){".", entry->ino, KERNEL_DT_DIR};
        listing[1] = (KernelDirEntry){"..", entry->ino, KERNEL_DT_DIR};
        return kernel_listing_open(entries, path, listing, 2, entry->ino, fs_magic, kflags, out);
    }
    size_t length = 0;
    char *data = entry->generate(&length);
    if (!data) return -LINUX_ENOMEM;
    return kernel_blob_open(data, length, entry->ino, fs_magic, kflags, out);
}

static int stat_entry(const Entry *entries, size_t count, KernelFsNode dir, const char *relative, uint32_t file_mode,
                      KernelStat *out) {
    char path[KERNEL_PATH_MAX];
    const Entry *entry;
    int error = find(entries, count, dir, relative, path, &entry);
    if (error) return error;
    memset(out, 0, sizeof(*out));
    out->ino = entry->ino;
    out->blksize = 4096;
    if (!entry->generate) {
        out->mode = 0040555u;
        out->nlink = 2;
        return 0;
    }
    size_t length = 0;
    char *data = entry->generate(&length);
    if (!data) return -LINUX_ENOMEM;
    free(data);
    out->mode = file_mode;
    out->nlink = 1;
    out->size = (int64_t)length;
    return 0;
}

static int statfs_of(int64_t fs_magic, KernelStatfs *out) {
    memset(out, 0, sizeof(*out));
    out->f_type = fs_magic;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
    return 0;
}

static char *copy_text(const char *text, size_t *length) {
    *length = strlen(text);
    char *copy = malloc(*length + 1);
    if (copy) memcpy(copy, text, *length + 1);
    return copy;
}

// The node operations take the entry table as the file system instance, so a listing opened here
// is recognized as a dirfd of the same file system.
static int node_of(const Entry *entries, const GuestFdResource *file, KernelFsNode *out) {
    return kernel_generated_node_of((void *)entries, file, out);
}

// ---- sysfs ------------------------------------------------------------------------------------

static char *cpu_range(size_t *length) {
#if defined(_WIN32)
    long cpus = 4;
#else
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1) cpus = 4;
    if (cpus > 64) cpus = 64;
#endif
    char range[32];
    if (cpus == 1) snprintf(range, sizeof(range), "0\n");
    else snprintf(range, sizeof(range), "0-%ld\n", cpus - 1);
    return copy_text(range, length);
}

static const Entry sys_entries[] = {
    {"", 3000, NULL},
    {"devices", 3000, NULL},
    {"devices/system", 3000, NULL},
    {"devices/system/cpu", 3000, NULL},
    {"devices/system/cpu/online", 3001, cpu_range},
    {"devices/system/cpu/possible", 3001, cpu_range},
    {"devices/system/cpu/present", 3001, cpu_range},
};
enum { SYS_COUNT = sizeof(sys_entries) / sizeof(sys_entries[0]) };

static int sysfs_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                      KernelOpened *out) {
    (void)fs; (void)mode;
    return open_entry(sys_entries, SYS_COUNT, LINUX_SYSFS_MAGIC, dir, path, kflags, out);
}

static int sysfs_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)fs; (void)nofollow;
    return stat_entry(sys_entries, SYS_COUNT, dir, path, 0100444u, out);
}

static int sysfs_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)fs; (void)dir; (void)path;
    return statfs_of(LINUX_SYSFS_MAGIC, out);
}

static int sysfs_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out) {
    (void)fs;
    return node_of(sys_entries, file, out);
}

static int sysfs_snapshot(void *fs, KernelFsSnapshot *out) {
    (void)fs;
    strcpy(out->kind, "sysfs");
    return 0;
}

const KernelFsOps kernel_sysfs_ops = {
    .open = sysfs_open,
    .stat = sysfs_stat,
    .statfs = sysfs_statfs,
    .describe = kernel_generated_describe,
    .node_of = sysfs_node_of,
    .node_release = kernel_generated_node_release,
    .snapshot = sysfs_snapshot,
};

// ---- Default /etc files -----------------------------------------------------------------------

static char *resolv_conf(size_t *length) { return copy_text("nameserver 8.8.8.8\nnameserver 1.1.1.1\n", length); }
static char *hosts(size_t *length) { return copy_text("127.0.0.1\tlocalhost\n::1\tlocalhost\n", length); }

static const Entry etc_entries[] = {
    {"resolv.conf", 4001, resolv_conf},
    {"hosts", 4002, hosts},
};
enum { ETC_COUNT = sizeof(etc_entries) / sizeof(etc_entries[0]) };

static int etc_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode, KernelOpened *out) {
    (void)fs; (void)mode;
    return open_entry(etc_entries, ETC_COUNT, LINUX_TMPFS_MAGIC, dir, path, kflags, out);
}

static int etc_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)fs; (void)nofollow;
    return stat_entry(etc_entries, ETC_COUNT, dir, path, 0100644u, out);
}

const KernelFsOps kernel_etc_defaults_ops = {
    .open = etc_open,
    .stat = etc_stat,
    .describe = kernel_generated_describe,
    .node_release = kernel_generated_node_release,
};
