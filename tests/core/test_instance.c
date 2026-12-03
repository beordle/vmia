// The instance in memory its processes map (core/instance.h, core/instance_local.c): its process
// table (tests/core/test_process_table.c has the table's own rules) and the Unix domain socket
// names.

#include "check.h"
#include "errno_map.h"
#include "instance.h"

static KernelInstanceShared shared;

// The instance's table is the memory it was given, formatted for a new instance, adopted as it is
// for a fork child, refused when it is not a table.
static void check_table(void) {
    KernelLocalInstance first, child;
    CHECK_EQ(kernel_local_instance_init(&first, &shared, 1, NULL, NULL), 0);
    KernelProcessTable *table = first.instance.processes;
    CHECK(table == &first.processes);
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 100, 100, "init"), 1);
    CHECK_EQ(kernel_ptable_add_process(table, 0, 1, 17, 101, 101, NULL), 2);
    CHECK_EQ(kernel_local_instance_init(&child, &shared, 0, NULL, NULL), 0);
    CHECK_EQ(kernel_ptable_parent(child.instance.processes, 2), 1);
    kernel_local_instance_destroy(&child);
    kernel_local_instance_destroy(&first);
    shared.processes.magic = 0;
    CHECK_EQ(kernel_local_instance_init(&child, &shared, 0, NULL, NULL), -LINUX_EINVAL);
}

static void check_local_names(void) {
    KernelLocalInstance local;
    CHECK_EQ(kernel_local_instance_init(&local, &shared, 1, NULL, NULL), 0);
    Instance *instance = &local.instance;
    uintptr_t first = 11, second = 22, found = 0;
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "/tmp/sock", &found), -LINUX_ECONNREFUSED);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_BIND, "/tmp/sock", &first), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_BIND, "/tmp/sock", &second), -LINUX_EADDRINUSE);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_BIND, "@abstract", &second), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "/tmp/sock", &found), 0);
    CHECK_EQ(found, 11);
    // Only the socket that holds a name frees it.
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_UNBIND, "/tmp/sock", &second), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "/tmp/sock", &found), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_UNBIND, "/tmp/sock", &first), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "/tmp/sock", &found), -LINUX_ECONNREFUSED);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "@abstract", &found), 0);
    CHECK_EQ(found, 22);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_BIND, "", &first), -LINUX_EINVAL);
    kernel_local_instance_destroy(&local); // frees "@abstract"
}

// The loopback network's table is in the shared state too: a fork child's instance sees the names
// its parent bound.
static void check_loopback(void) {
    KernelLocalInstance first, child;
    CHECK_EQ(kernel_local_instance_init(&first, &shared, 1, NULL, NULL), 0);
    const uint8_t loopback[4] = {127, 0, 0, 1};
    KernelLoopbackName name = {.protocol = KERNEL_LOOPBACK_TCP, .guest = {kernel_net_ipv4(loopback), 80}}, other;
    CHECK_EQ(first.instance.loopback(&first.instance, KERNEL_LOOPBACK_BIND, &name, &other), 0);
    CHECK_EQ(kernel_local_instance_init(&child, &shared, 0, NULL, NULL), 0);
    KernelLoopbackName again = {.protocol = KERNEL_LOOPBACK_TCP, .guest = name.guest};
    CHECK_EQ(child.instance.loopback(&child.instance, KERNEL_LOOPBACK_BIND, &again, &other), -LINUX_EADDRINUSE);
    CHECK_EQ(other.id, name.id);
    CHECK_EQ(atomic_load(&shared.loopback_lock), 0);
    kernel_local_instance_destroy(&child);
    kernel_local_instance_destroy(&first);
}

int main(void) {
    check_table();
    check_loopback();
    check_local_names();
    return check_result();
}
