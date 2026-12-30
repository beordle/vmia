// /dev/vmia-swap (core/fs/swap_dev.h).

#include "swap_dev.h"

#include "../fd/fd_table.h"
#include "../fd/sys_file.h"
#include "../guest.h"
#include "../instance/instance.h"
#include "../linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct vmia_swap_range) == 16, "struct vmia_swap_range");

typedef struct {
    const HostSwap *host;
    int64_t area;
    unsigned flags;
} SwapFile;

// A stream has a position, and this device has none.
static int64_t swap_no_read(void *object, void *data, size_t size, unsigned flags) {
    (void)object, (void)data, (void)size, (void)flags;
    return -LINUX_EINVAL;
}

static int64_t swap_no_write(void *object, const void *data, size_t size, unsigned flags) {
    (void)object, (void)data, (void)size, (void)flags;
    return -LINUX_EINVAL;
}

static int64_t swap_pread(void *object, void *data, size_t size, int64_t offset) {
    const SwapFile *file = object;
    return file->host->read(file->host->ctx, file->area, data, size, offset);
}

static int64_t swap_pwrite(void *object, const void *data, size_t size, int64_t offset) {
    const SwapFile *file = object;
    return file->host->write(file->host->ctx, file->area, data, size, offset);
}

static int64_t swap_ioctl(void *object, const GuestMemory *memory, uint32_t request, uint64_t argument) {
    const SwapFile *file = object;
    if (request != VMIA_SWAP_DISCARD) return -LINUX_ENOTTY;
    if ((file->flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    struct vmia_swap_range range;
    if (guest_copy_in(memory, argument, &range, sizeof(range))) return -LINUX_EFAULT;
    if (range.offset > INT64_MAX || range.size > INT64_MAX - range.offset) return -LINUX_EINVAL;
    if (!range.size) return 0;
    return file->host->discard(file->host->ctx, file->area, (int64_t)range.offset, (int64_t)range.size);
}

static int swap_stat(void *object, KernelStat *out) {
    (void)object;
    kernel_swap_stat(out);
    return 0;
}

static int swap_get_flags(void *object) { return (int)((SwapFile *)object)->flags; }

static int swap_describe(void *object, char *out, size_t capacity) {
    (void)object;
    return snprintf(out, capacity, "%s", VMIA_SWAP_DEVICE) < (int)capacity ? 0 : -LINUX_ENAMETOOLONG;
}

static void swap_close(void *object) {
    SwapFile *file = object;
    file->host->close(file->host->ctx, file->area);
    free(file);
}

static const KernelFileOps swap_ops = {
    .scope = KSCOPE_DESCRIPTION,
    .concurrent = 1,
    .no_fasync = 1,
    .read = swap_no_read,
    .write = swap_no_write,
    .pread = swap_pread,
    .pwrite = swap_pwrite,
    .stat = swap_stat,
    .get_flags = swap_get_flags,
    .ioctl_guest = swap_ioctl,
    .describe = swap_describe,
    .close = swap_close,
};

void kernel_swap_stat(KernelStat *out) {
    *out = (KernelStat){
        .ino = KERNEL_SWAP_INO,
        .mode = 0020666u,
        .nlink = 1,
        .rdev_major = KERNEL_SWAP_MAJOR,
        .rdev_minor = KERNEL_SWAP_MINOR,
        .rdev = ((uint64_t)KERNEL_SWAP_MAJOR << 8) | KERNEL_SWAP_MINOR,
        .blksize = 4096,
    };
}

int kernel_swap_open(Instance *instance, uint64_t kflags, KernelOpened *out) {
    if (!instance || !instance->swap) return -LINUX_ENOENT;
    if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if (kflags & KOPEN_PATH) return -LINUX_EOPNOTSUPP;
    if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
    SwapFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    int64_t area = instance->swap->open(instance->swap->ctx);
    if (area <= 0) {
        free(file);
        return area < 0 ? (int)area : -LINUX_EIO;
    }
    *file = (SwapFile){.host = instance->swap, .area = area, .flags = (unsigned)(kflags & KOPEN_ACCMODE)};
    *out = (KernelOpened){.resource = {.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &swap_ops}};
    return 0;
}

int64_t kernel_swap_area(KernelFiles *files, int fd, int writing) {
    GuestFileDescription *file;
    if (guest_fd_use(files->table, fd, &file)) return 0; // the kernel's EBADF
    const GuestFdResource *resource = guest_file_resource(file);
    int64_t area = 0;
    if (resource->ops == &swap_ops) {
        area = kernel_file_positioned_error(file, writing);
        if (!area) area = ((const SwapFile *)resource->metadata)->area;
    }
    guest_file_release(file);
    return area;
}
