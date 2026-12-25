#ifndef TESTS_CORE_INSTANCE_H
#define TESTS_CORE_INSTANCE_H

// A process of an instance of the test's own (core/instance/instance.h), as every worker's
// processes are: the instance's memory is the test's (zeroed is empty, as fresh shared memory is),
// it knows the process as `pid` (KernelProcessTable.self), and kernel_current is the process's
// first thread. The table has no host part: nothing in it waits for another process.

#include "check.h"
#include "core/instance/instance.h"
#include "core/task/task.h"

#include <string.h>
#include <sys/mman.h>

// A fresh mapping is zeroed, page-aligned and committed on demand. calloc
// need not provide the cache-line alignment of KernelInstanceShared.
static inline KernelInstanceShared *test_instance_map(void) {
    void *memory = mmap(NULL, sizeof(KernelInstanceShared), PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(memory != MAP_FAILED);
    return memory == MAP_FAILED ? NULL : memory;
}

static inline void test_instance_unmap(KernelInstanceShared *shared) {
    CHECK_EQ(munmap(shared, sizeof(*shared)), 0);
}

typedef struct {
    KernelLocalInstance local;
    KernelProcess process;
    KernelTask task;
} TestInstance;

// In `shared`, zeroed memory of the test's.
static inline void test_instance_start_in(TestInstance *test, KernelInstanceShared *shared, int32_t pid) {
    // kernel_local_instance_init takes the local state zeroed (core/instance/instance.h, "Zeroed is
    // empty"): a TestInstance on the stack is not.
    memset(test, 0, sizeof(*test));
    CHECK_EQ(kernel_local_instance_init(&test->local, shared, 1, NULL, NULL, NULL), 0);
    test->local.processes.self = pid;
    test->process = (KernelProcess){.pid = pid, .instance = &test->local.instance};
    test->task = (KernelTask){.process = &test->process, .tid = pid};
    kernel_current = &test->task;
}

static inline void test_instance_start(TestInstance *test, int32_t pid) {
    static KernelInstanceShared shared; // one instance per test program
    test_instance_start_in(test, &shared, pid);
}

#endif
