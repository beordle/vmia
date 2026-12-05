// Kernel objects with an identity across the processes of an instance (core/instance/object.h).

#include "object.h"
#include "../errno_map.h"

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
    return record->kind != KERNEL_OBJECT_NONE && record->generation == id.generation ? record : NULL;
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

// Takes the hold at *link off its record; the record goes when it was the last.
static void unlink_hold(KernelObjectTable *table, uint32_t *link) {
    uint32_t index = *link - 1;
    KernelObjectHold *hold = &table->holds[index];
    KernelObjectRecord *record = &table->records[hold->object];
    *link = hold->next;
    *hold = (KernelObjectHold){.next = table->free_hold};
    table->free_hold = index + 1;
    if (!record->holds && !record->pins) free_record(table, record);
}

// Process `pid` holds record `index` (once). 0 or -ENOMEM.
static int add_hold(KernelObjectTable *table, uint32_t index, int32_t pid) {
    if (hold_of(table, index, pid, NULL)) return 0;
    uint32_t slot;
    if (table->free_hold) {
        slot = table->free_hold - 1;
        table->free_hold = table->holds[slot].next;
    } else if (table->holds_used < KERNEL_OBJECT_HOLDS) {
        slot = table->holds_used++;
    } else {
        return -LINUX_ENOMEM;
    }
    KernelObjectRecord *record = &table->records[index];
    table->holds[slot] = (KernelObjectHold){.object = index, .pid = pid, .next = record->holds};
    record->holds = slot + 1;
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
    return record;
}

static KernelObjectRecord *find(KernelObjectTable *table, const KernelObjectKey *key) {
    for (uint32_t index = 1; index < table->records_used; ++index) {
        KernelObjectRecord *record = &table->records[index];
        if (record->kind == key->kind && record->key[0] == key->key[0] && record->key[1] == key->key[1])
            return record;
    }
    return NULL;
}

int kernel_object_get(KernelObjects *view, const KernelObjectKey *key, KernelObjectId *out) {
    if (key->kind == KERNEL_OBJECT_NONE) return -LINUX_EINVAL;
    KernelObjectTable *table = view->table;
    lock(view);
    int keyless = key->kind == KERNEL_OBJECT_ANONYMOUS || key->kind == KERNEL_OBJECT_DESCRIPTION;
    KernelObjectRecord *record = keyless ? NULL : find(table, key);
    int made = !record;
    if (made) record = new_record(table, key);
    int error = record ? add_hold(table, (uint32_t)(record - table->records), view->processes->self) : -LINUX_ENFILE;
    if (error && made && record) free_record(table, record);
    if (!error) *out = id_of(table, record);
    unlock(view);
    return error;
}

int kernel_object_hold(KernelObjects *view, KernelObjectId id, int32_t pid, int release) {
    KernelObjectTable *table = view->table;
    lock(view);
    KernelObjectRecord *record = record_of(table, id);
    int error = record ? 0 : -LINUX_ESTALE;
    uint32_t *link;
    if (record && !release) error = add_hold(table, id.index, pid);
    else if (record && hold_of(table, id.index, pid, &link)) unlink_hold(table, link);
    unlock(view);
    return error;
}

int kernel_object_pin(KernelObjects *view, KernelObjectId id, int delta) {
    KernelObjectTable *table = view->table;
    lock(view);
    KernelObjectRecord *record = record_of(table, id);
    if (record && delta > 0) {
        ++record->pins;
    } else if (record && record->pins) {
        if (!--record->pins && !record->holds) free_record(table, record);
    }
    unlock(view);
    return record ? 0 : -LINUX_ESTALE;
}

void kernel_object_put(KernelObjects *view, KernelObjectId id) {
    if (view && kernel_object_valid(id)) kernel_object_hold(view, id, view->processes->self, 1);
}

int kernel_object_key(KernelObjects *view, KernelObjectId id, KernelObjectKey *out) {
    lock(view);
    const KernelObjectRecord *record = record_of(view->table, id);
    if (record) *out = (KernelObjectKey){.kind = record->kind, .key = {record->key[0], record->key[1]}};
    unlock(view);
    return record ? 0 : -LINUX_ESTALE;
}

void kernel_objects_process_gone(KernelObjects *view, int32_t pid) {
    if (!view || pid <= 0) return;
    KernelObjectTable *table = view->table;
    lock(view);
    for (uint32_t index = 1; index < table->records_used; ++index) {
        uint32_t *link;
        if (table->records[index].kind != KERNEL_OBJECT_NONE && hold_of(table, index, pid, &link))
            unlink_hold(table, link);
    }
    unlock(view);
}

// ---- The objects a memory maps ------------------------------------------------------------------

// Whether region `index` of `memory` is the first to name its object (each object once).
static int first_of_object(const GuestMemory *memory, size_t index) {
    KernelObjectId id = memory->regions[index].object;
    if (!kernel_object_valid(id)) return 0;
    for (size_t before = 0; before < index; ++before)
        if (kernel_object_same(memory->regions[before].object, id)) return 0;
    return 1;
}

int kernel_objects_fork(const GuestMemory *memory, int32_t child, int undo) {
    KernelObjects *view = memory->objects;
    if (!view) return 0;
    for (size_t index = 0; index < memory->region_count; ++index) {
        // A region of an object the child does not have counts only when another has it too.
        if (!first_of_object(memory, index)) continue;
        int kept = 0;
        for (size_t other = index; other < memory->region_count && !kept; ++other)
            kept = kernel_object_same(memory->regions[other].object, memory->regions[index].object) &&
                   !(memory->regions[other].permissions & GUEST_DONTFORK);
        if (!kept) continue;
        int error = kernel_object_hold(view, memory->regions[index].object, child, undo);
        if (error == -LINUX_ESTALE) continue; // nobody holds it: neither will the child
        if (error && !undo) {
            kernel_objects_fork(memory, child, 1);
            return error;
        }
    }
    return 0;
}

void kernel_objects_forget(GuestMemory *memory) {
    for (size_t index = 0; index < memory->region_count; ++index)
        if (first_of_object(memory, index)) kernel_object_put(memory->objects, memory->regions[index].object);
}

void kernel_objects_unlisted(GuestMemory *memory, KernelObjectId id) {
    if (!memory->objects || !kernel_object_valid(id)) return;
    for (size_t index = 0; index < memory->region_count; ++index)
        if (kernel_object_same(memory->regions[index].object, id)) return;
    kernel_object_put(memory->objects, id);
}
