// The instance in memory its processes map (core/instance/instance.h, core/instance/instance_local.c): its process
// table (tests/core/test_process_table.c has the table's own rules), its loopback network, the
// fake-ip table across processes, and its AF_UNIX sockets.

#include "check.h"
#include "linux_errno.h"
#include "core/instance/instance.h"
#include "core/task/clock.h"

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

typedef struct {
    Instance *instance;
    KernelLockRecord parent, child;
    unsigned notices;
} ExitLockCheck;

static void check_locks_at_exit_notice(void *context, const KernelPidNotice *notice) {
    ExitLockCheck *check = context;
    if (!notice->signal) return;
    KernelLockRecord request = check->parent, conflict;
    request.start = check->child.start;
    request.end = check->child.end;
    CHECK_EQ(kernel_instance_file_lock(check->instance, &request, KERNEL_LOCK_TEST, LINUX_F_WRLCK,
                                       &conflict, NULL), 0);
    request = check->parent;
    request.owner = request.pid = 3;
    CHECK_EQ(kernel_instance_file_lock(check->instance, &request, KERNEL_LOCK_TEST, LINUX_F_WRLCK,
                                       &conflict, NULL), -LINUX_EAGAIN);
    CHECK_EQ(conflict.pid, check->parent.pid);
    ++check->notices;
}

static void check_locks_released_before_exit_notice(void) {
    KernelLocalInstance local = {0}; // given zeroed (core/instance/instance.h)
    ExitLockCheck check = {.instance = &local.instance,
                           .parent = {.file = {1, 2}, .start = 0, .end = 1, .kind = KERNEL_LOCK_POSIX, .owner = 1, .pid = 1},
                           .child = {.file = {1, 2}, .start = 8, .end = 9, .kind = KERNEL_LOCK_POSIX, .owner = 2, .pid = 2}};
    const KernelProcessTableHost host = {.notify = check_locks_at_exit_notice};
    memset(&shared, 0, sizeof(shared));
    CHECK_EQ(kernel_local_instance_init(&local, &shared, 1, &host, NULL, &check), 0);
    KernelProcessTable *table = local.instance.processes;
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 100, 100, "parent"), 1);
    CHECK_EQ(kernel_ptable_add_process(table, 0, 1, 17, 101, 101, "child"), 2);
    CHECK_EQ(kernel_instance_file_lock(&local.instance, &check.parent, KERNEL_LOCK_TRY, LINUX_F_WRLCK,
                                       NULL, NULL), 0);
    CHECK_EQ(kernel_instance_file_lock(&local.instance, &check.child, KERNEL_LOCK_TRY, LINUX_F_WRLCK,
                                       NULL, NULL), 0);
    CHECK_EQ(kernel_instance_process_gone(&local.instance, 101, 9, 0, 0), 2);
    CHECK_EQ(check.notices, 1);
    KernelWaitResult result;
    CHECK_EQ(kernel_ptable_wait_once(table, 1, 2, KERNEL_WEXITED, &result, NULL), 2);
    kernel_local_instance_destroy(&local);
}

typedef struct {
    Instance *instance;
    KernelObjectId held;
    unsigned notices;
} ExitObjectCheck;

static void check_objects_at_exit_notice(void *context, const KernelPidNotice *notice) {
    ExitObjectCheck *check = context;
    if (!notice->signal) return;
    CHECK(!kernel_object_held(check->instance->objects, check->held, 2));
    CHECK(!kernel_object_live(check->instance->objects, check->held));
    ++check->notices;
}

// What a dead process held (an open file description: a pipe's last write end) is let go of before
// its parent is told and can wait: the parent may end as soon as its wait returns, and with it the
// reaper thread of its host process that reports the death (tests/linux/inprocess.c, many_children).
static void check_objects_released_before_exit_notice(void) {
    KernelLocalInstance local = {0}; // given zeroed (core/instance/instance.h)
    ExitObjectCheck check = {.instance = &local.instance};
    const KernelProcessTableHost host = {.notify = check_objects_at_exit_notice};
    memset(&shared, 0, sizeof(shared));
    CHECK_EQ(kernel_local_instance_init(&local, &shared, 1, &host, NULL, &check), 0);
    KernelProcessTable *table = local.instance.processes;
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 100, 100, "parent"), 1);
    CHECK_EQ(kernel_ptable_add_process(table, 0, 1, 17, 101, 101, "child"), 2);
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_ANONYMOUS};
    CHECK_EQ(kernel_object_get(local.instance.objects, &key, &check.held), 0);
    CHECK_EQ(kernel_object_hold(local.instance.objects, check.held, 2, 0), 0);
    kernel_object_put(local.instance.objects, check.held); // the parent's: only the child holds it
    CHECK(kernel_object_live(local.instance.objects, check.held));
    CHECK_EQ(kernel_instance_process_gone(&local.instance, 101, 0, 0, 0), 2);
    CHECK_EQ(check.notices, 1);
    KernelWaitResult result;
    CHECK_EQ(kernel_ptable_wait_once(table, 1, 2, KERNEL_WEXITED, &result, NULL), 2);
    kernel_local_instance_destroy(&local);
}

static void check_unix_lock_released_with_unread_right(void) {
    KernelLocalInstance local = {0}; // given zeroed (core/instance/instance.h)
    CHECK_EQ(new_instance(&local), 0);
    KernelUnix *unix_view = local.instance.unix_sockets;
    unix_view->table->self = 1;
    uint32_t target, queue[2], wait;
    const KernelUnixCredentials credentials = {.pid = 1};
    CHECK_EQ(kernel_unix_open(unix_view, KERNEL_UNIX_STREAM, &target), 0);
    CHECK_EQ(kernel_unix_pair(unix_view, KERNEL_UNIX_STREAM, &credentials, queue), 0);

    KernelObjectId description = kernel_unix_description_id(target);
    KernelLockRecord locked = {.file = {0, target}, .end = 0, .pid = -1, .kind = KERNEL_LOCK_OFD,
                               .owner = kernel_lock_description_owner(description),
                               .lock_namespace = KERNEL_LOCK_NAMESPACE_UNIX};
    CHECK_EQ(kernel_instance_file_lock(&local.instance, &locked, KERNEL_LOCK_TRY, LINUX_F_WRLCK, NULL, NULL), 0);

    // A pipe's inode number can numerically match the socket's reference.
    KernelLockRecord pipe_lock = {.file = locked.file, .end = 0, .owner = 1, .pid = 1, .kind = KERNEL_LOCK_POSIX};
    CHECK_EQ(kernel_instance_file_lock(&local.instance, &pipe_lock, KERNEL_LOCK_TRY, LINUX_F_WRLCK, NULL, NULL), 0);

    KernelFileRight right = {.kind = KERNEL_FILE_RIGHT_ENDPOINT, .endpoint = target};
    KernelUnixIovec data = {"r", 1};
    const KernelUnixSendIdentity identity = {.sender = credentials};
    CHECK_EQ(kernel_unix_send(unix_view, queue[0], NULL, &data, 1, 1, &right, 1, &identity, 1024, &wait), 1);
    kernel_unix_drop(unix_view, target, 1);
    CHECK(kernel_unix_description_live(unix_view, description));
    CHECK_EQ(atomic_load(&local.instance.file_locks->used), 2);

    kernel_unix_drop(unix_view, queue[1], 1);
    CHECK(!kernel_unix_description_live(unix_view, description));
    CHECK_EQ(atomic_load(&local.instance.file_locks->used), 1);
    CHECK_EQ(local.instance.file_locks->records[0].kind, KERNEL_LOCK_POSIX);
    kernel_unix_drop(unix_view, queue[0], 1);
    kernel_local_instance_destroy(&local);
}

static void check_posix_cycle_across_files(void) {
    KernelLocalInstance local = {0}; // given zeroed (core/instance/instance.h)
    CHECK_EQ(new_instance(&local), 0);
    Instance *instance = &local.instance;
    KernelLockRecord first = {.file = {1, 2}, .start = 0, .end = 1, .kind = KERNEL_LOCK_POSIX, .owner = 1, .pid = 1};
    KernelLockRecord second = first;
    second.file.ino = 3;
    second.owner = second.pid = 2;
    CHECK_EQ(kernel_instance_file_lock(instance, &first, KERNEL_LOCK_TRY, LINUX_F_WRLCK, NULL, NULL), 0);
    CHECK_EQ(kernel_instance_file_lock(instance, &second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, NULL, NULL), 0);

    // Process 2 is waiting for process 1 on the first file.
    KernelLockRecord wait = first;
    wait.owner = wait.pid = 2;
    wait.write = 1;
    instance->file_locks->posix_waiters[0] = wait;
    instance->file_locks->waiters_used = 1;

    // Process 1 asks for the second file. Only a blocking POSIX request closes the cycle.
    KernelLockRecord request = second;
    request.owner = request.pid = 1;
    CHECK_EQ(kernel_instance_file_lock(instance, &request, KERNEL_LOCK_TRY, LINUX_F_WRLCK, NULL, NULL),
             -LINUX_EAGAIN);
    CHECK_EQ(kernel_instance_file_lock(instance, &request, KERNEL_LOCK_WAIT, LINUX_F_WRLCK, NULL, NULL),
             -LINUX_EDEADLK);
    kernel_instance_file_locks_reap(instance, 2);
    CHECK_EQ(instance->file_locks->posix_waiters[0].pid, 0);
    CHECK_EQ(kernel_instance_file_lock(instance, &request, KERNEL_LOCK_WAIT, LINUX_F_WRLCK, NULL, NULL), 0);
    kernel_local_instance_destroy(&local);
}

// The instance's table is the memory it was given, formatted for a new instance, adopted as it is
// for a fork child, refused when it is not a table.
static void check_table(void) {
    KernelLocalInstance first = {0}, child = {0}; // given zeroed (core/instance/instance.h)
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
    KernelLocalInstance first = {0}, child = {0}; // given zeroed (core/instance/instance.h)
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
    KernelLocalInstance first = {0}, child = {0}; // given zeroed (core/instance/instance.h)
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
    KernelLocalInstance first = {0}; // given zeroed (core/instance/instance.h)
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
        KernelLocalInstance child = {0}; // given zeroed (core/instance/instance.h)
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

// The instance ends with its first process (kernel_instance_ending): a member that ends before pid 1
// leaves it running, and pid 1's end, which the broker reports before it ends the other members,
// makes every later end the instance's (what vmia exec's client hears, 31-cli.md section 5.1).
static void check_instance_ending(void) {
    KernelLocalInstance local = {0}; // given zeroed (core/instance/instance.h)
    CHECK_EQ(new_instance(&local), 0);
    KernelProcessTable *table = local.instance.processes;
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 100, 100, "first"), 1);
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 101, 101, "exec"), 2);
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 102, 102, "exec"), 3);
    CHECK_EQ(kernel_instance_ending(&local.instance), 0);
    CHECK_EQ(kernel_instance_process_gone(&local.instance, 101, 0, 0, 0), 2);
    CHECK_EQ(kernel_instance_ending(&local.instance), 0);
    CHECK_EQ(kernel_instance_process_gone(&local.instance, 100, 9, 0, 0), 1);
    CHECK_EQ(kernel_instance_ending(&local.instance), 1);
    kernel_local_instance_destroy(&local);
}

// One instance, one monotonic clock (core/task/clock.h): a restore publishes the offset it sets; a
// process that joins the instance afterwards, or a fork of one that did not have it, takes it; a
// session's later member makes it the larger of its own and the published one.
static void check_clock(void) {
    const int64_t second = INT64_C(1000000000);
    int64_t before = kernel_clock_offset_ns();
    KernelLocalInstance first = {0}, joined = {0}; // given zeroed (core/instance/instance.h)
    CHECK_EQ(new_instance(&first), 0);
    CHECK(!kernel_clock_published(first.instance.clock));
    // Nothing published: a joining process keeps its own offset.
    kernel_clock_set_offset_ns(7);
    CHECK_EQ(kernel_local_instance_init(&joined, &shared, 0, NULL, NULL, NULL), 0);
    CHECK_EQ(kernel_clock_offset_ns(), 7);
    kernel_local_instance_destroy(&joined);
    // A restore whose snapshot's guest time is an hour behind this host's clock.
    int64_t guest = host_clock_monotonic_ns() - 3600 * second;
    kernel_clock_restore(first.instance.clock, guest);
    CHECK(kernel_clock_published(first.instance.clock));
    int64_t offset = kernel_clock_offset_ns();
    CHECK(offset <= -3600 * second && offset > -3601 * second);
    CHECK(kernel_clock_monotonic_ns() >= guest);
    // `vmia exec`: a process that starts with the host's clock and joins.
    kernel_clock_set_offset_ns(0);
    CHECK_EQ(kernel_local_instance_init(&joined, &shared, 0, NULL, NULL, NULL), 0);
    CHECK_EQ(kernel_clock_offset_ns(), offset);
    // A fork of a process forked before the restore (Linux's zygote).
    kernel_clock_set_offset_ns(0);
    kernel_local_instance_forked(&joined);
    CHECK_EQ(kernel_clock_offset_ns(), offset);
    kernel_local_instance_destroy(&joined);
    // A session's later member with an earlier time keeps the published offset; one with a later time
    // moves it forward, and a join then gives every member that one.
    kernel_clock_restore(first.instance.clock, guest - second);
    CHECK_EQ(kernel_clock_offset_ns(), offset);
    kernel_clock_restore(first.instance.clock, guest + 2 * second);
    int64_t later = kernel_clock_offset_ns();
    CHECK(later > offset + second);
    kernel_clock_set_offset_ns(offset);
    kernel_clock_join(first.instance.clock);
    CHECK_EQ(kernel_clock_offset_ns(), later);
    kernel_local_instance_destroy(&first);
    kernel_clock_set_offset_ns(before);
}

int main(void) {
    check_clock();
    check_table();
    check_locks_released_before_exit_notice();
    check_objects_released_before_exit_notice();
    check_instance_ending();
    check_unix_lock_released_with_unread_right();
    check_posix_cycle_across_files();
    check_loopback();
    check_unix_sockets();
    check_dns_map();
    return check_result();
}
