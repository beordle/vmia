// Kernel RPCs a Darwin guest sends to its own task and thread ports: the exception ports, thread
// policies, thread suspension and the regions of its map. Also the extended access modes, which are a
// BSD call.
#include "abi/darwin/wire.h"
#include "check.h"
#include "core/linux_errno.h"
#include "personality/darwin/state.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <string.h>

enum { EXCEPTION_PORTS_REPLY = 24 + 4 + 32 * 12 + 8 + 4 + 8 };

static union {
    unsigned char bytes[1024];
    uint32_t words[256];
    DarwinMachHeader header;
    DarwinMachStatusReply status;
} message;
static uint32_t reply_port;
static void wait_hook(void) {}
static const DarwinHost host = {.unlock_before_wait = wait_hook, .lock_after_wait = wait_hook};

// Sends the message's `body` bytes after its header to `port` and waits for the answer in place.
static int64_t rpc(uint32_t port, uint32_t id, size_t body) {
    uint64_t sent = sizeof(DarwinMachHeader) + body;
    uint64_t args[8] = {(uintptr_t)&message, 3 /* send and receive */, sent << 32 | 0x1513,
                        (uint64_t)reply_port << 32 | port, (uint64_t)id << 32,
                        (uint64_t)reply_port << 32, sizeof(message)};
    int64_t rc = kernel_darwin_syscall(kernel_current, &host, -47, args, NULL, NULL, NULL).value;
    CHECK_EQ(kernel_current->locks_held, 0);
    CHECK(!kernel_darwin_thread(kernel_current)->abi_lock_held);
    return rc;
}

static void clear(void) { memset(&message, 0, sizeof(message)); }

static void check_exception_ports(uint32_t port, uint32_t id) {
    clear();
    CHECK_EQ(rpc(port, id, 8), 0); // set
    CHECK_EQ(message.header.id, id + 100);
    CHECK_EQ(message.status.result, 0);
    for (uint32_t get = id + 1; get <= id + 2; ++get) { // get, swap
        clear();
        CHECK_EQ(rpc(port, get, 12), 0);
        CHECK_EQ(message.header.id, get + 100);
        CHECK_EQ(message.header.size, EXCEPTION_PORTS_REPLY - 8);
        CHECK_EQ(message.words[6], 32); // descriptors, none of them a handler
        CHECK_EQ(message.words[7], 0);
        CHECK(rpc(port, get, 8) != 0); // no exception mask in the request
    }
}

static void check_thread_policy(void) {
    clear();
    message.words[8] = 3; // THREAD_PRECEDENCE_POLICY
    message.words[9] = 1;
    CHECK_EQ(rpc(DARWIN_THREAD_SELF, 3617, 20), 0);
    CHECK_EQ(message.header.id, 3717);
    CHECK_EQ(message.status.result, 0);
    clear();
    message.words[8] = 1; // THREAD_EXTENDED_POLICY
    message.words[9] = 1;
    CHECK_EQ(rpc(DARWIN_THREAD_SELF, 3618, 20), 0);
    CHECK_EQ(message.header.id, 3718);
    CHECK_EQ(message.status.result, 0);
    CHECK_EQ(message.words[9], 1);  // count
    CHECK_EQ(message.words[10], 1); // timeshare
    clear();
    message.words[8] = 99;
    message.words[9] = 1;
    CHECK_EQ(rpc(DARWIN_THREAD_SELF, 3617, 20), 0);
    CHECK_EQ(message.status.result, DARWIN_KERN_INVALID_ARGUMENT);
}

static void check_thread_suspend(KernelTask *task) {
    clear();
    CHECK_EQ(rpc(DARWIN_THREAD_SELF, 3606, 0), 0); // nothing suspended it
    CHECK_EQ(message.header.id, 3706);
    CHECK_EQ(message.status.result, DARWIN_KERN_FAILURE);
    // A freeze does not wait for the resume: the call starts again after the thaw.
    atomic_store(&task->process->freezing, 1);
    CHECK_EQ(rpc(DARWIN_THREAD_SELF, 3605, 0), -LINUX_ERESTARTNOINTR);
    CHECK_EQ(kernel_darwin_thread(task)->suspend_count, 0);
    CHECK(!kernel_darwin_thread(task)->suspend_blocker);
    atomic_store(&task->process->freezing, 0);
}

// mach_vm_region: the first region at or above `address`.
static uint64_t region_at(uint64_t address) {
    clear();
    memcpy(message.bytes + 32, &address, sizeof(address));
    message.words[10] = 9; // VM_REGION_BASIC_INFO_64
    message.words[11] = 9;
    CHECK_EQ(rpc(DARWIN_TASK_SELF, 4816, 24), 0);
    CHECK_EQ(message.header.id, 4916);
    if (!(message.header.bits & 0x80000000u)) return 0;
    uint64_t start;
    memcpy(&start, message.bytes + 48, sizeof(start));
    return start;
}

static void check_port_get_refs(void) {
    // MACH_PORT_NULL (0) and MACH_PORT_DEAD (UINT32_MAX) return KERN_SUCCESS + refs=0.
    clear();
    message.words[8] = 0; // MACH_PORT_NULL
    message.words[9] = 0; // MACH_PORT_RIGHT_SEND
    CHECK_EQ(rpc(DARWIN_TASK_SELF, 3207, 16), 0);
    CHECK_EQ(message.header.id, 3307);
    CHECK_EQ(message.status.result, 0);
    CHECK_EQ(message.words[9], 0u);

    clear();
    message.words[8] = UINT32_MAX; // MACH_PORT_DEAD
    message.words[9] = 0;          // MACH_PORT_RIGHT_SEND
    CHECK_EQ(rpc(DARWIN_TASK_SELF, 3207, 16), 0);
    CHECK_EQ(message.header.id, 3307);
    CHECK_EQ(message.status.result, 0);
    CHECK_EQ(message.words[9], 0u);

    // Well-known system port DARWIN_TASK_SELF reports positive send refs.
    clear();
    message.words[8] = DARWIN_TASK_SELF;
    message.words[9] = 0; // MACH_PORT_RIGHT_SEND
    CHECK_EQ(rpc(DARWIN_TASK_SELF, 3207, 16), 0);
    CHECK_EQ(message.header.id, 3307);
    CHECK_EQ(message.status.result, 0);
    CHECK(message.words[9] >= 1u);
}

static void check_access_modes(void) {
    // Only the read, write, execute and extended bits are modes.
    const uint64_t args[8] = {(uintptr_t)&message, UINT64_C(1) << 25};
    CHECK_EQ(kernel_darwin_syscall(kernel_current, &host, 33, args, NULL, NULL, NULL).value, -LINUX_EINVAL);
}

int main(void) {
    static KernelProcess process;
    static KernelTask task;
    GuestRegion regions[] = {
        // Below the program's own data on every host.
        {.start = {0x10000}, .size = 4096, .permissions = GUEST_READ | GUEST_PERMANENT},
        {.start = {0x20000}, .size = 4096, .permissions = GUEST_READ},
        {.start = {(uintptr_t)&message}, .size = sizeof(message), .permissions = GUEST_READ | GUEST_WRITE},
    };
    GuestMemory memory = {.regions = regions, .region_count = 3, .page_size = 4096};
    process.memory = &memory;
    process.tasks = &task;
    kernel_locks_init(&process.locks);
    task.process = &process;
    CHECK(!kernel_darwin_attach(&process) && !kernel_darwin_thread_attach(&task, NULL));
    kernel_current = &task;
    uint64_t allocate[8] = {DARWIN_TASK_SELF, 1, (uintptr_t)&message};
    CHECK_EQ(kernel_darwin_syscall(&task, &host, -16, allocate, NULL, NULL, NULL).value, 0);
    reply_port = message.words[0];
    CHECK(reply_port != 0);

    check_exception_ports(DARWIN_TASK_SELF, 3413);
    check_exception_ports(DARWIN_THREAD_SELF, 3613);
    check_thread_policy();
    check_thread_suspend(&task);
    check_port_get_refs();
    CHECK_EQ(region_at(0x10000), 0x20000); // not the kernel's own
    CHECK_EQ(region_at(0x21000), (uintptr_t)&message);
    CHECK_EQ(region_at((uintptr_t)&message), (uintptr_t)&message);
    CHECK_EQ(region_at((uintptr_t)&message + sizeof(message)), 0);
    check_access_modes();

    kernel_darwin_reset(kernel_darwin_state(&process), &host, 0);
    kernel_current = NULL;
    kernel_task_release(&task);
    kernel_darwin_detach(&process);
    kernel_rwlock_destroy(&process.locks.mm);
    kernel_rwlock_destroy(&process.locks.files);
    kernel_mutex_destroy(&process.locks.signals);
    return check_result();
}
