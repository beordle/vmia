// sysfs and the default /etc files (core/kernfs.h): small generated file systems without state.

#include "kernfs.h"
#include "core/fs/power.h"
#include "core/fs/rtc.h"
#include "core/fs/trace.h"
#include "core/fs/mount_space.h"
#include "../abi_wire.h"
#include "core/task/cred.h"
#include "core/task/policy.h"
#include "core/task/sys_cred.h"
#include "core/perf/perf_abi.h"
#include "core/task/task.h"
#include "core/instance/camera.h"
#include "core/instance/instance.h"
#include "core/gpu/virtgpu.h"
#include "../linux_errno.h"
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

static int open_entry(const KernelFsOps *fs_ops, const Entry *entries, size_t count, int64_t fs_magic, KernelFsNode dir,
                      const char *relative,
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
        return kernel_listing_open(fs_ops, entries, path, listing, 2, entry->ino, fs_magic, kflags, out);
    }
    size_t length = 0;
    char *data = entry->generate(&length);
    if (!data) return -LINUX_ENOMEM;
    error = kernel_blob_open(fs_ops, NULL, data, length, entry->ino, fs_magic, kflags, out);
    if (!error) kernel_blob_name(out, path);
    return error;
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
    int cpus = kernel_online_cpus();
    char range[32];
    if (cpus == 1) snprintf(range, sizeof(range), "0\n");
    else snprintf(range, sizeof(range), "0-%d\n", cpus - 1);
    return copy_text(range, length);
}

#define CPU_ROOT "devices/system/cpu"
enum { CPU_ROOT_INO = 3500, CPU_ONLINE_INO, CPU_POSSIBLE_INO, CPU_PRESENT_INO, CPU_FIRST_INO };

static const Entry sys_entries[] = {
    {"", 3000, NULL},
    {"devices", 3000, NULL},
    {"kernel", 3010, NULL},
    {"kernel/debug", 3011, NULL},
    {"devices/system", 3000, NULL},
    {CPU_ROOT, CPU_ROOT_INO, NULL},
    {CPU_ROOT "/online", CPU_ONLINE_INO, cpu_range},
    {CPU_ROOT "/possible", CPU_POSSIBLE_INO, cpu_range},
    {CPU_ROOT "/present", CPU_PRESENT_INO, cpu_range},
};
enum { SYS_COUNT = sizeof(sys_entries) / sizeof(sys_entries[0]) };

// The CPU IDs in the directory and the range attributes use the same guest inventory.
static uint64_t cpu_inode(const char *path) {
    static const char prefix[] = CPU_ROOT "/cpu";
    if (strncmp(path, prefix, sizeof(prefix) - 1)) return 0;
    const char *id = path + sizeof(prefix) - 1;
    if (*id < '0' || *id > '9' || (*id == '0' && id[1])) return 0;
    char *end;
    unsigned long cpu = strtoul(id, &end, 10);
    return !*end && cpu < (unsigned)kernel_online_cpus() ? CPU_FIRST_INO + cpu : 0;
}

static int cpu_listing(const char *path, uint64_t ino, uint64_t flags, KernelOpened *out) {
    if (flags & KOPEN_CREAT) return -LINUX_EACCES;
    int cpus = ino == CPU_ROOT_INO ? kernel_online_cpus() : 0;
    KernelDirEntry *entries = calloc((size_t)cpus + 5, sizeof(*entries));
    if (!entries) return -LINUX_ENOMEM;
    size_t used = 0;
    entries[used++] = (KernelDirEntry){".", ino, KERNEL_DT_DIR};
    entries[used++] = (KernelDirEntry){"..", cpus ? 3000 : CPU_ROOT_INO, KERNEL_DT_DIR};
    if (cpus) {
        entries[used++] = (KernelDirEntry){"online", CPU_ONLINE_INO, KERNEL_DT_REG};
        entries[used++] = (KernelDirEntry){"possible", CPU_POSSIBLE_INO, KERNEL_DT_REG};
        entries[used++] = (KernelDirEntry){"present", CPU_PRESENT_INO, KERNEL_DT_REG};
    }
    for (int i = 0; i < cpus; ++i) {
        KernelDirEntry *entry = &entries[used++];
        *entry = (KernelDirEntry){.ino = (uint64_t)(CPU_FIRST_INO + i), .type = KERNEL_DT_DIR};
        snprintf(entry->name, sizeof(entry->name), "cpu%d", i);
    }
    return kernel_listing_open(&kernel_sysfs_ops, sys_entries, path, entries, used, ino, LINUX_SYSFS_MAGIC, flags,
                               out);
}


// A fixed node below /sys: a directory, a file of fixed contents, or a symbolic link to `value`.
typedef struct {
    const char *path, *value;
    uint16_t ino;
    uint8_t type;
} SysNode;

static const SysNode camera_nodes[] = {
    {"devices/virtual", NULL, 3400, KERNEL_DT_DIR},
    {"devices/virtual/video4linux", NULL, 3401, KERNEL_DT_DIR},
    {KERNEL_CAMERA_SYSFS_PATH, NULL, 3402, KERNEL_DT_DIR},
    {KERNEL_CAMERA_SYSFS_PATH "/name", "VMIA simulated USB camera\n", 3403, KERNEL_DT_REG},
    {KERNEL_CAMERA_SYSFS_PATH "/dev", "81:0\n", 3404, KERNEL_DT_REG},
    {KERNEL_CAMERA_SYSFS_PATH "/uevent", "MAJOR=81\nMINOR=0\nDEVNAME=video0\nDRIVER=uvcvideo\n", 3405, KERNEL_DT_REG},
    {KERNEL_CAMERA_SYSFS_PATH "/subsystem", "../../../../class/video4linux", 3406, KERNEL_DT_LNK},
    {"class/video4linux", NULL, 3407, KERNEL_DT_DIR},
    {"class/video4linux/video0", "../../" KERNEL_CAMERA_SYSFS_PATH, 3408, KERNEL_DT_LNK},
    {"dev/char/81:0", "../../" KERNEL_CAMERA_SYSFS_PATH, 3411, KERNEL_DT_LNK},
};

// /sys/dev/char, where a character device's numbers lead to its directory: always there, for the RTC.
static const SysNode char_device_nodes[] = {
    {"dev", NULL, 3409, KERNEL_DT_DIR},
    {"dev/char", NULL, 3410, KERNEL_DT_DIR},
};

// The GPU (core/gpu/virtgpu.h) as Linux's virtio-gpu over PCI shows it, as much as libdrm's
// drmGetDevice2 reads to tell what the render node is: a virtio device on a PCI device, its DRM
// minor, and the subsystems their links name.
#define GPU_MINOR KERNEL_GPU_DEVICE "/drm/renderD128"
static const SysNode gpu_nodes[] = {
    {"devices/pci0000:00", NULL, 3440, KERNEL_DT_DIR},
    {KERNEL_GPU_PCI, NULL, 3441, KERNEL_DT_DIR},
    {KERNEL_GPU_PCI "/vendor", "0x1af4\n", 3442, KERNEL_DT_REG},
    {KERNEL_GPU_PCI "/device", "0x1050\n", 3443, KERNEL_DT_REG},
    {KERNEL_GPU_PCI "/revision", "0x01\n", 3444, KERNEL_DT_REG},
    {KERNEL_GPU_PCI "/subsystem_vendor", "0x1af4\n", 3445, KERNEL_DT_REG},
    {KERNEL_GPU_PCI "/subsystem_device", "0x1100\n", 3446, KERNEL_DT_REG},
    {KERNEL_GPU_PCI "/class", "0x030000\n", 3447, KERNEL_DT_REG},
    {KERNEL_GPU_PCI "/uevent",
     "DRIVER=virtio-pci\nPCI_CLASS=30000\nPCI_ID=1AF4:1050\nPCI_SUBSYS_ID=1AF4:1100\nPCI_SLOT_NAME=0000:00:02.0\n"
     "MODALIAS=pci:v00001AF4d00001050sv00001AF4sd00001100bc03sc00i00\n", 3448, KERNEL_DT_REG},
    {KERNEL_GPU_PCI "/subsystem", "../../../bus/pci", 3449, KERNEL_DT_LNK},
    {KERNEL_GPU_DEVICE, NULL, 3450, KERNEL_DT_DIR},
    {KERNEL_GPU_DEVICE "/vendor", "0x1af4\n", 3451, KERNEL_DT_REG},
    {KERNEL_GPU_DEVICE "/device", "0x0010\n", 3452, KERNEL_DT_REG},
    {KERNEL_GPU_DEVICE "/uevent", "DRIVER=virtio_gpu\nMODALIAS=virtio:d00000010v00001AF4\n", 3453, KERNEL_DT_REG},
    {KERNEL_GPU_DEVICE "/subsystem", "../../../../bus/virtio", 3454, KERNEL_DT_LNK},
    {KERNEL_GPU_DEVICE "/drm", NULL, 3455, KERNEL_DT_DIR},
    {GPU_MINOR, NULL, 3456, KERNEL_DT_DIR},
    {GPU_MINOR "/dev", "226:128\n", 3457, KERNEL_DT_REG},
    {GPU_MINOR "/uevent", "MAJOR=226\nMINOR=128\nDEVNAME=" KERNEL_GPU_NODE "\nDEVTYPE=drm_minor\n", 3458, KERNEL_DT_REG},
    {GPU_MINOR "/device", "../../../virtio0", 3459, KERNEL_DT_LNK},
    {GPU_MINOR "/subsystem", "../../../../../../class/drm", 3460, KERNEL_DT_LNK},
    {"bus/pci", NULL, 3461, KERNEL_DT_DIR},
    {"bus/virtio", NULL, 3462, KERNEL_DT_DIR},
    {"class/drm", NULL, 3463, KERNEL_DT_DIR},
    {"class/drm/renderD128", "../../" GPU_MINOR, 3464, KERNEL_DT_LNK},
    {"dev/char/226:128", "../../" GPU_MINOR, 3465, KERNEL_DT_LNK},
};

// The instance's RTC (core/fs/rtc.h), as a platform device's rtc class device: its attribute
// files (value NULL) are made when opened, from the RTC's time.
#define RTC_DEVICE "devices/platform/vmia_rtc/rtc/rtc0"
static const SysNode rtc_nodes[] = {
    {"devices/platform", NULL, 3470, KERNEL_DT_DIR},
    {"devices/platform/vmia_rtc", NULL, 3471, KERNEL_DT_DIR},
    {"devices/platform/vmia_rtc/rtc", NULL, 3472, KERNEL_DT_DIR},
    {RTC_DEVICE, NULL, 3473, KERNEL_DT_DIR},
    {RTC_DEVICE "/date", NULL, 3474, KERNEL_DT_REG},
    {RTC_DEVICE "/dev", NULL, 3475, KERNEL_DT_REG},
    {RTC_DEVICE "/hctosys", NULL, 3476, KERNEL_DT_REG},
    {RTC_DEVICE "/max_user_freq", NULL, 3477, KERNEL_DT_REG},
    {RTC_DEVICE "/name", NULL, 3478, KERNEL_DT_REG},
    {RTC_DEVICE "/since_epoch", NULL, 3479, KERNEL_DT_REG},
    {RTC_DEVICE "/time", NULL, 3480, KERNEL_DT_REG},
    {RTC_DEVICE "/uevent", NULL, 3481, KERNEL_DT_REG},
    {RTC_DEVICE "/subsystem", "../../../../../class/rtc", 3482, KERNEL_DT_LNK},
    {"class/rtc", NULL, 3483, KERNEL_DT_DIR},
    {"class/rtc/rtc0", "../../" RTC_DEVICE, 3484, KERNEL_DT_LNK},
    {"dev/char/254:0", "../../" RTC_DEVICE, 3485, KERNEL_DT_LNK},
};

// The sources of perf events (core/perf/perf.h), by the `type` their attributes name them with:
// perf finds the events it can open by listing these.
#define EVENT_SOURCES "bus/event_source/devices"
static const SysNode event_source_nodes[] = {
    {"bus", NULL, 3420, KERNEL_DT_DIR},
    {"bus/event_source", NULL, 3421, KERNEL_DT_DIR},
    {EVENT_SOURCES, NULL, 3422, KERNEL_DT_DIR},
    {EVENT_SOURCES "/software", NULL, 3423, KERNEL_DT_DIR},
    {EVENT_SOURCES "/software/type", "1\n", 3424, KERNEL_DT_REG},
    {EVENT_SOURCES "/tracepoint", NULL, 3425, KERNEL_DT_DIR},
    {EVENT_SOURCES "/tracepoint/type", "2\n", 3426, KERNEL_DT_REG},
};

static struct Instance *current_instance(void) {
    return kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
}
static bool camera_present(void) { return kernel_camera_generation(current_instance()) != 0; }
static bool gpu_present(void) {
    struct Instance *instance = current_instance();
    return instance && kernel_gpu_online(instance->gpu);
}

// The tables of fixed nodes, each there while its device is (always, for NULL).
#define TABLE(nodes, present) {nodes, sizeof(nodes) / sizeof((nodes)[0]), present}
static const struct {
    const SysNode *nodes;
    size_t count;
    bool (*present)(void);
} sys_tables[] = {
    TABLE(event_source_nodes, NULL), TABLE(char_device_nodes, NULL), TABLE(camera_nodes, camera_present),
    TABLE(gpu_nodes, gpu_present), TABLE(rtc_nodes, NULL),
};
#undef TABLE
enum { SYS_TABLES = sizeof(sys_tables) / sizeof(sys_tables[0]) };

static bool table_present(size_t table) { return !sys_tables[table].present || sys_tables[table].present(); }

// The fixed node at `path`, of a table that is there.
static const SysNode *sys_node(const char *path) {
    for (size_t table = 0; table < SYS_TABLES; ++table) {
        if (!table_present(table)) continue;
        for (size_t i = 0; i < sys_tables[table].count; ++i)
            if (!strcmp(path, sys_tables[table].nodes[i].path)) return &sys_tables[table].nodes[i];
    }
    return NULL;
}

// A directory of fixed nodes: the children every table that is there has in it.
static int node_listing(const char *path, uint64_t ino, uint64_t kflags, KernelOpened *out) {
    size_t capacity = 3;
    for (size_t table = 0; table < SYS_TABLES; ++table) capacity += sys_tables[table].count;
    KernelDirEntry *entries = calloc(capacity, sizeof(*entries));
    if (!entries) return -LINUX_ENOMEM;
    size_t used = 0, prefix = strlen(path);
    entries[used++] = (KernelDirEntry){".", ino, KERNEL_DT_DIR};
    entries[used++] = (KernelDirEntry){"..", 3000, KERNEL_DT_DIR};
    if (!strcmp(path, "devices")) entries[used++] = (KernelDirEntry){"system", 3000, KERNEL_DT_DIR};
    for (size_t table = 0; table < SYS_TABLES; ++table) {
        if (!table_present(table)) continue;
        for (size_t i = 0; i < sys_tables[table].count; ++i) {
            const SysNode *node = &sys_tables[table].nodes[i];
            if (strncmp(node->path, path, prefix) || node->path[prefix] != '/') continue;
            const char *child = node->path + prefix + 1;
            if (strchr(child, '/')) continue;
            entries[used] = (KernelDirEntry){.ino = node->ino, .type = node->type};
            snprintf(entries[used++].name, sizeof(entries[0].name), "%s", child);
        }
    }
    return kernel_listing_open(&kernel_sysfs_ops, sys_entries, path, entries, used, ino, LINUX_SYSFS_MAGIC, kflags, out);
}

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
        if (camera_present()) entries[used++] = (KernelDirEntry){"video4linux", 3407, KERNEL_DT_DIR};
        if (gpu_present()) entries[used++] = (KernelDirEntry){"drm", 3463, KERNEL_DT_DIR};
        entries[used++] = (KernelDirEntry){"rtc", 3483, KERNEL_DT_DIR};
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
    return kernel_listing_open(&kernel_sysfs_ops, sys_entries, path, entries, used, ino, LINUX_SYSFS_MAGIC, kflags, out);
}

// A file of sysfs at `full`, its text `data` (taken).
static int named_blob(const char *full, char *data, size_t length, uint64_t ino, uint64_t kflags, KernelOpened *out) {
    int error = kernel_blob_open(&kernel_sysfs_ops, NULL, data, length, ino, LINUX_SYSFS_MAGIC, kflags, out);
    if (!error) kernel_blob_name(out, full);
    return error;
}

static int sysfs_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                      const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // a file system that keeps no owners of its own
    (void)fs; (void)mode;
    char full[KERNEL_PATH_MAX];
    const KernelNetInterface *device;
    const char *attribute;
    uint64_t ino;
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    if (!strcmp(full, "kernel")) {
        KernelDirEntry *items = calloc(3, sizeof(*items));
        if (!items) return -LINUX_ENOMEM;
        items[0] = (KernelDirEntry){".", 3010, KERNEL_DT_DIR};
        items[1] = (KernelDirEntry){"..", 3000, KERNEL_DT_DIR};
        items[2] = (KernelDirEntry){"debug", 3011, KERNEL_DT_DIR};
        return kernel_listing_open(&kernel_sysfs_ops, sys_entries, full, items, 3, 3010, LINUX_SYSFS_MAGIC, kflags, out);
    }
    if (!strcmp(full, "power") || !strncmp(full, "power/", 6))
        return kernel_power_open(sys_entries, full, kflags, out);
    uint64_t cpu = cpu_inode(full);
    if (!strcmp(full, CPU_ROOT)) cpu = CPU_ROOT_INO;
    if (cpu) return cpu_listing(full, cpu, kflags, out);
    const SysNode *fixed = sys_node(full);
    if (fixed || !strcmp(full, "devices")) {
        if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
        if (!fixed || fixed->type == KERNEL_DT_DIR) return node_listing(full, fixed ? fixed->ino : 3000, kflags, out);
        if (fixed->type == KERNEL_DT_LNK) return -LINUX_ELOOP;
        size_t length;
        // A node without contents of its own is one of the RTC's attributes (its name after the last '/').
        char *data = fixed->value ? copy_text(fixed->value, &length) : kernel_rtc_attribute(strrchr(full, '/') + 1, &length);
        return data ? named_blob(full, data, length, fixed->ino, kflags, out) : -LINUX_ENOMEM;
    }
    switch (net_node(full, &device, &attribute, &ino)) {
    case NET_DIRECTORY:
        if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
        return net_listing(full, device, ino, kflags, out);
    case NET_FILE: {
        if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
        size_t length;
        int hide_link_address = !strcmp(attribute, "address") &&
                                kernel_policy_operation(KERNEL_POLICY_LINK_ADDRESS);
        char *data = kernel_net_render_sys(device->name, attribute, &length, hide_link_address);
        return data ? named_blob(full, data, length, ino, kflags, out) : -LINUX_ENOMEM;
    }
    case NET_NONE: break;
    }
    return open_entry(&kernel_sysfs_ops, sys_entries, SYS_COUNT, LINUX_SYSFS_MAGIC, dir, path, kflags, out);
}

static int sysfs_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)fs; (void)nofollow;
    char full[KERNEL_PATH_MAX];
    const KernelNetInterface *device;
    const char *attribute;
    uint64_t ino;
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    if (!strcmp(full, "power") || !strncmp(full, "power/", 6)) return kernel_power_stat(full, out);
    uint64_t cpu = cpu_inode(full);
    if (cpu) {
        *out = (KernelStat){.ino = cpu, .blksize = 4096, .mode = 0040555u, .nlink = 2};
        return 0;
    }
    const SysNode *fixed = sys_node(full);
    if (fixed) {
        const uint32_t mode = fixed->type == KERNEL_DT_DIR ? 0040555u :
                              fixed->type == KERNEL_DT_LNK ? 0120777u : 0100444u;
        *out = (KernelStat){.ino = fixed->ino, .blksize = 4096, .mode = mode,
                           .nlink = fixed->type == KERNEL_DT_DIR ? 2u : 1u,
                           .size = fixed->value ? (int64_t)strlen(fixed->value) : 0};
        return 0;
    }
    NetNode node = net_node(full, &device, &attribute, &ino);
    if (node == NET_NONE) return stat_entry(sys_entries, SYS_COUNT, dir, path, 0100444u, out);
    memset(out, 0, sizeof(*out));
    out->ino = ino;
    out->blksize = 4096;
    out->mode = node == NET_DIRECTORY ? 0040555u : 0100444u;
    out->nlink = node == NET_DIRECTORY ? 2 : 1;
    if (node == NET_FILE) {
        size_t length;
        char *data = kernel_net_render_sys(device->name, attribute, &length, 0);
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

static int64_t sysfs_readlink(void *fs, KernelFsNode dir, const char *path, char *out, size_t cap) {
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    const SysNode *fixed = sys_node(full);
    if (fixed && fixed->type == KERNEL_DT_LNK) {
        size_t size = strlen(fixed->value);
        if (size > cap) size = cap;
        memcpy(out, fixed->value, size);
        return (int64_t)size;
    }
    KernelStat st;
    error = sysfs_stat(fs, dir, path, 1, &st);
    return error ? error : -LINUX_EINVAL;
}

static int sysfs_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out) {
    (void)fs;
    return node_of(sys_entries, file, out);
}

static int sysfs_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap) {
    (void)fs;
    int error = kernel_blob_describe(&kernel_sysfs_ops, NULL, file, out, cap);
    return error == -LINUX_ENOENT ? kernel_generated_describe_file((void *)sys_entries, file, out, cap) : error;
}

static int sysfs_snapshot(void *fs, KernelFsSnapshot *out) {
    (void)fs;
    strcpy(out->kind, "sysfs");
    return 0;
}

// Its files in another process (core/fs/kernfs.c, "Generated files").
static int sysfs_owns(void *fs, const GuestFdResource *file) { return kernel_generated_owns(&kernel_sysfs_ops, fs, file); }
static int sysfs_adopt(void *fs, struct Instance *instance, KernelObjectId id, uint64_t ino, GuestFdResource *out) {
    (void)fs; // no state: its table is what its directories name
    return kernel_generated_adopt(&kernel_sysfs_ops, sys_entries, instance, id, ino, LINUX_SYSFS_MAGIC, out);
}

const KernelFsOps kernel_sysfs_ops = {
    .concurrent = 1,
    .owns = sysfs_owns,
    .adopt_description = sysfs_adopt,
    .open = sysfs_open, .chmod = kernel_power_chmod, .chown = kernel_power_chown,
    .stat = sysfs_stat,
    .statfs = sysfs_statfs,
    .readlink = sysfs_readlink,
    .describe = kernel_generated_describe,
    .describe_file = sysfs_describe_file,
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
        int error = kernel_blob_open(NULL, NULL, data, length, etc_entries[i].ino, LINUX_TMPFS_MAGIC, kflags, &opened);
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

static int etc_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode, const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // a file system that keeps no owners of its own
    (void)fs; (void)mode;
    return open_entry(&kernel_etc_defaults_ops, etc_entries, ETC_COUNT, LINUX_TMPFS_MAGIC, dir, path, kflags, out);
}

static int etc_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)fs; (void)nofollow;
    return stat_entry(etc_entries, ETC_COUNT, dir, path, 0100644u, out);
}

static int etc_owns(void *fs, const GuestFdResource *file) {
    return kernel_generated_owns(&kernel_etc_defaults_ops, fs, file);
}
static int etc_adopt(void *fs, struct Instance *instance, KernelObjectId id, uint64_t ino, GuestFdResource *out) {
    (void)fs; // no state: its table is what its directories name
    return kernel_generated_adopt(&kernel_etc_defaults_ops, etc_entries, instance, id, ino, LINUX_TMPFS_MAGIC, out);
}

const KernelFsOps kernel_etc_defaults_ops = {
    .concurrent = 1,
    .owns = etc_owns,
    .adopt_description = etc_adopt,
    .open = etc_open,
    .stat = etc_stat,
    .describe = kernel_generated_describe,
    .node_release = kernel_generated_node_release,
};

// Tracefs describes exactly the records that the guest perf event source publishes
// (core/perf/perf.h).
#define TRACEFS_MAGIC 0x74726163
#define TRACE_COMMON                                                          \
    "\tfield:unsigned short common_type;\toffset:0;\tsize:2;\tsigned:0;\n"      \
    "\tfield:unsigned char common_flags;\toffset:2;\tsize:1;\tsigned:0;\n"      \
    "\tfield:unsigned char common_preempt_count;\toffset:3;\tsize:1;\tsigned:0;\n" \
    "\tfield:int common_pid;\toffset:4;\tsize:4;\tsigned:1;\n\n"

static char *trace_id(unsigned id, size_t *length) {
    char text[16];
    snprintf(text, sizeof(text), "%u\n", id);
    return copy_text(text, length);
}

static char *trace_enter_id(size_t *n) { return trace_id(LINUX_TRACE_SYS_ENTER, n); }
static char *trace_exit_id(size_t *n) { return trace_id(LINUX_TRACE_SYS_EXIT, n); }

static char *trace_format(const char *name, unsigned id, const char *fields, size_t *length) {
    char text[1024];
    snprintf(text, sizeof(text), "name: %s\nID: %u\nformat:\n" TRACE_COMMON
             "\tfield:long id;\toffset:8;\tsize:8;\tsigned:1;\n%s", name, id, fields);
    return copy_text(text, length);
}

static char *trace_enter_format(size_t *n) {
    return trace_format("sys_enter", LINUX_TRACE_SYS_ENTER,
        "\tfield:unsigned long args[6];\toffset:16;\tsize:48;\tsigned:0;\n\n"
        "print fmt: \"NR %ld (%lx, %lx, %lx, %lx, %lx, %lx)\", REC->id, "
        "REC->args[0], REC->args[1], REC->args[2], REC->args[3], REC->args[4], REC->args[5]\n", n);
}

static char *trace_exit_format(size_t *n) {
    return trace_format("sys_exit", LINUX_TRACE_SYS_EXIT,
        "\tfield:long ret;\toffset:16;\tsize:8;\tsigned:1;\n\n"
        "print fmt: \"NR %ld = %ld\", REC->id, REC->ret\n", n);
}

static const Entry trace_entries[] = {
    {"", 3500, NULL},
    {"events", 3501, NULL},
    {"events/raw_syscalls", 3502, NULL},
    {"events/syscalls", 3509, NULL},
    {"events/raw_syscalls/sys_enter", 3503, NULL},
    {"events/raw_syscalls/sys_enter/id", 3504, trace_enter_id},
    {"events/raw_syscalls/sys_enter/format", 3505, trace_enter_format},
    {"events/raw_syscalls/sys_exit", 3506, NULL},
    {"events/raw_syscalls/sys_exit/id", 3507, trace_exit_id},
    {"events/raw_syscalls/sys_exit/format", 3508, trace_exit_format},
};
enum { TRACE_COUNT = sizeof(trace_entries) / sizeof(trace_entries[0]) };

// perf uses syscall-specific formats to name and decode the raw tracepoint arguments.
static int syscall_format(const char *path, char text[2048], size_t *length, uint64_t *ino) {
    static const char prefix[] = "events/syscalls/sys_enter_";
    if (strncmp(path, prefix, sizeof(prefix) - 1)) return -LINUX_ENOENT;
    const char *start = path + sizeof(prefix) - 1;
    const char *slash = strchr(start, '/');
    if (slash && strcmp(slash, "/format")) return -LINUX_ENOENT;
    size_t name_len = slash ? (size_t)(slash - start) : strlen(start);
    const char *name = NULL;
    unsigned number;
    // The names and numbers are the reader's architecture's, as the tracepoints it opens.
    GuestMachine machine = kernel_current && kernel_current->process ? kernel_current->process->machine : GUEST_X86_64;
    for (number = 0; number < 1024; ++number) {
        name = linux_syscall_name(machine, number, NULL);
        if (name && strlen(name) == name_len && !memcmp(name, start, name_len)) break;
    }
    if (number == 1024 || !strcmp(name, "unknown")) return -LINUX_ENOENT;
    *ino = 4000 + 2 * number;
    *length = 0;
    if (!slash) return 0;
    ++*ino;
    static const char *const raw[] = {"arg0", "arg1", "arg2", "arg3", "arg4", "arg5", NULL};
    static const char *const read[] = {"fd", "buf", "count", NULL};
    static const char *const futex[] = {"uaddr", "op", "val", "utime", "uaddr2", "val3", NULL};
    static const char *const epoll_wait[] = {"epfd", "events", "maxevents", "timeout", NULL};
    const char *const *args = raw;
    if (!strcmp(name, "read")) args = read;
    else if (!strcmp(name, "futex")) args = futex;
    else if (!strcmp(name, "epoll_wait")) args = epoll_wait;
    unsigned id = 400 + number;
    size_t used = (size_t)snprintf(text, 2048, "name: sys_enter_%s\nID: %u\nformat:\n" TRACE_COMMON
                                  "\tfield:int __syscall_nr;\toffset:8;\tsize:4;\tsigned:1;\n", name, id);
    for (unsigned i = 0; args[i]; ++i)
        used += (size_t)snprintf(text + used, 2048 - used,
                                "\tfield:unsigned long %s;\toffset:%u;\tsize:8;\tsigned:0;\n", args[i], 16 + 8 * i);
    used += (size_t)snprintf(text + used, 2048 - used, "\nprint fmt: \"%s\"\n", name);
    *length = used;
    return 0;
}

static Instance *trace_instance(void) {
    return kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
}

// The ring's files (core/fs/trace.h), in the top directory: which one `full` is, or -1.
static int trace_ring_file(const char *full) {
    Instance *instance = trace_instance();
    return instance && instance->trace ? kernel_trace_file_named(full) : -1;
}

// The listing of a directory of tracefs, made as file system `fs_ops` at `fs` makes it: at `path`
// there, which is `inside` (the path in tracefs) below `base` ("" for tracefs itself).
static int trace_listing(const KernelFsOps *fs_ops, const void *fs, const char *base, const char *inside,
                         KernelDirEntry *entries, size_t count, uint64_t ino, uint64_t flags, KernelOpened *out) {
    char path[KERNEL_PATH_MAX];
    int length = snprintf(path, sizeof(path), "%s%s%s", base, *base && *inside ? "/" : "", inside);
    if (length < 0 || (size_t)length >= sizeof(path)) {
        free(entries);
        return -LINUX_ENAMETOOLONG;
    }
    return kernel_listing_open(fs_ops, fs, path, entries, count, ino, TRACEFS_MAGIC, flags, out);
}

// A file of tracefs made once, at `full` below `base`: named for /proc/PID/fd (kernel_blob_name,
// tracefs_describe_file) when it is tracefs's own (base ""); below debugfs's "tracing" it is not.
static int trace_blob(const char *base, const char *full, char *data, size_t length, uint64_t ino, uint64_t flags,
                      KernelOpened *out) {
    int error = kernel_blob_open(&kernel_tracefs_ops, NULL, data, length, ino, TRACEFS_MAGIC, flags, out);
    if (!error && !*base) kernel_blob_name(out, full);
    return error;
}

// tracefs's file `full` (its path in tracefs), whose directories are `fs_ops`'s at `fs` below `base`:
// tracefs's own (base "") or debugfs's "tracing" (kernel_tracefs_open_below).
static int trace_open_in(const KernelFsOps *fs_ops, const void *fs, const char *base, const char *full,
                         uint64_t flags, KernelOpened *out) {
    char text[2048];
    int ring = trace_ring_file(full);
    if (ring >= 0) return kernel_trace_open_below(trace_instance(), ring, flags, *base != 0, out);
    if (!*full) { // the top directory lists what it has
        if (flags & KOPEN_CREAT) return -LINUX_EISDIR;
        static const KernelDirEntry entries[] = {{".", 3500, KERNEL_DT_DIR}, {"..", 3500, KERNEL_DT_DIR},
                                                 {"events", 3501, KERNEL_DT_DIR}, {"trace", 3520, KERNEL_DT_REG},
                                                 {"trace_marker", 3521, KERNEL_DT_REG},
                                                 {"tracing_on", 3522, KERNEL_DT_REG}};
        size_t count = trace_ring_file("trace") >= 0 ? 6 : 3;
        KernelDirEntry *listing = calloc(count, sizeof(*listing));
        if (!listing) return -LINUX_ENOMEM;
        memcpy(listing, entries, count * sizeof(*listing));
        return trace_listing(fs_ops, fs, base, full, listing, count, 3500, flags, out);
    }
    size_t length;
    uint64_t ino;
    if (syscall_format(full, text, &length, &ino)) {
        const Entry *entry = NULL;
        for (size_t i = 0; i < TRACE_COUNT && !entry; ++i)
            if (!strcmp(trace_entries[i].path, full)) entry = &trace_entries[i];
        if (!entry) return -LINUX_ENOENT;
        if (flags & KOPEN_CREAT) return -LINUX_EACCES;
        if (entry->generate) {
            char *data = entry->generate(&length);
            if (!data) return -LINUX_ENOMEM;
            return trace_blob(base, full, data, length, entry->ino, flags, out);
        }
        // Directories are only stat'ed and used as a dirfd; their listing is empty.
        KernelDirEntry *listing = calloc(2, sizeof(*listing));
        if (!listing) return -LINUX_ENOMEM;
        listing[0] = (KernelDirEntry){".", entry->ino, KERNEL_DT_DIR};
        listing[1] = (KernelDirEntry){"..", entry->ino, KERNEL_DT_DIR};
        return trace_listing(fs_ops, fs, base, full, listing, 2, entry->ino, flags, out);
    }
    if (flags & KOPEN_CREAT) return -LINUX_EACCES;
    if (!length) {
        KernelDirEntry *listing = calloc(3, sizeof(*listing));
        if (!listing) return -LINUX_ENOMEM;
        listing[0] = (KernelDirEntry){".", ino, KERNEL_DT_DIR};
        listing[1] = (KernelDirEntry){"..", 3509, KERNEL_DT_DIR};
        listing[2] = (KernelDirEntry){"format", ino + 1, KERNEL_DT_REG};
        return trace_listing(fs_ops, fs, base, full, listing, 3, ino, flags, out);
    }
    char *data = copy_text(text, &length);
    return data ? trace_blob(base, full, data, length, ino, flags, out) : -LINUX_ENOMEM;
}

static int tracefs_open(void *fs, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                        const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // a file system that keeps no owners of its own
    (void)fs; (void)mode;
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    return trace_open_in(&kernel_tracefs_ops, trace_entries, "", full, flags, out);
}

int kernel_tracefs_open_below(const KernelFsOps *fs_ops, const void *fs, const char *base, const char *path,
                              uint64_t flags, KernelOpened *out) {
    return trace_open_in(fs_ops, fs, base, path, flags, out);
}

static int tracefs_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)fs; (void)nofollow;
    char full[KERNEL_PATH_MAX], text[2048];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    int ring = trace_ring_file(full);
    if (ring >= 0) return kernel_trace_stat(trace_instance(), ring, out);
    size_t length;
    uint64_t ino;
    if (syscall_format(full, text, &length, &ino))
        return stat_entry(trace_entries, TRACE_COUNT, dir, path, 0100444u, out);
    *out = (KernelStat){.ino = ino, .blksize = 4096, .mode = length ? 0100444u : 0040555u,
                        .nlink = length ? 1 : 2, .size = (int64_t)length};
    return 0;
}

// chmod and chown of the ring's files, which keep their mode and owner (core/fs/trace.h); the
// generated ones keep none.
static int tracefs_set(KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode, int change_owner) {
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    int ring = trace_ring_file(full);
    return ring >= 0 ? kernel_trace_change(trace_instance(), ring, uid, gid, mode, change_owner) : -LINUX_EPERM;
}

static int tracefs_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    (void)fs; (void)nofollow;
    return tracefs_set(dir, path, 0, 0, mode, 0);
}

static int tracefs_chown(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                         int nofollow) {
    (void)fs; (void)nofollow;
    return tracefs_set(dir, path, uid, gid, mode, 1);
}

static int tracefs_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)fs; (void)dir; (void)path;
    return statfs_of(TRACEFS_MAGIC, out);
}

static int tracefs_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out) {
    (void)fs;
    return node_of(trace_entries, file, out);
}

static int tracefs_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap) {
    (void)fs;
    int error = kernel_blob_describe(&kernel_tracefs_ops, NULL, file, out, cap);
    if (error != -LINUX_ENOENT) return error;
    error = kernel_generated_describe_file((void *)trace_entries, file, out, cap);
    return error == -LINUX_ENOENT ? kernel_trace_describe(file, 0, out, cap) : error;
}

// Nothing of its own to keep, as sysfs: every file is made from the system call table when opened.
// A restore finds the same kind mounted at the same place.
static int tracefs_snapshot(void *fs, KernelFsSnapshot *out) {
    (void)fs;
    strcpy(out->kind, "tracefs");
    return 0;
}

static int tracefs_owns(void *fs, const GuestFdResource *file) {
    return kernel_generated_owns(&kernel_tracefs_ops, fs, file);
}
static int tracefs_adopt(void *fs, struct Instance *instance, KernelObjectId id, uint64_t ino, GuestFdResource *out) {
    (void)fs; // no state: its table is what its directories name
    return kernel_generated_adopt(&kernel_tracefs_ops, trace_entries, instance, id, ino, TRACEFS_MAGIC, out);
}

const KernelFsOps kernel_tracefs_ops = {
    .owns = tracefs_owns, .adopt_description = tracefs_adopt,
    .open = tracefs_open, .stat = tracefs_stat, .statfs = tracefs_statfs,
    .chmod = tracefs_chmod, .chown = tracefs_chown,
    .node_of = tracefs_node_of, .describe = kernel_generated_describe,
    .describe_file = tracefs_describe_file,
    .node_release = kernel_generated_node_release, .snapshot = tracefs_snapshot,
    // Stateless: every file is made from the system call table as it is opened, but the ring's,
    // which keep their state in the instance under its lock (core/fs/trace.h).
    .concurrent = 1,
};

// mount -t tracefs: the same files wherever it is mounted (Linux's tracefs has one instance); the
// ring is the instance's (core/fs/trace.h).
static int tracefs_mount(Instance *instance, GuestFdTable *files, const char *source, const char *data,
                         KernelMountRecord *record) {
    (void)files, (void)source, (void)data, (void)record;
    return instance ? 0 : -LINUX_ENODEV;
}

static void tracefs_unmount(Instance *instance, const KernelMountRecord *record, int force) {
    (void)instance, (void)record, (void)force;
}

static int tracefs_attach(Instance *instance, const KernelMountRecord *record, void **fs, const KernelFsOps **ops,
                          KernelFsNode *root, const struct KernelFiles *files) {
    (void)files;
    (void)instance, (void)record;
    *fs = NULL;
    *ops = &kernel_tracefs_ops;
    *root = (KernelFsNode){0};
    return 0;
}

static void tracefs_detach(void *fs) { (void)fs; }

const KernelFsType kernel_tracefs_type = {
    .name = "tracefs", .nodev = 1, .mount = tracefs_mount, .unmount = tracefs_unmount, .attach = tracefs_attach,
    .detach = tracefs_detach,
};
