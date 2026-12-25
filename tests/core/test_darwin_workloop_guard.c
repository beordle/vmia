// Workloop changes can race address space edits by other threads, even under the ABI lock.
#include "check.h"
#include "personality/darwin/workqueue.h"
#include "personality/darwin/state.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"
#include <string.h>

static _Alignas(16) uint64_t stack[1024];
static unsigned accesses;

static int on_access(void *context, uint64_t start, size_t size) {
    (void)context;
    CHECK(kernel_current->locks_held & (KERNEL_HELD_MM_READ | KERNEL_HELD_MM_WRITE));
    if (start == (uintptr_t)&stack[0] && size == sizeof(uint64_t)) accesses |= 1;
    else if (start == (uintptr_t)&stack[2] && size == sizeof(DarwinKevent)) accesses |= 2;
    else if (size == sizeof(DarwinKevent)) accesses |= 4;
    else if (size == sizeof(uint64_t)) accesses |= 8;
    return 0;
}

static void no_wait(void) { CHECK(0); }
static const DarwinHost host = {.unlock_before_wait = no_wait, .lock_after_wait = no_wait};

static int fail_start(KernelTask *parent, const DarwinThreadStart *start, const DarwinAbiThread *thread) {
    CHECK_EQ(parent->locks_held, 0);
    CHECK_EQ(start->tls, (uintptr_t)&stack[64]);
    CHECK_EQ(stack[65], thread->self_port);
    return -11;
}

static void check_setup(KernelTask *task) {
    enum { BSDTHREAD_CREATE = 360, BSDTHREAD_REGISTER = 366, WORKQ_KERNRETURN = 368,
           SETUP_DISPATCH = 0x400, CUSTOM = 0x01000000 };
    const DarwinHost spawning = {.thread_start = fail_start};
    const uint64_t base = (uintptr_t)stack;
    DarwinPthreadRegistration registration = {.version = sizeof(registration), .mach_thread_self_offset = 8};
    memcpy(stack, &registration, sizeof(registration));
    const uint64_t reg[8] = {base, base + 4, 256, base, sizeof(registration)};
    CHECK(kernel_darwin_workqueue(task, &spawning, BSDTHREAD_REGISTER, reg, NULL) > 0);
    CHECK_EQ(task->locks_held, 0);
    DarwinWorkqueueConfig config = {.version = 2};
    memcpy(stack, &config, sizeof(config));
    const uint64_t setup[8] = {SETUP_DISPATCH, base, sizeof(config)};
    CHECK_EQ(kernel_darwin_workqueue(task, &spawning, WORKQ_KERNRETURN, setup, NULL), 0);
    CHECK_EQ(task->locks_held, 0);
    const uint64_t create[8] = {base, 0, (uintptr_t)&stack[64], (uintptr_t)&stack[64], CUSTOM};
    stack[65] = 0xabcd;
    CHECK_EQ(kernel_darwin_workqueue(task, &spawning, BSDTHREAD_CREATE, create, NULL), -11);
    CHECK_EQ(task->locks_held, 0);
    CHECK_EQ(stack[65], 0xabcd);
}

static void check_return(uint64_t guard, uint64_t expected, int error, unsigned seen) {
    enum { WORKQ_KERNRETURN = 368, WORKLOOP_RETURN = 0x100 };
    const uint64_t loop = (uintptr_t)stack;
    DarwinKevent change = {.ident = loop, .filter = -17, .flags = 7, .fflags = 1,
                           .ext = {0, guard, 1, expected}};
    memcpy(&stack[2], &change, sizeof(change));
    const uint64_t args[8] = {WORKLOOP_RETURN, (uintptr_t)&stack[2], 1};
    KernelTask *task = kernel_current;
    kernel_darwin_thread(task)->workloop = loop;
    kernel_darwin_state(task->process)->workqueue.pending[0][4] = 1;
    DarwinThreadStart start = {0};
    accesses = 0;
    CHECK_EQ(kernel_darwin_syscall(task, &host, WORKQ_KERNRETURN, args, NULL, NULL, &start).value, 0);
    CHECK_EQ(task->locks_held, 0);
    CHECK(!kernel_darwin_thread(task)->abi_lock_held);
    CHECK_EQ(accesses, seen);
    CHECK_EQ(start.pc, 0x1000);
    CHECK_EQ(start.registers[5], error ? 1 : 0);
    if (error && start.registers[3]) {
        DarwinKevent receipt;
        memcpy(&receipt, (void *)(uintptr_t)start.registers[3], sizeof(receipt));
        CHECK_EQ(receipt.flags, 0x4007);
        CHECK_EQ(receipt.data, error);
        CHECK_EQ(kernel_darwin_thread(task)->receipt_error, error);
        CHECK_EQ(kernel_darwin_thread(task)->receipt_filter, -17);
        if (error == 70) CHECK_EQ(receipt.ext[3], stack[0]);
    }
}

int main(void) {
    static KernelProcess process;
    static KernelTask task;
    const uint64_t base = (uintptr_t)stack;
    const GuestSwapOps swap = {.ready = on_access};
    GuestRegion regions[] = {
        {.start = {base}, .size = sizeof(stack), .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC},
        {.start = {base + sizeof(stack)}, .size = 4096, .permissions = 0},
    };
    GuestMemory memory = {.regions = regions, .region_count = 1, .page_size = 4096, .swap = &swap};
    process.memory = &memory;
    kernel_locks_init(&process.locks);
    process.tasks = &task;
    task.process = &process;
    CHECK(!kernel_darwin_attach(&process) && !kernel_darwin_thread_attach(&task, NULL));
    kernel_darwin_thread(&task)->stack_bottom = base;
    kernel_darwin_thread(&task)->pthread = base + sizeof(stack);
    kernel_current = &task;
    check_setup(&task);
    kernel_darwin_state(&process)->workqueue.workqueue_entry = 0x1000;
    stack[0] = 0x101;
    check_return(base, 1, 0, 3);
    check_return(base, 0, 70, 15); // Darwin ESTALE returns the observed guard.
    check_return(base + sizeof(stack), 1, 14, 14); // Genuine EFAULT still reaches the guest.
    CHECK(kernel_darwin_thread(&task)->receipt_guard.failed);
    CHECK_EQ(kernel_darwin_thread(&task)->receipt_guard.readable, 0);
    CHECK(!kernel_darwin_thread(&task)->receipt_guard.mapped);
    check_return(base + sizeof(stack) - 4, 1, 14, 14);
    CHECK_EQ(kernel_darwin_thread(&task)->receipt_guard.readable, 4);
    CHECK(!kernel_darwin_thread(&task)->receipt_guard.mapped);
    memory.region_count = 2;
    check_return(base + sizeof(stack) - 4, 1, 14, 14);
    CHECK_EQ(kernel_darwin_thread(&task)->receipt_guard.readable, 4);
    CHECK(kernel_darwin_thread(&task)->receipt_guard.mapped);
    check_return(base, 0, 70, 15);
    CHECK(!kernel_darwin_thread(&task)->receipt_guard.failed);
    kernel_darwin_reset(kernel_darwin_state(&process), &host, 0);
    kernel_current = NULL;
    kernel_task_release(&task);
    kernel_darwin_detach(&process);
    kernel_rwlock_destroy(&process.locks.mm);
    kernel_rwlock_destroy(&process.locks.files);
    kernel_mutex_destroy(&process.locks.signals);
    return check_result();
}
