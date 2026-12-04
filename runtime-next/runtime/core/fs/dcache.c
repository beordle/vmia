// The directory entry cache (dcache.h).

#include "core/fs/dcache.h"
#include "core/errno_map.h"
#include "core/fd/files.h"
#include "core/fd/owner.h"
#include "core/instance/instance.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
    BUCKETS = 4096,      // a power of two
    ENTRIES_MAX = 16384, // entries kept at most; the least recently used unreferenced go first
    // Directory nodes kept at most: each may be a host descriptor, and the guest needs its own.
    NODES_MAX = 256,
    EVENT_NAME = 1,
    EVENT_INODE = 2,
    EVENT_FLUSH = 3,
    EVENT_NODE = 4,
};

struct KernelDentry {
    KernelDentry *chain;            // the bucket's next entry
    KernelDentry *newer, *older;    // recency list, most recent first
    const KernelFsOps *ops;
    void *fs;
    KernelNodeId dir;
    uint64_t hash;
    uint32_t refs;
    uint8_t negative, has_node, hashed, policy;
    KernelStat status;
    KernelFsNode node;
    char *link;
    size_t link_length;
    char name[];
};

static struct {
    atomic_flag lock;
    KernelDentry *buckets[BUCKETS];
    KernelDentry *newest, *oldest;
    size_t entries, nodes;
    uint64_t seen; // journal events read
    KernelDcacheStats stats;
} cache = {.lock = ATOMIC_FLAG_INIT};

// Changes to what directories are, applied so far (kernel_dcache_generation).
static _Atomic uint64_t generation;

static void lock(void) {
    while (atomic_flag_test_and_set_explicit(&cache.lock, memory_order_acquire)) {
    }
}

static void unlock(void) { atomic_flag_clear_explicit(&cache.lock, memory_order_release); }

uint64_t kernel_dcache_name_hash(KernelNodeId dir, const char *name, size_t length) {
    uint64_t hash = 0xcbf29ce484222325u; // FNV-1a
    const unsigned char *bytes = (const unsigned char *)&dir;
    for (size_t index = 0; index < sizeof(dir); ++index) hash = (hash ^ bytes[index]) * 0x100000001b3u;
    for (size_t index = 0; index < length; ++index) hash = (hash ^ (unsigned char)name[index]) * 0x100000001b3u;
    return hash;
}

static KernelDentry **bucket(uint64_t hash) { return &cache.buckets[hash & (BUCKETS - 1)]; }

static int same_id(KernelNodeId a, KernelNodeId b) { return a.dev == b.dev && a.ino == b.ino; }

// ---- Lists (under the lock) ---------------------------------------------------------------------

static void recency_remove(KernelDentry *entry) {
    if (entry->newer) entry->newer->older = entry->older;
    else cache.newest = entry->older;
    if (entry->older) entry->older->newer = entry->newer;
    else cache.oldest = entry->newer;
    entry->newer = entry->older = NULL;
}

static void recency_front(KernelDentry *entry) {
    entry->older = cache.newest;
    entry->newer = NULL;
    if (cache.newest) cache.newest->newer = entry;
    cache.newest = entry;
    if (!cache.oldest) cache.oldest = entry;
}

// Takes `entry` out of its bucket and the recency list: no lookup finds it any more. It is freed
// now, or by the last kernel_dcache_put. Returns the node to let go of outside the lock, if any.
static void unhash(KernelDentry *entry) {
    if (!entry->hashed) return;
    for (KernelDentry **at = bucket(entry->hash); *at; at = &(*at)->chain) {
        if (*at == entry) {
            *at = entry->chain;
            break;
        }
    }
    recency_remove(entry);
    entry->hashed = 0;
    --cache.entries;
    ++cache.stats.invalidations;
}

// Entries whose nodes are let go of outside the lock: release may be a host call.
typedef struct {
    KernelDentry *list;
} Graveyard;

static void bury(Graveyard *graves, KernelDentry *entry) {
    unhash(entry);
    if (entry->refs) return; // its last holder frees it
    entry->chain = graves->list;
    graves->list = entry;
}

static void free_entry(KernelDentry *entry) {
    if (entry->has_node && entry->ops->node_release) entry->ops->node_release(entry->fs, entry->node);
    free(entry->link);
    free(entry);
}

static void count_node_gone(KernelDentry *entry) {
    if (entry->has_node) --cache.nodes;
}

static void bury_all(Graveyard *graves) {
    while (graves->list) {
        KernelDentry *entry = graves->list;
        graves->list = entry->chain;
        free_entry(entry);
    }
}

// Under the lock: the entries to let go of so that `entries` and `nodes` fit, least recently used
// first, of those no walk holds. A node alone may go, leaving the entry: its next walk looks the
// directory up again.
typedef struct {
    KernelFsOps const *ops;
    void *fs;
    KernelFsNode node;
} LooseNode;

static size_t trim(Graveyard *graves, LooseNode *loose, size_t loose_cap) {
    size_t released = 0;
    for (KernelDentry *entry = cache.oldest; entry && cache.entries > ENTRIES_MAX;) {
        KernelDentry *newer = entry->newer;
        if (!entry->refs) {
            count_node_gone(entry);
            bury(graves, entry);
        }
        entry = newer;
    }
    for (KernelDentry *entry = cache.oldest; entry && cache.nodes > NODES_MAX && released < loose_cap;
         entry = entry->newer) {
        if (entry->refs || !entry->has_node) continue;
        loose[released++] = (LooseNode){entry->ops, entry->fs, entry->node};
        entry->has_node = 0;
        --cache.nodes;
    }
    return released;
}

static void release_loose(LooseNode *loose, size_t count) {
    for (size_t index = 0; index < count; ++index)
        if (loose[index].ops->node_release) loose[index].ops->node_release(loose[index].fs, loose[index].node);
}

// The instance's journal of changes to cached entries, or NULL.
KernelDcacheJournal *kernel_dcache_current_journal(void) {
    KernelTask *task = kernel_current;
    return task && task->process && task->process->instance ? task->process->instance->dcache : NULL;
}

// ---- Policy -------------------------------------------------------------------------------------

KernelFsCachePolicy kernel_dcache_policy(const KernelMount *mount, const KernelDcacheJournal *journal) {
    const KernelFsOps *ops = mount->ops;
    if (!ops->lookup || !ops->cache_policy) return KERNEL_FS_CACHE_NONE;
    KernelFsCachePolicy policy = (KernelFsCachePolicy)ops->cache_policy(mount->fs);
    if (policy == KERNEL_FS_CACHE_TRUST && !journal) policy = KERNEL_FS_CACHE_REVALIDATE;
    if (policy == KERNEL_FS_CACHE_REVALIDATE && !ops->revalidate) policy = KERNEL_FS_CACHE_NONE;
    return policy;
}

// ---- Lookups ------------------------------------------------------------------------------------

static KernelDentry *find_locked(const void *fs, KernelNodeId dir, const char *name, uint64_t hash) {
    for (KernelDentry *entry = *bucket(hash); entry; entry = entry->chain)
        if (entry->hash == hash && entry->fs == fs && same_id(entry->dir, dir) && !strcmp(entry->name, name))
            return entry;
    return NULL;
}

KernelDentry *kernel_dcache_find(const KernelMount *mount, KernelFsCachePolicy policy, KernelNodeId dir,
                                 KernelFsNode node, const char *name) {
    if (policy == KERNEL_FS_CACHE_NONE) return NULL;
    uint64_t hash = kernel_dcache_name_hash(dir, name, strlen(name));
    lock();
    KernelDentry *entry = find_locked(mount->fs, dir, name, hash);
    if (entry) {
        ++entry->refs;
        recency_remove(entry);
        recency_front(entry);
        ++cache.stats.hits;
    } else {
        ++cache.stats.misses;
    }
    unlock();
    if (!entry || policy != KERNEL_FS_CACHE_REVALIDATE) return entry;
    // Someone outside may have changed it: the file system says whether it is the same.
    int same = !entry->negative && mount->ops->revalidate(mount->fs, node, name, &entry->status) > 0;
    lock();
    ++cache.stats.revalidations;
    Graveyard graves = {0};
    if (!same && entry->hashed) {
        count_node_gone(entry);
        unhash(entry);
    }
    unlock();
    bury_all(&graves);
    if (same) return entry;
    kernel_dcache_put(entry);
    return NULL;
}

KernelDentry *kernel_dcache_add(const KernelMount *mount, KernelFsCachePolicy policy, KernelNodeId dir,
                                const char *name, int error, const KernelStat *status, KernelFsNode child,
                                int has_child) {
    if (policy == KERNEL_FS_CACHE_NONE) return NULL;
    if (error && (error != -LINUX_ENOENT || policy == KERNEL_FS_CACHE_REVALIDATE)) return NULL;
    size_t length = strlen(name);
    KernelDentry *entry = malloc(sizeof(*entry) + length + 1);
    if (!entry) return NULL;
    *entry = (KernelDentry){
        .ops = mount->ops,
        .fs = mount->fs,
        .dir = dir,
        .hash = kernel_dcache_name_hash(dir, name, length),
        .refs = 1,
        .negative = error != 0,
        .has_node = !error && has_child,
        .hashed = 1,
        .policy = (uint8_t)policy,
    };
    if (!error) entry->status = *status;
    if (entry->has_node) entry->node = child;
    memcpy(entry->name, name, length + 1);
    Graveyard graves = {0};
    LooseNode loose[8];
    lock();
    // A walk of another thread may have added it meanwhile: the newer answer replaces it.
    KernelDentry *old = find_locked(mount->fs, dir, name, entry->hash);
    if (old) {
        count_node_gone(old);
        bury(&graves, old);
    }
    entry->chain = *bucket(entry->hash);
    *bucket(entry->hash) = entry;
    recency_front(entry);
    ++cache.entries;
    if (entry->has_node) ++cache.nodes;
    size_t released = trim(&graves, loose, sizeof(loose) / sizeof(loose[0]));
    unlock();
    release_loose(loose, released);
    bury_all(&graves);
    return entry;
}

int kernel_dcache_set_node(KernelDentry *entry, KernelFsNode child) {
    LooseNode loose[8];
    Graveyard graves = {0};
    lock();
    int taken = !entry->has_node && entry->hashed;
    size_t released = 0;
    if (taken) {
        entry->node = child;
        entry->has_node = 1;
        ++cache.nodes;
        released = trim(&graves, loose, sizeof(loose) / sizeof(loose[0]));
    }
    unlock();
    release_loose(loose, released);
    bury_all(&graves);
    return taken ? 0 : -1;
}

void kernel_dcache_hold(KernelDentry *entry) {
    lock();
    ++entry->refs;
    unlock();
}

void kernel_dcache_put(KernelDentry *entry) {
    if (!entry) return;
    lock();
    int gone = !--entry->refs && !entry->hashed;
    unlock();
    if (gone) free_entry(entry);
}

int kernel_dentry_negative(const KernelDentry *entry) { return entry->negative; }
const KernelStat *kernel_dentry_stat(const KernelDentry *entry) { return &entry->status; }

int kernel_dentry_node(const KernelDentry *entry, KernelFsNode *out) {
    // has_node changes only while no one holds the entry (trim) or from 0 to 1 (set_node).
    lock();
    int has = entry->has_node;
    if (has) *out = entry->node;
    unlock();
    return has;
}

int64_t kernel_dentry_link(const KernelDentry *entry, char *out, size_t cap) {
    lock();
    int64_t length = -1;
    if (entry->link && entry->link_length <= cap) {
        memcpy(out, entry->link, entry->link_length);
        length = (int64_t)entry->link_length;
    }
    unlock();
    return length;
}

void kernel_dentry_set_link(KernelDentry *entry, const char *target, size_t length) {
    char *copy = malloc(length ? length : 1);
    if (!copy) return;
    memcpy(copy, target, length);
    lock();
    if (!entry->link) {
        entry->link = copy;
        entry->link_length = length;
        copy = NULL;
    }
    unlock();
    free(copy);
}

// ---- Changes ------------------------------------------------------------------------------------

// Under the lock: forgets what an event says changed.
static void apply(Graveyard *graves, uint64_t kind, KernelNodeId id, uint64_t hash) {
    if (kind == EVENT_NAME) {
        for (KernelDentry *entry = *bucket(hash), *next; entry; entry = next) {
            next = entry->chain;
            if (entry->hash == hash && same_id(entry->dir, id)) {
                count_node_gone(entry);
                bury(graves, entry);
            }
        }
        return;
    }
    for (KernelDentry *entry = cache.oldest, *newer; entry; entry = newer) {
        newer = entry->newer;
        int match = kind == EVENT_FLUSH || same_id(entry->dir, id) ||
                    (!entry->negative && entry->status.dev == id.dev && entry->status.ino == id.ino);
        if (match) {
            count_node_gone(entry);
            bury(graves, entry);
        }
    }
    // The owner cache (core/fd/owner.h) rests on change times; this only makes a reported change
    // show without waiting for one.
    if (kind == EVENT_FLUSH) kernel_owner_forget_all();
    else kernel_owner_forget(id.dev, id.ino);
    if (kind == EVENT_FLUSH) ++cache.stats.flushes;
    if (kind == EVENT_FLUSH || kind == EVENT_NODE) atomic_fetch_add_explicit(&generation, 1, memory_order_acq_rel);
}

static void publish(KernelDcacheJournal *journal, uint64_t kind, KernelNodeId id, uint64_t hash) {
    if (!journal) return;
    uint64_t number = atomic_fetch_add_explicit(&journal->head, 1, memory_order_acq_rel);
    KernelDcacheEvent *event = &journal->events[number % KERNEL_DCACHE_JOURNAL];
    atomic_store_explicit(&event->sequence, 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&event->kind, kind, memory_order_relaxed);
    atomic_store_explicit(&event->dev, id.dev, memory_order_relaxed);
    atomic_store_explicit(&event->ino, id.ino, memory_order_relaxed);
    atomic_store_explicit(&event->hash, hash, memory_order_relaxed);
    atomic_store_explicit(&event->sequence, number + 1, memory_order_release);
}

void kernel_dcache_sync(KernelDcacheJournal *journal) {
    if (!journal) return;
    uint64_t head = atomic_load_explicit(&journal->head, memory_order_acquire);
    if (head == cache.seen) return; // the common case: nothing new, no lock
    Graveyard graves = {0};
    lock();
    uint64_t seen = cache.seen;
    int forget = head - seen > KERNEL_DCACHE_JOURNAL;
    for (uint64_t number = seen; !forget && number < head; ++number) {
        const KernelDcacheEvent *event = &journal->events[number % KERNEL_DCACHE_JOURNAL];
        if (atomic_load_explicit(&event->sequence, memory_order_acquire) != number + 1) {
            forget = 1; // being written, or already written over
            break;
        }
        uint64_t kind = atomic_load_explicit(&event->kind, memory_order_relaxed);
        KernelNodeId id = {atomic_load_explicit(&event->dev, memory_order_relaxed),
                           atomic_load_explicit(&event->ino, memory_order_relaxed)};
        uint64_t hash = atomic_load_explicit(&event->hash, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&event->sequence, memory_order_relaxed) != number + 1) {
            forget = 1;
            break;
        }
        apply(&graves, kind, id, hash);
    }
    if (forget) apply(&graves, EVENT_FLUSH, (KernelNodeId){0}, 0);
    if (head > cache.seen) cache.seen = head;
    unlock();
    bury_all(&graves);
}

void kernel_dcache_changed(KernelDcacheJournal *journal, const KernelMount *mount, KernelNodeId dir,
                           const char *name) {
    (void)mount;
    if (strchr(name, '/') || !*name) {
        // Not a name in a directory the walk knows: forget all.
        kernel_dcache_flush(journal);
        return;
    }
    uint64_t hash = kernel_dcache_name_hash(dir, name, strlen(name));
    Graveyard graves = {0};
    lock();
    apply(&graves, EVENT_NAME, dir, hash);
    unlock();
    bury_all(&graves);
    publish(journal, EVENT_NAME, dir, hash);
}

void kernel_dcache_changed_inode(KernelDcacheJournal *journal, KernelNodeId file) {
    Graveyard graves = {0};
    lock();
    apply(&graves, EVENT_INODE, file, 0);
    unlock();
    bury_all(&graves);
    publish(journal, EVENT_INODE, file, 0);
}

void kernel_dcache_changed_node(KernelDcacheJournal *journal, KernelNodeId dir) {
    Graveyard graves = {0};
    lock();
    apply(&graves, EVENT_NODE, dir, 0);
    unlock();
    bury_all(&graves);
    publish(journal, EVENT_NODE, dir, 0);
}

uint64_t kernel_dcache_generation(void) { return atomic_load_explicit(&generation, memory_order_acquire); }

void kernel_dcache_flush(KernelDcacheJournal *journal) {
    Graveyard graves = {0};
    lock();
    apply(&graves, EVENT_FLUSH, (KernelNodeId){0}, 0);
    unlock();
    bury_all(&graves);
    publish(journal, EVENT_FLUSH, (KernelNodeId){0}, 0);
}

void kernel_dcache_forget_fs(const void *fs) {
    Graveyard graves = {0};
    lock();
    for (KernelDentry *entry = cache.oldest, *newer; entry; entry = newer) {
        newer = entry->newer;
        if (entry->fs == fs) {
            count_node_gone(entry);
            bury(&graves, entry);
        }
    }
    unlock();
    bury_all(&graves);
}

void kernel_dcache_forked(void) {
    atomic_flag_clear_explicit(&cache.lock, memory_order_release);
    kernel_owner_forked();
}

void kernel_dcache_stats(KernelDcacheStats *out) {
    lock();
    *out = cache.stats;
    out->entries = cache.entries;
    out->nodes = cache.nodes;
    unlock();
}
