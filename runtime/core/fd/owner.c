// The owner attribute of host files (owner.h).

#include "core/fd/owner.h"
#include "core/task/clock.h"
#include "core/task/cred.h"
#include "core/linux_errno.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static void put32(unsigned char *out, uint32_t value) {
    for (int index = 0; index < 4; ++index) out[index] = (unsigned char)(value >> (8 * index));
}

static uint32_t get32(const unsigned char *in) {
    return (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

static int marker_type(uint32_t type) {
    return type == KERNEL_S_IFIFO || type == KERNEL_S_IFSOCK || type == KERNEL_S_IFLNK;
}

size_t kernel_owner_encode(const KernelOwner *owner, unsigned char out[KERNEL_OWNER_MAX]) {
    memset(out, 0, KERNEL_OWNER_MAX);
    uint32_t type = marker_type(owner->type) ? owner->type : 0;
    uint32_t dir_flags = owner->dir_flags & (KERNEL_OWNER_DIR_NONLITERAL | KERNEL_OWNER_DIR_MIGRATED | KERNEL_OWNER_DIR_MARKERS);
    int v3 = owner->fcaps_size == 20 || owner->fcaps_size == 24;
    int v2 = v3 || type || dir_flags;
    out[0] = v3 ? KERNEL_OWNER_VERSION_V3 : v2 ? KERNEL_OWNER_VERSION_V2 : KERNEL_OWNER_VERSION;
    out[1] = (unsigned char)(owner->flags & KERNEL_OWNER_FULL_MODE);
    put32(out + 4, owner->uid);
    put32(out + 8, owner->gid);
    put32(out + 12, owner->mode & (owner->flags & KERNEL_OWNER_FULL_MODE ? 07777u : KERNEL_OWNER_SPECIAL_BITS));
    if (!v2) return KERNEL_OWNER_SIZE;
    put32(out + 16, type);
    out[20] = (unsigned char)dir_flags;
    if (!v3) return KERNEL_OWNER_SIZE_V2;
    put32(out + 24, owner->fcaps_size);
    memcpy(out + 28, owner->fcaps, owner->fcaps_size);
    return KERNEL_OWNER_SIZE_V3;
}

int kernel_owner_decode(const void *bytes, size_t size, KernelOwner *out) {
    const unsigned char *in = bytes;
    if (size < KERNEL_OWNER_SIZE) return -LINUX_EINVAL;
    int v3 = in[0] == KERNEL_OWNER_VERSION_V3;
    int v2 = v3 || in[0] == KERNEL_OWNER_VERSION_V2;
    if (!v2 && in[0] != KERNEL_OWNER_VERSION) return -LINUX_EINVAL;
    if (v2 && size < KERNEL_OWNER_SIZE_V2) return -LINUX_EINVAL;
    if (v3 && size < KERNEL_OWNER_SIZE_V3) return -LINUX_EINVAL;
    uint32_t flags = in[1] & KERNEL_OWNER_FULL_MODE;
    *out = (KernelOwner){.uid = get32(in + 4), .gid = get32(in + 8), .flags = flags,
                         .mode = get32(in + 12) & (flags ? 07777u : KERNEL_OWNER_SPECIAL_BITS)};
    if (v2) {
        uint32_t type = get32(in + 16);
        out->type = marker_type(type) ? type : 0;
        out->dir_flags = in[20] & (KERNEL_OWNER_DIR_NONLITERAL | KERNEL_OWNER_DIR_MIGRATED | KERNEL_OWNER_DIR_MARKERS);
    }
    if (v3) {
        uint32_t length = get32(in + 24);
        if (length != 20 && length != 24) return -LINUX_EINVAL;
        out->fcaps_size = length;
        memcpy(out->fcaps, in + 28, length);
    }
    return 0;
}

void kernel_owner_apply(KernelStat *status, const KernelOwner *owner) {
    const KernelIdentity *standard = kernel_identity();
    if (!owner) {
        status->uid = standard->uid;
        status->gid = standard->gid;
        return;
    }
    status->uid = owner->uid;
    status->gid = owner->gid;
    // A marker file: a plain file on the host, the guest's FIFO, socket or link.
    if (owner->type && (status->mode & KERNEL_S_IFMT) == KERNEL_S_IFREG)
        status->mode = (status->mode & ~(uint32_t)KERNEL_S_IFMT) | owner->type;
    uint32_t kept = owner->flags & KERNEL_OWNER_FULL_MODE ? 0 : status->mode & 0777;
    status->mode = (status->mode & ~07777u) | kept | owner->mode;
}

int kernel_owner_record(uint32_t uid, uint32_t gid, uint32_t mode, int full_mode, KernelOwner *out) {
    const KernelIdentity *standard = kernel_identity();
    *out = (KernelOwner){.uid = uid, .gid = gid, .flags = full_mode ? KERNEL_OWNER_FULL_MODE : 0,
                         .mode = mode & (full_mode ? 07777u : KERNEL_OWNER_SPECIAL_BITS)};
    return full_mode || uid != standard->uid || gid != standard->gid || (mode & KERNEL_OWNER_SPECIAL_BITS);
}

int kernel_owner_update(const KernelOwner *current, uint32_t uid, uint32_t gid, uint32_t mode, int full_mode,
                        KernelOwner *out) {
    uint32_t type = current ? current->type : 0, dir_flags = current ? current->dir_flags : 0;
    int needed = kernel_owner_record(uid, gid, mode, full_mode, out);
    out->type = type;
    out->dir_flags = dir_flags;
    return needed || type || dir_flags;
}

int kernel_owner_chmod(const KernelOwner *current, uint32_t mode, int full_mode, KernelOwner *out) {
    const KernelIdentity *standard = kernel_identity();
    uint32_t uid = current ? current->uid : standard->uid, gid = current ? current->gid : standard->gid;
    int needed = kernel_owner_update(current, uid, gid, mode, full_mode, out);
    if (current && current->fcaps_size) {
        out->fcaps_size = current->fcaps_size;
        memcpy(out->fcaps, current->fcaps, current->fcaps_size);
        needed = 1;
    }
    return needed;
}

int kernel_owner_needed(const KernelOwner *owner, int full_mode) {
    KernelOwner scratch;
    return kernel_owner_record(owner->uid, owner->gid, owner->mode, full_mode, &scratch) || owner->type ||
           owner->dir_flags || owner->fcaps_size;
}

// ---- The owner cache (owner.h) --------------------------------------------------------------------

enum { OWNER_SETS = 16384, OWNER_WAYS = 4, OWNER_STRIPES = 16 }; // sets: a power of two (65,536 slots, lazily allocated)

typedef struct {
    uint64_t dev, ino;
    int64_t ctime_sec;
    uint32_t ctime_nsec;
    uint8_t valid, has_owner, has_record, has_dir_flags, clean, recent;
    uint32_t dir_flags;
    KernelOwner owner;
} OwnerSlot;

typedef struct {
    atomic_flag lock;
} __attribute__((aligned(64))) OwnerStripe;

static struct {
    atomic_flag alloc_lock;
    OwnerStripe stripes[OWNER_STRIPES];
    _Atomic(OwnerSlot *) slots; // OWNER_SETS * OWNER_WAYS, allocated when the first answer is kept
    _Atomic uint64_t hits, reads, racy;
} owners = {.alloc_lock = ATOMIC_FLAG_INIT};

static void owner_spin(atomic_flag *flag) {
    while (atomic_flag_test_and_set_explicit(flag, memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause");
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
}

static size_t owner_set_index(uint64_t dev, uint64_t ino) {
    uint64_t hash = (ino ^ (dev * 0x9e3779b97f4a7c15u)) * 0xff51afd7ed558ccdu;
    return (size_t)((hash >> 32) & (OWNER_SETS - 1));
}

static void owner_stripe_lock(size_t set_idx) { owner_spin(&owners.stripes[set_idx & (OWNER_STRIPES - 1)].lock); }
static void owner_stripe_unlock(size_t set_idx) {
    atomic_flag_clear_explicit(&owners.stripes[set_idx & (OWNER_STRIPES - 1)].lock, memory_order_release);
}

static OwnerSlot *owner_slots_ensure(void) {
    OwnerSlot *slots = atomic_load_explicit(&owners.slots, memory_order_acquire);
    if (slots) return slots;
    owner_spin(&owners.alloc_lock);
    slots = atomic_load_explicit(&owners.slots, memory_order_relaxed);
    if (!slots) {
        slots = calloc(OWNER_SETS * OWNER_WAYS, sizeof(OwnerSlot));
        if (slots) atomic_store_explicit(&owners.slots, slots, memory_order_release);
    }
    atomic_flag_clear_explicit(&owners.alloc_lock, memory_order_release);
    return slots;
}

// Under the stripe lock: the slot of the file, or NULL.
static OwnerSlot *owner_find_in(OwnerSlot *slots, size_t set_idx, uint64_t dev, uint64_t ino) {
    if (!slots) return NULL;
    OwnerSlot *set = &slots[set_idx * OWNER_WAYS];
    for (int way = 0; way < OWNER_WAYS; ++way)
        if (set[way].valid && set[way].dev == dev && set[way].ino == ino) return &set[way];
    return NULL;
}

// Under the stripe lock: allocate or pick a victim slot for (dev, ino).
static OwnerSlot *owner_slot_acquire(OwnerSlot *slots, size_t set_idx, uint64_t dev, uint64_t ino) {
    if (!slots) return NULL;
    OwnerSlot *slot = owner_find_in(slots, set_idx, dev, ino);
    if (slot) return slot;
    // An empty way, else one not used since the set's bits were last cleared (one bit of
    // recency per way, cleared when every way has it).
    OwnerSlot *set = &slots[set_idx * OWNER_WAYS];
    for (int way = 0; way < OWNER_WAYS && !slot; ++way)
        if (!set[way].valid) slot = &set[way];
    for (int way = 0; way < OWNER_WAYS && !slot; ++way)
        if (!set[way].recent) slot = &set[way];
    if (!slot) {
        for (int way = 0; way < OWNER_WAYS; ++way) set[way].recent = 0;
        slot = &set[0];
    }
    return slot;
}

void kernel_owner_resolve(KernelStat *status, int change_time_reliable, KernelOwnerReader read, void *context) {
    KernelOwner owner;
    size_t set_idx = owner_set_index(status->dev, status->ino);
    if (change_time_reliable) {
        OwnerSlot *slots = atomic_load_explicit(&owners.slots, memory_order_acquire);
        if (slots) {
            owner_stripe_lock(set_idx);
            OwnerSlot *slot = owner_find_in(slots, set_idx, status->dev, status->ino);
            int hit = slot && slot->clean && slot->has_owner && slot->ctime_sec == status->ctime.sec &&
                      slot->ctime_nsec == (uint32_t)status->ctime.nsec;
            int has = hit && slot->has_record;
            if (hit) {
                owner = slot->owner;
                slot->recent = 1;
            }
            owner_stripe_unlock(set_idx);
            if (hit) {
                atomic_fetch_add_explicit(&owners.hits, 1, memory_order_relaxed);
                if (has) kernel_owner_apply(status, &owner);
                return;
            }
        }
    }
    // Taken before the read: a write after it leaves a change time of at least this, less one
    // tick of the file system's clock.
    int64_t started = change_time_reliable ? host_clock_realtime_ns() : 0;
    int found = read(context, &owner);
    if (found > 0) kernel_owner_apply(status, &owner);
    if (found < 0 || !change_time_reliable) return;
    int64_t changed = status->ctime.sec * 1000000000 + status->ctime.nsec;
    int clean = started - changed >= KERNEL_OWNER_RACY_NS;
    atomic_fetch_add_explicit(&owners.reads, 1, memory_order_relaxed);
    if (!clean) atomic_fetch_add_explicit(&owners.racy, 1, memory_order_relaxed);
    OwnerSlot *slots = owner_slots_ensure();
    if (!slots) return;
    owner_stripe_lock(set_idx);
    OwnerSlot *slot = owner_slot_acquire(slots, set_idx, status->dev, status->ino);
    if (slot) {
        int same = slot->valid && slot->dev == status->dev && slot->ino == status->ino &&
                   slot->ctime_sec == status->ctime.sec && slot->ctime_nsec == (uint32_t)status->ctime.nsec;
        uint8_t keep_df = same ? slot->has_dir_flags : 0;
        uint32_t df = same ? slot->dir_flags : 0;
        *slot = (OwnerSlot){.dev = status->dev, .ino = status->ino, .ctime_sec = status->ctime.sec,
                            .ctime_nsec = (uint32_t)status->ctime.nsec, .valid = 1, .has_owner = 1,
                            .has_record = found > 0, .has_dir_flags = keep_df, .clean = (uint8_t)clean,
                            .recent = 1, .dir_flags = df};
        if (found > 0) slot->owner = owner;
    }
    owner_stripe_unlock(set_idx);
}

int kernel_dir_flags_resolve(const KernelStat *status, KernelDirFlagsReader read, void *context, uint32_t *out) {
    *out = 0;
    size_t set_idx = owner_set_index(status->dev, status->ino);
    OwnerSlot *slots = atomic_load_explicit(&owners.slots, memory_order_acquire);
    if (slots) {
        owner_stripe_lock(set_idx);
        OwnerSlot *slot = owner_find_in(slots, set_idx, status->dev, status->ino);
        int hit = slot && slot->clean && slot->has_dir_flags && slot->ctime_sec == status->ctime.sec &&
                  slot->ctime_nsec == (uint32_t)status->ctime.nsec;
        if (hit) {
            *out = slot->dir_flags;
            slot->recent = 1;
        }
        owner_stripe_unlock(set_idx);
        if (hit) {
            atomic_fetch_add_explicit(&owners.hits, 1, memory_order_relaxed);
            return 0;
        }
    }

    int64_t started = host_clock_realtime_ns();
    uint32_t flags = 0;
    int error = read(context, &flags);
    if (error) return error;
    *out = flags;
    int64_t changed = status->ctime.sec * 1000000000 + status->ctime.nsec;
    int clean = started - changed >= KERNEL_OWNER_RACY_NS;
    slots = owner_slots_ensure();
    if (!slots) return 0;
    owner_stripe_lock(set_idx);
    OwnerSlot *dst = owner_slot_acquire(slots, set_idx, status->dev, status->ino);
    if (dst) {
        int same = dst->valid && dst->dev == status->dev && dst->ino == status->ino &&
                   dst->ctime_sec == status->ctime.sec && dst->ctime_nsec == (uint32_t)status->ctime.nsec;
        if (!same) {
            *dst = (OwnerSlot){.dev = status->dev, .ino = status->ino, .ctime_sec = status->ctime.sec,
                               .ctime_nsec = (uint32_t)status->ctime.nsec, .valid = 1,
                               .has_dir_flags = 1, .clean = (uint8_t)clean, .recent = 1,
                               .dir_flags = flags};
        } else {
            dst->has_dir_flags = 1;
            dst->dir_flags = flags;
            dst->clean = (uint8_t)(dst->clean || clean);
            dst->recent = 1;
        }
    }
    owner_stripe_unlock(set_idx);
    return 0;
}

void kernel_owner_forget(uint64_t dev, uint64_t ino) {
    OwnerSlot *slots = atomic_load_explicit(&owners.slots, memory_order_acquire);
    if (!slots) return;
    size_t set_idx = owner_set_index(dev, ino);
    owner_stripe_lock(set_idx);
    OwnerSlot *slot = owner_find_in(slots, set_idx, dev, ino);
    if (slot) slot->valid = 0;
    owner_stripe_unlock(set_idx);
}

void kernel_owner_forget_all(void) {
    OwnerSlot *slots = atomic_load_explicit(&owners.slots, memory_order_acquire);
    if (!slots) return;
    for (size_t i = 0; i < OWNER_STRIPES; ++i) owner_spin(&owners.stripes[i].lock);
    memset(slots, 0, OWNER_SETS * OWNER_WAYS * sizeof(OwnerSlot));
    for (size_t i = OWNER_STRIPES; i--;) atomic_flag_clear_explicit(&owners.stripes[i].lock, memory_order_release);
}

void kernel_owner_forked(void) {
    atomic_flag_clear_explicit(&owners.alloc_lock, memory_order_release);
    for (size_t i = 0; i < OWNER_STRIPES; ++i)
        atomic_flag_clear_explicit(&owners.stripes[i].lock, memory_order_release);
}

void kernel_owner_cache_stats(KernelOwnerCacheStats *out) {
    out->hits = atomic_load_explicit(&owners.hits, memory_order_relaxed);
    out->reads = atomic_load_explicit(&owners.reads, memory_order_relaxed);
    out->racy = atomic_load_explicit(&owners.racy, memory_order_relaxed);
}
