// getentropy generates bytes on the host, then copies them to a guest buffer.
// Observe the memory transaction without relying on a racing mprotect.
#include "check.h"
#include "core/linux_errno.h"
#include "core/task/task.h"

#include <string.h>

static unsigned char output[256];
static unsigned generated, accesses;

static void provide_entropy(void *data, size_t size) {
    CHECK_EQ(kernel_current->locks_held, 0);
    CHECK(!kernel_current->darwin.abi_lock_held);
    ++generated;
    memset(data, 0x5a, size);
}

static int on_access(void *context, uint64_t start, size_t size) {
    (void)context;
    (void)start;
    (void)size;
    CHECK_EQ(kernel_current->locks_held, KERNEL_HELD_MM_READ);
    CHECK(!kernel_current->darwin.abi_lock_held);
    ++accesses;
    return 0;
}

static int64_t request(uint64_t address, size_t count) {
    const DarwinHost host = {.entropy = provide_entropy};
    const uint64_t args[8] = {address, count};
    GuestSyscallResult result = kernel_darwin_syscall(kernel_current, &host, 500, args, NULL, NULL, NULL);
    CHECK_EQ(kernel_current->locks_held, 0);
    return result.value;
}

int main(void) {
    static KernelProcess process;
    static KernelTask task;
    const GuestSwapOps swap = {.ready = on_access};
    GuestRegion region = {.start = {(uintptr_t)output}, .size = sizeof(output), .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096, .swap = &swap};
    process.memory = &memory;
    kernel_locks_init(&process.locks);
    task.process = &process;
    kernel_current = &task;
    CHECK_EQ(request((uintptr_t)output, 8), 0);
    CHECK(accesses > 0);
    CHECK_EQ(output[7], 0x5a);
    CHECK_EQ(output[8], 0);
    CHECK_EQ(request((uintptr_t)output, sizeof(output)), 0);
    CHECK_EQ(output[255], 0x5a);
    CHECK_EQ(request((uintptr_t)output, sizeof(output) + 1), -LINUX_EIO);
    CHECK_EQ(generated, 2);
    CHECK_EQ(request((uintptr_t)(output + sizeof(output)), 8), -LINUX_EFAULT);
    region.permissions = GUEST_READ;
    output[0] = 0;
    CHECK_EQ(request((uintptr_t)output, 8), -LINUX_EFAULT);
    CHECK_EQ(output[0], 0);
    kernel_current = NULL;
    kernel_rwlock_destroy(&process.locks.mm);
    kernel_rwlock_destroy(&process.locks.files);
    kernel_mutex_destroy(&process.locks.signals);
    return check_result();
}
