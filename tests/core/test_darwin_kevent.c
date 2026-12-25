// Observe the guest-memory transaction itself, independent of thread timing.
#include "check.h"
#include "core/fd/fd_events.h"
#include "core/linux_errno.h"
#include "personality/darwin/state.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

typedef struct {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata, ext[2];
} Event;

enum { ADD = 1, CLEAR = 0x20, RECEIPT = 0x40, ERROR_FLAG = 0x4000, TRIGGER = 0x01000000 };
static struct {
    Event change, result;
    int64_t timeout[2];
} buffers;
static GuestFdEvent registered;
static int waits, revoke_output;
static unsigned touched;

static int on_access(void *context, uint64_t start, size_t size) {
    (void)context;
    (void)size;
    CHECK_EQ(kernel_current->locks_held, KERNEL_HELD_MM_READ);
    CHECK(!kernel_darwin_thread(kernel_current)->abi_lock_held);
    if (start == (uintptr_t)&buffers.change) touched |= 1;
    if (start == (uintptr_t)&buffers.result) touched |= 2;
    if (start == (uintptr_t)&buffers.timeout) touched |= 4;
    return 0;
}

static int64_t control(GuestFdTable *files, int queue, int op, int fd, GuestFdEvent event) {
    (void)files;
    (void)queue;
    (void)fd;
    CHECK_EQ(op, GUEST_EVENT_ADD);
    CHECK_EQ(kernel_current->locks_held, 0);
    registered = event;
    return 0;
}

static int64_t wait_ready(GuestFdTable *files, int queue, GuestFdEvent *events, size_t cap, int64_t deadline) {
    (void)files;
    (void)queue;
    (void)deadline;
    CHECK_EQ(kernel_current->locks_held, 0);
    CHECK(!kernel_darwin_thread(kernel_current)->abi_lock_held);
    if (revoke_output && !kernel_current->locks_held) {
        kernel_lock_acquire(kernel_current, KSYS_LOCK_MM_WRITE);
        kernel_current->process->memory->regions[0].permissions = GUEST_READ;
        kernel_lock_release(kernel_current);
    }
    ++waits;
    if (!cap) return 0;
    events[0] = registered;
    return 1;
}

static int64_t submit(int number, const uint64_t args[8]) {
    touched = 0;
    const DarwinHost host = {0};
    GuestSyscallResult result = kernel_darwin_syscall(kernel_current, &host, number, args, NULL, NULL, NULL);
    CHECK_EQ(kernel_current->locks_held, 0);
    return result.value;
}

int main(void) {
    static GuestFdTable table;
    guest_fd_table_init(&table);
    int q = guest_fd_add(&table, (GuestFdResource){.kind = GUEST_FILE_NATIVE}, 0);
    int fd = guest_fd_add(&table, (GuestFdResource){.kind = GUEST_FILE_NATIVE}, 0);
    CHECK(q >= 0 && fd >= 0);
    KernelFiles files = {.table = &table};
    const GuestFdEventOps events = {.control = control, .wait = wait_ready};
    const Host host = {.events = &events};
    const GuestSwapOps swap = {.ready = on_access};
    GuestRegion region = {.start = {(uintptr_t)&buffers}, .size = sizeof(buffers), .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096, .swap = &swap};
    static KernelProcess process;
    static KernelTask task;
    process.host = &host;
    process.files = &files;
    process.memory = &memory;
    kernel_locks_init(&process.locks);
    kernel_current = &task;
    task.process = &process;
    CHECK(!kernel_darwin_attach(&process) && !kernel_darwin_thread_attach(&task, NULL));
    uint64_t args[8] = {q, (uintptr_t)&buffers.change, 1, (uintptr_t)&buffers.result, 1, 0, (uintptr_t)buffers.timeout};
    buffers.change = (Event){.ident = 1, .filter = -10, .flags = ADD | CLEAR | RECEIPT};
    CHECK_EQ(submit(369, args), 1);
    CHECK_EQ(touched, 3);
    CHECK_EQ(buffers.result.flags, ERROR_FLAG);
    CHECK_EQ(buffers.result.data, 0);
    buffers.change.flags = 0;
    buffers.change.fflags = TRIGGER;
    CHECK_EQ(submit(369, args), 1);
    CHECK_EQ(touched, 7);
    CHECK_EQ(buffers.result.filter, -10);
    CHECK_EQ(waits, 0);
    buffers.change = (Event){.ident = fd, .filter = -1, .flags = ADD, .udata = 123};
    args[5] = args[6]; // legacy kevent has no flags argument
    CHECK_EQ(submit(363, args), 1);
    CHECK_EQ(touched, 7);
    CHECK_EQ(waits, 1);
    CHECK_EQ(buffers.result.udata, 123);
    // Revalidate output after the wait, even when it was writable on entry.
    args[5] = 0;
    args[2] = 0;
    revoke_output = 1;
    CHECK_EQ(submit(369, args), -LINUX_EFAULT);
    CHECK_EQ(waits, 2);
    // Neither an invalid change nor a read-only receipt may be accepted.
    args[2] = 1;
    buffers.change.flags |= RECEIPT;
    CHECK_EQ(submit(369, args), -LINUX_EFAULT);
    args[1] = (uintptr_t)&buffers + sizeof(buffers);
    CHECK_EQ(submit(369, args), -LINUX_EFAULT);
    kernel_current = NULL;
    kernel_task_release(&task);
    kernel_darwin_detach(&process);
    guest_fd_table_close_all(&table);
    kernel_rwlock_destroy(&process.locks.mm);
    kernel_rwlock_destroy(&process.locks.files);
    kernel_mutex_destroy(&process.locks.signals);
    return check_result();
}
