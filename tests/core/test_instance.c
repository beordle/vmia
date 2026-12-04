// The instance in memory its processes map (core/instance/instance.h, core/instance/instance_local.c): its process
// table (tests/core/test_process_table.c has the table's own rules), its loopback network, the
// fake-ip table across processes, and its AF_UNIX sockets.

#include "check.h"
#include "errno_map.h"
#include "core/instance/instance.h"

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static KernelInstanceShared shared;

// A new instance over `shared`, zeroed first as the host gives fresh memory (core/instance/instance.h,
// "Zeroed is empty").
static int new_instance(KernelLocalInstance *local) {
    memset(&shared, 0, sizeof(shared));
    return kernel_local_instance_init(local, &shared, 1, NULL, NULL, NULL);
}

// The instance's table is the memory it was given, formatted for a new instance, adopted as it is
// for a fork child, refused when it is not a table.
static void check_table(void) {
    KernelLocalInstance first, child;
    CHECK_EQ(new_instance(&first), 0);
    KernelProcessTable *table = first.instance.processes;
    CHECK(table == &first.processes);
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 100, 100, "init"), 1);
    CHECK_EQ(kernel_ptable_add_process(table, 0, 1, 17, 101, 101, NULL), 2);
    CHECK_EQ(kernel_local_instance_init(&child, &shared, 0, NULL, NULL, NULL), 0);
    CHECK_EQ(kernel_ptable_parent(child.instance.processes, 2), 1);
    kernel_local_instance_destroy(&child);
    kernel_local_instance_destroy(&first);
    shared.processes.magic = 0;
    CHECK_EQ(kernel_local_instance_init(&child, &shared, 0, NULL, NULL, NULL), -LINUX_EINVAL);
}

// The AF_UNIX sockets are in the shared state: a fork child's view finds what its parent made, and a
// dead process's sockets close (core/net/unix.h; tests/core/test_unix.c has their rules).
static void check_unix_sockets(void) {
    KernelLocalInstance first, child;
    CHECK_EQ(new_instance(&first), 0);
    KernelProcessTable *table = first.instance.processes;
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 100, 100, "init"), 1);
    first.processes.self = 1;
    KernelUnixCredentials credentials = {1, 0, 0};
    uint32_t pair[2];
    CHECK_EQ(kernel_unix_pair(first.instance.unix_sockets, KERNEL_UNIX_STREAM, &credentials, pair), 0);
    CHECK_EQ(kernel_local_instance_init(&child, &shared, 0, NULL, NULL, NULL), 0);
    CHECK_EQ(kernel_unix_count(child.instance.unix_sockets), 2);
    CHECK(kernel_unix_held(child.instance.unix_sockets, pair[0], 1));
    kernel_ptable_set_host(table, 1, 100, 0);
    kernel_instance_process_gone(&child.instance, 100, 0, 0, 0);
    CHECK_EQ(kernel_unix_count(child.instance.unix_sockets), 0);
    kernel_local_instance_destroy(&child);
    kernel_local_instance_destroy(&first);
}

// The loopback network's table is in the shared state too: a fork child's instance sees the names
// its parent bound.
static void check_loopback(void) {
    KernelLocalInstance first, child;
    CHECK_EQ(new_instance(&first), 0);
    const uint8_t loopback[4] = {127, 0, 0, 1};
    KernelLoopbackName name = {.protocol = KERNEL_LOOPBACK_TCP, .guest = {kernel_net_ipv4(loopback), 80}}, other;
    CHECK_EQ(first.instance.loopback(&first.instance, KERNEL_LOOPBACK_BIND, &name, &other), 0);
    CHECK_EQ(kernel_local_instance_init(&child, &shared, 0, NULL, NULL, NULL), 0);
    KernelLoopbackName again = {.protocol = KERNEL_LOOPBACK_TCP, .guest = name.guest};
    CHECK_EQ(child.instance.loopback(&child.instance, KERNEL_LOOPBACK_BIND, &again, &other), -LINUX_EADDRINUSE);
    CHECK_EQ(other.id, name.id);
    CHECK_EQ(atomic_load(&shared.loopback_lock), 0);
    kernel_local_instance_destroy(&child);
    kernel_local_instance_destroy(&first);
}

// The fake-ip table is in the shared state as well (Instance.dns_map): a name one process gives an
// address maps back in another, which is a host process of its own, and the processes agree on
// every name they give out at once.
static void check_dns_map(void) {
    KernelInstanceShared *memory =
        mmap(NULL, sizeof(*memory), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(memory != MAP_FAILED);
    if (memory == MAP_FAILED) return;
    KernelLocalInstance first;
    CHECK_EQ(kernel_local_instance_init(&first, memory, 1, NULL, NULL, NULL), 0);
    const KernelDnsMapAccess *map = first.instance.dns_map;
    CHECK(map != NULL);
    const uint8_t base[4] = {198, 18, 0, 0};
    KernelDnsMapping pools = {.pools = {{.base = kernel_net_ipv4(base), .prefix = 15, .configured = 1}}};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_CONFIGURE, &pools), 0);
    KernelDnsMapping parent = {.name = "parent.test"};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_ALLOCATE, &parent), 0);

    enum { CHILDREN = 4, NAMES = 200 };
    pid_t children[CHILDREN];
    for (int c = 0; c < CHILDREN; ++c) {
        if ((children[c] = fork())) continue;
        // A child: its own instance on the same memory, as a forked worker has.
        KernelLocalInstance child;
        int failed = kernel_local_instance_init(&child, memory, 0, NULL, NULL, NULL) != 0;
        const KernelDnsMapAccess *shared = child.instance.dns_map;
        KernelDnsMapping found = {.address = parent.address};
        failed |= shared->apply(shared, KERNEL_DNS_MAP_FIND, &found) || strcmp(found.name, "parent.test");
        failed |= shared->apply(shared, KERNEL_DNS_MAP_CONFIGURE, &pools) != 0;
        // Every child gives out the same names: each gets one address, whoever asks first.
        for (int n = 0; n < NAMES; ++n) {
            KernelDnsMapping mapping = {0};
            snprintf(mapping.name, sizeof(mapping.name), "name%d.test", n);
            failed |= shared->apply(shared, KERNEL_DNS_MAP_ALLOCATE, &mapping) != 0;
        }
        _exit(failed);
    }
    for (int c = 0; c < CHILDREN; ++c) {
        int status = -1;
        CHECK(children[c] > 0 && waitpid(children[c], &status, 0) == children[c]);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    // One address for each name, and each maps back to it here.
    KernelDnsMapping each = {0};
    int count = 0;
    while (!map->apply(map, KERNEL_DNS_MAP_NEXT, &each)) {
        ++count;
        KernelDnsMapping found = {.address = each.address};
        CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_FIND, &found), 0);
        CHECK(!strcmp(found.name, each.name));
    }
    CHECK_EQ(count, 1 + NAMES);
    CHECK_EQ(atomic_load(&memory->dns_lock), 0);
    kernel_local_instance_destroy(&first);
    munmap(memory, sizeof(*memory));
}

int main(void) {
    check_table();
    check_loopback();
    check_unix_sockets();
    check_dns_map();
    return check_result();
}
