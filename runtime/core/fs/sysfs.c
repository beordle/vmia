// sysfs and the default /etc files (core/kernfs.h): small generated file systems without state.

#include "kernfs.h"
#include "../abi_wire.h"
#include "../cred.h"
#include "../errno_map.h"
#include "../net/identity.h"

#include <stdarg.h>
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

// /sys/class/net: a directory for each interface of the guest's network identity
// (core/net/identity.h), of its attribute files.
typedef enum { NET_NONE, NET_DIRECTORY, NET_FILE } NetNode;

// What `path` is below /sys/class; for an interface's directory or file, which interface and
// attribute, and the node's inode number.
static NetNode net_node(const char *path, const KernelNetInterface **device, const char **attribute, uint64_t *ino) {
    *device = NULL;
    *attribute = NULL;
    if (!strcmp(path, "class")) return *ino = 3100, NET_DIRECTORY;
    if (!strcmp(path, "class/net")) return *ino = 3101, NET_DIRECTORY;
    if (strncmp(path, "class/net/", 10)) return NET_NONE;
    char name[32];
    const char *rest = path + 10, *slash = strchr(rest, '/');
    size_t length = slash ? (size_t)(slash - rest) : strlen(rest);
    if (length >= sizeof(name)) return NET_NONE;
    memcpy(name, rest, length);
    name[length] = 0;
    if (!(*device = kernel_net_interface(name, 0))) return NET_NONE;
    uint64_t base = 3200 + 32 * (uint64_t)(*device)->index;
    if (!slash) return *ino = base, NET_DIRECTORY;
    for (size_t i = 0; kernel_net_sys_attributes[i]; ++i)
        if (!strcmp(slash + 1, kernel_net_sys_attributes[i])) {
            *attribute = kernel_net_sys_attributes[i];
            return *ino = base + 1 + i, NET_FILE;
        }
    return NET_NONE;
}

static int net_listing(const char *path, const KernelNetInterface *device, uint64_t ino, uint64_t kflags,
                       KernelOpened *out) {
    const KernelNetIdentity *identity = &kernel_net_identity;
    size_t count = 2 + identity->interface_count + 16;
    KernelDirEntry *entries = calloc(count, sizeof(*entries));
    if (!entries) return -LINUX_ENOMEM;
    size_t used = 0;
    entries[used++] = (KernelDirEntry){".", ino, KERNEL_DT_DIR};
    entries[used++] = (KernelDirEntry){"..", 3000, KERNEL_DT_DIR};
    if (ino == 3100) {
        entries[used++] = (KernelDirEntry){"net", 3101, KERNEL_DT_DIR};
    } else if (!device) {
        for (size_t i = 0; i < identity->interface_count; ++i) {
            KernelDirEntry *entry = &entries[used++];
            *entry = (KernelDirEntry){.ino = 3200 + 32 * (uint64_t)identity->interfaces[i].index, .type = KERNEL_DT_DIR};
            snprintf(entry->name, sizeof(entry->name), "%s", identity->interfaces[i].name);
        }
    } else {
        for (size_t i = 0; kernel_net_sys_attributes[i] && used < count; ++i) {
            KernelDirEntry *entry = &entries[used++];
            *entry = (KernelDirEntry){.ino = ino + 1 + i, .type = KERNEL_DT_REG};
            snprintf(entry->name, sizeof(entry->name), "%s", kernel_net_sys_attributes[i]);
        }
    }
    return kernel_listing_open(sys_entries, path, entries, used, ino, LINUX_SYSFS_MAGIC, kflags, out);
}

static int sysfs_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                      KernelOpened *out) {
    (void)fs; (void)mode;
    char full[KERNEL_PATH_MAX];
    const KernelNetInterface *device;
    const char *attribute;
    uint64_t ino;
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    switch (net_node(full, &device, &attribute, &ino)) {
    case NET_DIRECTORY:
        if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
        return net_listing(full, device, ino, kflags, out);
    case NET_FILE: {
        if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
        size_t length;
        char *data = kernel_net_render_sys(device->name, attribute, &length);
        return data ? kernel_blob_open(data, length, ino, LINUX_SYSFS_MAGIC, kflags, out) : -LINUX_ENOMEM;
    }
    case NET_NONE: break;
    }
    return open_entry(sys_entries, SYS_COUNT, LINUX_SYSFS_MAGIC, dir, path, kflags, out);
}

static int sysfs_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)fs; (void)nofollow;
    char full[KERNEL_PATH_MAX];
    const KernelNetInterface *device;
    const char *attribute;
    uint64_t ino;
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    NetNode node = net_node(full, &device, &attribute, &ino);
    if (node == NET_NONE) return stat_entry(sys_entries, SYS_COUNT, dir, path, 0100444u, out);
    memset(out, 0, sizeof(*out));
    out->ino = ino;
    out->blksize = 4096;
    out->mode = node == NET_DIRECTORY ? 0040555u : 0100444u;
    out->nlink = node == NET_DIRECTORY ? 2 : 1;
    if (node == NET_FILE) {
        size_t length;
        char *data = kernel_net_render_sys(device->name, attribute, &length);
        if (!data) return -LINUX_ENOMEM;
        free(data);
        out->size = (int64_t)length;
    }
    return 0;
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

// The ones that make up the guest's network identity (core/net/identity.h).
static char *resolv_conf(size_t *length) { return kernel_net_render(KERNEL_NET_ETC_RESOLV_CONF, length); }
static char *hosts(size_t *length) { return kernel_net_render(KERNEL_NET_ETC_HOSTS, length); }
static char *hostname(size_t *length) { return kernel_net_render(KERNEL_NET_ETC_HOSTNAME, length); }

// The users and groups: root, the instance's user when --user names another (refactor/
// 15-credentials.md), and nobody, so that the ids programs see have names.
static char *render(size_t *length, const char *format, ...) __attribute__((format(printf, 2, 3)));
static char *render(size_t *length, const char *format, ...) {
    char *text = malloc(512);
    if (!text) return NULL;
    va_list arguments;
    va_start(arguments, format);
    int written = vsnprintf(text, 512, format, arguments);
    va_end(arguments);
    if (written < 0 || written >= 512) {
        free(text);
        return NULL;
    }
    *length = (size_t)written;
    return text;
}

static char *passwd(size_t *length) {
    const KernelIdentity *user = kernel_identity();
    char line[128] = "";
    if (user->uid) snprintf(line, sizeof(line), "user:x:%u:%u:user:/home/user:/bin/sh\n", user->uid, user->gid);
    return render(length, "root:x:0:0:root:/root:/bin/sh\n%snobody:x:65534:65534:nobody:/:/sbin/nologin\n", line);
}

static char *group(size_t *length) {
    const KernelIdentity *user = kernel_identity();
    char line[64] = "";
    if (user->gid) snprintf(line, sizeof(line), "user:x:%u:\n", user->gid);
    return render(length, "root:x:0:root\n%snogroup:x:65534:\n", line);
}

static const Entry etc_entries[] = {
    {"resolv.conf", 4001, resolv_conf},
    {"hosts", 4002, hosts},
    {"hostname", 4003, hostname},
    {"passwd", 4004, passwd},
    {"group", 4005, group},
};
enum { ETC_COUNT = sizeof(etc_entries) / sizeof(etc_entries[0]) };

const char *const kernel_etc_identity_files[] = {"hosts", "hostname", "resolv.conf", NULL};

int kernel_etc_identity_open(void *source, uint64_t kflags, GuestFdResource *out) {
    for (size_t i = 0; i < ETC_COUNT; ++i) {
        if (strcmp(etc_entries[i].path, source)) continue;
        size_t length = 0;
        char *data = etc_entries[i].generate(&length);
        if (!data) return -LINUX_ENOMEM;
        KernelOpened opened;
        int error = kernel_blob_open(data, length, etc_entries[i].ino, LINUX_TMPFS_MAGIC, kflags, &opened);
        if (!error) *out = opened.resource;
        return error;
    }
    return -LINUX_ENOENT;
}

// An identity file is the same everywhere (core/net/identity.h): its name is all it is.
int kernel_etc_identity_snapshot(void *source, KernelFsSnapshot *out) {
    snprintf(out->kind, sizeof(out->kind), "etc-identity");
    snprintf(out->identity, sizeof(out->identity), "%s", (const char *)source);
    return 0;
}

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
