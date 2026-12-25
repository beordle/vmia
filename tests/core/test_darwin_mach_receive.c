// The queued message and its guest destination must both remain stable until
// the header, body and trailer have been delivered.
#include "abi/darwin/wire.h"
#include "check.h"
#include "personality/darwin/state.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

static struct {
    DarwinMachHeader header;
    uint32_t body, trailer_type, trailer_size;
} buffer;
static uint32_t port;
static int checking, accesses;
static const DarwinHost host = {0};

static int on_access(void *context, uint64_t address, size_t size) {
    (void)context;
    (void)address;
    (void)size;
    if (checking) {
        CHECK_EQ(kernel_current->locks_held, KERNEL_HELD_MM_READ);
        CHECK(kernel_darwin_thread(kernel_current)->abi_lock_held);
        ++accesses;
    }
    return 0;
}

static int64_t receive(unsigned options, unsigned capacity) {
    uint64_t args[8] = {(uintptr_t)&buffer, UINT64_C(0x400000102) | options, 0, 0, 0, (uint64_t)port << 32, capacity};
    checking = 1;
    int64_t rc = kernel_darwin_syscall(kernel_current, &host, -47, args, NULL, NULL, NULL).value;
    checking = 0;
    CHECK_EQ(kernel_current->locks_held, 0);
    CHECK(!kernel_darwin_thread(kernel_current)->abi_lock_held);
    return rc;
}

int main(void) {
    static KernelProcess process;
    static KernelTask task;
    const GuestSwapOps swap = {.ready = on_access};
    GuestRegion region = {.start = {(uintptr_t)&buffer}, .size = sizeof(buffer), .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096, .swap = &swap};
    process.memory = &memory;
    kernel_locks_init(&process.locks);
    task.process = &process;
    CHECK(!kernel_darwin_attach(&process) && !kernel_darwin_thread_attach(&task, NULL));
    kernel_current = &task;
    uint64_t allocate[8] = {DARWIN_TASK_SELF, 1, (uintptr_t)&buffer};
    CHECK_EQ(kernel_darwin_syscall(&task, &host, -16, allocate, NULL, NULL, NULL).value, 0);
    port = buffer.header.bits;
    CHECK(port != 0);
    buffer.body = 0x1234;
    uint64_t size = sizeof(buffer.header) + sizeof(buffer.body);
    uint64_t send[8] = {(uintptr_t)&buffer, 1, (size << 32) | 20, port, UINT64_C(42) << 32};
    CHECK_EQ(kernel_darwin_syscall(&task, &host, -47, send, NULL, NULL, NULL).value, 0);
    buffer.body = 0;
    CHECK_EQ(receive(4, sizeof(buffer.header)), 0x10004004); // MACH_RCV_LARGE leaves it queued
    CHECK_EQ(buffer.header.size, size);
    CHECK(accesses > 0);
    region.permissions = GUEST_READ;
    CHECK_EQ(receive(0, sizeof(buffer)), 0x10004008);
    region.permissions |= GUEST_WRITE;
    accesses = 0;
    CHECK_EQ(receive(0, sizeof(buffer)), 0);
    CHECK(accesses >= 3);
    CHECK_EQ(buffer.header.id, 42);
    CHECK_EQ(buffer.body, 0x1234);
    CHECK_EQ(buffer.trailer_size, 8);
    CHECK_EQ(receive(0, sizeof(buffer)), 0x10004003); // empty port
    kernel_darwin_reset(kernel_darwin_state(&process), &host, 0);
    kernel_current = NULL;
    kernel_task_release(&task);
    kernel_darwin_detach(&process);
    kernel_rwlock_destroy(&process.locks.mm);
    kernel_rwlock_destroy(&process.locks.files);
    kernel_mutex_destroy(&process.locks.signals);
    return check_result();
}
