#ifndef VMIA_CORE_PROCESS_TABLE_INTERNAL_H
#define VMIA_CORE_PROCESS_TABLE_INTERNAL_H

// How process_table.c, and a personality's part of the table beside it, get at the records: under
// the table's one lock, which every function here but lock() needs held. Nobody else includes it.

#include "core/instance/process_table.h"
#include "core/linux_errno.h"

#include <string.h>

enum { SLOT_MASK = KERNEL_PID_SLOTS - 1 };

// The slots that ever held a record are those below `used`, which only grows: the ones above it
// are free, and a scan does not touch them, so that the pages of a table in fresh shared memory
// are faulted in as records fill them (core/instance/instance.h, "Zeroed is empty").
static inline unsigned used_slots(const KernelPidTable *records) { return __atomic_load_n(&records->used, __ATOMIC_ACQUIRE); }
static inline void lock(KernelProcessTable *table) { kernel_ptable_lock_word(table, &table->records->lock); }
static inline void unlock(KernelProcessTable *table) { kernel_ptable_unlock_word(&table->records->lock); }

// The index of the live records, under the table's lock: which slots hold one (live_bitmap), and by
// id (id_heads, chained through the records).
static inline void index_link(KernelPidTable *records, KernelPidRecord *record) {
    unsigned slot = (unsigned)(record - records->records);
    records->live_bitmap[slot >> 6] |= UINT64_C(1) << (slot & 63u);
    unsigned bucket = (unsigned)record->id & SLOT_MASK;
    uint16_t head = records->id_heads[bucket];
    record->id_prev = 0;
    record->id_next = head;
    if (head) records->records[head - 1].id_prev = (uint16_t)(slot + 1);
    records->id_heads[bucket] = (uint16_t)(slot + 1);
}

static inline void index_unlink(KernelPidTable *records, KernelPidRecord *record) {
    unsigned slot = (unsigned)(record - records->records);
    records->live_bitmap[slot >> 6] &= ~(UINT64_C(1) << (slot & 63u));
    if (record->id_prev) records->records[record->id_prev - 1].id_next = record->id_next;
    else records->id_heads[(unsigned)record->id & SLOT_MASK] = record->id_next;
    if (record->id_next) records->records[record->id_next - 1].id_prev = record->id_prev;
    record->id_prev = record->id_next = 0;
}

static inline KernelPidRecord *find(KernelPidTable *records, int32_t id) {
    if (id <= 0) return NULL;
    for (uint16_t at = records->id_heads[(unsigned)id & SLOT_MASK]; at; at = records->records[at - 1].id_next) {
        KernelPidRecord *record = &records->records[at - 1];
        if (record->id == id) return record;
    }
    return NULL;
}

// The first live slot from `start` on, or KERNEL_PID_SLOTS.
static inline unsigned next_live_slot(const KernelPidTable *records, unsigned start) {
    unsigned max_words = (used_slots(records) + 63u) >> 6;
    for (unsigned w = start >> 6; w < max_words; ++w) {
        uint64_t bits = records->live_bitmap[w];
        if (w == (start >> 6)) bits &= ~UINT64_C(0) << (start & 63u);
        if (bits) return (w << 6) + (unsigned)__builtin_ctzll(bits);
    }
    return KERNEL_PID_SLOTS;
}

// The first process from slot `start` on, or NULL.
static inline KernelPidRecord *next_live_process(KernelPidTable *records, unsigned start) {
    for (unsigned slot = next_live_slot(records, start); slot < KERNEL_PID_SLOTS; slot = next_live_slot(records, slot + 1))
        if (records->records[slot].kind == KERNEL_PID_PROCESS) return &records->records[slot];
    return NULL;
}

static inline KernelPidRecord *find_process(KernelPidTable *records, int32_t pid) {
    KernelPidRecord *record = find(records, pid);
    return record && record->kind == KERNEL_PID_PROCESS ? record : NULL;
}

static inline KernelPidRecord *live_process(KernelPidTable *records, int32_t pid) {
    KernelPidRecord *record = find_process(records, pid);
    return record && record->state != KERNEL_PID_ZOMBIE ? record : NULL;
}

// record is the name the loop declares, which cannot be parenthesized.
// NOLINTBEGIN(bugprone-macro-parentheses)
#define FOR_EACH_PROCESS(table_records, record)                                                     \
    for (KernelPidRecord *record = next_live_process((table_records), 0); record;                   \
         record = next_live_process((table_records), (unsigned)(record - (table_records)->records) + 1))
// NOLINTEND(bugprone-macro-parentheses)

static inline KernelPidProgram *program_of(KernelPidTable *records, const KernelPidRecord *record) {
    return &records->programs[record - records->records];
}

static inline KernelPidNamespace *pidns_find(KernelPidTable *records, uint32_t id) {
    if (!id) return NULL;
    for (unsigned i = 0; i < KERNEL_PID_NAMESPACES; ++i)
        if (records->pid_namespaces[i].id == id) return &records->pid_namespaces[i];
    return NULL;
}

static inline int pidns_contains(KernelPidTable *records, const KernelPidNamespace *scope, uint32_t member) {
    if (!scope) return 1;
    for (const KernelPidNamespace *ns = pidns_find(records, member); ns; ns = pidns_find(records, ns->parent)) {
        if (ns == scope) return 1;
        if (ns->depth <= scope->depth) break;
    }
    return 0;
}

static inline int32_t pidns_allocate(KernelPidTable *records, KernelPidNamespace *ns) {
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
static inline int pidns_assign(KernelPidTable *records, const KernelPidRecord *parent, uint16_t *ids) {
    for (KernelPidNamespace *ns = parent ? pidns_find(records, parent->pid_namespace) : NULL; ns;
         ns = pidns_find(records, ns->parent)) {
        int32_t id = pidns_allocate(records, ns);
        if (id < 0) return id;
        ids[ns->depth - 1] = (uint16_t)id;
    }
    return 0;
}

static inline const KernelPidNamespace *pidns_for(KernelPidTable *records, int32_t observer) {
    const KernelPidRecord *record = find(records, observer);
    return record ? pidns_find(records, record->pid_namespace) : NULL;
}

static inline int32_t pidns_visible(KernelPidTable *records, const KernelPidNamespace *ns, int32_t target) {
    if (!ns || target <= 0) return target;
    const KernelPidRecord *record = find(records, target);
    return record && pidns_contains(records, ns, record->pid_namespace) ? record->ns_pid[ns->depth - 1] : 0;
}

static inline int32_t pidns_group(KernelPidTable *records, const KernelPidNamespace *ns, int32_t id, int session,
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

static inline int32_t pidns_resolve(KernelPidTable *records, const KernelPidNamespace *ns, int32_t visible) {
    if (!ns || visible <= 0) return visible;
    for (unsigned i = 0; i < used_slots(records); ++i) {
        const KernelPidRecord *record = &records->records[i];
        if (record->state != KERNEL_PID_FREE && record->ns_pid[ns->depth - 1] == visible &&
            pidns_contains(records, ns, record->pid_namespace)) return record->id;
    }
    return 0;
}

// kernel_ptable_new_pid_namespace, with the lock held.
int kernel_ptable_new_pid_namespace_locked(KernelProcessTable *table, int32_t child, int32_t creator_pid);

#endif
