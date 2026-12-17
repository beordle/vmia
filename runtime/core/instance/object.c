// Kernel objects with an identity across the processes of an instance (core/instance/object.h).

#include "core/instance/object.h"
#include "core/linux_errno.h"
#include "core/instance/record_mm.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void lock(KernelObjects *view) { kernel_ptable_lock_word(view->processes, &view->table->lock); }
static void unlock(KernelObjects *view) { kernel_ptable_unlock_word(&view->table->lock); }

void kernel_object_table_format(KernelObjectTable *table) {
    memset(table, 0, sizeof(*table));
    table->records_used = 1; // record 0 is "none"
}

void kernel_objects_attach(KernelObjects *view, KernelObjectTable *table, KernelProcessTable *processes) {
    *view = (KernelObjects){.table = table, .processes = processes};
}

// The live record `id` names, or NULL.
static KernelObjectRecord *record_of(KernelObjectTable *table, KernelObjectId id) {
    if (!id.index || id.index >= table->records_used) return NULL;
    KernelObjectRecord *record = &table->records[id.index];
    return (record->holds || record->inflight) && record->generation == id.generation ? record : NULL;
}

static KernelObjectId id_of(KernelObjectTable *table, const KernelObjectRecord *record) {
    return (KernelObjectId){(uint32_t)(record - table->records), record->generation};
}

// The hold of `pid` on record `index`, with the link that leads to it in *link.
static KernelObjectHold *hold_of(KernelObjectTable *table, uint32_t index, int32_t pid, uint32_t **link) {
    for (uint32_t *at = &table->records[index].holds; *at; at = &table->holds[*at - 1].next) {
        if (table->holds[*at - 1].pid != pid) continue;
        if (link) *link = at;
        return &table->holds[*at - 1];
    }
    return NULL;
}

static void free_record(KernelObjectTable *table, KernelObjectRecord *record) {
    uint32_t generation = record->generation;
    *record = (KernelObjectRecord){.generation = generation, .next_free = table->free_record};
    table->free_record = (uint32_t)(record - table->records) + 1;
}

static int unique_kind(unsigned kind) {
    return kind == KERNEL_OBJECT_ANONYMOUS || kind == KERNEL_OBJECT_TMPFS_DESCRIPTION ||
           kind == KERNEL_OBJECT_HOST_DESCRIPTION || kind == KERNEL_OBJECT_EVENT ||
           kind == KERNEL_OBJECT_FIFO_END || kind == KERNEL_OBJECT_TMPFS_FIFO_END ||
           kind == KERNEL_OBJECT_NETLINK || kind == KERNEL_OBJECT_HOST_FIFO_END ||
           kind == KERNEL_OBJECT_PTY_END;
}

// Only stable keys enter this chain. Use slot numbers so every process
// sees the same index even if it maps the shared table elsewhere.
static size_t key_bucket(unsigned kind, uint64_t a, uint64_t b) {
    uint64_t x = (a + kind) * UINT64_C(0x9e3779b97f4a7c15) + b;
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    return (x ^ (x >> 27)) % KERNEL_OBJECTS;
}

static void unlink_key(KernelObjectTable *table, KernelObjectRecord *record) {
    if (unique_kind(record->kind)) return;
    size_t bucket = key_bucket(record->kind, record->key[0], record->key[1]);
    uint32_t *link = &table->key_heads[bucket];
    while (*link && &table->records[*link] != record) link = &table->records[*link].next_key;
    if (*link) *link = record->next_key;
}

static int retire_if_unheld(KernelObjectTable *table, KernelObjectRecord *record) {
    if (record->holds || record->inflight) return 0;
    unlink_key(table, record);
    if (record->kind == KERNEL_OBJECT_TMPFS_DESCRIPTION || record->kind == KERNEL_OBJECT_TMPFS_FIFO_END) {
        // A reaper can run in the broker, which must keep answering workers' requests while
        // they hold the tmpfs lock. Queue the backing references for a worker to release.
        record->next_free = atomic_load(&table->retired_descriptions);
        atomic_store(&table->retired_descriptions, (uint32_t)(record - table->records) + 1);
    } else if (record->kind == KERNEL_OBJECT_DARWIN_SURFACE || record->kind == KERNEL_OBJECT_DARWIN_MEMORY) {
        record->next_free = atomic_load_explicit(&table->retired_darwin_backings, memory_order_relaxed);
        atomic_store_explicit(&table->retired_darwin_backings, (uint32_t)(record - table->records) + 1,
                              memory_order_release);
    } else {
        free_record(table, record);
    }
    return 1;
}

static inline uint32_t pid_bucket(int32_t pid) {
    return (uint32_t)pid & (KERNEL_OBJECT_PID_BUCKETS - 1);
}

static void pid_link(KernelObjectTable *table, uint32_t slot, int32_t pid) {
    uint32_t b = pid_bucket(pid);
    uint32_t head = table->pid_heads[b];
    KernelObjectHold *hold = &table->holds[slot];
    hold->pid_prev = 0;
    hold->pid_next = head;
    if (head) table->holds[head - 1].pid_prev = slot + 1;
    table->pid_heads[b] = slot + 1;
}

static void pid_unlink(KernelObjectTable *table, uint32_t slot) {
    KernelObjectHold *hold = &table->holds[slot];
    if (hold->pid_prev) table->holds[hold->pid_prev - 1].pid_next = hold->pid_next;
    else table->pid_heads[pid_bucket(hold->pid)] = hold->pid_next;
    if (hold->pid_next) table->holds[hold->pid_next - 1].pid_prev = hold->pid_prev;
    hold->pid_prev = hold->pid_next = 0;
}

static int unlink_hold(KernelObjectTable *table, uint32_t *link) {
    uint32_t index = *link - 1;
    KernelObjectHold *hold = &table->holds[index];
    KernelObjectRecord *record = &table->records[hold->object];
    *link = hold->next;
    pid_unlink(table, index);
    record->local_holders -= hold->local_only;
    *hold = (KernelObjectHold){.next = table->free_hold};
    table->free_hold = index + 1;
    return retire_if_unheld(table, record);
}

static KernelObjectHold *ensure_hold(KernelObjectTable *table, uint32_t index, int32_t pid) {
    KernelObjectHold *hold = hold_of(table, index, pid, NULL);
    if (hold) return hold;
    uint32_t slot;
    if (table->free_hold) {
        slot = table->free_hold - 1;
        table->free_hold = table->holds[slot].next;
    } else if (table->holds_used < KERNEL_OBJECT_HOLDS) {
        slot = table->holds_used++;
    } else {
        return NULL;
    }
    KernelObjectRecord *record = &table->records[index];
    table->holds[slot] = (KernelObjectHold){.object = index, .pid = pid, .next = record->holds};
    record->holds = slot + 1;
    pid_link(table, slot, pid);
    return &table->holds[slot];
}

static int add_hold(KernelObjectTable *table, uint32_t index, int32_t pid) {
    KernelObjectHold *hold = ensure_hold(table, index, pid);
    if (!hold) return -LINUX_ENOMEM;
    hold->opened = 1;
    return 0;
}

static KernelObjectRecord *new_record(KernelObjectTable *table, const KernelObjectKey *key) {
    uint32_t index;
    if (table->free_record) {
        index = table->free_record - 1;
        table->free_record = table->records[index].next_free;
    } else if (table->records_used < KERNEL_OBJECTS) {
        index = table->records_used++;
    } else {
        return NULL;
    }
    KernelObjectRecord *record = &table->records[index];
    uint32_t generation = record->generation + 1;
    *record = (KernelObjectRecord){.kind = key->kind, .generation = generation ? generation : 1,
                                   .key = {key->key[0], key->key[1]}};
    if (key->kind == KERNEL_OBJECT_HOST_DESCRIPTION) {
        atomic_init(&record->status.lock, 0);
        atomic_init(&record->status.flags, (uint32_t)key->key[0]);
        atomic_init(&record->status.identity, key->key[1]);
    }
    return record;
}

static KernelObjectRecord *find(KernelObjectTable *table, const KernelObjectKey *key) {
    if (unique_kind(key->kind)) return NULL;
    size_t bucket = key_bucket(key->kind, key->key[0], key->key[1]), probes = 0;
    for (uint32_t index = table->key_heads[bucket]; index; index = table->records[index].next_key) {
        KernelObjectRecord *record = &table->records[index];
        ++probes;
        if (record->kind == key->kind && record->key[0] == key->key[0] && record->key[1] == key->key[1]) {
            mm_measure(MM_OBJECT_KEY, table->records_used - 1, probes, 0);
            return record;
        }
    }
    mm_measure(MM_OBJECT_KEY, table->records_used - 1, probes, 1);
    return NULL;
}

KernelObjectId kernel_object_lookup(KernelObjects *view, const KernelObjectKey *key) {
    lock(view);
    const KernelObjectRecord *record = find(view->table, key);
    KernelObjectId id = record ? id_of(view->table, record) : (KernelObjectId){0};
    unlock(view);
    return id;
}

int kernel_object_get(KernelObjects *view, const KernelObjectKey *key, KernelObjectId *out) {
    if (key->kind == KERNEL_OBJECT_NONE) return -LINUX_EINVAL;
    KernelObjectTable *table = view->table;
    lock(view);
    int unkeyed = unique_kind(key->kind);
    KernelObjectRecord *record = unkeyed ? NULL : find(table, key);
    int made = !record;
    if (made) record = new_record(table, key);
    int error = record ? add_hold(table, (uint32_t)(record - table->records), view->processes->self) : -LINUX_ENFILE;
    if (error && made && record) free_record(table, record);
    if (!error && made && !unkeyed) {
        size_t bucket = key_bucket(key->kind, key->key[0], key->key[1]);
        record->next_key = table->key_heads[bucket];
        table->key_heads[bucket] = (uint32_t)(record - table->records);
    }
    if (!error) *out = id_of(table, record);
    unlock(view);
    return error;
}

int kernel_description_status_create(KernelObjects *view, uint32_t flags, uint64_t identity, KernelObjectId *id,
                                     KernelDescriptionStatus **status) {
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_HOST_DESCRIPTION, .key = {flags, identity}};
    int error = kernel_object_get(view, &key, id);
    if (!error) *status = &view->table->records[id->index].status;
    return error;
}

KernelDescriptionStatus *kernel_description_status(KernelObjects *view, KernelObjectId id) {
    if (!view) return NULL;
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    KernelDescriptionStatus *status = NULL;
    if (record && record->kind == KERNEL_OBJECT_HOST_DESCRIPTION &&
        hold_of(view->table, id.index, view->processes->self, NULL))
        status = &record->status;
    unlock(view);
    return status;
}

int kernel_object_hold(KernelObjects *view, KernelObjectId id, int32_t pid, int release) {
    KernelObjectTable *table = view->table;
    lock(view);
    KernelObjectRecord *record = record_of(table, id);
    int error = record ? 0 : -LINUX_ESTALE;
    uint32_t *link;
    if (record && !release) error = add_hold(table, id.index, pid);
    else if (record) {
        KernelObjectHold *hold = hold_of(table, id.index, pid, &link);
        if (hold) {
            hold->opened = 0;
            hold->writable_mapping = 0;
            record->local_holders -= hold->local_only;
            hold->local_only = 0;
            if (!hold->receipts) unlink_hold(table, link);
        }
    }
    unlock(view);
    return error;
}

int kernel_object_inflight_take(KernelObjects *view, KernelObjectId id) {
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    int error = !record ? -LINUX_ESTALE : record->local_holders ? -LINUX_EOPNOTSUPP : 0;
    if (!error) ++record->inflight;
    unlock(view);
    return error;
}

int kernel_object_inflight_drop(KernelObjects *view, KernelObjectId id) {
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    int retired = 0;
    if (record && record->inflight) {
        --record->inflight;
        retired = retire_if_unheld(view->table, record);
    }
    unlock(view);
    return retired;
}

int kernel_object_receipt_take(KernelObjects *view, KernelObjectId id) {
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    KernelObjectHold *hold = record && record->inflight ? ensure_hold(view->table, id.index, view->processes->self)
                                                        : NULL;
    if (hold) ++hold->receipts;
    unlock(view);
    return hold ? 0 : -LINUX_ENOMEM;
}

int kernel_object_darwin_memory_reference(KernelObjects *view, KernelObjectId id) {
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    KernelObjectHold *hold = record &&
        (record->kind == KERNEL_OBJECT_DARWIN_SURFACE || record->kind == KERNEL_OBJECT_DARWIN_MEMORY ||
         record->kind == KERNEL_OBJECT_DARWIN_FILEPORT) ?
        hold_of(view->table, id.index, view->processes->self, NULL) : NULL;
    int error = !hold ? -LINUX_ESTALE : hold->receipts == UINT32_MAX ? -LINUX_ENOSPC : 0;
    if (!error) ++hold->receipts;
    unlock(view);
    return error;
}

int kernel_object_darwin_backing_attach(KernelObjects *view, KernelObjectId id) {
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    KernelObjectHold *hold = record &&
        (record->kind == KERNEL_OBJECT_DARWIN_SURFACE || record->kind == KERNEL_OBJECT_DARWIN_MEMORY ||
         record->kind == KERNEL_OBJECT_DARWIN_FILEPORT) ?
        ensure_hold(view->table, id.index, view->processes->self) : NULL;
    int error = !hold ? -LINUX_ESTALE : hold->receipts == UINT32_MAX ? -LINUX_ENOSPC : 0;
    if (!error) ++hold->receipts;
    unlock(view);
    return error;
}

int kernel_object_receipt_drop(KernelObjects *view, KernelObjectId id) {
    lock(view);
    uint32_t *link;
    KernelObjectHold *hold = record_of(view->table, id) ? hold_of(view->table, id.index, view->processes->self, &link)
                                                       : NULL;
    int retired = 0;
    if (hold && hold->receipts && !--hold->receipts && !hold->opened) retired = unlink_hold(view->table, link);
    unlock(view);
    return retired;
}

int kernel_object_local_only(KernelObjects *view, KernelObjectId id, int32_t pid, int local) {
    KernelObjectTable *table = view->table;
    lock(view);
    KernelObjectRecord *record = record_of(table, id);
    KernelObjectHold *hold = record ? hold_of(table, id.index, pid, NULL) : NULL;
    int error = hold && hold->opened ? 0 : -LINUX_ESTALE;
    if (!error && hold->local_only != local) {
        if (local) {
            if (record->inflight || record->right_installed) error = -LINUX_EOPNOTSUPP;
            for (uint32_t at = record->holds; at && !error; at = table->holds[at - 1].next)
                if (table->holds[at - 1].receipts) error = -LINUX_EOPNOTSUPP;
        }
        if (!error) {
            record->local_holders += local - hold->local_only;
            hold->local_only = (uint8_t)local;
        }
    }
    unlock(view);
    return error;
}

void kernel_object_right_installed(KernelObjects *view, KernelObjectId id) {
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    if (record) record->right_installed = 1;
    unlock(view);
}

int kernel_object_held(KernelObjects *view, KernelObjectId id, int32_t pid) {
    lock(view);
    int held = record_of(view->table, id) && hold_of(view->table, id.index, pid, NULL);
    unlock(view);
    return held;
}

int kernel_object_live(KernelObjects *view, KernelObjectId id) {
    lock(view);
    int live = record_of(view->table, id) != NULL;
    unlock(view);
    return live;
}

int kernel_object_set_slot(KernelObjects *view, KernelObjectId id, uint32_t slot) {
    if (!view) return -LINUX_ESTALE;
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    if (record) record->payload_slot = slot;
    unlock(view);
    return record ? 0 : -LINUX_ESTALE;
}

uint32_t kernel_object_slot(KernelObjects *view, KernelObjectId id) {
    if (!view) return 0;
    lock(view);
    const KernelObjectRecord *record = record_of(view->table, id);
    uint32_t slot = record ? record->payload_slot : 0;
    unlock(view);
    return slot;
}

int kernel_object_set_aux_slot(KernelObjects *view, KernelObjectId id, uint32_t slot) {
    if (!view) return -LINUX_ESTALE;
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    if (record) record->aux_slot = slot;
    unlock(view);
    return record ? 0 : -LINUX_ESTALE;
}

uint32_t kernel_object_aux_slot(KernelObjects *view, KernelObjectId id) {
    if (!view) return 0;
    lock(view);
    const KernelObjectRecord *record = record_of(view->table, id);
    uint32_t slot = record ? record->aux_slot : 0;
    unlock(view);
    return slot;
}

int kernel_object_exclusive(KernelObjects *view, KernelObjectId id) {
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    int exclusive = 0;
    if (record && record->holds && !record->inflight) {
        const KernelObjectHold *hold = &view->table->holds[record->holds - 1];
        exclusive = !hold->next && !hold->receipts && hold->opened && hold->pid == view->processes->self;
    }
    unlock(view);
    return exclusive;
}

KernelObjectId kernel_object_take_retired_description(KernelObjects *view, uint32_t *aux_slot_out) {
    if (aux_slot_out) *aux_slot_out = 0;
    KernelObjectTable *table = view->table;
    if (!atomic_load(&table->retired_descriptions)) return (KernelObjectId){0};
    lock(view);
    uint32_t head = atomic_load(&table->retired_descriptions);
    KernelObjectId id = {0};
    if (head) {
        KernelObjectRecord *record = &table->records[head - 1];
        id = id_of(table, record);
        if (aux_slot_out) *aux_slot_out = record->aux_slot;
        atomic_store(&table->retired_descriptions, record->next_free);
        free_record(table, record);
    }
    unlock(view);
    return id;
}

int64_t kernel_object_take_retired_darwin_backing(KernelObjects *view) {
    if (!view) return 0;
    KernelObjectTable *table = view->table;
    if (!atomic_load_explicit(&table->retired_darwin_backings, memory_order_acquire)) return 0;
    lock(view);
    uint32_t head = atomic_load_explicit(&table->retired_darwin_backings, memory_order_relaxed);
    int64_t backing = 0;
    if (head) {
        KernelObjectRecord *record = &table->records[head - 1];
        backing = (int64_t)record->key[0];
        atomic_store_explicit(&table->retired_darwin_backings, record->next_free, memory_order_release);
        free_record(table, record);
    }
    unlock(view);
    return backing;
}

void kernel_object_put(KernelObjects *view, KernelObjectId id) {
    if (view && kernel_object_valid(id)) kernel_object_hold(view, id, view->processes->self, 1);
}

int kernel_object_key(KernelObjects *view, KernelObjectId id, KernelObjectKey *out) {
    lock(view);
    const KernelObjectRecord *record = record_of(view->table, id);
    if (record) {
        *out = (KernelObjectKey){.kind = record->kind};
        if (record->kind != KERNEL_OBJECT_HOST_DESCRIPTION) {
            out->key[0] = record->key[0];
            out->key[1] = record->key[1];
        }
    }
    unlock(view);
    return record ? 0 : -LINUX_ESTALE;
}

int kernel_object_has_writable_mapping(KernelObjects *view, KernelObjectId id) {
    if (!kernel_object_valid(id)) return 0;
    lock(view);
    const KernelObjectRecord *record = record_of(view->table, id);
    int writable = 0;
    if (record && record->kind == KERNEL_OBJECT_TMPFS_NODE) {
        for (uint32_t at = record->holds; at && !writable; at = view->table->holds[at - 1].next)
            writable = view->table->holds[at - 1].writable_mapping;
    }
    unlock(view);
    return writable;
}

void kernel_objects_process_gone(KernelObjects *view, int32_t pid) {
    if (!view || pid <= 0) return;
    KernelObjectTable *table = view->table;
    lock(view);
    uint32_t at = table->pid_heads[pid_bucket(pid)];
    while (at) {
        uint32_t slot = at - 1;
        KernelObjectHold *hold = &table->holds[slot];
        uint32_t next = hold->pid_next;
        if (hold->pid == pid) {
            uint32_t *link = NULL;
            if (hold_of(table, hold->object, pid, &link)) unlink_hold(table, link);
        }
        at = next;
    }
    unlock(view);
}

// ---- The objects a memory maps ------------------------------------------------------------------

// Object references are per address space, not per VMA.
static void mapping_writable(KernelObjects *view, KernelObjectId id, int32_t pid, int writable) {
    lock(view);
    const KernelObjectRecord *record = record_of(view->table, id);
    if (record && record->kind == KERNEL_OBJECT_TMPFS_NODE) {
        KernelObjectHold *hold = hold_of(view->table, id.index, pid, NULL);
        if (hold) hold->writable_mapping = writable != 0;
    }
    unlock(view);
}

// A fork child's new hold of `id` takes its parent's System V attaches (fork copies the attached
// regions, as Linux's shm_open does for each copied vma).
static void fork_attaches(KernelObjects *view, KernelObjectId id, int32_t child) {
    lock(view);
    if (record_of(view->table, id)) {
        KernelObjectHold *parent = hold_of(view->table, id.index, view->processes->self, NULL);
        KernelObjectHold *hold = hold_of(view->table, id.index, child, NULL);
        if (parent && hold) hold->attaches = parent->attaches;
    }
    unlock(view);
}

void kernel_object_attach(KernelObjects *view, KernelObjectId id, int delta) {
    if (!view) return;
    lock(view);
    KernelObjectHold *hold = record_of(view->table, id) ? hold_of(view->table, id.index, view->processes->self, NULL)
                                                        : NULL;
    if (hold) hold->attaches = delta < 0 && hold->attaches < (uint32_t)-delta ? 0 : hold->attaches + (uint32_t)delta;
    unlock(view);
}

void kernel_objects_rename_holder(KernelObjects *view, int32_t from, int32_t to) {
    if (!view || from == to) return;
    lock(view);
    KernelObjectTable *table = view->table;
    uint32_t at = table->pid_heads[pid_bucket(from)];
    while (at) {
        uint32_t slot = at - 1;
        KernelObjectHold *old = &table->holds[slot];
        uint32_t next = old->pid_next;
        if (old->pid == from) {
            uint32_t obj = old->object;
            KernelObjectHold *kept = hold_of(table, obj, to, NULL);
            if (!kept) {
                pid_unlink(table, slot);
                old->pid = to;
                pid_link(table, slot, to);
            } else {
                // `to` holds it already: one hold, with what both had.
                kept->attaches += old->attaches;
                kept->opened |= old->opened;
                kept->writable_mapping |= old->writable_mapping;
                kept->receipts += old->receipts;
                uint32_t *link = NULL;
                if (hold_of(table, obj, from, &link)) unlink_hold(table, link);
            }
        }
        at = next;
    }
    unlock(view);
}

uint64_t kernel_object_attaches(KernelObjects *view, KernelObjectId id) {
    if (!view) return 0;
    uint64_t count = 0;
    lock(view);
    KernelObjectRecord *record = record_of(view->table, id);
    for (uint32_t hold = record ? record->holds : 0; hold; hold = view->table->holds[hold - 1].next)
        count += view->table->holds[hold - 1].attaches;
    unlock(view);
    return count;
}

int kernel_objects_fork(const GuestMemory *memory, int32_t child, int undo) {
    KernelObjects *view = memory->objects;
    if (!view) return 0;
    size_t cursor = 0;
    GuestObjectRefs refs;
    while (guest_next_object(memory, &cursor, &refs)) {
        if (!refs.inherited) continue;
        KernelObjectId id = refs.id;
        int error = kernel_object_hold(view, id, child, undo);
        if (error == -LINUX_ESTALE) continue; // nobody holds it: neither will the child
        if (error && !undo) {
            kernel_objects_fork(memory, child, 1);
            return error;
        }
        if (!undo) {
            mapping_writable(view, id, child, refs.inherited_writable != 0);
            fork_attaches(view, id, child);
        }
    }
    return 0;
}

static void lock_mappings(KernelObjects *view) {
    while (atomic_exchange_explicit(&view->mappings_lock, 1, memory_order_acquire)) {}
}

static void unlock_mappings(KernelObjects *view) { atomic_store_explicit(&view->mappings_lock, 0, memory_order_release); }

// A dense vector and a bucket directory share one allocation. Bucket
// heads are independent of the item stored at the same index. All
// memories of an ID share a bucket so the last unmap can check its peers.
static size_t *mapping_head(KernelObjects *view, KernelObjectId id) {
    return &view->mappings[id.index & (view->mapping_capacity - 1)].head;
}

static void link_mapping(KernelObjects *view, size_t i) {
    KernelObjectMapping *m = &view->mappings[i];
    size_t *head = mapping_head(view, m->id);
    m->next = *head;
    *head = i + 1;
}

static int grow_mappings(KernelObjects *view) {
    size_t capacity = view->mapping_capacity ? 2 * view->mapping_capacity : 16;
    if (capacity > SIZE_MAX / sizeof(*view->mappings)) return 0;
    KernelObjectMapping *grown = realloc(view->mappings, capacity * sizeof(*grown));
    if (!grown) return 0;
    view->mappings = grown;
    view->mapping_capacity = capacity;
    for (size_t i = 0; i < capacity; ++i) grown[i].head = 0;
    assert(view->mapping_count <= capacity); // it grows before it is full
    for (size_t i = 0; i < view->mapping_count; ++i) link_mapping(view, i);
    return 1;
}

static void remove_mapping(KernelObjects *view, size_t *link) {
    size_t i = *link - 1;
    KernelObjectMapping *slot = &view->mappings[i];
    *link = slot->next;
    size_t last = --view->mapping_count;
    if (last == i) return;
    KernelObjectMapping *moved = &view->mappings[last];
    size_t *from = mapping_head(view, moved->id);
    while (*from != last + 1) from = &view->mappings[*from - 1].next;
    *from = i + 1;
    size_t head = slot->head;
    *slot = *moved;
    slot->head = head;
}

static KernelObjectMapping *mapping_of(KernelObjects *view, const GuestMemory *memory, KernelObjectId id) {
    if (!view->mapping_capacity) return NULL;
    for (size_t at = *mapping_head(view, id); at;) {
        KernelObjectMapping *m = &view->mappings[at - 1];
        if (m->memory == memory && kernel_object_same(m->id, id)) return m;
        at = m->next;
    }
    return NULL;
}

int kernel_mapping_reserve(const GuestMemory *memory, KernelObjectId id) {
    KernelObjects *view = memory->objects;
    int result = 0;
    lock_mappings(view);
    if (!mapping_of(view, memory, id)) {
        if (view->mapping_count + view->mapping_reserved == view->mapping_capacity && !grow_mappings(view)) {
            result = -LINUX_ENOMEM;
        } else {
            ++view->mapping_reserved;
            result = 1;
        }
    }
    unlock_mappings(view);
    return result;
}

static void free_empty_mappings(KernelObjects *view) {
    if (view->mapping_count || view->mapping_reserved) return;
    free(view->mappings);
    view->mappings = NULL;
    view->mapping_capacity = 0;
}

void kernel_mapping_finish(const GuestMemory *memory, KernelObjectId id, unsigned permissions,
                           int reserved, int committed) {
    KernelObjects *view = memory->objects;
    int writable = !(permissions & GUEST_SHARED_NO_WRITE);
    lock_mappings(view);
    if (reserved) --view->mapping_reserved;
    if (committed) {
        // A peer can move slots while the host callback runs, but only
        // the MM writer for this memory can add or remove this pair.
        if (reserved) {
            size_t i = view->mapping_count++;
            KernelObjectMapping *m = &view->mappings[i];
            m->memory = memory;
            m->id = id;
            m->writable = writable;
            link_mapping(view, i);
        } else if (writable) {
            mapping_of(view, memory, id)->writable = 1;
        }
        if (writable) mapping_writable(view, id, view->processes->self, 1);
    } else free_empty_mappings(view);
    unlock_mappings(view);
}

void kernel_object_mapping_added(const GuestMemory *memory, KernelObjectId id, unsigned permissions) {
    if (memory->objects && kernel_object_valid(id) && !(permissions & GUEST_SHARED_NO_WRITE))
        mapping_writable(memory->objects, id, memory->objects->processes->self, 1);
}

static void refresh_mapping(const GuestMemory *memory, GuestObjectRefs refs) {
    KernelObjects *view = memory->objects;
    int kept = refs.count != 0, writable = refs.writable != 0;
    lock_mappings(view);
    size_t *remove = NULL;
    if (view->mapping_capacity) {
        for (size_t *link = mapping_head(view, refs.id); *link;) {
            KernelObjectMapping *m = &view->mappings[*link - 1];
            if (kernel_object_same(m->id, refs.id)) {
                if (m->memory != memory) {
                    kept = 1;
                    writable |= m->writable;
                } else if (refs.count) m->writable = refs.writable != 0;
                else remove = link;
            }
            link = &m->next;
        }
    }
    if (remove) {
        remove_mapping(view, remove);
        free_empty_mappings(view);
    }
    if (kept) mapping_writable(view, refs.id, view->processes->self, writable);
    else kernel_object_put(view, refs.id);
    unlock_mappings(view);
}

void kernel_objects_forget(GuestMemory *memory) {
    if (!memory->objects) return;
    size_t cursor = 0;
    GuestObjectRefs refs;
    while (guest_next_object(memory, &cursor, &refs))
        refresh_mapping(memory, (GuestObjectRefs){.id = refs.id});
}

void kernel_objects_unlisted(GuestMemory *memory, KernelObjectId id) {
    if (!memory->objects || !kernel_object_valid(id)) return;
    refresh_mapping(memory, guest_object_refs(memory, id));
}
