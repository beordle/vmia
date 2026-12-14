#include "core/mm/gap_tree.h"
#include "core/instance/record_mm.h"

#include <assert.h>
#include <stdlib.h>

// A private file and an instance object can both back the same region.
// Keep separate entries. No extra holds: removed VMAs keep their files
// alive until both indexes and the new region layout are published.
typedef struct {
    MmFile *file;
    GuestObjectRefs refs;
} Entry;

typedef struct MmRegionRefs {
    size_t used, capacity;
    Entry entries[];
} MmRegionRefs;

static int indexed(const GuestMemory *memory) {
    return memory->region_root && !(memory->regions_indexed & REGION_REFS_MISSING);
}

static size_t hash_pair(uint64_t a, uint64_t b) {
    uint64_t x = a * UINT64_C(0x9e3779b97f4a7c15) + b;
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return (size_t)(x ^ (x >> 31));
}

static size_t hash_entry(const Entry *e) {
    if (e->file) return hash_pair(e->file->identity[0], e->file->identity[1]);
    return hash_pair(e->refs.id.index, e->refs.id.generation);
}

static Entry *slot(MmRegionRefs *table, const Entry *key, size_t *probes) {
    size_t mask = table->capacity - 1;
    for (size_t i = hash_entry(key) & mask;; i = (i + 1) & mask) {
        Entry *e = &table->entries[i];
        if (probes) ++*probes;
        if (!e->refs.count || (key->file == e->file && kernel_object_same(key->refs.id, e->refs.id))) return e;
    }
}

static int grow(GuestMemory *memory) {
    MmRegionRefs *old = memory->region_refs;
    size_t capacity = old ? old->capacity * 2 : 16;
    if (capacity > (SIZE_MAX - sizeof(*old)) / sizeof(Entry)) return 0;
    MmRegionRefs *table = calloc(1, sizeof(*table) + capacity * sizeof(Entry));
    if (!table) return 0;
    table->capacity = capacity;
    if (old) {
        table->used = old->used;
        for (size_t i = 0; i < old->capacity; ++i) {
            Entry *e = &old->entries[i];
            if (e->refs.count) *slot(table, e, NULL) = *e;
        }
        free(old);
    }
    memory->region_refs = table;
    return 1;
}

// Close a linear-probing cluster without tombstones. Move an entry only
// if its probe path crosses the vacancy, including across the array end.
static void erase(MmRegionRefs *table, Entry *e) {
    size_t mask = table->capacity - 1, hole = (size_t)(e - table->entries);
    for (size_t i = (hole + 1) & mask; table->entries[i].refs.count; i = (i + 1) & mask) {
        size_t home = hash_entry(&table->entries[i]) & mask;
        if (((hole - home) & mask) < ((i - home) & mask)) {
            table->entries[hole] = table->entries[i];
            hole = i;
        }
    }
    table->entries[hole] = (Entry){0};
    --table->used;
}

static void account(GuestObjectRefs *refs, unsigned perms, int delta) {
    int writable = !(perms & GUEST_SHARED_NO_WRITE);
    refs->count += delta;
    if (writable) refs->writable += delta;
    if (!(perms & GUEST_DONTFORK)) {
        refs->inherited += delta;
        if (writable) refs->inherited_writable += delta;
    }
}

static int change(GuestMemory *memory, Entry key, unsigned perms, int delta) {
    MmRegionRefs *table = memory->region_refs;
    Entry *entry = table ? slot(table, &key, NULL) : NULL;
    assert(!table || entry); // a table is at most half full: slot finds the key or a free entry
    if (!entry || !entry->refs.count) {
        if (delta < 0) return 0;
        if (!table || table->used >= table->capacity / 2) {
            if (!grow(memory)) return 0;
            table = memory->region_refs;
            entry = slot(table, &key, NULL);
        }
        *entry = key;
        ++table->used;
    }
    account(&entry->refs, perms, delta);
    if (!entry->refs.count) erase(table, entry);
    return 1;
}

static int adjust(GuestMemory *memory, const MmGapNode *node, int delta) {
    for (; node; node = node->next) {
        const GuestRegion *r = &node->region;
        if (r->file && (r->file->identity[0] || r->file->identity[1]) &&
            !change(memory, (Entry){.file = r->file}, r->permissions, delta)) return 0;
        if (kernel_object_valid(r->object) &&
            !change(memory, (Entry){.refs.id = r->object}, r->permissions, delta)) return 0;
    }
    return 1;
}

void mm_edit_refs(GuestMemory *memory, const MmGapNode *removed, const MmGapNode *added) {
    if (memory->regions_indexed & REGION_REFS_MISSING) return;
    if (!adjust(memory, removed, -1) || !adjust(memory, added, 1)) {
        // Optional allocation after host commit must never fail the edit
        // or leave a partially updated index visible.
        memory->regions_indexed |= REGION_REFS_MISSING;
    } else if (!memory->region_refs || memory->region_refs->used) return;
    free(memory->region_refs);
    memory->region_refs = NULL;
}

static int same_file(const MmFile *file, const uint64_t id[2], void (*drop)(int64_t)) {
    return file && file->drop == drop && file->identity[0] == id[0] && file->identity[1] == id[1];
}

MmFile *mm_find_file(const GuestMemory *memory, const uint64_t identity[2], void (*drop)(int64_t)) {
    MmFile *file = NULL;
    size_t probes = 0;
    MmRegionRefs *table = memory->region_refs;
    if (!indexed(memory)) {
        for (const GuestRegion *p = guest_region_next(memory, NULL); p; p = guest_region_next(memory, p)) {
            ++probes;
            if (same_file(p->file, identity, drop)) {
                file = p->file;
                break;
            }
        }
    } else if (table) {
        size_t mask = table->capacity - 1;
        for (size_t i = hash_pair(identity[0], identity[1]) & mask;; i = (i + 1) & mask) {
            const Entry *e = &table->entries[i];
            ++probes;
            if (!e->refs.count) break;
            if (same_file(e->file, identity, drop)) {
                file = e->file;
                break;
            }
        }
    }
    mm_measure(MM_FILE_REF, memory->region_count, probes, !file);
    return file;
}

GuestObjectRefs guest_object_refs(const GuestMemory *memory, KernelObjectId id) {
    GuestObjectRefs refs = {.id = id};
    size_t probes = 0;
    if (!indexed(memory)) {
        for (const GuestRegion *p = guest_region_next(memory, NULL); p; p = guest_region_next(memory, p)) {
            ++probes;
            if (kernel_object_same(id, p->object)) account(&refs, p->permissions, 1);
        }
    } else if (memory->region_refs) {
        const Entry *e = slot(memory->region_refs, &(Entry){.refs.id = id}, &probes);
        if (e->refs.count) refs = e->refs;
    }
    mm_measure(MM_OBJECT_REF, memory->region_count, probes, !refs.count);
    return refs;
}

int guest_next_object(const GuestMemory *memory, size_t *cursor, GuestObjectRefs *refs) {
    if (indexed(memory)) {
        const MmRegionRefs *table = memory->region_refs;
        while (table && *cursor < table->capacity) {
            const Entry *e = &table->entries[(*cursor)++];
            if (!e->refs.count || e->file) continue;
            *refs = e->refs;
            return 1;
        }
        return 0;
    }
    while (*cursor < memory->region_count) {
        size_t i = (*cursor)++, first = 0;
        KernelObjectId id = guest_region_at(memory, i)->object;
        if (!kernel_object_valid(id)) continue;
        while (first < i && !kernel_object_same(id, guest_region_at(memory, first)->object)) ++first;
        if (first != i) continue;
        *refs = guest_object_refs(memory, id);
        return 1;
    }
    return 0;
}
