// Check the mapping transaction itself, without depending on the timing of a sibling mprotect.
#include "check.h"
#include "core/linux_errno.h"
#include "personality/darwin/state.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

static uint64_t words[2];
static unsigned touched, transitions;

static int on_access(void *context, uint64_t start, size_t size) {
    (void)context;
    CHECK_EQ(kernel_current->locks_held, KERNEL_HELD_MM_READ);
    CHECK(!kernel_darwin_thread(kernel_current)->abi_lock_held);
    CHECK(size > 0 && size <= 8);
    if (start == (uintptr_t)&words[0]) touched |= 1;
    if (start == (uintptr_t)&words[1]) touched |= 2;
    return 0;
}

static void transition(void) {
    CHECK_EQ(kernel_current->locks_held, 0);
    ++transitions;
}

static const DarwinHost host = {.unlock_before_wait = transition, .lock_after_wait = transition};

static int64_t call(int number, const uint64_t args[8]) {
    touched = 0;
    int64_t result = kernel_darwin_syscall(kernel_current, &host, number, args, NULL, NULL, NULL).value;
    CHECK_EQ(kernel_current->locks_held, 0);
    CHECK(!kernel_darwin_thread(kernel_current)->abi_lock_held);
    return result;
}

int main(void) {
    static KernelProcess process;
    static KernelTask task;
    const GuestSwapOps swap = {.ready = on_access};
    const uint64_t cond = (uintptr_t)&words[0], mutex = (uintptr_t)&words[1];
    GuestRegion region = {.start = {cond}, .size = sizeof(words), .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096, .swap = &swap};
    process.memory = &memory;
    kernel_locks_init(&process.locks);
    task.process = &process;
    CHECK(!kernel_darwin_attach(&process) && !kernel_darwin_thread_attach(&task, NULL));
    kernel_current = &task;

    // A signal already posted must survive an unsuccessful validation.
    uint64_t signal[8] = {cond, 0x100};
    uint64_t wait[8] = {cond, 0x100, 0, mutex, 0x100, 0x80, 0, 1000000};
    uint64_t lock[8] = {mutex, 0x100, 0, 0, 0x80};
    CHECK_EQ(call(304, signal), 0x101);
    CHECK_EQ(touched, 1);
    region.permissions = GUEST_READ;
    CHECK_EQ(call(305, wait), -LINUX_EFAULT);
    CHECK_EQ(call(302, lock), -LINUX_EFAULT);
    region.permissions |= GUEST_WRITE;
    region.size = 8;
    CHECK_EQ(call(305, wait), -LINUX_EFAULT);
    CHECK_EQ(touched, 1);
    region.size = sizeof(words);
    CHECK_EQ(call(305, wait), 0);
    CHECK_EQ(touched, 3);
    CHECK_EQ(call(301, lock), 0x103);
    CHECK_EQ(touched, 2);
    CHECK_EQ(transitions, 0);
    CHECK_EQ(call(302, lock), 0);
    CHECK_EQ(touched, 2);
    CHECK_EQ(call(301, lock), 0x103);

    wait[3] = 0;
    CHECK_EQ(call(305, wait), -LINUX_ETIMEDOUT);
    CHECK_EQ(touched, 1);
    CHECK_EQ(transitions, 2);
    CHECK_EQ(call(303, signal), 0x101);
    CHECK_EQ(touched, 1);
    CHECK_EQ(call(305, wait), 0);
    region.size = 7;
    CHECK_EQ(call(304, signal), -LINUX_EFAULT);
    CHECK_EQ(call(303, signal), -LINUX_EFAULT);
    CHECK_EQ(call(305, wait), -LINUX_EFAULT);
    CHECK_EQ(transitions, 2);
    lock[4] |= 0x10; // An unsupported shared mutex still fails before mapping validation.
    CHECK_EQ(call(301, lock), -LINUX_EOPNOTSUPP);
    CHECK_EQ(call(302, lock), -LINUX_EOPNOTSUPP);

    kernel_darwin_reset(kernel_darwin_state(&process), &host, 0);
    kernel_current = NULL;
    kernel_task_release(&task);
    kernel_darwin_detach(&process);
    kernel_rwlock_destroy(&process.locks.mm);
    kernel_rwlock_destroy(&process.locks.files);
    kernel_mutex_destroy(&process.locks.signals);
    return check_result();
}
