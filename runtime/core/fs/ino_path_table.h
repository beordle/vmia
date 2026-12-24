#ifndef ELF_RUNTIME_CORE_FS_INO_PATH_TABLE_H
#define ELF_RUNTIME_CORE_FS_INO_PATH_TABLE_H

#include "core/host_sync.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Thread-safe, auto-growing hash table mapping a non-zero 64-bit file number (inode) to its
// last-seen absolute guest path. Used when the host OS has no kernel inode-to-path call
// (e.g. Darwin fsgetpath on Linux, Windows, and WebAssembly).
enum {
    KERNEL_INO_PATH_INIT_CAP = 64,
    KERNEL_INO_PATH_MAX_CAP = 65536,
};

typedef struct {
    uint64_t number;
    char *path; // NULL: empty slot
} KernelInoPathEntry;

typedef struct {
    KernelMutex lock;
    KernelInoPathEntry *entries;
    size_t capacity; // 0 or power of two
    size_t count;
    size_t evict_cursor;
} KernelInoPathTable;

static inline size_t kernel_ino_path_hash(uint64_t x) {
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return (size_t)x;
}

static inline void kernel_ino_path_table_init(KernelInoPathTable *table) {
    memset(table, 0, sizeof(*table));
    kernel_mutex_init(&table->lock);
}

static inline void kernel_ino_path_table_destroy(KernelInoPathTable *table) {
    if (!table) return;
    for (size_t i = 0; i < table->capacity; ++i) free(table->entries[i].path);
    free(table->entries);
    table->entries = NULL;
    table->capacity = 0;
    table->count = 0;
    kernel_mutex_destroy(&table->lock);
}

static inline int kernel_ino_path_table_grow(KernelInoPathTable *table, size_t new_cap) {
    KernelInoPathEntry *grown = calloc(new_cap, sizeof(*grown));
    if (!grown) return -1;
    const size_t mask = new_cap - 1;
    for (size_t i = 0; i < table->capacity; ++i) {
        if (!table->entries[i].path) continue;
        size_t slot = kernel_ino_path_hash(table->entries[i].number) & mask;
        while (grown[slot].path) slot = (slot + 1) & mask;
        grown[slot] = table->entries[i];
    }
    free(table->entries);
    table->entries = grown;
    table->capacity = new_cap;
    return 0;
}

// The slot of `number`, or the empty one that ends its probing. The table is never full.
static inline size_t kernel_ino_path_table_slot(const KernelInoPathTable *table, uint64_t number) {
    const size_t mask = table->capacity - 1;
    size_t slot = kernel_ino_path_hash(number) & mask;
    while (table->entries[slot].path && table->entries[slot].number != number) slot = (slot + 1) & mask;
    return slot;
}

// Empties `hole`, and moves back the entries after it whose probing passed it.
static inline void kernel_ino_path_table_remove(KernelInoPathTable *table, size_t hole) {
    const size_t mask = table->capacity - 1;
    free(table->entries[hole].path);
    for (size_t at = (hole + 1) & mask; table->entries[at].path; at = (at + 1) & mask) {
        const size_t home = kernel_ino_path_hash(table->entries[at].number) & mask;
        if (((at - home) & mask) < ((at - hole) & mask)) continue; // its probing starts after the hole
        table->entries[hole] = table->entries[at];
        hole = at;
    }
    table->entries[hole] = (KernelInoPathEntry){0};
    --table->count;
}

static inline void kernel_ino_path_table_put(KernelInoPathTable *table, uint64_t number, const char *path) {
    if (!table || !number || !path || path[0] != '/') return;
    char *copy = strdup(path);
    if (!copy) return;
    kernel_mutex_lock(&table->lock);
    if (table->capacity || !kernel_ino_path_table_grow(table, KERNEL_INO_PATH_INIT_CAP)) {
        size_t slot = kernel_ino_path_table_slot(table, number);
        if (!table->entries[slot].path && (table->count + 1) * 10 > table->capacity * 7) {
            // Room by growing; at the largest size, or without memory, by forgetting another.
            if (table->capacity >= KERNEL_INO_PATH_MAX_CAP ||
                kernel_ino_path_table_grow(table, table->capacity * 2)) {
                size_t victim = table->evict_cursor & (table->capacity - 1);
                while (!table->entries[victim].path) victim = (victim + 1) & (table->capacity - 1);
                kernel_ino_path_table_remove(table, victim);
                table->evict_cursor = victim + 1;
            }
            slot = kernel_ino_path_table_slot(table, number);
        }
        char *old = table->entries[slot].path;
        if (!old) ++table->count;
        table->entries[slot] = (KernelInoPathEntry){.number = number, .path = copy};
        copy = old;
    }
    kernel_mutex_unlock(&table->lock);
    free(copy);
}

// Copies the recorded NUL-terminated path for `number` into `out` (`cap` bytes).
// Returns bytes written (including NUL), 0 if not found, or -1 if `cap` is too small.
static inline int64_t kernel_ino_path_table_get(KernelInoPathTable *table, uint64_t number,
                                                char *out, size_t cap) {
    if (!table || !number || !out || !cap) return 0;
    int64_t result = 0;
    kernel_mutex_lock(&table->lock);
    const char *path = table->capacity ? table->entries[kernel_ino_path_table_slot(table, number)].path : NULL;
    if (path) {
        const size_t length = strlen(path) + 1;
        result = length > cap ? -1 : (int64_t)length;
        if (result > 0) memcpy(out, path, length);
    }
    kernel_mutex_unlock(&table->lock);
    return result;
}

#endif
