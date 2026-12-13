// The instance's objects (core/instance/object.c) and the futexes of shared mappings (core/event/futex.c): object
// identity and holds, the keys of futex words, and the shared table between real processes over
// MAP_SHARED memory, woken through their doorbells (core/event/wake.h), with the word mapped at a
// different address in each view; a wait that parks (core/event/park.h) as well as one that sleeps.

#include "check.h"
#include "linux_errno.h"
#include "core/event/futex.h"
#include "core/mm/mm.h"
#include "core/event/park.h"
#include "core/task/sys_signal.h"
#include "host_sync.h"
#include "core/instance/object.h"
#include "core/instance/process_table.h"
#include "core/event/wake.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MS = 1000000, PAGE = 4096, PARENT = 1, SIGKILL_ = 9 }; // core/task/signal.h hides the host's <signal.h>

typedef struct {
    KernelPidTable records;
    KernelWakeArea area;
    KernelObjectTable objects;
    KernelSharedFutexTable futexes;
    _Atomic uint32_t ready;
} Shared;

static Shared *shared;
// Two views of one page of a memory file, the "guest" shared mapping: a futex word is the same
// futex at the same offset in either.
static uint32_t *view_a, *view_b;
static uint32_t private_words[16] __attribute__((aligned(PAGE)));

// One process of the instance: its views, and its memory, which maps view_a or view_b (`view`)
// as object `object`, and private_words privately.
typedef struct {
    KernelProcessTable table;
    KernelWake wake;
    KernelObjects objects;
    KernelFutexShared futexes;
    KernelFutexTable futex;
    GuestRegion regions[2];
    GuestMemory memory;
} Process;

static void process_open(Process *process, int32_t self, uint32_t *view, KernelObjectId object) {
    kernel_ptable_attach(&process->table, &shared->records, NULL, NULL);
    process->table.self = self;
    kernel_wake_init(&process->wake, &shared->area, &process->table, kernel_wake_host(), NULL);
    kernel_objects_attach(&process->objects, &shared->objects, &process->table);
    kernel_futex_shared_attach(&process->futexes, &shared->futexes, &process->table, &process->wake);
    kernel_futex_init(&process->futex);
    kernel_futex_share(&process->futex, &process->futexes);
    GuestRegion mine = {.start = {(uintptr_t)private_words}, .size = PAGE, .permissions = GUEST_READ | GUEST_WRITE};
    GuestRegion theirs = {.start = {(uintptr_t)view}, .size = PAGE,
                          .permissions = GUEST_READ | GUEST_WRITE | GUEST_SHARED, .object = object, .offset = 0};
    // Sorted by address, as core/mm/mm.c keeps them.
    int first = (uintptr_t)private_words < (uintptr_t)view;
    process->regions[0] = first ? mine : theirs;
    process->regions[1] = first ? theirs : mine;
    process->memory = (GuestMemory){.objects = &process->objects, .regions = process->regions, .region_count = 2,
                                    .page_size = PAGE};
}

static void process_close(Process *process) { kernel_wake_destroy(&process->wake); }

static int64_t futex_call(Process *process, uint32_t *word, int op, uint32_t value, uint64_t timeout,
                          uint32_t *target, uint32_t value3) {
    uint64_t args[6] = {(uintptr_t)word, (uint64_t)op, value, timeout, (uintptr_t)target, value3};
    return kernel_futex_op_tid(&process->futex, &process->memory, args, NULL, 1);
}

static int64_t wait_on(Process *process, uint32_t *word, uint32_t value) {
    return futex_call(process, word, KERNEL_FUTEX_WAIT, value, 0, NULL, 0);
}

static int64_t wake_on(Process *process, uint32_t *word, int count) {
    return futex_call(process, word, KERNEL_FUTEX_WAKE, (uint32_t)count, 0, NULL, 0);
}

// The thread that parks: as the dispatcher runs a call where it may park (core/syscall.c,
// run_call), it waits for the park and runs the call again until it returns something else.
static KernelProcess park_process;
static KernelTask park_task = {.process = &park_process};
static int child_parks;
static int park_rounds; // how often the calls parked

static int64_t parked_call(Process *process, uint32_t *word, uint32_t value, uint64_t timeout) {
    kernel_current = &park_task;
    int was_open = kernel_park_open(&park_task);
    int64_t result = futex_call(process, word, KERNEL_FUTEX_WAIT, value, timeout, NULL, 0);
    while (result == KERNEL_PARK) {
        ++park_rounds;
        kernel_park_wait(&park_task);
        kernel_park_settle(&park_task);
        result = futex_call(process, word, KERNEL_FUTEX_WAIT, value, timeout, NULL, 0);
    }
    kernel_park_close(&park_task, was_open);
    kernel_park_done(&park_task);
    kernel_current = NULL;
    return result;
}

// Whether a waiter of process `pid` is queued in the shared table.
// Whether a waiter of `pid` is on its bucket's queue, where a wake finds it. Its record says
// queued before it is (the wait takes the bucket's lock and checks the word after): a wake
// before then finds none and the waiter sees the changed word, as Linux's would. The queue is
// read under the bucket's lock, as the kernel's own code reads it.
static int queued(KernelProcessTable *table, int32_t pid) {
    for (int index = 0; index < KERNEL_SHARED_FUTEX_WAITERS; ++index) {
        KernelSharedFutexWaiter *waiter = &shared->futexes.waiters[index];
        if (atomic_load(&waiter->pid) != pid || atomic_load(&waiter->state) != 1) continue;
        uint32_t bucket = atomic_load(&waiter->bucket);
        if (bucket >= KERNEL_SHARED_FUTEX_BUCKETS) continue;
        KernelSharedFutexBucket *queue = &shared->futexes.buckets[bucket];
        int linked = 0;
        kernel_ptable_lock_word(table, &queue->lock);
        for (uint32_t at = queue->head, steps = 0; at && steps < KERNEL_SHARED_FUTEX_WAITERS && !linked; ++steps) {
            linked = at - 1 == (uint32_t)index;
            at = shared->futexes.waiters[at - 1].next;
        }
        kernel_ptable_unlock_word(&queue->lock);
        if (linked) return 1;
    }
    return 0;
}

static void wait_until_queued(KernelProcessTable *table, int32_t pid) {
    for (int tries = 0; !queued(table, pid) && tries < 5000; ++tries) usleep(1000);
    CHECK(queued(table, pid));
    usleep(20000); // asleep: the wake must cross processes
}

static int child_status(pid_t child) {
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// ---- Objects ------------------------------------------------------------------------------------

static void check_objects(void) {
    Process process;
    process_open(&process, PARENT, view_a, (KernelObjectId){0, 0});
    KernelObjects *objects = &process.objects;
    KernelObjectKey tmpfs = kernel_object_tmpfs_key(7), anonymous = {.kind = KERNEL_OBJECT_ANONYMOUS};
    KernelObjectId a, b, c, d;
    // A key names one object, which every process finds; anonymous memory is a new one each time.
    CHECK_EQ(kernel_object_get(objects, &tmpfs, &a), 0);
    CHECK_EQ(kernel_object_get(objects, &tmpfs, &b), 0);
    CHECK(kernel_object_valid(a) && kernel_object_same(a, b));
    CHECK_EQ(kernel_object_get(objects, &anonymous, &c), 0);
    CHECK_EQ(kernel_object_get(objects, &anonymous, &d), 0);
    CHECK(!kernel_object_same(c, d) && !kernel_object_same(a, c));
    KernelObjectKey key;
    CHECK_EQ(kernel_object_key(objects, a, &key), 0);
    CHECK(key.kind == KERNEL_OBJECT_TMPFS_NODE && key.key[0] == 7);
    // An object stays while a process holds it, and goes with its last hold; its number then
    // names nothing, also once its record is used again.
    CHECK_EQ(kernel_object_hold(objects, a, 2, 0), 0);
    kernel_object_put(objects, a);
    CHECK_EQ(kernel_object_key(objects, a, &key), 0);
    kernel_objects_process_gone(objects, 2);
    CHECK_EQ(kernel_object_key(objects, a, &key), -LINUX_ESTALE);
    CHECK_EQ(kernel_object_hold(objects, a, 2, 0), -LINUX_ESTALE);
    KernelObjectKey other = kernel_object_tmpfs_key(8);
    KernelObjectId e;
    CHECK_EQ(kernel_object_get(objects, &other, &e), 0);
    CHECK(!kernel_object_same(a, e));
    CHECK_EQ(kernel_object_key(objects, a, &key), -LINUX_ESTALE);
    // The table is bounded: ENFILE past it, and a gone process's objects free their records.
    KernelObjectId f;
    int made = 0, error;
    while (!(error = kernel_object_get(objects, &anonymous, &f))) ++made;
    CHECK_EQ(error, -LINUX_ENFILE);
    CHECK_EQ(made, KERNEL_OBJECTS - 1 - 3); // record 0, and c, d and e
    kernel_objects_process_gone(objects, PARENT);
    CHECK_EQ(kernel_object_get(objects, &anonymous, &f), 0);
    kernel_objects_process_gone(objects, PARENT);

    // A memory's objects: a fork child holds those it maps but in MADV_DONTFORK regions; a region
    // list that goes lets go of them.
    KernelObjectId kept, dropped;
    CHECK_EQ(kernel_object_get(objects, &tmpfs, &kept), 0);
    CHECK_EQ(kernel_object_get(objects, &anonymous, &dropped), 0);
    GuestRegion regions[3] = {
        {.start = {0x10000}, .size = PAGE, .permissions = GUEST_READ | GUEST_SHARED, .object = kept},
        {.start = {0x20000}, .size = PAGE, .permissions = GUEST_READ | GUEST_SHARED | GUEST_DONTFORK, .object = dropped},
        {.start = {0x30000}, .size = PAGE, .permissions = GUEST_READ | GUEST_SHARED, .object = kept, .offset = PAGE},
    };
    GuestMemory memory = {.objects = objects, .regions = regions, .region_count = 3, .page_size = PAGE};
    CHECK_EQ(kernel_objects_fork(&memory, 9, 0), 0);
    kernel_objects_forget(&memory);
    CHECK_EQ(kernel_object_key(objects, kept, &key), 0);       // the child's
    CHECK_EQ(kernel_object_key(objects, dropped, &key), -LINUX_ESTALE);
    kernel_objects_process_gone(objects, 9);
    CHECK_EQ(kernel_object_key(objects, kept, &key), -LINUX_ESTALE);
    process_close(&process);
}

// A queue reference outlives the sender. Receipts are counted under the receiver and
// can coexist with its single open-description hold.
static void check_inflight_descriptions(void) {
    Process sender, receiver;
    process_open(&sender, PARENT, view_a, (KernelObjectId){0});
    process_open(&receiver, 2, view_b, (KernelObjectId){0});
    KernelObjectId id, next;
    KernelDescriptionStatus *status;
    CHECK_EQ(kernel_description_status_create(&sender.objects, 0, 0, &id, &status), 0);
    CHECK_EQ(kernel_object_inflight_take(&sender.objects, id), 0);
    CHECK_EQ(kernel_object_inflight_take(&sender.objects, id), 0);
    kernel_objects_process_gone(&sender.objects, PARENT);
    CHECK(!kernel_object_held(&sender.objects, id, PARENT));
    CHECK(kernel_object_live(&sender.objects, id));

    CHECK_EQ(kernel_object_receipt_take(&receiver.objects, id), 0);
    CHECK_EQ(kernel_object_receipt_take(&receiver.objects, id), 0);
    CHECK_EQ(kernel_object_inflight_drop(&receiver.objects, id), 0);
    CHECK_EQ(kernel_object_receipt_drop(&receiver.objects, id), 0);
    CHECK(kernel_object_held(&receiver.objects, id, 2));
    CHECK_EQ(kernel_object_hold(&receiver.objects, id, 2, 0), 0);
    CHECK_EQ(kernel_object_inflight_drop(&receiver.objects, id), 0);
    CHECK_EQ(kernel_object_receipt_drop(&receiver.objects, id), 0);
    CHECK(kernel_description_status(&receiver.objects, id) == status);
    kernel_object_put(&receiver.objects, id);
    CHECK(!kernel_object_live(&sender.objects, id));

    // Dequeue then die before installing the FD. The reaper owns the pending receipt.
    CHECK_EQ(kernel_description_status_create(&sender.objects, 0, 0, &next, &status), 0);
    CHECK_EQ(next.index, id.index);
    CHECK_EQ(kernel_object_inflight_take(&sender.objects, id), -LINUX_ESTALE);
    CHECK_EQ(kernel_object_inflight_take(&sender.objects, next), 0);
    kernel_object_put(&sender.objects, next);
    CHECK_EQ(kernel_object_receipt_take(&receiver.objects, next), 0);
    CHECK_EQ(kernel_object_inflight_drop(&receiver.objects, next), 0);
    kernel_objects_process_gone(&sender.objects, 2);
    CHECK(!kernel_object_live(&sender.objects, next));

    process_close(&receiver);
    process_close(&sender);
}

static int reject_replacement(void *opaque) {
    ++*(int *)opaque;
    return -LINUX_EIO;
}

static void indexed_object_holds(void) {
    Process process;
    process_open(&process, PARENT, view_a, (KernelObjectId){0});
    KernelObjects *objects = &process.objects;
    GuestMemory a = {.objects = objects, .page_size = PAGE}, b = a;
    unsigned ro = GUEST_SHARED | GUEST_READ | GUEST_SHARED_NO_WRITE;
    enum { N = 65 };
    KernelObjectId ids[N];
    for (int i = 0; i < N; ++i) {
        KernelObjectKey key = kernel_object_tmpfs_key(100 + 256 * i);
        CHECK_EQ(kernel_object_get(objects, &key, &ids[i]), 0);
        CHECK_EQ(mm_record_map_object(&a, (4 * i + 1) * PAGE, 3 * PAGE, ro, ids[i], 0), 0);
        CHECK_EQ(mm_record_map_object(&b, (4 * i + 1) * PAGE, PAGE, ro, ids[i], 0), 0);
    }
    KernelObjectId id = ids[N / 2];
    uint64_t at = (4 * (N / 2) + 2) * PAGE;
    KernelObjectKey other = kernel_object_tmpfs_key(12345);
    KernelObjectId pending;
    CHECK_EQ(kernel_object_get(objects, &other, &pending), 0);
    int called = 0;
    CHECK_EQ(mm_replace_shared_object(&a, at, PAGE, GUEST_READ, pending, reject_replacement, &called), -LINUX_EIO);
    CHECK_EQ(called, 1);
    CHECK_EQ(objects->mapping_reserved, 0);
    CHECK_EQ(objects->mapping_count, 2 * N);
    CHECK_EQ(guest_object_refs(&a, pending).count, 0);
    CHECK_EQ(guest_object_refs(&a, id).count, 1);
    kernel_object_put(objects, pending);
    CHECK_EQ(mm_record_map_object(&a, at, PAGE, GUEST_SHARED | GUEST_READ | GUEST_DONTFORK, id, 0), 0);
    GuestObjectRefs refs = guest_object_refs(&a, id);
    CHECK_EQ(refs.count, 3);
    CHECK_EQ(refs.writable, 1);
    CHECK_EQ(refs.inherited, 2);
    CHECK_EQ(refs.inherited_writable, 0);
    CHECK_EQ(kernel_objects_fork(&a, 2, 0), 0);
    CHECK(kernel_object_held(objects, id, 2));
    CHECK(kernel_object_has_writable_mapping(objects, id));
    CHECK_EQ(mm_record_unmap(&a, at, PAGE), 0);
    CHECK(!kernel_object_has_writable_mapping(objects, id));
    CHECK_EQ(kernel_objects_fork(&a, 2, 1), 0);
    CHECK(!kernel_object_held(objects, id, 2));
    // A read-only peer must not clear our writable hold, nor retain
    // that capability once our address space exits.
    CHECK_EQ(mm_record_map_object(&a, at, PAGE, GUEST_SHARED | GUEST_READ, id, 0), 0);
    kernel_objects_unlisted(&b, id);
    CHECK(kernel_object_has_writable_mapping(objects, id));
    kernel_objects_forget(&a);
    CHECK(!kernel_object_has_writable_mapping(objects, id));
    guest_regions_dispose(&a);
    for (int i = 0; i < N; ++i) {
        int j = (i * 17) % N;
        KernelObjectKey key = kernel_object_tmpfs_key(100 + 256 * j);
        CHECK(kernel_object_same(kernel_object_lookup(objects, &key), ids[j]));
        CHECK_EQ(mm_record_unmap(&b, (4 * j + 1) * PAGE, PAGE), 0);
        CHECK(!kernel_object_live(objects, ids[j]));
        CHECK(!kernel_object_valid(kernel_object_lookup(objects, &key)));
    }
    CHECK_EQ(objects->mapping_count, 0);
    guest_regions_dispose(&b);
    process_close(&process);
}

// A fork child may keep a tmpfs mapping writable after its parent unmaps its own view.
static void check_writable_mapping_holds(void) {
    Process process;
    process_open(&process, PARENT, view_a, (KernelObjectId){0});
    KernelObjects *objects = &process.objects;
    KernelObjectKey file = kernel_object_tmpfs_key(81);
    KernelObjectId id;
    CHECK_EQ(kernel_object_get(objects, &file, &id), 0);
    GuestRegion regions[2] = {
        {.object = id, .permissions = GUEST_SHARED | GUEST_READ | GUEST_WRITE},
        {.object = id, .permissions = GUEST_SHARED | GUEST_READ | GUEST_SHARED_NO_WRITE},
    };
    GuestMemory memory = {.objects = objects, .regions = regions, .region_count = 2};
    kernel_object_mapping_added(&memory, id, regions[0].permissions);
    CHECK(kernel_object_has_writable_mapping(objects, id));
    CHECK_EQ(kernel_objects_fork(&memory, 2, 0), 0);

    memory.regions = &regions[1];
    memory.region_count = 1;
    kernel_objects_unlisted(&memory, id);
    CHECK(kernel_object_has_writable_mapping(objects, id));
    kernel_objects_process_gone(objects, 2);
    CHECK(kernel_object_live(objects, id));
    CHECK(!kernel_object_has_writable_mapping(objects, id));
    kernel_objects_forget(&memory);
    CHECK(!kernel_object_live(objects, id));
    process_close(&process);
}

// ---- Keys ---------------------------------------------------------------------------------------

static void check_keys(KernelObjectId object) {
    Process process;
    process_open(&process, PARENT, view_b, object);
    uintptr_t word = (uintptr_t)&view_b[3];
    KernelFutexKey key = kernel_futex_key(&process.memory, word, 0);
    CHECK(kernel_futex_key_shared(key) && kernel_object_same(key.object, object));
    CHECK_EQ(key.offset, 12);
    // A flagged operation uses the raw address. An unflagged fallback uses a distinct local key.
    key = kernel_futex_key(&process.memory, word, 1);
    CHECK(!kernel_futex_key_shared(key) && key.offset == word);
    key = kernel_futex_key(&process.memory, (uintptr_t)&private_words[1], 0);
    CHECK(!kernel_futex_key_shared(key) && key.offset == ((uintptr_t)&private_words[1] | 1));
    process.memory.objects = NULL;
    key = kernel_futex_key(&process.memory, word, 0);
    CHECK(!kernel_futex_key_shared(key) && key.offset == (word | 1));
    process_close(&process);
}

// ---- Two processes ------------------------------------------------------------------------------

// The child's part, as guest process `pid` over view_a: what it waits for. Exits 0 when it was
// woken as expected.
static void child_waits(int32_t pid, KernelObjectId object, uint32_t *word, uint32_t value) {
    Process process;
    process_open(&process, pid, view_a, object);
    kernel_ptable_set_host(&process.table, pid, getpid(), 0);
    atomic_store(&shared->ready, 1);
    int64_t result;
    // As libc does: a return without the word's change is spurious.
    while ((result = child_parks ? parked_call(&process, word, 0, 0) : wait_on(&process, word, 0)) == 0 &&
           __atomic_load_n(word, __ATOMIC_SEQ_CST) != value) {}
    _exit(result == 0 ? 0 : 1);
}

static pid_t start_child(int32_t pid, KernelObjectId object, uint32_t *word, uint32_t value) {
    atomic_store(&shared->ready, 0);
    pid_t child = fork();
    if (!child) child_waits(pid, object, word, value);
    for (int tries = 0; !atomic_load(&shared->ready) && tries < 5000; ++tries) usleep(1000);
    return child;
}

static void *parked_waiter(void *argument) {
    return (void *)(intptr_t)parked_call(argument, &view_b[9], 0, 0);
}

static void *private_waiter(void *argument) {
    Process *process = argument;
    return (void *)(intptr_t)wait_on(process, &private_words[0], 0);
}

// A relay can prune an empty watch after settle and before the call parks again.
// Simulate that pass synchronously, so the test does not depend on host timing.
static void check_rearm(KernelObjectId object) {
    Process owner;
    process_open(&owner, PARENT, view_b, object);
    owner.wake.host = NULL;
    kernel_current = &park_task;
    int was_open = kernel_park_open(&park_task);
    view_b[6] = 0;
    CHECK_EQ(wait_on(&owner, &view_b[6], 0), KERNEL_PARK);
    kernel_park_settle(&park_task);
    KernelWakeWatch *watch = NULL;
    for (size_t i = 0; i < KERNEL_WAKE_BUCKETS && !watch; ++i) watch = owner.wake.watches[i];
    CHECK(watch != NULL);
    if (watch) {
        kernel_wake_disarm(&owner.wake, watch->point);
        CHECK_EQ(wait_on(&owner, &view_b[6], 0), KERNEL_PARK);
        CHECK_EQ(wake_on(&owner, &view_b[6], 1), 1);
        CHECK(atomic_load(&park_task.park.blocker.signaled));
        kernel_park_settle(&park_task);
        CHECK_EQ(wait_on(&owner, &view_b[6], 0), 0);
    }
    kernel_park_close(&park_task, was_open);
    kernel_park_release(&park_task);
    kernel_current = NULL;
    process_close(&owner);
}

static void check_processes(KernelObjectId object) {
    memset(&shared->futexes, 0, sizeof(shared->futexes));
    memset(&shared->area, 0, sizeof(shared->area));
    kernel_ptable_format(&shared->records);
    Process parent;
    process_open(&parent, PARENT, view_b, object);
    CHECK_EQ(kernel_ptable_add_process(&parent.table, 0, 0, 17, getpid(), 0, "parent"), PARENT);
    for (int child = 2; child <= 4; ++child)
        CHECK_EQ(kernel_ptable_add_process(&parent.table, 0, PARENT, 17, 0, 0, "child"), child);

    check_rearm(object);

    // A wake in one process reaches a waiter in another, by object and offset: the child waits
    // at view_a, the parent wakes at view_b.
    memset(view_b, 0, PAGE);
    pid_t child = start_child(2, object, &view_a[0], 1);
    wait_until_queued(&parent.table, 2);
    __atomic_store_n(&view_b[0], 1, __ATOMIC_SEQ_CST);
    CHECK_EQ(wake_on(&parent, &view_b[0], 1), 1);
    CHECK_EQ(child_status(child), 0);
    CHECK(!queued(&parent.table, 2));

    // FUTEX_CMP_REQUEUE between two shared keys moves the waiter, which the target's wake finds.
    child = start_child(2, object, &view_a[1], 0);
    wait_until_queued(&parent.table, 2);
    CHECK_EQ(futex_call(&parent, &view_b[1], KERNEL_FUTEX_CMP_REQUEUE, 0, 1, &view_b[2], 1), -LINUX_EAGAIN);
    CHECK_EQ(futex_call(&parent, &view_b[1], KERNEL_FUTEX_CMP_REQUEUE, 0, 1, &view_b[2], 0), 1);
    CHECK_EQ(wake_on(&parent, &view_b[1], 1), 0);
    CHECK_EQ(wake_on(&parent, &view_b[2], 1), 1);
    CHECK_EQ(child_status(child), 0);

    // FUTEX_WAKE_OP: the operation on the second word, then each key's wake.
    child = start_child(2, object, &view_a[3], 1);
    wait_until_queued(&parent.table, 2);
    uint32_t op = (1u << 28) | (1u << 12); // FUTEX_OP_ADD 1; FUTEX_OP_CMP_EQ 0
    CHECK_EQ(futex_call(&parent, &view_b[4], KERNEL_FUTEX_WAKE_OP, 1, 1, &view_b[3], op), 1);
    CHECK_EQ(view_b[3], 1);
    CHECK_EQ(child_status(child), 0);

    // The same wake reaches a waiter that parked: its run again finds its record woken.
    child_parks = 1;
    view_b[0] = 0;
    child = start_child(2, object, &view_a[0], 1);
    wait_until_queued(&parent.table, 2);
    __atomic_store_n(&view_b[0], 1, __ATOMIC_SEQ_CST);
    CHECK_EQ(wake_on(&parent, &view_b[0], 1), 1);
    CHECK_EQ(child_status(child), 0);
    CHECK(!queued(&parent.table, 2));
    child_parks = 0;

    // A process that dies waiting: its records go free once it is gone, and a wake finds nobody.
    child = start_child(3, object, &view_a[7], 1);
    wait_until_queued(&parent.table, 3);
    syscall(SYS_kill, child, SIGKILL_);
    CHECK_EQ(child_status(child), -1);
    kernel_futex_shared_process_gone(&parent.futexes, 3);
    int left = 0;
    for (int index = 0; index < KERNEL_SHARED_FUTEX_WAITERS; ++index)
        left += atomic_load(&shared->futexes.waiters[index].pid) == 3;
    CHECK_EQ(left, 0);
    CHECK_EQ(wake_on(&parent, &view_b[7], 1), 0);

    // The cases within this process come after the last fork: a process that has had threads and
    // forks one which starts threads is beyond ThreadSanitizer (CFLAGS=-fsanitize=thread).
    // A timed wait on a shared key times out, and leaves its record free.
    int64_t timeout[2] = {0, 20 * MS};
    memcpy(&private_words[8], timeout, sizeof(timeout));
    CHECK_EQ(futex_call(&parent, &view_b[6], KERNEL_FUTEX_WAIT, 0, (uintptr_t)&private_words[8], NULL, 0),
             -LINUX_ETIMEDOUT);
    CHECK(!queued(&parent.table, PARENT));

    // Parked, the same: its timeout stays the one it began with, and its record goes free.
    park_rounds = 0;
    int64_t began = kernel_clock_monotonic_ns();
    CHECK_EQ(parked_call(&parent, &view_b[6], 0, (uintptr_t)&private_words[8]), -LINUX_ETIMEDOUT);
    int64_t waited = kernel_clock_monotonic_ns() - began;
    CHECK(waited >= 20 * MS && waited < 500 * MS);
    CHECK(park_rounds > 0);
    CHECK(!queued(&parent.table, PARENT));

    // A signal ends a parked one with EINTR, and its record goes free.
    view_b[9] = 0;
    pthread_t parked;
    pthread_create(&parked, NULL, parked_waiter, &parent);
    wait_until_queued(&parent.table, PARENT);
    kernel_signal_queue_post(&park_task.pending, &(LinuxSignalfdSiginfo){.ssi_signo = 10, .ssi_code = LINUX_SI_TKILL});
    kernel_task_interrupt(&park_task);
    void *ended;
    pthread_join(parked, &ended);
    CHECK_EQ((intptr_t)ended, -LINUX_EINTR);
    CHECK(!queued(&parent.table, PARENT));
    LinuxSignalfdSiginfo taken;
    kernel_signal_queue_take(&park_task.pending, UINT64_MAX, &taken);

    // A requeue from a private key to a shared one wakes the waiter it would have moved.
    pthread_t thread;
    private_words[0] = 0;
    pthread_create(&thread, NULL, private_waiter, &parent);
    while (!kernel_futex_has_waiter_in_range(&parent.futex, (uintptr_t)&private_words[0], 4)) usleep(1000);
    CHECK_EQ(futex_call(&parent, &private_words[0], KERNEL_FUTEX_CMP_REQUEUE, 0, 1, &view_b[5], 0), 1);
    void *result;
    pthread_join(thread, &result);
    CHECK_EQ((intptr_t)result, 0);

    // Without a free record a waiter returns as if woken within a millisecond or so; the caller
    // looks at its word and waits again.
    for (int index = 0; index < KERNEL_SHARED_FUTEX_WAITERS; ++index) atomic_store(&shared->futexes.waiters[index].pid, 4);
    int64_t started = kernel_clock_monotonic_ns();
    CHECK_EQ(wait_on(&parent, &view_b[8], 0), 0);
    CHECK(kernel_clock_monotonic_ns() - started < 500 * MS);
    started = kernel_clock_monotonic_ns();
    CHECK_EQ(parked_call(&parent, &view_b[8], 0, 0), 0);
    CHECK(kernel_clock_monotonic_ns() - started < 500 * MS);
    kernel_futex_shared_process_gone(&parent.futexes, 4);
    CHECK_EQ(atomic_load(&shared->futexes.waiters[0].pid), 0);
    process_close(&parent);
    kernel_park_release(&park_task);
}

int main(void) {
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int fd = memfd_create("shared-futex", 0);
    if (shared == MAP_FAILED || fd < 0 || ftruncate(fd, PAGE)) return 1;
    view_a = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    view_b = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view_a == MAP_FAILED || view_b == MAP_FAILED) return 1;
    memset(shared, 0, sizeof(*shared));
    kernel_ptable_format(&shared->records);
    kernel_object_table_format(&shared->objects);
    check_objects();
    check_inflight_descriptions();
    check_writable_mapping_holds();
    indexed_object_holds();
    Process process;
    process_open(&process, PARENT, view_b, (KernelObjectId){0, 0});
    KernelObjectKey key = kernel_object_tmpfs_key(42);
    KernelObjectId object;
    CHECK_EQ(kernel_object_get(&process.objects, &key, &object), 0);
    process_close(&process);
    check_keys(object);
    check_processes(object);
    return check_result();
}
