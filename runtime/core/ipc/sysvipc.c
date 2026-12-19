// System V IPC as objects of the instance (sysvipc.h, refactor/28-sysv-ipc.md). Linux's ipc/msg.c,
// ipc/sem.c and ipc/shm.c are the specification: the order of the checks, the errors, what each
// command reports.

#include "core/ipc/sysvipc.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/event/waiter.h"
#include "core/fd/fd_table.h"
#include "core/fs/tmpfs.h"
#include "core/guest.h"
#include "core/instance/instance.h"
#include "core/instance/object.h"
#include "core/mm/mm.h"
#include "core/snapshot/snapshot.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    IPC_PRIVATE = 0,
    IPC_CREAT = 01000,
    IPC_EXCL = 02000,
    IPC_NOWAIT = 04000,
    IPC_RMID = 0,
    IPC_SET = 1,
    IPC_STAT = 2,
    IPC_INFO = 3,
    IPC_64 = 0x100,
    MODE_BITS = 0777, // S_IRWXUGO

    MSG_STAT = 11,
    MSG_INFO = 12,
    MSG_STAT_ANY = 13,
    MSG_NOERROR = 010000,
    MSG_EXCEPT = 020000,
    MSG_COPY = 040000,

    SEM_UNDO = 0x1000,
    GETPID = 11,
    GETVAL = 12,
    GETALL = 13,
    GETNCNT = 14,
    GETZCNT = 15,
    SETVAL = 16,
    SETALL = 17,
    SEM_STAT = 18,
    SEM_INFO = 19,
    SEM_STAT_ANY = 20,

    SHM_RDONLY = 010000,
    SHM_RND = 020000,
    SHM_REMAP = 040000,
    SHM_EXEC = 0100000,
    SHM_LOCK = 11,
    SHM_UNLOCK = 12,
    SHM_STAT = 13,
    SHM_INFO = 14,
    SHM_STAT_ANY = 15,
    SHM_DEST = 01000,   // a mode bit: removed, waiting for its last detach
    SHM_LOCKED = 02000, // a mode bit: SHM_LOCK

    MAX_INDEX_BITS = 15, // IPCMNI_SHIFT
};

// Linux's mmap flags and protections, which shmat asks of HostMem.map_file (core/host.h).
enum {
    PROT_READ_ = 1, PROT_WRITE_ = 2, PROT_EXEC_ = 4,
    MAP_SHARED_ = 1, MAP_FIXED_ = 0x10, MAP_FIXED_NOREPLACE_ = 0x100000,
};

// The structures IPC_INFO and the *_INFO commands fill.
typedef struct {
    int32_t msgpool, msgmap, msgmax, msgmnb, msgmni, msgssz, msgtql;
    uint16_t msgseg;
} LinuxMsginfo;

typedef struct {
    int32_t semmap, semmni, semmns, semmnu, semmsl, semopm, semume, semusz, semvmx, semaem;
} LinuxSeminfo;

typedef struct {
    uint64_t shmmax, shmmin, shmmni, shmseg, shmall, unused[4];
} LinuxShminfo64;

typedef struct {
    int32_t used_ids;
    int32_t pad;
    uint64_t shm_tot, shm_rss, shm_swp, swap_attempts, swap_successes;
} LinuxShmInfo;

typedef struct {
    uint16_t sem_num;
    int16_t sem_op;
    int16_t sem_flg;
} LinuxSembuf;

_Static_assert(sizeof(LinuxIpcPerm) == 48, "Linux ipc64_perm");
_Static_assert(sizeof(LinuxMsqidDs) == 120, "Linux msqid64_ds");
_Static_assert(sizeof(LinuxSemidDs) == 88, "Linux semid64_ds");
_Static_assert(sizeof(LinuxShmidDs) == 112, "Linux shmid64_ds");
_Static_assert(sizeof(LinuxMsginfo) == 32, "Linux msginfo");
_Static_assert(sizeof(LinuxSeminfo) == 40, "Linux seminfo");
_Static_assert(sizeof(LinuxShminfo64) == 72, "Linux shminfo64");
_Static_assert(sizeof(LinuxShmInfo) == 48, "Linux shm_info");
_Static_assert(sizeof(LinuxSembuf) == 6, "Linux sembuf");
_Static_assert(KERNEL_SYSV_MSGMNI <= 1 << MAX_INDEX_BITS && KERNEL_SYSV_SEMMNI <= 1 << MAX_INDEX_BITS,
               "an index fits in an id");

// ---- The buddy allocator ----------------------------------------------------------------------------

static unsigned order_of(uint32_t count) {
    unsigned order = 0;
    while ((UINT32_C(1) << order) < count) ++order;
    return order;
}

static void buddy_push(KernelSysvBuddy *buddy, KernelSysvBuddyUnit *unit, uint32_t first, unsigned order) {
    KernelSysvBuddyUnit *block = &unit[first];
    block->order = (uint8_t)order;
    block->free = 1;
    block->prev = 0;
    block->next = buddy->heads[order];
    if (block->next) unit[block->next - 1].prev = first + 1;
    buddy->heads[order] = first + 1;
}

static void buddy_unlink(KernelSysvBuddy *buddy, KernelSysvBuddyUnit *unit, uint32_t first) {
    KernelSysvBuddyUnit *block = &unit[first];
    if (block->prev) unit[block->prev - 1].next = block->next;
    else buddy->heads[block->order] = block->next;
    if (block->next) unit[block->next - 1].prev = block->prev;
    block->free = 0;
    block->next = block->prev = 0;
}

void kernel_sysv_buddy_format(KernelSysvBuddy *buddy, KernelSysvBuddyUnit *unit, uint32_t units) {
    memset(buddy, 0, sizeof(*buddy));
    buddy->units = units;
    buddy_push(buddy, unit, 0, order_of(units));
}

int64_t kernel_sysv_buddy_alloc(KernelSysvBuddy *buddy, KernelSysvBuddyUnit *unit, uint32_t count) {
    if (!count || count > buddy->units) return -1;
    unsigned want = order_of(count), order = want;
    while (order < KERNEL_SYSV_BUDDY_ORDERS && !buddy->heads[order]) ++order;
    if (order >= KERNEL_SYSV_BUDDY_ORDERS) return -1;
    uint32_t first = buddy->heads[order] - 1;
    buddy_unlink(buddy, unit, first);
    while (order > want) { // the upper halves go back as free blocks of the orders below
        --order;
        buddy_push(buddy, unit, first + (UINT32_C(1) << order), order);
    }
    unit[first].order = (uint8_t)want;
    return first;
}

void kernel_sysv_buddy_free(KernelSysvBuddy *buddy, KernelSysvBuddyUnit *unit, uint32_t first, uint32_t count) {
    unsigned order = order_of(count), top = order_of(buddy->units);
    while (order < top) {
        uint32_t mate = first ^ (UINT32_C(1) << order);
        if (!unit[mate].free || unit[mate].order != order) break;
        buddy_unlink(buddy, unit, mate);
        if (mate < first) first = mate;
        ++order;
    }
    buddy_push(buddy, unit, first, order);
}

// ---- The area -------------------------------------------------------------------------------------

void kernel_sysv_format(KernelSysvArea *area) {
    area->magic = KERNEL_SYSV_MAGIC;
    area->version = KERNEL_SYSV_VERSION;
    area->size = (uint32_t)(sizeof(*area) > UINT32_MAX ? UINT32_MAX : sizeof(*area));
    kernel_sysv_buddy_format(&area->sem_buddy, area->sem_units, KERNEL_SYSV_SEMS);
    kernel_sysv_buddy_format(&area->undo_buddy, area->undo_units, KERNEL_SYSV_UNDO_VALUES);
}

int kernel_sysv_check(const KernelSysvArea *area) {
    return area->magic == KERNEL_SYSV_MAGIC && area->version == KERNEL_SYSV_VERSION &&
                   area->size == (uint32_t)(sizeof(*area) > UINT32_MAX ? UINT32_MAX : sizeof(*area))
               ? 0
               : -LINUX_EINVAL;
}

// Where a process finds the records: its instance's, or, without an instance's shared memory, its
// own (made at the first call; its wake-ups stay in the process).
typedef struct {
    KernelSysvArea *area;
    Instance *instance; // NULL for the process's own records
    KernelProcessTable *table;
    KernelWake *wake;
} Space;

static struct {
    KernelMutex lock;
    _Atomic int ready;
    KernelSysvArea *area;
    KernelWake wake;
} own;

static int space_of(Instance *instance, Space *space) {
    if (instance && instance->sysv) {
        *space = (Space){.area = instance->sysv, .instance = instance, .table = instance->processes,
                         .wake = instance->wake};
        return 0;
    }
    if (!atomic_load_explicit(&own.ready, memory_order_acquire)) {
        static _Atomic int claimed;
        if (atomic_exchange(&claimed, 1)) {
            while (!atomic_load_explicit(&own.ready, memory_order_acquire)) {
            }
        } else {
            KernelSysvArea *area = calloc(1, sizeof(*area));
            if (!area) {
                atomic_store(&claimed, 0);
                return -LINUX_ENOMEM;
            }
            kernel_sysv_format(area);
            kernel_mutex_init(&own.lock);
            kernel_wake_init(&own.wake, NULL, NULL, NULL, NULL);
            own.area = area;
            atomic_store_explicit(&own.ready, 1, memory_order_release);
        }
    }
    *space = (Space){.area = own.area, .wake = &own.wake};
    return 0;
}

static void lock(const Space *space) {
    if (space->table) kernel_ptable_lock_word(space->table, &space->area->lock);
    else kernel_mutex_lock(&own.lock);
}

static void unlock(const Space *space) {
    if (space->table) kernel_ptable_unlock_word(&space->area->lock);
    else kernel_mutex_unlock(&own.lock);
}

enum { KIND_QUEUE, KIND_SET, KIND_SEGMENT };

static KernelWakePoint *point_of(const Space *space, unsigned kind, uint32_t index) {
    return &space->area->wakes[(index * 3 + kind) % KERNEL_SYSV_WAKES];
}

// What a sleeper of `kind` `index` waits for changed. With the lock released.
static void notify(const Space *space, unsigned kind, uint32_t index) {
    kernel_wake_notify(space->wake, point_of(space, kind, index), GUEST_EVENT_IN);
}

static int32_t pid_of(const KernelTask *task) { return task && task->process ? task->process->pid : 0; }

// One thread's sleep on an object's wake point: watched before the first look, so that a change
// between the look and the sleep is not missed (core/event/wake.h).
//
// Where the call may park (core/event/park.h), the sleep is on the heap and waits through the
// park's wait, added to its watch before the first look as a sleeping waiter is. Instead of
// sleeping the call parks, and runs again from the start once woken: these calls look at what they
// wait for afresh each time. The park keeps the sleep until then, and with it semop's GETNCNT or
// GETZCNT record, which counts the parked thread meanwhile. The record is the instance's: only the
// process that made it lets it go (a fork's child lets go of its other threads' parked calls).
typedef struct {
    KernelWakeWatch watch;
    KernelWaiter waiter; // sleeping: on `blocker`
    KernelThreadBlocker blocker;
    KernelWakePoint *point;
    Space space;
    KernelParkWait *wait; // parking: the park's wait on `watch`
    int parked;           // the park keeps it (sleep_wait returned KERNEL_PARK)
    uint32_t record;      // semop's waiters[] record (index + 1) while parked, 0 for none
    int32_t pid;          // the process that made it
} SysvSleep;

// The park lets go of a parked sleep: its record, if the process is the one that made it; its
// watch; itself.
static void sleep_release(void *object) {
    SysvSleep *sleeper = object;
    const Space *space = &sleeper->space;
    if (sleeper->record && (!space->table || space->table->self == sleeper->pid)) {
        lock(space);
        KernelSysvWaiter *record = &space->area->waiters[sleeper->record - 1];
        if (record->pid == sleeper->pid) record->set = 0;
        unlock(space);
    }
    kernel_wake_unwatch(space->wake, &sleeper->watch);
    free(sleeper);
}

// The sleep of `task`'s call, `stack` where it sleeps.
static SysvSleep *sleep_begin(const Space *space, KernelTask *task, SysvSleep *stack, unsigned kind, uint32_t index) {
    SysvSleep *sleeper = stack;
    KernelParkWait *wait = NULL;
    if (task && kernel_park_may(task)) {
        SysvSleep *heap = calloc(1, sizeof(*heap));
        wait = heap ? kernel_park_reserve(task, 1) : NULL;
        if (wait) sleeper = heap;
        else free(heap); // short of memory: it sleeps
    }
    *sleeper = (SysvSleep){.point = point_of(space, kind, index), .space = *space, .wait = wait,
                           .pid = pid_of(task)};
    // On the stack, the call's own; a parked sleep's outlives the call (kernel_park_reserve).
    if (sleeper == stack) kernel_wake_watch_call(space->wake, &sleeper->watch, sleeper->point);
    else kernel_wake_watch(space->wake, &sleeper->watch, sleeper->point);
    if (wait) {
        wait->queue = &sleeper->watch.queue;
        wait->waiter.interest_mask = GUEST_EVENT_IN;
        kernel_wq_add(wait->queue, &wait->waiter);
        return sleeper;
    }
    kernel_blocker_init(&sleeper->blocker);
    sleeper->waiter = (KernelWaiter){.blocker = &sleeper->blocker, .interest_mask = GUEST_EVENT_IN};
    kernel_wq_add(&sleeper->watch.queue, &sleeper->waiter);
    return sleeper;
}

// Before each look at what the sleeper waits for. A parking one looks once: the park's blocker
// was reset when its wait was reserved.
static void sleep_arm(const Space *space, SysvSleep *sleeper) {
    if (!sleeper->wait) kernel_blocker_reset(&sleeper->blocker);
    kernel_wake_arm(space->wake, sleeper->point);
}

// Sleeps until woken (0), `deadline` (monotonic; -1 for none: -EAGAIN after it, as semtimedop
// says) or a signal (-EINTR: these calls are never restarted, signal(7)). The task's locks go
// meanwhile. A parking one parks instead (KERNEL_PARK), with semop's `record` (0 for none).
static int64_t sleep_wait(SysvSleep *sleeper, KernelTask *task, int64_t deadline, uint32_t record) {
    if (sleeper->wait) {
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
        int64_t result = kernel_park_hold(task, 1, 0, NULL, deadline);
        if (result != KERNEL_PARK) return result;
        sleeper->wait->kept = sleeper;
        sleeper->wait->release = sleep_release;
        sleeper->parked = 1;
        sleeper->record = record;
        return KERNEL_PARK;
    }
    kernel_block_begin(task);
    int result = kernel_blocker_wait_interruptible(&sleeper->blocker, deadline);
    kernel_block_end(task);
    return result == -LINUX_ETIMEDOUT ? -LINUX_EAGAIN : result;
}

// `stack` is the caller's, which sleep_begin used when the sleep does not park.
static void sleep_end(const Space *space, SysvSleep *sleeper, const SysvSleep *stack) {
    if (sleeper->parked) return; // the park lets go of it
    if (sleeper->wait) {
        assert(sleeper != stack); // only a sleep on the heap has a park's wait
        (void)stack;
        kernel_park_drop(sleeper->wait, 1);
        kernel_wake_unwatch(space->wake, &sleeper->watch);
        free(sleeper);
        return;
    }
    kernel_wq_remove(&sleeper->watch.queue, &sleeper->waiter);
    kernel_wake_unwatch(space->wake, &sleeper->watch);
    kernel_blocker_destroy(&sleeper->blocker);
}

static int64_t now_seconds(void) { return kernel_clock_realtime_ns() / 1000000000; }


// ---- Permissions (ipc/util.c) -------------------------------------------------------------------------

// ipcperms: may the caller use an object as `flag` asks (its low nine bits)?
static int permitted(const LinuxIpcPerm *perm, unsigned flag) {
    const KernelCredentials *cred = kernel_cred_current();
    unsigned requested = (flag >> 6 | flag >> 3 | flag) & 7, granted = perm->mode;
    if (cred->euid == perm->cuid || cred->euid == perm->uid) granted >>= 6;
    else if (kernel_cred_in_group(cred, perm->cgid) || kernel_cred_in_group(cred, perm->gid)) granted >>= 3;
    if (requested & ~granted & 7 && !kernel_cred_capable(cred, KERNEL_CAP_IPC_OWNER)) return -LINUX_EACCES;
    return 0;
}

// IPC_SET and IPC_RMID: the owner, the creator, or CAP_SYS_ADMIN.
static int owner(const LinuxIpcPerm *perm) {
    const KernelCredentials *cred = kernel_cred_current();
    return cred->euid == perm->uid || cred->euid == perm->cuid || kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN)
               ? 0
               : -LINUX_EPERM;
}

static void new_perm(LinuxIpcPerm *perm, int32_t key, unsigned flags, uint16_t seq) {
    const KernelCredentials *cred = kernel_cred_current();
    memset(perm, 0, sizeof(*perm));
    perm->key = key;
    perm->uid = perm->cuid = cred->euid;
    perm->gid = perm->cgid = cred->egid;
    perm->mode = flags & MODE_BITS;
    perm->seq = seq;
}

static void set_perm(LinuxIpcPerm *perm, const LinuxIpcPerm *in) {
    perm->uid = in->uid;
    perm->gid = in->gid;
    perm->mode = (perm->mode & ~(uint32_t)MODE_BITS) | (in->mode & MODE_BITS);
}

// The index an id names, or -1.
static int64_t index_of(int32_t id, uint32_t count) {
    if (id < 0) return -1;
    uint32_t index = (uint32_t)id & ((1u << MAX_INDEX_BITS) - 1);
    return index < count ? (int64_t)index : -1;
}

static uint16_t seq_of(int32_t id) { return (uint16_t)((uint32_t)id >> MAX_INDEX_BITS); }

// The lowest free record of a kind (Linux's idr_alloc), now in use; -1 when all are.
static int64_t claim_index(uint64_t *bits, uint32_t count) {
    for (uint32_t word = 0; word * 64 < count; ++word) {
        if (!~bits[word]) continue;
        uint32_t index = word * 64 + (uint32_t)__builtin_ctzll(~bits[word]);
        if (index >= count) break;
        bits[word] |= UINT64_C(1) << (index % 64);
        return index;
    }
    return -1;
}

static void release_index(uint64_t *bits, uint32_t index) { bits[index / 64] &= ~(UINT64_C(1) << (index % 64)); }

// The highest index in use, for the *_INFO commands (ipc_get_maxidx), 0 when none.
static int64_t top_index(const uint64_t *bits, uint32_t count) {
    for (uint32_t word = (count + 63) / 64; word-- > 0;)
        if (bits[word]) return word * 64 + 63 - __builtin_clzll(bits[word]);
    return 0;
}

static uint16_t next_seq(uint16_t *seq) {
    uint16_t value = *seq;
    *seq = (uint16_t)((value + 1) & 0xffff);
    return value;
}

// ---- Message queues (ipc/msg.c) -------------------------------------------------------------------------

static KernelSysvQueue *queue_of(const Space *space, int32_t id) {
    int64_t index = index_of(id, KERNEL_SYSV_MSGMNI);
    if (index < 0) return NULL;
    KernelSysvQueue *queue = &space->area->queues[index];
    return queue->used && queue->ds.msg_perm.seq == seq_of(id) ? queue : NULL;
}

static uint32_t queue_index(const Space *space, const KernelSysvQueue *queue) {
    return (uint32_t)(queue - space->area->queues);
}

static void free_units(KernelSysvArea *area, uint32_t first) {
    while (first) {
        uint32_t next = area->unit_next[first - 1];
        area->unit_next[first - 1] = area->free_unit;
        area->free_unit = first;
        first = next;
    }
}

static uint32_t take_unit(KernelSysvArea *area) {
    uint32_t unit = area->free_unit;
    if (unit) area->free_unit = area->unit_next[unit - 1];
    else if (area->units_used < KERNEL_SYSV_UNITS) unit = ++area->units_used;
    if (unit) area->unit_next[unit - 1] = 0;
    return unit;
}

// A message of `size` bytes of `text`, not yet on a queue (index + 1), or 0 when the pools are full.
static uint32_t message_new(KernelSysvArea *area, int64_t type, const unsigned char *text, uint32_t size) {
    uint32_t index = area->free_message;
    if (index) area->free_message = area->messages[index - 1].next;
    else if (area->messages_used < KERNEL_SYSV_MESSAGES) index = ++area->messages_used;
    if (!index) return 0;
    KernelSysvMessage *message = &area->messages[index - 1];
    *message = (KernelSysvMessage){.type = type, .size = size};
    uint32_t *link = &message->first;
    for (uint32_t done = 0; done < size; done += KERNEL_SYSV_UNIT) {
        uint32_t unit = take_unit(area);
        if (!unit) {
            free_units(area, message->first);
            message->next = area->free_message;
            area->free_message = index;
            return 0;
        }
        uint32_t count = size - done < KERNEL_SYSV_UNIT ? size - done : KERNEL_SYSV_UNIT;
        memcpy(area->units[unit - 1], text + done, count);
        *link = unit;
        link = &area->unit_next[unit - 1];
    }
    return index;
}

static void message_read(const KernelSysvArea *area, const KernelSysvMessage *message, unsigned char *out,
                         uint32_t size) {
    uint32_t unit = message->first;
    for (uint32_t done = 0; done < size && unit; done += KERNEL_SYSV_UNIT, unit = area->unit_next[unit - 1])
        memcpy(out + done, area->units[unit - 1], size - done < KERNEL_SYSV_UNIT ? size - done : KERNEL_SYSV_UNIT);
}

static void message_free(KernelSysvArea *area, uint32_t index) {
    KernelSysvMessage *message = &area->messages[index - 1];
    free_units(area, message->first);
    message->first = 0;
    message->next = area->free_message;
    area->free_message = index;
}

static int64_t msgget(const Space *space, int32_t key, int32_t flags) {
    KernelSysvArea *area = space->area;
    lock(space);
    if (key != IPC_PRIVATE)
        for (uint32_t i = 0; i < area->queues_used; ++i) {
            KernelSysvQueue *queue = &area->queues[i];
            if (!queue->used || queue->ds.msg_perm.key != key) continue;
            int64_t result = (flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)
                                 ? -LINUX_EEXIST
                                 : permitted(&queue->ds.msg_perm, (unsigned)flags);
            if (!result) result = kernel_sysv_id(i, queue->ds.msg_perm.seq);
            unlock(space);
            return result;
        }
    if (key != IPC_PRIVATE && !(flags & IPC_CREAT)) {
        unlock(space);
        return -LINUX_ENOENT;
    }
    int64_t index = claim_index(area->queue_bits, KERNEL_SYSV_MSGMNI);
    if (index < 0) {
        unlock(space);
        return -LINUX_ENOSPC;
    }
    KernelSysvQueue *queue = &area->queues[index];
    memset(queue, 0, sizeof(*queue));
    queue->used = 1;
    new_perm(&queue->ds.msg_perm, key, (unsigned)flags, next_seq(&area->queue_seq));
    queue->ds.msg_ctime = now_seconds();
    queue->ds.msg_qbytes = KERNEL_SYSV_MSGMNB;
    if ((uint32_t)index >= area->queues_used) area->queues_used = (uint32_t)index + 1;
    ++area->queues_in_use;
    int32_t id = kernel_sysv_id((uint32_t)index, queue->ds.msg_perm.seq);
    unlock(space);
    return id;
}

static void queue_remove(KernelSysvArea *area, KernelSysvQueue *queue) {
    for (uint32_t message = queue->first; message;) {
        uint32_t next = area->messages[message - 1].next;
        area->message_bytes -= area->messages[message - 1].size;
        --area->messages_in_use;
        message_free(area, message);
        message = next;
    }
    queue->used = 0;
    queue->first = queue->last = 0;
    release_index(area->queue_bits, (uint32_t)(queue - area->queues));
    --area->queues_in_use;
}

static int64_t msgctl(const Space *space, const GuestMemory *memory, int32_t id, int cmd, uint64_t buffer) {
    KernelSysvArea *area = space->area;
    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == MSG_INFO) {
        LinuxMsginfo info = {.msgpool = KERNEL_SYSV_MSGMNI * KERNEL_SYSV_MSGMNB / 1024,
                             .msgmap = KERNEL_SYSV_MSGMNB, .msgmax = KERNEL_SYSV_MSGMAX,
                             .msgmnb = KERNEL_SYSV_MSGMNB, .msgmni = KERNEL_SYSV_MSGMNI, .msgssz = 16,
                             .msgtql = KERNEL_SYSV_MSGMNB, .msgseg = 0xffff};
        lock(space);
        if (cmd == MSG_INFO) {
            info.msgpool = (int32_t)area->queues_in_use;
            info.msgmap = (int32_t)area->messages_in_use;
            info.msgtql = (int32_t)area->message_bytes;
        }
        int64_t top = top_index(area->queue_bits, KERNEL_SYSV_MSGMNI);
        unlock(space);
        return guest_copy_out(memory, buffer, &info, sizeof(info)) ? -LINUX_EFAULT : top;
    }
    if (cmd == IPC_STAT || cmd == MSG_STAT || cmd == MSG_STAT_ANY) {
        lock(space);
        KernelSysvQueue *queue = NULL;
        if (cmd == IPC_STAT) queue = queue_of(space, id);
        else if (id >= 0 && (uint32_t)id < KERNEL_SYSV_MSGMNI && area->queues[id].used) queue = &area->queues[id];
        int64_t result = !queue                 ? -LINUX_EINVAL
                         : cmd == MSG_STAT_ANY ? 0
                                               : permitted(&queue->ds.msg_perm, 0444);
        LinuxMsqidDs ds;
        if (!result) {
            ds = queue->ds;
            if (cmd != IPC_STAT) result = kernel_sysv_id(queue_index(space, queue), queue->ds.msg_perm.seq);
        }
        unlock(space);
        if (result < 0) return result;
        return guest_copy_out(memory, buffer, &ds, sizeof(ds)) ? -LINUX_EFAULT : result;
    }
    if (cmd != IPC_SET && cmd != IPC_RMID) return -LINUX_EINVAL;
    LinuxMsqidDs in;
    if (cmd == IPC_SET && guest_copy_in(memory, buffer, &in, sizeof(in))) return -LINUX_EFAULT;
    lock(space);
    KernelSysvQueue *queue = queue_of(space, id);
    int64_t result = queue ? owner(&queue->ds.msg_perm) : -LINUX_EINVAL;
    uint32_t index = queue ? queue_index(space, queue) : 0;
    if (!result && cmd == IPC_SET) {
        if (in.msg_qbytes > KERNEL_SYSV_MSGMNB && !kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_RESOURCE))
            result = -LINUX_EPERM;
        else {
            queue->ds.msg_qbytes = in.msg_qbytes;
            set_perm(&queue->ds.msg_perm, &in.msg_perm);
            queue->ds.msg_ctime = now_seconds();
        }
    } else if (!result) {
        queue_remove(area, queue);
    }
    unlock(space);
    if (!result) notify(space, KIND_QUEUE, index); // senders may fit now; sleepers of a removed queue leave
    return result;
}

static int64_t msgsnd(const Space *space, KernelTask *task, const GuestMemory *memory, int32_t id, uint64_t pointer,
                      uint64_t size, int flags) {
    if (size > KERNEL_SYSV_MSGMAX || (int64_t)size < 0 || id < 0) return -LINUX_EINVAL;
    int64_t type;
    if (guest_copy_in(memory, pointer, &type, sizeof(type))) return -LINUX_EFAULT;
    if (type < 1) return -LINUX_EINVAL;
    unsigned char text[KERNEL_SYSV_MSGMAX];
    if (size && guest_copy_in(memory, pointer + sizeof(type), text, size)) return -LINUX_EFAULT;
    KernelSysvArea *area = space->area;
    int64_t index = index_of(id, KERNEL_SYSV_MSGMNI);
    SysvSleep stack, *sleeper = sleep_begin(space, task, &stack, KIND_QUEUE, index < 0 ? 0 : (uint32_t)index);
    int64_t result;
    for (int first = !kernel_park_again(task);; first = 0) {
        sleep_arm(space, sleeper);
        lock(space);
        KernelSysvQueue *queue = queue_of(space, id);
        if (!queue) {
            result = first ? -LINUX_EINVAL : -LINUX_EIDRM;
            break;
        }
        if ((result = permitted(&queue->ds.msg_perm, 0222))) break;
        uint32_t message = 0;
        if (size + queue->ds.msg_cbytes <= queue->ds.msg_qbytes && queue->ds.msg_qnum + 1 <= queue->ds.msg_qbytes)
            message = message_new(area, type, text, (uint32_t)size);
        if (message) {
            if (queue->last) area->messages[queue->last - 1].next = message;
            else queue->first = message;
            queue->last = message;
            queue->ds.msg_cbytes += size;
            ++queue->ds.msg_qnum;
            queue->ds.msg_lspid = pid_of(task);
            queue->ds.msg_stime = now_seconds();
            ++area->messages_in_use;
            area->message_bytes += size;
            unlock(space);
            notify(space, KIND_QUEUE, (uint32_t)index);
            result = 0;
            goto done;
        }
        if (flags & IPC_NOWAIT) {
            result = -LINUX_EAGAIN;
            break;
        }
        unlock(space);
        if ((result = sleep_wait(sleeper, task, -1, 0))) goto done;
    }
    unlock(space);
done:
    sleep_end(space, sleeper, &stack);
    return result;
}

// The message msgrcv takes: the first (msgtyp 0), the first of type msgtyp (or, MSG_EXCEPT, of
// another type), the first of the lowest type up to -msgtyp; with MSG_COPY, the msgtyp-th.
static uint32_t pick_message(const KernelSysvArea *area, const KernelSysvQueue *queue, int64_t type, int flags,
                             uint32_t *before) {
    uint32_t best = 0, best_before = 0, previous = 0;
    int64_t number = 0;
    for (uint32_t message = queue->first; message; previous = message, message = area->messages[message - 1].next) {
        int64_t its = area->messages[message - 1].type;
        int take;
        if (flags & MSG_COPY) take = number++ == type;
        else if (type == 0) take = 1;
        else if (type > 0) take = (flags & MSG_EXCEPT) ? its != type : its == type;
        else take = its <= -type && (!best || its < area->messages[best - 1].type);
        if (!take) continue;
        best = message;
        best_before = previous;
        if (type >= 0 || (flags & MSG_COPY) || its == 1) break; // nothing lower than 1 can come
    }
    *before = best_before;
    return best;
}

static int64_t msgrcv(const Space *space, KernelTask *task, const GuestMemory *memory, int32_t id, uint64_t pointer,
                      uint64_t size, int64_t type, int flags) {
    if (id < 0 || (int64_t)size < 0) return -LINUX_EINVAL;
    if ((flags & MSG_COPY) && ((flags & MSG_EXCEPT) || !(flags & IPC_NOWAIT))) return -LINUX_EINVAL;
    if ((flags & MSG_COPY) && type < 0) return -LINUX_ENOMSG;
    KernelSysvArea *area = space->area;
    int64_t index = index_of(id, KERNEL_SYSV_MSGMNI);
    unsigned char text[KERNEL_SYSV_MSGMAX];
    int64_t got_type = 0;
    uint32_t got = 0;
    SysvSleep stack, *sleeper = sleep_begin(space, task, &stack, KIND_QUEUE, index < 0 ? 0 : (uint32_t)index);
    int64_t result;
    for (int first = !kernel_park_again(task);; first = 0) {
        sleep_arm(space, sleeper);
        lock(space);
        KernelSysvQueue *queue = queue_of(space, id);
        if (!queue) {
            result = first ? -LINUX_EINVAL : -LINUX_EIDRM;
            break;
        }
        if ((result = permitted(&queue->ds.msg_perm, 0444))) break;
        uint32_t before, message = pick_message(area, queue, type, flags, &before);
        if (message) {
            KernelSysvMessage *found = &area->messages[message - 1];
            if (found->size > size && !(flags & MSG_NOERROR)) {
                result = -LINUX_E2BIG;
                break;
            }
            got = found->size < size ? found->size : (uint32_t)size;
            got_type = found->type;
            message_read(area, found, text, got);
            if (!(flags & MSG_COPY)) {
                if (before) area->messages[before - 1].next = found->next;
                else queue->first = found->next;
                if (queue->last == message) queue->last = before;
                queue->ds.msg_cbytes -= found->size;
                --queue->ds.msg_qnum;
                queue->ds.msg_lrpid = pid_of(task);
                queue->ds.msg_rtime = now_seconds();
                --area->messages_in_use;
                area->message_bytes -= found->size;
                message_free(area, message);
            }
            unlock(space);
            if (!(flags & MSG_COPY)) notify(space, KIND_QUEUE, (uint32_t)index);
            result = guest_copy_out(memory, pointer, &got_type, sizeof(got_type)) ||
                             (got && guest_copy_out(memory, pointer + sizeof(got_type), text, got))
                         ? -LINUX_EFAULT
                         : (int64_t)got;
            goto done;
        }
        if (flags & IPC_NOWAIT) {
            result = -LINUX_ENOMSG;
            break;
        }
        unlock(space);
        if ((result = sleep_wait(sleeper, task, -1, 0))) goto done;
    }
    unlock(space);
done:
    sleep_end(space, sleeper, &stack);
    return result;
}

// ---- Semaphores (ipc/sem.c) ---------------------------------------------------------------------------

static KernelSysvSet *set_of(const Space *space, int32_t id) {
    int64_t index = index_of(id, KERNEL_SYSV_SEMMNI);
    if (index < 0) return NULL;
    KernelSysvSet *set = &space->area->sets[index];
    return set->used && set->ds.sem_perm.seq == seq_of(id) ? set : NULL;
}

static uint32_t set_index(const Space *space, const KernelSysvSet *set) {
    return (uint32_t)(set - space->area->sets);
}

static int64_t semget(const Space *space, int32_t key, int32_t nsems, int32_t flags) {
    if (nsems < 0 || nsems > KERNEL_SYSV_SEMMSL) return -LINUX_EINVAL;
    KernelSysvArea *area = space->area;
    lock(space);
    if (key != IPC_PRIVATE)
        for (uint32_t i = 0; i < area->sets_used; ++i) {
            KernelSysvSet *set = &area->sets[i];
            if (!set->used || set->ds.sem_perm.key != key) continue;
            int64_t result = (flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)
                                 ? -LINUX_EEXIST
                                 : permitted(&set->ds.sem_perm, (unsigned)flags);
            if (!result && (uint64_t)nsems > set->ds.sem_nsems) result = -LINUX_EINVAL;
            if (!result) result = kernel_sysv_id(i, set->ds.sem_perm.seq);
            unlock(space);
            return result;
        }
    int64_t result = key != IPC_PRIVATE && !(flags & IPC_CREAT) ? -LINUX_ENOENT : !nsems ? -LINUX_EINVAL : 0;
    int64_t index = result ? -1 : claim_index(area->set_bits, KERNEL_SYSV_SEMMNI);
    int64_t base = index < 0 ? -1 : kernel_sysv_buddy_alloc(&area->sem_buddy, area->sem_units, (uint32_t)nsems);
    if (!result && base < 0) result = -LINUX_ENOSPC;
    if (result) {
        if (index >= 0) release_index(area->set_bits, (uint32_t)index);
        unlock(space);
        return result;
    }
    KernelSysvSet *set = &area->sets[index];
    memset(set, 0, sizeof(*set));
    set->used = 1;
    set->base = (uint32_t)base;
    new_perm(&set->ds.sem_perm, key, (unsigned)flags, next_seq(&area->set_seq));
    set->ds.sem_ctime = now_seconds();
    set->ds.sem_nsems = (uint64_t)nsems;
    memset(&area->sems[base], 0, (size_t)nsems * sizeof(area->sems[0]));
    if ((uint32_t)index >= area->sets_used) area->sets_used = (uint32_t)index + 1;
    ++area->sets_in_use;
    area->sems_in_use += (uint32_t)nsems;
    int32_t id = kernel_sysv_id((uint32_t)index, set->ds.sem_perm.seq);
    unlock(space);
    return id;
}

static void undo_free(KernelSysvArea *area, uint32_t index, uint32_t nsems) {
    KernelSysvUndo *undo = &area->undos[index - 1];
    kernel_sysv_buddy_free(&area->undo_buddy, area->undo_units, undo->base, nsems);
    undo->set = 0;
    undo->next = area->free_undo;
    area->free_undo = index;
}

static void set_remove(KernelSysvArea *area, KernelSysvSet *set) {
    uint32_t nsems = (uint32_t)set->ds.sem_nsems;
    for (uint32_t undo = set->undos; undo;) {
        uint32_t next = area->undos[undo - 1].next;
        undo_free(area, undo, nsems);
        undo = next;
    }
    kernel_sysv_buddy_free(&area->sem_buddy, area->sem_units, set->base, nsems);
    set->used = 0;
    set->undos = 0;
    release_index(area->set_bits, (uint32_t)(set - area->sets));
    --area->sets_in_use;
    area->sems_in_use -= nsems;
}

// The SEM_UNDO record of process `pid` for `set`, made (zeroed) when `make`; NULL when there is
// none, or no room for one (*full).
static KernelSysvUndo *undo_of(KernelSysvArea *area, KernelSysvSet *set, uint32_t set_number, int32_t pid, int make,
                               int *full) {
    for (uint32_t undo = set->undos; undo; undo = area->undos[undo - 1].next)
        if (area->undos[undo - 1].pid == pid) return &area->undos[undo - 1];
    if (!make) return NULL;
    uint32_t nsems = (uint32_t)set->ds.sem_nsems;
    uint32_t index = area->free_undo;
    if (index) area->free_undo = area->undos[index - 1].next;
    else if (area->undos_used < KERNEL_SYSV_UNDOS) index = ++area->undos_used;
    int64_t base = index ? kernel_sysv_buddy_alloc(&area->undo_buddy, area->undo_units, nsems) : -1;
    if (base < 0) {
        if (index) {
            area->undos[index - 1].next = area->free_undo;
            area->free_undo = index;
        }
        *full = 1;
        return NULL;
    }
    KernelSysvUndo *undo = &area->undos[index - 1];
    *undo = (KernelSysvUndo){.set = set_number, .next = set->undos, .pid = pid, .base = (uint32_t)base,
                             .seq = set->ds.sem_perm.seq};
    memset(&area->undo_values[base], 0, nsems * sizeof(area->undo_values[0]));
    set->undos = index;
    return undo;
}

// SETVAL and SETALL: every process's adjustment of the semaphores set goes (Linux clears them).
static void clear_undos(KernelSysvArea *area, KernelSysvSet *set, int64_t only) {
    for (uint32_t undo = set->undos; undo; undo = area->undos[undo - 1].next) {
        int16_t *values = &area->undo_values[area->undos[undo - 1].base];
        if (only >= 0) values[only] = 0;
        else memset(values, 0, set->ds.sem_nsems * sizeof(*values));
    }
}

static uint32_t count_waiters(const KernelSysvArea *area, uint32_t set_number, uint16_t sem, int zero) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < KERNEL_SYSV_WAITERS; ++i)
        count += area->waiters[i].set == set_number && area->waiters[i].sem == sem && area->waiters[i].zero == !!zero;
    return count;
}

// struct semid64_ds as the guest's ABI lays it out: x86-64 keeps a word after each time
// (arch/x86/include/uapi/asm/sembuf.h); aarch64 has the generic layout (LinuxSemidDs).
typedef struct {
    LinuxIpcPerm sem_perm;
    int64_t sem_otime;
    uint64_t unused1;
    int64_t sem_ctime;
    uint64_t unused2;
    uint64_t sem_nsems;
    uint64_t unused3, unused4;
} LinuxSemidDsX86;
_Static_assert(sizeof(LinuxSemidDsX86) == 104, "Linux x86-64 semid64_ds");

static int machine_is_x86(const KernelTask *task) {
    return task && task->process && task->process->machine == GUEST_X86_64;
}

static int put_semid(const GuestMemory *memory, const KernelTask *task, uint64_t address, const LinuxSemidDs *ds) {
    if (!machine_is_x86(task)) return guest_copy_out(memory, address, ds, sizeof(*ds)) ? -LINUX_EFAULT : 0;
    LinuxSemidDsX86 out = {.sem_perm = ds->sem_perm, .sem_otime = ds->sem_otime, .sem_ctime = ds->sem_ctime,
                           .sem_nsems = ds->sem_nsems};
    return guest_copy_out(memory, address, &out, sizeof(out)) ? -LINUX_EFAULT : 0;
}

static int get_semid(const GuestMemory *memory, const KernelTask *task, uint64_t address, LinuxSemidDs *ds) {
    if (!machine_is_x86(task)) return guest_copy_in(memory, address, ds, sizeof(*ds)) ? -LINUX_EFAULT : 0;
    LinuxSemidDsX86 in;
    if (guest_copy_in(memory, address, &in, sizeof(in))) return -LINUX_EFAULT;
    *ds = (LinuxSemidDs){.sem_perm = in.sem_perm, .sem_otime = in.sem_otime, .sem_ctime = in.sem_ctime,
                         .sem_nsems = in.sem_nsems};
    return 0;
}

static int64_t semctl(const Space *space, KernelTask *task, const GuestMemory *memory, int32_t id, int32_t number,
                      int cmd, uint64_t argument) {
    KernelSysvArea *area = space->area;
    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == SEM_INFO) {
        LinuxSeminfo info = {.semmap = 1024000000, .semmni = KERNEL_SYSV_SEMMNI, .semmns = 1024000000,
                             .semmnu = 1024000000, .semmsl = KERNEL_SYSV_SEMMSL, .semopm = KERNEL_SYSV_SEMOPM,
                             .semume = 500, .semusz = 20, .semvmx = KERNEL_SYSV_SEMVMX, .semaem = KERNEL_SYSV_SEMAEM};
        lock(space);
        if (cmd == SEM_INFO) {
            info.semusz = (int32_t)area->sets_in_use;
            info.semaem = (int32_t)area->sems_in_use;
        }
        int64_t top = top_index(area->set_bits, KERNEL_SYSV_SEMMNI);
        unlock(space);
        return guest_copy_out(memory, argument, &info, sizeof(info)) ? -LINUX_EFAULT : top;
    }
    if (cmd == IPC_STAT || cmd == SEM_STAT || cmd == SEM_STAT_ANY) {
        lock(space);
        KernelSysvSet *set = NULL;
        if (cmd == IPC_STAT) set = set_of(space, id);
        else if (id >= 0 && (uint32_t)id < KERNEL_SYSV_SEMMNI && area->sets[id].used) set = &area->sets[id];
        int64_t result = !set ? -LINUX_EINVAL : cmd == SEM_STAT_ANY ? 0 : permitted(&set->ds.sem_perm, 0444);
        LinuxSemidDs ds;
        if (!result) {
            ds = set->ds;
            if (cmd != IPC_STAT) result = kernel_sysv_id(set_index(space, set), set->ds.sem_perm.seq);
        }
        unlock(space);
        if (result < 0) return result;
        int error = put_semid(memory, task, argument, &ds);
        return error ? error : result;
    }
    LinuxSemidDs in;
    if (cmd == IPC_SET) {
        int error = get_semid(memory, task, argument, &in);
        if (error) return error;
    }
    if (cmd != IPC_SET && cmd != IPC_RMID && (cmd < GETPID || cmd > SETALL)) return -LINUX_EINVAL;
    // GETALL and SETALL move nsems values: read the count first, without the lock across the copy.
    uint16_t *values = NULL;
    uint64_t nsems = 0;
    if (cmd == GETALL || cmd == SETALL) {
        lock(space);
        KernelSysvSet *set = set_of(space, id);
        nsems = set ? set->ds.sem_nsems : 0;
        unlock(space);
        if (!set) return -LINUX_EINVAL;
        values = malloc(nsems * sizeof(*values));
        if (!values) return -LINUX_ENOMEM;
        if (cmd == SETALL && guest_copy_in(memory, argument, values, nsems * sizeof(*values))) {
            free(values);
            return -LINUX_EFAULT;
        }
        for (uint64_t i = 0; cmd == SETALL && i < nsems; ++i)
            if (values[i] > KERNEL_SYSV_SEMVMX) {
                free(values);
                return -LINUX_ERANGE;
            }
    }
    lock(space);
    KernelSysvSet *set = set_of(space, id);
    int64_t result = 0;
    int changed = 0;
    uint32_t index = set ? set_index(space, set) : 0;
    if (!set || ((cmd == GETALL || cmd == SETALL) && set->ds.sem_nsems != nsems)) result = -LINUX_EINVAL;
    else if (cmd == IPC_SET || cmd == IPC_RMID) result = owner(&set->ds.sem_perm);
    else result = permitted(&set->ds.sem_perm, cmd == SETVAL || cmd == SETALL ? 0222 : 0444);
    if (!result && cmd >= GETPID && cmd <= SETVAL && (number < 0 || (uint64_t)number >= set->ds.sem_nsems))
        result = -LINUX_EINVAL;
    if (!result) {
        KernelSysvSem *sems = set ? &area->sems[set->base] : NULL;
        switch (cmd) {
        case IPC_RMID:
            set_remove(area, set);
            changed = 1;
            break;
        case IPC_SET:
            set_perm(&set->ds.sem_perm, &in.sem_perm);
            set->ds.sem_ctime = now_seconds();
            break;
        case GETPID: result = sems[number].pid; break;
        case GETVAL: result = sems[number].val; break;
        case GETNCNT: result = count_waiters(area, index + 1, (uint16_t)number, 0); break;
        case GETZCNT: result = count_waiters(area, index + 1, (uint16_t)number, 1); break;
        case GETALL:
            for (uint64_t i = 0; i < nsems; ++i) values[i] = (uint16_t)sems[i].val;
            break;
        case SETVAL: {
            int32_t value = (int32_t)argument;
            if (value < 0 || value > KERNEL_SYSV_SEMVMX) {
                result = -LINUX_ERANGE;
                break;
            }
            clear_undos(area, set, number);
            sems[number].val = value;
            sems[number].pid = pid_of(task);
            set->ds.sem_ctime = now_seconds();
            changed = 1;
            break;
        }
        case SETALL:
            clear_undos(area, set, -1);
            for (uint64_t i = 0; i < nsems; ++i) {
                sems[i].val = values[i];
                sems[i].pid = pid_of(task);
            }
            set->ds.sem_ctime = now_seconds();
            changed = 1;
            break;
        }
    }
    unlock(space);
    if (changed) notify(space, KIND_SET, index);
    if (!result && cmd == GETALL && guest_copy_out(memory, argument, values, nsems * sizeof(*values)))
        result = -LINUX_EFAULT;
    free(values);
    return result;
}

// Tries `ops` on `set` as one (perform_atomic_semop): 0 when done, 1 when one would block (*blocked
// is its index), or -EAGAIN (that one has IPC_NOWAIT), -ERANGE.
static int try_semop(KernelSysvArea *area, KernelSysvSet *set, const LinuxSembuf *ops, size_t count,
                     KernelSysvUndo *undo, int32_t pid, size_t *blocked) {
    KernelSysvSem *sems = &area->sems[set->base];
    int16_t *adjust = undo ? &area->undo_values[undo->base] : NULL;
    // The values as the operations leave them, in order: one may act on a semaphore twice.
    int32_t trial[KERNEL_SYSV_SEMOPM], trial_adjust[KERNEL_SYSV_SEMOPM];
    for (size_t i = 0; i < count; ++i) {
        uint16_t number = ops[i].sem_num;
        int32_t value = sems[number].val, adjusted = adjust ? adjust[number] : 0;
        for (size_t j = 0; j < i; ++j)
            if (ops[j].sem_num == number) {
                value = trial[j];
                adjusted = trial_adjust[j];
            }
        int32_t result = value + ops[i].sem_op;
        if ((ops[i].sem_op == 0 && value != 0) || result < 0) {
            *blocked = i;
            return ops[i].sem_flg & IPC_NOWAIT ? -LINUX_EAGAIN : 1;
        }
        if (result > KERNEL_SYSV_SEMVMX) return -LINUX_ERANGE;
        if (ops[i].sem_flg & SEM_UNDO) {
            adjusted -= ops[i].sem_op;
            if (adjusted < -KERNEL_SYSV_SEMAEM - 1 || adjusted > KERNEL_SYSV_SEMAEM) return -LINUX_ERANGE;
        }
        trial[i] = result;
        trial_adjust[i] = adjusted;
    }
    for (size_t i = 0; i < count; ++i) { // the last write to each semaphore is what it ends as
        sems[ops[i].sem_num].val = trial[i];
        sems[ops[i].sem_num].pid = pid;
        if (adjust) adjust[ops[i].sem_num] = (int16_t)trial_adjust[i];
    }
    set->ds.sem_otime = now_seconds();
    return 0;
}

static int64_t semop(const Space *space, KernelTask *task, const GuestMemory *memory, int32_t id, uint64_t pointer,
                     uint64_t count, uint64_t timeout) {
    if (id < 0 || count < 1) return -LINUX_EINVAL;
    if (count > KERNEL_SYSV_SEMOPM) return -LINUX_E2BIG;
    LinuxSembuf ops[KERNEL_SYSV_SEMOPM];
    if (guest_copy_in(memory, pointer, ops, count * sizeof(ops[0]))) return -LINUX_EFAULT;
    int64_t deadline = -1;
    if (timeout) {
        int64_t time[2];
        if (guest_copy_in(memory, timeout, time, sizeof(time))) return -LINUX_EFAULT;
        if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000000) return -LINUX_EINVAL;
        int64_t now = kernel_clock_monotonic_ns(), span = time[0] > (INT64_MAX - time[1]) / 1000000000
                                                                ? INT64_MAX
                                                                : time[0] * 1000000000 + time[1];
        // A parked call keeps the deadline it began with.
        deadline = task && kernel_park_may(task) ? kernel_park_timeout(task, span)
                   : span > INT64_MAX - now      ? INT64_MAX
                                                 : now + span;
    }
    unsigned largest = 0;
    int undoes = 0, alters = 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (ops[i].sem_num > largest) largest = ops[i].sem_num;
        undoes |= (ops[i].sem_flg & SEM_UNDO) != 0;
        alters |= ops[i].sem_op != 0;
    }
    KernelSysvArea *area = space->area;
    int64_t index = index_of(id, KERNEL_SYSV_SEMMNI);
    int32_t pid = pid_of(task);
    SysvSleep stack, *sleeper = sleep_begin(space, task, &stack, KIND_SET, index < 0 ? 0 : (uint32_t)index);
    uint32_t waiter = 0; // our GETNCNT/GETZCNT record (index + 1)
    int64_t result;
    for (int first = !kernel_park_again(task);; first = 0) {
        sleep_arm(space, sleeper);
        lock(space);
        if (waiter) area->waiters[waiter - 1].set = 0;
        KernelSysvSet *set = set_of(space, id);
        if (!set) {
            result = first ? -LINUX_EINVAL : -LINUX_EIDRM;
            break;
        }
        if (largest >= set->ds.sem_nsems) {
            result = -LINUX_EFBIG;
            break;
        }
        if ((result = permitted(&set->ds.sem_perm, alters ? 0222 : 0444))) break;
        int full = 0;
        KernelSysvUndo *undo = undoes ? undo_of(area, set, (uint32_t)index + 1, pid, 1, &full) : NULL;
        if (full) {
            result = -LINUX_ENOMEM;
            break;
        }
        size_t blocked = 0;
        result = try_semop(area, set, ops, count, undo, pid, &blocked);
        if (result <= 0) {
            unlock(space);
            if (!result && alters) notify(space, KIND_SET, (uint32_t)index);
            goto done;
        }
        // Count ourselves for GETNCNT or GETZCNT while we sleep, where there is room.
        waiter = 0;
        for (uint32_t i = 0; i < KERNEL_SYSV_WAITERS && !waiter; ++i)
            if (!area->waiters[i].set) waiter = i + 1;
        if (waiter)
            area->waiters[waiter - 1] = (KernelSysvWaiter){.set = (uint32_t)index + 1, .sem = ops[blocked].sem_num,
                                                           .zero = ops[blocked].sem_op == 0, .pid = pid};
        unlock(space);
        if ((result = sleep_wait(sleeper, task, deadline, waiter))) {
            if (result == KERNEL_PARK) goto done; // the park lets go of the record
            lock(space);
            if (waiter) area->waiters[waiter - 1].set = 0;
            break;
        }
    }
    unlock(space);
done:
    sleep_end(space, sleeper, &stack);
    return result;
}

// exit_sem: process `pid`'s adjustments are applied, each value kept within [0, SEMVMX].
static void undo_exit(const Space *space, int32_t pid) {
    KernelSysvArea *area = space->area;
    uint32_t woken[64];
    unsigned count = 0;
    lock(space);
    for (uint32_t i = 0; i < KERNEL_SYSV_WAITERS; ++i)
        if (area->waiters[i].set && area->waiters[i].pid == pid) area->waiters[i].set = 0;
    for (uint32_t s = 0; s < area->sets_used; ++s) {
        KernelSysvSet *set = &area->sets[s];
        if (!set->used || !set->undos) continue;
        for (uint32_t *link = &set->undos; *link;) {
            KernelSysvUndo *undo = &area->undos[*link - 1];
            if (undo->pid != pid) {
                link = &undo->next;
                continue;
            }
            KernelSysvSem *sems = &area->sems[set->base];
            const int16_t *adjust = &area->undo_values[undo->base];
            for (uint64_t n = 0; n < set->ds.sem_nsems; ++n) {
                if (!adjust[n]) continue;
                int32_t value = sems[n].val + adjust[n];
                sems[n].val = value < 0 ? 0 : value > KERNEL_SYSV_SEMVMX ? KERNEL_SYSV_SEMVMX : value;
                sems[n].pid = pid;
            }
            set->ds.sem_otime = now_seconds();
            uint32_t gone = *link;
            *link = undo->next;
            undo_free(area, gone, (uint32_t)set->ds.sem_nsems);
            if (count < sizeof(woken) / sizeof(woken[0])) woken[count++] = s;
        }
    }
    unlock(space);
    for (unsigned i = 0; i < count; ++i) notify(space, KIND_SET, woken[i]);
}

void kernel_sysv_process_exit(Instance *instance, int32_t pid) {
    if (!instance || !instance->sysv || pid <= 0) return;
    Space space;
    if (!space_of(instance, &space)) undo_exit(&space, pid);
}

// ---- Shared memory (ipc/shm.c) ------------------------------------------------------------------------

static KernelSysvSegment *segment_of(const Space *space, int32_t id) {
    int64_t index = index_of(id, KERNEL_SYSV_SHMMNI);
    if (index < 0) return NULL;
    KernelSysvSegment *segment = &space->area->segments[index];
    return segment->used && segment->identity && segment->ds.shm_perm.seq == seq_of(id) ? segment : NULL;
}

// The object a mapping of `segment` names (core/instance/object.h), or none.
static KernelObjectId segment_object(const Space *space, const KernelSysvSegment *segment) {
    if (!space->instance || !space->instance->objects) return (KernelObjectId){0, 0};
    KernelObjectKey key = kernel_object_tmpfs_key(segment->identity);
    return kernel_object_lookup(space->instance->objects, &key);
}

static uint64_t attaches_of(const Space *space, const KernelSysvSegment *segment) {
    KernelObjectId object = segment_object(space, segment);
    return kernel_object_valid(object) ? kernel_object_attaches(space->instance->objects, object) : 0;
}

static void segment_free(KernelSysvArea *area, KernelSysvSegment *segment) {
    segment->used = 0;
    release_index(area->segment_bits, (uint32_t)(segment - area->segments));
    --area->segments_in_use;
}

// A segment whose IPC_RMID came while it was attached goes with its last attach, wherever that
// went (a detach, an exit, an exec, an munmap): each call looks for such segments first.
static void reap_segments(const Space *space) {
    KernelSysvArea *area = space->area;
    for (uint32_t i = 0; i < area->segments_used; ++i) {
        KernelSysvSegment *segment = &area->segments[i];
        if (segment->used && segment->destroyed && !attaches_of(space, segment)) segment_free(area, segment);
    }
}

static int64_t shmget(const Space *space, KernelTask *task, int32_t key, uint64_t size, int32_t flags) {
    if (!space->instance) return -LINUX_ENOSYS; // the bytes are a tmpfs's of the instance
    KernelSysvArea *area = space->area;
    lock(space);
    reap_segments(space);
    if (key != IPC_PRIVATE)
        for (uint32_t i = 0; i < area->segments_used; ++i) {
            KernelSysvSegment *segment = &area->segments[i];
            if (!segment->used || !segment->identity || segment->destroyed || segment->ds.shm_perm.key != key)
                continue;
            int64_t result = (flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)
                                 ? -LINUX_EEXIST
                                 : permitted(&segment->ds.shm_perm, (unsigned)flags);
            if (!result && size > segment->ds.shm_segsz) result = -LINUX_EINVAL;
            if (!result) result = kernel_sysv_id(i, segment->ds.shm_perm.seq);
            unlock(space);
            return result;
        }
    int64_t result = key != IPC_PRIVATE && !(flags & IPC_CREAT) ? -LINUX_ENOENT : 0;
    if (!result && (size < 1 || size > UINT64_MAX - (UINT64_C(1) << 24))) result = -LINUX_EINVAL;
    int64_t index = result ? -1 : claim_index(area->segment_bits, KERNEL_SYSV_SHMMNI);
    if (!result && index < 0) result = -LINUX_ENOSPC;
    if (result) {
        unlock(space);
        return result;
    }
    // Claimed before the node is made, without the lock (tmpfs takes its own): a record without an
    // identity yet, which nothing finds.
    KernelSysvSegment *segment = &area->segments[index];
    memset(segment, 0, sizeof(*segment));
    segment->used = 1;
    new_perm(&segment->ds.shm_perm, key, (unsigned)flags, next_seq(&area->segment_seq));
    if ((uint32_t)index >= area->segments_used) area->segments_used = (uint32_t)index + 1;
    ++area->segments_in_use;
    unlock(space);
    uint32_t mount;
    uint64_t node, identity;
    result = kernel_tmpfs_segment_create(space->instance, size, key, &mount, &node, &identity);
    lock(space);
    if (result) {
        segment_free(area, segment);
        unlock(space);
        return result == -LINUX_EFBIG ? -LINUX_EINVAL : result;
    }
    segment->mount = mount;
    segment->node = node;
    segment->identity = identity;
    segment->held = 1;
    segment->ds.shm_segsz = size;
    segment->ds.shm_ctime = now_seconds();
    segment->ds.shm_cpid = pid_of(task);
    int32_t id = kernel_sysv_id((uint32_t)index, segment->ds.shm_perm.seq);
    unlock(space);
    return id;
}

static int64_t shmctl(const Space *space, const GuestMemory *memory, int32_t id, int cmd, uint64_t buffer) {
    KernelSysvArea *area = space->area;
    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == SHM_INFO) {
        LinuxShminfo64 info = {.shmmax = UINT64_MAX - (UINT64_C(1) << 24), .shmmin = 1,
                               .shmmni = KERNEL_SYSV_SHMMNI, .shmseg = KERNEL_SYSV_SHMMNI,
                               .shmall = UINT64_MAX - (UINT64_C(1) << 24)};
        LinuxShmInfo usage = {0};
        lock(space);
        reap_segments(space);
        usage.used_ids = (int32_t)area->segments_in_use;
        for (uint32_t i = 0; i < area->segments_used; ++i)
            if (area->segments[i].used)
                usage.shm_tot += (area->segments[i].ds.shm_segsz + memory->page_size - 1) / memory->page_size;
        usage.shm_rss = usage.shm_tot;
        int64_t top = top_index(area->segment_bits, KERNEL_SYSV_SHMMNI);
        unlock(space);
        int fault = cmd == IPC_INFO ? guest_copy_out(memory, buffer, &info, sizeof(info))
                                    : guest_copy_out(memory, buffer, &usage, sizeof(usage));
        return fault ? -LINUX_EFAULT : top;
    }
    if (cmd == IPC_STAT || cmd == SHM_STAT || cmd == SHM_STAT_ANY) {
        lock(space);
        reap_segments(space);
        KernelSysvSegment *segment = NULL;
        if (cmd == IPC_STAT) segment = segment_of(space, id);
        else if (id >= 0 && (uint32_t)id < KERNEL_SYSV_SHMMNI && area->segments[id].used &&
                 area->segments[id].identity)
            segment = &area->segments[id];
        int64_t result = !segment ? -LINUX_EINVAL : cmd == SHM_STAT_ANY ? 0 : permitted(&segment->ds.shm_perm, 0444);
        LinuxShmidDs ds;
        if (!result) {
            ds = segment->ds;
            ds.shm_nattch = attaches_of(space, segment);
            if (cmd != IPC_STAT)
                result = kernel_sysv_id((uint32_t)(segment - area->segments), segment->ds.shm_perm.seq);
        }
        unlock(space);
        if (result < 0) return result;
        return guest_copy_out(memory, buffer, &ds, sizeof(ds)) ? -LINUX_EFAULT : result;
    }
    if (cmd != IPC_SET && cmd != IPC_RMID && cmd != SHM_LOCK && cmd != SHM_UNLOCK) return -LINUX_EINVAL;
    LinuxShmidDs in;
    if (cmd == IPC_SET && guest_copy_in(memory, buffer, &in, sizeof(in))) return -LINUX_EFAULT;
    lock(space);
    reap_segments(space);
    KernelSysvSegment *segment = segment_of(space, id);
    int64_t result = segment ? 0 : -LINUX_EINVAL;
    uint32_t mount = 0;
    uint64_t release = 0;
    if (!result && (cmd == IPC_SET || cmd == IPC_RMID)) result = owner(&segment->ds.shm_perm);
    else if (!result) { // SHM_LOCK, SHM_UNLOCK: the owner, the creator or CAP_IPC_LOCK; nothing to pin here
        const KernelCredentials *cred = kernel_cred_current();
        if (cred->euid != segment->ds.shm_perm.uid && cred->euid != segment->ds.shm_perm.cuid &&
            !kernel_cred_capable(cred, KERNEL_CAP_IPC_LOCK))
            result = -LINUX_EPERM;
    }
    if (!result) {
        if (cmd == IPC_SET) {
            set_perm(&segment->ds.shm_perm, &in.shm_perm);
            segment->ds.shm_ctime = now_seconds();
        } else if (cmd == IPC_RMID) {
            // The key goes now, and the record with the last attach (SHM_DEST); the node lasts while
            // a mapping holds it.
            segment->ds.shm_perm.key = IPC_PRIVATE;
            segment->ds.shm_perm.mode |= SHM_DEST;
            if (segment->held) {
                mount = segment->mount;
                release = segment->node;
                segment->held = 0;
            }
            if (attaches_of(space, segment)) segment->destroyed = 1;
            else segment_free(area, segment);
        } else if (cmd == SHM_LOCK) {
            segment->ds.shm_perm.mode |= SHM_LOCKED;
        } else {
            segment->ds.shm_perm.mode &= ~(uint32_t)SHM_LOCKED;
        }
    }
    unlock(space);
    if (release) kernel_tmpfs_segment_release(space->instance, mount, release);
    return result;
}

static int64_t shmat(const Space *space, KernelTask *task, const GuestMemory *memory, const KernelSysvMapper *mapper,
                     int32_t id, uint64_t address, int flags) {
    if (id < 0) return -LINUX_EINVAL;
    if (!mapper || !mapper->map || !space->instance) return -LINUX_ENOSYS;
    uint64_t page = memory->page_size;
    if (address & (page - 1)) {
        if (!(flags & SHM_RND)) return -LINUX_EINVAL;
        address &= ~(page - 1); // SHMLBA is the page size
        if (!address && (flags & SHM_REMAP)) return -LINUX_EINVAL;
    }
    if ((flags & SHM_REMAP) && !address) return -LINUX_EINVAL;
    unsigned access = flags & SHM_RDONLY ? 0444 : 0666;
    if (flags & SHM_EXEC) access |= 0111;
    lock(space);
    reap_segments(space);
    KernelSysvSegment *segment = segment_of(space, id);
    int64_t result = segment ? permitted(&segment->ds.shm_perm, access) : -LINUX_EINVAL;
    uint32_t mount = segment ? segment->mount : 0;
    uint64_t node = segment ? segment->node : 0, size = segment ? segment->ds.shm_segsz : 0;
    unlock(space);
    if (result) return result;
    // A removed segment's node is still there while an attach maps it (shm_test's
    // AllowsAttachToRemovedSegmentWithRefs); gone between the look and the open, so is the segment.
    GuestFdResource file;
    result = kernel_tmpfs_segment_open(space->instance, mount, node, !(flags & SHM_RDONLY), &file);
    if (result) return result == -LINUX_ENOENT ? -LINUX_EIDRM : result;
    uint64_t args[6] = {address, (size + page - 1) & ~(page - 1),
                        PROT_READ_ | (flags & SHM_RDONLY ? 0 : PROT_WRITE_) | (flags & SHM_EXEC ? PROT_EXEC_ : 0),
                        MAP_SHARED_ | (address ? (flags & SHM_REMAP ? MAP_FIXED_ : MAP_FIXED_NOREPLACE_) : 0), 0, 0};
    result = mapper->map(mapper->context, &file, args);
    guest_resource_close(file);
    if (result < 0) return result == -LINUX_EEXIST ? -LINUX_EINVAL : result;
    lock(space);
    segment = segment_of(space, id);
    KernelObjectId object = segment ? segment_object(space, segment) : (KernelObjectId){0, 0};
    if (kernel_object_valid(object)) kernel_object_attach(space->instance->objects, object, 1);
    if (segment) {
        segment->ds.shm_atime = now_seconds();
        segment->ds.shm_lpid = pid_of(task);
    }
    unlock(space);
    return result;
}

static int64_t shmdt(const Space *space, KernelTask *task, const GuestMemory *memory, const KernelSysvMapper *mapper,
                     uint64_t address) {
    if (!mapper || !mapper->unmap || !space->instance) return -LINUX_ENOSYS;
    if (address & (memory->page_size - 1)) return -LINUX_EINVAL;
    // The attach starts at `address`: a region there that maps a segment from its start.
    KernelSysvSegment *found = NULL;
    KernelObjectId object = {0, 0};
    lock(space);
    for (size_t r = 0; r < memory->region_count && !found; ++r) {
        const GuestRegion *region = guest_region_at(memory, r);
        if (region->start.value != address || region->offset || !kernel_object_valid(region->object)) continue;
        for (uint32_t i = 0; i < space->area->segments_used && !found; ++i) {
            KernelSysvSegment *segment = &space->area->segments[i];
            if (!segment->used || !segment->identity) continue;
            KernelObjectId its = segment_object(space, segment);
            if (kernel_object_same(its, region->object)) {
                found = segment;
                object = its;
            }
        }
    }
    uint64_t size = found ? (found->ds.shm_segsz + memory->page_size - 1) & ~(memory->page_size - 1) : 0;
    if (found) {
        found->ds.shm_dtime = now_seconds();
        found->ds.shm_lpid = pid_of(task);
        kernel_object_attach(space->instance->objects, object, -1);
    }
    unlock(space);
    if (!found) return -LINUX_EINVAL;
    // Every piece of this attach within the segment's length: the regions that map the object at
    // the offset their distance from `address` says (do_shmdt).
    for (size_t r = 0; r < memory->region_count;) {
        const GuestRegion *region = guest_region_at(memory, r);
        uint64_t start = region->start.value;
        if (start < address || start >= address + size || !kernel_object_same(region->object, object) ||
            region->offset != start - address) {
            ++r;
            continue;
        }
        uint64_t length = region->size < address + size - start ? region->size : address + size - start;
        int64_t error = mapper->unmap(mapper->context, start, length);
        if (error) return error;
        r = 0; // the list changed
    }
    lock(space);
    reap_segments(space);
    unlock(space);
    return 0;
}

// ---- /proc/sysvipc ---------------------------------------------------------------------------------------

typedef struct {
    char *text;
    size_t length, capacity;
} Text;

static void text_add(Text *text, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void text_add(Text *text, const char *format, ...) {
    if (!text->text && text->capacity) return; // out of memory before
    char line[256];
    va_list list;
    va_start(list, format);
    int count = vsnprintf(line, sizeof(line), format, list);
    va_end(list);
    if (count < 0) return;
    size_t size = (size_t)count < sizeof(line) ? (size_t)count : sizeof(line) - 1;
    if (text->length + size + 1 > text->capacity) {
        size_t capacity = text->capacity ? text->capacity * 2 : 4096;
        while (capacity < text->length + size + 1) capacity *= 2;
        char *grown = realloc(text->text, capacity);
        if (!grown) {
            free(text->text);
            text->text = NULL;
            text->capacity = 1;
            return;
        }
        text->text = grown;
        text->capacity = capacity;
    }
    assert(text->text); // made above: capacity 0 is less than one byte
    memcpy(text->text + text->length, line, size);
    text->length += size;
    text->text[text->length] = 0;
}

int kernel_sysv_shm_open_resource(Instance *instance, int32_t id, int writable,
                                  GuestFdResource *out_file, size_t *out_size) {
    if (!instance || id < 0 || !out_file) return -LINUX_EINVAL;
    Space space;
    if (space_of(instance, &space)) return -LINUX_ENOSYS;
    lock(&space);
    reap_segments(&space);
    KernelSysvSegment *segment = segment_of(&space, id);
    uint32_t mount = segment ? segment->mount : 0;
    uint64_t node = segment ? segment->node : 0;
    uint64_t size = segment ? segment->ds.shm_segsz : 0;
    unlock(&space);
    if (!segment) return -LINUX_EINVAL;
    int err = kernel_tmpfs_segment_open(instance, mount, node, writable, out_file);
    if (err) return err == -LINUX_ENOENT ? -LINUX_EIDRM : err;
    if (out_size) *out_size = (size_t)size;
    return 0;
}

char *kernel_sysv_render_proc(Instance *instance, unsigned kind, size_t *length) {
    Space space;
    if (space_of(instance, &space)) return NULL;
    KernelSysvArea *area = space.area;
    Text text = {0};
    lock(&space);
    if (kind == 0) {
        text_add(&text, "       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid"
                        "      stime      rtime      ctime\n");
        for (uint32_t i = 0; i < area->queues_used; ++i) {
            const KernelSysvQueue *queue = &area->queues[i];
            if (!queue->used) continue;
            const LinuxMsqidDs *ds = &queue->ds;
            text_add(&text, "%10d %10d  %4o  %10llu %10llu %5d %5d %5u %5u %5u %5u %10lld %10lld %10lld\n",
                     ds->msg_perm.key, kernel_sysv_id(i, ds->msg_perm.seq), ds->msg_perm.mode,
                     (unsigned long long)ds->msg_cbytes, (unsigned long long)ds->msg_qnum, ds->msg_lspid,
                     ds->msg_lrpid, ds->msg_perm.uid, ds->msg_perm.gid, ds->msg_perm.cuid, ds->msg_perm.cgid,
                     (long long)ds->msg_stime, (long long)ds->msg_rtime, (long long)ds->msg_ctime);
        }
    } else if (kind == 1) {
        text_add(&text, "       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n");
        for (uint32_t i = 0; i < area->sets_used; ++i) {
            const KernelSysvSet *set = &area->sets[i];
            if (!set->used) continue;
            const LinuxSemidDs *ds = &set->ds;
            text_add(&text, "%10d %10d  %4o %10llu %5u %5u %5u %5u %10lld %10lld\n", ds->sem_perm.key,
                     kernel_sysv_id(i, ds->sem_perm.seq), ds->sem_perm.mode, (unsigned long long)ds->sem_nsems,
                     ds->sem_perm.uid, ds->sem_perm.gid, ds->sem_perm.cuid, ds->sem_perm.cgid,
                     (long long)ds->sem_otime, (long long)ds->sem_ctime);
        }
    } else {
        reap_segments(&space);
        text_add(&text, "       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid"
                        "      atime      dtime      ctime                   rss                  swap\n");
        for (uint32_t i = 0; i < area->segments_used; ++i) {
            const KernelSysvSegment *segment = &area->segments[i];
            if (!segment->used || !segment->identity) continue;
            const LinuxShmidDs *ds = &segment->ds;
            text_add(&text,
                     "%10d %10d  %4o %21llu %5d %5d  %5llu %5u %5u %5u %5u %10lld %10lld %10lld %21llu %21llu\n",
                     ds->shm_perm.key, kernel_sysv_id(i, ds->shm_perm.seq), ds->shm_perm.mode,
                     (unsigned long long)ds->shm_segsz, ds->shm_cpid, ds->shm_lpid,
                     (unsigned long long)attaches_of(&space, segment), ds->shm_perm.uid, ds->shm_perm.gid,
                     ds->shm_perm.cuid, ds->shm_perm.cgid, (long long)ds->shm_atime, (long long)ds->shm_dtime,
                     (long long)ds->shm_ctime, (unsigned long long)ds->shm_segsz, 0ull);
        }
    }
    unlock(&space);
    *length = text.length;
    return text.text;
}

// ---- The calls ----------------------------------------------------------------------------------------

int64_t kernel_sysv_call(KernelTask *task, const GuestMemory *memory, const KernelSysvMapper *mapper,
                         unsigned operation, const uint64_t args[5]) {
    Space space;
    int error = space_of(task && task->process ? task->process->instance : NULL, &space);
    if (error) return error;
    int32_t id = (int32_t)args[0];
    switch (operation) {
    case KERNEL_SYSV_MSGGET: return msgget(&space, (int32_t)args[0], (int32_t)args[1]);
    case KERNEL_SYSV_MSGCTL: return msgctl(&space, memory, id, (int)args[1], args[2]);
    case KERNEL_SYSV_MSGRCV:
        return msgrcv(&space, task, memory, id, args[1], args[2], (int64_t)args[3], (int)args[4]);
    case KERNEL_SYSV_MSGSND: return msgsnd(&space, task, memory, id, args[1], args[2], (int)args[3]);
    case KERNEL_SYSV_SEMGET: return semget(&space, (int32_t)args[0], (int32_t)args[1], (int32_t)args[2]);
    case KERNEL_SYSV_SEMCTL: return semctl(&space, task, memory, id, (int32_t)args[1], (int)args[2], args[3]);
    case KERNEL_SYSV_SEMTIMEDOP: return semop(&space, task, memory, id, args[1], args[2], args[3]);
    case KERNEL_SYSV_SEMOP: return semop(&space, task, memory, id, args[1], args[2], 0);
    case KERNEL_SYSV_SHMGET: return shmget(&space, task, (int32_t)args[0], args[1], (int32_t)args[2]);
    case KERNEL_SYSV_SHMCTL: return shmctl(&space, memory, id, (int)args[1], args[2]);
    case KERNEL_SYSV_SHMAT: return shmat(&space, task, memory, mapper, id, args[1], (int)args[2]);
    case KERNEL_SYSV_SHMDT: return shmdt(&space, task, memory, mapper, args[0]);
    default: return -LINUX_ENOSYS;
    }
}

// ---- Snapshots ------------------------------------------------------------------------------------------
//
// Payload: three counts and the records in use, each with its index. Queues: perm, times, qbytes,
// pids, then each message (type, size, bytes). Sets: perm, times, nsems, each (value, pid), then
// its SEM_UNDO records (pid, nsems adjustments). Segments: perm, size, times, pids, destroyed, and
// its node's inode number in the tmpfs mount of that name.

static void put_perm(SnapshotWriter *out, const LinuxIpcPerm *perm) {
    snapshot_put_u32(out, (uint32_t)perm->key);
    snapshot_put_u32(out, perm->uid);
    snapshot_put_u32(out, perm->gid);
    snapshot_put_u32(out, perm->cuid);
    snapshot_put_u32(out, perm->cgid);
    snapshot_put_u32(out, perm->mode);
    snapshot_put_u16(out, perm->seq);
}

static void get_perm(SnapshotReader *in, LinuxIpcPerm *perm) {
    memset(perm, 0, sizeof(*perm));
    perm->key = (int32_t)snapshot_get_u32(in);
    perm->uid = snapshot_get_u32(in);
    perm->gid = snapshot_get_u32(in);
    perm->cuid = snapshot_get_u32(in);
    perm->cgid = snapshot_get_u32(in);
    perm->mode = snapshot_get_u32(in);
    perm->seq = snapshot_get_u16(in);
}

int kernel_sysv_snapshot_save(Instance *instance, SnapshotWriter *out) {
    Space space;
    int error = space_of(instance, &space);
    if (error) return error;
    KernelSysvArea *area = space.area;
    unsigned char text[KERNEL_SYSV_MSGMAX];
    lock(&space);
    reap_segments(&space);
    if (!area->queues_in_use && !area->sets_in_use && !area->segments_in_use) {
        unlock(&space);
        return 0;
    }
    snapshot_put_u16(out, area->queue_seq);
    snapshot_put_u16(out, area->set_seq);
    snapshot_put_u16(out, area->segment_seq);
    snapshot_put_u32(out, area->queues_in_use);
    for (uint32_t i = 0; i < area->queues_used; ++i) {
        const KernelSysvQueue *queue = &area->queues[i];
        if (!queue->used) continue;
        snapshot_put_u32(out, i);
        put_perm(out, &queue->ds.msg_perm);
        snapshot_put_u64(out, (uint64_t)queue->ds.msg_stime);
        snapshot_put_u64(out, (uint64_t)queue->ds.msg_rtime);
        snapshot_put_u64(out, (uint64_t)queue->ds.msg_ctime);
        snapshot_put_u64(out, queue->ds.msg_qbytes);
        snapshot_put_u32(out, (uint32_t)queue->ds.msg_lspid);
        snapshot_put_u32(out, (uint32_t)queue->ds.msg_lrpid);
        snapshot_put_u64(out, queue->ds.msg_qnum);
        for (uint32_t m = queue->first; m; m = area->messages[m - 1].next) {
            const KernelSysvMessage *message = &area->messages[m - 1];
            snapshot_put_u64(out, (uint64_t)message->type);
            snapshot_put_u32(out, message->size);
            message_read(area, message, text, message->size);
            snapshot_put_bytes(out, text, message->size);
        }
    }
    snapshot_put_u32(out, area->sets_in_use);
    for (uint32_t i = 0; i < area->sets_used; ++i) {
        const KernelSysvSet *set = &area->sets[i];
        if (!set->used) continue;
        snapshot_put_u32(out, i);
        put_perm(out, &set->ds.sem_perm);
        snapshot_put_u64(out, (uint64_t)set->ds.sem_otime);
        snapshot_put_u64(out, (uint64_t)set->ds.sem_ctime);
        snapshot_put_u32(out, (uint32_t)set->ds.sem_nsems);
        for (uint64_t n = 0; n < set->ds.sem_nsems; ++n) {
            snapshot_put_u32(out, (uint32_t)area->sems[set->base + n].val);
            snapshot_put_u32(out, (uint32_t)area->sems[set->base + n].pid);
        }
        uint32_t undos = 0;
        for (uint32_t u = set->undos; u; u = area->undos[u - 1].next) ++undos;
        snapshot_put_u32(out, undos);
        for (uint32_t u = set->undos; u; u = area->undos[u - 1].next) {
            snapshot_put_u32(out, (uint32_t)area->undos[u - 1].pid);
            for (uint64_t n = 0; n < set->ds.sem_nsems; ++n)
                snapshot_put_u16(out, (uint16_t)area->undo_values[area->undos[u - 1].base + n]);
        }
    }
    snapshot_put_u32(out, area->segments_in_use);
    for (uint32_t i = 0; i < area->segments_used; ++i) {
        const KernelSysvSegment *segment = &area->segments[i];
        if (!segment->used) continue;
        snapshot_put_u32(out, i);
        put_perm(out, &segment->ds.shm_perm);
        snapshot_put_u64(out, segment->ds.shm_segsz);
        snapshot_put_u64(out, (uint64_t)segment->ds.shm_atime);
        snapshot_put_u64(out, (uint64_t)segment->ds.shm_dtime);
        snapshot_put_u64(out, (uint64_t)segment->ds.shm_ctime);
        snapshot_put_u32(out, (uint32_t)segment->ds.shm_cpid);
        snapshot_put_u32(out, (uint32_t)segment->ds.shm_lpid);
        snapshot_put_u8(out, segment->destroyed);
        snapshot_put_u8(out, segment->held);
        snapshot_put_u64(out, segment->node);
        const char *mount = kernel_tmpfs_segment_mount(instance, segment->mount);
        snapshot_put_string(out, mount ? mount : "");
    }
    unlock(&space);
    return out->error;
}

int kernel_sysv_snapshot_restore(Instance *instance, SnapshotReader *in) {
    Space space;
    int error = space_of(instance, &space);
    if (error) return error;
    KernelSysvArea *area = space.area;
    unsigned char text[KERNEL_SYSV_MSGMAX];
    lock(&space);
    if (area->queues_in_use || area->sets_in_use || area->segments_in_use) error = -LINUX_EBUSY;
    area->queue_seq = snapshot_get_u16(in);
    area->set_seq = snapshot_get_u16(in);
    area->segment_seq = snapshot_get_u16(in);
    uint32_t count = snapshot_get_u32(in);
    for (uint32_t c = 0; !error && !in->error && c < count; ++c) {
        uint32_t i = snapshot_get_u32(in);
        if (i >= KERNEL_SYSV_MSGMNI || area->queues[i].used) {
            error = -LINUX_EINVAL;
            break;
        }
        KernelSysvQueue *queue = &area->queues[i];
        memset(queue, 0, sizeof(*queue));
        get_perm(in, &queue->ds.msg_perm);
        queue->ds.msg_stime = (int64_t)snapshot_get_u64(in);
        queue->ds.msg_rtime = (int64_t)snapshot_get_u64(in);
        queue->ds.msg_ctime = (int64_t)snapshot_get_u64(in);
        queue->ds.msg_qbytes = snapshot_get_u64(in);
        queue->ds.msg_lspid = (int32_t)snapshot_get_u32(in);
        queue->ds.msg_lrpid = (int32_t)snapshot_get_u32(in);
        uint64_t messages = snapshot_get_u64(in);
        queue->used = 1;
        area->queue_bits[i / 64] |= UINT64_C(1) << (i % 64);
        if (i >= area->queues_used) area->queues_used = i + 1;
        ++area->queues_in_use;
        for (uint64_t m = 0; m < messages && !error && !in->error; ++m) {
            int64_t type = (int64_t)snapshot_get_u64(in);
            uint32_t size = snapshot_get_u32(in);
            if (size > KERNEL_SYSV_MSGMAX || type < 1) {
                error = -LINUX_EINVAL;
                break;
            }
            snapshot_get_bytes(in, text, size);
            uint32_t message = message_new(area, type, text, size);
            if (!message) {
                error = -LINUX_ENOSPC;
                break;
            }
            if (queue->last) area->messages[queue->last - 1].next = message;
            else queue->first = message;
            queue->last = message;
            queue->ds.msg_cbytes += size;
            ++queue->ds.msg_qnum;
            ++area->messages_in_use;
            area->message_bytes += size;
        }
    }
    count = error ? 0 : snapshot_get_u32(in);
    for (uint32_t c = 0; !error && !in->error && c < count; ++c) {
        uint32_t i = snapshot_get_u32(in);
        if (i >= KERNEL_SYSV_SEMMNI || area->sets[i].used) {
            error = -LINUX_EINVAL;
            break;
        }
        KernelSysvSet *set = &area->sets[i];
        memset(set, 0, sizeof(*set));
        get_perm(in, &set->ds.sem_perm);
        set->ds.sem_otime = (int64_t)snapshot_get_u64(in);
        set->ds.sem_ctime = (int64_t)snapshot_get_u64(in);
        uint32_t nsems = snapshot_get_u32(in);
        int64_t base = nsems && nsems <= KERNEL_SYSV_SEMMSL
                           ? kernel_sysv_buddy_alloc(&area->sem_buddy, area->sem_units, nsems)
                           : -1;
        if (base < 0) {
            error = nsems && nsems <= KERNEL_SYSV_SEMMSL ? -LINUX_ENOSPC : -LINUX_EINVAL;
            break;
        }
        set->used = 1;
        set->base = (uint32_t)base;
        set->ds.sem_nsems = nsems;
        area->set_bits[i / 64] |= UINT64_C(1) << (i % 64);
        if (i >= area->sets_used) area->sets_used = i + 1;
        ++area->sets_in_use;
        area->sems_in_use += nsems;
        for (uint32_t n = 0; n < nsems; ++n) {
            uint32_t value = snapshot_get_u32(in);
            area->sems[base + n].val = value > KERNEL_SYSV_SEMVMX ? 0 : (int32_t)value;
            area->sems[base + n].pid = (int32_t)snapshot_get_u32(in);
            if (value > KERNEL_SYSV_SEMVMX) error = -LINUX_EINVAL;
        }
        uint32_t undos = snapshot_get_u32(in);
        for (uint32_t u = 0; u < undos && !error && !in->error; ++u) {
            int full = 0;
            KernelSysvUndo *undo = undo_of(area, set, i + 1, (int32_t)snapshot_get_u32(in), 1, &full);
            if (!undo) {
                error = -LINUX_ENOSPC;
                break;
            }
            for (uint32_t n = 0; n < nsems; ++n) area->undo_values[undo->base + n] = (int16_t)snapshot_get_u16(in);
        }
    }
    count = error ? 0 : snapshot_get_u32(in);
    for (uint32_t c = 0; !error && !in->error && c < count; ++c) {
        uint32_t i = snapshot_get_u32(in);
        if (i >= KERNEL_SYSV_SHMMNI || area->segments[i].used) {
            error = -LINUX_EINVAL;
            break;
        }
        KernelSysvSegment *segment = &area->segments[i];
        memset(segment, 0, sizeof(*segment));
        get_perm(in, &segment->ds.shm_perm);
        segment->ds.shm_segsz = snapshot_get_u64(in);
        segment->ds.shm_atime = (int64_t)snapshot_get_u64(in);
        segment->ds.shm_dtime = (int64_t)snapshot_get_u64(in);
        segment->ds.shm_ctime = (int64_t)snapshot_get_u64(in);
        segment->ds.shm_cpid = (int32_t)snapshot_get_u32(in);
        segment->ds.shm_lpid = (int32_t)snapshot_get_u32(in);
        segment->destroyed = snapshot_get_u8(in) != 0;
        uint8_t held = snapshot_get_u8(in);
        uint64_t node = snapshot_get_u64(in);
        char mount[64];
        snapshot_get_string(in, mount, sizeof(mount));
        if (in->error) break;
        // The node is the restored tmpfs's, by its inode number (a restore keeps them); the record
        // holds it again unless IPC_RMID came, when its attaches' mappings hold it.
        error = kernel_tmpfs_segment_adopt(instance, mount, node, segment->ds.shm_perm.key, held, &segment->mount,
                                           &segment->identity);
        if (error) break;
        segment->used = 1;
        segment->held = held != 0;
        segment->node = node;
        area->segment_bits[i / 64] |= UINT64_C(1) << (i % 64);
        if (i >= area->segments_used) area->segments_used = i + 1;
        ++area->segments_in_use;
    }
    unlock(&space);
    return error ? error : in->error;
}

// ---- Version 0 ------------------------------------------------------------------------------------------
//
// The macOS worker's records before these (16 sets of up to 32 semaphores, 16 segments of up to
// 4 MiB with their bytes, no queues: it refused to save one), with ids from 100 up, which its
// programs hold: each goes back at the index and sequence number its id says (kernel_sysv_id), so
// the ids stay. Its attaches stay here until the memory's regions map them.

enum { LEGACY_SETS = 16, LEGACY_SEMS = 32, LEGACY_SEGMENTS = 16, LEGACY_SEGMENT = 4 << 20, LEGACY_ATTACHES = 64 };

typedef struct {
    uint64_t address, size;
    uint32_t segment; // its index in KernelSysvArea.segments
} LegacyAttach;
static LegacyAttach legacy[LEGACY_ATTACHES];
static unsigned legacy_count;

int kernel_sysv_snapshot_restore_legacy(Instance *instance, const GuestMemory *memory, SnapshotReader *in) {
    Space space;
    int error = space_of(instance, &space);
    if (error) return error;
    if (!space.instance) return -LINUX_ENOTSUP;
    KernelSysvArea *area = space.area;
    uint32_t next = snapshot_get_u32(in);
    if (next < 100 || next > INT32_MAX) return -LINUX_EINVAL;
    lock(&space);
    if (area->queues_in_use || area->sets_in_use || area->segments_in_use) error = -LINUX_EBUSY;
    for (uint32_t s = 0; !error && !in->error && s < LEGACY_SETS; ++s) {
        int32_t id = (int32_t)snapshot_get_u32(in);
        if (!id) continue;
        int64_t index = index_of(id, KERNEL_SYSV_SEMMNI);
        KernelSysvSet *set = index < 0 ? NULL : &area->sets[index];
        LinuxIpcPerm perm;
        get_perm(in, &perm);
        int64_t otime = (int64_t)snapshot_get_u64(in), ctime = (int64_t)snapshot_get_u64(in);
        uint32_t nsems = snapshot_get_u32(in);
        int64_t base = set && !set->used && nsems && nsems <= LEGACY_SEMS
                           ? kernel_sysv_buddy_alloc(&area->sem_buddy, area->sem_units, nsems)
                           : -1;
        if (base < 0) {
            error = -LINUX_EINVAL;
            break;
        }
        memset(set, 0, sizeof(*set));
        set->used = 1;
        set->base = (uint32_t)base;
        set->ds = (LinuxSemidDs){.sem_perm = perm, .sem_otime = otime, .sem_ctime = ctime, .sem_nsems = nsems};
        set->ds.sem_perm.seq = seq_of(id);
        area->set_bits[index / 64] |= UINT64_C(1) << (index % 64);
        if ((uint32_t)index >= area->sets_used) area->sets_used = (uint32_t)index + 1;
        ++area->sets_in_use;
        area->sems_in_use += nsems;
        for (uint32_t n = 0; n < nsems; ++n) {
            uint32_t value = snapshot_get_u32(in);
            area->sems[base + n] = (KernelSysvSem){.val = value > KERNEL_SYSV_SEMVMX ? 0 : (int32_t)value,
                                                   .pid = (int32_t)snapshot_get_u32(in)};
        }
        if (area->set_seq <= seq_of(id)) area->set_seq = (uint16_t)(seq_of(id) + 1);
    }
    uint32_t made[LEGACY_SEGMENTS]; // the index of each old slot's segment, or UINT32_MAX
    for (uint32_t s = 0; s < LEGACY_SEGMENTS; ++s) made[s] = UINT32_MAX;
    for (uint32_t s = 0; !error && !in->error && s < LEGACY_SEGMENTS; ++s) {
        int32_t id = (int32_t)snapshot_get_u32(in);
        if (!id) continue;
        int removed = snapshot_get_u8(in) != 0;
        LinuxShmidDs ds = {0};
        get_perm(in, &ds.shm_perm);
        ds.shm_segsz = snapshot_get_u64(in);
        ds.shm_atime = (int64_t)snapshot_get_u64(in);
        ds.shm_dtime = (int64_t)snapshot_get_u64(in);
        ds.shm_ctime = (int64_t)snapshot_get_u64(in);
        ds.shm_cpid = (int32_t)snapshot_get_u32(in);
        ds.shm_lpid = (int32_t)snapshot_get_u32(in);
        uint64_t span = (ds.shm_segsz + memory->page_size - 1) & ~(uint64_t)(memory->page_size - 1);
        const unsigned char *bytes = ds.shm_segsz && ds.shm_segsz <= LEGACY_SEGMENT ? snapshot_get_view(in, span) : NULL;
        int64_t index = index_of(id, KERNEL_SYSV_SHMMNI);
        if (!bytes || index < 0 || area->segments[index].used) {
            error = -LINUX_EINVAL;
            break;
        }
        uint32_t mount;
        uint64_t node, identity;
        unlock(&space); // tmpfs takes its own lock
        error = kernel_tmpfs_segment_create(instance, ds.shm_segsz, removed ? IPC_PRIVATE : ds.shm_perm.key, &mount,
                                            &node, &identity);
        if (!error) error = kernel_tmpfs_segment_write(instance, mount, node, bytes, ds.shm_segsz, 0);
        lock(&space);
        if (error) break;
        KernelSysvSegment *segment = &area->segments[index];
        // A removed one (SHM_DEST) goes with its last attach; its node goes once the attaches map
        // it (kernel_sysv_snapshot_legacy_source).
        *segment = (KernelSysvSegment){.used = 1, .destroyed = (uint8_t)removed, .held = 1, .mount = mount,
                                       .node = node, .identity = identity, .ds = ds};
        segment->ds.shm_perm.seq = seq_of(id);
        if (removed) {
            segment->ds.shm_perm.key = IPC_PRIVATE;
            segment->ds.shm_perm.mode |= SHM_DEST;
        }
        area->segment_bits[index / 64] |= UINT64_C(1) << (index % 64);
        if ((uint32_t)index >= area->segments_used) area->segments_used = (uint32_t)index + 1;
        ++area->segments_in_use;
        if (area->segment_seq <= seq_of(id)) area->segment_seq = (uint16_t)(seq_of(id) + 1);
        made[s] = (uint32_t)index;
    }
    legacy_count = 0;
    for (uint32_t a = 0; !error && !in->error && a < LEGACY_ATTACHES; ++a) {
        uint64_t address = snapshot_get_u64(in);
        if (!address) continue;
        uint32_t slot = snapshot_get_u32(in);
        uint64_t size = snapshot_get_u64(in);
        if (slot >= LEGACY_SEGMENTS || made[slot] == UINT32_MAX || address % memory->page_size) {
            error = -LINUX_EINVAL;
            break;
        }
        legacy[legacy_count++] = (LegacyAttach){.address = address, .size = size, .segment = made[slot]};
    }
    unlock(&space);
    return error ? error : in->error;
}

int kernel_sysv_snapshot_legacy_source(Instance *instance, const GuestRegion *region, MmSource *source,
                                       uint64_t *offset) {
    Space space;
    int error = space_of(instance, &space);
    if (error) return error;
    for (unsigned a = 0; a < legacy_count; ++a) {
        uint64_t start = region->start.value;
        if (start < legacy[a].address || start - legacy[a].address >= legacy[a].size ||
            region->size > legacy[a].size - (start - legacy[a].address))
            continue;
        lock(&space);
        KernelSysvSegment segment = space.area->segments[legacy[a].segment];
        unlock(&space);
        if (!segment.used) return -LINUX_ENOENT;
        *offset = start - legacy[a].address;
        int readonly = (region->permissions & GUEST_SHARED_NO_WRITE) != 0;
        uint64_t identity;
        *source = (MmSource){.writable = !readonly, .shared_no_write = readonly};
        error = kernel_tmpfs_segment_object(instance, segment.mount, segment.node, *offset + region->size,
                                            &source->host_file, &source->length, &identity);
        if (error) return error;
        source->object = kernel_object_tmpfs_key(identity);
        return 0;
    }
    return -LINUX_ENOENT;
}

// An attach of a version 0 snapshot is mapped again (restore_sysv_region): a removed segment's node
// is its mappings' alone once the last of them is (they count with every attach, in
// kernel_sysv_snapshot_attached).
void kernel_sysv_snapshot_legacy_attached(Instance *instance, const GuestRegion *region) {
    Space space;
    if (space_of(instance, &space) || !space.instance) return;
    uint32_t mount = 0;
    uint64_t release = 0;
    lock(&space);
    for (unsigned a = 0; a < legacy_count; ++a) {
        if (legacy[a].address != region->start.value) continue;
        KernelSysvSegment *segment = &space.area->segments[legacy[a].segment];
        legacy[a].address = 0; // counted once
        int pending = 0;
        for (unsigned b = 0; b < legacy_count; ++b) pending |= legacy[b].address && legacy[b].segment == legacy[a].segment;
        if (segment->destroyed && segment->held && !pending) {
            segment->held = 0;
            mount = segment->mount;
            release = segment->node;
        }
    }
    unlock(&space);
    if (release) kernel_tmpfs_segment_release(instance, mount, release);
}

void kernel_sysv_snapshot_attached(Instance *instance, const GuestMemory *memory) {
    Space space;
    if (space_of(instance, &space) || !space.instance || !space.instance->objects) return;
    lock(&space);
    for (size_t r = 0; r < memory->region_count; ++r) {
        const GuestRegion *region = guest_region_at(memory, r);
        if (region->offset || !kernel_object_valid(region->object)) continue;
        for (uint32_t i = 0; i < space.area->segments_used; ++i) {
            const KernelSysvSegment *segment = &space.area->segments[i];
            if (segment->used && segment->identity &&
                kernel_object_same(segment_object(&space, segment), region->object)) {
                kernel_object_attach(space.instance->objects, region->object, 1);
                break;
            }
        }
    }
    unlock(&space);
}
