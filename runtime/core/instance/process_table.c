// The process table (process_table.h): records found by id, one lock, and Linux's rules for
// fork, exit, wait, reparenting, process groups, sessions and controlling terminals.

#include "core/instance/process_table.h"
#include "core/errno_map.h"
#include "core/host_sync.h"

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
    // A pass over the records sends to this many host processes at most (signal_group).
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
} Notices;

// ---- The lock -----------------------------------------------------------------------------------

static uint32_t holder_token(int32_t self) { return self > 0 ? (uint32_t)self : (uint32_t)KERNEL_PID_MAX; }

static KernelPidRecord *find(KernelPidTable *records, int32_t id);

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
    if (!table->host || !table->host->alive || holder >= KERNEL_PID_MAX) return 0;
    KernelPidRecord *record = find(table->records, (int32_t)holder);
    int64_t host = record ? __atomic_load_n(&record->host, __ATOMIC_RELAXED) : 0;
    return host && !table->host->alive(table->context, host);
}

void kernel_ptable_lock_word(KernelProcessTable *table, _Atomic uint32_t *word) {
    uint32_t token = holder_token(table->self);
    for (unsigned spins = 0;; ++spins) {
        uint32_t holder = 0;
        if (atomic_compare_exchange_weak_explicit(word, &holder, token, memory_order_acquire, memory_order_relaxed))
            return;
        if (spins < SPINS_BEFORE_YIELD) continue;
        if (table->host && table->host->yield) table->host->yield();
        if ((spins - SPINS_BEFORE_YIELD) % YIELDS_BEFORE_CHECK != YIELDS_BEFORE_CHECK - 1 || !holder) continue;
        // The holder ended without letting go (its host process was killed): take it over.
        if (holder_gone(table, holder) &&
            atomic_compare_exchange_strong_explicit(word, &holder, token, memory_order_acquire, memory_order_relaxed))
            return;
    }
}

void kernel_ptable_unlock_word(_Atomic uint32_t *word) { atomic_store_explicit(word, 0, memory_order_release); }

static void lock(KernelProcessTable *table) { kernel_ptable_lock_word(table, &table->records->lock); }
static void unlock(KernelProcessTable *table) { kernel_ptable_unlock_word(&table->records->lock); }

static void signal_group(KernelProcessTable *table, int32_t pgid, int signal);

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

// A record is looked for from the slot its id hashes to, so most are found at once.
static KernelPidRecord *find(KernelPidTable *records, int32_t id) {
    if (id <= 0) return NULL;
    unsigned used = used_slots(records);
    for (unsigned index = 0; index < used; ++index) {
        KernelPidRecord *record = &records->records[probe(id, index, used)];
        if (record->state != KERNEL_PID_FREE && record->id == id) return record;
    }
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

#define FOR_EACH_PROCESS(table_records, record)                                                     \
    for (KernelPidRecord *record = (table_records)->records,                                        \
                         *record##_after_used = record + used_slots(table_records);                 \
         record < record##_after_used; ++record)                                                    \
        if (record->state != KERNEL_PID_FREE && record->kind == KERNEL_PID_PROCESS)

// Linux does not hand out an id that is still some group's or session's.
static int in_use(KernelPidTable *records, int32_t id) {
    for (unsigned index = 0; index < used_slots(records); ++index) {
        const KernelPidRecord *record = &records->records[index];
        if (record->state == KERNEL_PID_FREE) continue;
        if (record->id == id || (record->kind == KERNEL_PID_PROCESS && (record->pgid == id || record->sid == id)))
            return 1;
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

static void release(KernelPidTable *records, KernelPidRecord *record) {
    memset(program_of(records, record), 0, sizeof(KernelPidProgram));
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
        if (notices->notices[index].pid == parent->id) notice = &notices->notices[index];
    if (!notice && notices->count < NOTICES) notice = &notices->notices[notices->count++];
    if (notice) *notice = (KernelPidNotice){.pid = parent->id, .host = parent->host, .events = &parent->events};
    return notice;
}

// The SIGCHLD that says how child `child` changed: `code` and the exit code or signal. A zombie it
// announces stays hidden from its parent's waits until the notice is sent (deliver).
static void notice_parent(KernelPidTable *records, Notices *notices, int32_t parent_id, KernelPidRecord *child,
                          int code, int value) {
    KernelPidNotice *notice = wake_parent(records, notices, parent_id);
    if (!notice) return;
    notice->signal = child->exit_signal;
    // Stops and continues are always reported with SIGCHLD, whatever the exit signal.
    if (code == CLD_STOPPED || code == CLD_CONTINUED) notice->signal = LINUX_SIGCHLD;
    notice->info = (LinuxSignalfdSiginfo){
        .ssi_signo = (uint32_t)notice->signal, .ssi_code = code, .ssi_pid = (uint32_t)child->id,
        .ssi_uid = child->cred.uid, .ssi_status = value,
        .ssi_utime = child->user_ns / 10000000, .ssi_stime = child->system_ns / 10000000, // clock ticks
    };
    if (child->state == KERNEL_PID_ZOMBIE && notice->signal && notices->pending_count < PENDING) {
        child->flags |= KERNEL_PID_NOTICE_PENDING;
        notices->pending[notices->pending_count++] = child->id;
    }
}

// The notices of a change, sent once the lock is released. Then the zombies they announce become
// waitable, and their parents' waits look again: a wait never returns a child before the signal
// its end sent has gone out to the parent.
static void deliver(KernelProcessTable *table, const Notices *notices) {
    int notify = table->host && table->host->notify;
    for (unsigned index = 0; notify && index < notices->count; ++index)
        table->host->notify(table->context, &notices->notices[index]);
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

// ---- Processes and threads ----------------------------------------------------------------------

int32_t kernel_ptable_add_process(KernelProcessTable *table, int32_t pid, int32_t parent_id, int exit_signal,
                                  int64_t host, int64_t host_thread, const char *comm) {
    KernelPidTable *records = table->records;
    int32_t result;
    lock(table);
    KernelPidRecord *parent = parent_id ? live_process(records, parent_id) : NULL;
    if (parent_id && !parent) result = -LINUX_ESRCH;
    else if (pid < 0) result = -LINUX_EINVAL;
    else if (pid && find(records, pid)) result = -LINUX_EEXIST;
    else result = pid ? pid : allocate(records);
    KernelPidRecord *record = result > 0 ? free_slot(records, result) : NULL;
    if (result > 0 && !record) result = -LINUX_EAGAIN;
    if (record) {
        uint64_t identity = ++records->last_identity;
        *record = (KernelPidRecord){
            .id = result, .tgid = result, .parent = parent_id, .pgid = result, .sid = result,
            .state = KERNEL_PID_RUNNING, .kind = KERNEL_PID_PROCESS, .exit_signal = (uint8_t)exit_signal,
            .host = host, .host_thread = host_thread, .start_ns = (uint64_t)kernel_clock_monotonic_ns(),
            .identity = identity, .group_identity = identity,
            .core_limit = KERNEL_PID_CORE_LIMIT_DEFAULT, .dumpable = KERNEL_PID_DUMPABLE_DEFAULT,
        };
        if (parent) {
            record->pgid = parent->pgid;
            record->group_identity = parent->group_identity;
            record->sid = parent->sid;
            record->terminal = parent->terminal;
            record->cred = parent->cred;
            record->core_limit[0] = parent->core_limit[0];
            record->core_limit[1] = parent->core_limit[1];
            record->dumpable = parent->dumpable;
            memcpy(record->comm, parent->comm, sizeof(record->comm));
            *program_of(records, record) = *program_of(records, parent);
        }
        if (comm) copy_comm(record->comm, comm);
    }
    unlock(table);
    return result;
}

int32_t kernel_ptable_add_thread(KernelProcessTable *table, int32_t tgid, int64_t host_thread) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *process = live_process(records, tgid);
    int32_t tid = process ? allocate(records) : -LINUX_ESRCH;
    KernelPidRecord *record = tid > 0 ? free_slot(records, tid) : NULL;
    if (tid > 0 && !record) tid = -LINUX_EAGAIN;
    if (record)
        *record = (KernelPidRecord){.id = tid, .tgid = tgid, .state = KERNEL_PID_RUNNING, .kind = KERNEL_PID_THREAD,
                                    .host = process->host, .host_thread = host_thread, .cred = process->cred,
                                    .identity = ++records->last_identity,
                                    .start_ns = (uint64_t)kernel_clock_monotonic_ns()};
    if (record) memcpy(record->comm, process->comm, sizeof(record->comm));
    unlock(table);
    return tid;
}

int kernel_ptable_set_host(KernelProcessTable *table, int32_t id, int64_t host, int64_t host_thread) {
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *record = find(records, id);
    if (record) {
        // A process's parent and its first thread both tell its host (kernel_clone_task,
        // kernel_process_forked), in either order: the parent's word, which has no host thread,
        // keeps the thread's.
        // A vfork child that gets a host process of its own no longer runs on its parent's.
        if (host && host != record->host) {
            record->host_thread = host_thread;
            record->flags &= (uint8_t)~KERNEL_PID_VFORK;
        } else if (host_thread) {
            record->host_thread = host_thread;
        }
        if (host) record->host = host;
        else host = record->host;
        record->flags &= (uint8_t)~KERNEL_PID_HOST_GONE;
        // The process's other threads live in the same host process.
        if (record->kind == KERNEL_PID_PROCESS)
            for (unsigned index = 0; index < used_slots(records); ++index) {
                KernelPidRecord *thread = &records->records[index];
                if (thread->state != KERNEL_PID_FREE && thread->kind == KERNEL_PID_THREAD && thread->tgid == id)
                    thread->host = host;
            }
    }
    unlock(table);
    return record ? 0 : -LINUX_ESRCH;
}

void kernel_ptable_discard(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidRecord *record = find_process(table->records, pid);
    if (record) release(table->records, record);
    unlock(table);
}

void kernel_ptable_remove_thread(KernelProcessTable *table, int32_t tid) {
    lock(table);
    KernelPidRecord *record = find(table->records, tid);
    if (record && record->kind == KERNEL_PID_THREAD) release(table->records, record);
    unlock(table);
}

// The threads of process `pid` other than the first.
static void remove_threads(KernelPidTable *records, int32_t pid) {
    for (unsigned index = 0; index < used_slots(records); ++index) {
        KernelPidRecord *record = &records->records[index];
        if (record->state != KERNEL_PID_FREE && record->kind == KERNEL_PID_THREAD && record->tgid == pid)
            release(records, record);
    }
}

int kernel_ptable_set_program(KernelProcessTable *table, int32_t pid, const char *comm, const char *exe,
                              size_t argc, char *const argv[]) {
    KernelPidProgram program = {0};
    size_t length = exe ? strlen(exe) : 0;
    if (length < sizeof(program.exe)) memcpy(program.exe, exe, length);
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
    }
    unlock(table);
    return process ? 0 : -LINUX_ESRCH;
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
    lock(table);
    KernelPidRecord *process = live_process(records, pid);
    if (process) {
        KernelPidRecord *thread = tid != pid ? find(records, tid) : NULL;
        if (thread && thread->tgid == pid) {
            process->host_thread = thread->host_thread;
            process->cred = thread->cred; // the thread's, which the process's first thread is now
        }
        remove_threads(records, pid);
        process->flags |= KERNEL_PID_EXECED;
        __atomic_store_n(&process->robust_list, 0, __ATOMIC_RELAXED); // the old program's
        // Linux's begin_new_exec: dumpable again, unless the program runs with another identity
        // than its caller's (kernel_ptable_set_cred clears it as the credentials change after).
        process->dumpable = process->cred.euid == process->cred.uid && process->cred.egid == process->cred.gid;
        // The first thread's record is the caller's now, which runs (an ended first thread may
        // have gone while it slept).
        atomic_store_explicit(&process->sleeping, 0, memory_order_release);
        copy_comm(process->comm, comm);
    }
    unlock(table);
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

int kernel_ptable_dumpable(KernelProcessTable *table, int32_t pid, int set) {
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && set >= 0) process->dumpable = (uint32_t)set;
    int result = process ? (int)process->dumpable : -LINUX_ESRCH;
    unlock(table);
    return result;
}

void kernel_ptable_set_sleeping(KernelProcessTable *table, int32_t tid, uint32_t *slot, int sleeping) {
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
    atomic_store_explicit(&records[*slot].sleeping, (uint32_t)sleeping, memory_order_release);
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

// Sends `signal` from the kernel to every live process of group `pgid`, without the lock: a pass
// takes the host processes of a batch of records under it, and sends once it is released.
static void signal_group(KernelProcessTable *table, int32_t pgid, int signal) {
    if (!table->host || !table->host->signal || pgid <= 0) return;
    for (unsigned next = 0; next < used_slots(table->records);) {
        // Each member's host process, and for a vfork child the host thread it runs on there.
        int64_t hosts[SIGNAL_BATCH], threads[SIGNAL_BATCH];
        unsigned count = 0;
        lock(table);
        for (; next < used_slots(table->records) && count < SIGNAL_BATCH; ++next) {
            const KernelPidRecord *record = &table->records->records[next];
            if (record->state == KERNEL_PID_FREE || record->state == KERNEL_PID_ZOMBIE ||
                record->kind != KERNEL_PID_PROCESS || record->pgid != pgid || !record->host ||
                (record->flags & KERNEL_PID_HOST_GONE))
                continue;
            threads[count] = record->flags & KERNEL_PID_VFORK ? record->host_thread : 0;
            hosts[count++] = record->host;
        }
        unlock(table);
        for (unsigned index = 0; index < count; ++index)
            table->host->signal(table->context, hosts[index], threads[index], signal);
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

int kernel_ptable_foreground_vfork(const KernelProcessTable *table, int64_t host, uint32_t terminal, int64_t *threads,
                                   int max) {
    int count = 0;
    for (unsigned index = 0; table && terminal && host && index < used_slots(table->records) && count < max; ++index) {
        const KernelPidRecord *record = &table->records->records[index];
        if (__atomic_load_n(&record->state, __ATOMIC_RELAXED) != KERNEL_PID_RUNNING ||
            __atomic_load_n(&record->kind, __ATOMIC_RELAXED) != KERNEL_PID_PROCESS ||
            !(__atomic_load_n(&record->flags, __ATOMIC_RELAXED) & KERNEL_PID_VFORK) ||
            __atomic_load_n(&record->host, __ATOMIC_RELAXED) != host)
            continue;
        int64_t thread = __atomic_load_n(&record->host_thread, __ATOMIC_RELAXED);
        if (thread && kernel_ptable_in_foreground(table, __atomic_load_n(&record->id, __ATOMIC_RELAXED), terminal))
            threads[count++] = thread;
    }
    return count;
}

// ---- Exit and reparenting -----------------------------------------------------------------------

// Where the children of `process` go when it ends: the nearest ancestor that is a subreaper, else
// the instance's first process, else nowhere (0).
static int32_t reaper_of(KernelPidTable *records, const KernelPidRecord *process) {
    const KernelPidRecord *ancestor = live_process(records, process->parent);
    for (unsigned depth = 0; ancestor && depth < KERNEL_PID_SLOTS; ++depth) {
        if (ancestor->flags & KERNEL_PID_SUBREAPER) return ancestor->id;
        ancestor = live_process(records, ancestor->parent);
    }
    const KernelPidRecord *first = live_process(records, 1);
    return first && first != process ? 1 : 0;
}

// Whether a zombie child of `parent_id` is reaped as it ends, with nobody to wait for it.
static int reaped_at_once(KernelPidTable *records, int32_t parent_id) {
    const KernelPidRecord *parent = live_process(records, parent_id);
    return !parent || (parent->flags & KERNEL_PID_NOCLDWAIT);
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

static void end_process(KernelPidTable *records, KernelPidRecord *process, int32_t status, Notices *notices) {
    remove_threads(records, process->id);
    process->state = KERNEL_PID_ZOMBIE;
    process->status = with_core_bit(process, status);
    status = process->status;
    process->flags &= (uint8_t)~(KERNEL_PID_REPORT_STOP | KERNEL_PID_REPORT_CONT);
    if (process->sid == process->id && process->terminal) leader_hangup(records, process->terminal, 1, notices);
    int32_t reaper = reaper_of(records, process);
    int32_t groups[HANGUPS]; // the children's groups in its session, which it may have orphaned
    unsigned group_count = 0;
    FOR_EACH_PROCESS(records, child) {
        if (child->parent != process->id) continue;
        child->parent = reaper;
        if (child->state != KERNEL_PID_ZOMBIE) {
            unsigned index = 0;
            while (index < group_count && groups[index] != child->pgid) ++index;
            if (index == group_count && group_count < HANGUPS && child->sid == process->sid)
                groups[group_count++] = child->pgid;
            continue;
        }
        // A zombie the new parent hears of, or that nobody will wait for.
        if (reaped_at_once(records, reaper)) release(records, child);
        else {
            int value, code = status_code(child->status, &value);
            notice_parent(records, notices, reaper, child, code, value);
        }
    }
    // The groups this end may orphan: its own, which its parent may have been the last to
    // connect, and its children's, which it may have been.
    KernelPidRecord *parent = live_process(records, process->parent);
    if (parent && parent->sid == process->sid) check_orphaned(records, process->pgid, parent, notices);
    for (unsigned index = 0; index < group_count; ++index) check_orphaned(records, groups[index], process, notices);
    int value, code = status_code(status, &value);
    notice_parent(records, notices, process->parent, process, code, value);
    if (reaped_at_once(records, process->parent)) release(records, process);
}

void kernel_ptable_exit(KernelProcessTable *table, int32_t pid, int32_t status) {
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process) end_process(table->records, process, status, &notices);
    unlock(table);
    deliver(table, &notices);
}

int32_t kernel_ptable_host_exited(KernelProcessTable *table, int64_t host, int32_t status, uint64_t user_ns,
                                  uint64_t system_ns, void (*release_locks)(void *, int32_t), void *context) {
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
        if (process->host != host || (process->flags & KERNEL_PID_HOST_GONE)) continue;
        if (!found) found = process->id;
        process->flags |= KERNEL_PID_HOST_GONE;
        process->user_ns = user_ns;
        process->system_ns = system_ns;
        if (process->state != KERNEL_PID_ZOMBIE) {
            exiting[count++] = (struct ExitingProcess){process->id, process->identity};
        } else if (process->flags & KERNEL_PID_NOTICE_PENDING) {
            // It ended itself (kernel_ptable_exit), and its host process went before the notice
            // was out: the notice goes now, and the zombie becomes waitable with it.
            int value, code = status_code(process->status, &value);
            notice_parent(table->records, &notices, process->parent, process, code, value);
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
        if (process && process->identity == exiting[i].identity && (process->flags & KERNEL_PID_HOST_GONE))
            end_process(table->records, process, status, &notices);
    }
    unlock(table);
    deliver(table, &notices);
    return found;
}

int kernel_ptable_stop_signal(KernelProcessTable *table, int32_t pid) {
    lock(table);
    const KernelPidRecord *process = live_process(table->records, pid);
    int signal = process && process->state == KERNEL_PID_STOPPED ? (process->status >> 8) & 0xff : 0;
    unlock(table);
    return signal;
}

void kernel_ptable_stopped(KernelProcessTable *table, int32_t pid, int signal) {
    Notices notices = {.count = 0};
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && signal) {
        process->state = KERNEL_PID_STOPPED;
        process->status = (signal << 8) | 0x7f;
        process->flags = (uint8_t)((process->flags & ~KERNEL_PID_REPORT_CONT) | KERNEL_PID_REPORT_STOP);
        notice_parent(table->records, &notices, process->parent, process, CLD_STOPPED, signal);
    } else if (process && process->state == KERNEL_PID_STOPPED) {
        process->state = KERNEL_PID_RUNNING;
        process->status = 0xffff;
        process->flags = (uint8_t)((process->flags & ~KERNEL_PID_REPORT_STOP) | KERNEL_PID_REPORT_CONT);
        notice_parent(table->records, &notices, process->parent, process, CLD_CONTINUED, 18); // SIGCONT
    }
    unlock(table);
    deliver(table, &notices);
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

// ---- Questions ----------------------------------------------------------------------------------

int32_t kernel_ptable_parent(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidRecord *process = find_process(table->records, pid);
    int32_t parent = process ? process->parent : -LINUX_ESRCH;
    unlock(table);
    return parent;
}

int kernel_ptable_get(KernelProcessTable *table, int32_t id, KernelPidRecord *out) {
    lock(table);
    KernelPidRecord *record = find(table->records, id);
    if (record) memcpy(out, record, sizeof(*out));
    unlock(table);
    return record ? 0 : -LINUX_ESRCH;
}

int kernel_ptable_list(KernelProcessTable *table, int32_t after, int threads, int32_t *ids, int max) {
    int count = 0;
    lock(table);
    // Ascending order: each round takes the smallest id above the last one taken.
    for (int32_t last = after; count < max;) {
        int32_t next = INT32_MAX;
        for (unsigned index = 0; index < used_slots(table->records); ++index) {
            const KernelPidRecord *record = &table->records->records[index];
            if (record->state == KERNEL_PID_FREE || (!threads && record->kind != KERNEL_PID_PROCESS)) continue;
            if (record->id > last && record->id < next) next = record->id;
        }
        if (next == INT32_MAX) break;
        ids[count++] = last = next;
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
        *out = (KernelPidView){.task = *task, .process = *process, .program = *program_of(records, process),
                               .threads = 1, .foreground = -1};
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
    int32_t found = 0;
    for (unsigned index = 0; index < used_slots(table->records); ++index) {
        const KernelPidRecord *record = &table->records->records[index];
        if (__atomic_load_n(&record->kind, __ATOMIC_RELAXED) != KERNEL_PID_PROCESS ||
            __atomic_load_n(&record->state, __ATOMIC_RELAXED) == KERNEL_PID_FREE ||
            __atomic_load_n(&record->host, __ATOMIC_RELAXED) != host)
            continue;
        int32_t id = __atomic_load_n(&record->id, __ATOMIC_RELAXED);
        // A vfork child shares its waiting parent's host process: the parent, the lower id, is
        // the host process's own.
        if (!found || id < found) found = id;
    }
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

int kernel_ptable_set_cred(KernelProcessTable *table, int32_t id, const KernelCredentials *cred) {
    lock(table);
    KernelPidRecord *record = find(table->records, id);
    if (record) {
        // Linux's commit_creds: a process whose identity changes, or that gains capabilities, is
        // no longer dumpable (suid_dumpable, 0).
        const KernelCredentials *old = &record->cred;
        KernelPidRecord *process = live_process(table->records, record->tgid);
        if (process && (old->euid != cred->euid || old->egid != cred->egid || old->fsuid != cred->fsuid ||
                        old->fsgid != cred->fsgid || (cred->cap_permitted & ~old->cap_permitted)))
            process->dumpable = 0;
        record->cred = *cred;
    }
    unlock(table);
    return record ? 0 : -LINUX_ESRCH;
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
                                .sid = process ? process->sid : 0, .tgid = process ? process->id : record->id,
                                .vfork = record->kind == KERNEL_PID_PROCESS && (record->flags & KERNEL_PID_VFORK)};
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
    KernelPidTable *records = table->records;
    int count = 0;
    lock(table);
    if (pid > 0) {
        // A thread's id names its process, as Linux's kill does.
        KernelPidRecord *record = find(records, pid);
        if (record && record->kind == KERNEL_PID_THREAD) record = find_process(records, record->tgid);
        if (record && max > 0) out[count++] = target_of(records, record);
    } else if (pid == -1) {
        FOR_EACH_PROCESS(records, record) {
            if (count == max) break;
            if (record->id != 1 && record->id != caller_id && record->state != KERNEL_PID_ZOMBIE)
                out[count++] = target_of(records, record);
        }
    } else {
        KernelPidRecord *caller = find_process(records, caller_id);
        int32_t group = pid == 0 ? (caller ? caller->pgid : 0) : -pid;
        count = group_targets(records, group, out, max);
    }
    unlock(table);
    return count ? count : -LINUX_ESRCH;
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

static int selected(const KernelPidRecord *caller, const KernelPidRecord *child, int32_t pid, int options) {
    if (pid > 0 ? child->id != pid : pid == 0 ? child->pgid != caller->pgid : pid < -1 && child->pgid != -pid)
        return 0;
    if (options & KERNEL_WALL) return 1;
    // A "clone" child is one that sends its parent something other than SIGCHLD.
    int clone = child->exit_signal != LINUX_SIGCHLD;
    return (options & KERNEL_WCLONE) ? clone : !clone;
}

static void report(const KernelPidRecord *child, int32_t status, KernelWaitResult *out) {
    int value;
    int code = status_code(status, &value);
    *out = (KernelWaitResult){.pid = child->id, .status = status, .uid = (int32_t)child->cred.uid, .code = code,
                              .value = value, .user_ns = child->user_ns,
                              .system_ns = child->system_ns};
}

// One look; also hands out the caller's event counter and its value before the look, and whether
// a zombie it selects is not ready only because its notice is still going out (`*in_flight`).
static int32_t look(KernelProcessTable *table, int32_t caller_id, int32_t pid, int options, KernelWaitResult *out,
                    _Atomic uint32_t **events, uint32_t *seen, int *in_flight) {
    KernelPidTable *records = table->records;
    int32_t result = -LINUX_ECHILD;
    if (in_flight) *in_flight = 0;
    lock(table);
    KernelPidRecord *caller = find_process(records, caller_id);
    if (caller) {
        if (events) *events = &caller->events;
        if (seen) *seen = atomic_load_explicit(&caller->events, memory_order_acquire);
    }
    int keep = options & KERNEL_WNOWAIT;
    FOR_EACH_PROCESS(records, child) {
        if (!caller || child->parent != caller_id || !selected(caller, child, pid, options)) continue;
        result = 0;
        if (child->state == KERNEL_PID_ZOMBIE && (options & KERNEL_WEXITED) &&
            (child->flags & KERNEL_PID_NOTICE_PENDING) && in_flight)
            *in_flight = 1;
        if (child->state == KERNEL_PID_ZOMBIE && (options & KERNEL_WEXITED) &&
            !(child->flags & KERNEL_PID_NOTICE_PENDING)) {
            report(child, child->status, out);
            if (!keep) release(records, child);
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
        result = out->pid;
        break;
    }
    unlock(table);
    return result;
}

int32_t kernel_ptable_wait_once(KernelProcessTable *table, int32_t caller, int32_t pid, int options,
                                KernelWaitResult *out, uint32_t *events) {
    return look(table, caller, pid, options, out, NULL, events, NULL);
}

int32_t kernel_ptable_wait(KernelProcessTable *table, struct KernelTask *task, int32_t caller, int32_t pid,
                           int options, KernelWaitResult *out) {
    for (unsigned looks = 0;; ++looks) {
        _Atomic uint32_t *events = NULL;
        uint32_t seen = 0;
        int in_flight;
        if (table->host && table->host->collect) table->host->collect(table->context);
        int32_t result = look(table, caller, pid, options, out, &events, &seen, &in_flight);
        // What the child's change sent this process is out of the host's hands before the wait
        // returns: it went out before the child could be found (deliver).
        if (result > 0 && table->host && table->host->receive) table->host->receive(table->context);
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
        if (!table->host || !table->host->wait) return -LINUX_ECHILD; // nothing to sleep on
        int error = table->host->wait(table->context, task, events, seen);
        if (error) return error;
    }
}

// ---- Process groups, sessions and terminals -----------------------------------------------------

// Makes `process` the leader of a new session and group (setsid).
static int enter_session(KernelPidTable *records, KernelPidRecord *process) {
    FOR_EACH_PROCESS(records, record)
        if (record->pgid == process->id || record->sid == process->id) return -LINUX_EPERM;
    process->pgid = process->sid = process->id;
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
    unlock(table);
    deliver(table, &notices);
    return result;
}
