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

static inline void kernel_ino_path_table_put(KernelInoPathTable *table, uint64_t number, const char *path) {
    if (!table || !number || !path || path[0] != '/') return;
    kernel_mutex_lock(&table->lock);
    if (!table->capacity) {
        if (kernel_ino_path_table_grow(table, KERNEL_INO_PATH_INIT_CAP)) {
            kernel_mutex_unlock(&table->lock);
            return;
        }
    }
    size_t mask = table->capacity - 1;
    size_t slot = kernel_ino_path_hash(number) & mask;
    for (size_t probe = 0; probe < table->capacity; ++probe) {
        size_t idx = (slot + probe) & mask;
        if (!table->entries[idx].path) break;
        if (table->entries[idx].number == number) {
            if (!strcmp(table->entries[idx].path, path)) {
                kernel_mutex_unlock(&table->lock);
                return;
            }
            char *copy = strdup(path);
            if (copy) {
                free(table->entries[idx].path);
                table->entries[idx].path = copy;
            }
            kernel_mutex_unlock(&table->lock);
            return;
        }
    }
    if ((table->count + 1) * 10 > table->capacity * 7) {
        if (table->capacity < KERNEL_INO_PATH_MAX_CAP) {
            (void)kernel_ino_path_table_grow(table, table->capacity * 2);
            mask = table->capacity - 1;
        } else {
            // Bounded cap reached: overwrite one existing slot in place.
            size_t victim = table->evict_cursor++ & mask;
            char *copy = strdup(path);
            if (copy) {
                if (!table->entries[victim].path) ++table->count;
                free(table->entries[victim].path);
                table->entries[victim].number = number;
                table->entries[victim].path = copy;
            }
            kernel_mutex_unlock(&table->lock);
            return;
        }
    }
    char *copy = strdup(path);
    if (!copy) {
        kernel_mutex_unlock(&table->lock);
        return;
    }
    slot = kernel_ino_path_hash(number) & mask;
    while (table->entries[slot].path) slot = (slot + 1) & mask;
    table->entries[slot].number = number;
    table->entries[slot].path = copy;
    ++table->count;
    kernel_mutex_unlock(&table->lock);
}

// Copies the recorded NUL-terminated path for `number` into `out` (`cap` bytes).
// Returns bytes written (including NUL), 0 if not found, or -1 if `cap` is too small.
static inline int64_t kernel_ino_path_table_get(KernelInoPathTable *table, uint64_t number,
                                                char *out, size_t cap) {
    if (!table || !number || !out || !cap) return 0;
    int64_t result = 0;
    kernel_mutex_lock(&table->lock);
    if (table->capacity) {
        const size_t mask = table->capacity - 1;
        const size_t slot = kernel_ino_path_hash(number) & mask;
        for (size_t probe = 0; probe < table->capacity; ++probe) {
            const size_t idx = (slot + probe) & mask;
            if (!table->entries[idx].path) break;
            if (table->entries[idx].number != number) continue;
            const size_t length = strlen(table->entries[idx].path) + 1;
            if (length > cap) {
                result = -1;
            } else {
                memcpy(out, table->entries[idx].path, length);
                result = (int64_t)length;
            }
            break;
        }
    }
    kernel_mutex_unlock(&table->lock);
    return result;
}

#endif
