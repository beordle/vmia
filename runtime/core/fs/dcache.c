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
    atomic_flag lock;
    uint64_t hits, misses; // under the stripe's lock
    _Atomic uint64_t changes; // to names of its buckets (kernel_dcache_changes); written under `lock`
} __attribute__((aligned(64))) Stripe;

static struct {
    atomic_flag lock;
    KernelDentry *buckets[BUCKETS];
    KernelDentry *newest, *oldest;
    KernelDentry *node_newest, *node_oldest; // the entries that keep a node (KernelDentry.node_newer)
    size_t entries, nodes;
    uint64_t seen; // journal events read
    KernelDcacheStats stats;
} cache = {.lock = ATOMIC_FLAG_INIT};

static Stripe stripes[STRIPES];

// Changes to what directories are, applied so far (kernel_dcache_generation).
static _Atomic uint64_t generation;
// The changes under way of a process without a journal.
static KernelDcacheChanges own_changes;
// Changes that are not to one name, applied so far (kernel_dcache_changes); written under `lock`.
static _Atomic uint64_t wide_changes;

static void spin(atomic_flag *flag) {
    while (atomic_flag_test_and_set_explicit(flag, memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause");
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
}

static void lock(void) { spin(&cache.lock); }

static void unlock(void) { atomic_flag_clear_explicit(&cache.lock, memory_order_release); }

static Stripe *stripe_of(uint64_t hash) { return &stripes[hash & (BUCKETS - 1) & (STRIPES - 1)]; }

static void stripe_lock(Stripe *stripe) { spin(&stripe->lock); }

static void stripe_unlock(Stripe *stripe) { atomic_flag_clear_explicit(&stripe->lock, memory_order_release); }

static uint32_t refs_of(const KernelDentry *entry) { return __atomic_load_n(&entry->refs, __ATOMIC_ACQUIRE); }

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
    __atomic_store_n(&entry->hashed, 0, __ATOMIC_RELEASE);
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

// ---- Changes under way (dcache.h) ---------------------------------------------------------------

static uint64_t change_owner(int32_t pid) { return UINT64_C(1) << 32 | (uint32_t)pid; }

static unsigned change_group(KernelChangeKind kind, uint64_t hash) {
    return kind < KERNEL_CHANGE_NAME ? (unsigned)kind
                                     : KERNEL_CHANGE_NAME + (unsigned)(hash >> 32) % (KERNEL_CHANGE_GROUPS - KERNEL_CHANGE_NAME);
}

void kernel_dcache_changing(KernelDcacheJournal *journal, KernelChangeKind kind, KernelNodeId id, const char *name,
                            KernelChange *change) {
    KernelDcacheChanges *changes = journal ? &journal->changes : &own_changes;
    uint64_t hash = kind == KERNEL_CHANGE_NAME ? kernel_dcache_name_hash(id, name, strlen(name)) : 0;
    KernelTask *task = kernel_current;
    uint64_t owner = change_owner(task ? task->process->pid : 0);
    unsigned group = change_group(kind, hash);
    change->table = changes;
    uint64_t free_places = ~atomic_load_explicit(&changes->active[group], memory_order_relaxed);
    for (; free_places; free_places &= free_places - 1) {
        unsigned index = (unsigned)__builtin_ctzll(free_places);
        KernelDcacheChange *place = &changes->places[group][index];
        // The owner first: a process killed at any point after it leaves a place that says whose it is.
        uint64_t nobody = 0;
        if (!atomic_compare_exchange_strong(&place->owner, &nobody, owner)) continue;
        atomic_store_explicit(&place->dev, id.dev, memory_order_relaxed);
        atomic_store_explicit(&place->ino, id.ino, memory_order_relaxed);
        atomic_store_explicit(&place->hash, hash, memory_order_relaxed);
        // Seen by all before the effect.
        atomic_fetch_or(&changes->active[group], UINT64_C(1) << index);
        change->place = 1 + group * KERNEL_CHANGE_GROUP + index;
        return;
    }
    // Killed now, a process would leave the count: then the caches only ask more than they must.
    atomic_fetch_add(&changes->crowd, 1);
    change->place = 0;
}

static void change_free(KernelDcacheChanges *changes, unsigned group, unsigned index) {
    atomic_fetch_and(&changes->active[group], ~(UINT64_C(1) << index));
    atomic_store(&changes->places[group][index].owner, 0);
}

void kernel_change_end(KernelChange *change) {
    KernelDcacheChanges *changes = change->table;
    if (!changes) return;
    change->table = NULL;
    if (!change->place) atomic_fetch_sub(&changes->crowd, 1);
    else change_free(changes, (change->place - 1) / KERNEL_CHANGE_GROUP, (change->place - 1) % KERNEL_CHANGE_GROUP);
}

// Whether a change of `kind` to `id` (a name: with `hash`) is under way.
static int under_way(const KernelDcacheChanges *changes, KernelChangeKind kind, KernelNodeId id, uint64_t hash) {
    unsigned group = change_group(kind, hash);
    for (uint64_t active = atomic_load(&changes->active[group]); active; active &= active - 1) {
        const KernelDcacheChange *place = &changes->places[group][__builtin_ctzll(active)];
        if (atomic_load_explicit(&place->ino, memory_order_relaxed) == id.ino &&
            atomic_load_explicit(&place->dev, memory_order_relaxed) == id.dev &&
            atomic_load_explicit(&place->hash, memory_order_relaxed) == hash)
            return 1;
    }
    return 0;
}

static int any_under_way(const KernelDcacheChanges *changes) {
    return atomic_load(&changes->active[KERNEL_CHANGE_ANY]) || atomic_load(&changes->crowd);
}

int kernel_dcache_unsettled(uint64_t *generation_out) {
    KernelDcacheJournal *journal = kernel_dcache_current_journal();
    const KernelDcacheChanges *changes = journal ? &journal->changes : &own_changes;
    int unsettled = any_under_way(changes) || atomic_load(&changes->active[KERNEL_CHANGE_NODE]);
    kernel_dcache_sync(journal);
    *generation_out = kernel_dcache_generation();
    return unsettled;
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

// Whether a TRUST entry the caller holds is still what the file system would say: no change to it is
// under way, and none was reported since it was found. In this order (dcache.h, "Changes under way"):
// a change that ended before the announcements were looked at is in the journal by then, and if this
// process has read that far already, it took the entry out of the cache.
static int holds(const KernelDentry *entry) {
    KernelDcacheJournal *journal = kernel_dcache_current_journal();
    const KernelDcacheChanges *changes = journal ? &journal->changes : &own_changes;
    if (any_under_way(changes) || under_way(changes, KERNEL_CHANGE_NAME, entry->dir, entry->hash)) return 0;
    for (KernelChangeKind kind = KERNEL_CHANGE_NODE; kind <= KERNEL_CHANGE_FILE; ++kind) {
        if (under_way(changes, kind, entry->dir, 0)) return 0;
        KernelNodeId file = {entry->status.dev, entry->status.ino};
        if (!entry->negative && under_way(changes, kind, file, 0)) return 0;
    }
    // The keys above were read before the journal is: a place may have passed from the change this was
    // about to another one, and only the journal says so then.
    atomic_thread_fence(memory_order_acquire);
    kernel_dcache_sync(journal);
    return __atomic_load_n(&entry->hashed, __ATOMIC_ACQUIRE);
}

KernelDentry *kernel_dcache_find(const KernelMount *mount, KernelFsCachePolicy policy, KernelNodeId dir,
                                 KernelFsNode node, const char *name) {
    if (policy == KERNEL_FS_CACHE_NONE) return NULL;
    uint64_t hash = kernel_dcache_name_hash(dir, name, strlen(name));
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
    if (entry && policy == KERNEL_FS_CACHE_TRUST && !holds(entry)) {
        kernel_dcache_put(entry);
        stripe_lock(stripe);
        --stripe->hits;
        ++stripe->misses;
        stripe_unlock(stripe);
        return NULL;
    }
    if (!entry || policy != KERNEL_FS_CACHE_REVALIDATE) return entry;
    // Someone outside may have changed it: the file system says whether it is the same. Most of
    // the time it is, and the lookup takes no lock but its stripe's: lookups of a walk of many
    // threads run beside each other (the cache's lock is for changes only).
    int same = !entry->negative && mount->ops->revalidate(mount->fs, node, name, &entry->status) > 0;
    __atomic_fetch_add(&cache.stats.revalidations, 1, __ATOMIC_RELAXED);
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

// Both counts only grow, so their sum is the same only when neither moved.
static uint64_t changes_of(uint64_t hash) {
    return atomic_load_explicit(&stripe_of(hash)->changes, memory_order_acquire) +
           atomic_load_explicit(&wide_changes, memory_order_acquire);
}

uint64_t kernel_dcache_changes(KernelNodeId dir, const char *name) {
    return changes_of(kernel_dcache_name_hash(dir, name, strlen(name)));
}

KernelDentry *kernel_dcache_add(const KernelMount *mount, KernelFsCachePolicy policy, KernelNodeId dir,
                                const char *name, uint64_t changes, int error, const KernelStat *status,
                                KernelFsNode child, int has_child) {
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
    // A change applied since the file system was asked found no entry to forget, and is not
    // reported again: an answer from before it would stay for good.
    if (changes_of(entry->hash) != changes) {
        unlock();
        free(entry);
        return NULL;
    }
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
        atomic_fetch_add_explicit(&stripe_of(hash)->changes, 1, memory_order_acq_rel);
        for (KernelDentry *entry = *bucket(hash), *next; entry; entry = next) {
            next = entry->chain;
            if (entry->hash == hash && same_id(entry->dir, id)) {
                count_node_gone(entry);
                bury(graves, entry);
            }
        }
        return;
    }
    atomic_fetch_add_explicit(&wide_changes, 1, memory_order_acq_rel);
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

void kernel_dcache_process_gone(KernelDcacheJournal *journal, int32_t pid) {
    if (!journal) return;
    KernelDcacheChanges *changes = &journal->changes;
    uint64_t owner = change_owner(pid);
    int reported = 0;
    for (unsigned group = 0; group < KERNEL_CHANGE_GROUPS; ++group) {
        for (unsigned index = 0; index < KERNEL_CHANGE_GROUP; ++index) {
            if (atomic_load(&changes->places[group][index].owner) != owner) continue;
            // Whether it had its effect nobody can say. The report comes before the end, as always.
            if (!reported) publish(journal, EVENT_FLUSH, (KernelNodeId){0}, 0);
            reported = 1;
            change_free(changes, group, index);
        }
    }
}

void kernel_dcache_sync(KernelDcacheJournal *journal) {
    if (!journal) return;
    uint64_t head = atomic_load_explicit(&journal->head, memory_order_acquire);
    // The common case: nothing new, no lock (`seen` is written under it, read outside it too: what
    // was applied before it, the generation with it, shows to who reads it).
    if (head == __atomic_load_n(&cache.seen, __ATOMIC_ACQUIRE)) return;
    Graveyard graves = {0};
    lock();
    // Again under the lock: another thread may have read further meanwhile. Behind `seen` is only
    // another journal.
    head = atomic_load_explicit(&journal->head, memory_order_acquire);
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
    __atomic_store_n(&cache.seen, head, __ATOMIC_RELEASE);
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
    atomic_fetch_add_explicit(&wide_changes, 1, memory_order_acq_rel);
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
    memset(&own_changes, 0, sizeof(own_changes)); // the threads that were changing something are the parent's
    atomic_flag_clear_explicit(&cache.lock, memory_order_release);
    for (unsigned index = 0; index < STRIPES; ++index) {
        stripes[index].hits = 0;
        stripes[index].misses = 0;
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
        stripe_unlock(&stripes[index]);
    }
    unlock();
}
