// /dev/vmia-swap (core/fs/swap_dev.h): what an open gives, what the device refuses, and which
// descriptors kernel_swap_area says are one. The bytes' way from a guest is
// tests/wasm/native_wasm_swap.mjs.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/fd_table.h"
#include "core/fs/swap_dev.h"
#include "core/instance/instance.h"

#include <string.h>

static int64_t next_area = 1, closed, discarded[2];
static unsigned char bytes[64];

static int64_t area_open(void *ctx) {
    (void)ctx;
    return next_area < 0 ? next_area : next_area++;
}
static int64_t area_write(void *ctx, int64_t area, const void *data, size_t size, int64_t offset) {
    (void)ctx, (void)area;
    memcpy(bytes + offset, data, size);
    return (int64_t)size;
}
static int64_t area_read(void *ctx, int64_t area, void *data, size_t size, int64_t offset) {
    (void)ctx, (void)area;
    memcpy(data, bytes + offset, size);
    return (int64_t)size;
}
static int64_t area_discard(void *ctx, int64_t area, int64_t offset, int64_t size) {
    (void)ctx, (void)area;
    discarded[0] = offset, discarded[1] = size;
    return 0;
}
static void area_close(void *ctx, int64_t area) {
    (void)ctx;
    closed = area;
}
static const HostSwap host = {NULL, area_open, area_write, area_read, area_discard, area_close};

static struct vmia_swap_range range;
static GuestRegion region;
static GuestMemory memory;

static int64_t discard(const KernelOpened *opened, uint64_t offset, uint64_t size) {
    range = (struct vmia_swap_range){offset, size};
    return opened->resource.ops->ioctl_guest(opened->resource.metadata, &memory, VMIA_SWAP_DISCARD,
                                             (uint64_t)(uintptr_t)&range);
}

int main(void) {
    Instance without = {0}, with = {.swap = &host};
    KernelOpened opened = {0}, reader = {0};
    CHECK_EQ(kernel_swap_open(&without, KOPEN_RDWR, &opened), -LINUX_ENOENT);
    CHECK_EQ(kernel_swap_open(&with, KOPEN_DIRECTORY, &opened), -LINUX_ENOTDIR);
    CHECK_EQ(kernel_swap_open(&with, KOPEN_CREAT | KOPEN_EXCL, &opened), -LINUX_EEXIST);
    next_area = -LINUX_ENOSPC;
    CHECK_EQ(kernel_swap_open(&with, KOPEN_RDWR, &opened), -LINUX_ENOSPC);
    next_area = 7;
    CHECK_EQ(kernel_swap_open(&with, KOPEN_RDWR, &opened), 0);
    CHECK_EQ(kernel_swap_open(&with, KOPEN_RDONLY, &reader), 0);

    const KernelFileOps *ops = opened.resource.ops;
    void *file = opened.resource.metadata;
    KernelStat status;
    CHECK_EQ(ops->stat(file, &status), 0);
    CHECK_EQ(status.mode, 0020666);
    CHECK_EQ(status.rdev_minor, KERNEL_SWAP_MINOR);
    char back[4] = {0};
    CHECK_EQ(ops->pwrite(file, "swap", 4, 9), 4);
    CHECK_EQ(ops->pread(file, back, 4, 9), 4);
    CHECK(!memcmp(back, "swap", 4));
    CHECK_EQ(ops->write(file, "swap", 4, 0), -LINUX_EINVAL);
    CHECK_EQ(ops->read(file, back, 4, 0), -LINUX_EINVAL);
    CHECK(!ops->lseek && !ops->mmap && !ops->memory_object);

    region = (GuestRegion){.start = {(uint64_t)(uintptr_t)&range}, .size = sizeof(range), .permissions = GUEST_READ};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    CHECK_EQ(discard(&opened, 4096, 8192), 0);
    CHECK_EQ(discarded[0], 4096);
    CHECK_EQ(discarded[1], 8192);
    CHECK_EQ(discard(&reader, 0, 1), -LINUX_EBADF);
    CHECK_EQ(discard(&opened, UINT64_MAX, 1), -LINUX_EINVAL);
    CHECK_EQ(discard(&opened, 1, INT64_MAX), -LINUX_EINVAL);
    CHECK_EQ(ops->ioctl_guest(file, &memory, 0x5401, 0), -LINUX_ENOTTY);

    ops->close(file);
    CHECK_EQ(closed, 7);
    reader.resource.ops->close(reader.resource.metadata);
    CHECK_EQ(closed, 8);
    return check_result();
}
