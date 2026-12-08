#ifndef TESTS_CORE_INSTANCE_H
#define TESTS_CORE_INSTANCE_H

// A process of an instance of the test's own (core/instance/instance.h), as every worker's
// processes are: the instance's memory is the test's (zeroed is empty, as fresh shared memory is),
// it knows the process as `pid` (KernelProcessTable.self), and kernel_current is the process's
// first thread. The table has no host part: nothing in it waits for another process.

#include "check.h"
#include "core/instance/instance.h"
#include "core/task/task.h"

typedef struct {
    KernelLocalInstance local;
    KernelProcess process;
    KernelTask task;
} TestInstance;

static inline void test_instance_start(TestInstance *test, int32_t pid) {
    static KernelInstanceShared shared; // one instance per test program
    CHECK_EQ(kernel_local_instance_init(&test->local, &shared, 1, NULL, NULL, NULL), 0);
    test->local.processes.self = pid;
    test->process = (KernelProcess){.pid = pid, .instance = &test->local.instance};
    test->task = (KernelTask){.process = &test->process, .tid = pid};
    kernel_current = &test->task;
}

#endif
