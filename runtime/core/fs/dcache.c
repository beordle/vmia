// The directory entry cache (dcache.h).

#include "core/fs/dcache.h"
#include "core/linux_errno.h"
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
    // Intrusive O(1) secondary hash chains under cache.lock for EVENT_INODE / EVENT_NODE invalidation:
    // dir_* indexes by entry->dir, ino_* indexes non-negative entries by (status.dev, status.ino).
    KernelDentry *dir_next, **dir_pprev;
    KernelDentry *ino_next, **ino_pprev;
    // The list of entries that keep a node (has_node), in the order they took it, oldest first
    // to go: what trim lets go of when there are too many, without looking at the entries that
    // keep none (most of them).
    KernelDentry *node_newer, *node_older;
    const KernelFsOps *ops;
    void *fs;
    KernelNodeId dir;
    uint64_t hash;
    // Its holders', and one of the cache's while it is hashed: atomic, so that a walk gives one
    // back (kernel_dcache_put) and holds another (kernel_dcache_hold) without a lock. Only a
    // lookup under the bucket's stripe lock takes one with none of the walk's, so that under that
    // lock refs == 1 says no walk holds the entry.
    uint32_t refs;
    // has_node, link: set once while walks may hold the entry (an atomic store after the node or
    // the link and its length), and cleared only while none does; read without a lock.
    uint8_t negative, has_node, hashed, policy;
    // A lookup found it since the cache last looked at its age (trim): it is kept as if new.
    uint8_t referenced;
    KernelStat status;
    KernelFsNode node;
    char *link;
    size_t link_length;
    char name[];
};

// Locking. `lock` is held for every change: to a bucket's chain, the recency list, the counts,
// what an entry says. A lookup, which is most of what the cache does and which the threads of a
// process do beside each other (KSYS_LOCK_PATH), takes only the lock of its bucket's stripe, which
// every change to that bucket's chain takes as well (after `lock`); it marks the entry
// `referenced` instead of moving it in the recency list, and counts in its stripe. The stripes
// are a cache line each, so that lookups in different buckets share no line.
enum { STRIPES = 64 }; // a power of two, at most BUCKETS

typedef struct {
    _Atomic uint8_t lock;
    uint64_t hits, misses; // under the stripe's lock
    _Atomic uint64_t revalidations;
} __attribute__((aligned(64))) Stripe;

static struct {
    _Atomic uint8_t lock;
    KernelDentry *buckets[BUCKETS];
    KernelDentry *dir_buckets[BUCKETS];
    KernelDentry *ino_buckets[BUCKETS];
    KernelDentry *newest, *oldest;
    KernelDentry *node_newest, *node_oldest; // the entries that keep a node (KernelDentry.node_newer)
    size_t entries, nodes;
    uint64_t seen; // journal events read
    KernelDcacheStats stats;
} cache;

static Stripe stripes[STRIPES];

// Changes to what directories are, applied so far (kernel_dcache_generation).
static _Atomic uint64_t generation;

static void spin(_Atomic uint8_t *flag) {
    while (atomic_exchange_explicit(flag, 1u, memory_order_acquire)) {
        while (atomic_load_explicit(flag, memory_order_relaxed)) {
#if defined(__x86_64__) || defined(__i386__)
            __asm__ volatile("pause");
#elif defined(__aarch64__)
            __asm__ volatile("yield");
#endif
        }
    }
}

static void lock(void) { spin(&cache.lock); }

static void unlock(void) { atomic_store_explicit(&cache.lock, 0u, memory_order_release); }

static Stripe *stripe_of(uint64_t hash) { return &stripes[hash & (BUCKETS - 1) & (STRIPES - 1)]; }

static void stripe_lock(Stripe *stripe) { spin(&stripe->lock); }

static void stripe_unlock(Stripe *stripe) { atomic_store_explicit(&stripe->lock, 0u, memory_order_release); }

static uint32_t refs_of(const KernelDentry *entry) { return __atomic_load_n(&entry->refs, __ATOMIC_ACQUIRE); }

static inline uint64_t dcache_hash_dir(KernelNodeId dir) {
    uint64_t hash = 0xcbf29ce484222325u; // FNV-1a
    const unsigned char *bytes = (const unsigned char *)&dir;
    for (size_t index = 0; index < sizeof(dir); ++index) hash = (hash ^ bytes[index]) * 0x100000001b3u;
    return hash;
}

uint64_t kernel_dcache_name_hash(KernelNodeId dir, const char *name, size_t length) {
    uint64_t hash = dcache_hash_dir(dir);
    for (size_t index = 0; index < length; ++index) hash = (hash ^ (unsigned char)name[index]) * 0x100000001b3u;
    return hash;
}

static inline uint64_t dcache_hash_cstr(KernelNodeId dir, const char *name) {
    uint64_t hash = dcache_hash_dir(dir);
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
        hash = (hash ^ *p) * 0x100000001b3u;
    return hash;
}

static KernelDentry **bucket(uint64_t hash) { return &cache.buckets[hash & (BUCKETS - 1)]; }

static inline size_t node_id_bucket(KernelNodeId id) {
    uint64_t h = id.ino ^ (id.dev * UINT64_C(0x9e3779b97f4a7c15));
    h ^= h >> 33;
    h *= UINT64_C(0xff51afd7ed558ccd);
    return (size_t)((h ^ (h >> 33)) & (BUCKETS - 1));
}

static void dir_index_add(KernelDentry *entry) {
    KernelDentry **head = &cache.dir_buckets[node_id_bucket(entry->dir)];
    entry->dir_next = *head;
    if (*head) (*head)->dir_pprev = &entry->dir_next;
    entry->dir_pprev = head;
    *head = entry;
}

static void dir_index_remove(KernelDentry *entry) {
    if (!entry->dir_pprev) return;
    if (entry->dir_next) entry->dir_next->dir_pprev = entry->dir_pprev;
    *entry->dir_pprev = entry->dir_next;
    entry->dir_next = NULL;
    entry->dir_pprev = NULL;
}

static void ino_index_add(KernelDentry *entry) {
    KernelDentry **head = &cache.ino_buckets[node_id_bucket((KernelNodeId){entry->status.dev, entry->status.ino})];
    entry->ino_next = *head;
    if (*head) (*head)->ino_pprev = &entry->ino_next;
    entry->ino_pprev = head;
    *head = entry;
}

static void ino_index_remove(KernelDentry *entry) {
    if (!entry->ino_pprev) return;
    if (entry->ino_next) entry->ino_next->ino_pprev = entry->ino_pprev;
    *entry->ino_pprev = entry->ino_next;
    entry->ino_next = NULL;
    entry->ino_pprev = NULL;
}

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

// The entry keeps a node from now on, or (node_list_remove) no more. Under the lock; `nodes`
// counts the list.
static void node_list_add(KernelDentry *entry) {
    entry->node_older = cache.node_newest;
    entry->node_newer = NULL;
    if (cache.node_newest) cache.node_newest->node_newer = entry;
    cache.node_newest = entry;
    if (!cache.node_oldest) cache.node_oldest = entry;
    ++cache.nodes;
}

static void node_list_remove(KernelDentry *entry) {
    if (entry->node_newer) entry->node_newer->node_older = entry->node_older;
    else cache.node_newest = entry->node_older;
    if (entry->node_older) entry->node_older->node_newer = entry->node_newer;
    else cache.node_oldest = entry->node_newer;
    entry->node_newer = entry->node_older = NULL;
    --cache.nodes;
}

// Takes `entry` out of its bucket and the recency list: no lookup finds it any more.
static void unhash(KernelDentry *entry) {
    if (!entry->hashed) return;
    Stripe *stripe = stripe_of(entry->hash);
    stripe_lock(stripe);
    for (KernelDentry **at = bucket(entry->hash); *at; at = &(*at)->chain) {
        if (*at == entry) {
            *at = entry->chain;
            break;
        }
    }
    stripe_unlock(stripe);
    recency_remove(entry);
    dir_index_remove(entry);
    ino_index_remove(entry);
    entry->hashed = 0;
    --cache.entries;
    ++cache.stats.invalidations;
}

// Entries whose nodes are let go of outside the lock: release may be a host call.
typedef struct {
    KernelDentry *list;
} Graveyard;

// Unhashes `entry` and gives back the cache's reference: it is freed now, outside the lock, or
// by the last kernel_dcache_put.
static void bury(Graveyard *graves, KernelDentry *entry) {
    if (!entry->hashed) return;
    unhash(entry);
    if (__atomic_sub_fetch(&entry->refs, 1, __ATOMIC_ACQ_REL)) return; // its last holder frees it
    entry->chain = graves->list;
    graves->list = entry;
}

static void free_entry(KernelDentry *entry) {
    if (entry->has_node && entry->ops->node_release) entry->ops->node_release(entry->fs, entry->node);
    free(entry->link);
    free(entry);
}

static void count_node_gone(KernelDentry *entry) {
    if (entry->has_node) node_list_remove(entry);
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

// An entry a lookup found since it was last here is used: it goes to the front of the recency
// list, once, instead of going (a lookup only marks it, see "Locking").
static int second_chance(KernelDentry *entry) {
    if (!__atomic_load_n(&entry->referenced, __ATOMIC_RELAXED)) return 0;
    __atomic_store_n(&entry->referenced, 0, __ATOMIC_RELAXED);
    recency_remove(entry);
    recency_front(entry);
    return 1;
}

static size_t trim(Graveyard *graves, LooseNode *loose, size_t loose_cap) {
    size_t released = 0;
    // Each entry is looked at twice at most: one given a second chance is at the front.
    for (KernelDentry *entry = cache.oldest; entry && cache.entries > ENTRIES_MAX;) {
        KernelDentry *newer = entry->newer;
        // A lookup may take a reference meanwhile: the walk then holds an entry that is gone
        // from the cache, which kernel_dcache_put frees.
        if (!second_chance(entry) && refs_of(entry) == 1) {
            count_node_gone(entry);
            bury(graves, entry);
        }
        entry = newer;
    }
    // The nodes taken longest ago go first; one a walk holds stays, and so do those after it only
    // as long as walks hold them (a few at most: one per walk under way).
    for (KernelDentry *entry = cache.node_oldest; entry && cache.nodes > NODES_MAX && released < loose_cap;) {
        KernelDentry *newer = entry->node_newer;
        // Under the stripe's lock, which a lookup takes its reference under: no walk can come
        // to use the node while it goes.
        Stripe *stripe = stripe_of(entry->hash);
        stripe_lock(stripe);
        int unused = refs_of(entry) == 1;
        if (unused) __atomic_store_n(&entry->has_node, 0, __ATOMIC_RELAXED);
        stripe_unlock(stripe);
        if (unused) {
            loose[released++] = (LooseNode){entry->ops, entry->fs, entry->node};
            node_list_remove(entry);
        }
        entry = newer;
    }
    return released;
}

static void release_loose(LooseNode *loose, size_t count) {
    for (size_t index = 0; index < count; ++index)
        if (loose[index].ops->node_release) loose[index].ops->node_release(loose[index].fs, loose[index].node);
}

// The calling thread's instance's journal of changes to cached entries; NULL on a thread that runs
// no task.
KernelDcacheJournal *kernel_dcache_current_journal(void) {
    KernelTask *task = kernel_current;
    return task ? task->process->instance->dcache : NULL;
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

// Under `lock` or the lock of the bucket's stripe.
static KernelDentry *find_locked(const void *fs, KernelNodeId dir, const char *name, uint64_t hash) {
    for (KernelDentry *entry = *bucket(hash); entry; entry = entry->chain)
        if (entry->hash == hash && entry->fs == fs && same_id(entry->dir, dir) && !strcmp(entry->name, name))
            return entry;
    return NULL;
}

KernelDentry *kernel_dcache_find(const KernelMount *mount, KernelFsCachePolicy policy, KernelNodeId dir,
                                 KernelFsNode node, const char *name) {
    if (policy == KERNEL_FS_CACHE_NONE) return NULL;
    uint64_t hash = dcache_hash_cstr(dir, name);
    Stripe *stripe = stripe_of(hash);
    stripe_lock(stripe);
    KernelDentry *entry = find_locked(mount->fs, dir, name, hash);
    if (entry) {
        __atomic_fetch_add(&entry->refs, 1, __ATOMIC_RELAXED);
        if (!__atomic_load_n(&entry->referenced, __ATOMIC_RELAXED))
            __atomic_store_n(&entry->referenced, 1, __ATOMIC_RELAXED);
        ++stripe->hits;
    } else {
        ++stripe->misses;
    }
    stripe_unlock(stripe);
    if (!entry || policy != KERNEL_FS_CACHE_REVALIDATE) return entry;
    // Someone outside may have changed it: the file system says whether it is the same. Most of
    // the time it is, and the lookup takes no lock but its stripe's: lookups of a walk of many
    // threads run beside each other (the cache's lock is for changes only).
    int same = !entry->negative && mount->ops->revalidate(mount->fs, node, name, &entry->status) > 0;
    atomic_fetch_add_explicit(&stripe->revalidations, 1u, memory_order_relaxed);
    if (same) return entry;
    Graveyard graves = {0};
    lock();
    if (entry->hashed) {
        count_node_gone(entry);
        bury(&graves, entry);
    }
    unlock();
    bury_all(&graves);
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
        .refs = 2, // the caller's and the cache's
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
    Stripe *stripe = stripe_of(entry->hash);
    stripe_lock(stripe);
    entry->chain = *bucket(entry->hash);
    *bucket(entry->hash) = entry;
    stripe_unlock(stripe);
    recency_front(entry);
    dir_index_add(entry);
    if (!entry->negative) ino_index_add(entry);
    ++cache.entries;
    if (entry->has_node) node_list_add(entry);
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
        __atomic_store_n(&entry->has_node, 1, __ATOMIC_RELEASE);
        node_list_add(entry);
        released = trim(&graves, loose, sizeof(loose) / sizeof(loose[0]));
    }
    unlock();
    release_loose(loose, released);
    bury_all(&graves);
    return taken ? 0 : -1;
}

void kernel_dcache_hold(KernelDentry *entry) { __atomic_fetch_add(&entry->refs, 1, __ATOMIC_RELAXED); }

void kernel_dcache_put(KernelDentry *entry) {
    // The last reference is the cache's while the entry is hashed: this one goes last only after
    // bury gave that back.
    if (entry && !__atomic_sub_fetch(&entry->refs, 1, __ATOMIC_ACQ_REL)) free_entry(entry);
}

int kernel_dentry_negative(const KernelDentry *entry) { return entry->negative; }
const KernelStat *kernel_dentry_stat(const KernelDentry *entry) { return &entry->status; }

int kernel_dentry_node(const KernelDentry *entry, KernelFsNode *out) {
    // has_node changes only while no one holds the entry (trim) or from 0 to 1 (set_node).
    int has = __atomic_load_n(&entry->has_node, __ATOMIC_ACQUIRE);
    if (has) *out = entry->node;
    return has;
}

int64_t kernel_dentry_link(const KernelDentry *entry, char *out, size_t cap) {
    const char *link = __atomic_load_n(&entry->link, __ATOMIC_ACQUIRE);
    if (!link || entry->link_length > cap) return -1;
    memcpy(out, link, entry->link_length);
    return (int64_t)entry->link_length;
}

void kernel_dentry_set_link(KernelDentry *entry, const char *target, size_t length) {
    char *copy = malloc(length ? length : 1);
    if (!copy) return;
    memcpy(copy, target, length);
    lock();
    if (!entry->link) {
        entry->link_length = length;
        __atomic_store_n(&entry->link, copy, __ATOMIC_RELEASE);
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
    if (kind == EVENT_FLUSH) {
        for (KernelDentry *entry = cache.oldest, *newer; entry; entry = newer) {
            newer = entry->newer;
            count_node_gone(entry);
            bury(graves, entry);
        }
    } else {
        size_t b = node_id_bucket(id);
        for (KernelDentry *entry = cache.dir_buckets[b], *next; entry; entry = next) {
            next = entry->dir_next;
            if (same_id(entry->dir, id)) {
                count_node_gone(entry);
                bury(graves, entry);
            }
        }
        for (KernelDentry *entry = cache.ino_buckets[b], *next; entry; entry = next) {
            next = entry->ino_next;
            if (entry->status.dev == id.dev && entry->status.ino == id.ino) {
                count_node_gone(entry);
                bury(graves, entry);
            }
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
    // The common case: nothing new, no lock (`seen` is written under it, read outside it too).
    if (head == __atomic_load_n(&cache.seen, __ATOMIC_RELAXED)) return;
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
    if (head > cache.seen) __atomic_store_n(&cache.seen, head, __ATOMIC_RELAXED);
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
    // Another parent thread may have been mid-mutation of buckets/recency lists at fork(),
    // so drop all inherited entries rather than merely clearing the spinlocks.
    memset(&cache, 0, sizeof(cache));
    atomic_store_explicit(&cache.lock, 0u, memory_order_release);
    for (unsigned index = 0; index < STRIPES; ++index) {
        stripes[index].hits = 0;
        stripes[index].misses = 0;
        atomic_store_explicit(&stripes[index].revalidations, 0u, memory_order_relaxed);
        stripe_unlock(&stripes[index]);
    }
    kernel_owner_forked();
}

void kernel_dcache_stats(KernelDcacheStats *out) {
    lock();
    *out = cache.stats;
    out->entries = cache.entries;
    out->nodes = cache.nodes;
    for (unsigned index = 0; index < STRIPES; ++index) {
        stripe_lock(&stripes[index]);
        out->hits += stripes[index].hits;
        out->misses += stripes[index].misses;
        out->revalidations += atomic_load_explicit(&stripes[index].revalidations, memory_order_relaxed);
        stripe_unlock(&stripes[index]);
    }
    unlock();
}
