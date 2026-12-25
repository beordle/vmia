// An imported task policy reference belongs to one live child image.
#include "check.h"
#include "core/instance/darwin_ptable.h"
#include <stdlib.h>

int main(void) {
    KernelProcessTable table;
    struct { KernelPidTable table; KernelDarwinProcessArea darwin; } *memory = calloc(1, sizeof(*memory));
    KernelPidTable *records = &memory->table;
    if (!memory) return 1;
    kernel_ptable_format(records);
    kernel_ptable_darwin_format(records, &memory->darwin);
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, 17, 500, 500, "/init"), 1);
    CHECK_EQ(kernel_ptable_add_process(&table, 2, 1, 17, 501, 0, NULL), 2);
    CHECK_EQ(kernel_ptable_add_process(&table, 3, 1, 17, 502, 0, NULL), 3);
    KernelPidRecord child;
    KernelDarwinRecord state;
    CHECK_EQ(kernel_ptable_darwin_get(&table, 2, &child, &state), 0);
    uint64_t identity = child.identity;
    uint32_t version = kernel_darwin_process_version(&child, &state);
    KernelDarwinTaskPolicy policy = {.role = 2};
    CHECK_EQ(kernel_ptable_darwin_task_policy(&table, 1, 2, identity, version, 0, 1, &policy), 0);
    policy.role = 1;
    CHECK(kernel_ptable_darwin_task_policy(&table, 3, 2, identity, version, 0, 1, &policy) < 0);
    CHECK(kernel_ptable_darwin_task_policy(&table, 1, 2, identity + 1, version, 0, 1, &policy) < 0);
    CHECK_EQ(kernel_ptable_darwin_task_policy(&table, 2, 0, 0, 0, 0, 0, &policy), 0);
    CHECK_EQ(policy.role, 2);
    kernel_ptable_finish_darwin_exec(&table, 2, 0, NULL, 0, NULL, 0, NULL, NULL, NULL, 0, 0);
    CHECK(kernel_ptable_darwin_task_policy(&table, 1, 2, identity, version, 0, 1, &policy) < 0);
    CHECK_EQ(kernel_ptable_darwin_task_policy(&table, 2, 0, 0, 0, 0, 0, &policy), 0);
    CHECK_EQ(policy.role, 0);
    CHECK_EQ(kernel_ptable_darwin_get(&table, 2, &child, &state), 0);
    version = kernel_darwin_process_version(&child, &state);
    kernel_ptable_begin_exit(&table, 2);
    CHECK(kernel_ptable_darwin_task_policy(&table, 1, 2, identity, version, 0, 1, &policy) < 0);
    free(memory);
    return check_result();
}
