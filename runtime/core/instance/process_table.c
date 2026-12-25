// The process table (process_table.h): records found by id, one lock, and Linux's rules for
// fork, exit, wait, reparenting, process groups, sessions and controlling terminals.

#include "core/fs/mount_space.h"
#include "core/instance/process_table.h"
#include "core/fd/fd_table.h"
#include "abi/darwin/sandbox.h"
#include "core/linux_errno.h"
#include "core/event/park.h"
#include "core/host_sync.h"

#include <assert.h>
#include <string.h>

enum {
    SLOT_MASK = KERNEL_PID_SLOTS - 1,
    // After the ids wrap around, they start again here, as Linux's RESERVED_PIDS.
    FIRST_AFTER_WRAP = 300,
    LINUX_SIGCHLD = 17,
    CLD_EXITED = 1, CLD_KILLED, CLD_DUMPED, CLD_TRAPPED, CLD_STOPPED, CLD_CONTINUED,
    // A process can have this many notices from one change: its parent, and the reaper its
    // children go to; ending several host processes at once (a vfork child and its parent) more.
    NOTICES = 8,
    // The zombies one change announces with a signal (KERNEL_PID_NOTICE_PENDING): the one that
    // ended, and the zombie children it leaves to their reaper. Past this many, a zombie is
    // waitable at once, as all were before.
    PENDING = 32,
    // Groups one change hangs up (SIGHUP, and SIGCONT but for a leader's exit): a session's
    // foreground group, and groups its end orphans. More are not told.
    HANGUPS = 8,
    LINUX_SIGHUP = 1, LINUX_SIGCONT = 18,
    // Linux's si_codes of a signal from a process (kill) and from the kernel, and its first
    // real-time signal.
    SI_USER_ = 0, SI_KERNEL_ = 0x80, SIGRTMIN_ = 32,
    // The job control signals: the stops, which a SIGCONT cancels (and the other way round).
    SIGSTOP_ = 19, SIGTSTP_ = 20, SIGTTIN_ = 21, SIGTTOU_ = 22,
    // A pass over the records queues for this many processes at most (signal_group).
    SIGNAL_BATCH = 64,
    // Spins before the lock's holder is checked: each yields once spinning has not been enough.
    SPINS_BEFORE_YIELD = 64,
    // Looks a WNOHANG wait takes, yielding between them, for a zombie whose notice is going out.
    WNOHANG_LOOKS = 100000,
    YIELDS_BEFORE_CHECK = 1024,
};

_Static_assert((KERNEL_PID_SLOTS & SLOT_MASK) == 0, "KERNEL_PID_SLOTS is a power of two");

typedef struct {
    KernelPidNotice notices[NOTICES];
    unsigned count;
    int32_t pending[PENDING]; // the zombies these notices announce, hidden from waits until sent
    unsigned pending_count;
    struct {
        int32_t pgid;
        int cont; // SIGCONT after SIGHUP
    } hangups[HANGUPS];
    unsigned hangup_count;
    int32_t namespace_members[KERNEL_PID_SLOTS]; // what the end of a namespace's init kills
    unsigned namespace_member_count;
    int parent_deaths; // some thread's parent death signal is due (KernelPidRecord.pdeath_pending)
    int lifecycle;
} Notices;

// ---- The lock -----------------------------------------------------------------------------------

// Positive int32_t guest IDs occupy the lower half, including host-assigned IDs.
#define HOST_LOCK_BIT (UINT32_C(1) << 31)

static uint32_t holder_token(const KernelProcessTable *table) {
    if (table->lock_host > 0) return HOST_LOCK_BIT | (uint32_t)table->lock_host;
    return table->self > 0 ? (uint32_t)table->self : HOST_LOCK_BIT;
}

static KernelPidRecord *find_unlocked(KernelPidTable *records, int32_t id);

// The slots that ever held a record are those below `used`, which only grows: the ones above it
// are free, and a scan does not touch them, so that the pages of a table in fresh shared memory
// are faulted in as records fill them (core/instance/instance.h, "Zeroed is empty").
static unsigned used_slots(const KernelPidTable *records) { return __atomic_load_n(&records->used, __ATOMIC_ACQUIRE); }

// The slot the `index`th look for `id` reads, of `used`: from the id's own slot on, wrapping, as
// a record is put in the first free slot from there (free_slot).
static unsigned probe(int32_t id, unsigned index, unsigned used) {
    unsigned home = (unsigned)id & SLOT_MASK;
    unsigned slot = (home < used ? home : 0) + index;
    return slot < used ? slot : slot - used;
}

// Whether the process that holds the lock is gone, as far as the host can tell.
static int holder_gone(KernelProcessTable *table, uint32_t holder) {
    if (!table->host || !table->host->alive || holder == HOST_LOCK_BIT) return 0;
    int64_t host = holder & ~HOST_LOCK_BIT;
    if (!(holder & HOST_LOCK_BIT)) {
        KernelPidRecord *record = find_unlocked(table->records, (int32_t)holder);
        host = record ? __atomic_load_n(&record->host, __ATOMIC_RELAXED) : 0;
    }
    return host && !table->host->alive(table->context, host);
}

// Process-local tracking of threads currently holding any shared instance lock word.
// Before a host process exits, kernel_ptable_exit_begin() closes the gate to new outermost lock
// acquisitions and waits for all sibling threads currently inside a critical section to unlock.
// Only a thread's outermost lock counts (a nested one is inside it), and it counts on its thread's
// stripe of the count, a line of its own, so that threads taking locks of different words share
// none: the exit sums the stripes.
enum { LOCK_STRIPES = 32 };
static struct {
    _Alignas(64) _Atomic uint32_t count;
} local_locks_held[LOCK_STRIPES];
static _Atomic uint32_t local_lock_stripes; // the next thread's stripe
static _Atomic uint32_t local_exiting;
static _Thread_local uint32_t thread_locks_held;
// How many of them are members' words (process_table.h): the others the broker may wait for.
static _Thread_local uint32_t thread_member_locks_held;
static _Thread_local _Atomic uint32_t *thread_stripe;

static _Atomic uint32_t *own_stripe(void) {
    if (!thread_stripe)
        thread_stripe = &local_locks_held[atomic_fetch_add_explicit(&local_lock_stripes, 1, memory_order_relaxed) %
                                          LOCK_STRIPES].count;
    return thread_stripe;
}

static uint32_t threads_inside(void) {
    uint32_t sum = 0;
    for (unsigned stripe = 0; stripe < LOCK_STRIPES; ++stripe)
        sum += atomic_load_explicit(&local_locks_held[stripe].count, memory_order_seq_cst);
    return sum;
}

static int enter_shared_lock(KernelProcessTable *table, int blocking) {
    if (thread_locks_held > 0) {
        // Already inside an outermost critical section: allow nested lock acquisition so this
        // thread can finish and release all held locks.
        ++thread_locks_held;
        return 1;
    }
    _Atomic uint32_t *stripe = own_stripe();
    for (;;) {
        if (atomic_load_explicit(&local_exiting, memory_order_acquire)) {
            if (!blocking) return 0;
            if (table && table->host && table->host->yield) table->host->yield();
            continue;
        }
        atomic_fetch_add_explicit(stripe, 1, memory_order_seq_cst);
        if (!atomic_load_explicit(&local_exiting, memory_order_seq_cst)) {
            ++thread_locks_held;
            return 1;
        }
        // Lost the race with kernel_ptable_exit_begin(): back out cleanly without touching *word.
        atomic_fetch_sub_explicit(stripe, 1, memory_order_release);
        if (!blocking) return 0;
        if (table && table->host && table->host->yield) table->host->yield();
    }
}

static void leave_shared_lock(void) {
    if (thread_locks_held > 0 && !--thread_locks_held) atomic_fetch_sub_explicit(own_stripe(), 1, memory_order_release);
}

static void index_rebuild(KernelPidTable *records);

void kernel_ptable_lock_word(KernelProcessTable *table, _Atomic uint32_t *word) {
    (void)enter_shared_lock(table, 1);
    uint32_t token = holder_token(table);
    for (unsigned spins = 0;; ++spins) {
        uint32_t holder = 0;
        if (atomic_compare_exchange_weak_explicit(word, &holder, token, memory_order_acquire, memory_order_relaxed))
            return;
        // If this host process started exiting while we were still waiting for our outermost lock,
        // drop our reservation and park so exit does not wait on another host process's lock.
        if (thread_locks_held == 1 && atomic_load_explicit(&local_exiting, memory_order_acquire)) {
            leave_shared_lock();
            for (;;) {
                if (table && table->host && table->host->yield) table->host->yield();
            }
        }
        if (spins < SPINS_BEFORE_YIELD) continue;
        if (table->host && table->host->yield) table->host->yield();
        if ((spins - SPINS_BEFORE_YIELD) % YIELDS_BEFORE_CHECK != YIELDS_BEFORE_CHECK - 1 || !holder) continue;
        // The holder ended without letting go (its host process was killed): take it over.
        if (holder_gone(table, holder) &&
            atomic_compare_exchange_strong_explicit(word, &holder, token, memory_order_acquire, memory_order_relaxed)) {
            // It may have left the pid table's index half changed.
            if (word == &table->records->lock) index_rebuild(table->records);
            return;
        }
    }
}

int kernel_ptable_try_lock_word(KernelProcessTable *table, _Atomic uint32_t *word) {
    if (!enter_shared_lock(table, 0)) return 0;
    uint32_t holder = 0;
    if (atomic_compare_exchange_strong_explicit(word, &holder, holder_token(table), memory_order_acquire,
                                                memory_order_relaxed))
        return 1;
    leave_shared_lock();
    return 0;
}

void kernel_ptable_unlock_word(_Atomic uint32_t *word) {
    atomic_store_explicit(word, 0, memory_order_release);
    leave_shared_lock();
}

void kernel_ptable_wait_member_word(KernelProcessTable *table, _Atomic uint32_t *word) {
    kernel_ptable_lock_word(table, word);
    ++thread_member_locks_held;
}

void kernel_ptable_lock_member_word(KernelProcessTable *table, _Atomic uint32_t *word) {
    assert(!table || !table->broker); // its holder may be waiting for this process's answer
    kernel_ptable_wait_member_word(table, word);
}

int kernel_ptable_try_lock_member_word(KernelProcessTable *table, _Atomic uint32_t *word) {
    if (!kernel_ptable_try_lock_word(table, word)) return 0;
    ++thread_member_locks_held;
    return 1;
}

void kernel_ptable_unlock_member_word(_Atomic uint32_t *word) {
    if (thread_member_locks_held) --thread_member_locks_held;
    kernel_ptable_unlock_word(word);
}

int kernel_ptable_may_ask_broker(void) { return thread_locks_held == thread_member_locks_held; }

void kernel_ptable_exit_begin(KernelProcessTable *table) {
    atomic_store_explicit(&local_exiting, 1, memory_order_seq_cst);
    for (unsigned spins = 0; spins < 1000000u; ++spins) {
        if (threads_inside() <= (thread_locks_held ? 1u : 0u)) break;
        if (spins >= SPINS_BEFORE_YIELD && table && table->host && table->host->yield) table->host->yield();
    }
}

int kernel_ptable_exit_begun(void) { return atomic_load_explicit(&local_exiting, memory_order_acquire) != 0; }

void kernel_ptable_after_fork(void) {
    thread_locks_held = 0;
    thread_member_locks_held = 0;
    for (unsigned stripe = 0; stripe < LOCK_STRIPES; ++stripe)
        atomic_store_explicit(&local_locks_held[stripe].count, 0, memory_order_relaxed);
    atomic_store_explicit(&local_exiting, 0, memory_order_relaxed);
}

static void lock(KernelProcessTable *table) { kernel_ptable_lock_word(table, &table->records->lock); }
static void unlock(KernelProcessTable *table) { kernel_ptable_unlock_word(&table->records->lock); }

int kernel_ptable_hostname(KernelProcessTable *table, char hostname[KERNEL_HOSTNAME_BYTES], int set) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    if (set) memcpy(table->records->hostname, hostname, KERNEL_HOSTNAME_BYTES);
    else memcpy(hostname, table->records->hostname, KERNEL_HOSTNAME_BYTES);
    unlock(table);
    return 0;
}

int kernel_ptable_darwin_mempath(KernelProcessTable *table, char mempath[KERNEL_DARWIN_MEMPATH_BYTES], int set) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    if (set) memcpy(table->records->darwin_mempath, mempath, KERNEL_DARWIN_MEMPATH_BYTES);
    else memcpy(mempath, table->records->darwin_mempath, KERNEL_DARWIN_MEMPATH_BYTES);
    unlock(table);
    return 0;
}

int kernel_ptable_darwin_external_root(KernelProcessTable *table) {
    if (!table) return 0;
    lock(table);
    int external = (table->records->flags & KERNEL_PID_TABLE_DARWIN_EXTERNAL_ROOT) != 0;
    unlock(table);
    return external;
}

void kernel_ptable_darwin_boot_salt(KernelProcessTable *table, uint64_t salt[2]) {
    lock(table);
    uint64_t *shared = table->records->darwin_boot_salt;
    if (!shared[0] && !shared[1]) {
        shared[0] = salt[0];
        shared[1] = salt[1];
    }
    salt[0] = shared[0];
    salt[1] = shared[1];
    unlock(table);
}

static void signal_group(KernelProcessTable *table, int32_t pgid, int signal);
static void detach_tracees(KernelProcessTable *table, Notices *notices, int32_t tracer, int32_t tgid);
static KernelPtraceRecord *trace_at(KernelPidTable *records, const KernelPidRecord *record);
static int thread_exit_traced(KernelProcessTable *table, Notices *notices, KernelPidRecord *record, int32_t status);
static void exit_reported(KernelProcessTable *table, Notices *notices, KernelPidRecord *record);
static void trace_ends(KernelPidTable *records, Notices *notices, KernelPidRecord *record, int process_ends);
static void remote_ends(KernelPidTable *records, Notices *notices, int32_t tid, int32_t tgid);
static int reaped_at_once(KernelPidTable *records, const KernelPidRecord *child);

static void add_hangup(Notices *notices, int32_t pgid, int cont) {
    if (pgid <= 0) return;
    for (unsigned index = 0; index < notices->hangup_count; ++index)
        if (notices->hangups[index].pgid == pgid) {
            notices->hangups[index].cont |= cont;
            return;
        }
    if (notices->hangup_count < HANGUPS) {
        notices->hangups[notices->hangup_count].pgid = pgid;
        notices->hangups[notices->hangup_count++].cont = cont;
    }
}

// ---- Records ------------------------------------------------------------------------------------

// Without the table's lock, for holder_gone(): it looks at every slot, from the one the id hashes to on.
static KernelPidRecord *find_unlocked(KernelPidTable *records, int32_t id) {
    if (id <= 0) return NULL;
    unsigned used = used_slots(records);
    for (unsigned index = 0; index < used; ++index) {
        KernelPidRecord *record = &records->records[probe(id, index, used)];
        if (__atomic_load_n(&record->state, __ATOMIC_RELAXED) != KERNEL_PID_FREE &&
            __atomic_load_n(&record->id, __ATOMIC_RELAXED) == id)
            return record;
    }
    return NULL;
}

// The index of the live records, under the table's lock: which slots hold one (live_bitmap), and by
// id (id_heads, chained through the records).
static void index_link(KernelPidTable *records, KernelPidRecord *record) {
    unsigned slot = (unsigned)(record - records->records);
    records->live_bitmap[slot >> 6] |= UINT64_C(1) << (slot & 63u);
    unsigned bucket = (unsigned)record->id & SLOT_MASK;
    uint16_t head = records->id_heads[bucket];
    record->id_prev = 0;
    record->id_next = head;
    if (head) records->records[head - 1].id_prev = (uint16_t)(slot + 1);
    records->id_heads[bucket] = (uint16_t)(slot + 1);
}

static void index_unlink(KernelPidTable *records, KernelPidRecord *record) {
    unsigned slot = (unsigned)(record - records->records);
    records->live_bitmap[slot >> 6] &= ~(UINT64_C(1) << (slot & 63u));
    if (record->id_prev) records->records[record->id_prev - 1].id_next = record->id_next;
    else records->id_heads[(unsigned)record->id & SLOT_MASK] = record->id_next;
    if (record->id_next) records->records[record->id_next - 1].id_prev = record->id_prev;
    record->id_prev = record->id_next = 0;
}

// The index from the records themselves: its last holder may have ended in the middle of a change.
static void index_rebuild(KernelPidTable *records) {
    memset(records->live_bitmap, 0, sizeof(records->live_bitmap));
    memset(records->id_heads, 0, sizeof(records->id_heads));
    for (unsigned slot = 0; slot < used_slots(records); ++slot)
        if (records->records[slot].state != KERNEL_PID_FREE && records->records[slot].id > 0)
            index_link(records, &records->records[slot]);
}

static KernelPidRecord *find(KernelPidTable *records, int32_t id) {
    if (id <= 0) return NULL;
    for (uint16_t at = records->id_heads[(unsigned)id & SLOT_MASK]; at; at = records->records[at - 1].id_next) {
        KernelPidRecord *record = &records->records[at - 1];
        if (record->id == id) return record;
    }
    return NULL;
}

// The first live slot from `start` on, or KERNEL_PID_SLOTS.
static unsigned next_live_slot(const KernelPidTable *records, unsigned start) {
    unsigned max_words = (used_slots(records) + 63u) >> 6;
    for (unsigned w = start >> 6; w < max_words; ++w) {
        uint64_t bits = records->live_bitmap[w];
        if (w == (start >> 6)) bits &= ~UINT64_C(0) << (start & 63u);
        if (bits) return (w << 6) + (unsigned)__builtin_ctzll(bits);
    }
    return KERNEL_PID_SLOTS;
}

// The first process from slot `start` on, or NULL.
static KernelPidRecord *next_live_process(KernelPidTable *records, unsigned start) {
    for (unsigned slot = next_live_slot(records, start); slot < KERNEL_PID_SLOTS; slot = next_live_slot(records, slot + 1))
        if (records->records[slot].kind == KERNEL_PID_PROCESS) return &records->records[slot];
    return NULL;
}

static KernelPidRecord *find_process(KernelPidTable *records, int32_t pid) {
    KernelPidRecord *record = find(records, pid);
    return record && record->kind == KERNEL_PID_PROCESS ? record : NULL;
}

static KernelPidRecord *live_process(KernelPidTable *records, int32_t pid) {
    KernelPidRecord *record = find_process(records, pid);
    return record && record->state != KERNEL_PID_ZOMBIE ? record : NULL;
}

// record is the name the loop declares, which cannot be parenthesized.
// NOLINTBEGIN(bugprone-macro-parentheses)
#define FOR_EACH_PROCESS(table_records, record)                                                     \
    for (KernelPidRecord *record = next_live_process((table_records), 0); record;                   \
         record = next_live_process((table_records), (unsigned)(record - (table_records)->records) + 1))
// NOLINTEND(bugprone-macro-parentheses)

static KernelDarwinCoalition *find_coalition(KernelPidTable *records, uint64_t id) {
    if (id)
        for (size_t i = 0; i < KERNEL_DARWIN_COALITIONS; ++i)
            if (records->darwin_coalitions[i].id == id) return &records->darwin_coalitions[i];
    return NULL;
}

static int coalition_has_members(KernelPidTable *records, const KernelDarwinCoalition *coalition) {
    FOR_EACH_PROCESS(records, process) {
        if (process->state != KERNEL_PID_ZOMBIE && process->darwin_coalitions.id[coalition->type] == coalition->id)
            return 1;
    }
    return 0;
}

int kernel_ptable_create_coalition(KernelProcessTable *table, int32_t pid, unsigned flags, uint64_t *id) {
    if (!table) return -LINUX_ENOSYS;
    unsigned type = (flags >> 4) & 15u;
    if ((flags & ~0xff3u) || type >= KERNEL_DARWIN_COALITION_TYPES) return -LINUX_EINVAL;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *owner = live_process(records, pid);
    int error = owner ? -LINUX_ENOSPC : -LINUX_ESRCH;
    if (owner && records->last_darwin_coalition != UINT64_MAX) {
        for (size_t i = 0; i < KERNEL_DARWIN_COALITIONS; ++i) {
            KernelDarwinCoalition *coalition = &records->darwin_coalitions[i];
            if (coalition->id) {
                KernelPidRecord *previous = live_process(records, coalition->owner_pid);
                if ((previous && previous->identity == coalition->owner) || coalition_has_members(records, coalition))
                    continue;
            }
            *id = ++records->last_darwin_coalition;
            *coalition = (KernelDarwinCoalition){.id = *id, .owner = owner->identity, .owner_pid = pid,
                                               .flags = flags, .type = type};
            error = 0;
            break;
        }
    }
    unlock(table);
    return error;
}

int kernel_ptable_end_coalition(KernelProcessTable *table, int32_t pid, uint64_t id, int reap) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *caller = live_process(records, pid);
    KernelDarwinCoalition *coalition = find_coalition(records, id);
    int error = 0;
    if (!coalition || !caller) error = -LINUX_ESRCH;
    else if (coalition->owner != caller->identity) error = -LINUX_EPERM;
    else if (reap) {
        if (!coalition->terminating || coalition_has_members(records, coalition)) error = -LINUX_EBUSY;
        else *coalition = (KernelDarwinCoalition){0};
    } else if (coalition->terminating) error = -LINUX_EALREADY;
    else coalition->terminating = 1;
    unlock(table);
    return error;
}

int kernel_ptable_name_coalition(KernelProcessTable *table, int32_t pid, uint64_t id, const char *name) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    KernelPidRecord *caller = live_process(table->records, pid);
    KernelDarwinCoalition *coalition = find_coalition(table->records, id);
    int error = 0;
    if (!coalition || !caller) error = -LINUX_ESRCH;
    else if (coalition->owner != caller->identity) error = -LINUX_EPERM;
    else if (coalition->type != 1) error = -LINUX_EINVAL; // only a Jetsam coalition has a name
    else {
        memset(coalition->name, 0, sizeof(coalition->name));
        size_t length = strlen(name);
        if (length >= sizeof(coalition->name)) length = sizeof(coalition->name) - 1;
        memcpy(coalition->name, name, length);
    }
    unlock(table);
    return error;
}

#define COALITION_MAX_WRITE_BYTES (UINT64_C(1) << 44)

int kernel_ptable_set_coalition_write_limit(KernelProcessTable *table, int32_t pid, uint64_t id, int64_t mib) {
    if (!table) return -LINUX_ENOSYS;
    if (mib < -1 || !mib || mib > (int64_t)(COALITION_MAX_WRITE_BYTES >> 20)) return -LINUX_EINVAL;
    lock(table);
    KernelPidRecord *caller = live_process(table->records, pid);
    KernelDarwinCoalition *coalition = find_coalition(table->records, id);
    int error = 0;
    if (!coalition || !caller) error = -LINUX_ESRCH;
    else if (coalition->owner != caller->identity) error = -LINUX_EPERM;
    else if (coalition->type != 0) error = -LINUX_EINVAL;
    else {
        coalition->write_threshold = mib > 0 ? (uint64_t)mib << 20 : 0;
        coalition->write_bytes = 0;
        coalition->write_epoch_ns = kernel_clock_monotonic_ns();
    }
    unlock(table);
    return error;
}

uint64_t kernel_ptable_charge_coalition_write(KernelProcessTable *table, uint64_t id, uint64_t bytes) {
    const int64_t day_ns = INT64_C(86400000000000);
    lock(table);
    KernelDarwinCoalition *coalition = find_coalition(table->records, id);
    uint64_t exceeded = 0;
    if (coalition && coalition->write_threshold) {
        int64_t now = kernel_clock_monotonic_ns();
        if (now - coalition->write_epoch_ns >= day_ns) {
            coalition->write_bytes = 0;
            coalition->write_epoch_ns = now;
        }
        coalition->write_bytes = bytes > UINT64_MAX - coalition->write_bytes ? UINT64_MAX : coalition->write_bytes + bytes;
        if (coalition->write_bytes >= coalition->write_threshold) {
            exceeded = coalition->write_threshold;
            coalition->write_threshold = exceeded <= COALITION_MAX_WRITE_BYTES / 4 ? exceeded * 4 : 0;
        }
    }
    unlock(table);
    return exceeded;
}

int kernel_ptable_join_spawn_coalitions(KernelProcessTable *table, int32_t pid,
                                        const KernelDarwinCoalitionMembership *membership) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *child = live_process(records, pid);
    KernelPidRecord *parent = child ? live_process(records, child->parent) : NULL;
    int error = parent ? 0 : -LINUX_ESRCH;
    for (unsigned type = 0; !error && type < KERNEL_DARWIN_COALITION_TYPES; ++type) {
        if (!membership->id[type]) continue;
        const KernelDarwinCoalition *coalition = find_coalition(records, membership->id[type]);
        if (!coalition || coalition->terminating) error = -LINUX_ESRCH;
        else if (coalition->owner != parent->identity) error = -LINUX_EPERM;
        else if (coalition->type != type || membership->role[type] > 3) error = -LINUX_EINVAL;
    }
    if (!error)
        for (unsigned type = 0; type < KERNEL_DARWIN_COALITION_TYPES; ++type) {
            if (!membership->id[type]) continue;
            child->darwin_coalitions.id[type] = membership->id[type];
            child->darwin_coalitions.role[type] = membership->role[type];
        }
    unlock(table);
    return error;
}

// Linux does not hand out an id that is still some group's or session's.
static int in_use(KernelPidTable *records, int32_t id) {
    if (find(records, id)) return 1;
    FOR_EACH_PROCESS(records, record) {
        if (record->pgid == id || record->sid == id) return 1;
    }
    return 0;
}

static KernelPidRecord *free_slot(KernelPidTable *records, int32_t id) {
    unsigned used = used_slots(records);
    for (unsigned index = 0; index < KERNEL_PID_SLOTS; ++index) {
        unsigned slot = ((unsigned)id + index) & SLOT_MASK;
        if (slot < used && records->records[slot].state != KERNEL_PID_FREE) continue;
        if (slot >= used) __atomic_store_n(&records->used, slot + 1, __ATOMIC_RELEASE);
        return &records->records[slot];
    }
    return NULL;
}

// The next id after the last one handed out that nothing uses, or -EAGAIN.
static int32_t allocate(KernelPidTable *records) {
    int32_t id = records->last;
    for (int32_t tries = 0; tries < KERNEL_PID_MAX; ++tries) {
        if (++id >= KERNEL_PID_MAX) id = FIRST_AFTER_WRAP;
        if (in_use(records, id)) continue;
        records->last = id;
        return id;
    }
    return -LINUX_EAGAIN;
}

static KernelPidProgram *program_of(KernelPidTable *records, const KernelPidRecord *record) {
    return &records->programs[record - records->records];
}

static KernelPidNamespace *pidns_find(KernelPidTable *records, uint32_t id) {
    if (!id) return NULL;
    for (unsigned i = 0; i < KERNEL_PID_NAMESPACES; ++i)
        if (records->pid_namespaces[i].id == id) return &records->pid_namespaces[i];
    return NULL;
}

static int pidns_contains(KernelPidTable *records, const KernelPidNamespace *scope, uint32_t member) {
    if (!scope) return 1;
    for (const KernelPidNamespace *ns = pidns_find(records, member); ns; ns = pidns_find(records, ns->parent)) {
        if (ns == scope) return 1;
        if (ns->depth <= scope->depth) break;
    }
    return 0;
}

static void pidns_put(KernelPidTable *records, uint32_t id) {
    for (KernelPidNamespace *ns = pidns_find(records, id); ns && !--ns->references;
         ns = pidns_find(records, id)) {
        id = ns->parent;
        kernel_userns_release(&records->user_namespaces, ns->owner);
        *ns = (KernelPidNamespace){0};
    }
}

static int32_t pidns_allocate(KernelPidTable *records, KernelPidNamespace *ns) {
    if (ns->dead) return -LINUX_ENOMEM;
    unsigned depth = ns->depth - 1;
    unsigned id = ns->last;
    for (unsigned tries = 0; tries < KERNEL_PID_MAX - 2; ++tries) {
        if (++id >= KERNEL_PID_MAX) id = 2; // PID 1 belongs to the init for the lifetime of ns.
        int used = 0;
        for (unsigned i = next_live_slot(records, 0); i < KERNEL_PID_SLOTS; i = next_live_slot(records, i + 1)) {
            const KernelPidRecord *record = &records->records[i];
            if ((record->ns_pid[depth] == id || record->ns_pgid[depth] == id || record->ns_sid[depth] == id) &&
                pidns_contains(records, ns, record->pid_namespace)) {
                used = 1;
                break;
            }
        }
        if (!used) return ns->last = (uint16_t)id;
    }
    return -LINUX_EAGAIN;
}

// Allocate all ancestor names before publishing the new record. Cursor gaps after a failed
// allocation are harmless and no lookup can see the unfinished record.
static int pidns_assign(KernelPidTable *records, const KernelPidRecord *parent, uint16_t *ids) {
    for (KernelPidNamespace *ns = parent ? pidns_find(records, parent->pid_namespace) : NULL; ns;
         ns = pidns_find(records, ns->parent)) {
        int32_t id = pidns_allocate(records, ns);
        if (id < 0) return id;
        ids[ns->depth - 1] = (uint16_t)id;
    }
    return 0;
}

static const KernelPidNamespace *pidns_for(KernelPidTable *records, int32_t observer) {
    const KernelPidRecord *record = find(records, observer);
    return record ? pidns_find(records, record->pid_namespace) : NULL;
}

static int32_t pidns_visible(KernelPidTable *records, const KernelPidNamespace *ns, int32_t target) {
    if (!ns || target <= 0) return target;
    const KernelPidRecord *record = find(records, target);
    return record && pidns_contains(records, ns, record->pid_namespace) ? record->ns_pid[ns->depth - 1] : 0;
}

static int32_t pidns_group(KernelPidTable *records, const KernelPidNamespace *ns, int32_t id, int session,
                           int resolve) {
    if (!ns || id <= 0) return id;
    unsigned depth = ns->depth - 1;
    FOR_EACH_PROCESS(records, record) {
        int32_t canonical = session ? record->sid : record->pgid;
        int32_t visible = session ? record->ns_sid[depth] : record->ns_pgid[depth];
        if ((resolve ? visible : canonical) == id && pidns_contains(records, ns, record->pid_namespace))
            return resolve ? canonical : visible;
    }
    return 0;
}

static void ns_file_close(KernelPidTable *records, int32_t pid, uint32_t id) {
    KernelUserNamespaces *store = &records->user_namespaces;
    const KernelUserNsFile *file = kernel_userns_file(store, id);
    uint32_t ns = file ? file->pid_target : 0;
    kernel_userns_file_close(store, pid, id);
    if (ns && !kernel_userns_file(store, id)) pidns_put(records, ns);
}

void kernel_ptable_ns_file_close_locked(KernelProcessTable *table, int32_t pid, uint32_t id) {
    ns_file_close(table->records, pid, id);
}

static void ns_files_exit(KernelPidTable *records, int32_t pid) {
    KernelUserNamespaces *store = &records->user_namespaces;
    if (!store->last_file) return;
    for (unsigned i = 0; i < KERNEL_USERNS_FILE_HOLDS; ++i) {
        const KernelUserNsFileHold *hold = &store->holds[i];
        if (hold->id && hold->pid == pid) ns_file_close(records, pid, hold->id);
    }
}

// Publish even an unrequested exit: the observer needs to retire that watch.
static void sync_watch_ready(KernelProcessWatch *watch) {
    atomic_store_explicit(&watch->ready, watch->pending.events || watch->pending.ended, memory_order_release);
}

static void clear_process_watch(KernelProcessWatch *watch) {
    watch->observer = watch->target = 0;
    watch->interest = 0;
    watch->pending = (KernelProcessLifecycle){0};
    sync_watch_ready(watch);
}

static void forget_process_watches(KernelPidTable *records, uint64_t observer) {
    for (unsigned i = 0; i < records->process_watches_used; ++i) {
        KernelProcessWatch *watch = &records->process_watches[i];
        if (watch->observer == observer) clear_process_watch(watch);
    }
}

static int publish_process_event(KernelPidTable *records, const KernelPidRecord *target, uint32_t event, int status) {
    int published = 0;
    for (unsigned i = 0; i < records->process_watches_used; ++i) {
        KernelProcessWatch *watch = &records->process_watches[i];
        if (watch->target != target->identity || (!(watch->interest & event) && event != KERNEL_PROC_EXIT))
            continue;
        watch->pending.events |= watch->interest & event;
        if (event == KERNEL_PROC_EXIT) {
            watch->pending.ended = 1;
            watch->pending.status = status;
        }
        ++watch->pending.revision;
        sync_watch_ready(watch);
        published = 1;
    }
    return published;
}

static void wake_lifecycle(KernelProcessTable *table, int published) {
    if (published && table->host && table->host->lifecycle) table->host->lifecycle(table->context);
}

static void drop_darwin_sandbox(KernelPidTable *records, KernelPidRecord *record) {
    record->darwin_sandbox_permissive = 0;
    if (record->darwin_sandbox) {
        --records->darwin_sandbox_policies[record->darwin_sandbox - 1].references;
        record->darwin_sandbox = 0;
    }
}

static void drop_queued(KernelPidTable *records, unsigned slot);

static void release(KernelPidTable *records, KernelPidRecord *record) {
    // A reaped process a pidfd names: its status stays (KernelPidExit).
    if (record->kind == KERNEL_PID_PROCESS && record->state == KERNEL_PID_ZOMBIE && record->pidfd)
        records->exits[records->exits_next++ % KERNEL_PID_EXITS] =
            (KernelPidExit){.identity = record->identity, .status = record->status,
                            .pid_namespace = record->pid_namespace};
    if (record->kind == KERNEL_PID_PROCESS) {
        drop_queued(records, (unsigned)(record - records->records));
        drop_darwin_sandbox(records, record);
        ns_files_exit(records, record->id);
        forget_process_watches(records, record->identity);
    }
    if (record->cred.user_namespace) kernel_userns_release(&records->user_namespaces, record->cred.user_namespace);
    kernel_group_lists_release(&records->group_lists, record->cred.group_list);
    pidns_put(records, record->pid_namespace);
    records->child_signals[record - records->records].info.ssi_signo = 0;
    memset(program_of(records, record), 0, sizeof(KernelPidProgram));
    // A request it made goes with it: its answer, if one comes, finds nobody (kernel_ptable_remote_answer).
    KernelRemoteRequest *request = &records->remote[record - records->records];
    if (request->state == KERNEL_REMOTE_POSTED || request->state == KERNEL_REMOTE_TAKEN)
        atomic_fetch_sub_explicit(&records->remote_open, 1, memory_order_relaxed);
    request->state = KERNEL_REMOTE_FREE;
    request->sequence++;
    records->spaces[record - records->records] = 0;
    // Its tracing goes with it; a stopped thread sleeping on `wake` is gone with its process.
    KernelPtraceRecord *trace = &records->ptrace[record - records->records];
    uint32_t wake = atomic_load_explicit(&trace->wake, memory_order_relaxed);
    memset(trace, 0, sizeof(*trace));
    atomic_store_explicit(&trace->wake, wake + 1, memory_order_release);
    index_unlink(records, record);
    memset(record, 0, sizeof(*record));
}

static void copy_comm(char out[KERNEL_PID_COMM], const char *name) {
    memset(out, 0, KERNEL_PID_COMM);
    if (!name) return;
    const char *slash = strrchr(name, '/');
    if (slash) name = slash + 1;
    strncpy(out, name, KERNEL_PID_COMM - 1);
}

// ---- Setting up ---------------------------------------------------------------------------------

void kernel_ptable_format(KernelPidTable *records) {
    records->magic = KERNEL_PID_TABLE_MAGIC;
    records->version = KERNEL_PID_TABLE_VERSION;
    records->size = sizeof(*records);
}

int kernel_ptable_check(const KernelPidTable *records) {
    return records->magic == KERNEL_PID_TABLE_MAGIC && records->version == KERNEL_PID_TABLE_VERSION &&
                   records->size == sizeof(*records)
               ? 0
               : -LINUX_EINVAL;
}

int kernel_ptable_insert(KernelPidTable *records, const KernelPidRecord *record, const KernelPidProgram *program) {
    if (record->id <= 0 || record->state == KERNEL_PID_FREE) return -LINUX_EINVAL;
    if (find(records, record->id)) return -LINUX_EEXIST;
    KernelPidRecord *slot = free_slot(records, record->id);
    if (!slot) return -LINUX_EAGAIN;
    *slot = *record;
    slot->id_next = slot->id_prev = 0;
    index_link(records, slot);
    *program_of(records, slot) = *program;
    return 0;
}

int kernel_ptable_restore_identities(KernelPidTable *records) {
    unsigned used = used_slots(records);
    for (unsigned i = 0; i < used; ++i) {
        const KernelPidRecord *record = &records->records[i];
        if (record->state == KERNEL_PID_FREE) continue;
        if (records->last_identity < record->identity) records->last_identity = record->identity;
        if (records->last_identity < record->group_identity) records->last_identity = record->group_identity;
    }
    if (records->last_identity > INT64_MAX) return -LINUX_EINVAL;
    for (unsigned i = 0; i < used; ++i) {
        KernelPidRecord *record = &records->records[i];
        if (record->state != KERNEL_PID_FREE && !record->identity) record->identity = ++records->last_identity;
    }
    FOR_EACH_PROCESS(records, record) {
        if (record->group_identity) continue;
        const KernelPidRecord *leader = find_process(records, record->pgid);
        if (leader) {
            record->group_identity = leader->identity;
            continue;
        }
        FOR_EACH_PROCESS(records, member) {
            if (member->pgid != record->pgid) continue;
            if (!member->group_identity) member->group_identity = member->identity;
            record->group_identity = member->group_identity;
            break;
        }
    }
    return 0;
}

void kernel_ptable_attach(KernelProcessTable *table, KernelPidTable *records, const KernelProcessTableHost *host,
                          void *context) {
    *table = (KernelProcessTable){.records = records, .host = host, .context = context};
}

// ---- Notices ------------------------------------------------------------------------------------

// Parent `parent_id`'s waits have something new to see: its counter moves, and the change's
// notice for it, which wakes them, is returned (signal 0 until the caller sets one). NULL for a
// parent that is gone, or when there is no room left: its waits still see the counter change at
// their next look.
static KernelPidNotice *wake_parent(KernelPidTable *records, Notices *notices, int32_t parent_id) {
    KernelPidRecord *parent = live_process(records, parent_id);
    if (!parent) return NULL;
    atomic_fetch_add_explicit(&parent->events, 1, memory_order_release);
    KernelPidNotice *notice = NULL;
    for (unsigned index = 0; index < notices->count; ++index)
        if (notices->notices[index].pid == parent->id) {
            notice = &notices->notices[index];
            notice->host = parent->host;
            notice->events = &parent->events;
            return notice;
        }
    if (notices->count < NOTICES) {
        notice = &notices->notices[notices->count++];
        *notice = (KernelPidNotice){.pid = parent->id, .host = parent->host, .events = &parent->events};
    }
    return notice;
}

// The thread of its parent that a child belongs to: the one that waits for it with __WNOTHREAD,
// and that its SIGCHLD is for.
static int32_t wait_parent_tid(const KernelPidRecord *child) {
    return child->parent_tid ? child->parent_tid : child->parent;
}

// The SIGCHLD that says how child `child` changed: `code` and the exit code or signal. A zombie it
// announces stays hidden from its parent's waits until the notice is sent (deliver).
static void notice_parent(KernelProcessTable *table, Notices *notices, int32_t parent_id, KernelPidRecord *child,
                          int code, int value) {
    KernelPidTable *records = table->records;
    KernelPidNotice *notice = wake_parent(records, notices, parent_id);
    if (!notice) return;
    const KernelPidRecord *parent = find_process(records, parent_id);
    uint32_t uid = kernel_userns_from_canonical(&records->user_namespaces, parent->cred.user_namespace,
                                                KERNEL_UID_MAP, child->cred.uid);
    int sig = child->exit_signal;
    // Stops and continues are always reported with SIGCHLD, whatever the exit signal, and so is
    // anything to a tracer that is not the parent (Linux's exit_notify, ptrace_reparented).
    int job_change = code == CLD_STOPPED || code == CLD_CONTINUED || code == CLD_TRAPPED;
    int tracer = child->parent != parent_id;
    if (job_change || tracer) sig = LINUX_SIGCHLD;
    if (sig == LINUX_SIGCHLD &&
        ((parent->sigchld_policy & KERNEL_SIGCHLD_IGNORE) ||
         (job_change && (parent->sigchld_policy & KERNEL_SIGCHLD_NOSTOP)))) {
        return;
    }
    if (!sig) return;
    notice->signal = sig;
    notice->info = (LinuxSignalfdSiginfo){
        .ssi_signo = (uint32_t)notice->signal, .ssi_code = code,
        .child_event = notice->signal && notice->signal != LINUX_SIGCHLD,
        .ssi_pid = (uint32_t)pidns_visible(records, pidns_for(records, parent_id), child->id),
        .ssi_uid = uid == UINT32_MAX ? KERNEL_OVERFLOW_ID : uid, .ssi_status = value,
        .ssi_utime = child->user_ns / 10000000, .ssi_stime = child->system_ns / 10000000, // clock ticks
    };
    if (notice->signal == LINUX_SIGCHLD && table->host && table->host->child_signal_mailbox) {
        KernelChildSignal *pending = &records->child_signals[parent - records->records];
        int32_t thread = child->parent == parent_id ? wait_parent_tid(child) : parent_id;
        if (!pending->info.ssi_signo) // standard signals coalesce
            *pending = (KernelChildSignal){.info = notice->info, .thread = thread};
        notice->child_receiver = parent->child_receiver;
        notice->mailbox = 1;
        return;
    }
    if (child->state == KERNEL_PID_ZOMBIE && !tracer && notice->signal && notices->pending_count < PENDING) {
        child->flags |= KERNEL_PID_NOTICE_PENDING;
        notices->pending[notices->pending_count++] = child->id;
    }
}

// The notices of a change, sent once the lock is released. Then the zombies they announce become
// waitable, and their parents' waits look again: a wait never returns a child before the signal
// its end sent has gone out to the parent.
// The parent death signals that are due, as Linux's group_send_sig_info(SEND_SIG_NOINFO) from the
// ending thread, a batch at a time: each is taken off its thread's record under the lock and sent
// after it, as a zombie's pending notice is.
static void send_parent_deaths(KernelProcessTable *table) {
    struct {
        int32_t pid, from;
        uint32_t uid, signal;
    } batch[SIGNAL_BATCH];
    for (unsigned count = SIGNAL_BATCH; count == SIGNAL_BATCH;) {
        count = 0;
        lock(table);
        KernelPidTable *records = table->records;
        for (unsigned index = 0; index < used_slots(records) && count < SIGNAL_BATCH; ++index) {
            KernelPidRecord *thread = &records->records[index];
            if (thread->state == KERNEL_PID_FREE || !thread->pdeath_pending) continue;
            thread->pdeath_pending = 0;
            batch[count++] = (__typeof__(batch[0])){thread->tgid, thread->pdeath_from, thread->pdeath_uid,
                                                    thread->pdeath_signal};
        }
        unlock(table);
        for (unsigned i = 0; i < count; ++i) {
            const LinuxSignalfdSiginfo info = {.ssi_signo = batch[i].signal, .ssi_code = SI_USER_,
                                               .ssi_pid = (uint32_t)batch[i].from, .ssi_uid = batch[i].uid};
            kernel_ptable_queue_signal(table, batch[i].pid, 0, &info);
        }
    }
}

static void deliver(KernelProcessTable *table, const Notices *notices) {
    wake_lifecycle(table, notices->lifecycle);
    // SIGKILL from the kernel, for the processes of a namespace whose init ended.
    const LinuxSignalfdSiginfo kill = {.ssi_signo = 9, .ssi_code = SI_KERNEL_};
    for (unsigned i = 0; i < notices->namespace_member_count; ++i)
        kernel_ptable_queue_signal(table, notices->namespace_members[i], 0, &kill);
    if (notices->parent_deaths) send_parent_deaths(table);
    int notify = table->host && table->host->notify;
    for (unsigned index = 0; index < notices->count; ++index) {
        const KernelPidNotice *notice = &notices->notices[index];
        if (notice->signal && !notice->mailbox) kernel_ptable_queue_signal(table, notice->pid, 0, &notice->info);
        if (notify) table->host->notify(table->context, notice);
    }
    for (unsigned index = 0; index < notices->hangup_count; ++index) {
        signal_group(table, notices->hangups[index].pgid, LINUX_SIGHUP);
        if (notices->hangups[index].cont) signal_group(table, notices->hangups[index].pgid, LINUX_SIGCONT);
    }
    if (!notices->pending_count) return;
    Notices woken = {.count = 0};
    lock(table);
    for (unsigned index = 0; index < notices->pending_count; ++index) {
        KernelPidRecord *child = find_process(table->records, notices->pending[index]);
        if (!child || child->state != KERNEL_PID_ZOMBIE || !(child->flags & KERNEL_PID_NOTICE_PENDING)) continue;
        child->flags &= (uint8_t)~KERNEL_PID_NOTICE_PENDING;
        wake_parent(table->records, &woken, child->parent);
    }
    unlock(table);
    for (unsigned index = 0; notify && index < woken.count; ++index)
        table->host->notify(table->context, &woken.notices[index]);
}

// The lock goes, and the notices of what changed under it are sent, as one critical section of
// this host process (enter_shared_lock): a process that ends (kernel_ptable_exit_begin) waits for
// them to have gone out, since a change whose waiters were never woken (a remote call answered, a
// child ended) would leave them asleep for good.
static void unlock_and_deliver(KernelProcessTable *table, const Notices *notices) {
    (void)enter_shared_lock(table, 1); // nested in the lock's own: never refused
    unlock(table);
    deliver(table, notices);
    leave_shared_lock();
}

// How a wait status reads in a SIGCHLD or waitid: the code and its value.
static int status_code(int32_t status, int *value) {
    if ((status & 0x7f) == 0) {
        *value = (status >> 8) & 0xff;
        return CLD_EXITED;
    }
    if (status == 0xffff) {
        *value = 18; // SIGCONT
        return CLD_CONTINUED;
    }
    if ((status & 0xff) == 0x7f) {
        *value = (status >> 8) & 0xff;
        return CLD_STOPPED;
    }
    *value = status & 0x7f;
    return status & 0x80 ? CLD_DUMPED : CLD_KILLED;
}

// What a thread made by one with `from` starts with (Linux's sched_fork): the same, but that
// SCHED_RESET_ON_FORK puts a real-time or idle policy back to SCHED_OTHER, a negative nice value
// to 0, and itself away.
static KernelPidSched sched_forked(KernelPidSched from) {
    if (!from.reset_on_fork) return from;
    if (from.policy != KERNEL_SCHED_BATCH) from.policy = KERNEL_SCHED_OTHER;
    from.priority = 0;
    if (from.nice < 0) from.nice = 0;
    from.reset_on_fork = 0;
    return from;
}

// ---- Processes and threads ----------------------------------------------------------------------

static int32_t add_process(KernelProcessTable *table, int32_t pid, int32_t creator_tid, int exit_signal,
                           int64_t host, int64_t host_thread, const char *comm, unsigned options) {
    KernelPidTable *records = table->records;
    int32_t result;
    lock(table);
    KernelPidRecord *thread = creator_tid ? find(records, creator_tid) : NULL;
    KernelPidRecord *creator = thread ? live_process(records, thread->tgid) : NULL;
    KernelPidNamespace *ns = creator ? pidns_find(records, creator->pid_namespace) : NULL;
    int inherit_parent = options & KERNEL_CHILD_INHERIT_PARENT;
    KernelPidRecord *parent = creator && inherit_parent ? live_process(records, creator->parent) : creator;
    if (creator_tid && !creator) result = -LINUX_ESRCH;
    else if (inherit_parent && (!parent || creator->id == 1 || (ns && ns->init == creator->id)))
        result = -LINUX_EINVAL;
    else if (pid < 0) result = -LINUX_EINVAL;
    else if (pid && find(records, pid)) result = -LINUX_EEXIST;
    else {
        result = pid ? pid : allocate(records);
        // PID 1 is reserved for the instance's first process. Some hosts
        // register that process with its native PID.
        if (!pid && creator && result == 1) result = allocate(records);
    }
    KernelPidRecord *record = result > 0 ? free_slot(records, result) : NULL;
    if (result > 0 && !record) result = -LINUX_EAGAIN;
    uint16_t ids[KERNEL_PID_NS_DEPTH] = {0};
    if (record) {
        int error = pidns_assign(records, creator, ids);
        if (error) result = error, record = NULL;
    }
    if (record && creator && creator->cred.user_namespace) {
        int error = kernel_userns_retain(&records->user_namespaces, creator->cred.user_namespace);
        if (error) result = error, record = NULL;
    }
    if (record) {
        atomic_store(&records->resident[record - records->records], 0);
        uint64_t identity = ++records->last_identity;
        int32_t parent_tid = parent && creator_tid != parent->id ? creator_tid : 0;
        if (inherit_parent) {
            parent_tid = creator->parent_tid;
            exit_signal = creator->exit_signal;
        }
        *record = (KernelPidRecord){
            .id = result, .tgid = result, .parent = parent ? parent->id : 0, .pgid = result, .sid = result,
            .parent_tid = parent_tid,
            .state = KERNEL_PID_RUNNING, .kind = KERNEL_PID_PROCESS, .exit_signal = (uint8_t)exit_signal,
            .host = host, .host_thread = host_thread, .start_ns = (uint64_t)kernel_clock_monotonic_ns(),
            .identity = identity, .group_identity = identity,
            .core_limit = KERNEL_PID_CORE_LIMIT_DEFAULT, .dumpable = KERNEL_PID_DUMPABLE_DEFAULT,
            .darwin_parent_identity = parent ? parent->identity : 0,
            .darwin_parent_version = parent ? kernel_darwin_process_version(parent) : 0,
            .work = KERNEL_PID_WORK_NEW,
        };
        KernelDarwinEntitlements *entitlements = &records->darwin_entitlements[record - records->records];
        memset(entitlements, 0, sizeof(*entitlements));
        if (creator) {
            record->oom_score_adj = creator->oom_score_adj;
            record->oom_score_adj_min = creator->oom_score_adj_min;
            record->pgid = creator->pgid;
            record->group_identity = creator->group_identity;
            record->sid = creator->sid;
            memcpy(record->darwin_login, creator->darwin_login, sizeof(record->darwin_login));
            memcpy(record->darwin_coalitions.id, creator->darwin_coalitions.id, sizeof(record->darwin_coalitions.id));
            record->darwin_responsible_pid = creator->darwin_responsible_pid;
            record->darwin_responsible_identity = creator->darwin_responsible_identity;
            record->darwin_sandbox = creator->darwin_sandbox;
            record->darwin_sandbox_permissive = creator->darwin_sandbox_permissive;
            record->darwin_platform_binary = creator->darwin_platform_binary;
            record->darwin_build_platform = creator->darwin_build_platform;
            record->darwin_nice = creator->darwin_nice;
            record->darwin_disk_policy = creator->darwin_disk_policy;
            record->darwin_bg_disk_policy = creator->darwin_bg_disk_policy;
            memcpy(record->darwin_vfs_policy, creator->darwin_vfs_policy, sizeof(record->darwin_vfs_policy));
            const KernelDarwinEntitlements *inherited = &records->darwin_entitlements[creator - records->records];
            *entitlements = *inherited;
            if (record->darwin_sandbox) ++records->darwin_sandbox_policies[record->darwin_sandbox - 1].references;
            memcpy(record->darwin_executable_uuid, creator->darwin_executable_uuid,
                   sizeof(record->darwin_executable_uuid));
            record->terminal = creator->terminal;
            record->cred = creator->cred;
            kernel_group_lists_retain(&records->group_lists, record->cred.group_list);
            record->pid_namespace = creator->pid_namespace;
            record->mount_ns_inode = creator->mount_ns_inode; // until the child says otherwise
            if (options & KERNEL_CHILD_CLEAR_SIGHAND) {
                record->sigchld_policy = creator->sigchld_policy & KERNEL_SIGCHLD_IGNORE;
                if (record->sigchld_policy) record->flags |= KERNEL_PID_NOCLDWAIT;
            } else {
                record->caught_signals = creator->caught_signals;
                record->sigchld_policy = creator->sigchld_policy;
                record->flags |= creator->flags & KERNEL_PID_NOCLDWAIT;
            }
            if (ns) ++ns->references;
            memcpy(record->ns_pid, ids, sizeof(ids));
            memcpy(record->ns_pgid, creator->ns_pgid, sizeof(record->ns_pgid));
            memcpy(record->ns_sid, creator->ns_sid, sizeof(record->ns_sid));
            record->core_limit[0] = creator->core_limit[0];
            record->core_limit[1] = creator->core_limit[1];
            record->dumpable = creator->dumpable;
            record->sched = sched_forked(thread->sched); // the creating thread's (copy_process)
            record->personality = thread->personality;
            memcpy(record->cgroup, thread->cgroup, sizeof(record->cgroup)); // cgroup_fork
            record->rlimits_set = creator->rlimits_set;
            memcpy(record->rlimits, creator->rlimits, sizeof(record->rlimits));
            memcpy(record->comm, creator->comm, sizeof(record->comm));
            *program_of(records, record) = *program_of(records, creator);
        } else if (records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) {
            // XNU coalitions_init() assigns the root process (PID 1) to default root coalitions:
            // COALITION_TYPE_RESOURCE = 1 (COALITION_ID_KERNEL) and COALITION_TYPE_JETSAM = 2.
            if (records->last_darwin_coalition < 2) records->last_darwin_coalition = 2;
            record->darwin_coalitions.id[0] = 1;
            record->darwin_coalitions.id[1] = 2;
        }
        if (comm) copy_comm(record->comm, comm);
        index_link(records, record);
    }
    int published = record && creator ? publish_process_event(records, creator, KERNEL_PROC_FORK, 0) : 0;
    unlock(table);
    wake_lifecycle(table, published);
    return result;
}

int32_t kernel_ptable_add_process(KernelProcessTable *table, int32_t pid, int32_t parent_tid, int exit_signal,
                                  int64_t host, int64_t host_thread, const char *comm) {
    return add_process(table, pid, parent_tid, exit_signal, host, host_thread, comm, 0);
}

int32_t kernel_ptable_add_child(KernelProcessTable *table, int32_t pid, int32_t creator_tid, int exit_signal,
                                int64_t host, unsigned options) {
    return add_process(table, pid, creator_tid, exit_signal, host, 0, NULL, options);
}

int32_t kernel_ptable_add_thread(KernelProcessTable *table, int32_t tgid, int32_t creator_tid, int64_t host_thread) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *process = live_process(records, tgid);
    const KernelPidRecord *creator = creator_tid ? find(records, creator_tid) : NULL;
    if (!creator || creator->tgid != tgid) creator = process;
    int32_t tid = process ? allocate(records) : -LINUX_ESRCH;
    KernelPidRecord *record = tid > 0 ? free_slot(records, tid) : NULL;
    if (tid > 0 && !record) tid = -LINUX_EAGAIN;
    uint16_t ids[KERNEL_PID_NS_DEPTH] = {0};
    if (record) {
        int error = pidns_assign(records, process, ids);
        if (error) tid = error, record = NULL;
    }
    // The creating thread's credentials, which its task copied (kernel_task_clone), as copy_creds.
    if (record && creator->cred.user_namespace) {
        int error = kernel_userns_retain(&records->user_namespaces, creator->cred.user_namespace);
        if (error) tid = error, record = NULL;
    }
    if (record)
        *record = (KernelPidRecord){.id = tid, .tgid = tgid, .state = KERNEL_PID_RUNNING, .kind = KERNEL_PID_THREAD,
                                    .host = process->host, .host_thread = host_thread, .cred = creator->cred,
                                    .identity = ++records->last_identity, .work = KERNEL_PID_WORK_NEW,
                                    .start_ns = (uint64_t)kernel_clock_monotonic_ns()};
    if (record) {
        kernel_group_lists_retain(&records->group_lists, record->cred.group_list);
        record->pid_namespace = process->pid_namespace;
        record->mount_ns_inode = creator->mount_ns_inode;
        KernelPidNamespace *ns = pidns_find(records, record->pid_namespace);
        if (ns) ++ns->references;
        memcpy(record->ns_pid, ids, sizeof(ids));
        memcpy(record->comm, process->comm, sizeof(record->comm));
        record->sched = sched_forked(creator->sched); // the creating thread's (copy_process)
        record->personality = creator->personality;
        memcpy(record->cgroup, creator->cgroup, sizeof(record->cgroup)); // cgroup_fork
        index_link(records, record);
    }
    unlock(table);
    return tid;
}

static int new_pid_namespace(KernelProcessTable *table, int32_t child, int32_t creator_pid, int darwin_init) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *process = live_process(records, child);
    KernelPidRecord *creator = live_process(records, creator_pid);
    KernelPidNamespace *parent = creator ? pidns_find(records, creator->pid_namespace) : NULL;
    KernelPidNamespace *slot = NULL;
    for (unsigned i = 0; i < KERNEL_PID_NAMESPACES && !slot; ++i)
        if (!records->pid_namespaces[i].id) slot = &records->pid_namespaces[i];
    int error;
    if (!process ||
        (creator_pid && (!creator || process->pid_namespace != creator->pid_namespace)) ||
        (!creator_pid && (process->parent || process->pid_namespace))) error = -LINUX_EINVAL;
    else if (darwin_init && (!(records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) || records->darwin_init))
        error = -LINUX_EINVAL;
    else if (!kernel_cred_effective_cap(&process->cred, KERNEL_CAP_SYS_ADMIN)) error = -LINUX_EPERM;
    else if (!slot || records->last_pid_namespace == UINT32_MAX || (parent && parent->depth == KERNEL_PID_NS_DEPTH))
        error = -LINUX_ENOSPC;
    else if (parent && parent->dead) error = -LINUX_ENOMEM;
    else error = kernel_userns_retain(&records->user_namespaces, process->cred.user_namespace);
    if (!error) {
        // The process's hold on its old namespace becomes the child's hold on its parent.
        uint32_t id = records->last_pid_namespace + 1;
        *slot = (KernelPidNamespace){.id = id, .parent = process->pid_namespace,
                                     .owner = process->cred.user_namespace, .references = 1,
                                     .init = child, .last = 1, .depth = parent ? parent->depth + 1 : 1};
        process->pid_namespace = slot->id;
        process->ns_pid[slot->depth - 1] = 1;
        if (!creator_pid) {
            // A directly loaded init has no parent session to inherit. Its first
            // setsid creates the guest session and process group.
            process->pgid = process->sid = 0;
            process->group_identity = 0;
        }
        if (darwin_init) {
            records->darwin_init = child;
            records->darwin_init_identity = process->identity;
        }
        __atomic_store_n(&records->last_pid_namespace, id, __ATOMIC_RELEASE);
    }
    unlock(table);
    return error;
}

int kernel_ptable_new_pid_namespace(KernelProcessTable *table, int32_t child, int32_t creator_pid) {
    return new_pid_namespace(table, child, creator_pid, 0);
}

int kernel_ptable_darwin_start_client(KernelProcessTable *table) {
    // The supervisor registers the first worker before it knows whether the
    // image is ELF or Mach-O. dyld treats PID 1 as launchd. Keep a standalone
    // Mach-O in the root namespace with the worker's ordinary native PID.
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *root = live_process(records, 1);
    int result = -LINUX_EINVAL;
    if (table->self == 1 && root && !root->parent && !root->pid_namespace &&
        root->identity == records->last_identity &&
        !(records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) && root->host > 1 && root->host <= INT32_MAX &&
        !find(records, (int32_t)root->host)) {
        result = (int32_t)root->host;
        index_unlink(records, root);
        root->id = root->tgid = result;
        index_link(records, root);
        if (root->pgid == 1) root->pgid = result;
        if (root->sid == 1) root->sid = result;
        if (!records->last) records->last = 1;
        table->self = result;
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_start_init(KernelProcessTable *table, int32_t pid) {
    return new_pid_namespace(table, pid, 0, 1);
}

int kernel_ptable_darwin_join_init(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidTable *records = table->records;
    int error = 0;
    if ((records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) && !records->darwin_init) error = -LINUX_EAGAIN;
    if (records->darwin_init) {
        const KernelPidRecord *init = live_process(records, records->darwin_init);
        KernelPidRecord *member = live_process(records, pid);
        KernelPidNamespace *ns = init ? pidns_find(records, init->pid_namespace) : NULL;
        if (!init || init->identity != records->darwin_init_identity || !ns || ns->dead) error = -LINUX_ESRCH;
        else if (!member || member->parent || member->pid_namespace) error = -LINUX_EINVAL;
        else {
            uint16_t ids[KERNEL_PID_NS_DEPTH] = {0};
            error = pidns_assign(records, init, ids);
            if (!error) {
                ++ns->references;
                member->pid_namespace = ns->id;
                memcpy(member->ns_pid, ids, sizeof(ids));
                memcpy(member->ns_pgid, ids, sizeof(ids));
                memcpy(member->ns_sid, ids, sizeof(ids));
            }
        }
    }
    unlock(table);
    return error;
}

int kernel_ptable_darwin_is_init(KernelProcessTable *table, int32_t pid) {
    if (!table) return 0;
    lock(table);
    const KernelPidRecord *process = live_process(table->records, pid);
    int init = process && table->records->darwin_init == pid &&
               table->records->darwin_init_identity == process->identity;
    unlock(table);
    return init;
}

static int have_pid_namespaces(KernelProcessTable *table) {
    return table && __atomic_load_n(&table->records->last_pid_namespace, __ATOMIC_ACQUIRE);
}

uint32_t kernel_ptable_pidns_id(KernelProcessTable *table, int32_t pid) {
    if (!have_pid_namespaces(table)) return 0;
    lock(table);
    const KernelPidNamespace *ns = pidns_for(table->records, pid);
    uint32_t result = ns ? ns->id : 0;
    unlock(table);
    return result;
}

void kernel_ptable_caught_signal(KernelProcessTable *table, int32_t pid, int signal, int caught) {
    if (!table) return;
    lock(table);
    KernelPidRecord *record = live_process(table->records, pid);
    uint64_t bit = UINT64_C(1) << (signal - 1);
    if (record) record->caught_signals = caught ? record->caught_signals | bit : record->caught_signals & ~bit;
    unlock(table);
}

int kernel_ptable_init_signal_allowed(KernelProcessTable *table, int32_t sender, int32_t target, int signal) {
    if (!signal || !have_pid_namespaces(table)) return 1;
    lock(table);
    const KernelPidRecord *record = live_process(table->records, target);
    const KernelPidNamespace *ns = record ? pidns_find(table->records, record->pid_namespace) : NULL;
    int allowed = !ns || ns->init != target || (record->caught_signals & (UINT64_C(1) << (signal - 1)));
    if (!allowed && (signal == 9 || signal == 19)) {
        const KernelPidNamespace *from = pidns_for(table->records, sender);
        allowed = from != ns && pidns_contains(table->records, from, ns->id);
    }
    unlock(table);
    return allowed;
}

int32_t kernel_ptable_pid_visible(KernelProcessTable *table, int32_t observer, int32_t target) {
    if (target <= 0 || !have_pid_namespaces(table)) return target;
    lock(table);
    int32_t result = pidns_visible(table->records, pidns_for(table->records, observer), target);
    unlock(table);
    return result;
}

static int32_t pidns_resolve(KernelPidTable *records, const KernelPidNamespace *ns, int32_t visible) {
    if (!ns || visible <= 0) return visible;
    for (unsigned i = 0; i < used_slots(records); ++i) {
        const KernelPidRecord *record = &records->records[i];
        if (record->state != KERNEL_PID_FREE && record->ns_pid[ns->depth - 1] == visible &&
            pidns_contains(records, ns, record->pid_namespace)) return record->id;
    }
    return 0;
}

int32_t kernel_ptable_pid_resolve(KernelProcessTable *table, int32_t observer, int32_t visible) {
    if (visible <= 0 || !have_pid_namespaces(table)) return visible;
    lock(table);
    int32_t result = pidns_resolve(table->records, pidns_for(table->records, observer), visible);
    unlock(table);
    return result;
}

void kernel_ptable_darwin_responsibility_on_exec(KernelProcessTable *table, int32_t pid, int disclaim) {
    if (!table) return;
    lock(table);
    KernelPidRecord *record = live_process(table->records, pid);
    if (record && (disclaim || !record->darwin_responsible_identity)) {
        record->darwin_responsible_pid = pid;
        record->darwin_responsible_identity = record->identity;
    }
    unlock(table);
}

int kernel_ptable_darwin_responsibility(KernelProcessTable *table, int32_t observer, int32_t target,
                                       uint64_t *pid, uint64_t *identity) {
    if (!table) return -LINUX_EOPNOTSUPP;
    if (target <= 0) return -LINUX_ESRCH;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidNamespace *ns = pidns_for(records, observer);
    const KernelPidRecord *process = live_process(records, pidns_resolve(records, ns, target));
    int error = -LINUX_ESRCH;
    if (process) {
        int32_t owner = process->darwin_responsible_pid ? process->darwin_responsible_pid : process->id;
        *identity = process->darwin_responsible_identity ? process->darwin_responsible_identity : process->identity;
        const KernelPidRecord *record = live_process(records, owner);
        *pid = record && record->identity == *identity ? (uint64_t)pidns_visible(records, ns, owner) : 0;
        if (!*pid) *identity = 0;
        error = 0;
    }
    unlock(table);
    return error;
}

static int darwin_dirty_change(KernelPidRecord *process, int self, uint32_t operation, uint32_t flags) {
    enum {
        TRACKED = 1, ALLOWS_IDLE_EXIT = 2, DEFER = 4, LAUNCH_IN_PROGRESS = 8, DEFER_ALWAYS = 0x10,
        SHUTDOWN_ON_CLEAN = 0x20, IS_DIRTY = 0x100, REPORT_DIRTY = 4,
        DEFERRALS = DEFER | DEFER_ALWAYS,
    };
    uint16_t state = process->darwin_dirty_flags;
    if (operation != KERNEL_DARWIN_DIRTY_GET && process->exiting) return -LINUX_EBUSY;
    switch (operation) {
    case KERNEL_DARWIN_DIRTY_TRACK:
        if (flags & SHUTDOWN_ON_CLEAN) return -LINUX_EOPNOTSUPP; // requires an idle termination policy
        if (flags & ~(TRACKED | ALLOWS_IDLE_EXIT | DEFERRALS | LAUNCH_IN_PROGRESS) ||
            ((flags & (ALLOWS_IDLE_EXIT | LAUNCH_IN_PROGRESS)) && !(flags & TRACKED)) ||
            ((flags & DEFERRALS) && (!(flags & ALLOWS_IDLE_EXIT) || (flags & DEFERRALS) == DEFERRALS)))
            return -LINUX_EINVAL;
        process->darwin_dirty_flags = state | flags;
        return 0;
    case KERNEL_DARWIN_DIRTY_SET:
        if (!self) return -LINUX_EOPNOTSUPP; // remote dirty updates participate in shutdown
        if (!(state & TRACKED)) return -LINUX_EINVAL;
        if (!!flags == !!(state & IS_DIRTY)) return -LINUX_EALREADY;
        process->darwin_dirty_flags = flags ? state | IS_DIRTY : state & ~IS_DIRTY;
        return 0;
    case KERNEL_DARWIN_DIRTY_GET:
        return (state & (TRACKED | ALLOWS_IDLE_EXIT | LAUNCH_IN_PROGRESS)) |
               (state & IS_DIRTY ? REPORT_DIRTY : 0);
    case KERNEL_DARWIN_DIRTY_CLEAR:
        if (!(state & TRACKED) || !(flags & (LAUNCH_IN_PROGRESS | DEFERRALS))) return -LINUX_EINVAL;
        if (flags & DEFERRALS) state &= ~DEFERRALS;
        if (flags & LAUNCH_IN_PROGRESS) state &= ~LAUNCH_IN_PROGRESS;
        process->darwin_dirty_flags = state;
        return 0;
    default:
        return -LINUX_EINVAL;
    }
}

static const uint8_t *sandbox_policy_bytes(const KernelPidTable *records, const KernelDarwinSandboxPolicy *policy) {
    if (!records || !policy || !policy->size) return NULL;
    if (policy->offset > KERNEL_DARWIN_SANDBOX_POOL_BYTES ||
        policy->size > KERNEL_DARWIN_SANDBOX_POOL_BYTES - policy->offset)
        return NULL;
    return records->darwin_sandbox_pool + policy->offset;
}

static int sandbox_pool_alloc(const KernelPidTable *records, size_t size, uint32_t *out_offset) {
    size_t need = (size + 7u) & ~(size_t)7u;
    if (!need || need > KERNEL_DARWIN_SANDBOX_POOL_BYTES) return -LINUX_ENOSPC;
    struct { uint32_t start, end; } used[KERNEL_DARWIN_SANDBOX_SLOTS];
    unsigned count = 0;
    for (unsigned i = 0; i < KERNEL_DARWIN_SANDBOX_SLOTS; ++i) {
        const KernelDarwinSandboxPolicy *p = &records->darwin_sandbox_policies[i];
        if (!p->references || !p->size) continue;
        uint32_t start = p->offset;
        size_t aligned = ((size_t)p->size + 7u) & ~(size_t)7u;
        uint32_t end = (start <= KERNEL_DARWIN_SANDBOX_POOL_BYTES && aligned <= KERNEL_DARWIN_SANDBOX_POOL_BYTES - start)
            ? (uint32_t)(start + aligned) : KERNEL_DARWIN_SANDBOX_POOL_BYTES;
        unsigned pos = count++;
        while (pos > 0 && used[pos - 1].start > start) {
            used[pos] = used[pos - 1];
            --pos;
        }
        used[pos].start = start;
        used[pos].end = end;
    }
    uint32_t cursor = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (used[i].start > cursor && (size_t)(used[i].start - cursor) >= need) {
            *out_offset = cursor;
            return 0;
        }
        if (used[i].end > cursor) cursor = used[i].end;
    }
    if ((size_t)(KERNEL_DARWIN_SANDBOX_POOL_BYTES - cursor) >= need) {
        *out_offset = cursor;
        return 0;
    }
    return -LINUX_ENOSPC;
}

static int sandbox_process_target(const KernelPidTable *records, const KernelPidRecord *actor,
                                  unsigned operation, unsigned relation) {
    if (!actor || !actor->darwin_sandbox) return 0;
    const KernelDarwinSandboxPolicy *policy = &records->darwin_sandbox_policies[actor->darwin_sandbox - 1];
    DarwinSandboxProfile profile;
    int denied = darwin_sandbox_profile_decode(sandbox_policy_bytes(records, policy), policy->size, &profile);
    if (!denied) denied = darwin_sandbox_target_decision(&profile, operation, relation);
    return denied ? -LINUX_EPERM : 0;
}

static unsigned process_relation(const KernelPidRecord *actor, const KernelPidRecord *target) {
    if (!actor || !target) return DARWIN_SANDBOX_TARGET_OTHERS;
    if (target->id == actor->id) return DARWIN_SANDBOX_TARGET_SELF;
    if (target->id == 1) return DARWIN_SANDBOX_TARGET_INITPROC;
    if (target->parent == actor->id) return DARWIN_SANDBOX_TARGET_CHILD;
    if (actor->darwin_sandbox && target->darwin_sandbox == actor->darwin_sandbox)
        return DARWIN_SANDBOX_TARGET_SAME_SANDBOX;
    if (target->pgid == actor->pgid) return DARWIN_SANDBOX_TARGET_PGRP;
    return DARWIN_SANDBOX_TARGET_OTHERS;
}

int kernel_ptable_darwin_proc_access(KernelProcessTable *table, int32_t observer, int32_t target,
                                     unsigned operation) {
    if (!table || !table->records->darwin_sandbox_schema) return 0;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *actor = live_process(records, observer);
    const KernelPidRecord *process = target == observer ? actor : find_process(records, target);
    int result = sandbox_process_target(records, actor, operation, process_relation(actor, process));
    unlock(table);
    return result;
}

int kernel_ptable_darwin_dirty(KernelProcessTable *table, int32_t observer, int32_t target,
                              const KernelCredentials *caller, uint32_t operation, uint32_t flags) {
    if (!table) return -LINUX_EOPNOTSUPP;
    lock(table);
    KernelPidTable *records = table->records;
    int32_t pid = pidns_resolve(records, pidns_for(records, observer), target);
    KernelPidRecord *process = find_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process && (operation == KERNEL_DARWIN_DIRTY_GET || process->state != KERNEL_PID_ZOMBIE)) {
        const int self = observer == pid;
        result = 0;
        if (!self && operation == KERNEL_DARWIN_DIRTY_TRACK && process->parent != observer &&
            !kernel_userns_capable(&records->user_namespaces, caller, process->cred.user_namespace, KERNEL_CAP_KILL))
            result = -LINUX_EPERM;
        if (!self && (operation == KERNEL_DARWIN_DIRTY_SET || operation == KERNEL_DARWIN_DIRTY_CLEAR))
            result = kernel_cred_may_signal(caller, process->cred.uid, process->cred.suid, 9, 0);
        if (!result) {
            const KernelPidRecord *actor = live_process(records, observer);
            result = sandbox_process_target(records, actor,
                                            DARWIN_SANDBOX_PROCESS_DIRTYCONTROL, process_relation(actor, process));
        }
        if (!result) result = darwin_dirty_change(process, self, operation, flags);
    }
    unlock(table);
    return result;
}

static int darwin_set_priority(KernelPidTable *records, const KernelPidRecord *actor, KernelPidRecord *target,
                               const KernelCredentials *caller, int nice) {
    int error = sandbox_process_target(records, actor, DARWIN_SANDBOX_SYSTEM_SCHED, process_relation(actor, target));
    if (error) return error;
    int privileged = kernel_userns_capable(&records->user_namespaces, caller, target->cred.user_namespace,
                                           KERNEL_CAP_SYS_NICE);
    if (target->cred.euid != caller->euid && target->cred.euid != caller->uid && !privileged) return -LINUX_EPERM;
    if (nice < target->darwin_nice && !privileged) return -LINUX_EACCES;
    target->darwin_nice = (int8_t)nice;
    return 0;
}

int kernel_ptable_darwin_priority(KernelProcessTable *table, int32_t observer, const KernelCredentials *caller,
                                 enum KernelDarwinPriorityScope scope, uint32_t who, int set, int *nice) {
    if (!table) return -LINUX_EOPNOTSUPP;
    enum { NICE_MIN = -20, NICE_MAX = 20 };
    if (set && *nice < NICE_MIN) *nice = NICE_MIN;
    if (set && *nice > NICE_MAX) *nice = NICE_MAX;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *actor = live_process(records, observer);
    int result = -LINUX_ESRCH;
    if (actor && scope == DARWIN_PRIORITY_PROCESS) {
        const KernelPidNamespace *ns = pidns_for(records, observer);
        KernelPidRecord *target = who ? live_process(records, pidns_resolve(records, ns, (int32_t)who)) : actor;
        if (target) {
            result = set ? darwin_set_priority(records, actor, target, caller, *nice) : 0;
            if (!set) *nice = target->darwin_nice;
        }
    } else if (actor) {
        const KernelPidNamespace *ns = pidns_for(records, observer);
        int32_t group = scope == DARWIN_PRIORITY_GROUP
            ? (who ? pidns_group(records, ns, (int32_t)who, 0, 1) : actor->pgid) : 0;
        int minimum = NICE_MAX;
        FOR_EACH_PROCESS(records, target) {
            if (target->state == KERNEL_PID_ZOMBIE || target->exiting ||
                !pidns_visible(records, ns, target->id)) continue;
            if (scope == DARWIN_PRIORITY_GROUP ? !group || target->pgid != group : target->cred.euid != who) continue;
            if (result == -LINUX_ESRCH) result = 0;
            if (set) {
                int error = darwin_set_priority(records, actor, target, caller, *nice);
                if (error && !result) result = error;
            } else if (target->darwin_nice < minimum) {
                minimum = target->darwin_nice;
            }
        }
        if (!set && !result) *nice = minimum;
    }
    unlock(table);
    return result;
}

// The caller has already verified receipt of the child's self port. Check
// the live parent/child relationship and image version under the update lock.
int kernel_ptable_darwin_task_policy(KernelProcessTable *table, int32_t caller, int32_t child,
                                     uint64_t identity, uint32_t version, int suppression, int set,
                                     KernelDarwinTaskPolicy *policy) {
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *owner = live_process(records, caller);
    KernelPidRecord *target = child ? live_process(records, pidns_resolve(records, pidns_for(records, caller), child)) : owner;
    int result = -LINUX_ESRCH;
    if (owner && target && !target->exiting &&
        (!child || (target->parent == caller && target->darwin_parent_identity == owner->identity &&
                    target->identity == identity && kernel_darwin_process_version(target) == version))) {
        KernelDarwinTaskPolicy *stored = &target->darwin_task_policy;
        if (!set) *policy = *stored;
        else if (suppression) memcpy(stored->suppression, policy->suppression, sizeof(stored->suppression));
        else stored->role = policy->role;
        result = 0;
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_disk_policy(KernelProcessTable *table, int32_t pid, int32_t tid,
                                    enum KernelDarwinDiskScope scope, int set, int32_t *policy) {
    if (!table) return -LINUX_EOPNOTSUPP;
    enum { DISK_DEFAULT, DISK_IMPORTANT, DISK_PASSIVE, DISK_THROTTLE, DISK_UTILITY, DISK_STANDARD };
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = live_process(records, pid);
    int result = process ? sandbox_process_target(records, process,
        set ? DARWIN_SANDBOX_IOPOLICY_SET : DARWIN_SANDBOX_IOPOLICY_GET, DARWIN_SANDBOX_TARGET_SELF) : -LINUX_ESRCH;
    if (!result) {
        uint8_t *stored = &process->darwin_disk_policy;
        if (scope == DARWIN_DISK_BACKGROUND) stored = &process->darwin_bg_disk_policy;
        if (scope == DARWIN_DISK_THREAD) {
            KernelPidRecord *thread = find(records, tid);
            stored = thread && thread->tgid == pid ? &thread->darwin_thread_disk_policy : NULL;
        }
        if (!stored) {
            result = -LINUX_ESRCH;
        } else if (!set) {
            *policy = scope == DARWIN_DISK_BACKGROUND && *stored == DISK_DEFAULT ? DISK_UTILITY : *stored;
        } else if (*policy < DISK_DEFAULT || *policy > DISK_STANDARD ||
                   (scope == DARWIN_DISK_BACKGROUND && *policy != DISK_DEFAULT &&
                    *policy != DISK_THROTTLE && *policy != DISK_UTILITY)) {
            result = -LINUX_EINVAL;
        } else {
            *stored = *policy == DISK_IMPORTANT ? DISK_DEFAULT : (uint8_t)*policy;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_vfs_policy(KernelProcessTable *table, int32_t pid, int32_t tid,
                                   enum KernelDarwinDiskScope scope, int32_t type, int set, int32_t *policy) {
    if (!table) return -LINUX_EOPNOTSUPP;
    if (type < 0 || type >= 16 || (scope != DARWIN_DISK_PROCESS && scope != DARWIN_DISK_THREAD))
        return -LINUX_EINVAL;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = live_process(records, pid);
    int result = process ? sandbox_process_target(records, process,
        set ? DARWIN_SANDBOX_IOPOLICY_SET : DARWIN_SANDBOX_IOPOLICY_GET, DARWIN_SANDBOX_TARGET_SELF) : -LINUX_ESRCH;
    if (!result) {
        uint8_t *stored = &process->darwin_vfs_policy[type];
        if (scope == DARWIN_DISK_THREAD) {
            KernelPidRecord *thread = find(records, tid);
            stored = thread && thread->tgid == pid ? &thread->darwin_thread_vfs_policy[type] : NULL;
        }
        if (!stored) {
            result = -LINUX_ESRCH;
        } else if (!set) {
            *policy = *stored;
        } else if (*policy < 0 || *policy > UINT8_MAX) {
            result = -LINUX_EINVAL;
        } else {
            *stored = (uint8_t)*policy;
        }
    }
    unlock(table);
    return result;
}

static KernelProcessWatch *process_watch(KernelPidTable *records, const KernelPidRecord *owner, unsigned watch) {
    if (!owner || !watch || watch > records->process_watches_used) return NULL;
    KernelProcessWatch *record = &records->process_watches[watch - 1];
    return record->observer == owner->identity ? record : NULL;
}

int kernel_ptable_watch(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t events,
                        const KernelCredentials *status_cred, unsigned previous) {
    if (!table || pid <= 0) return -LINUX_ESRCH;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *owner = live_process(records, observer);
    int32_t target_id = pidns_resolve(records, pidns_for(records, observer), pid);
    const KernelPidRecord *target = find_process(records, target_id);
    int status_allowed = !status_cred || (target && (target->parent == observer ||
                         !kernel_cred_may_signal(status_cred, target->cred.uid, target->cred.suid, 0, 0)));
    int result = -LINUX_ESRCH;
    if (previous) {
        KernelProcessWatch *watch = process_watch(records, owner, previous);
        if (watch) {
            if (!status_allowed || (status_cred && target->identity != watch->target))
                result = -LINUX_EPERM;
            else {
                watch->interest = events;
                watch->pending.events &= events;
                sync_watch_ready(watch);
                result = (int)previous;
            }
        }
    } else if (owner && target) {
        if (!status_allowed) result = -LINUX_EPERM;
        else {
            result = -LINUX_ENOSPC;
            for (unsigned i = 0; i < KERNEL_PROC_WATCHES; ++i) {
                KernelProcessWatch *watch = &records->process_watches[i];
                if (watch->observer) continue;
                watch->observer = owner->identity;
                watch->target = target->identity;
                watch->interest = events;
                if (target->state == KERNEL_PID_ZOMBIE)
                    watch->pending = (KernelProcessLifecycle){.revision = 1, .events = events & KERNEL_PROC_EXIT,
                                                               .status = target->status, .ended = 1};
                sync_watch_ready(watch);
                if (records->process_watches_used <= i) records->process_watches_used = i + 1;
                result = (int)i + 1;
                break;
            }
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_process_events(KernelProcessTable *table, int32_t observer, unsigned watch,
                                 KernelProcessLifecycle *event) {
    if (!table) return -LINUX_ESRCH;
    lock(table);
    const KernelProcessWatch *record = process_watch(table->records, live_process(table->records, observer), watch);
    if (record) *event = record->pending;
    unlock(table);
    return record ? 0 : -LINUX_ESRCH;
}

void kernel_ptable_ack_process_events(KernelProcessTable *table, int32_t observer, unsigned watch, uint64_t revision) {
    if (!table) return;
    lock(table);
    KernelProcessWatch *record = process_watch(table->records, live_process(table->records, observer), watch);
    if (record && record->pending.revision == revision) {
        record->pending.events = 0;
        sync_watch_ready(record);
    }
    unlock(table);
}

void kernel_ptable_unwatch(KernelProcessTable *table, int32_t observer, unsigned watch) {
    if (!table) return;
    lock(table);
    KernelProcessWatch *record = process_watch(table->records, live_process(table->records, observer), watch);
    if (record) clear_process_watch(record);
    unlock(table);
}

int32_t kernel_ptable_group_visible(KernelProcessTable *table, int32_t observer, int32_t target, int session) {
    if (target <= 0 || !have_pid_namespaces(table)) return target;
    lock(table);
    int32_t result = pidns_group(table->records, pidns_for(table->records, observer), target, session, 0);
    unlock(table);
    return result;
}

int32_t kernel_ptable_group_resolve(KernelProcessTable *table, int32_t observer, int32_t visible) {
    if (visible <= 0 || !have_pid_namespaces(table)) return visible;
    lock(table);
    int32_t result = pidns_group(table->records, pidns_for(table->records, observer), visible, 0, 1);
    unlock(table);
    return result;
}

int kernel_ptable_set_host(KernelProcessTable *table, int32_t id, int64_t host, int64_t host_thread) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *record = find(records, id);
    int moved = record && host && host != record->host && record->kind == KERNEL_PID_PROCESS;
    if (record) {
        // A process's parent and its first thread both tell its host (kernel_clone_task,
        // kernel_process_forked), in either order: the parent's word, which has no host thread,
        // keeps the thread's.
        // A vfork child that gets a host process of its own no longer runs on its parent's.
        // A host process of its own is a new one, not gone. The same host told again is not new:
        // it may have ended already (a vfork child's execve tells its host after the zygote
        // started it, which can be after it ran and its reaper found it gone,
        // kernel_ptable_host_exited), and the process must end with it, not live on unwaitable.
        if (host && host != record->host) {
            record->host_thread = host_thread;
            record->flags &= (uint8_t)~KERNEL_PID_HOST_GONE;
            record->child_receiver = 0;
        } else if (host_thread) {
            record->host_thread = host_thread;
        }
        if (host) record->host = host;
        else host = record->host;
        // The process's other threads live in the same host process.
        if (record->kind == KERNEL_PID_PROCESS)
            for (unsigned index = 0; index < used_slots(records); ++index) {
                KernelPidRecord *thread = &records->records[index];
                if (thread->state != KERNEL_PID_FREE && thread->kind == KERNEL_PID_THREAD && thread->tgid == id)
                    thread->host = host;
            }
    }
    unlock(table);
    if (moved && table->rehost) table->rehost(table, id, host);
    return record ? 0 : -LINUX_ESRCH;
}

void kernel_ptable_discard(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidRecord *record = find_process(table->records, pid);
    if (record) release(table->records, record);
    unlock(table);
}

static int32_t surviving_thread(KernelPidTable *records, int32_t pid) {
    KernelPidRecord *leader = live_process(records, pid);
    if (!leader) return pid;
    if (!leader->leader_exited) return pid;
    const KernelPidRecord *first = NULL;
    for (unsigned i = 0; i < used_slots(records); ++i) {
        const KernelPidRecord *thread = &records->records[i];
        if (thread->state == KERNEL_PID_FREE || thread->kind != KERNEL_PID_THREAD || thread->tgid != pid ||
            thread->exiting) continue;
        if (!first || thread->identity < first->identity) first = thread;
    }
    return first ? first->id : pid;
}

// Child process `child` lost the thread that made it, of process `from` whose real uid is `uid`,
// which ended: each of the child's threads that asked for a parent death signal has it sent to the
// process (Linux's forget_original_parent, on every such end, the thread a child moves to
// included).
static void parent_died(KernelPidTable *records, Notices *notices, const KernelPidRecord *child, int32_t from,
                        uint32_t uid) {
    if (child->state == KERNEL_PID_ZOMBIE) return;
    for (unsigned index = 0; index < used_slots(records); ++index) {
        KernelPidRecord *thread = &records->records[index];
        if (thread->state == KERNEL_PID_FREE || thread->tgid != child->id || !thread->pdeath_signal) continue;
        // A second end before the first is sent sends one: a signal pending twice is pending once.
        thread->pdeath_pending = 1;
        thread->pdeath_from = from;
        thread->pdeath_uid = uid;
        notices->parent_deaths = 1;
    }
}

int kernel_ptable_pdeath_signal(KernelProcessTable *table, int32_t tid, int signal) {
    if (signal < -1 || signal > KERNEL_PDEATH_SIGNAL_MAX) return -LINUX_EINVAL;
    lock(table);
    KernelPidRecord *record = find(table->records, tid);
    int result = record ? (signal < 0 ? record->pdeath_signal : 0) : -LINUX_ESRCH;
    if (record && signal >= 0) record->pdeath_signal = (uint8_t)signal;
    unlock(table);
    return result;
}

void kernel_ptable_remove_thread(KernelProcessTable *table, int32_t tid) {
    kernel_ptable_remove_thread_status(table, tid, 0);
}

void kernel_ptable_remove_thread_status(KernelProcessTable *table, int32_t tid, int32_t status) {
    Notices notices = {.count = 0};
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *record = find(records, tid);
    if (record) {
        int32_t pid = record->tgid;
        uint32_t uid = record->cred.uid; // the sender of its children's parent death signals
        detach_tracees(table, &notices, tid, 0); // the thread traced them, not its process
        trace_ends(records, &notices, record, 0);
        if (record->kind == KERNEL_PID_THREAD && !thread_exit_traced(table, &notices, record, status))
            release(records, record);
        else if (record->kind != KERNEL_PID_THREAD) record->leader_exited = 1;
        int32_t next = surviving_thread(records, pid);
        int moved = 0;
        FOR_EACH_PROCESS(records, child) {
            if (child->parent != pid || wait_parent_tid(child) != tid || next == tid) continue;
            child->parent_tid = next == pid ? 0 : next;
            moved = 1;
            parent_died(records, &notices, child, pid, uid);
        }
        if (moved) wake_parent(records, &notices, pid);
    }
    unlock_and_deliver(table, &notices);
}

// The threads of process `pid` other than the first.
static void remove_threads(KernelPidTable *records, Notices *notices, int32_t pid) {
    for (unsigned index = 0; index < used_slots(records); ++index) {
        KernelPidRecord *record = &records->records[index];
        if (record->state == KERNEL_PID_FREE || record->kind != KERNEL_PID_THREAD || record->tgid != pid) continue;
        if (trace_at(records, record)->exited) continue; // an end its tracer has still to see
        trace_ends(records, notices, record, 0);
        release(records, record);
    }
}

int kernel_ptable_set_program(KernelProcessTable *table, int32_t pid, const char *comm, const char *exe,
                              size_t argc, char *const argv[], const uint8_t *darwin_uuid) {
    KernelPidProgram program = {0};
    size_t length = exe ? strlen(exe) : 0;
    if (exe && length < sizeof(program.exe)) memcpy(program.exe, exe, length);
    for (size_t index = 0; index < argc && argv && argv[index]; ++index) {
        size_t room = sizeof(program.cmdline) - program.cmdline_length;
        size_t size = strlen(argv[index]) + 1;
        if (!room) break;
        if (size > room) size = room; // cut, and still ended by a NUL (zeroed above)
        memcpy(program.cmdline + program.cmdline_length, argv[index], size);
        program.cmdline[program.cmdline_length + size - 1] = 0;
        program.cmdline_length += (uint32_t)size;
    }
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process) {
        *program_of(table->records, process) = program;
        if (comm) copy_comm(process->comm, comm);
        if (darwin_uuid) memcpy(process->darwin_executable_uuid, darwin_uuid, sizeof(process->darwin_executable_uuid));
        else memset(process->darwin_executable_uuid, 0, sizeof(process->darwin_executable_uuid));
    }
    int published = process ? publish_process_event(table->records, process, KERNEL_PROC_EXEC, 0) : 0;
    unlock(table);
    wake_lifecycle(table, published);
    return process ? 0 : -LINUX_ESRCH;
}

void kernel_ptable_set_mountns(KernelProcessTable *table, int32_t tid, uint32_t inode) {
    lock(table);
    KernelPidRecord *record = find(table->records, tid);
    if (record) record->mount_ns_inode = inode;
    unlock(table);
}

void kernel_ptable_mountns_held(KernelProcessTable *table, int32_t gone, const uint32_t *inodes,
                                const int32_t *creators, unsigned count, uint8_t *held) {
    if (!table) {
        memset(held, 1, count);
        return;
    }
    lock(table);
    unsigned used = used_slots(table->records);
    for (unsigned slot = 0; slot < used; ++slot) {
        const KernelPidRecord *record = &table->records->records[slot];
        if (record->state != KERNEL_PID_RUNNING && record->state != KERNEL_PID_STOPPED) continue;
        if (record->tgid == gone) continue;
        for (unsigned i = 0; i < count; ++i)
            if (record->mount_ns_inode == inodes[i] || (record->kind == KERNEL_PID_PROCESS && record->id == creators[i]))
                held[i] = 1;
    }
    unlock(table);
}

int kernel_ptable_set_comm(KernelProcessTable *table, int32_t id, const char *name) {
    lock(table);
    KernelPidRecord *record = find(table->records, id);
    if (record) {
        memset(record->comm, 0, sizeof(record->comm));
        strncpy(record->comm, name, sizeof(record->comm) - 1);
    }
    unlock(table);
    return record ? 0 : -LINUX_ESRCH;
}

int32_t kernel_ptable_exec(KernelProcessTable *table, int32_t pid, int32_t tid, const char *comm) {
    KernelPidTable *records = table->records;
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *process = live_process(records, pid);
    if (process) {
        KernelPidRecord *thread = tid != pid ? find(records, tid) : NULL;
        if (thread && thread->tgid == pid) {
            process->host_thread = thread->host_thread;
            kernel_userns_release(&records->user_namespaces, process->cred.user_namespace);
            kernel_group_lists_release(&records->group_lists, process->cred.group_list);
            process->cred = thread->cred; // move the namespace's and group list's references to the new leader
            thread->cred.user_namespace = 0;
            thread->cred.group_list = 0;
            thread->cred.ngroups = 0;
            // The thread that called execve goes on as the first one (de_thread): its own scheduling
            // and personality, not the old first thread's.
            process->sched = thread->sched;
            process->personality = thread->personality;
            // Move ptrace state from the execing non-leader thread to the leader (pid), as Linux's
            // de_thread() moves ptracer/ptrace onto the surviving group leader.
            KernelPtraceRecord *leader_trace = trace_at(records, process);
            KernelPtraceRecord *thread_trace = trace_at(records, thread);
            uint32_t leader_wake = atomic_load_explicit(&leader_trace->wake, memory_order_relaxed);
            *leader_trace = *thread_trace;
            atomic_store_explicit(&leader_trace->wake, leader_wake, memory_order_relaxed);
            uint32_t thread_wake = atomic_load_explicit(&thread_trace->wake, memory_order_relaxed);
            memset(thread_trace, 0, sizeof(*thread_trace));
            atomic_store_explicit(&thread_trace->wake, thread_wake, memory_order_relaxed);
            if (leader_trace->tracer)
                atomic_fetch_or_explicit(&process->work, KERNEL_PID_WORK_NEW, memory_order_release);
            // Any tracee whose tracer was this non-leader thread now has the leader (pid) as tracer.
            for (unsigned index = 0; index < used_slots(records); ++index) {
                KernelPtraceRecord *t = &records->ptrace[index];
                if (records->records[index].state != KERNEL_PID_FREE && t->tracer == tid) t->tracer = pid;
            }
        }
        remove_threads(records, &notices, pid);
        // A new address space: what was asked of the old one is not answered from this one.
        uint32_t *space = &records->spaces[process - records->records];
        if (*space && !++*space) *space = 1;
        remote_ends(records, &notices, 0, pid);
        FOR_EACH_PROCESS(records, child)
            if (child->parent == pid) child->parent_tid = 0;
        process->leader_exited = 0;
        process->exit_signal = LINUX_SIGCHLD;
        process->flags |= KERNEL_PID_EXECED;
        __atomic_store_n(&process->robust_list, 0, __ATOMIC_RELAXED); // the old program's
        // The ELF loader's SET_PERSONALITY (x86-64 and AArch64 alike): no READ_IMPLIES_EXEC from the
        // old program; the rest of the persona goes on.
        process->personality &= ~(uint32_t)KERNEL_PER_READ_IMPLIES_EXEC;
        // Linux's begin_new_exec: dumpable again, unless the program runs with another identity
        // than its caller's (kernel_ptable_set_cred clears it as the credentials change after).
        process->dumpable = process->cred.euid == process->cred.uid && process->cred.egid == process->cred.gid;
        // SET_PERSONALITY of an x86-64, IA-32 or AArch64 program clears READ_IMPLIES_EXEC. (Linux
        // clears PER_CLEAR_ON_SETID too for a set-user-ID program, which exec here never runs as.)
        enum { READ_IMPLIES_EXEC = 0x0400000 };
        process->personality &= ~(uint32_t)READ_IMPLIES_EXEC;
        // The first thread's record is the caller's now, which runs (an ended first thread may
        // have gone while it slept).
        atomic_store_explicit(&process->sleeping, 0, memory_order_release);
        copy_comm(process->comm, comm);
    }
    unlock_and_deliver(table, &notices);
    return process ? pid : -LINUX_ESRCH;
}

int kernel_ptable_core_limit(KernelProcessTable *table, int32_t pid, const uint64_t limit[2], uint64_t old[2],
                             int may_raise) {
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    int result = process ? 0 : -LINUX_ESRCH;
    if (process && old) memcpy(old, process->core_limit, sizeof(process->core_limit));
    if (process && limit) {
        if (limit[0] > limit[1]) result = -LINUX_EINVAL;
        else if (limit[1] > process->core_limit[1] && !may_raise) result = -LINUX_EPERM;
        else memcpy(process->core_limit, limit, sizeof(process->core_limit));
    }
    unlock(table);
    return result;
}

void kernel_ptable_set_nofile(KernelProcessTable *table, uint64_t soft, uint64_t hard) {
    lock(table);
    table->records->nofile[0] = soft;
    table->records->nofile[1] = hard < soft ? soft : hard;
    table->records->nofile_given = 1;
    unlock(table);
}

void kernel_ptable_nofile(const KernelProcessTable *table, uint64_t out[2]) {
    const KernelPidTable *records = table ? table->records : NULL;
    int given = records && records->nofile_given;
    out[0] = given ? records->nofile[0] : GUEST_FD_DEFAULT_SOFT;
    out[1] = given ? records->nofile[1] : GUEST_FD_DEFAULT_HARD;
}

int kernel_ptable_process_nofile(KernelProcessTable *table, int32_t pid, uint64_t out[2]) {
    kernel_ptable_nofile(table, out);
    lock(table);
    const KernelPidRecord *process = live_process(table->records, pid);
    if (process && (process->rlimits_set & (1u << 7))) memcpy(out, process->rlimits[7], 2 * sizeof(uint64_t));
    unlock(table);
    return process ? 0 : -LINUX_ESRCH;
}

int kernel_ptable_take_nofile_change(KernelProcessTable *table, int32_t pid, uint64_t out[2]) {
    kernel_ptable_nofile(table, out);
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    int changed = process && (process->flags & KERNEL_PID_NOFILE_CHANGED);
    if (changed) {
        process->flags &= (uint8_t)~KERNEL_PID_NOFILE_CHANGED;
        if (process->rlimits_set & (1u << 7)) memcpy(out, process->rlimits[7], 2 * sizeof(uint64_t));
    }
    unlock(table);
    return changed;
}

int32_t kernel_ptable_thread_group(KernelProcessTable *table, int32_t tid) {
    lock(table);
    const KernelPidRecord *thread = find(table->records, tid);
    int32_t group = thread ? thread->tgid : 0;
    // A zombie too, until it is waited for, as Linux's find_task_by_vpid finds it.
    const KernelPidRecord *process = group > 0 ? find_process(table->records, group) : NULL;
    unlock(table);
    return process ? group : -LINUX_ESRCH;
}

static int may_access_rlimit(const KernelCredentials *caller, const KernelCredentials *target) {
    if (!caller || kernel_cred_capable(caller, KERNEL_CAP_SYS_RESOURCE)) return 1;
    return caller->uid == target->euid && caller->uid == target->suid && caller->uid == target->uid &&
           caller->gid == target->egid && caller->gid == target->sgid && caller->gid == target->gid;
}

int kernel_ptable_rlimit(KernelProcessTable *table, int32_t caller_pid, const KernelCredentials *caller_cred,
                         int32_t target_pid, uint32_t resource, const uint64_t limit[2], uint64_t old[2],
                         uint64_t default_stack, uint64_t default_nofile, uint64_t max_nofile) {
    enum { RLIMIT_STACK_ = 3, RLIMIT_CORE_ = 4, RLIMIT_NOFILE_ = 7, RLIMIT_MSGQUEUE_ = 12, RLIM_NLIMITS_ = 16 };
    if (resource >= RLIM_NLIMITS_ || target_pid < 0) return -LINUX_EINVAL;
    int32_t pid = target_pid ? target_pid : caller_pid;
    lock(table);
    // A zombie keeps its limits until it is waited for: Linux's do_prlimit reads and sets them in its
    // signal_struct, which lives as long.
    KernelPidRecord *process = find_process(table->records, pid);
    int result = 0;
    if (!process) {
        result = -LINUX_ESRCH;
    } else if (target_pid && target_pid != caller_pid && !may_access_rlimit(caller_cred, &process->cred)) {
        result = -LINUX_EPERM;
    } else {
        uint64_t cur[2];
        if (resource == RLIMIT_CORE_) {
            cur[0] = process->core_limit[0];
            cur[1] = process->core_limit[1];
        } else if (process->rlimits_set & (1u << resource)) {
            cur[0] = process->rlimits[resource][0];
            cur[1] = process->rlimits[resource][1];
        } else if (resource == RLIMIT_STACK_) {
            cur[0] = default_stack;
            cur[1] = UINT64_MAX;
        } else if (resource == RLIMIT_NOFILE_) {
            cur[0] = default_nofile;
            cur[1] = max_nofile;
        } else if (resource == RLIMIT_MSGQUEUE_) {
            cur[0] = cur[1] = 819200; // Linux's MQ_BYTES_MAX: the bytes a user's queues may take
        } else {
            cur[0] = cur[1] = UINT64_MAX;
        }
        if (limit) {
            int may_raise = !caller_cred || kernel_cred_capable(caller_cred, KERNEL_CAP_SYS_RESOURCE);
            if (limit[0] > limit[1]) result = -LINUX_EINVAL;
            else if (limit[1] > cur[1] && !may_raise) result = -LINUX_EPERM;
            else if (resource == RLIMIT_CORE_) memcpy(process->core_limit, limit, sizeof(process->core_limit));
            else {
                process->rlimits[resource][0] = limit[0];
                process->rlimits[resource][1] = limit[1];
                process->rlimits_set |= (1u << resource);
                // Another process's descriptors take it at its next call (kernel_observe_refresh).
                if (resource == RLIMIT_NOFILE_ && pid != caller_pid) process->flags |= KERNEL_PID_NOFILE_CHANGED;
            }
        }
        if (!result && old) memcpy(old, cur, sizeof(cur));
    }
    unlock(table);
    return result;
}

// A thread that has not ended: not a zombie, nor a first thread its group outlives.
static int live_thread(const KernelPidRecord *record) {
    return record->state != KERNEL_PID_FREE && record->state != KERNEL_PID_ZOMBIE &&
           !(record->kind == KERNEL_PID_PROCESS && record->leader_exited);
}

// Linux keeps the nice value per thread (task_struct): PRIO_PROCESS names one thread by its tid
// (0: the caller), PRIO_PGRP every thread of the processes in a group, PRIO_USER every thread whose
// real uid is the one named (kernel/sys.c). A process record is its first thread, and a thread that
// ended is still one of them until it is reaped: a zombie, or a first thread its group outlives.
enum { RLIMIT_NICE_ = 13 };

static const KernelPidRecord *priority_group(KernelPidTable *records, const KernelPidRecord *task) {
    return task->kind == KERNEL_PID_THREAD ? find_process(records, task->tgid) : task;
}

static int priority_matches(KernelPidTable *records, const KernelPidRecord *p, int which, int32_t who) {
    if (p->state == KERNEL_PID_FREE) return 0;
    if (p->kind != KERNEL_PID_PROCESS && p->kind != KERNEL_PID_THREAD) return 0;
    switch (which) {
    case 0: return p->id == who; // PRIO_PROCESS
    case 1: { // PRIO_PGRP
        const KernelPidRecord *group = priority_group(records, p);
        return group && group->pgid == who;
    }
    case 2: return p->cred.uid == (uint32_t)who; // PRIO_USER
    default: return 0;
    }
}

// Linux's can_nice: a nice value below the thread's own takes room under its RLIMIT_NICE (20 - nice).
static int nice_allowed(KernelPidTable *records, const KernelPidRecord *p, int nice) {
    const KernelPidRecord *group = priority_group(records, p);
    uint64_t limit = group && (group->rlimits_set & (1u << RLIMIT_NICE_)) ? group->rlimits[RLIMIT_NICE_][0] : 0;
    return nice >= p->sched.nice || (uint64_t)(20 - nice) <= limit;
}

// `who` 0: the caller's thread, group or real uid. -ESRCH without a caller.
static int priority_who(KernelPidTable *records, int32_t caller_tid, int which, int32_t *who) {
    if (*who) return 0;
    const KernelPidRecord *caller = find(records, caller_tid);
    const KernelPidRecord *group = caller ? priority_group(records, caller) : NULL;
    if (!group) return -LINUX_ESRCH;
    *who = which == 0 ? caller->id : (which == 1 ? group->pgid : (int32_t)caller->cred.uid);
    return 0;
}

int kernel_ptable_getpriority(KernelProcessTable *table, int32_t caller_tid, int which, int32_t who) {
    if (which < 0 || which > 2 || who < 0) return -LINUX_EINVAL;
    lock(table);
    int error = priority_who(table->records, caller_tid, which, &who);
    int found = 0;
    int best = 19;
    for (size_t i = 0; !error && i < KERNEL_PID_SLOTS; ++i) {
        const KernelPidRecord *p = &table->records->records[i];
        if (!priority_matches(table->records, p, which, who)) continue;
        if (!found || p->sched.nice < best) best = p->sched.nice;
        found = 1;
    }
    unlock(table);
    return error ? error : found ? (20 - best) : -LINUX_ESRCH;
}

int kernel_ptable_setpriority(KernelProcessTable *table, int32_t caller_tid, const KernelCredentials *caller_cred,
                              int which, int32_t who, int nice) {
    if (which < 0 || which > 2 || who < 0) return -LINUX_EINVAL;
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;
    int cap_nice = !caller_cred || kernel_cred_capable(caller_cred, KERNEL_CAP_SYS_NICE);
    lock(table);
    int error = priority_who(table->records, caller_tid, which, &who);
    int found = 0;
    for (size_t i = 0; !error && i < KERNEL_PID_SLOTS; ++i) {
        KernelPidRecord *p = &table->records->records[i];
        if (!priority_matches(table->records, p, which, who)) continue;
        found = 1;
        // set_one_prio: the caller's euid is the thread's uid or euid, and only CAP_SYS_NICE lowers it.
        if (!cap_nice && caller_cred->euid != p->cred.uid && caller_cred->euid != p->cred.euid) {
            error = -LINUX_EPERM;
            continue;
        }
        // can_nice: lowering it takes CAP_SYS_NICE or room under the thread's RLIMIT_NICE.
        if (!cap_nice && !nice_allowed(table->records, p, nice)) {
            error = -LINUX_EACCES;
            continue;
        }
        p->sched.nice = (int8_t)nice;
    }
    unlock(table);
    return error ? error : found ? 0 : -LINUX_ESRCH;
}

// The task `visible` names in the pid namespace of `caller_tid`, a zombie included; the caller for
// 0. What the scheduling calls act on, and what a pid names wherever Linux asks find_get_pid.
static KernelPidRecord *sched_target(KernelPidTable *records, int32_t caller_tid, int32_t visible) {
    if (visible < 0) return NULL;
    if (!visible) return find(records, caller_tid);
    return find(records, pidns_resolve(records, pidns_for(records, caller_tid), visible));
}

int kernel_ptable_task_exists(KernelProcessTable *table, int32_t caller_tid, int32_t visible) {
    lock(table);
    int found = visible > 0 && sched_target(table->records, caller_tid, visible) != NULL;
    unlock(table);
    return found;
}

int kernel_ptable_get_sched(KernelProcessTable *table, int32_t caller_tid, int32_t tid, KernelPidSched *out) {
    lock(table);
    const KernelPidRecord *target = sched_target(table->records, caller_tid, tid);
    if (target) *out = target->sched;
    unlock(table);
    return target ? 0 : -LINUX_ESRCH;
}

static int sched_permitted(KernelPidTable *records, const KernelCredentials *caller, const KernelPidRecord *target,
                           const KernelPidSched *want, unsigned fields) {
    if (!caller || kernel_cred_capable(caller, KERNEL_CAP_SYS_NICE)) return 0;
    const KernelPidSched *now = &target->sched;
    if ((fields & ~KERNEL_SCHED_SET_IOPRIO) && caller->euid != target->cred.uid && caller->euid != target->cred.euid)
        return -LINUX_EPERM;
    if ((fields & KERNEL_SCHED_SET_IOPRIO) && target->cred.uid != caller->euid && target->cred.uid != caller->uid)
        return -LINUX_EPERM;
    if (fields & KERNEL_SCHED_SET_POLICY) {
        if (want->policy == KERNEL_SCHED_FIFO || want->policy == KERNEL_SCHED_RR) return -LINUX_EPERM;
        if (now->policy == KERNEL_SCHED_IDLE && want->policy != KERNEL_SCHED_IDLE) return -LINUX_EPERM;
        if (now->reset_on_fork && !want->reset_on_fork) return -LINUX_EPERM;
    }
    if ((fields & KERNEL_SCHED_SET_NICE) && !nice_allowed(records, target, want->nice)) return -LINUX_EPERM;
    return 0;
}

int kernel_ptable_set_sched(KernelProcessTable *table, int32_t caller_tid, const KernelCredentials *caller,
                            int32_t tid, const KernelPidSched *want, unsigned fields) {
    lock(table);
    KernelPidRecord *target = sched_target(table->records, caller_tid, tid);
    int result = target ? sched_permitted(table->records, caller, target, want, fields) : -LINUX_ESRCH;
    if (!result) {
        KernelPidSched *sched = &target->sched;
        if (fields & KERNEL_SCHED_SET_CPUS) sched->cpus = want->cpus;
        if (fields & KERNEL_SCHED_SET_POLICY) {
            sched->policy = want->policy;
            sched->priority = want->priority;
            sched->reset_on_fork = want->reset_on_fork;
        }
        if (fields & KERNEL_SCHED_SET_NICE) sched->nice = want->nice;
        if (fields & KERNEL_SCHED_SET_IOPRIO) sched->ioprio = want->ioprio;
    }
    unlock(table);
    return result;
}

int kernel_ptable_inherit_thread(KernelProcessTable *table, int32_t child, int32_t creator) {
    lock(table);
    KernelPidRecord *record = find(table->records, child);
    const KernelPidRecord *from = find(table->records, creator);
    if (record && from) {
        record->sched = sched_forked(from->sched);
        record->personality = from->personality;
    }
    unlock(table);
    return record && from ? 0 : -LINUX_ESRCH;
}

int64_t kernel_ptable_personality(KernelProcessTable *table, int32_t tid, uint32_t persona) {
    lock(table);
    KernelPidRecord *record = find(table->records, tid);
    int64_t result = record ? (int64_t)record->personality : -LINUX_ESRCH;
    if (record && persona != UINT32_MAX) record->personality = persona;
    unlock(table);
    return result;
}

// The I/O priority a thread has in effect: what it set, or for the class NONE the best-effort class
// at the level of its nice value (Linux's __get_task_ioprio; the instance runs no real-time class
// on I/O). A value is the class in bits 13-15 and the level in bits 0-2. A thread that ended has
// none of its own, and setting one leaves none: Linux lets go of its io_context (exit_io_context).
static int ioprio_effective(const KernelPidRecord *p) {
    enum { CLASS_SHIFT = 13, CLASS_BE = 2 };
    if (live_thread(p) && p->sched.ioprio >> CLASS_SHIFT) return p->sched.ioprio;
    return CLASS_BE << CLASS_SHIFT | (p->sched.nice + 20) / 5;
}

int kernel_ptable_ioprio(KernelProcessTable *table, int32_t caller_tid, const KernelCredentials *caller, int which,
                         int32_t who, int set) {
    if (which < 0 || which > 2 || who < 0) return -LINUX_EINVAL;
    lock(table);
    int result = priority_who(table->records, caller_tid, which, &who);
    int found = 0, best = 0;
    for (unsigned i = 0; !result && i < used_slots(table->records); ++i) {
        KernelPidRecord *p = &table->records->records[i];
        if (!priority_matches(table->records, p, which, who)) continue;
        KernelPidSched want = {.ioprio = (uint16_t)set};
        // One thread's as it was set (get_task_raw_ioprio); the best in effect of a group's or a user's.
        int value = which ? ioprio_effective(p) : live_thread(p) ? p->sched.ioprio : 0;
        if (set < 0) best = found ? (value < best ? value : best) : value;
        else result = sched_permitted(table->records, caller, p, &want, KERNEL_SCHED_SET_IOPRIO);
        if (set >= 0 && !result && live_thread(p)) p->sched.ioprio = (uint16_t)set;
        found = 1;
    }
    unlock(table);
    if (result) return result;
    if (!found) return -LINUX_ESRCH;
    return set < 0 ? best : 0;
}

// An open /proc/TID file refers to one task allocation. Threads observe their
// group's value. A privileged change also sets the unprivileged lower bound.
int kernel_ptable_oom_adj(KernelProcessTable *table, int32_t tid, uint64_t identity, int *value,
                          int write, int privileged) {
    lock(table);
    KernelPidRecord *t = find(table->records, tid);
    KernelPidRecord *p = t && t->identity == identity ? live_process(table->records, t->tgid) : NULL;
    int error = 0;
    if (!p) error = -LINUX_ESRCH;
    else if (!write) *value = p->oom_score_adj;
    else if (*value < -1000 || *value > 1000) error = -LINUX_EINVAL;
    else if (!privileged && *value < p->oom_score_adj_min) error = -LINUX_EPERM;
    else {
        p->oom_score_adj = (int16_t)*value;
        if (privileged) p->oom_score_adj_min = (int16_t)*value;
    }
    unlock(table);
    return error;
}

int kernel_ptable_dumpable(KernelProcessTable *table, int32_t pid, int set) {
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && set >= 0) process->dumpable = (uint32_t)set;
    int result = process ? (int)process->dumpable : -LINUX_ESRCH;
    unlock(table);
    return result;
}

void kernel_ptable_set_sleeping(KernelProcessTable *table, int32_t tid, uint32_t *slot, int sleeping,
                                const KernelPidSleepCall *call) {
    KernelPidRecord *records = table->records->records;
    // The record stays in its slot while its thread lives: only the first look searches, and a
    // thread without one (KERNEL_PID_SLOTS) looks once.
    if (*slot == KERNEL_PID_SLOTS) return;
    if (*slot > KERNEL_PID_SLOTS || __atomic_load_n(&records[*slot].id, __ATOMIC_RELAXED) != tid) {
        unsigned index = 0, used = used_slots(table->records);
        for (; index < used; ++index) {
            const KernelPidRecord *record = &records[probe((int32_t)tid, index, used)];
            if (__atomic_load_n(&record->id, __ATOMIC_RELAXED) == tid &&
                __atomic_load_n(&record->state, __ATOMIC_RELAXED) != KERNEL_PID_FREE)
                break;
        }
        *slot = index == used ? KERNEL_PID_SLOTS : probe((int32_t)tid, index, used);
        if (*slot == KERNEL_PID_SLOTS) return;
    }
    if (sleeping) {
        KernelPidSleepCall *to = &table->records->sleep_call[*slot];
        const KernelPidSleepCall none = {.number = -1};
        if (!call) call = &none;
        __atomic_store_n(&to->number, call->number, __ATOMIC_RELAXED);
        for (int i = 0; i < 6; ++i) __atomic_store_n(&to->args[i], call->args[i], __ATOMIC_RELAXED);
        __atomic_store_n(&to->sp, call->sp, __ATOMIC_RELAXED);
        __atomic_store_n(&to->pc, call->pc, __ATOMIC_RELAXED);
    }
    atomic_store_explicit(&records[*slot].sleeping, (uint32_t)sleeping, memory_order_release);
}

// ---- ptrace (refactor/32-ptrace.md) -------------------------------------------------------------

static KernelPtraceRecord *trace_at(KernelPidTable *records, const KernelPidRecord *record) {
    return &records->ptrace[record - records->records];
}

// The tracee in `record` runs on: its sleep on `wake` ends, in whichever host process runs it.
static void wake_tracee(KernelPidTable *records, Notices *notices, KernelPidRecord *record) {
    KernelPtraceRecord *trace = trace_at(records, record);
    atomic_fetch_add_explicit(&trace->wake, 1, memory_order_release);
    if (notices->count < NOTICES)
        notices->notices[notices->count++] = (KernelPidNotice){.pid = record->id, .host = record->host,
                                                               .events = &trace->wake};
}

// The tracees of thread `tracer` (or, `tracer` 0, of every thread of process `tgid`) are let go: a
// stopped one runs on with its signal suppressed, as Linux's exit_ptrace detaches them.
static void detach_tracees(KernelProcessTable *table, Notices *notices, int32_t tracer, int32_t tgid) {
    KernelPidTable *records = table->records;
    unsigned used = used_slots(records);
    for (unsigned index = 0; index < used; ++index) {
        KernelPidRecord *record = &records->records[index];
        KernelPtraceRecord *trace = &records->ptrace[index];
        if (record->state == KERNEL_PID_FREE || !trace->tracer) continue;
        if (tracer ? trace->tracer != tracer : trace->tracer_tgid != tgid) continue;
        if (trace->exited) {
            exit_reported(table, notices, record);
            continue;
        }
        int exitkill = (trace->options & (1u << 20)) != 0; // PTRACE_O_EXITKILL
        int stopped = trace->stopped;
        uint32_t wake = atomic_load_explicit(&trace->wake, memory_order_relaxed);
        memset(trace, 0, sizeof(*trace));
        atomic_store_explicit(&trace->wake, wake, memory_order_relaxed);
        if (exitkill && notices->namespace_member_count < KERNEL_PID_SLOTS)
            notices->namespace_members[notices->namespace_member_count++] = record->tgid;
        if (stopped) wake_tracee(records, notices, record);
    }
}

// The thread of `record` ends (and with `process_ends` its process): it is no longer stopped, and the
// requests made of it, or of its process, are not going to be answered (kernel_ptable_remote_call).
static void trace_ends(KernelPidTable *records, Notices *notices, KernelPidRecord *record, int process_ends) {
    trace_at(records, record)->stopped = 0;
    remote_ends(records, notices, record->id, process_ends ? record->id : 0);
}

// Thread `record`, not its process's first, ends with `status`: a traced one stays, a zombie, until
// its tracer's wait (with __WALL or __WCLONE) has seen it end, as Linux's exit_notify keeps it.
static int thread_exit_traced(KernelProcessTable *table, Notices *notices, KernelPidRecord *record, int32_t status) {
    KernelPidTable *records = table->records;
    KernelPtraceRecord *trace = trace_at(records, record);
    if (!trace->tracer || !find_process(records, trace->tracer_tgid)) return 0;
    int32_t code = status & 0xff;
    record->state = KERNEL_PID_ZOMBIE;
    record->exiting = 1;
    trace->exited = trace->report = 1;
    trace->status = code << 8;
    notice_parent(table, notices, trace->tracer_tgid, record, CLD_EXITED, code);
    return 1;
}

// The end of `record` its tracer was to be told of first has been told, or the tracer is gone: a
// thread's record goes; a process is its parent's to wait for now, as any zombie.
static void exit_reported(KernelProcessTable *table, Notices *notices, KernelPidRecord *record) {
    KernelPidTable *records = table->records;
    KernelPtraceRecord *trace = trace_at(records, record);
    if (record->kind == KERNEL_PID_THREAD) {
        release(records, record);
        return;
    }
    uint32_t wake = atomic_load_explicit(&trace->wake, memory_order_relaxed);
    memset(trace, 0, sizeof(*trace));
    atomic_store_explicit(&trace->wake, wake, memory_order_relaxed);
    int value, code = status_code(record->status, &value);
    notice_parent(table, notices, record->parent, record, code, value);
    if (reaped_at_once(records, record)) release(records, record);
}

int kernel_ptable_ptrace_attach(KernelProcessTable *table, int32_t tracer, int32_t target, int how, uint32_t options,
                                const KernelCredentials *cred) {
    (void)cred; // the caller checked the permission (kernel_ptrace_may_attach)
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *tracee = find(records, target);
    KernelPidRecord *process = tracee ? find_process(records, tracee->tgid) : NULL;
    int result = !tracee || !process || process->state == KERNEL_PID_ZOMBIE || process->exiting ? -LINUX_ESRCH : 0;
    int32_t tracer_tgid = 0;
    if (!result && how == KERNEL_PTRACE_TRACEME) {
        // Its parent's thread that made it (or the parent's first one) traces it.
        tracer_tgid = process->parent;
        tracer = process->parent_tid ? process->parent_tid : process->parent;
        if (!tracer_tgid || !find(records, tracer)) result = -LINUX_EPERM;
    } else if (!result) {
        KernelPidRecord *own = find(records, tracer);
        tracer_tgid = own ? own->tgid : 0;
        if (!tracer_tgid || tracer_tgid == tracee->tgid) result = -LINUX_EPERM; // its own thread group
    }
    KernelPtraceRecord *trace = result ? NULL : trace_at(records, tracee);
    if (trace && trace->tracer) result = -LINUX_EPERM;
    if (trace && !result) {
        uint32_t wake = atomic_load_explicit(&trace->wake, memory_order_relaxed);
        memset(trace, 0, sizeof(*trace));
        atomic_store_explicit(&trace->wake, wake, memory_order_relaxed);
        trace->tracer = tracer;
        trace->tracer_tgid = tracer_tgid;
        trace->options = options;
        trace->seized = how == KERNEL_PTRACE_SEIZE;
        atomic_fetch_or_explicit(&tracee->work, KERNEL_PID_WORK_NEW, memory_order_release);
    }
    int32_t tgid = tracee ? tracee->tgid : 0;
    unlock(table);
    if (!result && how == KERNEL_PTRACE_ATTACH) {
        // As Linux's ptrace_attach: SIGSTOP to the thread, from the kernel.
        const LinuxSignalfdSiginfo stop = {.ssi_signo = 19, .ssi_code = SI_KERNEL_};
        kernel_ptable_queue_signal(table, tgid, target, &stop);
    }
    return result;
}

int32_t kernel_ptable_tracer(KernelProcessTable *table, int32_t tid) {
    if (!table) return 0;
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *tracee = find(records, tid);
    int32_t tracer = tracee ? trace_at(records, tracee)->tracer : 0;
    unlock(table);
    return tracer;
}

int kernel_ptable_ptrace_get(KernelProcessTable *table, int32_t tracer, int32_t target, int stopped,
                             KernelPtraceRecord **out) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *tracee = find(records, target);
    KernelPtraceRecord *trace = tracee ? trace_at(records, tracee) : NULL;
    int result = trace && trace->tracer == tracer && (!stopped || trace->stopped) ? 0 : -LINUX_ESRCH;
    if (!result && out) {
        *out = trace;
        return 0; // the caller lets go of the lock (kernel_ptable_ptrace_done)
    }
    unlock(table);
    return result;
}

void kernel_ptable_ptrace_done(KernelProcessTable *table) { unlock(table); }

int kernel_ptable_ptrace_resume(KernelProcessTable *table, int32_t tracer, int32_t target, int how, int signal) {
    KernelPidTable *records = table->records;
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *tracee = find(records, target);
    KernelPtraceRecord *trace = tracee ? trace_at(records, tracee) : NULL;
    int result = trace && trace->tracer == tracer && trace->stopped ? 0 : -LINUX_ESRCH;
    // As Linux's: only a seized thread's PTRACE_EVENT_STOP may be listened from.
    if (!result && how == KERNEL_PTRACE_LISTEN && (!trace->seized || (trace->siginfo.ssi_code >> 8) != 128))
        result = -LINUX_EIO;
    if (!result) {
        trace->stopped = 0;
        trace->report = 0;
        trace->resume = how == KERNEL_PTRACE_LISTEN ? 0 : signal;
        trace->syscalls = how == KERNEL_PTRACE_SYSCALLS;
        trace->step = how == KERNEL_PTRACE_SINGLESTEP;
        trace->listening = how == KERNEL_PTRACE_LISTEN;
        if (how == KERNEL_PTRACE_DETACH) {
            trace->tracer = trace->tracer_tgid = 0;
            trace->options = trace->seized = 0;
            trace->trap = 0;
            trace->step = 0;
            atomic_fetch_or_explicit(&tracee->work, KERNEL_PID_WORK_NEW, memory_order_release);
        }
        wake_tracee(records, &notices, tracee);
    }
    unlock_and_deliver(table, &notices);
    return result;
}

int kernel_ptable_ptrace_interrupt(KernelProcessTable *table, int32_t tracer, int32_t target, int attach,
                                   int32_t *tgid) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *tracee = find(records, target);
    KernelPtraceRecord *trace = tracee ? trace_at(records, tracee) : NULL;
    const KernelPidRecord *process = tracee ? find_process(records, tracee->tgid) : NULL;
    int result = trace && process && trace->tracer == tracer ? 0 : -LINUX_ESRCH;
    if (!result && !attach && !trace->seized) result = -LINUX_EIO;
    // A thread in a stop has nothing to do; but one listening is in its job-control stop.
    if (!result && !trace->stopped && (!attach || process->state == KERNEL_PID_STOPPED)) {
        trace->trap = 1;
        *tgid = tracee->tgid;
        result = 1;
    }
    unlock(table);
    return result;
}

void kernel_ptable_ptrace_wake(KernelProcessTable *table, int32_t tid) {
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *tracee = find(table->records, tid);
    if (tracee && trace_at(table->records, tracee)->stopped) wake_tracee(table->records, &notices, tracee);
    unlock_and_deliver(table, &notices);
}

// ---- Requests to another process (core/task/remote.h) ----------------------------------------

// The requests made of thread `tid` or of process `tgid` (0: none) fail: their target is gone.
static void remote_ends(KernelPidTable *records, Notices *notices, int32_t tid, int32_t tgid) {
    if (!atomic_load_explicit(&records->remote_open, memory_order_relaxed)) return;
    unsigned used = used_slots(records);
    for (unsigned index = 0; index < used; ++index) {
        KernelRemoteRequest *request = &records->remote[index];
        if (request->state != KERNEL_REMOTE_POSTED && request->state != KERNEL_REMOTE_TAKEN) continue;
        int mine = request->answerer == KERNEL_REMOTE_THREAD ? request->target == tid
                                                              : tgid && request->target == tgid;
        if (!mine) continue;
        atomic_fetch_sub_explicit(&records->remote_open, 1, memory_order_relaxed);
        request->state = KERNEL_REMOTE_ANSWERED;
        request->result = -LINUX_ESRCH;
        request->size = 0;
        wake_parent(records, notices, request->requester_tgid);
    }
}

unsigned char *kernel_ptable_remote_block(KernelProcessTable *table, int32_t tid) {
    if (!table->transfers) return NULL;
    lock(table);
    KernelPidRecord *self = find(table->records, tid);
    unsigned char *block = self ? table->transfers->bytes[self - table->records->records] : NULL;
    unlock(table);
    return block;
}

int kernel_ptable_space(KernelProcessTable *table, int32_t pid, uint64_t *identity, uint32_t *space) {
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process) {
        uint32_t *number = &table->records->spaces[process - table->records->records];
        if (!*number) *number = 1;
        *identity = process->identity;
        *space = *number;
    }
    unlock(table);
    return process ? 0 : -LINUX_ESRCH;
}

int kernel_ptable_remote_waiting(KernelProcessTable *table) {
    return atomic_load_explicit(&table->records->remote_open, memory_order_acquire) != 0;
}

// Who answers `request`, as the table says now: the host process to ring (memory), or the stopped
// tracee's record (registers). 0, or -ESRCH.
static int answerer_of(KernelPidTable *records, int32_t tid, KernelRemoteRequest *request, KernelPidRecord **thread) {
    *thread = NULL;
    if (request->answerer == KERNEL_REMOTE_MEMORY) {
        KernelPidRecord *process = live_process(records, request->target);
        if (!process || process->exiting || !process->host || (process->flags & KERNEL_PID_HOST_GONE))
            return -LINUX_ESRCH;
        if (request->space && request->space != records->spaces[process - records->records]) return -LINUX_ESRCH;
        request->target_host = process->host;
        return 0;
    }
    KernelPidRecord *tracee = find(records, request->target);
    KernelPtraceRecord *trace = tracee ? trace_at(records, tracee) : NULL;
    if (!trace || trace->tracer != tid || !trace->stopped) return -LINUX_ESRCH;
    *thread = tracee;
    return 0;
}

int64_t kernel_ptable_remote_call(KernelProcessTable *table, struct KernelTask *task, int32_t tid,
                                  KernelRemoteRequest *request) {
    KernelPidTable *records = table->records;
    Notices notices = {.count = 0};
    if (!table->transfers) return -LINUX_ENOSYS;
    lock(table);
    KernelPidRecord *self = find(records, tid), *own = self ? live_process(records, self->tgid) : NULL, *tracee;
    int error = own ? answerer_of(records, tid, request, &tracee) : -LINUX_ESRCH;
    if (error) {
        unlock(table);
        return error;
    }
    KernelRemoteRequest *slot = &records->remote[self - records->records];
    uint32_t sequence = slot->sequence + 1;
    *slot = *request;
    slot->state = KERNEL_REMOTE_POSTED;
    slot->sequence = sequence;
    slot->requester = tid;
    slot->requester_tgid = own->id;
    atomic_fetch_add_explicit(&records->remote_open, 1, memory_order_release);
    _Atomic uint32_t *events = &own->events; // the answer moves it (kernel_ptable_remote_answer)
    uint32_t seen = atomic_load_explicit(events, memory_order_acquire);
    int64_t host = slot->target_host;
    if (tracee) wake_tracee(records, &notices, tracee);
    unlock_and_deliver(table, &notices);
    if (!tracee && table->ring) table->ring(table, host);
    int interrupted = 0;
    for (;;) {
        if (!table->host || !table->host->wait) return -LINUX_ENOSYS;
        if (table->host->wait(table->context, interrupted ? NULL : task, events, seen) == -LINUX_EINTR)
            interrupted = 1;
        lock(table);
        seen = atomic_load_explicit(events, memory_order_acquire);
        slot = &records->remote[self - records->records];
        int64_t result = 0;
        int done = slot->sequence != sequence || slot->requester != tid; // the record went: impossible while it waits
        if (done) {
            result = -LINUX_ESRCH;
        } else if (slot->state == KERNEL_REMOTE_ANSWERED) {
            done = 1;
            result = slot->result;
            request->size = slot->size;
            slot->state = KERNEL_REMOTE_FREE;
        } else if (interrupted && slot->state == KERNEL_REMOTE_POSTED) {
            // Nobody has it yet: it is withdrawn, and the caller takes the signal.
            done = 1;
            result = -LINUX_EINTR;
            slot->state = KERNEL_REMOTE_FREE;
            atomic_fetch_sub_explicit(&records->remote_open, 1, memory_order_relaxed);
        }
        unlock(table);
        if (done) return result;
    }
}

int kernel_ptable_remote_take(KernelProcessTable *table, unsigned kind, int64_t host, int32_t tid,
                              KernelRemoteRequest *out, uint32_t *slot, void *input, size_t capacity) {
    KernelPidTable *records = table->records;
    if (!table->transfers || !kernel_ptable_remote_waiting(table)) return 0;
    lock(table);
    unsigned used = used_slots(records);
    int taken = 0;
    for (unsigned index = 0; index < used && !taken; ++index) {
        KernelRemoteRequest *request = &records->remote[index];
        if (request->state != KERNEL_REMOTE_POSTED || request->answerer != kind) continue;
        if (kind == KERNEL_REMOTE_MEMORY ? request->target_host != host || (tid && request->target != tid)
                                         : request->target != tid)
            continue;
        request->state = KERNEL_REMOTE_TAKEN;
        *out = *request;
        *slot = index;
        if (out->size > capacity) out->size = capacity;
        memcpy(input, table->transfers->bytes[index], (size_t)out->size);
        taken = 1;
    }
    unlock(table);
    return taken;
}

void kernel_ptable_remote_answer(KernelProcessTable *table, uint32_t slot, const KernelRemoteRequest *taken,
                                 int64_t result, const void *output, size_t size) {
    KernelPidTable *records = table->records;
    Notices notices = {.count = 0};
    if (slot >= KERNEL_PID_SLOTS || size > KERNEL_TRANSFER_BLOCK) return;
    lock(table);
    KernelRemoteRequest *request = &records->remote[slot];
    if (request->state == KERNEL_REMOTE_TAKEN && request->sequence == taken->sequence &&
        request->requester == taken->requester) {
        if (size) memcpy(table->transfers->bytes[slot], output, size);
        request->result = result;
        request->size = size;
        request->state = KERNEL_REMOTE_ANSWERED;
        atomic_fetch_sub_explicit(&records->remote_open, 1, memory_order_relaxed);
        wake_parent(records, &notices, request->requester_tgid);
    }
    unlock_and_deliver(table, &notices);
}

KernelPtraceRecord *kernel_ptable_trace_of(KernelProcessTable *table, const _Atomic uint32_t *work) {
    const KernelPidRecord *first = table->records->records;
    uintptr_t at = (uintptr_t)work, start = (uintptr_t)&first->work;
    if (at < start || (at - start) % sizeof(KernelPidRecord)) return NULL;
    size_t slot = (at - start) / sizeof(KernelPidRecord);
    return slot < KERNEL_PID_SLOTS ? &table->records->ptrace[slot] : NULL;
}

int kernel_ptable_ptrace_stop(KernelProcessTable *table, int32_t tid, int32_t status, const LinuxSignalfdSiginfo *info,
                              uint64_t message, uint32_t *seen) {
    KernelPidTable *records = table->records;
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *tracee = find(records, tid);
    KernelPtraceRecord *trace = tracee ? trace_at(records, tracee) : NULL;
    int traced = trace && trace->tracer;
    if (traced) {
        trace->stopped = 1;
        trace->report = 1;
        trace->listening = 0;
        trace->status = status;
        trace->resume = 0;
        trace->message = message;
        trace->siginfo = info ? *info : (LinuxSignalfdSiginfo){0};
        *seen = atomic_load_explicit(&trace->wake, memory_order_acquire);
        notice_parent(table, &notices, trace->tracer_tgid, tracee, CLD_TRAPPED, (status >> 8) & 0x7f);
    }
    unlock_and_deliver(table, &notices);
    return traced;
}

int kernel_ptable_ptrace_inherit(KernelProcessTable *table, int32_t parent, int32_t child, int event, int32_t trap,
                                 int32_t seized_trap) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *from = find(records, parent), *to = find(records, child);
    KernelPtraceRecord *trace = from ? trace_at(records, from) : NULL;
    int traced = to && trace && trace->tracer && (trace->options & (UINT32_C(1) << event));
    if (traced) {
        KernelPtraceRecord *made = trace_at(records, to);
        uint32_t wake = atomic_load_explicit(&made->wake, memory_order_relaxed);
        memset(made, 0, sizeof(*made));
        atomic_store_explicit(&made->wake, wake, memory_order_relaxed);
        made->tracer = trace->tracer;
        made->tracer_tgid = trace->tracer_tgid;
        made->options = trace->options;
        made->seized = trace->seized;
        made->event = trace->seized ? seized_trap : trap;
        made->event_call = -1;
        atomic_fetch_or_explicit(&to->work, KERNEL_PID_WORK_NEW, memory_order_release);
    }
    unlock(table);
    return traced;
}

int kernel_ptable_ptrace_event(KernelProcessTable *table, int32_t tid, int32_t event, uint64_t message, int32_t about,
                               int32_t call, int now) {
    KernelPidTable *records = table->records;
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *tracee = find(records, tid);
    KernelPtraceRecord *trace = tracee ? trace_at(records, tracee) : NULL;
    int traced = trace && trace->tracer;
    if (traced && about) message = (uint64_t)pidns_visible(records, pidns_for(records, trace->tracer_tgid), about);
    if (traced && !now) {
        trace->event = event;
        trace->event_message = message;
        trace->event_call = call;
    } else if (traced) {
        enum { SIGTRAP = 5 };
        int32_t code = SIGTRAP | (event << 8);
        trace->stopped = trace->report = 1;
        trace->listening = 0;
        trace->status = (code << 8) | 0x7f;
        trace->resume = 0;
        trace->message = message;
        trace->siginfo = (LinuxSignalfdSiginfo){.ssi_signo = SIGTRAP, .ssi_code = code};
        notice_parent(table, &notices, trace->tracer_tgid, tracee, CLD_TRAPPED, SIGTRAP);
    }
    unlock_and_deliver(table, &notices);
    return traced;
}

int32_t kernel_ptable_ptrace_take_event(KernelProcessTable *table, int32_t tid, uint64_t *message, int32_t *call) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *tracee = find(records, tid);
    KernelPtraceRecord *trace = tracee ? trace_at(records, tracee) : NULL;
    int32_t event = trace && trace->tracer ? trace->event : 0;
    *call = -1;
    if (trace) {
        *message = trace->event_message;
        if (event) *call = trace->event_call;
        trace->event = 0;
        trace->event_message = 0;
        trace->event_call = -1;
        // A trap its tracer asked for comes after the event: it stops again where it next can.
        if (!event && trace->tracer && trace->trap) event = 128; // KERNEL_PTRACE_EVENT_STOP
        if (event == 128) trace->trap = 0;
    }
    unlock(table);
    return event;
}

// ---- What system calls have to do -----------------------------------------------------------------

_Atomic uint32_t *kernel_ptable_work(KernelProcessTable *table, int32_t tid) {
    KernelPidRecord *records = table->records->records;
    unsigned used = used_slots(table->records);
    for (unsigned index = 0; index < used; ++index) {
        KernelPidRecord *record = &records[probe(tid, index, used)];
        if (__atomic_load_n(&record->id, __ATOMIC_RELAXED) == tid &&
            __atomic_load_n(&record->state, __ATOMIC_RELAXED) != KERNEL_PID_FREE)
            return &record->work;
    }
    return NULL;
}

void kernel_ptable_observe(KernelProcessTable *table, int32_t pid) {
    KernelPidRecord *records = table->records->records;
    unsigned used = used_slots(table->records);
    for (unsigned index = 0; index < used; ++index) {
        KernelPidRecord *record = &records[index];
        if (__atomic_load_n(&record->state, __ATOMIC_RELAXED) == KERNEL_PID_FREE) continue;
        if (pid && __atomic_load_n(&record->tgid, __ATOMIC_RELAXED) != pid) continue;
        atomic_fetch_or_explicit(&record->work, KERNEL_PID_WORK_NEW, memory_order_release);
    }
}

// ---- Terminals ----------------------------------------------------------------------------------

static int session_exists(KernelPidTable *records, int32_t sid) {
    FOR_EACH_PROCESS(records, record) if (record->sid == sid) return 1;
    return 0;
}

// A record of group `pgid`, or NULL when there is no such group.
static KernelPidRecord *group_member(KernelPidTable *records, int32_t pgid) {
    FOR_EACH_PROCESS(records, record) if (record->pgid == pgid) return record;
    return NULL;
}

static KernelPidTerminal *terminal_record(KernelPidTable *records, uint32_t id) {
    if (!id) return NULL;
    for (unsigned index = 0; index < KERNEL_PID_TERMINALS; ++index)
        if (records->terminals[index].id == id) return &records->terminals[index];
    return NULL;
}

// Terminal `id`'s binding to a session, or NULL; a binding whose session is gone goes.
static KernelPidTerminal *bound_terminal(KernelPidTable *records, uint32_t id) {
    KernelPidTerminal *terminal = terminal_record(records, id);
    if (terminal && !session_exists(records, terminal->sid)) {
        memset(terminal, 0, sizeof(*terminal));
        terminal = NULL;
    }
    return terminal;
}

static KernelPidTerminal *session_terminal(KernelPidTable *records, int32_t sid) {
    for (unsigned index = 0; index < KERNEL_PID_TERMINALS; ++index)
        if (records->terminals[index].id && records->terminals[index].sid == sid)
            return bound_terminal(records, records->terminals[index].id);
    return NULL;
}

static void hangup(KernelPidTable *records, uint32_t id) {
    KernelPidTerminal *terminal = terminal_record(records, id);
    if (terminal) memset(terminal, 0, sizeof(*terminal));
    FOR_EACH_PROCESS(records, record) if (record->terminal == id) record->terminal = 0;
}

// Its session leader lets go of terminal `id`: the foreground group gets SIGHUP, and SIGCONT too
// unless the leader ends (TIOCNOTTY), and the session loses the terminal, as Linux's
// disassociate_ctty does for a pseudo-terminal (the guest's terminals; the host's own are left to
// the host's hangup).
static void leader_hangup(KernelPidTable *records, uint32_t id, int on_exit, Notices *notices) {
    const KernelPidTerminal *terminal = bound_terminal(records, id);
    if (terminal && group_member(records, terminal->foreground)) add_hangup(notices, terminal->foreground, !on_exit);
    hangup(records, id);
}

// Whether group `pgid` is orphaned: none of its live members has a parent in another group of the
// same session, which could continue it (Linux's will_become_orphaned_pgrp).
static int orphaned(KernelPidTable *records, int32_t pgid) {
    FOR_EACH_PROCESS(records, member) {
        if (member->pgid != pgid || member->state == KERNEL_PID_ZOMBIE) continue;
        const KernelPidRecord *parent = live_process(records, member->parent);
        if (parent && parent->pgid != pgid && parent->sid == member->sid) return 0;
    }
    return 1;
}

static int has_stopped(KernelPidTable *records, int32_t pgid) {
    FOR_EACH_PROCESS(records, member) if (member->pgid == pgid && member->state == KERNEL_PID_STOPPED) return 1;
    return 0;
}

// Group `pgid`, which `outside` (a process of another group of its session) connected, may be
// orphaned now: when it is and has a stopped member, it gets SIGHUP and SIGCONT, as Linux's
// kill_orphaned_pgrp sends them.
static void check_orphaned(KernelPidTable *records, int32_t pgid, const KernelPidRecord *outside, Notices *notices) {
    if (!outside || outside->pgid == pgid || !group_member(records, pgid)) return;
    if (orphaned(records, pgid) && has_stopped(records, pgid)) add_hangup(notices, pgid, 1);
}

void kernel_ptable_hangup(KernelProcessTable *table, uint32_t terminal) {
    if (!terminal) return;
    lock(table);
    hangup(table->records, terminal);
    unlock(table);
}

void kernel_ptable_hangup_session(KernelProcessTable *table, uint32_t terminal) {
    if (!terminal || !table) return;
    lock(table);
    const KernelPidTerminal *bound = bound_terminal(table->records, terminal);
    int32_t leader = bound ? bound->sid : 0;
    hangup(table->records, terminal);
    unlock(table);
    if (leader <= 0) return;
    const LinuxSignalfdSiginfo hup = {.ssi_signo = 1, .ssi_code = SI_KERNEL_}, cont = {.ssi_signo = 18, .ssi_code = SI_KERNEL_};
    kernel_ptable_queue_signal(table, leader, 0, &hup);
    kernel_ptable_queue_signal(table, leader, 0, &cont);
}

// Sends `signal` from the kernel to every live process of group `pgid`: a pass takes the pids of a
// batch of records under the lock, and queues once it is released.
static void signal_group(KernelProcessTable *table, int32_t pgid, int signal) {
    if (pgid <= 0) return;
    const LinuxSignalfdSiginfo info = {.ssi_signo = (uint32_t)signal, .ssi_code = SI_KERNEL_};
    for (unsigned next = 0; next < used_slots(table->records);) {
        int32_t members[SIGNAL_BATCH];
        unsigned count = 0;
        lock(table);
        for (; next < used_slots(table->records) && count < SIGNAL_BATCH; ++next) {
            const KernelPidRecord *record = &table->records->records[next];
            if (record->state == KERNEL_PID_FREE || record->state == KERNEL_PID_ZOMBIE ||
                record->kind != KERNEL_PID_PROCESS || record->pgid != pgid || !record->host ||
                (record->flags & KERNEL_PID_HOST_GONE))
                continue;
            members[count++] = record->id;
        }
        unlock(table);
        for (unsigned index = 0; index < count; ++index) kernel_ptable_queue_signal(table, members[index], 0, &info);
    }
}

void kernel_ptable_signal_foreground(KernelProcessTable *table, uint32_t terminal, int signal) {
    lock(table);
    const KernelPidTerminal *bound = bound_terminal(table->records, terminal);
    int32_t foreground = bound && group_member(table->records, bound->foreground) ? bound->foreground : 0;
    unlock(table);
    signal_group(table, foreground, signal);
}

int kernel_ptable_terminal_background(KernelProcessTable *table, int32_t pid, uint32_t terminal) {
    KernelPidTable *records = table->records;
    int answer = 0;
    lock(table);
    const KernelPidRecord *process = live_process(records, pid);
    const KernelPidTerminal *bound = process && terminal && process->terminal == terminal
                                         ? session_terminal(records, process->sid) : NULL;
    if (bound && bound->id == terminal && bound->foreground != process->pgid &&
        group_member(records, bound->foreground))
        answer = orphaned(records, process->pgid) ? 2 : 1;
    unlock(table);
    return answer;
}

// The record of process `pid`, found without the lock (a signal handler's): NULL for none.
static KernelPidRecord *peek_process(KernelPidTable *records, int32_t pid) {
    unsigned used = used_slots(records);
    for (unsigned index = 0; pid > 0 && index < used; ++index) {
        KernelPidRecord *record = &records->records[probe(pid, index, used)];
        if (__atomic_load_n(&record->state, __ATOMIC_RELAXED) != KERNEL_PID_FREE &&
            __atomic_load_n(&record->id, __ATOMIC_RELAXED) == pid &&
            __atomic_load_n(&record->kind, __ATOMIC_RELAXED) == KERNEL_PID_PROCESS)
            return record;
    }
    return NULL;
}

int kernel_ptable_in_foreground(const KernelProcessTable *table, int32_t pid, uint32_t terminal) {
    const KernelPidRecord *record = table && terminal ? peek_process(table->records, pid) : NULL;
    if (!record) return 0;
    int32_t pgid = __atomic_load_n(&record->pgid, __ATOMIC_RELAXED);
    int32_t sid = __atomic_load_n(&record->sid, __ATOMIC_RELAXED);
    for (unsigned slot = 0; slot < KERNEL_PID_TERMINALS; ++slot) {
        const KernelPidTerminal *bound = &table->records->terminals[slot];
        if (__atomic_load_n(&bound->id, __ATOMIC_RELAXED) == terminal)
            return __atomic_load_n(&bound->sid, __ATOMIC_RELAXED) == sid &&
                   __atomic_load_n(&bound->foreground, __ATOMIC_RELAXED) == pgid;
    }
    return 0;
}

// ---- Exit and reparenting -----------------------------------------------------------------------

// Where the children of `process` go when it ends: the nearest ancestor that is a subreaper, else
// the instance's first process, else nowhere (0).
static int32_t reaper_of(KernelPidTable *records, const KernelPidRecord *process) {
    const KernelPidNamespace *ns = pidns_find(records, process->pid_namespace);
    const KernelPidRecord *ancestor = live_process(records, process->parent);
    for (unsigned depth = 0; ancestor && depth < KERNEL_PID_SLOTS; ++depth) {
        if (ancestor->pid_namespace != process->pid_namespace) break;
        if (ancestor->flags & KERNEL_PID_SUBREAPER) return ancestor->id;
        ancestor = live_process(records, ancestor->parent);
    }
    if (ns) return ns->init == process->id ? 0 : ns->init;
    const KernelPidRecord *first = live_process(records, 1);
    return first && first != process ? 1 : 0;
}

// The parent's SIGCHLD disposition controls automatic reaping only for SIGCHLD children.
static int reaped_at_once(KernelPidTable *records, const KernelPidRecord *child) {
    const KernelPidRecord *parent = live_process(records, child->parent);
    return !parent || (child->exit_signal == LINUX_SIGCHLD && (parent->flags & KERNEL_PID_NOCLDWAIT));
}

// Whether `signal`'s default action dumps core (Linux's SIG_KERNEL_COREDUMP_MASK).
static int dumps_core(int signal) {
    enum { SIGQUIT = 3, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGSEGV = 11, SIGXCPU = 24, SIGXFSZ, SIGSYS = 31 };
    switch (signal) {
    case SIGQUIT: case SIGILL: case SIGTRAP: case SIGABRT: case SIGBUS: case SIGFPE: case SIGSEGV:
    case SIGXCPU: case SIGXFSZ: case SIGSYS: return 1;
    default: return 0;
    }
}

// The wait status of `process` ending with `status`, with the core dump bit as the kernel
// decides it (refactor/90-known-defects.md, "Core dumps"): Linux's do_coredump dumps for a
// signal that dumps core, a dumpable process (a dumpable of 2 only to an absolute core_pattern,
// which "core" is not) and a soft RLIMIT_CORE of a page at least (binfmt's min_coredump).
static int32_t with_core_bit(const KernelPidRecord *process, int32_t status) {
    int signal = status & 0x7f;
    if (!signal || signal == 0x7f) return status; // an exit, a stop
    int dumped = dumps_core(signal) && process->dumpable == 1 && process->core_limit[0] >= 4096;
    return (status & ~0x80) | (dumped ? 0x80 : 0);
}

static void end_process(KernelProcessTable *table, KernelPidRecord *process, int32_t status, Notices *notices) {
    KernelPidTable *records = table->records;
    KernelPidNamespace *ns = pidns_find(records, process->pid_namespace);
    // An init whose namespace was rebooted ends as the reboot says, whatever killed it (Linux's
    // zap_pid_ns_processes sets its exit code so).
    unsigned reboot = ns ? (ns->init == process->id ? ns->reboot : 0) : process->id == 1 ? records->reboot : 0;
    if (reboot) status = (int32_t)reboot;
    if (ns && ns->init == process->id) {
        int was_dead = ns->dead;
        ns->init = 0;
        for (unsigned i = 0; i < KERNEL_PID_NAMESPACES; ++i) {
            KernelPidNamespace *other = &records->pid_namespaces[i];
            if (other->id && pidns_contains(records, ns, other->id)) other->dead = 1;
        }
        if (!was_dead) FOR_EACH_PROCESS(records, member) {
            if (member != process && member->state != KERNEL_PID_ZOMBIE && member->host &&
                pidns_contains(records, ns, member->pid_namespace) && notices->namespace_member_count < KERNEL_PID_SLOTS)
                notices->namespace_members[notices->namespace_member_count++] = member->id;
        }
    }
    ns_files_exit(records, process->id);
    detach_tracees(table, notices, 0, process->id); // as Linux's exit_ptrace
    trace_ends(records, notices, process, 1);
    KernelPtraceRecord *trace = trace_at(records, process);
    trace->report = 0; // a stop it did not live to have reported
    remove_threads(records, notices, process->id);
    process->state = KERNEL_PID_ZOMBIE;
    process->status = with_core_bit(process, status);
    status = process->status;
    forget_process_watches(records, process->identity);
    notices->lifecycle |= publish_process_event(records, process, KERNEL_PROC_EXIT, status);
    process->flags &= (uint8_t)~(KERNEL_PID_REPORT_STOP | KERNEL_PID_REPORT_CONT);
    if (process->sid == process->id && process->terminal) leader_hangup(records, process->terminal, 1, notices);
    int32_t reaper = reaper_of(records, process);
    int32_t reaper_tid = surviving_thread(records, reaper);
    int32_t groups[HANGUPS]; // the children's groups in its session, which it may have orphaned
    unsigned group_count = 0;
    FOR_EACH_PROCESS(records, child) {
        if (child->parent != process->id) continue;
        parent_died(records, notices, child, process->id, process->cred.uid);
        child->parent = reaper;
        child->parent_tid = reaper_tid == reaper ? 0 : reaper_tid;
        // The process doing the adopting has not agreed to the old parent's exit signal.
        child->exit_signal = LINUX_SIGCHLD;
        if (child->state != KERNEL_PID_ZOMBIE) {
            unsigned index = 0;
            while (index < group_count && groups[index] != child->pgid) ++index;
            if (index == group_count && group_count < HANGUPS && child->sid == process->sid)
                groups[group_count++] = child->pgid;
            continue;
        }
        // The adopting parent's SIGCHLD policy also applies to an already dead child.
        int value, code = status_code(child->status, &value);
        notice_parent(table, notices, reaper, child, code, value);
        if (reaped_at_once(records, child)) release(records, child);
    }
    // The groups this end may orphan: its own, which its parent may have been the last to
    // connect, and its children's, which it may have been.
    KernelPidRecord *parent = live_process(records, process->parent);
    if (parent && parent->sid == process->sid) check_orphaned(records, process->pgid, parent, notices);
    for (unsigned index = 0; index < group_count; ++index) check_orphaned(records, groups[index], process, notices);
    int value, code = status_code(status, &value);
    if (trace->tracer && trace->tracer_tgid != process->parent && find_process(records, trace->tracer_tgid)) {
        // Its tracer is told first; its parent once the tracer's wait has seen it (look).
        trace->exited = trace->report = 1;
        trace->status = status;
        notice_parent(table, notices, trace->tracer_tgid, process, code, value);
        return;
    }
    notice_parent(table, notices, process->parent, process, code, value);
    if (reaped_at_once(records, process)) release(records, process);
}

void kernel_ptable_exit(KernelProcessTable *table, int32_t pid, int32_t status) {
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process) end_process(table, process, status, &notices);
    unlock_and_deliver(table, &notices);
}

// The end of host process `host`: of the guest processes it ran (not yet ended by an earlier report
// of it), or, with `reaping`, of that one guest process only, which an earlier report began to end
// before its reporter was killed (kernel_ptable_reap_begin). `unfinished`: what the host process
// itself was taking in as it ended.
static int32_t host_ended(KernelProcessTable *table, int64_t host, const KernelPidReaping *reaping, int32_t status,
                          uint64_t user_ns, uint64_t system_ns, void (*release_locks)(void *, int32_t), void *context,
                          KernelPidReaping *unfinished) {
    if (unfinished) *unfinished = (KernelPidReaping){0};
    if (!host) return 0;
    struct ExitingProcess {
        int32_t pid;
        uint64_t identity;
    } exiting[KERNEL_PID_SLOTS];
    size_t count = 0;
    Notices notices = {.count = 0};
    int32_t found = 0;
    lock(table);
    // A vfork child that runs in its parent's host process has the same host process: both end.
    FOR_EACH_PROCESS(table->records, process) {
        if (process->host != host) continue;
        if (reaping ? process->id != reaping->pid || process->identity != reaping->identity ||
                          (process->state == KERNEL_PID_ZOMBIE && (process->flags & KERNEL_PID_HOST_GONE))
                    : (process->flags & KERNEL_PID_HOST_GONE) != 0)
            continue;
        if (!found) found = process->id;
        if (unfinished && !unfinished->pid && process->reaping.pid) *unfinished = process->reaping;
        process->reaping = (KernelPidReaping){0};
        process->flags |= KERNEL_PID_HOST_GONE;
        // Some hosts undercount after death. Keep the best counters observed for this process.
        if (user_ns > process->user_ns) process->user_ns = user_ns;
        if (system_ns > process->system_ns) process->system_ns = system_ns;
        if (process->state != KERNEL_PID_ZOMBIE) {
            exiting[count++] = (struct ExitingProcess){process->id, process->identity};
        } else if (process->flags & KERNEL_PID_NOTICE_PENDING) {
            // It ended itself (kernel_ptable_exit), and its host process went before the notice
            // was out: the notice goes now, and the zombie becomes waitable with it.
            int value, code = status_code(process->status, &value);
            notice_parent(table, &notices, process->parent, process, code, value);
        }
    }
    unlock(table);
    // Claim the death above, then release locks without holding the table. A broker can reap a
    // worker while its guest parent waits in another host process.
    if (release_locks)
        for (size_t i = 0; i < count; ++i) release_locks(context, exiting[i].pid);
    lock(table);
    for (size_t i = 0; i < count; ++i) {
        KernelPidRecord *process = live_process(table->records, exiting[i].pid);
        if (process && process->identity == exiting[i].identity && (process->flags & KERNEL_PID_HOST_GONE)) {
            uint32_t fatal = __atomic_load_n(&process->fatal_signal, __ATOMIC_ACQUIRE);
            end_process(table, process, fatal ? (int32_t)fatal : status, &notices);
        }
    }
    unlock_and_deliver(table, &notices);
    return found;
}

int32_t kernel_ptable_host_exited(KernelProcessTable *table, int64_t host, int32_t status, uint64_t user_ns,
                                  uint64_t system_ns, void (*release_locks)(void *, int32_t), void *context,
                                  KernelPidReaping *unfinished) {
    return host_ended(table, host, NULL, status, user_ns, system_ns, release_locks, context, unfinished);
}

int32_t kernel_ptable_reaped_exited(KernelProcessTable *table, const KernelPidReaping *reaping,
                                    void (*release_locks)(void *, int32_t), void *context,
                                    KernelPidReaping *unfinished) {
    if (unfinished) *unfinished = (KernelPidReaping){0};
    if (!reaping->pid) return 0;
    return host_ended(table, reaping->host, reaping, reaping->status, 0, 0, release_locks, context, unfinished);
}

void kernel_ptable_reap_begin(KernelProcessTable *table, int64_t reaper, int64_t child, int32_t status) {
    if (!reaper || !child) return;
    lock(table);
    KernelPidRecord *mine = NULL;
    KernelPidReaping reaping = {.host = child, .status = status};
    FOR_EACH_PROCESS(table->records, process) {
        if (process->flags & KERNEL_PID_HOST_GONE) continue;
        if (!mine && process->host == reaper) mine = process;
        if (!reaping.pid && process->host == child) reaping.pid = process->id, reaping.identity = process->identity;
    }
    if (mine) mine->reaping = reaping.pid ? reaping : (KernelPidReaping){0};
    unlock(table);
}

void kernel_ptable_reap_end(KernelProcessTable *table, int64_t reaper) {
    if (!reaper) return;
    lock(table);
    FOR_EACH_PROCESS(table->records, process)
        if (process->host == reaper) process->reaping = (KernelPidReaping){0};
    unlock(table);
}

int kernel_ptable_stop_signal(KernelProcessTable *table, int32_t pid) {
    lock(table);
    const KernelPidRecord *process = live_process(table->records, pid);
    int signal = process && process->state == KERNEL_PID_STOPPED ? (process->status >> 8) & 0xff : 0;
    unlock(table);
    return signal;
}

static void changed_job_state(KernelProcessTable *table, int32_t pid, uint64_t identity, int signal) {
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && identity && (process->identity != identity || (process->flags & KERNEL_PID_HOST_GONE)))
        process = NULL;
    if (process && signal) {
        process->state = KERNEL_PID_STOPPED;
        process->status = (signal << 8) | 0x7f;
        process->flags = (uint8_t)((process->flags & ~KERNEL_PID_REPORT_CONT) | KERNEL_PID_REPORT_STOP);
        notice_parent(table, &notices, process->parent, process, CLD_STOPPED, signal);
    } else if (process && process->state == KERNEL_PID_STOPPED) {
        process->state = KERNEL_PID_RUNNING;
        process->status = 0xffff;
        process->flags = (uint8_t)((process->flags & ~KERNEL_PID_REPORT_STOP) | KERNEL_PID_REPORT_CONT);
        notice_parent(table, &notices, process->parent, process, CLD_CONTINUED, 18); // SIGCONT
    }
    unlock_and_deliver(table, &notices);
}

void kernel_ptable_stopped(KernelProcessTable *table, int32_t pid, int signal) {
    changed_job_state(table, pid, 0, signal);
}

void kernel_ptable_observe_child_job(KernelProcessTable *table, int32_t pid, uint64_t identity, int signal) {
    if (identity) changed_job_state(table, pid, identity, signal);
}

void kernel_ptable_sigchld(KernelProcessTable *table, int32_t pid, unsigned policy) {
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process) {
        process->sigchld_policy = (uint8_t)policy;
        if (policy & (KERNEL_SIGCHLD_IGNORE | KERNEL_SIGCHLD_AUTOREAP)) process->flags |= KERNEL_PID_NOCLDWAIT;
        else process->flags &= (uint8_t)~KERNEL_PID_NOCLDWAIT;
        if (policy & KERNEL_SIGCHLD_IGNORE)
            table->records->child_signals[process - table->records->records].info.ssi_signo = 0;
    }
    unlock(table);
}

int kernel_ptable_needs_child_receiver(KernelProcessTable *table, int32_t pid) {
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *parent = live_process(records, pid);
    int needed = parent && records->child_signals[parent - records->records].info.ssi_signo;
    if (parent && !needed) {
        FOR_EACH_PROCESS(records, child) {
            if (child->parent == pid) {
                needed = 1;
                break;
            }
        }
    }
    unlock(table);
    return needed;
}

int kernel_ptable_child_receiver(KernelProcessTable *table, int32_t pid, int64_t host, int64_t receiver) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *parent = live_process(records, pid);
    int pending = 0;
    if (parent && parent->host == host) {
        parent->child_receiver = receiver;
        pending = records->child_signals[parent - records->records].info.ssi_signo != 0;
    }
    unlock(table);
    return pending;
}

int kernel_ptable_take_child_signal(KernelProcessTable *table, int32_t pid, LinuxSignalfdSiginfo *info,
                                    int32_t *thread) {
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *parent = live_process(records, pid);
    int local = parent && (!table->lock_host || parent->host == table->lock_host);
    KernelChildSignal *slot = local ? &records->child_signals[parent - records->records] : NULL;
    int found = slot && slot->info.ssi_signo;
    if (found) {
        *info = slot->info;
        if (thread) *thread = slot->thread;
        slot->info.ssi_signo = 0;
    }
    unlock(table);
    return found;
}

int kernel_ptable_flag(KernelProcessTable *table, int32_t pid, unsigned flag, int set) {
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    int was = process ? !!(process->flags & flag) : -LINUX_ESRCH;
    if (process && set >= 0)
        process->flags = (uint8_t)(set ? process->flags | flag : process->flags & ~flag);
    unlock(table);
    return was;
}

void kernel_ptable_begin_exit(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidRecord *record = live_process(table->records, pid);
    if (record) record->exiting = 1;
    unlock(table);
}

KernelPidEnding kernel_ptable_ending(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *process = live_process(records, pid);
    KernelPidEnding ending = KERNEL_PID_SETTLED;
    if (process) {
        ending = process->exiting || (process->flags & KERNEL_PID_HOST_GONE) ||
                 __atomic_load_n(&process->fatal_signal, __ATOMIC_ACQUIRE) ||
                 (process->leader_exited && surviving_thread(records, pid) == pid)
                     ? KERNEL_PID_ENDING : KERNEL_PID_LIVE;
    }
    unlock(table);
    return ending;
}

void kernel_ptable_collect(KernelProcessTable *table) {
    if (table && table->host && table->host->collect) table->host->collect(table->context);
}

void kernel_ptable_dying(KernelProcessTable *table, int32_t pid, int signal) {
    // No lock, as kernel_ptable_work: the record stays in its slot while its process lives, and
    // this may run in a host signal handler that interrupted the lock's holder.
    KernelPidRecord *records = table->records->records;
    unsigned used = used_slots(table->records);
    for (unsigned index = 0; index < used; ++index) {
        KernelPidRecord *record = &records[probe(pid, index, used)];
        if (__atomic_load_n(&record->id, __ATOMIC_RELAXED) == pid &&
            __atomic_load_n(&record->state, __ATOMIC_RELAXED) != KERNEL_PID_FREE) {
            __atomic_store_n(&record->fatal_signal, (uint32_t)signal & 0x7f, __ATOMIC_RELEASE);
            return;
        }
    }
}

void kernel_ptable_exit_usage(KernelProcessTable *table, int32_t pid, uint64_t user_ns, uint64_t system_ns) {
    lock(table);
    KernelPidRecord *record = live_process(table->records, pid);
    if (record && !(record->flags & KERNEL_PID_HOST_GONE)) {
        record->user_ns = user_ns;
        record->system_ns = system_ns;
    }
    unlock(table);
}

// ---- Questions ----------------------------------------------------------------------------------

int32_t kernel_ptable_parent(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidRecord *process = find_process(table->records, pid);
    int32_t parent = process ? process->parent : -LINUX_ESRCH;
    unlock(table);
    return parent;
}

void kernel_ptable_children_cpu(KernelProcessTable *table, int32_t pid, uint64_t *user_ns, uint64_t *system_ns) {
    lock(table);
    const KernelPidRecord *process = find_process(table->records, pid);
    *user_ns = process ? process->children_user_ns : 0;
    *system_ns = process ? process->children_system_ns : 0;
    unlock(table);
}

int kernel_ptable_get(KernelProcessTable *table, int32_t id, KernelPidRecord *out) {
    lock(table);
    KernelPidRecord *record = find(table->records, id);
    if (record) memcpy(out, record, sizeof(*out));
    unlock(table);
    return record ? 0 : -LINUX_ESRCH;
}

int kernel_ptable_darwin_pidinfo(KernelProcessTable *table, int32_t observer, int32_t pid, int include_zombie,
                                 const KernelCredentials *same_user, KernelPidRecord *out) {
    if (pid <= 0) return -LINUX_ESRCH;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidNamespace *ns = pidns_for(records, observer);
    const KernelPidRecord *record = find_process(records, pidns_resolve(records, ns, pid));
    int result = -LINUX_ESRCH;
    if (record && (include_zombie || record->state != KERNEL_PID_ZOMBIE)) {
        const KernelPidRecord *actor = live_process(records, observer);
        result = sandbox_process_target(records, actor, DARWIN_SANDBOX_PROCESS_PIDINFO,
                                        process_relation(actor, record));
        if (!result && same_user && same_user->euid != record->cred.euid &&
            !kernel_userns_capable(&records->user_namespaces, same_user, record->cred.user_namespace, KERNEL_CAP_SYS_PTRACE))
            result = -LINUX_EPERM;
        if (!result) {
            memcpy(out, record, sizeof(*out));
            out->id = pid;
            out->parent = pidns_visible(records, ns, record->parent);
            out->pgid = pidns_group(records, ns, record->pgid, 0, 0);
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_pidpath(KernelProcessTable *table, int32_t observer, int32_t pid,
                                 char *out, size_t capacity) {
    if (pid <= 0) return -LINUX_ESRCH;
    if (!capacity) return -LINUX_ENOMEM;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidNamespace *ns = pidns_for(records, observer);
    const KernelPidRecord *record = find_process(records, pidns_resolve(records, ns, pid));
    int result = -LINUX_ESRCH;
    if (record && record->state != KERNEL_PID_ZOMBIE) {
        const KernelPidRecord *actor = live_process(records, observer);
        result = sandbox_process_target(records, actor, DARWIN_SANDBOX_PROCESS_PIDINFO,
                                        process_relation(actor, record));
        if (!result) {
            const char *exe = program_of(records, record)->exe;
            size_t length = strlen(exe);
            if (!length) result = -LINUX_ENOENT;
            else if (length >= capacity) result = -LINUX_ENOMEM;
            else memcpy(out, exe, length + 1);
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_listpids(KernelProcessTable *table, int32_t observer, unsigned type, uint32_t filter,
                                  int32_t *ids, unsigned capacity) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    KernelPidTable *records = table->records;
    int count = sandbox_process_target(records, live_process(records, observer), DARWIN_SANDBOX_PROCESS_LISTPIDS, 0);
    if (count || (ids && !capacity)) {
        unlock(table);
        return count ? count : -LINUX_ENOMEM;
    }
    const KernelPidNamespace *ns = pidns_for(records, observer);
    FOR_EACH_PROCESS(records, record) {
        int32_t pid = pidns_visible(records, ns, record->id);
        if (!pid) continue;
        if (ids) {
            switch (type) {
            case KERNEL_DARWIN_PROC_ALL: break;
            case KERNEL_DARWIN_PROC_PGRP:
                if ((uint32_t)(ns ? record->ns_pgid[ns->depth - 1] : record->pgid) != filter) continue;
                break;
            case KERNEL_DARWIN_PROC_UID:
                if (record->cred.euid != filter) continue;
                break;
            case KERNEL_DARWIN_PROC_RUID:
                if (record->cred.uid != filter) continue;
                break;
            case KERNEL_DARWIN_PROC_PPID:
                if ((uint32_t)pidns_visible(records, ns, record->parent) != filter) continue;
                break;
            default:
                // There are no Darwin device numbers for controlling TTYs or kdebug-marked processes.
                continue;
            }
            ids[count] = pid;
        }
        ++count;
        if (ids && (unsigned)count == capacity) break;
    }
    unlock(table);
    return count;
}

int kernel_ptable_install_darwin_sandbox(KernelProcessTable *table, int32_t pid, const uint8_t *bytes, size_t size) {
    if (!table) return -LINUX_EOPNOTSUPP;
    KernelPidTable *records = table->records;
    if (!records->darwin_sandbox_schema) return 0;
    int permissive = 0;
    if (!bytes || size > DARWIN_SANDBOX_PROFILE_MAX) {
        if (!(records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED)) return -LINUX_E2BIG;
        permissive = 1;
    } else {
        DarwinSandboxProfile profile;
        int result = darwin_sandbox_profile_decode(bytes, size, &profile);
        if (!result) result = darwin_sandbox_check_guest_profile(&profile, records->darwin_sandbox_schema);
        if (result == -LINUX_EOPNOTSUPP && (records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED))
            permissive = 1;
        else if (result)
            return result;
    }

    lock(table);
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process && !process->exiting) {
        if (permissive) {
            if (!process->darwin_sandbox) process->darwin_sandbox_permissive = 1;
            result = 0;
        } else {
            // Replacing a live profile could remove restrictions. Stacking is not implemented.
            result = -LINUX_EPERM;
            if (!process->darwin_sandbox) {
                unsigned free_slot = KERNEL_DARWIN_SANDBOX_SLOTS, match = KERNEL_DARWIN_SANDBOX_SLOTS;
                for (unsigned i = 0; i < KERNEL_DARWIN_SANDBOX_SLOTS; ++i) {
                    const KernelDarwinSandboxPolicy *policy = &records->darwin_sandbox_policies[i];
                    if (!policy->references) {
                        if (free_slot == KERNEL_DARWIN_SANDBOX_SLOTS) free_slot = i;
                    } else if (policy->size == size) {
                        const uint8_t *stored = sandbox_policy_bytes(records, policy);
                        if (stored && !memcmp(stored, bytes, size)) {
                            match = i;
                            break;
                        }
                    }
                }
                unsigned slot = match == KERNEL_DARWIN_SANDBOX_SLOTS ? free_slot : match;
                result = -LINUX_ENOSPC;
                if (slot < KERNEL_DARWIN_SANDBOX_SLOTS) {
                    KernelDarwinSandboxPolicy *policy = &records->darwin_sandbox_policies[slot];
                    uint32_t offset = 0;
                    int alloc_err = policy->references ? 0 : sandbox_pool_alloc(records, size, &offset);
                    if (!alloc_err) {
                        if (!policy->references) {
                            memcpy(records->darwin_sandbox_pool + offset, bytes, size);
                            policy->offset = offset;
                            policy->size = (uint32_t)size;
                        }
                        ++policy->references;
                        process->darwin_sandbox = (uint16_t)(slot + 1);
                        result = 0;
                    } else {
                        result = alloc_err;
                    }
                }
            }
        }
    }
    unlock(table);
    return result;
}

void kernel_ptable_set_darwin_platform(KernelProcessTable *table, int32_t pid, int verified) {
    if (!table) return;
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && !process->exiting) process->darwin_platform_binary = !!verified;
    unlock(table);
}

int kernel_ptable_darwin_signature(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t version,
                                  uint32_t *status, KernelDarwinEntitlements *entitlements,
                                  enum KernelDarwinSignatureQuery query) {
    enum {
        CS_VALID = 1, CS_ADHOC = 2, CS_DYLD_PLATFORM = 0x200, CS_ENTITLEMENTS_VALIDATED = 0x4000,
        CS_PLATFORM_BINARY = 0x04000000, CS_SIGNED = 0x20000000,
    };
    if (!table) return -LINUX_ENOSYS;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pidns_resolve(records, pidns_for(records, observer), pid));
    int result = -LINUX_ESRCH;
    if (process && !process->exiting && (!version || version == kernel_darwin_process_version(process))) {
        const KernelDarwinEntitlements *source = &records->darwin_entitlements[process - records->records];
        if (status) {
            *status = process->darwin_platform_binary
                          ? CS_VALID | CS_DYLD_PLATFORM | CS_SIGNED | CS_PLATFORM_BINARY
                          : (source->identity_verified
                                 ? (CS_VALID | CS_SIGNED | (source->team_id[0] ? 0u : CS_ADHOC))
                                 : 0);
            if (process->darwin_platform_binary &&
                ((source->size && source->size <= sizeof(source->bytes)) ||
                 (source->xml_size && source->xml_size <= sizeof(source->xml_bytes))))
                *status |= CS_ENTITLEMENTS_VALIDATED;
            result = 0;
        } else if (!process->darwin_platform_binary &&
                   (query != KERNEL_DARWIN_SIGNING_METADATA || !source->identity_verified)) {
            result = -LINUX_EINVAL;
        } else if (query == KERNEL_DARWIN_SIGNING_BLOBS && source->size > sizeof(source->bytes)) {
            result = -LINUX_EOVERFLOW;
        } else {
            // Executable identity alone conveys neither platform status nor entitlements.
            entitlements->size = query == KERNEL_DARWIN_SIGNING_BLOBS ? source->size : 0;
            entitlements->xml_size = query == KERNEL_DARWIN_SIGNING_BLOBS && source->xml_size <= sizeof(source->xml_bytes)
                                         ? source->xml_size : 0;
            entitlements->has_cdhash = source->has_cdhash;
            memcpy(entitlements->cdhash, source->cdhash, sizeof(entitlements->cdhash));
            memcpy(entitlements->identity, source->identity, sizeof(entitlements->identity));
            memcpy(entitlements->team_id, source->team_id, sizeof(entitlements->team_id));
            if (entitlements->size) memcpy(entitlements->bytes, source->bytes, entitlements->size);
            if (entitlements->xml_size) memcpy(entitlements->xml_bytes, source->xml_bytes, entitlements->xml_size);
            result = 0;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_register_darwin_container(KernelProcessTable *table, int32_t pid, uint32_t owner, const char *path) {
    if (!table || !(table->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) ||
        table->records->darwin_sandbox_schema != DARWIN_SANDBOX_MACOS_25A362) return -LINUX_EOPNOTSUPP;
    KernelDarwinContainer entry = {.owner = owner};
    if (strlen(path) >= sizeof(entry.path) ||
        !darwin_sandbox_container_id(path, entry.identity, sizeof(entry.identity))) return -LINUX_EINVAL;
    strcpy(entry.path, path);
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_EPERM;
    if (process && !process->exiting && process->darwin_platform_binary &&
        (process->cred.euid == owner || process->cred.euid == 0)) {
        uint32_t count = atomic_load_explicit(&records->darwin_container_count, memory_order_relaxed);
        for (uint32_t i = 0; i < count; ++i) {
            const KernelDarwinContainer *old = &records->darwin_containers[i];
            if (!darwin_sandbox_path_contains(old->path, path)) continue;
            result = old->owner == owner && !strcmp(old->identity, entry.identity) ? 0 : -LINUX_EPERM;
            goto done;
        }
        result = -LINUX_ENOSPC;
        if (count < KERNEL_DARWIN_CONTAINERS) {
            records->darwin_containers[count] = entry;
            atomic_store_explicit(&records->darwin_container_count, count + 1, memory_order_release);
            result = 0;
        }
    }
done:
    unlock(table);
    return result;
}

static int file_extension_allows_op(const KernelPidTable *records, const KernelPidRecord *process,
                                    unsigned operation, const char *path);

static int container_allowed(const KernelPidTable *records, const KernelPidRecord *process,
                             const KernelDarwinContainer *entry, uint32_t uid) {
    if (!process || process->exiting || !process->darwin_platform_binary) return 0;
    const KernelDarwinEntitlements *ent = &records->darwin_entitlements[process - records->records];
    const char *identity = ent->identity;
    if ((process->cred.euid == entry->owner || process->cred.euid == 0) &&
        (!strcmp(identity, "com.apple.containermanagerd") ||
         !strcmp(identity, "com.apple.containermanagerd_system") ||
         darwin_der_entitlement_enabled(ent->bytes, ent->size, "com.apple.private.security.storage.containers") ||
         darwin_der_entitlement_enabled(ent->bytes, ent->size, "com.apple.private.security.appcontainer-authority")))
        return 1;
    if (uid != entry->owner || process->cred.euid != entry->owner) return 0;
    if (!strcmp(identity, "com.apple.secinitd")) return 1;
    if (process->darwin_container_handle &&
        process->darwin_container_slot == 1 + (entry - records->darwin_containers))
        return 1;
    return file_extension_allows_op(records, process, DARWIN_SANDBOX_FILE_READ_DATA, entry->path);
}

static const KernelDarwinContainer *container_for_path(const KernelPidTable *records, const char *path) {
    uint32_t count = atomic_load_explicit(&records->darwin_container_count, memory_order_acquire);
    if (!count || (!darwin_sandbox_path_contains("/Users", path) &&
                   !darwin_sandbox_path_contains("/private/var", path))) return NULL;
    for (uint32_t i = 0; i < count; ++i)
        if (darwin_sandbox_path_contains(records->darwin_containers[i].path, path)) return &records->darwin_containers[i];
    return NULL;
}

int kernel_ptable_darwin_container_registered(KernelProcessTable *table, const char *path) {
    if (!table || !path || !path[0]) return 0;
    return container_for_path(table->records, path) != NULL;
}

static void clear_darwin_container(KernelPidRecord *process) {
    process->darwin_container_slot = 0;
    process->darwin_container_handle = 0;
    memset(process->darwin_container_token, 0, sizeof(process->darwin_container_token));
}

int kernel_ptable_issue_darwin_container(KernelProcessTable *table, int32_t issuer, int32_t pid, uint32_t version,
                                         const char *path, const char token[KERNEL_DARWIN_CONTAINER_TOKEN]) {
    if (!table || !version || !token[0]) return -LINUX_EINVAL;
    KernelPidTable *records = table->records;
    const KernelDarwinContainer *entry = container_for_path(records, path);
    if (!entry || strcmp(entry->path, path)) return -LINUX_EPERM;
    lock(table);
    const KernelPidRecord *source = live_process(records, issuer);
    KernelPidRecord *target = live_process(records, pidns_resolve(records, pidns_for(records, issuer), pid));
    int result = -LINUX_ESRCH;
    if (target && !target->exiting && kernel_darwin_process_version(target) == version) {
        result = -LINUX_EPERM;
        const KernelDarwinEntitlements *src_ent =
            source ? &records->darwin_entitlements[source - records->records] : NULL;
        int issuer_ok = src_ent &&
            (!strcmp(src_ent->identity, "com.apple.secinitd") ||
             !strcmp(src_ent->identity, "com.apple.containermanagerd") ||
             !strcmp(src_ent->identity, "com.apple.containermanagerd_system") ||
             darwin_der_entitlement_enabled(src_ent->bytes, src_ent->size, "com.apple.private.security.appcontainer-authority"));
        if (source && !source->exiting && source->darwin_platform_binary && issuer_ok &&
            (source->cred.euid == entry->owner || source->cred.euid == 0) &&
            target->darwin_platform_binary && target->cred.euid == entry->owner &&
            !strcmp(records->darwin_entitlements[target - records->records].identity, entry->identity)) {
            result = -LINUX_EBUSY;
            if (!target->darwin_container_handle) {
                target->darwin_container_slot = 1 + (entry - records->darwin_containers);
                memcpy(target->darwin_container_token, token, sizeof(target->darwin_container_token));
                result = 0;
            }
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_consume_darwin_container(KernelProcessTable *table, int32_t pid,
                                           const char token[KERNEL_DARWIN_CONTAINER_TOKEN], uint64_t handle) {
    if (!table || !handle || !token[0]) return -LINUX_EINVAL;
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *target = live_process(records, pid);
    int result = -LINUX_EPERM;
    if (target && !target->exiting && target->darwin_platform_binary && target->darwin_container_slot &&
        !memcmp(target->darwin_container_token, token, sizeof(target->darwin_container_token))) {
        const KernelDarwinContainer *entry = &records->darwin_containers[target->darwin_container_slot - 1];
        if (target->cred.euid == entry->owner) {
            memset(target->darwin_container_token, 0, sizeof(target->darwin_container_token));
            target->darwin_container_handle = handle;
            result = 0;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_release_darwin_container(KernelProcessTable *table, int32_t pid, uint64_t handle) {
    if (!table || !handle) return -LINUX_EINVAL;
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    int result = -LINUX_EINVAL;
    if (process && !process->exiting && process->darwin_container_handle == handle) {
        clear_darwin_container(process);
        result = 0;
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_container_access(KernelProcessTable *table, int32_t pid, uint32_t uid, const char *path) {
    if (!table) return 0;
    const KernelDarwinContainer *entry = container_for_path(table->records, path);
    if (!entry) return 0;
    lock(table);
    int allowed = container_allowed(table->records, live_process(table->records, pid), entry, uid);
    unlock(table);
    return allowed ? 0 : -LINUX_EPERM;
}

static int file_extension_allows_op(const KernelPidTable *records, const KernelPidRecord *process,
                                    unsigned operation, const char *path) {
    if (!records || !process || !path || !path[0]) return 0;
    int needs_write = (operation == DARWIN_SANDBOX_FILE_WRITE || operation == DARWIN_SANDBOX_FILE_WRITE_DATA ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_CREATE || operation == DARWIN_SANDBOX_FILE_WRITE_UNLINK ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_MODE || operation == DARWIN_SANDBOX_FILE_WRITE_OWNER ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_TIMES || operation == DARWIN_SANDBOX_FILE_WRITE_FLAGS ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_XATTR || operation == DARWIN_SANDBOX_FILE_WRITE_ACL ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_FINDERINFO || operation == DARWIN_SANDBOX_FILE_LINK);
    int is_read = (operation == DARWIN_SANDBOX_FILE_READ || operation == DARWIN_SANDBOX_FILE_READ_DATA ||
                   operation == DARWIN_SANDBOX_FILE_READ_METADATA || operation == DARWIN_SANDBOX_FILE_READ_XATTR ||
                   operation == DARWIN_SANDBOX_FILE_TEST_EXISTENCE || operation == DARWIN_SANDBOX_FILE_MAP_EXECUTABLE);
    if (!needs_write && !is_read) return 0;
    uint32_t ver = kernel_darwin_process_version(process);
    for (unsigned i = 0; i < KERNEL_DARWIN_FILE_EXTENSIONS; ++i) {
        const KernelDarwinFileExtension *ext = &records->darwin_file_extensions[i];
        if (!ext->handle || ext->owner_pid != process->id || ext->owner_version != ver) continue;
        if (needs_write && !ext->writable) continue;
        if (darwin_sandbox_path_contains(ext->path, path)) return 1;
    }
    return 0;
}

int kernel_ptable_issue_darwin_extension(KernelProcessTable *table, int32_t issuer, int32_t pid, uint32_t version,
                                         const char *path, int writable,
                                         const char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN]) {
    if (!table || !path || !path[0] || !token[0]) return -LINUX_EINVAL;
    size_t len = strlen(path);
    if (len >= KERNEL_DARWIN_MEMPATH_BYTES) return -LINUX_ENAMETOOLONG;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *source = live_process(records, issuer);
    int result = -LINUX_ESRCH;
    if (source && !source->exiting) {
        int32_t target_pid = 0;
        uint32_t target_ver = 0;
        if (pid) {
            const KernelPidRecord *target = live_process(records, pidns_resolve(records, pidns_for(records, issuer), pid));
            if (!target || target->exiting || (version && kernel_darwin_process_version(target) != version)) {
                unlock(table);
                return -LINUX_ESRCH;
            }
            target_pid = target->id;
            target_ver = kernel_darwin_process_version(target);
        }
        unsigned slot = records->darwin_file_extension_next % KERNEL_DARWIN_FILE_EXTENSIONS;
        for (unsigned i = 0; i < KERNEL_DARWIN_FILE_EXTENSIONS; ++i) {
            unsigned idx = (slot + i) % KERNEL_DARWIN_FILE_EXTENSIONS;
            if (!records->darwin_file_extensions[idx].token[0] && !records->darwin_file_extensions[idx].handle) {
                slot = idx;
                break;
            }
        }
        records->darwin_file_extension_next = (slot + 1) % KERNEL_DARWIN_FILE_EXTENSIONS;
        KernelDarwinFileExtension *ext = &records->darwin_file_extensions[slot];
        memset(ext, 0, sizeof(*ext));
        ext->issuer_pid = source->id;
        ext->target_pid = target_pid;
        ext->target_version = target_ver;
        ext->writable = writable ? 1u : 0u;
        memcpy(ext->token, token, sizeof(ext->token));
        memcpy(ext->path, path, len + 1);
        result = 0;
    }
    unlock(table);
    return result;
}

int kernel_ptable_consume_darwin_extension(KernelProcessTable *table, int32_t pid,
                                           const char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN], uint64_t handle) {
    if (!table || !handle || !token[0]) return -LINUX_EINVAL;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_EPERM;
    if (process && !process->exiting) {
        uint32_t ver = kernel_darwin_process_version(process);
        for (unsigned i = 0; i < KERNEL_DARWIN_FILE_EXTENSIONS; ++i) {
            KernelDarwinFileExtension *ext = &records->darwin_file_extensions[i];
            if (!ext->token[0] || memcmp(ext->token, token, sizeof(ext->token))) continue;
            if (ext->target_pid && (ext->target_pid != process->id ||
                                    (ext->target_version && ext->target_version != ver)))
                continue;
            // XNU sandbox extension tokens are reusable across multiple consume calls;
            // keep the template token intact and allocate a consumer slot if already active.
            KernelDarwinFileExtension *target = ext;
            if (ext->handle) {
                unsigned slot = records->darwin_file_extension_next % KERNEL_DARWIN_FILE_EXTENSIONS;
                for (unsigned j = 0; j < KERNEL_DARWIN_FILE_EXTENSIONS; ++j) {
                    unsigned idx = (slot + j) % KERNEL_DARWIN_FILE_EXTENSIONS;
                    if (!records->darwin_file_extensions[idx].token[0] &&
                        !records->darwin_file_extensions[idx].handle) {
                        slot = idx;
                        break;
                    }
                }
                records->darwin_file_extension_next = (slot + 1) % KERNEL_DARWIN_FILE_EXTENSIONS;
                target = &records->darwin_file_extensions[slot];
                if (target != ext) {
                    *target = *ext;
                    memset(target->token, 0, sizeof(target->token));
                }
            }
            target->owner_pid = process->id;
            target->owner_version = ver;
            target->handle = handle;
            result = 0;
            break;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_release_darwin_extension(KernelProcessTable *table, int32_t pid, uint64_t handle) {
    if (!table || !handle) return -LINUX_EINVAL;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_EINVAL;
    if (process && !process->exiting) {
        uint32_t ver = kernel_darwin_process_version(process);
        for (unsigned i = 0; i < KERNEL_DARWIN_FILE_EXTENSIONS; ++i) {
            KernelDarwinFileExtension *ext = &records->darwin_file_extensions[i];
            if (ext->handle == handle && ext->owner_pid == process->id && ext->owner_version == ver) {
                if (ext->token[0]) {
                    ext->owner_pid = 0;
                    ext->owner_version = 0;
                    ext->handle = 0;
                } else {
                    memset(ext, 0, sizeof(*ext));
                }
                result = 0;
                break;
            }
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_check_darwin_sandbox(KernelProcessTable *table, int32_t observer, int32_t pid, int32_t version,
                                     unsigned operation, unsigned filter, const char *argument, const char *mount_path) {
    if (!table) return -LINUX_ENOSYS;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pidns_resolve(records, pidns_for(records, observer), pid));
    int result = -LINUX_ESRCH;
    if (process && !process->exiting && (version < 0 || (uint32_t)version == kernel_darwin_process_version(process))) {
        size_t slot = (size_t)(process - records->records);
        const KernelDarwinContainer *entry = mount_path && argument ? container_for_path(records, argument) : NULL;
        assert(records); // a table always has its records
        if (entry && !container_allowed(records, process, entry, process->cred.euid)) {
            unlock(table);
            return 1;
        }
        // Apple's com.apple.opendirectoryd-deny-default.sb omits com.apple.bsd.dirhelper because
        // dirhelper calls getpwuid(0) back into opendirectoryd; denying the lookup avoids that deadlock.
        if (operation == DARWIN_SANDBOX_MACH_LOOKUP && argument && !strcmp(argument, "com.apple.bsd.dirhelper") &&
            (!strcmp(records->darwin_entitlements[slot].identity, "com.apple.opendirectoryd") ||
             !strcmp(records->programs[slot].exe, "/usr/libexec/opendirectoryd"))) {
            result = 1;
        } else if (!process->darwin_sandbox && process->darwin_sandbox_permissive && (!operation || mount_path)) {
            // An unsupported profile is still present. Its path restrictions are unknown.
            result = operation ? -LINUX_ENOSYS : 1;
        } else {
            const KernelDarwinSandboxPolicy *policy = process->darwin_sandbox
                ? &records->darwin_sandbox_policies[process->darwin_sandbox - 1] : NULL;
            result = darwin_sandbox_query_decision(policy ? sandbox_policy_bytes(records, policy) : NULL,
                policy ? policy->size : 0,
                process->darwin_platform_binary ? DARWIN_SANDBOX_PLATFORM : DARWIN_SANDBOX_PLATFORM_UNKNOWN,
                operation, filter, argument, mount_path);
            if (result > 0 && filter == DARWIN_SANDBOX_PATH && argument &&
                file_extension_allows_op(records, process, operation, argument))
                result = 0;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_capture_darwin_sandbox(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t version,
                                        uint8_t *out, size_t capacity, size_t *out_size, int *platform) {
    if (!table || !out_size) return -LINUX_ENOSYS;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *process = live_process(records, pidns_resolve(records, pidns_for(records, observer), pid));
    int result = -LINUX_ESRCH;
    if (process && !process->exiting && version && version == kernel_darwin_process_version(process)) {
        *platform = process->darwin_platform_binary;
        *out_size = 0;
        result = 0;
        if (process->darwin_sandbox) {
            const KernelDarwinSandboxPolicy *policy = &records->darwin_sandbox_policies[process->darwin_sandbox - 1];
            const uint8_t *stored = sandbox_policy_bytes(records, policy);
            *out_size = policy->size;
            if (out) {
                if (capacity < policy->size) result = -LINUX_ERANGE;
                else if (stored) memcpy(out, stored, policy->size);
            }
        }
    }
    unlock(table);
    return result;
}

static int process_sandbox_access_context(KernelProcessTable *table, int32_t pid, unsigned operation,
                                          unsigned filter, const char *argument, uint32_t selector,
                                          const DarwinSandboxIOClient *client, uint16_t *release_policy,
                                          const DarwinSandboxFile *file, const char *subject_path) {
    if (!table || table->records->darwin_sandbox_schema != DARWIN_SANDBOX_MACOS_25A362) return 0;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process && !process->exiting) {
        result = 0;
        if (process->darwin_sandbox) {
            const KernelDarwinSandboxPolicy *policy = &records->darwin_sandbox_policies[process->darwin_sandbox - 1];
            DarwinSandboxProfile profile;
            result = darwin_sandbox_profile_decode(sandbox_policy_bytes(records, policy), policy->size, &profile);
            if (!result) {
                if (client)
                    result = darwin_sandbox_iokit_open_decision(
                        &profile, client,
                        process->darwin_platform_binary ? DARWIN_SANDBOX_PLATFORM : DARWIN_SANDBOX_NONPLATFORM);
                else if (operation == DARWIN_SANDBOX_NETWORK_BIND || operation == DARWIN_SANDBOX_NETWORK_INBOUND ||
                         operation == DARWIN_SANDBOX_NETWORK_OUTBOUND)
                    result = darwin_sandbox_socket_decision(&profile, operation, argument, selector);
                else if (release_policy)
                    result = darwin_sandbox_exec_decision(&profile, operation, file, subject_path);
                else if (filter == DARWIN_SANDBOX_PATH)
                    result = darwin_sandbox_file_decision(&profile, operation, file);
                else if (filter == DARWIN_SANDBOX_FSCTL_COMMAND)
                    result = darwin_sandbox_fsctl_decision(&profile, selector);
                else
                    result = darwin_sandbox_name_decision(&profile, operation, filter, argument);
            }
            if (result < 0) result = 1;
            if (result == DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE && release_policy) {
                *release_policy = process->darwin_sandbox;
                result = 0;
            }
        }
    }
    unlock(table);
    return result;
}

static int process_sandbox_access(KernelProcessTable *table, int32_t pid, unsigned operation,
                                  unsigned filter, const char *argument, uint32_t selector,
                                  const DarwinSandboxIOClient *client, uint16_t *release_policy) {
    return process_sandbox_access_context(table, pid, operation, filter, argument, selector,
                                          client, release_policy, NULL, NULL);
}

int kernel_ptable_prepare_darwin_exec(KernelProcessTable *table, int32_t pid, int interpreter,
                                     const DarwinSandboxFile *file, const char *subject_path, uint16_t *release_policy) {
    unsigned operation = interpreter ? DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER : DARWIN_SANDBOX_PROCESS_EXEC;
    *release_policy = 0;
    return process_sandbox_access_context(table, pid, operation, DARWIN_SANDBOX_PATH, NULL, 0, NULL,
                                          release_policy, file, subject_path);
}

void kernel_ptable_finish_darwin_exec(KernelProcessTable *table, int32_t pid, uint16_t release_policy,
                                     const void *entitlements, uint32_t size,
                                     const void *xml_entitlements, uint32_t xml_size,
                                     const uint8_t *cdhash, const char *identity, const char *team_id,
                                     int identity_verified, uint32_t build_platform) {
    if (!table) return;
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && !process->exiting) {
        if (process->darwin_sandbox == release_policy) drop_darwin_sandbox(table->records, process);
        clear_darwin_container(process);
        process->darwin_platform_binary = 0;
        process->darwin_build_platform = build_platform;
        process->darwin_task_policy = (KernelDarwinTaskPolicy){0};
        process->darwin_audit_version = kernel_darwin_pid_version(++table->records->last_identity);
        KernelDarwinEntitlements *record = &table->records->darwin_entitlements[process - table->records->records];
        memset(record, 0, sizeof(*record));
        record->size = size;
        record->xml_size = xml_size;
        record->has_cdhash = cdhash != NULL;
        if (cdhash) memcpy(record->cdhash, cdhash, sizeof(record->cdhash));
        if (identity && identity[0]) {
            size_t len = strlen(identity);
            record->identity_verified = identity_verified && cdhash && len < sizeof(record->identity);
            if (len >= sizeof(record->identity)) len = sizeof(record->identity) - 1;
            memcpy(record->identity, identity, len);
        }
        if (team_id && team_id[0]) {
            size_t len = strlen(team_id);
            if (len >= sizeof(record->team_id)) len = sizeof(record->team_id) - 1;
            memcpy(record->team_id, team_id, len);
        }
        if (size && size <= sizeof(record->bytes)) memcpy(record->bytes, entitlements, size);
        if (xml_size && xml_size <= sizeof(record->xml_bytes)) memcpy(record->xml_bytes, xml_entitlements, xml_size);
    }
    unlock(table);
}

int kernel_ptable_darwin_sandbox_signal(KernelProcessTable *table, int32_t caller, const KernelSignalTarget *target) {
    if (!table || table->records->darwin_sandbox_schema != DARWIN_SANDBOX_MACOS_25A362 || target->tgid == caller)
        return 0;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *sender = live_process(records, caller);
    const KernelPidRecord *recipient = find(records, target->id);
    int result = 0;
    if (!sender || !recipient || recipient->identity != target->identity) {
        result = -LINUX_ESRCH;
    } else if (sender->darwin_sandbox) {
        const KernelPidRecord *process = find_process(records, target->tgid);
        unsigned relation = process_relation(sender, process);
        result = sandbox_process_target(records, sender, DARWIN_SANDBOX_SIGNAL, relation);
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_sandbox_file(KernelProcessTable *table, int32_t pid, enum KernelDarwinSandboxPathOp op,
                                     const DarwinSandboxFile *file) {
    static const unsigned operations[] = {
        [KERNEL_DARWIN_SANDBOX_FLAGS] = DARWIN_SANDBOX_FILE_WRITE_FLAGS,
        [KERNEL_DARWIN_SANDBOX_UNLINK] = DARWIN_SANDBOX_FILE_WRITE_UNLINK,
        [KERNEL_DARWIN_SANDBOX_CREATE] = DARWIN_SANDBOX_FILE_WRITE_CREATE,
        [KERNEL_DARWIN_SANDBOX_READ_DATA] = DARWIN_SANDBOX_FILE_READ_DATA,
        [KERNEL_DARWIN_SANDBOX_WRITE_DATA] = DARWIN_SANDBOX_FILE_WRITE_DATA,
        [KERNEL_DARWIN_SANDBOX_WRITE_MODE] = DARWIN_SANDBOX_FILE_WRITE_MODE,
        [KERNEL_DARWIN_SANDBOX_WRITE_OWNER] = DARWIN_SANDBOX_FILE_WRITE_OWNER,
        [KERNEL_DARWIN_SANDBOX_MAP_EXECUTABLE] = DARWIN_SANDBOX_FILE_MAP_EXECUTABLE,
        [KERNEL_DARWIN_SANDBOX_WRITE_TIMES] = DARWIN_SANDBOX_FILE_WRITE_TIMES,
        [KERNEL_DARWIN_SANDBOX_IOCTL] = DARWIN_SANDBOX_FILE_IOCTL,
        [KERNEL_DARWIN_SANDBOX_EXEC] = DARWIN_SANDBOX_PROCESS_EXEC,
        [KERNEL_DARWIN_SANDBOX_EXEC_INTERPRETER] = DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER,
        [KERNEL_DARWIN_SANDBOX_READ_XATTR] = DARWIN_SANDBOX_FILE_READ_XATTR,
        [KERNEL_DARWIN_SANDBOX_WRITE_XATTR] = DARWIN_SANDBOX_FILE_WRITE_XATTR,
        [KERNEL_DARWIN_SANDBOX_WRITE_ACL] = DARWIN_SANDBOX_FILE_WRITE_ACL,
        [KERNEL_DARWIN_SANDBOX_MOUNT] = DARWIN_SANDBOX_FILE_MOUNT,
        [KERNEL_DARWIN_SANDBOX_UNMOUNT] = DARWIN_SANDBOX_FILE_UNMOUNT,
        [KERNEL_DARWIN_SANDBOX_CHROOT] = DARWIN_SANDBOX_FILE_CHROOT,
    };
    if ((unsigned)op >= sizeof(operations) / sizeof(operations[0])) return -LINUX_EINVAL;
    // Do not let rename or unlink detach a protected subtree from its registered name.
    if (op == KERNEL_DARWIN_SANDBOX_UNLINK && table) {
        const KernelPidTable *records = table->records;
        uint32_t count = atomic_load_explicit(&records->darwin_container_count, memory_order_acquire);
        if (count && (!file || !file->path)) return 1;
        for (uint32_t i = 0; i < count; ++i)
            if (darwin_sandbox_path_contains(file->path, records->darwin_containers[i].path)) return 1;
    }
    int access = process_sandbox_access_context(table, pid, operations[op], DARWIN_SANDBOX_PATH, NULL, 0,
                                                NULL, NULL, file, NULL);
    if (access > 0 && table && file && file->path) {
        lock(table);
        const KernelPidRecord *process = live_process(table->records, pid);
        if (file_extension_allows_op(table->records, process, operations[op], file->path)) access = 0;
        unlock(table);
    }
    return access;
}

int kernel_ptable_darwin_sandbox_path(KernelProcessTable *table, int32_t pid, enum KernelDarwinSandboxPathOp op,
                                     const char *path, const char *mount_path) {
    const DarwinSandboxFile file = {.path = path, .mount_path = mount_path};
    return kernel_ptable_darwin_sandbox_file(table, pid, op, &file);
}

int kernel_ptable_darwin_sandbox_socket(KernelProcessTable *table, int32_t pid, unsigned operation,
                                       const char *path, unsigned socket) {
    if (operation == DARWIN_SANDBOX_NETWORK_BIND || operation == DARWIN_SANDBOX_NETWORK_INBOUND ||
        operation == DARWIN_SANDBOX_NETWORK_OUTBOUND)
        return process_sandbox_access(table, pid, operation, DARWIN_SANDBOX_PATH, path, socket, NULL, NULL);
    return process_sandbox_access(table, pid, operation, DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_shm(KernelProcessTable *table, int32_t pid,
                                    enum KernelDarwinSandboxShmOp op, const char *name) {
    static const unsigned operations[] = {
        [KERNEL_DARWIN_SHM_READ] = DARWIN_SANDBOX_SHM_READ,
        [KERNEL_DARWIN_SHM_CREATE] = DARWIN_SANDBOX_SHM_CREATE,
        [KERNEL_DARWIN_SHM_WRITE] = DARWIN_SANDBOX_SHM_WRITE_DATA,
        [KERNEL_DARWIN_SHM_UNLINK] = DARWIN_SANDBOX_SHM_UNLINK,
    };
    if ((unsigned)op >= sizeof(operations) / sizeof(operations[0])) return -LINUX_EINVAL;
    return process_sandbox_access(table, pid, operations[op], DARWIN_SANDBOX_POSIX_NAME, name, 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_sysv(KernelProcessTable *table, int32_t pid, enum KernelDarwinSandboxSysVOp op) {
    static const unsigned operations[] = {
        [KERNEL_DARWIN_SYSV_MSG] = DARWIN_SANDBOX_SYSV_MSG,
        [KERNEL_DARWIN_SYSV_SEM] = DARWIN_SANDBOX_SYSV_SEM,
        [KERNEL_DARWIN_SYSV_SHM] = DARWIN_SANDBOX_SYSV_SHM,
    };
    if ((unsigned)op >= sizeof(operations) / sizeof(operations[0])) return -LINUX_EINVAL;
    return process_sandbox_access(table, pid, operations[op], DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_host_port(KernelProcessTable *table, int32_t pid) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_HOST_SPECIAL_PORT_SET,
                                  DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_codesign(KernelProcessTable *table, int32_t observer, int32_t target, int entitlements) {
    unsigned operation = entitlements ? DARWIN_SANDBOX_CS_DER_GET : DARWIN_SANDBOX_CS_STATUS_GET;
    int result = process_sandbox_access(table, observer, operation, DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
    if (result > 0) {
        lock(table);
        KernelPidTable *records = table->records;
        const KernelPidRecord *obs = live_process(records, observer);
        const KernelPidRecord *tgt = find_process(records, pidns_resolve(records, pidns_for(records, observer), target));
        unsigned rel = tgt ? process_relation(obs, tgt) : DARWIN_SANDBOX_TARGET_OTHERS;
        result = sandbox_process_target(records, obs, DARWIN_SANDBOX_PROCESS_CODESIGNATURE, rel);
        unlock(table);
    }
    return result;
}

int kernel_ptable_darwin_sandbox_setugid(KernelProcessTable *table, int32_t pid) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_SETUGID, DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_fork(KernelProcessTable *table, int32_t pid) {
    int access = process_sandbox_access(table, pid, DARWIN_SANDBOX_PROCESS_FORK,
                                        DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
    return access > 0 ? -LINUX_EPERM : access;
}

int kernel_ptable_darwin_sandbox_sysctl(KernelProcessTable *table, int32_t pid, const char *name, int write) {
    unsigned op = write ? DARWIN_SANDBOX_SYSCTL_WRITE : DARWIN_SANDBOX_SYSCTL_READ;
    return process_sandbox_access(table, pid, op, DARWIN_SANDBOX_SYSCTL_NAME, name, 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_fsctl(KernelProcessTable *table, int32_t pid, uint32_t command) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_SYSTEM_FSCTL, DARWIN_SANDBOX_FSCTL_COMMAND,
                                  NULL, command, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_camera(KernelProcessTable *table, int32_t pid) {
    int access = process_sandbox_access(table, pid, DARWIN_SANDBOX_DEVICE_CAMERA,
                                        DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
    return access > 0 ? -LINUX_EPERM : access;
}

int kernel_ptable_darwin_sandbox_info(KernelProcessTable *table, int32_t pid, const char *type) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_SYSTEM_INFO, DARWIN_SANDBOX_INFO_TYPE, type, 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_iokit_open(KernelProcessTable *table, int32_t pid,
                                          const DarwinSandboxIOClient *client) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_IO_OPEN_USER_CLIENT, 0, NULL, 0, client, NULL);
}

int kernel_ptable_darwin_sandbox_iokit_property(KernelProcessTable *table, int32_t pid, const char *key) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_IO_GET_PROPERTIES, DARWIN_SANDBOX_IOKIT_PROPERTY,
                                  key, 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_audit(KernelProcessTable *table, int32_t pid) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_SYSTEM_AUDIT, DARWIN_SANDBOX_NO_FILTER,
                                  "", 0, NULL, NULL);
}

void kernel_ptable_pidfd_made(KernelProcessTable *table, int32_t pid, uint64_t identity) {
    lock(table);
    KernelPidRecord *record = find_process(table->records, pid);
    if (record && record->identity == identity) record->pidfd = 1;
    unlock(table);
}

int kernel_ptable_reaped_status(KernelProcessTable *table, int32_t observer, uint64_t identity, int32_t *status) {
    int error = -LINUX_ESRCH;
    lock(table);
    KernelPidTable *records = table->records;
    for (unsigned i = 0; identity && error == -LINUX_ESRCH && i < KERNEL_PID_EXITS; ++i) {
        const KernelPidExit *exit = &records->exits[i];
        if (exit->identity != identity) continue;
        // Linux's pid_in_current_pidns. A namespace that has gone since counts as outside, unless
        // the observer's is the root.
        if (!pidns_contains(records, pidns_for(records, observer), exit->pid_namespace)) {
            error = -LINUX_EREMOTE;
        } else {
            *status = exit->status;
            error = 0;
        }
    }
    unlock(table);
    return error;
}

_Atomic uint64_t *kernel_ptable_resident(KernelProcessTable *table, int32_t pid) {
    _Atomic uint32_t *work = kernel_ptable_work(table, pid);
    if (!work) return NULL;
    const KernelPidRecord *p = (const KernelPidRecord *)((char *)work - offsetof(KernelPidRecord, work));
    return &table->records->resident[p - table->records->records];
}

unsigned kernel_ptable_usage(KernelProcessTable *table, uint64_t *resident) {
    unsigned tasks = 0;
    *resident = 0;
    if (!table) return 1;
    lock(table);
    for (unsigned i = 0; i < used_slots(table->records); ++i) {
        const KernelPidRecord *p = &table->records->records[i];
        if (p->state == KERNEL_PID_FREE || p->state == KERNEL_PID_ZOMBIE) continue;
        ++tasks;
        if (p->kind == KERNEL_PID_PROCESS)
            *resident += atomic_load_explicit(&table->records->resident[i], memory_order_relaxed);
    }
    unlock(table);
    return tasks;
}

int kernel_ptable_list(KernelProcessTable *table, int32_t after, int threads, int32_t *ids, int max) {
    int count = 0;
    lock(table);
    const KernelPidTable *records = table->records;
    // One pass over the live records keeps the `max` smallest ids above `after`, in ascending order.
    // Slots are mostly in the order of their ids, so an id nearly always goes at the end.
    for (unsigned slot = next_live_slot(records, 0); slot < KERNEL_PID_SLOTS; slot = next_live_slot(records, slot + 1)) {
        const KernelPidRecord *record = &records->records[slot];
        if (record->id <= after || (!threads && record->kind != KERNEL_PID_PROCESS)) continue;
        if (count >= max && (max <= 0 || record->id > ids[max - 1])) continue;
        int at = count < max ? count++ : max - 1;
        while (at > 0 && ids[at - 1] > record->id) ids[at] = ids[at - 1], --at;
        ids[at] = record->id;
    }
    unlock(table);
    return count;
}

int kernel_ptable_threads(KernelProcessTable *table, int32_t pid, int32_t *ids, int max) {
    int count = 0;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = find_process(records, pid);
    if (process && max > 0) ids[count++] = pid;
    for (unsigned index = 0; process && index < used_slots(records) && count < max; ++index) {
        const KernelPidRecord *record = &records->records[index];
        if (record->state == KERNEL_PID_FREE || record->kind != KERNEL_PID_THREAD || record->tgid != pid) continue;
        // In order of tid, after the first.
        int at = count++;
        while (at > 1 && ids[at - 1] > record->id) ids[at] = ids[at - 1], --at;
        ids[at] = record->id;
    }
    unlock(table);
    return process ? count : -LINUX_ESRCH;
}

int kernel_ptable_view(KernelProcessTable *table, int32_t id, KernelPidView *out) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *task = find(records, id);
    KernelPidRecord *process = task ? find_process(records, task->tgid) : NULL;
    if (process) {
        *out = (KernelPidView){.task = *task, .process = *process,
                               .resident = process->state == KERNEL_PID_ZOMBIE ? 0 :
                                   atomic_load(&records->resident[process - records->records]),
                               .program = *program_of(records, process),
                               .threads = 1, .foreground = -1};
        const KernelPidSleepCall *call = &records->sleep_call[task - records->records];
        out->call.number = __atomic_load_n(&call->number, __ATOMIC_RELAXED);
        for (int i = 0; i < 6; ++i) out->call.args[i] = __atomic_load_n(&call->args[i], __ATOMIC_RELAXED);
        out->call.sp = __atomic_load_n(&call->sp, __ATOMIC_RELAXED);
        out->call.pc = __atomic_load_n(&call->pc, __ATOMIC_RELAXED);
        for (unsigned index = 0; index < used_slots(records); ++index) {
            const KernelPidRecord *record = &records->records[index];
            if (record->state != KERNEL_PID_FREE && record->kind == KERNEL_PID_THREAD && record->tgid == process->id)
                ++out->threads;
        }
        const KernelPidTerminal *terminal = bound_terminal(records, process->terminal);
        if (terminal) out->foreground = terminal->foreground;
    }
    unlock(table);
    return process ? 0 : -LINUX_ESRCH;
}

int32_t kernel_ptable_pid_of_host(const KernelProcessTable *table, int64_t host) {
    if (!table || !host) return 0;
    const uint32_t bucket = (uint32_t)(((uint64_t)host * UINT64_C(0x9e3779b97f4a7c15)) >> 53) & 2047u;
    const uint32_t hint = __atomic_load_n(&table->records->host_index[bucket], __ATOMIC_RELAXED);
    if (hint > 0 && hint <= KERNEL_PID_SLOTS) {
        const KernelPidRecord *record = &table->records->records[hint - 1];
        if (__atomic_load_n(&record->kind, __ATOMIC_RELAXED) == KERNEL_PID_PROCESS &&
            __atomic_load_n(&record->state, __ATOMIC_RELAXED) != KERNEL_PID_FREE &&
            __atomic_load_n(&record->host, __ATOMIC_RELAXED) == host) {
            int32_t id = __atomic_load_n(&record->id, __ATOMIC_RELAXED);
            if (id > 0) return id;
        }
    }
    int32_t found = 0;
    uint32_t best_slot = 0;
    for (unsigned index = 0; index < used_slots(table->records); ++index) {
        const KernelPidRecord *record = &table->records->records[index];
        if (__atomic_load_n(&record->kind, __ATOMIC_RELAXED) != KERNEL_PID_PROCESS ||
            __atomic_load_n(&record->state, __ATOMIC_RELAXED) == KERNEL_PID_FREE ||
            __atomic_load_n(&record->host, __ATOMIC_RELAXED) != host)
            continue;
        int32_t id = __atomic_load_n(&record->id, __ATOMIC_RELAXED);
        // A vfork child shares its waiting parent's host process: the parent, the lower id, is
        // the host process's own.
        if (!found || id < found) {
            found = id;
            best_slot = index + 1;
        }
    }
    if (best_slot) __atomic_store_n(&table->records->host_index[bucket], best_slot, __ATOMIC_RELAXED);
    return found;
}

// ---- Robust futex lists -------------------------------------------------------------------------

int kernel_ptable_set_robust_list(KernelProcessTable *table, int32_t tid, uint64_t head) {
    lock(table);
    KernelPidRecord *record = find(table->records, tid);
    if (record) __atomic_store_n(&record->robust_list, head, __ATOMIC_RELAXED);
    unlock(table);
    return record ? 0 : -LINUX_ESRCH;
}

// Whether `record` is a thread of process `pid`, or (`pid` 0) one whose host process is `host`.
// Read without the lock.
static int robust_selected(const KernelPidRecord *record, int32_t pid, int64_t host) {
    if (__atomic_load_n(&record->state, __ATOMIC_RELAXED) == KERNEL_PID_FREE) return 0;
    return pid > 0 ? __atomic_load_n(&record->tgid, __ATOMIC_RELAXED) == pid
                   : __atomic_load_n(&record->host, __ATOMIC_RELAXED) == host;
}

void kernel_ptable_take_robust_lists(KernelProcessTable *table, int32_t pid, int64_t host,
                                     void (*each)(void *context, int32_t tid, uint64_t head), void *context) {
    if (!table || (pid <= 0 && !host)) return;
    for (unsigned index = 0; index < used_slots(table->records); ++index) {
        KernelPidRecord *record = &table->records->records[index];
        if (!robust_selected(record, pid, host)) continue;
        int32_t tid = __atomic_load_n(&record->id, __ATOMIC_RELAXED);
        uint64_t head = __atomic_exchange_n(&record->robust_list, 0, __ATOMIC_ACQ_REL);
        if (tid > 0 && head) each(context, tid, head);
    }
}

int kernel_ptable_host_has_robust_lists(const KernelProcessTable *table, int64_t host) {
    if (!table || !host) return 0;
    for (unsigned index = 0; index < used_slots(table->records); ++index) {
        const KernelPidRecord *record = &table->records->records[index];
        if (robust_selected(record, 0, host) && __atomic_load_n(&record->robust_list, __ATOMIC_ACQUIRE)) return 1;
    }
    return 0;
}

// ---- Credentials --------------------------------------------------------------------------------

int kernel_ptable_new_user_namespace(KernelProcessTable *table, int32_t pid, KernelCredentials *out) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *process = live_process(records, pid);
    int result = process ? 0 : -LINUX_ESRCH;
    for (unsigned i = 0; !result && i < used_slots(records); ++i) {
        const KernelPidRecord *thread = &records->records[i];
        if (thread->state != KERNEL_PID_FREE && thread->kind == KERNEL_PID_THREAD && thread->tgid == pid)
            result = -LINUX_EINVAL;
    }
    if (!result) {
        KernelCredentials next;
        result = kernel_userns_create(&records->user_namespaces, &process->cred, &next);
        if (!result) {
            kernel_userns_release(&records->user_namespaces, process->cred.user_namespace);
            process->cred = next;
            *out = next;
        }
    }
    unlock(table);
    return result;
}

static int userns_target(KernelProcessTable *table, const KernelPidRecord *record, const KernelCredentials *caller) {
    const KernelPidRecord *process = record ? live_process(table->records, record->tgid) : NULL;
    if (!process) return -LINUX_ENOENT;
    if (record->tgid == table->self) return 0;
    const KernelCredentials *target = &record->cred;
    if (kernel_userns_capable(&table->records->user_namespaces, caller, target->user_namespace, KERNEL_CAP_SYS_PTRACE))
        return 0;
    if (process->dumpable && caller->user_namespace == target->user_namespace &&
        caller->fsuid == target->uid && caller->fsuid == target->euid && caller->fsuid == target->suid &&
        caller->fsgid == target->gid && caller->fsgid == target->egid && caller->fsgid == target->sgid &&
        !(target->cap_permitted & ~caller->cap_effective)) return 0;
    return -LINUX_EACCES;
}

int kernel_ptable_userns_target(KernelProcessTable *table, int32_t pid, const KernelCredentials *caller,
                               KernelUserNamespaceId *id) {
    lock(table);
    const KernelPidRecord *record = find(table->records, pid);
    int error = userns_target(table, record, caller);
    if (!error) *id = record->cred.user_namespace;
    unlock(table);
    return error;
}

int kernel_ptable_pidns_target(KernelProcessTable *table, int32_t pid, const KernelCredentials *caller, uint32_t *id) {
    lock(table);
    const KernelPidRecord *record = find(table->records, pid);
    int error = userns_target(table, record, caller);
    if (!error) *id = record->pid_namespace;
    unlock(table);
    return error;
}

static int ns_file_open(KernelProcessTable *table, const KernelUserNsFile *file, uint32_t *id) {
    KernelPidNamespace *ns = pidns_find(table->records, file->pid_target);
    if (file->pid_target && !ns) return -LINUX_ENOENT;
    int error = kernel_userns_file_open(&table->records->user_namespaces, table->self, file, id);
    if (!error && ns) ++ns->references;
    return error;
}

int kernel_ptable_ns_file_relative_locked(KernelProcessTable *table, const KernelUserNsFile *file,
                                          const KernelCredentials *caller, int parent, uint32_t *id) {
    KernelPidTable *records = table->records;
    KernelUserNamespaces *store = &records->user_namespaces;
    KernelUserNsFile relative = {.kind = KERNEL_USERNS_HANDLE, .flags = KOPEN_RDONLY, .opener = *caller};
    if (file->kind == KERNEL_PIDNS_HANDLE) {
        const KernelPidNamespace *ns = pidns_find(records, file->pid_target);
        if (parent) {
            const KernelPidNamespace *scope = pidns_for(records, table->self);
            if (!ns || !pidns_contains(records, scope, ns->parent)) return -LINUX_EPERM;
            relative.kind = KERNEL_PIDNS_HANDLE;
            relative.pid_target = ns->parent;
            relative.ino = kernel_pidns_ino(ns->parent);
            return ns_file_open(table, &relative, id);
        }
        relative.target = ns ? ns->owner : 0;
    } else if (file->kind == KERNEL_MOUNTNS_HANDLE || file->kind == KERNEL_INITNS_HANDLE) {
        if (parent) return -LINUX_EINVAL;
        relative.target = 0; // these namespaces are owned by the initial user namespace
    } else {
        const KernelUserNamespace *ns = kernel_userns_find(store, file->target);
        if (!ns) return -LINUX_EPERM;
        relative.target = ns->parent;
    }
    if (!kernel_userns_ancestor(store, caller->user_namespace, relative.target)) return -LINUX_EPERM;
    relative.ino = kernel_userns_ino(relative.target);
    return ns_file_open(table, &relative, id);
}

int kernel_ptable_open_userns_file(KernelProcessTable *table, int32_t pid, const KernelUserNsFile *request,
                                  uint32_t *id) {
    lock(table);
    KernelPidRecord *record = find(table->records, pid);
    int result = -LINUX_ENOENT;
    if (record) {
        KernelUserNsFile file = *request;
        file.target = record->cred.user_namespace;
        file.uid = record->cred.euid;
        file.gid = record->cred.egid;
        result = 0;
        if (file.kind == KERNEL_USERNS_HANDLE || file.kind == KERNEL_PIDNS_HANDLE || file.kind == KERNEL_MOUNTNS_HANDLE ||
            file.kind == KERNEL_INITNS_HANDLE) {
            result = userns_target(table, record, &file.opener);
            if (file.kind == KERNEL_INITNS_HANDLE) {
                file.target = 0; // its inode the caller gave
            } else if (file.kind == KERNEL_PIDNS_HANDLE) {
                file.target = 0;
                file.pid_target = record->pid_namespace;
                file.ino = kernel_pidns_ino(file.pid_target);
            } else if (file.kind == KERNEL_MOUNTNS_HANDLE) {
                file.target = 0;
                file.ino = record->mount_ns_inode ? record->mount_ns_inode : KERNEL_MOUNTNS_INODE;
            } else file.ino = kernel_userns_ino(file.target);
            file.uid = file.gid = 0;
        }
        int writes = (file.flags & KOPEN_ACCMODE) != KOPEN_RDONLY || (file.flags & KOPEN_TRUNC);
        if (file.kind == KERNEL_USERNS_MAX_USER_NAMESPACES) {
            // The limit of the namespace the opener is in, which only CAP_SYS_RESOURCE there changes
            // (Linux's set_permissions for the user namespace's sysctls).
            file.target = file.opener.user_namespace;
            file.uid = file.gid = 0;
            if (writes && !kernel_userns_capable(&table->records->user_namespaces, &file.opener, file.target,
                                                 KERNEL_CAP_SYS_RESOURCE))
                result = -LINUX_EACCES;
        } else if (!result && writes)
            result = kernel_cred_permission(&file.opener, 0100644u, file.uid, file.gid, KERNEL_MAY_WRITE);
        if (!result && file.kind == KERNEL_USERNS_SETGROUPS && (file.flags & KOPEN_ACCMODE) != KOPEN_RDONLY &&
            !kernel_userns_capable(&table->records->user_namespaces, &file.opener, file.target, KERNEL_CAP_SYS_ADMIN))
            result = -LINUX_EACCES;
        if (!result) result = ns_file_open(table, &file, id);
    }
    unlock(table);
    return result;
}

static int put_cred(KernelProcessTable *table, int32_t id, const KernelCredentials *cred, int change) {
    lock(table);
    KernelPidRecord *record = find(table->records, id);
    int result = record ? 0 : -LINUX_ESRCH;
    if (record && record->cred.user_namespace != cred->user_namespace)
        result = kernel_userns_retain(&table->records->user_namespaces, cred->user_namespace);
    if (!result) {
        // Linux's commit_creds: a process whose identity changes, or that gains capabilities, is
        // no longer dumpable (suid_dumpable, 0).
        const KernelCredentials *old = &record->cred;
        KernelPidRecord *process = live_process(table->records, record->tgid);
        if (change && process && (old->euid != cred->euid || old->egid != cred->egid || old->fsuid != cred->fsuid ||
                        old->fsgid != cred->fsgid || old->user_namespace != cred->user_namespace ||
                        (cred->cap_permitted & ~old->cap_permitted))) {
            process->dumpable = 0;
            record->pdeath_signal = 0; // and has no parent death signal (commit_creds)
        }
        if (old->user_namespace != cred->user_namespace)
            kernel_userns_release(&table->records->user_namespaces, old->user_namespace);
        if (old->group_list != cred->group_list) {
            kernel_group_lists_retain(&table->records->group_lists, cred->group_list);
            kernel_group_lists_release(&table->records->group_lists, old->group_list);
        }
        record->cred = *cred;
    }
    unlock(table);
    return result;
}

int kernel_ptable_group_list_add(KernelProcessTable *table, const uint32_t *groups, uint32_t count, uint32_t *list) {
    lock(table);
    int result = kernel_group_lists_add(&table->records->group_lists, groups, count, list);
    unlock(table);
    return result;
}

void kernel_ptable_group_list_release(KernelProcessTable *table, uint32_t list) {
    if (!list) return;
    lock(table);
    kernel_group_lists_release(&table->records->group_lists, list);
    unlock(table);
}

int64_t kernel_ptable_cred_groups(KernelProcessTable *table, int32_t id, uint32_t *out, uint32_t capacity) {
    lock(table);
    const KernelPidRecord *record = find(table->records, id);
    int64_t result = -LINUX_ESRCH;
    if (record) {
        const KernelCredentials *cred = &record->cred;
        const uint32_t *groups = cred->group_list
                                     ? kernel_group_lists_get(&table->records->group_lists, cred->group_list, cred->ngroups)
                                     : cred->groups;
        uint32_t count = groups && (cred->group_list || cred->ngroups <= KERNEL_CRED_GROUPS_INLINE) ? cred->ngroups : 0;
        if (count) memcpy(out, groups, (size_t)(count < capacity ? count : capacity) * sizeof(*out));
        result = count;
    }
    unlock(table);
    return result;
}

int kernel_ptable_set_cred(KernelProcessTable *table, int32_t id, const KernelCredentials *cred) {
    return put_cred(table, id, cred, 1);
}

int kernel_ptable_establish_cred(KernelProcessTable *table, int32_t id, const KernelCredentials *cred) {
    return put_cred(table, id, cred, 0);
}

void kernel_ptable_set_identity(KernelProcessTable *table, const KernelIdentity *identity) {
    KernelPidTable *records = table->records;
    lock(table);
    records->standard_uid = identity->uid;
    records->standard_gid = identity->gid;
    if (identity->allow_setuid) records->flags |= KERNEL_PID_TABLE_SETUID;
    else records->flags &= ~(uint32_t)KERNEL_PID_TABLE_SETUID;
    unlock(table);
}

void kernel_ptable_identity(const KernelProcessTable *table, KernelIdentity *out) {
    const KernelPidTable *records = table->records;
    *out = (KernelIdentity){.uid = records->standard_uid, .gid = records->standard_gid,
                            .allow_setuid = (records->flags & KERNEL_PID_TABLE_SETUID) != 0};
}

// ---- Signals ------------------------------------------------------------------------------------

static KernelSignalTarget target_of(KernelPidTable *records, const KernelPidRecord *record) {
    const KernelPidRecord *process = record->kind == KERNEL_PID_THREAD ? find_process(records, record->tgid) : record;
    return (KernelSignalTarget){.id = record->id, .host = record->host, .host_thread = record->host_thread,
                                .identity = record->identity, .group_identity = process ? process->group_identity : 0,
                                .zombie = record->state == KERNEL_PID_ZOMBIE ||
                                          (record->flags & KERNEL_PID_HOST_GONE) || (process && process->exiting),
                                .uid = record->cred.uid, .suid = record->cred.suid,
                                .sid = process ? process->sid : 0, .tgid = process ? process->id : record->id};
}

static int group_targets(KernelPidTable *records, int32_t group, KernelSignalTarget *out, int max) {
    int count = 0;
    FOR_EACH_PROCESS(records, record) {
        if (count == max) break;
        if (record->pgid == group) out[count++] = target_of(records, record);
    }
    return count;
}

int kernel_ptable_group_targets(KernelProcessTable *table, int32_t group, KernelSignalTarget *out, int max) {
    lock(table);
    int count = group_targets(table->records, group, out, max);
    unlock(table);
    return count;
}

int kernel_ptable_kill_targets(KernelProcessTable *table, int32_t caller_id, int32_t pid, KernelSignalTarget *out,
                               int max) {
    if (pid == INT32_MIN) return -LINUX_ESRCH;
    KernelPidTable *records = table->records;
    int count = 0;
    lock(table);
    const KernelPidNamespace *ns = pidns_for(records, caller_id);
    if (pid > 0) {
        // A thread's id names its process, as Linux's kill does.
        KernelPidRecord *record = find(records, pidns_resolve(records, ns, pid));
        if (record && record->kind == KERNEL_PID_THREAD) record = find_process(records, record->tgid);
        if (record && max > 0) out[count++] = target_of(records, record);
    } else {
        KernelPidRecord *caller = find_process(records, caller_id);
        int32_t group = pid == 0 && caller ? caller->pgid : pid < -1 ? pidns_group(records, ns, -pid, 0, 1) : 0;
        FOR_EACH_PROCESS(records, record) {
            if (count == max) break;
            if (!pidns_contains(records, ns, record->pid_namespace)) continue;
            if (pid == -1 ? pidns_visible(records, ns, record->id) == 1 || record->id == caller_id ||
                             record->state == KERNEL_PID_ZOMBIE
                          : record->pgid != group)
                continue;
            out[count++] = target_of(records, record);
        }
    }
    unlock(table);
    return count ? count : -LINUX_ESRCH;
}

int kernel_ptable_reboot(KernelProcessTable *table, int32_t caller, int signal, KernelSignalTarget *init) {
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *self = find_process(records, caller);
    KernelPidNamespace *ns = self ? pidns_find(records, self->pid_namespace) : NULL;
    KernelPidRecord *record = find_process(records, ns ? ns->init : 1);
    int error = -LINUX_ESRCH;
    if (self && record && record->state != KERNEL_PID_ZOMBIE) {
        if (ns) ns->reboot = (uint8_t)signal;
        else records->reboot = (uint32_t)signal;
        *init = target_of(records, record);
        error = 0;
    }
    unlock(table);
    return error;
}

int kernel_ptable_rebooted(KernelProcessTable *table) {
    lock(table);
    int signal = (int)table->records->reboot;
    unlock(table);
    return signal;
}

// ---- Control groups ----------------------------------------------------------------------------

// Whether a thread is in its cgroups: not once it or its process is on its way to its end, as
// Linux's do_exit takes a task out of its css_set (cgroup_exit) before it is a zombie: a process
// that took a fatal signal (kernel_ptable_dying), began to exit (kernel_ptable_begin_exit) or whose
// host process is gone. libprocessgroup's KillProcessGroup polls cgroup.procs until it is empty.
static int cgroup_member(KernelPidTable *records, const KernelPidRecord *record) {
    if (!live_thread(record)) return 0;
    const KernelPidRecord *process = record->kind == KERNEL_PID_PROCESS ? record : find_process(records, record->tgid);
    return !process || !(process->exiting || (process->flags & KERNEL_PID_HOST_GONE) ||
                         __atomic_load_n(&process->fatal_signal, __ATOMIC_ACQUIRE));
}

// Shell sort, ascending: stdlib.h is not included here (a host's defines CLD_* among its names).
static void sort_ids(int32_t *ids, int count) {
    for (int gap = count / 2; gap > 0; gap /= 2)
        for (int i = gap; i < count; ++i)
            for (int j = i; j >= gap && ids[j - gap] > ids[j]; j -= gap) {
                int32_t id = ids[j];
                ids[j] = ids[j - gap];
                ids[j - gap] = id;
            }
}

int kernel_ptable_cgroup_list(KernelProcessTable *table, int32_t observer, unsigned hierarchy, uint16_t cgroup,
                              int processes, int32_t *out, int max) {
    KernelPidTable *records = table->records;
    int count = 0;
    lock(table);
    const KernelPidNamespace *ns = pidns_for(records, observer);
    for (unsigned i = 0, used = used_slots(records); i < used && count < max; ++i) {
        const KernelPidRecord *record = &records->records[i];
        if (!cgroup_member(records, record) || record->cgroup[hierarchy] != cgroup) continue;
        int32_t visible = pidns_visible(records, ns, processes ? record->tgid : record->id);
        if (visible > 0) out[count++] = visible;
    }
    unlock(table);
    sort_ids(out, count);
    if (!processes) return count;
    int unique = 0;
    for (int i = 0; i < count; ++i)
        if (!unique || out[unique - 1] != out[i]) out[unique++] = out[i];
    return unique;
}

void kernel_ptable_cgroup_count(KernelProcessTable *table, unsigned hierarchy, uint32_t *counts, unsigned length) {
    KernelPidTable *records = table->records;
    lock(table);
    for (unsigned i = 0, used = used_slots(records); i < used; ++i) {
        const KernelPidRecord *record = &records->records[i];
        if (cgroup_member(records, record) && record->cgroup[hierarchy] < length) ++counts[record->cgroup[hierarchy]];
    }
    unlock(table);
}

int kernel_ptable_cgroup_attach(KernelProcessTable *table, int32_t caller, int32_t target, int whole, int v1,
                                unsigned hierarchy, uint16_t cgroup) {
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *self = find(records, caller);
    int32_t id = !target ? (whole && self ? self->tgid : caller)
                         : pidns_resolve(records, self ? pidns_find(records, self->pid_namespace) : NULL, target);
    KernelPidRecord *record = find(records, id);
    int error = 0;
    if (!self || !record || !live_thread(record)) error = -LINUX_ESRCH;
    // A process is moved as its first thread's (cgroup_procs_write_start: the group leader).
    const KernelPidRecord *leader = record && whole ? find_process(records, record->tgid) : record;
    if (!error && !leader) error = -LINUX_ESRCH;
    if (!error && v1 && self->cred.euid && self->cred.euid != leader->cred.uid && self->cred.euid != leader->cred.suid)
        error = -LINUX_EACCES;
    if (!error && whole) {
        for (unsigned i = 0, used = used_slots(records); i < used; ++i) {
            KernelPidRecord *thread = &records->records[i];
            if (thread->state != KERNEL_PID_FREE && thread->tgid == record->tgid) thread->cgroup[hierarchy] = cgroup;
        }
    } else if (!error) {
        record->cgroup[hierarchy] = cgroup;
    }
    unlock(table);
    return error;
}

uint16_t kernel_ptable_cgroup_of(KernelProcessTable *table, int32_t tid, unsigned hierarchy) {
    lock(table);
    const KernelPidRecord *record = find(table->records, tid);
    uint16_t cgroup = record ? record->cgroup[hierarchy] : 0;
    unlock(table);
    return cgroup;
}

int kernel_ptable_thread_target(KernelProcessTable *table, int32_t tgid, int32_t tid, KernelSignalTarget *out) {
    lock(table);
    KernelPidRecord *record = find(table->records, tid);
    int found = record && (!tgid || record->tgid == tgid);
    if (found) *out = target_of(table->records, record);
    unlock(table);
    return found ? 0 : -LINUX_ESRCH;
}

// ---- wait4 and waitid ---------------------------------------------------------------------------

static int selected(const KernelPidRecord *caller, const KernelPidRecord *child, KernelWaitSelector selector,
                     int options) {
    if (selector.kind == KERNEL_WAIT_PID && child->id != selector.id) return 0;
    if (selector.kind == KERNEL_WAIT_PGID && child->pgid != (selector.id ? selector.id : caller->pgid)) return 0;
    if (options & KERNEL_WALL) return 1;
    // A "clone" child is one that sends its parent something other than SIGCHLD.
    int clone = child->exit_signal != LINUX_SIGCHLD;
    return (options & KERNEL_WCLONE) ? clone : !clone;
}

// Whether threads of process `pid` ended and wait for their tracer to see it (thread_exit_traced).
static int traced_threads_ended(KernelPidTable *records, int32_t pid) {
    for (unsigned index = 0; index < used_slots(records); ++index) {
        const KernelPidRecord *record = &records->records[index];
        if (record->state != KERNEL_PID_FREE && record->kind == KERNEL_PID_THREAD && record->tgid == pid &&
            records->ptrace[index].exited)
            return 1;
    }
    return 0;
}

static void report(const KernelPidRecord *child, int32_t status, KernelWaitResult *out) {
    int value;
    int code = status_code(status, &value);
    *out = (KernelWaitResult){.pid = child->id, .status = status, .uid = (int32_t)child->cred.uid, .code = code,
                              .value = value, .user_ns = child->user_ns + child->children_user_ns,
                              .system_ns = child->system_ns + child->children_system_ns};
}

// One look; also hands out the caller's event counter and its value before the look, and whether
// a zombie it selects is not ready only because its notice is still going out (`*in_flight`).
static int32_t look(KernelProcessTable *table, int32_t caller_id, KernelWaitSelector selector, int options,
                    KernelWaitResult *out, _Atomic uint32_t **events, uint32_t *seen, int *in_flight) {
    KernelPidTable *records = table->records;
    int32_t result = -LINUX_ECHILD;
    Notices notices = {.count = 0};
    if (in_flight) *in_flight = 0;
    lock(table);
    KernelPidRecord *waiter = find(records, caller_id);
    KernelPidRecord *caller = waiter ? find_process(records, waiter->tgid) : NULL;
    const KernelPidNamespace *ns = caller ? pidns_for(records, caller->id) : NULL;
    if (ns && selector.id) {
        selector.id = selector.kind == KERNEL_WAIT_PID ? pidns_resolve(records, ns, selector.id)
                                                        : pidns_group(records, ns, selector.id, 0, 1);
        if (!selector.id) { unlock(table); return -LINUX_ECHILD; }
    }
    if (caller) {
        if (events) *events = &caller->events;
        if (seen) *seen = atomic_load_explicit(&caller->events, memory_order_acquire);
    }
    int keep = options & KERNEL_WNOWAIT;
    // Its tracees, threads too (refactor/32-ptrace.md): a ptrace-stop is reported whatever the
    // options ask, once; one not stopped still counts as a child that may change.
    for (unsigned index = 0; caller && index < used_slots(records); ++index) {
        KernelPidRecord *tracee = &records->records[index];
        KernelPtraceRecord *trace = &records->ptrace[index];
        if (tracee->state == KERNEL_PID_FREE || !trace->tracer || trace->tracer_tgid != caller->id) continue;
        if ((options & KERNEL_WNOTHREAD) && trace->tracer != caller_id) continue;
        // A thread other than a process's first is waited for with __WALL or __WCLONE.
        if (tracee->kind == KERNEL_PID_THREAD && !(options & (KERNEL_WALL | KERNEL_WCLONE))) continue;
        const KernelPidRecord *process = tracee->kind == KERNEL_PID_THREAD ? find_process(records, tracee->tgid) : tracee;
        if (selector.kind == KERNEL_WAIT_PID && tracee->id != selector.id) continue;
        if (selector.kind == KERNEL_WAIT_PGID && (!process || process->pgid != (selector.id ? selector.id : caller->pgid)))
            continue;
        int32_t visible = pidns_visible(records, ns, tracee->id);
        if (!visible) continue;
        if (result < 0) result = 0;
        if (!trace->report || (trace->exited && !(options & KERNEL_WEXITED))) continue;
        report(tracee, trace->status, out);
        if (!trace->exited) {
            out->code = CLD_TRAPPED;
            if (!keep) trace->report = 0;
        } else if (!keep) {
            exit_reported(table, &notices, tracee); // its parent's now, or gone
        }
        result = out->pid = visible;
        unlock_and_deliver(table, &notices);
        return result;
    }
    FOR_EACH_PROCESS(records, child) {
        if (!caller || child->parent != caller->id || 
            !selected(caller, child, selector, options)) continue;
        if ((options & KERNEL_WNOTHREAD) && wait_parent_tid(child) != caller_id) continue;
        int32_t visible = pidns_visible(records, ns, child->id);
        if (!visible) continue;
        int exited = child->state == KERNEL_PID_ZOMBIE;
        if (exited && !(options & KERNEL_WEXITED)) continue;
        result = 0;
        // Its tracer is told of its end first (end_process), and of its traced threads' (Linux's
        // delay_group_leader).
        if (exited && (trace_at(records, child)->exited || traced_threads_ended(records, child->id))) continue;
        if (exited) {
            if (child->flags & KERNEL_PID_NOTICE_PENDING) {
                if (in_flight) *in_flight = 1;
                continue;
            }
            report(child, child->status, out);
            if (!keep) {
                caller->children_user_ns += out->user_ns;
                caller->children_system_ns += out->system_ns;
                release(records, child);
            }
        } else if (child->state == KERNEL_PID_STOPPED && (child->flags & KERNEL_PID_REPORT_STOP) &&
                   (options & KERNEL_WUNTRACED)) {
            report(child, child->status, out);
            if (!keep) child->flags &= (uint8_t)~KERNEL_PID_REPORT_STOP;
        } else if ((child->flags & KERNEL_PID_REPORT_CONT) && (options & KERNEL_WCONTINUED)) {
            report(child, 0xffff, out);
            if (!keep) child->flags &= (uint8_t)~KERNEL_PID_REPORT_CONT;
        } else {
            continue;
        }
        result = out->pid = visible;
        break;
    }
    unlock(table);
    return result;
}

int32_t kernel_ptable_wait_once(KernelProcessTable *table, int32_t caller, int32_t pid, int options,
                                KernelWaitResult *out, uint32_t *events) {
    if (pid == INT32_MIN) return -LINUX_ESRCH;
    return look(table, caller, kernel_wait4_selector(pid), options, out, NULL, events, NULL);
}

// The parked wait's sleep (KernelParkWordWait): the host's, which has no deadline of its own.
static int park_wait(void *context, struct KernelTask *task, _Atomic uint32_t *events, uint32_t seen, int64_t deadline_ns) {
    (void)deadline_ns;
    KernelProcessTable *table = context;
    return table->host->wait(table->context, task, events, seen);
}

int32_t kernel_ptable_wait(KernelProcessTable *table, struct KernelTask *task, int32_t caller, KernelWaitSelector selector,
                           int options, KernelWaitResult *out) {
    int interrupted = 0;
    for (unsigned looks = 0;; ++looks) {
        _Atomic uint32_t *events = NULL;
        uint32_t seen = 0;
        int in_flight;
        if (table->host && table->host->collect) table->host->collect(table->context);
        int32_t result = look(table, caller, selector, options, out, &events, &seen, &in_flight);
        // What the child's change sent this process is out of the host's hands before the wait
        // returns: it went out before the child could be found (deliver).
        if (table->host && table->host->receive &&
            (result > 0 || (result == -LINUX_ECHILD && table->host->child_signal_mailbox)))
            table->host->receive(table->context);
        // A zombie whose SIGCHLD may already have reached this process is waitable as soon as its
        // ender finishes delivering: a WNOHANG wait waits for that rather than answer 0, which a
        // shell that reaps from its SIGCHLD handler (busybox ash) takes as "none ended" and then
        // sleeps in sigsuspend for a signal that has already come. Its ender being gone is
        // handled by collect (kernel_ptable_host_exited).
        if (!result && in_flight && (options & KERNEL_WNOHANG) && looks < WNOHANG_LOOKS) {
            if (table->host && table->host->yield) table->host->yield();
            continue;
        }
        if (result || (options & KERNEL_WNOHANG)) return result;
        // A child event and the signal announcing it can wake the same wait. Check the
        // table once after that interrupt before returning it to the guest.
        if (interrupted) return -LINUX_EINTR;
        if (!table->host || !table->host->wait) return -LINUX_ECHILD; // nothing to sleep on
        // Where the call may, it parks on the word (core/event/park.h) and looks again when it
        // runs again; a signal then is the next look's to see.
        if (task && kernel_park_may(task))
            return (int32_t)kernel_park_hold_word(task, park_wait, table, events, seen, -1);
        int error = table->host->wait(table->context, task, events, seen);
        if (error && error != -LINUX_EINTR) return error;
        interrupted = (error == -LINUX_EINTR);
    }
}

// ---- Process groups, sessions and terminals -----------------------------------------------------

int kernel_ptable_darwin_login(KernelProcessTable *table, int32_t pid,
                              char login[KERNEL_DARWIN_LOGIN_BYTES], int set) {
    if (!table) return -LINUX_ESRCH;
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && set) {
        FOR_EACH_PROCESS(table->records, record)
            if (record->sid == process->sid) memcpy(record->darwin_login, login, KERNEL_DARWIN_LOGIN_BYTES);
    } else if (process) {
        memcpy(login, process->darwin_login, KERNEL_DARWIN_LOGIN_BYTES);
    }
    unlock(table);
    return process ? 0 : -LINUX_ESRCH;
}

// Makes `process` the leader of a new session and group (setsid).
static int enter_session(KernelPidTable *records, KernelPidRecord *process) {
    FOR_EACH_PROCESS(records, record)
        if (record->pgid == process->id || record->sid == process->id) return -LINUX_EPERM;
    process->pgid = process->sid = process->id;
    memcpy(process->ns_pgid, process->ns_pid, sizeof(process->ns_pgid));
    memcpy(process->ns_sid, process->ns_pid, sizeof(process->ns_sid));
    process->group_identity = process->identity;
    process->terminal = 0;
    return 0;
}

// setpgid(pid, group) from `caller`.
static int move_group(KernelPidTable *records, KernelPidRecord *caller, int32_t pid, int32_t group) {
    if (pid < 0) return -LINUX_ESRCH;
    if (group < 0) return -LINUX_EINVAL;
    KernelPidRecord *target = pid ? find_process(records, pid) : caller;
    if (!target || (target != caller && target->parent != caller->id)) return -LINUX_ESRCH;
    if (target->sid == target->id || target->sid != caller->sid) return -LINUX_EPERM;
    if (target != caller && (target->flags & KERNEL_PID_EXECED)) return -LINUX_EACCES;
    if (!group) group = target->id;
    if (group == target->pgid) return 0;
    KernelPidRecord *member = group_member(records, group);
    if (member ? member->sid != target->sid : group != target->id) return -LINUX_EPERM;
    target->pgid = group;
    memcpy(target->ns_pgid, member ? member->ns_pgid : target->ns_pid, sizeof(target->ns_pgid));
    target->group_identity = member ? member->group_identity : target->identity;
    return 0;
}

static int terminal_operation(KernelPidTable *records, KernelPidRecord *caller, enum GuestJobOperation operation,
                              int32_t target, uint32_t id, int32_t argument, int32_t *value, Notices *notices) {
    switch (operation) {
    case JOB_TTY_CURRENT:
        if (!caller->terminal) return -LINUX_ENXIO;
        *value = (int32_t)caller->terminal;
        return 0;
    case JOB_TTY_ATTACH: {
        if (caller->sid != caller->id || (caller->terminal && caller->terminal != id)) return -LINUX_EPERM;
        KernelPidTerminal *terminal = bound_terminal(records, id);
        if (terminal && terminal->sid != caller->sid) return -LINUX_EPERM;
        if (caller->terminal == id) return 0;
        for (unsigned index = 0; !terminal && index < KERNEL_PID_TERMINALS; ++index)
            if (!records->terminals[index].id) terminal = &records->terminals[index];
        if (!terminal) return -LINUX_ENOSPC;
        *terminal = (KernelPidTerminal){.id = id, .sid = caller->sid, .foreground = caller->pgid};
        caller->terminal = id;
        return 0;
    }
    case JOB_TTY_DETACH:
        if (caller->terminal != id) return -LINUX_ENOTTY;
        if (caller->sid == caller->id) leader_hangup(records, id, 0, notices);
        else caller->terminal = 0;
        return 0;
    case JOB_TTY_GET_GROUP: case JOB_TTY_GET_SESSION: {
        // The master can observe its replica's session from outside it.
        KernelPidTerminal *terminal;
        if (target) terminal = bound_terminal(records, id);
        else if (caller->terminal != id) return -LINUX_ENOTTY;
        else terminal = session_terminal(records, caller->sid);
        if (!terminal) return operation == JOB_TTY_GET_SESSION ? -LINUX_ENOTTY : 0;
        if (operation == JOB_TTY_GET_SESSION) *value = terminal->sid;
        else *value = group_member(records, terminal->foreground) ? terminal->foreground : 0;
        return 0;
    }
    case JOB_TTY_SET_GROUP: {
        KernelPidTerminal *terminal = session_terminal(records, caller->sid);
        if (caller->terminal != id || !terminal || terminal->id != id) return -LINUX_ENOTTY;
        if (argument < 0) return -LINUX_EINVAL;
        KernelPidRecord *member = group_member(records, argument);
        if (!member) return -LINUX_ESRCH;
        if (member->sid != caller->sid) return -LINUX_EPERM;
        terminal->foreground = argument;
        return 0;
    }
    default:
        return -LINUX_EINVAL;
    }
}

int kernel_ptable_job(KernelProcessTable *table, int32_t caller_id, enum GuestJobOperation operation, int32_t target,
                      uint32_t terminal, int32_t argument, int32_t *value) {
    KernelPidTable *records = table->records;
    Notices notices = {.count = 0};
    *value = 0;
    int result = 0;
    lock(table);
    KernelPidRecord *caller = live_process(records, caller_id);
    if (!caller) {
        result = -LINUX_ESRCH;
    } else {
        switch (operation) {
        case JOB_EXEC: caller->flags |= KERNEL_PID_EXECED; break;
        case JOB_GET_PARENT: *value = caller->parent; break;
        case JOB_GET_GROUP: case JOB_GET_SESSION: {
            KernelPidRecord *process = target ? find_process(records, target) : caller;
            if (!process) result = -LINUX_ESRCH;
            else *value = operation == JOB_GET_GROUP ? process->pgid : process->sid;
            break;
        }
        case JOB_SET_GROUP: result = move_group(records, caller, target, argument); break;
        case JOB_SET_SESSION:
            result = enter_session(records, caller);
            if (!result) *value = caller->id;
            break;
        default:
            result = terminal_operation(records, caller, operation, target, terminal, argument, value, &notices);
        }
    }
    unlock_and_deliver(table, &notices);
    return result;
}

// ---- Signals between processes ------------------------------------------------------------------

static int stop_signal(int signal) {
    return signal == SIGSTOP_ || signal == SIGTSTP_ || signal == SIGTTIN_ || signal == SIGTTOU_;
}

static KernelQueuedSignal *queued_at(KernelPidTable *records, uint32_t link) { return &records->queued[link - 1]; }

// Under the lock: the signals queued for the process of slot `slot` go back to the pool.
static void drop_queued(KernelPidTable *records, unsigned slot) {
    KernelQueuedSignals *list = &records->queued_lists[slot];
    while (list->head) {
        uint32_t link = list->head;
        list->head = queued_at(records, link)->next;
        queued_at(records, link)->next = records->queued_free;
        records->queued_free = link;
    }
    list->tail = 0;
}

// The threads that may take a signal queued for process `pid` (its thread `tid`, or 0 for any) look
// at the table as their system calls end (KERNEL_PID_WORK_QUEUED). Under the lock.
static void mark_queued(KernelPidTable *records, int32_t pid, int32_t tid) {
    if (tid) {
        KernelPidRecord *thread = find(records, tid);
        if (thread) atomic_fetch_or_explicit(&thread->work, KERNEL_PID_WORK_QUEUED, memory_order_release);
        return;
    }
    unsigned used = used_slots(records);
    for (unsigned index = 0; index < used; ++index) {
        KernelPidRecord *record = &records->records[index];
        if (record->state != KERNEL_PID_FREE && record->state != KERNEL_PID_ZOMBIE && record->tgid == pid)
            atomic_fetch_or_explicit(&record->work, KERNEL_PID_WORK_QUEUED, memory_order_release);
    }
}

int kernel_ptable_queue_signal(KernelProcessTable *table, int32_t pid, int32_t tid, const LinuxSignalfdSiginfo *info) {
    KernelPidTable *records = table->records;
    int signal = (int)info->ssi_signo;
    if (signal < 1 || signal > 64) return 0;
    lock(table);
    KernelPidRecord *process = live_process(records, pid);
    int64_t host = process && !(process->flags & KERNEL_PID_HOST_GONE) ? process->host : 0;
    int error = process ? 0 : -LINUX_ESRCH;
    if (process && process->state == KERNEL_PID_ZOMBIE) error = 1; // as if it arrived and was dropped
    KernelQueuedSignals *list = process ? &records->queued_lists[process - records->records] : NULL;
    // As Linux's prepare_signal decides as a signal is sent: a SIGCONT discards the stops still
    // on their way. A stop keeps the SIGCONTs before it: a SIGCONT continues the process as it
    // arrives (core/task/sys_signal.c, "Stops"), which Linux does as it is sent, so the stop that
    // follows it in the queue must find the process continued; the receiver drops the SIGCONT's
    // delivery instead (stale_continue). What was sent last wins.
    if (!error && signal == LINUX_SIGCONT) {
        uint32_t *link = &list->head, previous = 0;
        while (*link) {
            KernelQueuedSignal *entry = queued_at(records, *link);
            if (stop_signal((int)entry->info.ssi_signo)) {
                uint32_t gone = *link;
                *link = entry->next;
                entry->next = records->queued_free;
                records->queued_free = gone;
            } else {
                previous = *link;
                link = &entry->next;
            }
        }
        list->tail = previous;
    }
    if (!error && signal < SIGRTMIN_) {
        // A standard signal is pending once: one already queued for the same receiver stays.
        for (uint32_t link = list->head; link && !error; link = queued_at(records, link)->next)
            if ((int)queued_at(records, link)->info.ssi_signo == signal && queued_at(records, link)->tid == tid)
                error = 1;
    }
    int queued = 0;
    if (!error) {
        uint32_t link = records->queued_free;
        if (link) records->queued_free = queued_at(records, link)->next;
        else if (records->queued_used < KERNEL_QUEUED_SIGNALS) link = ++records->queued_used;
        if (link) {
            *queued_at(records, link) = (KernelQueuedSignal){.tid = tid, .info = *info};
            if (list->tail) queued_at(records, list->tail)->next = link;
            else list->head = link;
            list->tail = link;
            queued = 1;
            // Linux makes a signal pending before kill returns: what the receiver sees of the
            // sender's next steps (a pipe it closes, a futex it wakes) must not come before it.
            // Its relay may run later than that, so the receiver looks as its call ends.
            mark_queued(records, pid, tid);
        } else {
            error = info->ssi_code == SI_USER_ ? 1 : -LINUX_EAGAIN;
        }
    }
    unlock(table);
    if (error < 0) return error;
    if (queued && host && table->ring) table->ring(table, host);
    return 0;
}

int kernel_ptable_take_signal(KernelProcessTable *table, int32_t pid, int32_t *tid, LinuxSignalfdSiginfo *info) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *process = live_process(records, pid);
    KernelQueuedSignals *list = process ? &records->queued_lists[process - records->records] : NULL;
    uint32_t link = list ? list->head : 0;
    if (link) {
        KernelQueuedSignal *entry = queued_at(records, link);
        *tid = entry->tid;
        *info = entry->info;
        list->head = entry->next;
        if (!list->head) list->tail = 0;
        entry->next = records->queued_free;
        records->queued_free = link;
    }
    unlock(table);
    return link != 0;
}
