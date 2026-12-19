// Waking another process's thread (core/event/wake.h): the notifier's own waiters, a real second
// process woken through its doorbell and relay over MAP_SHARED memory, and a dead process's
// doorbell going free.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/fd_events.h"
#include "host_sync.h"
#include "core/instance/process_table.h"
#include "core/event/wake.h"

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MS = 1000000 };

typedef struct {
    KernelPidTable records;
    KernelWakeArea area;
    KernelWakePoint point;
    _Atomic uint32_t ready, value;
} Shared;

static Shared *shared;

// A waiter on a watch of `point`: subscribe, arm, look, sleep.
typedef struct {
    KernelWakeWatch watch;
    KernelThreadBlocker blocker;
    KernelWaiter waiter;
} Waiter;

static void waiter_start(KernelWake *wake, Waiter *waiter, KernelWakePoint *point, uint32_t interest) {
    kernel_wake_watch(wake, &waiter->watch, point);
    kernel_blocker_init(&waiter->blocker);
    waiter->waiter = (KernelWaiter){.blocker = &waiter->blocker, .interest_mask = interest};
    kernel_wq_add(&waiter->watch.queue, &waiter->waiter);
    kernel_wake_arm(wake, point);
}

static void waiter_end(KernelWake *wake, Waiter *waiter) {
    kernel_wq_remove(&waiter->watch.queue, &waiter->waiter);
    kernel_wake_unwatch(wake, &waiter->watch);
    kernel_blocker_destroy(&waiter->blocker);
}

// One process, no shared area: a notification wakes the watches that wait for its side only.
static void check_local(void) {
    KernelWakePoint point;
    memset(&point, 0, sizeof(point));
    KernelWake wake;
    kernel_wake_init(&wake, NULL, NULL, NULL, NULL);
    Waiter reader, writer;
    waiter_start(&wake, &reader, &point, GUEST_EVENT_IN);
    waiter_start(&wake, &writer, &point, GUEST_EVENT_OUT);
    kernel_wake_notify(&wake, &point, GUEST_EVENT_IN);
    CHECK_EQ(kernel_blocker_wait_until(&reader.blocker, kernel_clock_monotonic_ns()), 0);
    CHECK_EQ(kernel_blocker_wait_until(&writer.blocker, kernel_clock_monotonic_ns()), -LINUX_ETIMEDOUT);
    kernel_wake_notify(&wake, &point, GUEST_EVENT_OUT);
    CHECK_EQ(kernel_blocker_wait_until(&writer.blocker, kernel_clock_monotonic_ns()), 0);
    // A hang-up is both sides'.
    kernel_blocker_reset(&reader.blocker);
    kernel_blocker_reset(&writer.blocker);
    kernel_wake_notify(&wake, &point, GUEST_EVENT_HUP);
    CHECK_EQ(kernel_blocker_wait_until(&reader.blocker, kernel_clock_monotonic_ns()), 0);
    CHECK_EQ(kernel_blocker_wait_until(&writer.blocker, kernel_clock_monotonic_ns()), 0);
    waiter_end(&wake, &reader);
    waiter_end(&wake, &writer);
    kernel_wake_destroy(&wake);
}

// A fork child has only the forking thread: the watches of calls the parent's other threads were
// making are gone from it, and one of its threads may watch again from the same stack address
// (glibc gives a dead thread's stack to the next thread). With the stale entry still linked, the
// new watch was linked to itself and the next notification of its point never ended.
static void check_forked_calls(void) {
    KernelWakePoint point;
    memset(&point, 0, sizeof(point));
    KernelWake wake;
    kernel_wake_init(&wake, NULL, NULL, NULL, NULL);
    Waiter object, *stack = calloc(1, sizeof(*stack));
    CHECK(stack != NULL);
    if (!stack) return;
    waiter_start(&wake, &object, &point, GUEST_EVENT_IN);
    kernel_wq_remove(&object.watch.queue, &object.waiter);
    kernel_wake_watch_call(&wake, &stack->watch, &point);
    kernel_wake_forked(&wake);
    // The child's thread, on the stack the parent's thread had.
    memset(stack, 0, sizeof(*stack));
    kernel_wake_watch_call(&wake, &stack->watch, &point);
    // Linked to itself, the notification below would never end.
    CHECK(stack->watch.next != &stack->watch && stack->watch.prev != &stack->watch);
    if (stack->watch.next == &stack->watch) return;
    kernel_blocker_init(&stack->blocker);
    stack->waiter = (KernelWaiter){.blocker = &stack->blocker, .interest_mask = GUEST_EVENT_IN};
    kernel_wq_add(&stack->watch.queue, &stack->waiter);
    kernel_blocker_reset(&object.blocker);
    kernel_wq_add(&object.watch.queue, &object.waiter);
    kernel_wake_notify(&wake, &point, GUEST_EVENT_IN);
    CHECK_EQ(kernel_blocker_wait_until(&stack->blocker, kernel_clock_monotonic_ns()), 0);
    // The object's watch, the process's, stays.
    CHECK_EQ(kernel_blocker_wait_until(&object.blocker, kernel_clock_monotonic_ns()), 0);
    waiter_end(&wake, stack);
    waiter_end(&wake, &object);
    kernel_wake_destroy(&wake);
    free(stack);
}

// More points than buckets, two watches per point registered in separate
// passes. A colliding group must neither steal a local wake nor keep a
// neighbour subscribed. The scheduled relay runs synchronously in this test.
static void check_groups(void) {
    enum { COUNT = KERNEL_WAKE_BUCKETS * 2 + 1 };
    KernelWakePoint *points = calloc(COUNT, sizeof(*points));
    Waiter *readers = calloc(COUNT, sizeof(*readers));
    Waiter *writers = calloc(COUNT, sizeof(*writers));
    CHECK(points && readers && writers);
    if (!points || !readers || !writers) goto done;
    KernelWake wake;
    KernelSched sched;
    memset(&shared->area, 0, sizeof(shared->area));
    kernel_sched_init(&sched, NULL, NULL, NULL);
    kernel_wake_init(&wake, &shared->area, NULL, NULL, NULL);
    kernel_wake_set_self(&wake, 1, 1);
    kernel_wake_use_sched(&wake, &sched);
    for (int i = 0; i < COUNT; ++i) waiter_start(&wake, &readers[i], &points[i], GUEST_EVENT_IN);
    for (int i = 0; i < COUNT; ++i) waiter_start(&wake, &writers[i], &points[i], GUEST_EVENT_OUT);
    for (int i = 0; i < COUNT; ++i) {
        // A remote producer moves the count. Only the relay should consume
        // it, even when a local notification hashes to the same bucket.
        atomic_fetch_add(&points[i].out, 1);
    }
    for (int i = 0; i < COUNT; i += 2) kernel_wake_notify(&wake, &points[i], GUEST_EVENT_IN);
    for (int i = 0; i < COUNT; ++i) {
        CHECK_EQ(atomic_load(&readers[i].blocker.signaled), !(i % 2));
        CHECK_EQ(atomic_load(&writers[i].blocker.signaled), !(i % 2));
        kernel_wq_remove(&writers[i].watch.queue, &writers[i].waiter);
        if (i % 2) kernel_wq_remove(&readers[i].watch.queue, &readers[i].waiter);
    }
    wake.relay_watch.fire(&wake.relay_watch);
    for (int i = 0; i < COUNT; ++i) {
        CHECK_EQ(atomic_load(&points[i].watchers[0]), !(i % 2));
        kernel_wake_unwatch_and_disarm(&wake, &writers[i].watch);
        kernel_blocker_destroy(&writers[i].blocker);
        CHECK_EQ(atomic_load(&points[i].watchers[0]), !(i % 2));
        kernel_wq_remove(&readers[i].watch.queue, &readers[i].waiter);
        kernel_wake_unwatch_and_disarm(&wake, &readers[i].watch);
        kernel_blocker_destroy(&readers[i].blocker);
        CHECK_EQ(atomic_load(&points[i].watchers[0]), 0);
    }
    kernel_wake_destroy(&wake);
    kernel_sched_destroy(&sched);
done:
    free(writers);
    free(readers);
    free(points);
}

// Two real processes: the child waits for a value the parent sets, woken by its relay. Then the
// child is gone and its doorbell is free.
static void check_processes(void) {
    memset(shared, 0, sizeof(*shared));
    kernel_ptable_format(&shared->records);
    KernelProcessTable table;
    kernel_ptable_attach(&table, &shared->records, NULL, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, 17, getpid(), 0, "parent"), 1);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 1, 17, 0, 0, "child"), 2);
    table.self = 1;
    pid_t child = fork();
    if (!child) {
        table.self = 2;
        kernel_ptable_set_host(&table, 2, getpid(), 0);
        KernelWake wake;
        kernel_wake_init(&wake, &shared->area, &table, kernel_wake_host(), NULL);
        Waiter waiter;
        waiter_start(&wake, &waiter, &shared->point, GUEST_EVENT_IN);
        atomic_store(&shared->ready, 1);
        int woken = atomic_load(&shared->value) ||
                    !kernel_blocker_wait_until(&waiter.blocker, kernel_clock_monotonic_ns() + 5000 * (int64_t)MS);
        _exit(woken && atomic_load(&shared->value) == 42 ? 0 : 1);
    }
    KernelWake wake;
    kernel_wake_init(&wake, &shared->area, &table, kernel_wake_host(), NULL);
    for (int tries = 0; !atomic_load(&shared->ready) && tries < 5000; ++tries) usleep(1000);
    CHECK(atomic_load(&shared->ready));
    // The child's doorbell is taken and its bit is on the point.
    int slot = -1;
    for (int index = 0; index < KERNEL_WAKE_DOORBELLS; ++index)
        if (atomic_load(&shared->area.doorbells[index].pid) == 2) slot = index;
    CHECK(slot >= 0);
    if (slot < 0) return;
    CHECK(atomic_load(&shared->point.watchers[slot / 64]) & ((uint64_t)1 << (slot % 64)));
    usleep(20000); // let the child go to sleep: the wake must cross processes
    atomic_store(&shared->value, 42);
    kernel_wake_notify(&wake, &shared->point, GUEST_EVENT_IN);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    // Its doorbell goes free; a later notification rings no one.
    kernel_wake_process_gone(&shared->area, 2);
    CHECK_EQ(atomic_load(&shared->area.doorbells[slot].pid), 0);
    uint32_t ring = atomic_load(&shared->area.doorbells[slot].ring);
    kernel_wake_notify(&wake, &shared->point, GUEST_EVENT_IN);
    CHECK_EQ(atomic_load(&shared->area.doorbells[slot].ring), ring);
    kernel_wake_destroy(&wake);
}

// Darwin can use a native PID above the range of the guest PID allocator.
static void check_targeted_ring(void) {
    KernelWakeArea *area = &shared->area;
    memset(area, 0, sizeof(*area));
    KernelWake wake = {.area = area};
    const int32_t high = KERNEL_PID_MAX + 7;
    atomic_store(&area->doorbells[0].pid, 7);
    atomic_store(&area->pid_doorbell[7], 1);
    atomic_store(&area->doorbells[1].pid, high);
    kernel_wake_ring_pid(&wake, high);
    CHECK_EQ(atomic_load(&area->doorbells[1].ring), 1);
    CHECK_EQ(atomic_load(&area->doorbells[0].ring), 0);
    kernel_wake_process_gone(area, high);
    kernel_wake_ring_pid(&wake, high);
    kernel_wake_ring_pid(&wake, 7);
    CHECK_EQ(atomic_load(&area->doorbells[1].ring), 1);
    CHECK_EQ(atomic_load(&area->doorbells[0].ring), 1);
}

// A notify may win before the receiving thread reaches the host wait.
// A second receiver must not overwrite that wake until the first disarms.
typedef struct {
    int waits, wakes;
    _Atomic uint32_t *word;
} ChannelProbe;

static int channel_sleep(void *context, _Atomic uint32_t *word, uint32_t seen, int64_t duration) {
    ChannelProbe *probe = context;
    CHECK(word == probe->word);
    CHECK_EQ(atomic_load(word), seen);
    CHECK_EQ(duration, -1);
    ++probe->waits;
    return 0;
}

static void channel_wake(void *context, int64_t host, _Atomic uint32_t *word) {
    ChannelProbe *probe = context;
    CHECK(word == probe->word);
    CHECK_EQ(host, 42);
    ++probe->wakes;
}

// The first worker may be assigned a different PID after arming its service.
static void check_rebind(void) {
    KernelWakeArea *area = &shared->area;
    memset(area, 0, sizeof(*area));
    KernelWakeDoorbell *bell = &area->doorbells[2];
    atomic_store(&bell->pid, 1);
    atomic_store(&bell->host, 42);
    atomic_store(&area->pid_doorbell[1], 3);
    ChannelProbe probe = {.word = &bell->channel};
    const KernelWakeHost host = {.wait_ns = channel_sleep, .wake = channel_wake};
    KernelProcessTable table = {.self = 7};
    KernelWake wake = {.area = area, .host = &host, .context = &probe, .table = &table, .pid = 1};
    atomic_store(&wake.doorbell, 2);
    kernel_wake_rebind_pid(&wake);
    CHECK_EQ(wake.pid, 7);
    CHECK_EQ(atomic_load(&area->pid_doorbell[1]), 0);
    CHECK_EQ(atomic_load(&area->pid_doorbell[7]), 3);
    KernelChannelWait wait;
    CHECK(kernel_wake_channel_arm(&wake, 23, &wait));
    CHECK(!kernel_wake_channel_notify(&wake, 1, 23));
    CHECK(kernel_wake_channel_notify(&wake, 7, 23));
    kernel_wake_channel_disarm(&wait);
    table.self = KERNEL_PID_MAX + 7;
    kernel_wake_rebind_pid(&wake);
    CHECK_EQ(atomic_load(&area->pid_doorbell[7]), 0);
    CHECK_EQ(atomic_load(&bell->pid), table.self);
    CHECK(kernel_wake_channel_arm(&wake, 24, &wait));
    CHECK(!kernel_wake_channel_notify(&wake, 7, 24));
    CHECK(kernel_wake_channel_notify(&wake, table.self, 24));
    kernel_wake_channel_disarm(&wait);
    CHECK_EQ(probe.wakes, 2);
}

static void check_channel_wait(void) {
    KernelWakeArea *area = &shared->area;
    memset(area, 0, sizeof(*area));
    KernelWakeDoorbell *bell = &area->doorbells[0];
    atomic_store(&bell->pid, 7);
    atomic_store(&bell->host, 42);
    atomic_store(&area->pid_doorbell[7], 1);
    ChannelProbe probe = {.word = &bell->channel};
    const KernelWakeHost host = {.wait_ns = channel_sleep, .wake = channel_wake};
    KernelWake wake = {.area = area, .host = &host, .context = &probe};
    KernelChannelWait first, second;
    CHECK(kernel_wake_channel_arm(&wake, 23, &first));
    CHECK(!kernel_wake_channel_arm(&wake, 24, &second));
    CHECK(!kernel_wake_channel_notify(&wake, 8, 23));
    CHECK(!kernel_wake_channel_notify(&wake, 7, 24));
    CHECK(kernel_wake_channel_notify(&wake, 7, 23));
    CHECK(!kernel_wake_channel_notify(&wake, 7, 23));
    CHECK(!kernel_wake_channel_arm(&wake, 23, &second));
    kernel_wake_channel_wait(&first, -1);
    CHECK_EQ(probe.waits, 0);
    CHECK_EQ(probe.wakes, 1);
    kernel_wake_channel_disarm(&first);
    CHECK(kernel_wake_channel_arm(&wake, 24, &second));
    kernel_wake_channel_wait(&second, 0);
    CHECK_EQ(probe.waits, 0);
    kernel_wake_channel_wait(&second, -1);
    CHECK_EQ(probe.waits, 1);
    kernel_wake_channel_interrupt(&second, 0);
    CHECK_EQ(probe.wakes, 2);
    kernel_wake_channel_disarm(&second);
    CHECK(!kernel_wake_channel_notify(&wake, 7, 24));
}

// A transient shared point may have several senders in one process. The last
// one must disarm it: after unlinking it the relay cannot find the point again.
static void check_last_sender(void) {
    KernelWake wake;
    KernelWakePoint space = {0};
    KernelWakeWatch first, second;
    kernel_wake_init(&wake, NULL, NULL, NULL, NULL);
    atomic_store(&wake.doorbell, 1);
    kernel_wake_watch(&wake, &first, &space);
    kernel_wake_watch(&wake, &second, &space);
    atomic_store(&space.watchers[0], 3); // this process and another
    kernel_wake_unwatch_and_disarm(&wake, &first);
    CHECK_EQ(atomic_load(&space.watchers[0]), 3);
    kernel_wake_unwatch_and_disarm(&wake, &second);
    CHECK_EQ(atomic_load(&space.watchers[0]), 1);
    kernel_rwlock_destroy(&wake.lock);
}

// Two threads of one process take its doorbell at once (its first arm and kernel_wake_set_receiver).
// The second finds it set up once it has the lock, and must leave it: the relay the first started
// may already sleep on it, and a second setup would clear `sleeping` under it, so that a ring would
// no longer wake it. A host whose relay "sleeps" as it starts stands for that relay.
static void relay_asleep(void *context, const KernelWakeThread *start) {
    KernelWake *wake = context;
    (void)start;
    atomic_store(&wake->area->doorbells[atomic_load(&wake->doorbell)].sleeping, 1);
}

static int start_asleep(void *context, const KernelWakeThread *start) {
    relay_asleep(context, start);
    return 0;
}

static void ignore_wait(void *context, _Atomic uint32_t *word, uint32_t seen, int timeout_ms) {
    (void)context, (void)word, (void)seen, (void)timeout_ms;
}

static void ignore_wake(void *context, int64_t host, _Atomic uint32_t *word) { (void)context, (void)host, (void)word; }

static void *take_by_arm(void *argument) {
    kernel_wake_arm(argument, &shared->point);
    return NULL;
}

static void receive_nothing(void *context) { (void)context; }

static void *take_by_receiver(void *argument) {
    kernel_wake_set_receiver(argument, receive_nothing, NULL);
    return NULL;
}

static void check_doorbell_taken_once(void) {
    memset(shared, 0, sizeof(*shared));
    kernel_ptable_format(&shared->records);
    KernelProcessTable table;
    kernel_ptable_attach(&table, &shared->records, NULL, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, 17, getpid(), 0, "both"), 1);
    table.self = 1;
    static const KernelWakeHost host = {.wait = ignore_wait, .wake = ignore_wake, .thread = start_asleep};
    KernelWake wake;
    kernel_wake_init(&wake, &shared->area, &table, &host, &wake);
    // Both read that it has none, then wait for the lock, which this thread holds until they do.
    kernel_rwlock_write_lock(&wake.lock);
    pthread_t first, second;
    CHECK(!pthread_create(&first, NULL, take_by_arm, &wake));
    CHECK(!pthread_create(&second, NULL, take_by_receiver, &wake));
    usleep(50000);
    kernel_rwlock_write_unlock(&wake.lock);
    pthread_join(first, NULL);
    pthread_join(second, NULL);
    int slot = atomic_load(&wake.doorbell);
    CHECK(slot >= 0);
    if (slot >= 0) CHECK_EQ(atomic_load(&shared->area.doorbells[slot].sleeping), 1);
    kernel_wake_destroy(&wake);
}

int main(void) {
    check_last_sender();
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return 1;
    check_local();
    check_forked_calls();
    check_groups();
    check_targeted_ring();
    check_rebind();
    check_channel_wait();
    check_processes();
    check_doorbell_taken_once();
    return check_result();
}
