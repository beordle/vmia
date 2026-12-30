// devfs (core/kernfs.h): the devices the kernel provides itself, and the magic links to the
// process's open files.

#include "kernfs.h"
#include "binder.h"
#include "tmpfs.h"
#include "../abi_wire.h"
#include "../linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/fd/shared_status.h"
#include "core/host_sync.h"
#include "core/audio/card.h"
#include "core/audio/dsp.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/camera.h"
#include "core/instance/instance.h"
#include "core/instance/screen.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"
#include "core/tty/pty.h"
#include "fuse/dev.h"
#include "kmsg.h"
#include "rtc.h"
#include "core/task/sys_cred.h"
#include "isa_dev.h"
#include "swap_dev.h"
#include "vmia_ctl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { DEVICE_NULL, DEVICE_ZERO, DEVICE_FULL, DEVICE_RANDOM, DEVICE_CONSOLE, DEVICE_KMSG, DEVICE_RTC } DeviceKind;

static const struct {
    const char *name;
    DeviceKind kind;
    uint32_t major, minor;
    uint64_t ino;
} devices[] = {
    {"null", DEVICE_NULL, 1, 3, 100}, {"zero", DEVICE_ZERO, 1, 5, 101}, {"full", DEVICE_FULL, 1, 7, 102},
    {"urandom", DEVICE_RANDOM, 1, 9, 103}, {"random", DEVICE_RANDOM, 1, 8, 104},
    {"console", DEVICE_CONSOLE, 5, 1, 109}, {"kmsg", DEVICE_KMSG, 1, 11, 112}, // the kernel's log (kmsg.h)
    {"rtc0", DEVICE_RTC, KERNEL_RTC_MAJOR, KERNEL_RTC_MINOR, 113},              // the instance's RTC (rtc.h)
};
enum { DEVICE_COUNT = sizeof(devices) / sizeof(devices[0]) };

static int device_index(const KernelDevFs *fs, const char *name) {
    for (int i = 0; i < DEVICE_COUNT; ++i)
        if (!strcmp(name, devices[i].name) && (devices[i].kind != DEVICE_CONSOLE || fs->write_console)) return i;
    return -1;
}

static struct Instance *current_instance(void) {
    return kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
}

// The descriptor a magic link names: stdin, stdout, stderr or fd/N. Returns -1 for other names,
// -2 for a name below fd/ that is not a descriptor number.
static int magic_link(const char *name) {
    static const char *standard[] = {"stdin", "stdout", "stderr"};
    for (int fd = 0; fd < 3; ++fd)
        if (!strcmp(name, standard[fd])) return fd;
    if (strncmp(name, "fd/", 3)) return -1;
    if (!name[3]) return -2;
    long value = 0;
    for (const char *p = name + 3; *p; ++p) {
        if (*p < '0' || *p > '9') return -2;
        value = value * 10 + (*p - '0');
        if (value >= GUEST_FD_LIMIT) return -2;
    }
    return (int)value;
}

// /dev/net/tun is there, as the misc device 10:200, and opening it fails with ENODEV: the guest's
// network is its sockets (refactor/10-network.md), with no device that hands it packets. The host's
// own /dev/net/tun, below this file system on some hosts, is never reached.
enum { TUN_DIRECTORY_INO = 106, TUN_INO = 107 };

static int tun_path(const char *name) { return !strcmp(name, "net") ? 1 : !strcmp(name, "net/tun") ? 2 : 0; }

// /dev/fuse, the misc device 10:229 (core/fs/fuse/dev.h), of the calling process's instance.
enum { FUSE_INO = 108 };

static int fuse_path(const char *name) { return !strcmp(name, "fuse"); }
static int binder_domain(const char *name) {
    for (int domain = 0; domain < KERNEL_BINDER_DOMAINS; ++domain)
        if (!strcmp(name, kernel_binder_names[domain])) return domain;
    return -1;
}

static int vmia_ctl_path(const char *name) { return !strcmp(name, "vmia"); }

// /dev/vmia-isa (core/fs/isa_dev.h), in an instance started with a second instruction set.
static int isa_path(const char *name) {
    struct Instance *instance = current_instance();
    return instance && instance->isa && !strcmp(name, "vmia-isa");
}

// /dev/vmia-swap (core/fs/swap_dev.h), in an instance whose host keeps what is written to it.
static int swap_path(const char *name) {
    struct Instance *instance = current_instance();
    return instance && instance->swap && !strcmp(name, "vmia-swap");
}

// /dev/dri, the instance's GPU's (core/gpu/virtgpu.h) while it has one: 1 for the directory, 2 for
// its render node.
enum { DRI_DIRECTORY_INO = 111 };
static int dri_path(const char *name) {
    struct Instance *instance = current_instance();
    if (!instance || !kernel_gpu_online(instance->gpu)) return 0;
    return !strcmp(name, "dri") ? 1 : !strcmp(name, KERNEL_GPU_NODE) ? 2 : 0;
}

// The instance's screen (core/instance/screen.h), while it has one: 1 for its framebuffer fb0, 2 for
// the directory input, 3 for the touchscreen input/event0. Where devtmpfs puts them: ueventd's
// /dev/graphics/fb0 is a name of its own making.
enum { INPUT_DIRECTORY_INO = 521 };
static int screen_path(const char *name) {
    struct Instance *instance = current_instance();
    if (!instance || !kernel_screen_present(instance, NULL, NULL)) return 0;
    return !strcmp(name, "fb0") ? 1 : !strcmp(name, "input") ? 2 : !strcmp(name, "input/event0") ? 3 : 0;
}

static int dsp_path(const char *name) {
    struct Instance *instance = current_instance();
    return instance && instance->audio && !strcmp(name, KERNEL_AUDIO_NODE);
}

// /dev/tty is the caller's controlling terminal in the process table: one of the instance's
// pseudo-terminals, or one the host opens (KernelDevFs.open_terminal); otherwise the host's own.
static int tty_path(const KernelDevFs *fs, const char *name) {
    return (fs->open_terminal || fs->pseudo_terminals) && !strcmp(name, "tty") &&
           kernel_terminal_controlling(kernel_current) != -LINUX_ENOSYS;
}

// devpts (KernelDevFs.pseudo_terminals): 1 for ptmx or pts/ptmx, 2 for the directory pts, 3 for
// pts/N with N in *number; 0 for any other name.
enum { PTS_DIRECTORY_INO = 110 };
static int pts_path(const KernelDevFs *fs, const char *name, uint32_t *number) {
    if (!fs->pseudo_terminals) return 0;
    if (!strcmp(name, "ptmx") || !strcmp(name, "pts/ptmx")) return 1;
    if (!strcmp(name, "pts")) return 2;
    if (strncmp(name, "pts/", 4) || !name[4]) return 0;
    uint32_t value = 0;
    for (const char *p = name + 4; *p; ++p) {
        if (*p < '0' || *p > '9' || value >= KERNEL_PTYS) return 0;
        value = value * 10 + (uint32_t)(*p - '0');
    }
    if (name[4] == '0' && name[5]) return 0;
    *number = value;
    return 3;
}

void kernel_devfs_give_terminal(KernelDevFs *fs, const GuestFdResource *file) {
    enum { PTS_MAJOR = 136, PTS_MAJORS = 8 };
    int master = 0;
    uint32_t id = file->ops && file->ops->terminal ? file->ops->terminal(file->metadata, &master) : 0;
    uint32_t major_number = (id >> 8) & 0xfff, minor_number = (id & 0xff) | ((id >> 12) & 0xfff00);
    if (!id || master || major_number < PTS_MAJOR || major_number >= PTS_MAJOR + PTS_MAJORS) return;
    uint32_t number = (major_number - PTS_MAJOR) * 256 + minor_number;
    for (unsigned index = 0; index < fs->given_terminal_count && index < KERNEL_DEVFS_GIVEN_TERMINALS; ++index)
        if (fs->given_terminals[index] == number) return;
    if (fs->given_terminal_count < KERNEL_DEVFS_GIVEN_TERMINALS)
        fs->given_terminals[fs->given_terminal_count++] = number;
}

// KernelFsOps.hides: with devpts, every name below pts/ is the instance's, but for the host's
// terminals it was given (KernelDevFs.given_terminals). Linux's devpts of a container names only its
// own pseudo-terminals; a pts/N of another program's on the host is not the guest's to see.
static int devfs_hides(void *instance, const char *path) {
    const KernelDevFs *fs = instance;
    if (!fs->pseudo_terminals || strncmp(path, "pts/", 4)) return 0;
    const char *digits = path + 4;
    uint64_t number = 0;
    const char *p = digits;
    for (; *p >= '0' && *p <= '9' && number <= UINT32_MAX; ++p) number = number * 10 + (uint64_t)(*p - '0');
    if (p == digits || *p || (digits[0] == '0' && digits[1])) return 1;
    for (unsigned index = 0; index < fs->given_terminal_count && index < KERNEL_DEVFS_GIVEN_TERMINALS; ++index)
        if (fs->given_terminals[index] == number) return 0;
    return 1;
}

// Whether devfs defines `name` (a path below /dev) itself. The rest of /dev, terminals among
// them, are the host's devices.
static int defines(const KernelDevFs *fs, const char *name) {
    uint32_t number;
    return !*name || !strcmp(name, "ashmem") || binder_domain(name) >= 0 || device_index(fs, name) >= 0 || magic_link(name) != -1 || tun_path(name) || fuse_path(name) || vmia_ctl_path(name) || isa_path(name) || swap_path(name) || dri_path(name) || screen_path(name) || kernel_sound_node(current_instance(), name) ||
           (pts_path(fs, name, &number) && pts_path(fs, name, &number) != 3);
}

// Files made by users of /dev are tmpfs inodes. Their handles are distinct from generated
// directory handles, which point at a path.
#define DEVFS_STORAGE_NODE UINT32_C(0x80000000)

static int is_storage_node(KernelFsNode dir) { return (dir.aux & DEVFS_STORAGE_NODE) != 0; }

static int reserved_name(const KernelDevFs *fs, const char *path) {
    char first[KERNEL_PATH_MAX];
    size_t length = strcspn(path, "/");
    memcpy(first, path, length);
    first[length] = 0;
    return defines(fs, first) || !strcmp(first, "fd") || !strcmp(first, "shm") ||
           tty_path(fs, first) || dsp_path(first) ||
           kernel_serial_has(fs->serial.ports, kernel_serial_port(first)) ||
           (!strcmp(first, "video0") && kernel_camera_generation(current_instance()));
}

// Resolve a name in the writable part of devfs. Generated devices, directories and magic
// links are reserved; mutation must never create a second name for one of them.
static int storage_path(KernelDevFs *fs, KernelFsNode *dir, const char **relative, char *name) {
    if (!fs->storage) return -LINUX_EROFS;
    if (is_storage_node(*dir)) {
        dir->aux &= ~DEVFS_STORAGE_NODE;
        return 0;
    }
    int error = kernel_generated_path(*dir, *relative, name, KERNEL_PATH_MAX);
    if (error) return error;
    if (reserved_name(fs, name)) return -LINUX_EROFS;
    *dir = (KernelFsNode){0};
    *relative = name;
    return 0;
}

// ---- Device files -----------------------------------------------------------------------------

// A device file is its device and its status flags: SCM_RIGHTS and exec share its description by
// those (core/fd/shared_status.h; the identity is the device's index). /dev/kmsg's also reads from
// a position (kmsg.h): the number of its next record is the description's position, which every
// process that holds the description shares, as Linux's file does; where that record lies in the
// log is this process's hint.
typedef struct {
    int index;
    const KernelDevFs *fs;
    KernelSharedStatus status;
    struct Instance *instance; // /dev/kmsg's log: the instance the file was opened in
    uint32_t kmsg_offset;      // the hint, under the description's position lock
    KernelWakeWatch watch;     // what wakes its readers (watched while `instance`)
} Device;

static int is_kmsg(const Device *device) { return devices[device->index].kind == DEVICE_KMSG; }

// A device file of `index` in the calling process's instance: /dev/kmsg's watches its log.
static Device *device_new(int index, const KernelDevFs *fs) {
    Device *device = calloc(1, sizeof(*device));
    if (!device) return NULL;
    device->index = index;
    device->fs = fs;
    struct Instance *instance = current_instance();
    if (devices[index].kind == DEVICE_KMSG && instance && instance->kmsg) {
        device->instance = instance;
        kernel_wake_watch(instance->wake, &device->watch, kernel_kmsg_point(instance));
    }
    return device;
}

static KernelKmsgPosition kmsg_position(const Device *device) {
    return (KernelKmsgPosition){kernel_shared_status_position(&device->status), device->kmsg_offset};
}

static void kmsg_set_position(Device *device, KernelKmsgPosition position) {
    device->kmsg_offset = position.offset;
    kernel_shared_status_set_position(&device->status, position.seq);
}

static unsigned device_flags(const Device *device) { return kernel_shared_status_flags(&device->status); }

static int64_t device_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    Device *device = object;
    unsigned flags = device_flags(device);
    if ((flags & KOPEN_PATH) || (flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    if (!length) return 0;
    switch (devices[device->index].kind) {
    case DEVICE_NULL:
    case DEVICE_CONSOLE:
        return 0;
    case DEVICE_KMSG: {
        if (!device->instance) return -LINUX_ENODEV;
        kernel_wake_arm(device->instance->wake, device->watch.point); // before looking (core/event/wake.h)
        KernelKmsgPosition position = kmsg_position(device);
        int64_t result = kernel_kmsg_read(device->instance, &position, buffer, length);
        kmsg_set_position(device, position);
        return result;
    }
    case DEVICE_RTC: return -LINUX_EINVAL; // a read waits for an interrupt, which the RTC has none of (rtc.h)
    case DEVICE_ZERO:
    case DEVICE_FULL:
        memset(buffer, 0, length);
        return (int64_t)length;
    case DEVICE_RANDOM: {
        size_t chunk = length > 256 * 1024 ? 256 * 1024 : length;
        int error = host_random_bytes(buffer, chunk);
        return error ? error : (int64_t)chunk;
    }
    }
    return -LINUX_EIO;
}

static int64_t device_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    Device *device = object;
    unsigned flags = device_flags(device);
    if ((flags & KOPEN_PATH) || (flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    if (devices[device->index].kind == DEVICE_CONSOLE) return device->fs->write_console(buffer, length);
    if (is_kmsg(device)) return device->instance ? kernel_kmsg_write(device->instance, buffer, length) : -LINUX_ENODEV;
    if (devices[device->index].kind == DEVICE_RTC) return -LINUX_EINVAL; // rtc-dev has no write
    return devices[device->index].kind == DEVICE_FULL ? -LINUX_ENOSPC : (int64_t)length;
}

static int64_t device_lseek(void *object, int64_t offset, int whence) {
    Device *device = object;
    if (device_flags(device) & KOPEN_PATH) return -LINUX_EBADF;
    if (!is_kmsg(device) || !device->instance) return 0;
    KernelKmsgPosition position = kmsg_position(device);
    int64_t result = kernel_kmsg_seek(device->instance, &position, offset, whence);
    kmsg_set_position(device, position);
    return result;
}

// /dev/kmsg is readable when a record is there (and never says it is writable, as Linux's
// devkmsg_poll); the other devices always are both.
static uint32_t device_poll_mask(void *object) {
    Device *device = object;
    if (!is_kmsg(device)) return GUEST_EVENT_DEFAULT_POLL;
    if (!device->instance) return 0;
    kernel_wake_arm(device->instance->wake, device->watch.point);
    return kernel_kmsg_poll(device->instance, kmsg_position(device));
}

static KernelWaiterQueue *device_wait_queue(void *object, int for_write) {
    Device *device = object;
    return is_kmsg(device) && device->instance && !for_write ? &device->watch.queue : NULL;
}

// /dev/kmsg's reads and lseeks move its position one at a time, as Linux's under the file's mutex.
static unsigned device_atomic_position(void *object) {
    return is_kmsg(object) ? KERNEL_POSITION_ATOMIC : 0;
}

// /dev/rtc0's ioctls (rtc.h); the other devices have none.
static int64_t device_ioctl(void *object, const GuestMemory *memory, uint32_t request, uint64_t argument) {
    Device *device = object;
    if (devices[device->index].kind != DEVICE_RTC) return -LINUX_ENOTTY;
    return kernel_rtc_ioctl(kernel_cred_current(), memory, request, argument);
}

static int device_get_flags(void *object) { return (int)device_flags(object); }

// F_SETFL's flags a device keeps, as Linux keeps them for a file without direct I/O or O_NOATIME's
// owner check: they say how the descriptor is used, and the device does what it does either way.
static int device_set_flags(void *object, unsigned flags) {
    kernel_shared_status_set_flags(&((Device *)object)->status, KOPEN_APPEND | KOPEN_NONBLOCK | KOPEN_FASYNC, flags);
    return 0;
}

static void device_stat_of(int index, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = devices[index].ino;
    DeviceKind kind = devices[index].kind;
    out->mode = kind == DEVICE_CONSOLE ? 0020600u : kind == DEVICE_KMSG || kind == DEVICE_RTC ? 0020644u : 0020666u;
    out->nlink = 1;
    out->rdev_major = devices[index].major;
    out->rdev_minor = devices[index].minor;
    out->rdev = ((uint64_t)out->rdev_major << 8) | out->rdev_minor;
    out->blksize = 4096;
}

static int device_stat(void *object, KernelStat *out) {
    device_stat_of(((Device *)object)->index, out);
    return 0;
}

static int device_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    *identity = 0; // the description's: the device
    return kernel_shared_status_share(&((Device *)object)->status, current_instance(), create, id);
}

static void device_description_created(void *object, GuestFileDescription *file) {
    kernel_shared_status_created(&((Device *)object)->status, file);
}

static int device_fork_prepare(void *object, int32_t child, int undo) {
    return kernel_shared_status_fork_prepare(&((Device *)object)->status, current_instance(), child, undo);
}

static void device_close(void *object) {
    Device *device = object;
    if (device->instance) kernel_wake_unwatch(device->instance->wake, &device->watch);
    kernel_shared_status_close(&device->status);
    free(object);
}

// A thread of the parent that waited on /dev/kmsg as it forked is not in the child: its waiter,
// on that thread's stack, leaves the child's copy of the queue.
static int device_after_fork(void *object, int in_child) {
    Device *device = object;
    if (in_child && device->instance) kernel_wq_forked(&device->watch.queue);
    return 0;
}
static int device_maps_anonymous(void *object) { return devices[((Device *)object)->index].kind == DEVICE_ZERO; }

static const KernelFileOps device_ops = {
    .concurrent = 1,
    .whole_transfers = 1,
    .scope = KSCOPE_PROCESS,
    .after_fork = device_after_fork,
    .read = device_read,
    .write = device_write,
    .lseek = device_lseek,
    .ioctl_guest = device_ioctl,
    .atomic_position = device_atomic_position,
    .poll_mask = device_poll_mask,
    .wait_queue = device_wait_queue,
    .get_flags = device_get_flags,
    .set_flags = device_set_flags,
    .stat = device_stat,
    .maps_anonymous = device_maps_anonymous,
    .description_created = device_description_created,
    .fork_prepare = device_fork_prepare,
    .share = device_share,
    .remade_by = KERNEL_REMADE_BY_MOUNT,
    .close = device_close,
};

// ---- KernelFsOps ------------------------------------------------------------------------------

// The open file of `device` (device_new's).
static void device_open(Device *device, uint64_t kflags, KernelOpened *out) {
    kernel_shared_status_init(&device->status,
                              (unsigned)(kflags & (kflags & KOPEN_PATH ? KOPEN_PATH | KOPEN_NOFOLLOW
                                                                     : KOPEN_ACCMODE | KOPEN_NONBLOCK)),
                              (uint64_t)device->index);
    if (device->instance) kmsg_set_position(device, kernel_kmsg_first(device->instance)); // the oldest record
    *out = (KernelOpened){.resource = {.metadata = device, .kind = GUEST_FILE_KERNEL, .ops = &device_ops}};
}

static int devfs_open(void *instance, KernelFsNode dir, const char *relative, uint64_t kflags, uint32_t mode,
                      const KernelNewOwner *owner, KernelOpened *out) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    KernelFsNode storage_dir = dir;
    const char *path = relative;
    if (!storage_path(fs, &storage_dir, &path, name))
        return kernel_tmpfs_ops.open(fs->storage, storage_dir, path, kflags, mode, owner, out);
    int error = kernel_generated_path(dir, relative, name, sizeof(name));
    if (error) return error;
    if (!*name) {
        static const KernelDirEntry fixed[] = {
            {".", 10, KERNEL_DT_DIR},       {"..", 1, KERNEL_DT_DIR},        {"null", 100, KERNEL_DT_CHR},
            {"zero", 101, KERNEL_DT_CHR},   {"full", 102, KERNEL_DT_CHR},    {"urandom", 103, KERNEL_DT_CHR},
            {"random", 104, KERNEL_DT_CHR}, {"shm", 105, KERNEL_DT_DIR},     {"net", TUN_DIRECTORY_INO, KERNEL_DT_DIR},
            {"fuse", FUSE_INO, KERNEL_DT_CHR}, {"ashmem", KERNEL_ASHMEM_INO, KERNEL_DT_CHR},
            {"binder", KERNEL_BINDER_FIRST_INO, KERNEL_DT_CHR},
            {"hwbinder", KERNEL_BINDER_FIRST_INO + 1, KERNEL_DT_CHR},
            {"vndbinder", KERNEL_BINDER_FIRST_INO + 2, KERNEL_DT_CHR},
            {"vmia", KERNEL_VMIA_CTL_INO, KERNEL_DT_CHR}, {"kmsg", 112, KERNEL_DT_CHR},
            {"rtc0", 113, KERNEL_DT_CHR},
        };
        size_t count = sizeof(fixed) / sizeof(fixed[0]);
        int pts = fs->pseudo_terminals ? 2 : 0;
        unsigned serial_count = 0;
        for (unsigned port = 1; port <= KERNEL_SERIAL_PORTS; ++port)
            serial_count += kernel_serial_has(fs->serial.ports, port);
        bool camera = kernel_camera_generation(current_instance()) != 0, dri = dri_path("dri") != 0,
             dsp = dsp_path(KERNEL_AUDIO_NODE) != 0, screen = screen_path("fb0") != 0, isa = isa_path("vmia-isa") != 0,
             swap = swap_path("vmia-swap") != 0;
        KernelDirEntry *entries =
            malloc((count + serial_count + (unsigned)camera + (unsigned)dri + 2 * (unsigned)dsp + (unsigned)pts +
                    2 * (unsigned)screen + (unsigned)isa + (unsigned)swap +
                    (fs->write_console != NULL)) * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        memcpy(entries, fixed, sizeof(fixed));
        if (fs->write_console) entries[count++] = (KernelDirEntry){"console", 109, KERNEL_DT_CHR};
        if (pts) {
            KernelStat ptmx;
            kernel_ptmx_stat(&ptmx);
            entries[count++] = (KernelDirEntry){"ptmx", ptmx.ino, KERNEL_DT_CHR};
            entries[count++] = (KernelDirEntry){"pts", PTS_DIRECTORY_INO, KERNEL_DT_DIR};
        }
        for (unsigned port = 1; port <= KERNEL_SERIAL_PORTS; ++port) {
            if (!kernel_serial_has(fs->serial.ports, port)) continue;
            KernelStat info;
            kernel_serial_stat(port, &info);
            entries[count] = (KernelDirEntry){.ino = info.ino, .type = KERNEL_DT_CHR};
            kernel_serial_name(port, entries[count++].name);
        }
        if (camera) {
            KernelStat info;
            kernel_camera_stat(&info);
            entries[count++] = (KernelDirEntry){"video0", info.ino, KERNEL_DT_CHR};
        }
        if (dri) entries[count++] = (KernelDirEntry){"dri", DRI_DIRECTORY_INO, KERNEL_DT_DIR};
        if (isa) entries[count++] = (KernelDirEntry){"vmia-isa", KERNEL_ISA_INO, KERNEL_DT_CHR};
        if (swap) entries[count++] = (KernelDirEntry){"vmia-swap", KERNEL_SWAP_INO, KERNEL_DT_CHR};
        if (screen) {
            KernelStat info;
            kernel_fb_stat(&info);
            entries[count++] = (KernelDirEntry){"fb0", info.ino, KERNEL_DT_CHR};
            entries[count++] = (KernelDirEntry){"input", INPUT_DIRECTORY_INO, KERNEL_DT_DIR};
        }
        if (dsp) {
            KernelStat info;
            kernel_audio_stat(&info);
            entries[count++] = (KernelDirEntry){KERNEL_AUDIO_NODE, info.ino, KERNEL_DT_CHR};
            kernel_sound_stat(KERNEL_SOUND_FOLDER, &info);
            entries[count++] = (KernelDirEntry){KERNEL_SOUND_DIRECTORY, info.ino, KERNEL_DT_DIR};
        }
        int list_error = fs->storage ? kernel_tmpfs_list_root(fs->storage, &entries, &count) : 0;
        if (list_error) {
            free(entries);
            return list_error;
        }
        return kernel_listing_open(&kernel_devfs_ops, fs, "", entries, count, 10, LINUX_TMPFS_MAGIC, kflags, out);
    }
    int fd = magic_link(name);
    if (fd != -1) {
        GuestFileDescription *file = fd < 0 ? NULL : guest_fd_acquire(fs->files, fd);
        if (!file) return -LINUX_ENOENT;
        *out = (KernelOpened){.existing = file};
        return 0;
    }
    if (tun_path(name) == 1) {
        KernelDirEntry *entries = malloc(3 * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        entries[0] = (KernelDirEntry){".", TUN_DIRECTORY_INO, KERNEL_DT_DIR};
        entries[1] = (KernelDirEntry){"..", 10, KERNEL_DT_DIR};
        entries[2] = (KernelDirEntry){"tun", TUN_INO, KERNEL_DT_CHR};
        return kernel_listing_open(&kernel_devfs_ops, fs, name, entries, 3, TUN_DIRECTORY_INO, LINUX_TMPFS_MAGIC, kflags, out);
    }
    if (tun_path(name) == 2) return -LINUX_ENODEV;
    if (dri_path(name) == 1) {
        KernelStat node;
        kernel_gpu_stat(&node);
        KernelDirEntry *entries = malloc(3 * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        entries[0] = (KernelDirEntry){".", DRI_DIRECTORY_INO, KERNEL_DT_DIR};
        entries[1] = (KernelDirEntry){"..", 10, KERNEL_DT_DIR};
        entries[2] = (KernelDirEntry){"renderD128", node.ino, KERNEL_DT_CHR};
        return kernel_listing_open(&kernel_devfs_ops, fs, name, entries, 3, DRI_DIRECTORY_INO, LINUX_TMPFS_MAGIC, kflags, out);
    }
    if (dri_path(name) == 2) {
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        if (kflags & KOPEN_PATH) return -LINUX_EOPNOTSUPP;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        *out = (KernelOpened){0};
        return kernel_gpu_open(current_instance(), (unsigned)kflags, &out->resource);
    }
    switch (screen_path(name)) {
    case 2: {
        KernelStat node;
        kernel_evdev_stat(&node);
        KernelDirEntry *entries = malloc(3 * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        entries[0] = (KernelDirEntry){".", INPUT_DIRECTORY_INO, KERNEL_DT_DIR};
        entries[1] = (KernelDirEntry){"..", 10, KERNEL_DT_DIR};
        entries[2] = (KernelDirEntry){"event0", node.ino, KERNEL_DT_CHR};
        return kernel_listing_open(&kernel_devfs_ops, fs, name, entries, 3, INPUT_DIRECTORY_INO, LINUX_TMPFS_MAGIC, kflags, out);
    }
    case 1:
    case 3:
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        if (kflags & KOPEN_PATH) return -LINUX_EOPNOTSUPP;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        *out = (KernelOpened){0};
        return screen_path(name) == 1 ? kernel_fb_open(current_instance(), (unsigned)kflags, &out->resource)
                                      : kernel_evdev_open(current_instance(), (unsigned)kflags, &out->resource);
    }
    KernelSoundNode sound = kernel_sound_node(current_instance(), name);
    if (sound == KERNEL_SOUND_FOLDER) {
        KernelDirEntry *entries = malloc((KERNEL_SOUND_NODES + 1) * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        KernelStat info;
        size_t count = 0;
        kernel_sound_stat(sound, &info);
        uint64_t folder = info.ino;
        entries[count++] = (KernelDirEntry){".", folder, KERNEL_DT_DIR};
        entries[count++] = (KernelDirEntry){"..", 10, KERNEL_DT_DIR};
        for (int node = KERNEL_SOUND_FOLDER + 1; node < KERNEL_SOUND_NODES; ++node) {
            kernel_sound_stat((KernelSoundNode)node, &info);
            entries[count] = (KernelDirEntry){.ino = info.ino, .type = KERNEL_DT_CHR};
            snprintf(entries[count].name, sizeof(entries[count].name), "%s", kernel_sound_name((KernelSoundNode)node));
            ++count;
        }
        return kernel_listing_open(&kernel_devfs_ops, fs, name, entries, count, folder, LINUX_TMPFS_MAGIC, kflags, out);
    }
    if (sound || dsp_path(name)) {
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        if (kflags & KOPEN_PATH) return -LINUX_EOPNOTSUPP;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        *out = (KernelOpened){0};
        return sound ? kernel_sound_open(current_instance(), sound, (unsigned)kflags, &out->resource)
                     : kernel_audio_open(current_instance(), (unsigned)kflags, &out->resource);
    }
    if (tty_path(fs, name)) {
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        int64_t terminal = kernel_terminal_controlling(kernel_current);
        if (terminal < 0) return (int)terminal;
        if (kflags & KOPEN_PATH) return -LINUX_ENOENT; // the host's /dev/tty itself
        uint32_t number;
        if (fs->pseudo_terminals && kernel_pty_number((uint32_t)terminal, &number)) {
            *out = (KernelOpened){0};
            int error = kernel_pty_open_replica(current_instance(), number, kflags | KOPEN_NOCTTY, &out->resource);
            return error == -LINUX_ENOENT ? -LINUX_EIO : error;
        }
        return fs->open_terminal ? fs->open_terminal((uint32_t)terminal, kflags | KOPEN_NOCTTY, out) : -LINUX_ENXIO;
    }
    uint32_t number;
    switch (pts_path(fs, name, &number)) {
    case 1:
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        *out = (KernelOpened){0};
        return kernel_pty_open_master(current_instance(), kflags, &out->resource);
    case 2: {
        uint32_t numbers[KERNEL_PTYS];
        size_t ptys = kernel_pty_list(current_instance(), numbers, KERNEL_PTYS);
        KernelDirEntry *entries = malloc((3 + ptys) * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        KernelStat ptmx;
        kernel_ptmx_stat(&ptmx);
        entries[0] = (KernelDirEntry){".", PTS_DIRECTORY_INO, KERNEL_DT_DIR};
        entries[1] = (KernelDirEntry){"..", 10, KERNEL_DT_DIR};
        entries[2] = (KernelDirEntry){"ptmx", ptmx.ino, KERNEL_DT_CHR};
        for (size_t index = 0; index < ptys; ++index) {
            KernelStat info = {0};
            kernel_pty_stat(current_instance(), numbers[index], &info);
            entries[3 + index] = (KernelDirEntry){.ino = info.ino, .type = KERNEL_DT_CHR};
            snprintf(entries[3 + index].name, sizeof(entries[3 + index].name), "%u", (unsigned)numbers[index]);
        }
        return kernel_listing_open(&kernel_devfs_ops, fs, name, entries, 3 + ptys, PTS_DIRECTORY_INO,
                                   LINUX_DEVPTS_MAGIC, kflags, out);
    }
    case 3: // ENOENT for a number that is no terminal of the instance's: the host's, below
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        *out = (KernelOpened){0};
        return kernel_pty_open_replica(current_instance(), number, kflags, &out->resource);
    }
    int domain = binder_domain(name);
    if (domain >= 0 || !strcmp(name, "ashmem")) {
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        if ((kflags & KOPEN_ACCMODE) > KOPEN_RDWR && !(kflags & KOPEN_PATH)) return -LINUX_EINVAL;
        return domain < 0 ? kernel_ashmem_open(current_instance(), (unsigned)kflags, out)
                          : kernel_binder_open(current_instance(), (unsigned)domain, (unsigned)kflags, out);
    }
    if (fuse_path(name)) {
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        KernelTask *task = kernel_current;
        return kernel_fuse_device_open(task && task->process ? task->process->instance : NULL, fs->files, kflags, out);
    }
    if (vmia_ctl_path(name)) {
        return kernel_vmia_ctl_open(current_instance(), kflags, out);
    }
    if (isa_path(name)) return kernel_isa_open(current_instance(), kflags, out);
    if (swap_path(name)) return kernel_swap_open(current_instance(), kflags, out);
    if (!strcmp(name, "video0")) {
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        if (kflags & KOPEN_PATH) return -LINUX_EOPNOTSUPP;
        if ((kflags & KOPEN_ACCMODE) > KOPEN_RDWR) return -LINUX_EINVAL;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL))
            return kernel_camera_generation(current_instance()) ? -LINUX_EEXIST : -LINUX_ENOENT;
        *out = (KernelOpened){0};
        return kernel_camera_open(current_instance(), (unsigned)kflags, &out->resource);
    }
    unsigned serial = kernel_serial_port(name);
    if (kernel_serial_has(fs->serial.ports, serial)) {
        if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
        if (kflags & KOPEN_PATH) return -LINUX_EOPNOTSUPP;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        *out = (KernelOpened){0};
        return fs->serial.open ? fs->serial.open(fs->serial.context, serial, kflags, &out->resource) : -LINUX_ENODEV;
    }
    int index = device_index(fs, name);
    if (index < 0) return -LINUX_ENOENT;
    if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    Device *device = device_new(index, fs);
    if (!device) return -LINUX_ENOMEM;
    device_open(device, kflags, out);
    return 0;
}

int kernel_chrdev_open(uint32_t major, uint32_t minor, uint64_t kflags, KernelOpened *out) {
    for (int index = 0; index < DEVICE_COUNT; ++index) {
        if (devices[index].kind == DEVICE_CONSOLE || devices[index].major != major || devices[index].minor != minor)
            continue;
        Device *device = device_new(index, NULL);
        if (!device) return -LINUX_ENOMEM;
        device_open(device, kflags, out);
        return 0;
    }
    return -LINUX_ENXIO;
}

static int devfs_stat(void *instance, KernelFsNode dir, const char *relative, int nofollow, KernelStat *out) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    KernelFsNode storage_dir = dir;
    const char *path = relative;
    if (!storage_path(fs, &storage_dir, &path, name))
        return kernel_tmpfs_ops.stat(fs->storage, storage_dir, path, nofollow, out);
    int error = kernel_generated_path(dir, relative, name, sizeof(name));
    if (error) return error;
    memset(out, 0, sizeof(*out));
    out->nlink = 1;
    out->blksize = 4096;
    if (!*name) {
        out->ino = 10;
        out->mode = 0040755u;
        out->nlink = 2;
        return 0;
    }
    int index = device_index(fs, name);
    if (index >= 0) {
        device_stat_of(index, out);
        return 0;
    }
    uint32_t number;
    switch (pts_path(fs, name, &number)) {
    case 1:
        kernel_ptmx_stat(out);
        return 0;
    case 2:
        out->ino = PTS_DIRECTORY_INO;
        out->mode = 0040755u;
        out->nlink = 2;
        return 0;
    case 3:
        return kernel_pty_stat(current_instance(), number, out);
    }
    if (tun_path(name) == 1) {
        out->ino = TUN_DIRECTORY_INO;
        out->mode = 0040755u;
        out->nlink = 2;
        return 0;
    }
    if (tun_path(name) == 2) {
        out->ino = TUN_INO;
        out->mode = 0020666u;
        out->rdev_major = 10;
        out->rdev_minor = 200;
        out->rdev = ((uint64_t)out->rdev_major << 8) | out->rdev_minor;
        return 0;
    }
    if (dri_path(name) == 1) {
        out->ino = DRI_DIRECTORY_INO;
        out->mode = 0040755u;
        out->nlink = 2;
        return 0;
    }
    if (dri_path(name) == 2) {
        kernel_gpu_stat(out);
        return 0;
    }
    switch (screen_path(name)) {
    case 1: kernel_fb_stat(out); return 0;
    case 2:
        out->ino = INPUT_DIRECTORY_INO;
        out->mode = 0040755u;
        out->nlink = 2;
        return 0;
    case 3: kernel_evdev_stat(out); return 0;
    }
    KernelSoundNode sound = kernel_sound_node(current_instance(), name);
    if (sound) {
        kernel_sound_stat(sound, out);
        return 0;
    }
    if (dsp_path(name)) {
        kernel_audio_stat(out);
        return 0;
    }
    int domain = binder_domain(name);
    if (domain >= 0) {
        kernel_binder_stat((unsigned)domain, out);
        return 0;
    }
    if (!strcmp(name, "ashmem")) {
        kernel_ashmem_stat(out);
        return 0;
    }
    if (fuse_path(name)) {
        out->ino = FUSE_INO;
        out->mode = 0020666u;
        out->rdev_major = KERNEL_FUSE_DEVICE_MAJOR;
        out->rdev_minor = KERNEL_FUSE_DEVICE_MINOR;
        out->rdev = ((uint64_t)out->rdev_major << 8) | out->rdev_minor;
        return 0;
    }
    if (vmia_ctl_path(name)) {
        kernel_vmia_ctl_stat(out);
        return 0;
    }
    if (isa_path(name)) {
        kernel_isa_stat(out);
        return 0;
    }
    if (swap_path(name)) {
        kernel_swap_stat(out);
        return 0;
    }
    if (!strcmp(name, "video0") && kernel_camera_generation(current_instance())) {
        kernel_camera_stat(out);
        return 0;
    }
    unsigned serial = kernel_serial_port(name);
    if (kernel_serial_has(fs->serial.ports, serial)) {
        kernel_serial_stat(serial, out);
        return 0;
    }
    int fd = magic_link(name);
    if (fd < 0 || !guest_fd_get(fs->files, fd)) return -LINUX_ENOENT;
    if (!nofollow) return KERNEL_FS_STAT_OPENED;
    out->ino = 200u + (uint64_t)fd;
    out->mode = 0120777u;
    return 0;
}

static int64_t devfs_readlink(void *instance, KernelFsNode dir, const char *relative, char *out, size_t cap) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    KernelFsNode storage_dir = dir;
    const char *path = relative;
    if (!storage_path(fs, &storage_dir, &path, name)) {
        int64_t result = kernel_tmpfs_ops.readlink(fs->storage, storage_dir, path, out, cap);
        if (result != -LINUX_ENOENT || is_storage_node(dir)) return result;
    }
    int error = kernel_generated_path(dir, relative, name, sizeof(name));
    if (error) return error;
    int fd = magic_link(name);
    if (fd < 0 || fd > 2) {
        int defined = defines(fs, name) || kernel_serial_has(fs->serial.ports, kernel_serial_port(name)) ||
                      (!strcmp(name, "video0") && kernel_camera_generation(current_instance()));
        return defined ? -LINUX_EINVAL : -LINUX_ENOENT;
    }
    char target[] = "/proc/self/fd/0";
    target[sizeof(target) - 2] = (char)('0' + fd);
    size_t length = sizeof(target) - 1 < cap ? sizeof(target) - 1 : cap;
    memcpy(out, target, length);
    return (int64_t)length;
}

// A device file's path inside the file system, for /proc/self/fd and snapshots.
static int devfs_describe_file(void *instance, const GuestFdResource *file, char *out, size_t cap) {
    KernelDevFs *fs = instance;
    if (fs->pseudo_terminals && kernel_pty_file(file)) return kernel_pty_describe(file, out, cap);
    if (fs->storage && file->ops != &device_ops)
        return kernel_tmpfs_ops.describe_file(fs->storage, file, out, cap);
    if (file->ops != &device_ops) return -LINUX_ENOENT;
    const char *name = devices[((const Device *)file->metadata)->index].name;
    if (strlen(name) + 2 > cap) return -LINUX_ENAMETOOLONG;
    out[0] = '/';
    strcpy(out + 1, name);
    return 0;
}

static int devfs_owns(void *instance, const GuestFdResource *file) {
    const KernelDevFs *fs = instance;
    // The files devfs_describe_file names: devices, its generated directories, pseudo-terminals
    // (one TIOCGPTPEER opens with no walk) and the files of its storage (/dev/shm).
    return file->ops == &device_ops || kernel_generated_owns(&kernel_devfs_ops, instance, file) ||
           (fs->pseudo_terminals && kernel_pty_file(file)) || (fs->storage && kernel_tmpfs_ops.owns(fs->storage, file));
}

// A device file another process shared: the device its description names.
static int devfs_adopt_description(void *fs_instance, struct Instance *instance, KernelObjectId id, uint64_t identity,
                                   GuestFdResource *out) {
    const KernelDevFs *fs = fs_instance;
    // A directory has an identity (core/fs/kernfs.c); a device's description says which it is.
    if (identity) return kernel_generated_adopt(&kernel_devfs_ops, fs_instance, instance, id, identity, LINUX_TMPFS_MAGIC, out);
    KernelSharedStatus status = {0};
    int error = kernel_shared_status_adopt(&status, instance, id);
    uint64_t index = error ? 0 : kernel_shared_status_identity(&status);
    if (!error && (index >= DEVICE_COUNT || (devices[index].kind == DEVICE_CONSOLE && !fs->write_console)))
        error = -LINUX_ESTALE;
    Device *device = error ? NULL : device_new((int)index, fs);
    if (!device) return error ? error : -LINUX_ENOMEM;
    device->status = status; // and with it the position of /dev/kmsg's
    *out = (GuestFdResource){.metadata = device, .kind = GUEST_FILE_KERNEL, .ops = &device_ops};
    return 0;
}

static int devfs_snapshot(void *instance, KernelFsSnapshot *out) {
    (void)instance;
    strcpy(out->kind, "devfs");
    return 0;
}

static int devfs_statfs(void *instance, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)instance; (void)dir; (void)path;
    memset(out, 0, sizeof(*out));
    out->f_type = LINUX_TMPFS_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
    return 0;
}

static int devfs_mkdir(void *instance, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error == -LINUX_EROFS && fs->storage ? -LINUX_EEXIST : error;
    return kernel_tmpfs_ops.mkdir(fs->storage, dir, path, mode, owner);
}

static int devfs_mknod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device, const KernelNewOwner *owner) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error == -LINUX_EROFS && fs->storage ? -LINUX_EEXIST : error;
    return kernel_tmpfs_ops.mknod(fs->storage, dir, path, mode, device, owner);
}

static int devfs_unlink(void *instance, KernelFsNode dir, const char *path, int remove_directory) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.unlink(fs->storage, dir, path, remove_directory);
}

static int devfs_symlink(void *instance, const char *target, KernelFsNode dir, const char *path, const KernelNewOwner *owner) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error == -LINUX_EROFS && fs->storage ? -LINUX_EEXIST : error;
    return kernel_tmpfs_ops.symlink(fs->storage, target, dir, path, owner);
}

static int devfs_chmod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.chmod(fs->storage, dir, path, mode, nofollow);
}

static int devfs_chown(void *instance, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode, int nofollow) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.chown(fs->storage, dir, path, uid, gid, mode, nofollow);
}

static int64_t devfs_getxattr(void *instance, KernelFsNode dir, const char *path, int nofollow, const char *attr, void *out, size_t cap) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.getxattr(fs->storage, dir, path, nofollow, attr, out, cap);
}

static int devfs_setxattr(void *instance, KernelFsNode dir, const char *path, int nofollow, const char *attr, const void *value, size_t size, int flags) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.setxattr(fs->storage, dir, path, nofollow, attr, value, size, flags);
}

static int64_t devfs_listxattr(void *instance, KernelFsNode dir, const char *path, int nofollow, char *out, size_t cap) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.listxattr(fs->storage, dir, path, nofollow, out, cap);
}

static int devfs_removexattr(void *instance, KernelFsNode dir, const char *path, int nofollow, const char *attr) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.removexattr(fs->storage, dir, path, nofollow, attr);
}

static int devfs_utimens(void *instance, KernelFsNode dir, const char *path, const KernelTimespec times[2], int nofollow) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.utimens(fs->storage, dir, path, times, nofollow);
}

static int devfs_tmpfile(void *instance, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode, KernelOpened *out) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.tmpfile(fs->storage, dir, path, flags, mode, out);
}

static int devfs_link_file(void *instance, const GuestFdResource *file, KernelFsNode dir, const char *path) {
    KernelDevFs *fs = instance;
    char name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &dir, &path, name);
    if (error) return error;
    return kernel_tmpfs_ops.link_file(fs->storage, file, dir, path);
}

static int devfs_rename(void *instance, KernelFsNode from, const char *old_path,
                       KernelFsNode to, const char *new_path, unsigned flags) {
    KernelDevFs *fs = instance;
    char old_name[KERNEL_PATH_MAX], new_name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &from, &old_path, old_name);
    if (!error) error = storage_path(fs, &to, &new_path, new_name);
    if (error) return error;
    return kernel_tmpfs_ops.rename(fs->storage, from, old_path, to, new_path, flags);
}

static int devfs_link(void *instance, KernelFsNode from, const char *old_path,
                       KernelFsNode to, const char *new_path, int follow) {
    KernelDevFs *fs = instance;
    char old_name[KERNEL_PATH_MAX], new_name[KERNEL_PATH_MAX];
    int error = storage_path(fs, &from, &old_path, old_name);
    if (!error) error = storage_path(fs, &to, &new_path, new_name);
    if (error) return error;
    return kernel_tmpfs_ops.link(fs->storage, from, old_path, to, new_path, follow);
}

static int devfs_node_of(void *instance, const GuestFdResource *file, KernelFsNode *out) {
    KernelDevFs *fs = instance;
    if (fs->storage && !kernel_tmpfs_ops.node_of(fs->storage, file, out)) {
        out->aux |= DEVFS_STORAGE_NODE;
        return 0;
    }
    return kernel_generated_node_of(instance, file, out);
}

static int devfs_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    KernelDevFs *fs = instance;
    if (is_storage_node(node)) {
        node.aux &= ~DEVFS_STORAGE_NODE;
        return kernel_tmpfs_ops.describe(fs->storage, node, out, cap);
    }
    return kernel_generated_describe(instance, node, out, cap);
}

static void devfs_node_release(void *instance, KernelFsNode node) {
    KernelDevFs *fs = instance;
    if (is_storage_node(node)) {
        node.aux &= ~DEVFS_STORAGE_NODE;
        kernel_tmpfs_ops.node_release(fs->storage, node);
    } else {
        kernel_generated_node_release(instance, node);
    }
}

const KernelFsOps kernel_devfs_ops = {
    .concurrent = 1,
    .open = devfs_open,
    .stat = devfs_stat,
    .statfs = devfs_statfs,
    .readlink = devfs_readlink,
    .mkdir = devfs_mkdir,
    .mknod = devfs_mknod,
    .unlink = devfs_unlink,
    .symlink = devfs_symlink,
    .chmod = devfs_chmod,
    .chown = devfs_chown,
    .getxattr = devfs_getxattr,
    .setxattr = devfs_setxattr,
    .listxattr = devfs_listxattr,
    .removexattr = devfs_removexattr,
    .utimens = devfs_utimens,
    .tmpfile = devfs_tmpfile,
    .link_file = devfs_link_file,
    .rename = devfs_rename,
    .link = devfs_link,
    .describe = devfs_describe,
    .describe_file = devfs_describe_file,
    .owns = devfs_owns,
    .hides = devfs_hides,
    .adopt_description = devfs_adopt_description,
    .node_of = devfs_node_of,
    .node_release = devfs_node_release,
    .snapshot = devfs_snapshot,
};
