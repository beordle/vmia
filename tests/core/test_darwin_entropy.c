// getentropy generates bytes on the host, then copies them to a guest buffer.
// Observe the memory transaction without relying on a racing mprotect.
#include "check.h"
#include "core/linux_errno.h"
#include "personality/darwin/state.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <string.h>

static unsigned char output[256];
static unsigned generated, accesses;

static void provide_entropy(void *data, size_t size) {
    CHECK_EQ(kernel_current->locks_held, 0);
    CHECK(!kernel_darwin_thread(kernel_current)->abi_lock_held);
    ++generated;
    memset(data, 0x5a, size);
}

static int on_access(void *context, uint64_t start, size_t size) {
    (void)context;
    (void)start;
    (void)size;
    CHECK_EQ(kernel_current->locks_held, KERNEL_HELD_MM_READ);
    CHECK(!kernel_darwin_thread(kernel_current)->abi_lock_held);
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

// A process that a fork makes in the same host process has the parent's signal frames in a table of
// its own: the parent may end first.
static void check_forked(KernelProcess *process) {
    static KernelProcess child, other;
    DarwinAbiState *state = kernel_darwin_state(process);
    static const GuestAbi machine = {.page_size = 4096};
    state->linux_abi = &machine;
    state->abi = machine;
    state->abi.page_size = 16384;
    process->abi = &state->abi;
    child.abi = process->abi;
    CHECK_EQ(process->personality->process_forked(&child, process), 0);
    CHECK(kernel_darwin_state(&child) && kernel_darwin_state(&child) != state);
    CHECK(child.abi == &kernel_darwin_state(&child)->abi);
    CHECK_EQ(child.abi->page_size, 16384);
    kernel_darwin_detach(&child);
    CHECK(child.abi == &machine);
    CHECK(!child.personality);
    process->abi = &machine; // it runs a Linux program again: so does the child, which keeps nothing
    other.abi = process->abi;
    CHECK_EQ(process->personality->process_forked(&other, process), 0);
    CHECK(!kernel_darwin_state(&other) && other.abi == &machine);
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
    CHECK(!kernel_darwin_attach(&process) && !kernel_darwin_thread_attach(&task, NULL));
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
    check_forked(&process);
    kernel_current = NULL;
    kernel_task_release(&task);
    kernel_darwin_detach(&process);
    kernel_rwlock_destroy(&process.locks.mm);
    kernel_rwlock_destroy(&process.locks.files);
    kernel_mutex_destroy(&process.locks.signals);
    return check_result();
}
