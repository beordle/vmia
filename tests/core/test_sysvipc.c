// System V IPC (core/ipc/sysvipc.c): the buddy allocator of the semaphore and SEM_UNDO pools, the
// ids, and the calls on the records of a process without an instance (its own), as Linux answers
// them.

#include "check.h"

#include "core/linux_errno.h"
#include "core/guest.h"
#include "core/ipc/sysvipc.h"

#include <stdlib.h>
#include <string.h>

static KernelSysvBuddy buddy;
static KernelSysvBuddyUnit units[64];

static void test_buddy(void) {
    kernel_sysv_buddy_format(&buddy, units, 64);
    int64_t a = kernel_sysv_buddy_alloc(&buddy, units, 3);  // a block of 4
    int64_t b = kernel_sysv_buddy_alloc(&buddy, units, 1);
    int64_t c = kernel_sysv_buddy_alloc(&buddy, units, 32);
    CHECK(a >= 0 && b >= 0 && c >= 0);
    CHECK_EQ(c % 32, 0);
    CHECK(b < a || b >= a + 4); // apart
    CHECK(c + 32 <= a || c >= a + 4);
    CHECK_EQ(kernel_sysv_buddy_alloc(&buddy, units, 32), -1); // the other half has the small ones
    CHECK_EQ(kernel_sysv_buddy_alloc(&buddy, units, 65), -1);
    CHECK_EQ(kernel_sysv_buddy_alloc(&buddy, units, 0), -1);
    kernel_sysv_buddy_free(&buddy, units, (uint32_t)a, 3);
    kernel_sysv_buddy_free(&buddy, units, (uint32_t)b, 1);
    kernel_sysv_buddy_free(&buddy, units, (uint32_t)c, 32);
    // Everything merged back: the whole range again, once.
    CHECK_EQ(kernel_sysv_buddy_alloc(&buddy, units, 64), 0);
    CHECK_EQ(kernel_sysv_buddy_alloc(&buddy, units, 1), -1);
}

static void test_ids(void) {
    CHECK_EQ(kernel_sysv_id(0, 0), 0);
    CHECK_EQ(kernel_sysv_id(5, 1), 32768 + 5); // Linux's ipc_buildid
    CHECK_EQ(kernel_sysv_id(31999, 3), 3 * 32768 + 31999);
    static KernelSysvArea area;
    CHECK_EQ(kernel_sysv_check(&area), -LINUX_EINVAL);
    kernel_sysv_format(&area);
    CHECK_EQ(kernel_sysv_check(&area), 0);
}

// Guest memory that is this buffer, as the calls copy in and out of it.
static unsigned char buffer[8192] __attribute__((aligned(4096)));
static GuestRegion region;
static GuestMemory memory;

static int64_t call(unsigned operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) {
    return kernel_sysv_call(NULL, &memory, NULL, operation, (const uint64_t[5]){a, b, c, d, e});
}

static void test_calls(void) {
    region = (GuestRegion){.start = {(uint64_t)(uintptr_t)buffer}, .size = sizeof(buffer),
                           .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    uint64_t at = (uint64_t)(uintptr_t)buffer;
    enum { IPC_CREAT = 01000, IPC_EXCL = 02000, IPC_NOWAIT = 04000, IPC_RMID = 0, IPC_STAT = 2, GETVAL = 12,
           SETVAL = 16, MSG_EXCEPT = 020000 };

    // Queues: by key, a message of each type, the lowest type up to 2 first, then the rest.
    int64_t queue = call(KERNEL_SYSV_MSGGET, 1234, IPC_CREAT | 0600, 0, 0, 0);
    CHECK(queue >= 0);
    CHECK_EQ(call(KERNEL_SYSV_MSGGET, 1234, 0, 0, 0, 0), queue);
    CHECK_EQ(call(KERNEL_SYSV_MSGGET, 1234, IPC_CREAT | IPC_EXCL | 0600, 0, 0, 0), -LINUX_EEXIST);
    CHECK_EQ(call(KERNEL_SYSV_MSGGET, 4321, 0, 0, 0, 0), -LINUX_ENOENT);
    for (int64_t type = 3; type >= 1; --type) {
        memcpy(buffer, &type, sizeof(type));
        memcpy(buffer + 8, "abc", 3);
        CHECK_EQ(call(KERNEL_SYSV_MSGSND, (uint64_t)queue, at, 3, 0, 0), 0);
    }
    CHECK_EQ(call(KERNEL_SYSV_MSGRCV, (uint64_t)queue, at, 8, (uint64_t)-2, IPC_NOWAIT), 3);
    int64_t type;
    memcpy(&type, buffer, sizeof(type));
    CHECK_EQ(type, 1);
    CHECK_EQ(call(KERNEL_SYSV_MSGRCV, (uint64_t)queue, at, 2, 0, IPC_NOWAIT), -LINUX_E2BIG);
    CHECK_EQ(call(KERNEL_SYSV_MSGRCV, (uint64_t)queue, at, 8, 3, IPC_NOWAIT | MSG_EXCEPT), 3);
    memcpy(&type, buffer, sizeof(type));
    CHECK_EQ(type, 2);
    CHECK_EQ(call(KERNEL_SYSV_MSGRCV, (uint64_t)queue, at, 8, 7, IPC_NOWAIT), -LINUX_ENOMSG);
    CHECK_EQ(call(KERNEL_SYSV_MSGCTL, (uint64_t)queue, IPC_STAT, at, 0, 0), 0);
    LinuxMsqidDs ds;
    memcpy(&ds, buffer, sizeof(ds));
    CHECK_EQ(ds.msg_qnum, 1);
    CHECK_EQ(ds.msg_cbytes, 3);
    CHECK_EQ(call(KERNEL_SYSV_MSGCTL, (uint64_t)queue, IPC_RMID, 0, 0, 0), 0);
    CHECK_EQ(call(KERNEL_SYSV_MSGSND, (uint64_t)queue, at, 3, 0, 0), -LINUX_EINVAL);

    // Semaphores: as one or not at all, EFBIG past the set, ERANGE past SEMVMX.
    int64_t set = call(KERNEL_SYSV_SEMGET, 0, 2, IPC_CREAT | 0600, 0, 0);
    CHECK(set >= 0);
    CHECK_EQ(call(KERNEL_SYSV_SEMGET, 0, KERNEL_SYSV_SEMMSL + 1, IPC_CREAT, 0, 0), -LINUX_EINVAL);
    int16_t ops[6] = {0, 1, 0, 1, -1, IPC_NOWAIT}; // sem 0 up; sem 1 down, which cannot be done
    memcpy(buffer, ops, sizeof(ops));
    CHECK_EQ(call(KERNEL_SYSV_SEMOP, (uint64_t)set, at, 2, 0, 0), -LINUX_EAGAIN);
    CHECK_EQ(call(KERNEL_SYSV_SEMCTL, (uint64_t)set, 0, GETVAL, 0, 0), 0); // not half done
    CHECK_EQ(call(KERNEL_SYSV_SEMOP, (uint64_t)set, at, 1, 0, 0), 0);
    CHECK_EQ(call(KERNEL_SYSV_SEMCTL, (uint64_t)set, 0, GETVAL, 0, 0), 1);
    int16_t far[3] = {2, 1, 0};
    memcpy(buffer, far, sizeof(far));
    CHECK_EQ(call(KERNEL_SYSV_SEMOP, (uint64_t)set, at, 1, 0, 0), -LINUX_EFBIG);
    CHECK_EQ(call(KERNEL_SYSV_SEMCTL, (uint64_t)set, 1, SETVAL, KERNEL_SYSV_SEMVMX + 1, 0), -LINUX_ERANGE);
    CHECK_EQ(call(KERNEL_SYSV_SEMCTL, (uint64_t)set, 1, SETVAL, KERNEL_SYSV_SEMVMX, 0), 0);
    int16_t over[3] = {1, 1, 0};
    memcpy(buffer, over, sizeof(over));
    CHECK_EQ(call(KERNEL_SYSV_SEMOP, (uint64_t)set, at, 1, 0, 0), -LINUX_ERANGE);
    CHECK_EQ(call(KERNEL_SYSV_SEMCTL, (uint64_t)set, 0, IPC_RMID, 0, 0), 0);
    CHECK_EQ(call(KERNEL_SYSV_SEMCTL, (uint64_t)set, 0, GETVAL, 0, 0), -LINUX_EINVAL);

    // Shared memory is the instance's tmpfs's: a process without one has none.
    CHECK_EQ(call(KERNEL_SYSV_SHMGET, 0, 4096, IPC_CREAT | 0600, 0, 0), -LINUX_ENOSYS);
}

int main(void) {
    test_buddy();
    test_ids();
    test_calls();
    return check_result();
}
