// Directory locks (dir_lock.h).

#include "dir_lock.h"

#include "core/host_sync.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/task/task.h"

#include <assert.h>
#include <string.h>

static KernelDirLocks own_locks; // without an instance
static _Thread_local KernelDirHold *held;

KernelDirLocks *kernel_dir_locks_current(void) {
    KernelTask *task = kernel_current;
    KernelDirLocks *table = task ? task->process->instance->dir_locks : NULL;
    return table ? table : &own_locks;
}

static unsigned word_of(KernelNodeId dir) {
    uint64_t hash = (dir.ino ^ dir.dev << 40) * UINT64_C(0x9e3779b97f4a7c15);
    return (unsigned)(hash >> 32) % KERNEL_DIR_LOCKS;
}

// The words of a table that is not in an instance are taken without its process table.
static void take(KernelProcessTable *processes, _Atomic uint32_t *word) {
    if (processes) {
        kernel_ptable_lock_member_word(processes, word);
        return;
    }
    for (uint32_t none = 0; !atomic_compare_exchange_weak(word, &none, 1); none = 0) host_thread_yield();
}

static const KernelDirHold *hold_of(const KernelDirLocks *table) {
    const KernelDirHold *hold = held;
    while (hold && hold->table != table) hold = hold->outer;
    return hold;
}

int kernel_dir_locks_held(const KernelDirLocks *table) { return hold_of(table) != NULL; }

void kernel_dir_lock(KernelDirLocks *table, const KernelNodeId *dirs, unsigned count, KernelDirHold *hold) {
    assert(count && count <= KERNEL_DIR_HOLD && !kernel_dir_locks_held(table));
    KernelTask *task = kernel_current;
    Instance *instance = task ? task->process->instance : NULL;
    *hold = (KernelDirHold){.table = table, .outer = held,
                            .processes = instance && instance->dir_locks == table ? instance->processes : NULL};
    // In the order of the words, each once.
    for (unsigned index = 0; index < count; ++index) {
        uint16_t word = (uint16_t)word_of(dirs[index]);
        unsigned at = 0;
        while (at < hold->count && hold->words[at] < word) ++at;
        if (at < hold->count && hold->words[at] == word) continue;
        memmove(&hold->words[at + 1], &hold->words[at], (hold->count - at) * sizeof(word));
        hold->words[at] = word;
        ++hold->count;
    }
    for (unsigned index = 0; index < hold->count; ++index) take(hold->processes, &table->words[hold->words[index]].lock);
    held = hold;
}

void kernel_dir_changing(const KernelDirHold *hold) {
    for (unsigned index = 0; index < hold->count; ++index)
        atomic_fetch_add(&hold->table->words[hold->words[index]].version, 1);
}

void kernel_dir_losing(const KernelDirHold *hold) {
    for (unsigned index = 0; index < hold->count; ++index)
        atomic_fetch_add(&hold->table->words[hold->words[index]].losses, 1);
    atomic_fetch_add(&hold->table->lost, 1);
}

void kernel_dir_unlock(KernelDirHold *hold) {
    if (!hold->table) return;
    assert(held == hold);
    held = hold->outer;
    for (unsigned index = hold->count; index-- > 0;) {
        _Atomic uint32_t *word = &hold->table->words[hold->words[index]].lock;
        if (hold->processes) kernel_ptable_unlock_member_word(word);
        else atomic_store(word, 0);
    }
    hold->table = NULL;
}

// A count that a holder of the lock changes before its first step, 0 while another thread holds it. The
// count before the lock: a change that this reads as made is either over, or its maker's lock shows.
static uint64_t count_of(const _Atomic uint32_t *count) { return UINT64_C(1) << 32 | atomic_load(count); }

static uint64_t settled_count(const KernelDirLocks *table, unsigned word, const _Atomic uint32_t *count) {
    uint64_t value = count_of(count);
    if (!atomic_load(&table->words[word].lock)) return value;
    const KernelDirHold *hold = hold_of(table);
    for (unsigned index = 0; hold && index < hold->count; ++index)
        if (hold->words[index] == word) return value;
    return 0;
}

static int same_count(const _Atomic uint32_t *count, uint64_t value) {
    atomic_thread_fence(memory_order_acquire); // after what was read since
    return value && count_of(count) == value;
}

uint64_t kernel_dir_version(const KernelDirLocks *table, KernelNodeId dir) {
    unsigned word = word_of(dir);
    return settled_count(table, word, &table->words[word].version);
}

int kernel_dir_unchanged(const KernelDirLocks *table, KernelNodeId dir, uint64_t version) {
    return same_count(&table->words[word_of(dir)].version, version);
}

uint64_t kernel_dir_losses(const KernelDirLocks *table, KernelNodeId dir) {
    unsigned word = word_of(dir);
    return settled_count(table, word, &table->words[word].losses);
}

int kernel_dir_lost_none(const KernelDirLocks *table, KernelNodeId dir, uint64_t losses) {
    return same_count(&table->words[word_of(dir)].losses, losses);
}

uint32_t kernel_dir_lost(const KernelDirLocks *table) { return atomic_load(&table->lost); }

void kernel_dir_locks_forked(void) {
    memset(&own_locks, 0, sizeof(own_locks));
    held = NULL;
}
