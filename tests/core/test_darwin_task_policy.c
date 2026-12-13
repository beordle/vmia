// An imported task policy reference belongs to one live child image.
#include "check.h"
#include "core/instance/process_table.h"
#include <stdlib.h>

int main(void) {
    KernelProcessTable table;
    KernelPidTable *records = calloc(1, sizeof(*records));
    if (!records) return 1;
    kernel_ptable_format(records);
    kernel_ptable_attach(&table, records, NULL, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, 17, 500, 500, "/init"), 1);
    CHECK_EQ(kernel_ptable_add_process(&table, 2, 1, 17, 501, 0, NULL), 2);
    CHECK_EQ(kernel_ptable_add_process(&table, 3, 1, 17, 502, 0, NULL), 3);
    KernelPidRecord child;
    CHECK_EQ(kernel_ptable_get(&table, 2, &child), 0);
    uint64_t identity = child.identity;
    uint32_t version = kernel_darwin_process_version(&child);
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
    CHECK_EQ(kernel_ptable_get(&table, 2, &child), 0);
    version = kernel_darwin_process_version(&child);
    kernel_ptable_begin_exit(&table, 2);
    CHECK(kernel_ptable_darwin_task_policy(&table, 1, 2, identity, version, 0, 1, &policy) < 0);
    free(records);
    return check_result();
}
