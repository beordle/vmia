// tmpfs (core/fs/tmpfs.h): regular files, directories, symbolic links, FIFOs and sockets in
// memory, as Linux's tmpfs keeps them.
//
// A node is an inode: what a file is. An entry is a name in a directory (Linux's dentry), and
// names one node; a node has as many entries as it has hard links, a directory at most one.
// Open files keep the entry they were opened by, so that renames move their path along and an
// unlinked file still has the path it had, " (deleted)", for /proc/self/fd.
//
// References: a node is held by the entries that name it, by the entries in it (as their
// directory, linked or not), by open files and by its mount (a root). An entry is held while
// linked, by open files, and by the directory it names (its `entry`). A directory and its entry
// hold each other only while the entry is linked: unlinking an entry drops its node. A directory
// handle (KernelFsNode, a working directory or a dirfd's) holds nothing: it carries the node's
// generation, and once the node is gone it is stale and leads nowhere (ENOENT). All of it is
// guarded by the store's lock.
//
// The records are in a store (tmpfs.h), indices of records are index + 1 with 0 for none, and the
// bytes of a file or a link's target are in its memory object (core/host_memory.h), which each
// process opens and maps once (TmpCached) and reads and writes through, under the lock.

#include "kernfs.h"
#include "../abi_wire.h"
#include "core/fs/dcache.h"
#include "core/fs/mount_space.h"
#include "../linux_errno.h"
#include "../host_memory.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "core/event/pipe.h"
#include "core/snapshot/snapshot.h"
#include "core/fs/posix_acl.h"
#include "core/task/policy.h"
#include "core/task/sys_cred.h"
#include "core/util/spare_pool.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MODE_TYPE = 0170000,
    MODE_SOCKET = 0140000,
    MODE_LINK = 0120000,
    MODE_REGULAR = 0100000,
    MODE_DIRECTORY = 0040000,
    MODE_BLOCK = 0060000,
    MODE_CHARACTER = 0020000,
    MODE_FIFO = 0010000,
    DIRENT_SIZE = 20,     // the size tmpfs gives a directory per entry (BOGO_DIRENT_SIZE)
    TOTAL_BLOCKS = 262144, // what statfs reports: 1 GiB of 4096-byte blocks
    PAGE = 4096,
    VIEW_MIN = 64 * 1024,
    // An object's first capacity where the host fixes it but only reserves it (Windows): what the
    // file may grow to before its bytes move to a bigger object.
    CAPACITY_MIN = 1 << 20,
    // A mount's identity in an inode identity (GuestRegion.object): above any inode number.
    IDENTITY_SHIFT = 48,
};

enum {
    MEMFD_CLOEXEC = 1, MEMFD_ALLOW_SEALING = 2, MEMFD_NOEXEC_SEAL = 8, MEMFD_EXEC = 16,
    ADD_SEALS = 1033, GET_SEALS = 1034,
    SEAL_SEAL = 1, SEAL_SHRINK = 2, SEAL_GROW = 4, SEAL_WRITE = 8,
    SEAL_FUTURE_WRITE = 16, SEAL_EXEC = 32,
    ALL_SEALS = SEAL_SEAL | SEAL_SHRINK | SEAL_GROW | SEAL_WRITE | SEAL_FUTURE_WRITE | SEAL_EXEC,
    MEMFD_NAME_CAPACITY = 250,
    SNAPSHOT_XATTRS = 1u << 30,
    SNAPSHOT_MEMFD = 1u << 31, // extension marker in the tmpfs node's serialized mode
};

typedef KernelTmpNodeRecord Node;
typedef KernelTmpEntryRecord Entry;

// What this process has of one node: a handle of its memory object and a view of it, and a FIFO's
// pipe (FIFOs connect the ends one process opens).
typedef struct {
    uint64_t object; // the key `handle` opens; 0: none
    int64_t handle;
    unsigned char *view;
    uint64_t length;
    KernelFifo *fifo;
    uint32_t fifo_generation; // the node's generation the pipe is of
} TmpCached;

struct KernelTmpCache {
    uint32_t high; // slots at or above it were never used
    TmpCached slots[KERNEL_TMPFS_NODES];
};

struct TmpFile {
    KernelTmpFs *fs;
    uint32_t node;
    uint32_t entry;  // the name it was opened by; 0 for the root
    unsigned access_flags; // immutable access, O_PATH and directory bits
    KernelObjectId description; // set when the open file's state moves into the store
    uint32_t description_slot;  // 1-based slot in KernelTmpStore.descriptions (cached at promote/adopt)
    GuestFileDescription *wrapper;
    KernelTmpFileState state; // local state until promotion, including the getdents position
    int released;    // its references went with the process (kernel_tmpfs_process_exit)
    TmpFile *previous, *next; // fs->files
};

KERNEL_SPARE_POOL(tmp_file_spare, TmpFile, 32, sizeof(TmpFile))

static uint32_t next_device = 0x48; // st_dev minors of tmpfs stores of a process's own

static KernelTimespec now(void) {
    int64_t ns = kernel_clock_realtime_ns();
    return (KernelTimespec){ns / 1000000000LL, ns % 1000000000LL};
}

static Node *node_at(const KernelTmpFs *fs, uint32_t index) { return &fs->store->nodes[index - 1]; }
static Entry *entry_at(const KernelTmpFs *fs, uint32_t index) { return &fs->store->entries[index - 1]; }
static KernelTmpMount *mount_of(const KernelTmpFs *fs) { return &fs->store->mounts[fs->mount]; }
static KernelTmpMount *node_mount(const KernelTmpFs *fs, const Node *node) {
    return &fs->store->mounts[node->mount - 1];
}
static uint32_t root_of(const KernelTmpFs *fs) { return mount_of(fs)->root; }

static int is_shm_object(const KernelTmpFs *fs) {
    return !strcmp(mount_of(fs)->name, KERNEL_TMPFS_SHM_OBJECTS);
}

static int shm_file_policy(const TmpFile *file, KernelPolicyShmOp operation) {
    // The open description retains the original name even after shm_unlink.
    return file->entry ? kernel_policy_errno(kernel_policy_shm(operation, entry_at(file->fs, file->entry)->name)) : -LINUX_EPERM;
}

static int is_type(const Node *node, uint32_t type) { return (node->mode & MODE_TYPE) == type; }
static int is_directory(const Node *node) { return is_type(node, MODE_DIRECTORY); }
static int is_device(const Node *node) { return is_type(node, MODE_CHARACTER) || is_type(node, MODE_BLOCK); }

// The instance's broker holds the objects, when the store is the instance's: a node's object is
// then the id of the broker's hold of it (Instance.hold_handle), which any process fetches.
static int objects_shared(const KernelTmpFs *fs) {
    return fs->table && fs->instance && fs->instance->hold_handle && fs->instance->fetch_handle &&
           fs->instance->release_handle;
}

// ---- The lock, and this process's handles and views ----------------------------------------------

static void release_slot(TmpCached *slot) {
    host_memory_unmap(slot->view, slot->length);
    if (slot->object) host_memory_close(slot->handle);
    slot->object = 0;
    slot->handle = 0;
    slot->view = NULL;
    slot->length = 0;
}

static void release_fifo(TmpCached *slot) {
    kernel_fifo_release(slot->fifo);
    slot->fifo = NULL;
}

// Lets go of the views and handles of objects the store dropped since this process last looked,
// and of the pipes of FIFOs that are gone.
static void sweep(KernelTmpFs *fs) {
    uint32_t dropped = atomic_load_explicit(&fs->store->dropped, memory_order_acquire);
    if (dropped == fs->dropped_seen) return;
    fs->dropped_seen = dropped;
    if (!fs->cache) return;
    for (uint32_t index = 1; index <= fs->cache->high; ++index) {
        TmpCached *slot = &fs->cache->slots[index - 1];
        const Node *node = node_at(fs, index);
        if (slot->object && (!node->mount || node->object != slot->object)) release_slot(slot);
        if (slot->fifo && (!node->mount || node->generation != slot->fifo_generation)) release_fifo(slot);
    }
}

static void reap_descriptions(KernelTmpFs *fs);
static void reap_mapped_nodes(KernelTmpFs *fs);
static int node_mapped(const KernelTmpFs *fs, const Node *node);

static void drain_deferred(KernelTmpFs *fs);

// What whoever takes the lock does first: what other processes left for it.
static void locked(KernelTmpFs *fs) {
    sweep(fs);
    reap_descriptions(fs);
    reap_mapped_nodes(fs);
    drain_deferred(fs);
}

// The store's lock is a member's word (core/instance/process_table.h): a file's bytes are an object
// the broker holds, made, fetched and let go of under it, so its holder asks the broker, and the
// broker's process never waits for it (lock_to_release).
static void lock(KernelTmpFs *fs) {
    if (fs->table) kernel_ptable_lock_member_word(fs->table, &fs->store->lock);
    else kernel_mutex_lock(&fs->lock);
    locked(fs);
}

static void unlock(KernelTmpFs *fs) {
    if (fs->table) kernel_ptable_unlock_member_word(&fs->store->lock);
    else kernel_mutex_unlock(&fs->lock);
}

static TmpCached *cached(KernelTmpFs *fs, uint32_t index) {
    if (!fs->cache && !(fs->cache = calloc(1, sizeof(*fs->cache)))) return NULL;
    if (index > fs->cache->high) fs->cache->high = index;
    return &fs->cache->slots[index - 1];
}

// The others let go of their handles of a dropped object at their next look (sweep).
static void dropped(KernelTmpFs *fs) { atomic_fetch_add_explicit(&fs->store->dropped, 1, memory_order_release); }

// Gives up object `key` of node `index`: this process's handle, and the instance's.
static void drop_object(KernelTmpFs *fs, uint32_t index, uint64_t key) {
    TmpCached *slot = fs->cache && index <= fs->cache->high ? &fs->cache->slots[index - 1] : NULL;
    if (slot && slot->object == key) release_slot(slot);
    if (objects_shared(fs)) {
        fs->instance->release_handle(fs->instance, (int64_t)key);
        dropped(fs);
    }
}

// Node `index`'s object, open in this process. Under the lock.
static int handle_of(KernelTmpFs *fs, uint32_t index, TmpCached **out) {
    const Node *node = node_at(fs, index);
    TmpCached *slot = cached(fs, index);
    if (!slot) return -LINUX_ENOMEM;
    if (slot->object != node->object) {
        release_slot(slot);
        if (!node->object) return -LINUX_EIO;
        // Another process made it: a store of this process's own has none it did not make.
        if (!objects_shared(fs)) return -LINUX_EIO;
        int64_t handle;
        int error = fs->instance->fetch_handle(fs->instance, (int64_t)node->object, 0, &handle);
        if (error) return error == -LINUX_EBADF ? -LINUX_EIO : error;
        slot->object = node->object;
        slot->handle = handle;
    }
    *out = slot;
    return 0;
}

static uint64_t view_length(uint64_t capacity, uint64_t need) {
    uint64_t length = VIEW_MIN;
    while (length < need && length < (UINT64_C(1) << 62)) length <<= 1;
    return length < capacity ? length : capacity;
}

// A view in this process of node `index`'s object that covers its first `need` bytes (need is at
// most what the object holds). Under the lock.
static int view_of(KernelTmpFs *fs, uint32_t index, uint64_t need, unsigned char **out) {
    TmpCached *slot;
    int error = handle_of(fs, index, &slot);
    if (error) return error;
    if (slot->length < need || !slot->view) {
        uint64_t length = view_length(node_at(fs, index)->capacity, need);
        unsigned char *view = host_memory_map(slot->handle, length);
        if (!view) return -LINUX_ENOMEM;
        host_memory_unmap(slot->view, slot->length);
        slot->view = view;
        slot->length = length;
    }
    *out = slot->view;
    return 0;
}

// The coherence of node `index`'s object with the guests' shared mappings of it (core/host_memory.h):
// before reading [offset, offset + length) through a view, and after writing it. Under the lock.
static void fetch(KernelTmpFs *fs, uint32_t index, uint64_t offset, uint64_t length) {
    TmpCached *slot;
    if (length && node_at(fs, index)->object && !handle_of(fs, index, &slot))
        host_memory_fetch(slot->handle, offset, length);
}

static void publish(KernelTmpFs *fs, uint32_t index, uint64_t offset, uint64_t length) {
    TmpCached *slot;
    if (length && node_at(fs, index)->object && !handle_of(fs, index, &slot))
        host_memory_publish(slot->handle, offset, length);
}

// ---- What an object holds ------------------------------------------------------------------------
//
// What a file's object holds is a set of pages, which the host keeps and tmpfs asks it for
// (host_memory_extent): Linux's and macOS's memfd or file has holes, a Windows section commits page
// by page, the WebAssembly host marks the pages it grew. A file's bytes its object does not hold read
// as zero and are not touched through a view (on Windows that faults), so a sparse file costs, to
// keep, to read and to save, the pages written to it (refactor/03-files.md, "稀疏文件"). tmpfs keeps
// no list of them: node->reach bounds them (the host is not asked past it), node->charged counts them
// for the mount, and node->holes says whether to ask at all.

static uint64_t page_down(uint64_t at) { return at & ~(uint64_t)(PAGE - 1); }
static uint64_t page_up(uint64_t at) {
    return at > UINT64_MAX - (PAGE - 1) ? UINT64_MAX & ~(uint64_t)(PAGE - 1) : (at + PAGE - 1) & ~(uint64_t)(PAGE - 1);
}

// 1 where an object grows for nothing (POSIX hosts: ftruncate of a memfd or an unlinked file, whose
// pages cost nothing until written). There a file's object reaches its whole size: a guest's
// MAP_SHARED mapping maps the object itself, and must reach every byte below the size, also when
// the file grows under it or the mapping grows (mremap) without asking tmpfs again. Where growing
// holds pages (a Windows section commits them, WebAssembly marks them), a file that has been mapped
// (node->mapped, memory_object_locked) holds them as it grows on WebAssembly, and on Windows as the
// guest touches them (held_on_touch); one never mapped holds what was written.
static int grows_free(void) {
    return host_memory_capacity(1) == UINT64_MAX;
}

// 1 where a page of a guest's shared mapping that the object does not hold is held when the guest
// touches it (Windows: a section's capacity is only reserved, and the worker's exception handler asks
// kernel_tmpfs_touch), so that a mapping holds nothing it was not given or did not touch. Not where
// growing is free (the mapping maps the object, as a POSIX kernel's page faults do it) nor where
// capacity is memory taken at once (WebAssembly: no MMU, whose mappings hold all they reach).
static int held_on_touch(void) {
    return !grows_free() && !host_memory_capacity_committed();
}

// Past this node `index`'s object holds nothing: the page `reach` ends in, within its capacity.
static uint64_t held_bound(const Node *node) {
    if (!node->object) return 0;
    uint64_t bound = page_up(node->reach);
    return bound < node->capacity ? bound : node->capacity;
}

// The run of node `index`'s file from `at` that its object holds all of (*held 1) or none of, to
// *next (more than `at`, at most `end`). A held run takes in the whole of its last page. A file with
// no holes below its size (node->holes 0) holds it all, and the host is not asked; nor past
// held_bound. Under the lock.
static int run_at(KernelTmpFs *fs, uint32_t index, uint64_t at, uint64_t end, uint64_t *next, int *held) {
    const Node *node = node_at(fs, index);
    uint64_t dense = node->holes || !node->object ? 0 : page_up(node->size), bound = held_bound(node);
    *next = end, *held = 0;
    if (at >= end) return 0;
    if (at < dense) {
        *held = 1;
        if (dense < end) *next = dense;
        return 0;
    }
    if (at >= bound) return 0;
    uint64_t stop = end < bound ? end : bound;
    unsigned char *view;
    TmpCached *slot;
    int error = view_of(fs, index, stop, &view);
    if (!error) error = handle_of(fs, index, &slot);
    if (!error) error = host_memory_extent(slot->handle, view, at, stop, next, held);
    if (error) return error;
    if (*next <= at || *next > stop) *next = stop;
    if (*held) *next = page_up(*next) < end ? page_up(*next) : end;
    else if (page_down(*next) > at) *next = page_down(*next);
    return 0;
}

// How many bytes of [from, to) node `index`'s object holds, or (`held` 0) does not. Under the lock.
static int count_held(KernelTmpFs *fs, uint32_t index, uint64_t from, uint64_t to, int held, uint64_t *count) {
    *count = 0;
    for (uint64_t at = from; at < to;) {
        uint64_t next;
        int kind, error = run_at(fs, index, at, to, &next, &kind);
        if (error) return error;
        if (kind == held) *count += next - at;
        at = next;
    }
    return 0;
}

// A new object for node `index` that can hold `size` bytes, holding the pages below the file's size
// the one it has (if any) holds, copied over: the rest reads as zero in the new one too. The old
// one goes.
static int new_object(KernelTmpFs *fs, uint32_t index, uint64_t size) {
    Node *node = node_at(fs, index);
    // Twice what it needs, where the host fixes the capacity but only reserves it: a file that keeps
    // growing moves seldom. Where the capacity is memory taken at once (WebAssembly), what it needs:
    // a small file costs its own size, not 2 MiB (hold() grows by half again, so appends move
    // seldom all the same).
    uint64_t want = size;
    if (!host_memory_capacity_committed()) {
        if (want < CAPACITY_MIN) want = CAPACITY_MIN;
        if (want <= UINT64_MAX / 2) want *= 2;
    }
    uint64_t key = 0, capacity = host_memory_capacity(want);
    int64_t handle, id;
    int error = host_memory_create(want, &handle);
    if (error) return error == -LINUX_ENOMEM ? -LINUX_ENOSPC : error;
    // The broker keeps a copy, which outlives this process; its hold's id names the object.
    if (!objects_shared(fs)) key = ++fs->store->next_object;
    else if (!(error = fs->instance->hold_handle(fs->instance, handle, &id))) key = (uint64_t)id;
    if (error) {
        host_memory_close(handle);
        return error == -LINUX_ENOBUFS ? -LINUX_ENOSPC : error;
    }
    TmpCached fresh = {.object = key, .handle = handle};
    uint64_t end = page_up(node->size) < held_bound(node) ? page_up(node->size) : held_bound(node), kept = 0, reach = 0;
    if (end > capacity) end = capacity;
    if (end) {
        fresh.length = view_length(capacity, end);
        if (!(fresh.view = host_memory_map(handle, fresh.length))) error = -LINUX_ENOSPC;
    }
    for (uint64_t at = 0; !error && at < end;) {
        uint64_t next;
        int held;
        unsigned char *old;
        error = run_at(fs, index, at, end, &next, &held);
        if (!error && held && !(error = host_memory_grow(handle, fresh.view, at, next)) &&
            !(error = view_of(fs, index, next, &old))) {
            fetch(fs, index, at, next - at);
            memcpy(fresh.view + at, old + at, (size_t)(next - at));
            kept += next - at;
            reach = next;
        }
        at = next;
    }
    TmpCached *slot = error ? NULL : cached(fs, index);
    if (!slot) {
        release_slot(&fresh);
        if (objects_shared(fs)) fs->instance->release_handle(fs->instance, (int64_t)key);
        return error ? error : -LINUX_ENOMEM;
    }
    if (node->object) drop_object(fs, index, node->object);
    release_slot(slot);
    *slot = (TmpCached){.object = key, .handle = fresh.handle, .view = fresh.view, .length = fresh.length,
                        .fifo = slot->fifo, .fifo_generation = slot->fifo_generation};
    node_mount(fs, node)->bytes += kept - node->charged;
    node->object = key;
    node->capacity = capacity;
    node->reach = reach;
    node->charged = kept;
    return 0;
}

// Makes node `index`'s object hold [from, to) for a write there (`writing`), and reach `to`, making
// it, or a bigger one, when it has none that can. Where growing holds pages (!grows_free), they are
// held for a mapping too (memory_object_locked and resize on WebAssembly, kernel_tmpfs_touch on
// Windows); on a POSIX host the object then only grows to reach `to`, and a page is held once it is
// written. Only those pages are asked of the host: a write a TiB past the end commits on Windows the
// page written. The mount is charged for the pages held that were not. With `from` == `to` a page
// boundary, it only makes the object's capacity reach `to`. Under the lock.
static int hold(KernelTmpFs *fs, uint32_t index, uint64_t from, uint64_t to, int writing) {
    Node *node = node_at(fs, index);
    if (to > (uint64_t)INT64_MAX) return -LINUX_EFBIG;
    uint64_t lo = page_down(from), hi = from < to ? page_up(to) : lo, fresh = 0;
    int error = writing || !grows_free() ? count_held(fs, index, lo, hi, 0, &fresh) : 0;
    if (error) return error;
    const KernelTmpMount *super = node_mount(fs, node);
    if (super->max_bytes && fresh > super->max_bytes - super->bytes) return -LINUX_ENOSPC;
    if (!node->object || hi > node->capacity) {
        // A fixed-size host section cannot be replaced while shared views still use it.
        if (node->object && node->memfd && node_mapped(fs, node)) return -LINUX_EBUSY;
        // Half again what it could hold, so that appends move it seldom.
        uint64_t want = node->object ? node->capacity + node->capacity / 2 : 0;
        if (want < hi) want = hi;
        if ((error = new_object(fs, index, want))) return error;
        // The new one holds what the file has below its size: what the old held past it is gone.
        if ((writing || !grows_free()) && (error = count_held(fs, index, lo, hi, 0, &fresh))) return error;
    }
    // Where growing is free the object reaches half again as far, so appends seldom ask the host.
    uint64_t target = hi;
    if (grows_free() && hi > node->reach) {
        uint64_t further = node->reach + node->reach / 2;
        if (further <= (uint64_t)INT64_MAX && page_up(further) > target) target = page_up(further);
    }
    if (grows_free() ? target > node->reach : fresh != 0) {
        unsigned char *view;
        TmpCached *slot;
        error = view_of(fs, index, target, &view);
        if (!error) error = handle_of(fs, index, &slot);
        if (!error) error = host_memory_grow(slot->handle, view, lo, target);
        if (error) return error == -LINUX_ENOMEM ? -LINUX_ENOSPC : error;
    }
    if (target > node->reach) node->reach = target;
    node_mount(fs, node)->bytes += fresh;
    node->charged += fresh;
    return 0;
}

// A file that may have holes (node->holes) has none once its object holds every page below its
// size, and run_at then answers without asking the host. A file made at its full size and then
// written (an installer's fallocate or ftruncate, then the bytes) would otherwise ask the host's
// lseek on every read for good. Looked at when node->charged, the bytes held, reaches the size, with
// one walk of the host's extents. Under the lock.
static void settle_holes(KernelTmpFs *fs, uint32_t index) {
    Node *node = node_at(fs, index);
    uint64_t span = page_up(node->size), missing;
    if (!node->holes || !node->object || node->charged < span) return;
    if (!count_held(fs, index, 0, span, 0, &missing) && !missing) node->holes = 0;
}

// Makes node `index`'s object hold [from, to) and returns a view of it there, for a write. Under
// the lock.
static int hold_view(KernelTmpFs *fs, uint32_t index, uint64_t from, uint64_t to, unsigned char **view) {
    int error = hold(fs, index, from, to, 1);
    return error ? error : view_of(fs, index, to, view);
}

// Copies [offset, offset + length) of node `index` to `buffer`: what its object does not hold reads
// as zero, and is not looked at. Under the lock.
static int read_bytes(KernelTmpFs *fs, uint32_t index, uint64_t offset, void *buffer, uint64_t length) {
    unsigned char *out = buffer;
    for (uint64_t at = offset, end = offset + length; at < end;) {
        uint64_t next;
        int held, error = run_at(fs, index, at, end, &next, &held);
        unsigned char *view;
        if (!error && held && !(error = view_of(fs, index, next, &view))) {
            fetch(fs, index, at, next - at);
            memcpy(out + (at - offset), view + at, (size_t)(next - at));
        } else if (!error) {
            memset(out + (at - offset), 0, (size_t)(next - at));
        }
        if (error) return error;
        at = next;
    }
    return 0;
}

// Zeroes what node `index`'s object holds of [from, to); the rest reads as zero already. Under the
// lock.
static int zero_held(KernelTmpFs *fs, uint32_t index, uint64_t from, uint64_t to) {
    for (uint64_t at = from; at < to;) {
        uint64_t next;
        int held, error = run_at(fs, index, at, to, &next, &held);
        unsigned char *view;
        if (!error && held && !(error = view_of(fs, index, next, &view))) {
            memset(view + at, 0, (size_t)(next - at));
            publish(fs, index, at, next - at);
        }
        if (error) return error;
        at = next;
    }
    return 0;
}

// Zeroes what node `index` will read between its size and `end` (its new size), before it grows
// there. Only what its object holds there can be anything but zero: what the file no longer held
// after a shrink the host did not take back (host_memory_trim), or what a shared mapping wrote past
// the end. The rest is not held and reads as zero, so a sparse file (ftruncate, a write far past
// the end, a snapshot's file) costs no more than the pages it holds, whatever its size. The pages
// from `gap` to `end` are not held after it grows (gap is where the caller holds them from), and
// the file may have holes from then on (node->holes). Under the lock.
static int zero_tail(KernelTmpFs *fs, uint32_t index, uint64_t end, uint64_t gap) {
    Node *node = node_at(fs, index);
    int error = zero_held(fs, index, node->size, end);
    if (!error && page_up(node->size) < gap) node->holes = 1;
    return error;
}

// Sets a node's size, keeping its contents up to it and zeroing what it grows by. Growing holds
// nothing but where the file is mapped and capacity is memory (WebAssembly): a file of a TiB costs
// on every host what was written to it. A mapped file's object reaches the new size where the
// mapping is held as it is touched (held_on_touch), so that a touch below it can be held.
static int resize(KernelTmpFs *fs, uint32_t index, uint64_t size) {
    Node *node = node_at(fs, index);
    if (size > (uint64_t)INT64_MAX) return -LINUX_EFBIG;
    if (size > node->size) {
        int error = zero_tail(fs, index, size, page_up(size));
        if (!error && node->mapped && held_on_touch()) error = hold(fs, index, page_up(size), page_up(size), 0);
        else if (!error && (grows_free() || node->mapped)) error = hold(fs, index, node->size, size, 0);
        if (error) return error;
    } else if (size < node->size && node->object && size < node->reach) {
        // Where the host can, what the file no longer holds goes back to it, and its mount no longer
        // counts it.
        TmpCached *slot;
        uint64_t freed;
        if (!count_held(fs, index, page_up(size), held_bound(node), 1, &freed) && !handle_of(fs, index, &slot) &&
            !host_memory_trim(slot->handle, size)) {
            if (freed > node->charged) freed = node->charged; // a guest's mapping wrote what was not charged
            node_mount(fs, node)->bytes -= freed;
            node->charged -= freed;
            node->reach = size;
        }
    }
    __atomic_store_n(&node->size, size, __ATOMIC_RELAXED); // read without the lock: file_size
    if (!size) node->holes = 0;
    return 0;
}

// ---- Nodes and entries ---------------------------------------------------------------------------

static void touch_atime(Node *node) {
    // Linux's relatime: a read updates the access time once it is not after the last change, or a
    // day old.
    KernelTimespec time = now();
    int stale = node->atime.sec < node->mtime.sec ||
                (node->atime.sec == node->mtime.sec && node->atime.nsec <= node->mtime.nsec) ||
                node->atime.sec < node->ctime.sec ||
                (node->atime.sec == node->ctime.sec && node->atime.nsec <= node->ctime.nsec) ||
                time.sec - node->atime.sec >= 24 * 60 * 60;
    if (stale) node->atime = time;
}

static void changed(Node *node) { node->mtime = node->ctime = now(); }

// Who may do what to a node is core/'s to decide, from what stat says (core/fd/sys_file.c,
// "Permissions"): a tmpfs checks nothing itself.

static uint32_t node_alloc(KernelTmpStore *store) {
    uint32_t index;
    if (store->free_nodes) {
        index = store->free_nodes;
        store->free_nodes = store->nodes[index - 1].next_free;
    } else if (store->used_nodes < KERNEL_TMPFS_NODES) {
        index = ++store->used_nodes;
    } else {
        return 0;
    }
    Node *node = &store->nodes[index - 1];
    uint32_t generation = node->generation;
    memset(node, 0, sizeof(*node));
    node->generation = generation;
    return index;
}

static uint32_t entry_alloc(KernelTmpStore *store) {
    uint32_t index;
    if (store->free_entries) {
        index = store->free_entries;
        store->free_entries = store->entries[index - 1].next_free;
    } else if (store->used_entries < KERNEL_TMPFS_ENTRIES) {
        index = ++store->used_entries;
    } else {
        return 0;
    }
    Entry *entry = &store->entries[index - 1];
    memset(entry, 0, offsetof(Entry, name));
    entry->name[0] = 0;
    return index;
}

// A new node of `mode` in mount `mount` (index + 1), with the caller's reference: `owner`'s, which
// core/ decided (KernelNewOwner), or else the calling thread's file-system ids, or the directory's
// group when that is set-group-ID (kernel_cred_new_owner). 0 when the store is full.
static int acl_inherit(KernelTmpFs *fs, uint32_t index, uint32_t dir, uint32_t umask);
static void node_unref(KernelTmpFs *fs, uint32_t index);

static uint32_t node_new(KernelTmpFs *fs, uint32_t mount, uint32_t mode, uint32_t dir, const KernelNewOwner *owner) {
    KernelTmpMount *super = &fs->store->mounts[mount - 1];
    if (super->max_inodes && super->inodes >= super->max_inodes) return 0;
    uint32_t index = node_alloc(fs->store);
    if (!index) return 0;
    Node *node = node_at(fs, index);
    KernelStat directory = {0};
    if (dir) {
        const Node *parent = node_at(fs, dir);
        directory = (KernelStat){.mode = parent->mode, .uid = parent->uid, .gid = parent->gid};
    }
    kernel_cred_new_owner(kernel_cred_current(), dir ? &directory : NULL, &mode, &node->uid, &node->gid);
    if (owner) {
        node->uid = owner->uid;
        node->gid = owner->gid;
    }
    node->mode = mode;
    node->mount = mount;
    node->ino = ++fs->store->next_ino;
    node->refcount = 1;
    node->next_cookie = 2;
    node->atime = node->mtime = node->ctime = now();
    ++fs->store->mounts[mount - 1].inodes;
    // What a guest's call makes takes its permissions from the directory's default ACL, or else
    // loses the caller's umask (KernelFsOps.posix_acl).
    if (owner && acl_inherit(fs, index, dir, owner->umask)) {
        node_unref(fs, index);
        return 0;
    }
    return index;
}

static void entry_unref(KernelTmpFs *fs, uint32_t entry);

static int node_mapped(const KernelTmpFs *fs, const Node *node) {
    return kernel_object_valid(node->mapping) && kernel_object_live(fs->instance->objects, node->mapping);
}

// Values have no holes. Moving a value preserves the entry and its inode.
static void xattr_erase(KernelTmpStore *store, KernelTmpXattr *attr) {
    uint32_t offset = attr->offset, size = attr->size;
    uint32_t end = offset + size;
    if (size) {
        memmove(store->xattr_values + offset, store->xattr_values + end, store->xattr_bytes - end);
        store->xattr_bytes -= size;
        for (unsigned i = 0; i < KERNEL_TMPFS_XATTRS; ++i)
            if (store->xattrs[i].node && store->xattrs[i].offset >= end) store->xattrs[i].offset -= size;
    }
    --store->nodes[attr->node - 1].xattrs;
    attr->node = 0;
}

static int xattr_assign(KernelTmpStore *store, KernelTmpXattr *attr, uint32_t index, const char *name,
                        const void *value, size_t size) {
    if (!attr || size > KERNEL_TMPFS_XATTR_BYTES - store->xattr_bytes + (attr->node ? attr->size : 0))
        return -LINUX_ENOSPC;
    if (attr->node) xattr_erase(store, attr);
    *attr = (KernelTmpXattr){.node = index, .size = (uint32_t)size};
    strcpy(attr->name, name);
    if (size) {
        attr->offset = store->xattr_bytes;
        memcpy(store->xattr_values + attr->offset, value, size);
        store->xattr_bytes += (uint32_t)size;
    }
    ++store->nodes[index - 1].xattrs;
    return 0;
}

static KernelTmpXattr *xattr_find(KernelTmpStore *store, uint32_t index, const char *name) {
    for (unsigned i = 0; store->nodes[index - 1].xattrs && i < KERNEL_TMPFS_XATTRS; ++i)
        if (store->xattrs[i].node == index && !strcmp(name, store->xattrs[i].name)) return &store->xattrs[i];
    return NULL;
}

static KernelTmpXattr *xattr_free(KernelTmpStore *store) {
    for (unsigned i = 0; i < KERNEL_TMPFS_XATTRS; ++i)
        if (!store->xattrs[i].node) return &store->xattrs[i];
    return NULL;
}

// ---- POSIX ACLs (core/fs/posix_acl.h; refactor/15-credentials.md, section 26) -----------------
//
// A node's ACLs are its attributes system.posix_acl_access and system.posix_acl_default, kept in
// the store's attribute table as kernel_acl_encode writes them, so a snapshot and every process
// that shares the store see them as they see the node's mode. Under the lock, like the mode.

// Node `index`'s ACL `name` into `out`: its entries, 0 when it has none.
static unsigned acl_of(KernelTmpFs *fs, uint32_t index, const char *name, KernelAcl *out) {
    const KernelTmpXattr *attr = xattr_find(fs->store, index, name);
    out->count = 0;
    if (attr && kernel_acl_decode(fs->store->xattr_values + attr->offset, attr->size, out)) out->count = 0;
    return out->count;
}

// Keeps `acl` as node `index`'s `name`, or takes it away when it has no entries.
static int acl_store(KernelTmpFs *fs, uint32_t index, const char *name, const KernelAcl *acl) {
    KernelTmpXattr *attr = xattr_find(fs->store, index, name);
    if (!acl->count) {
        if (attr) xattr_erase(fs->store, attr);
        return 0;
    }
    unsigned char value[KERNEL_ACL_MAX_BYTES];
    size_t size = kernel_acl_encode(acl, value);
    return xattr_assign(fs->store, attr ? attr : xattr_free(fs->store), index, name, value, size);
}

// posix_acl_create: a new node's access ACL and permissions from directory `dir`'s default ACL,
// which a directory also inherits as its own; without one, the permissions lose `umask`.
static int acl_inherit(KernelTmpFs *fs, uint32_t index, uint32_t dir, uint32_t umask) {
    Node *node = node_at(fs, index);
    if (is_type(node, MODE_LINK)) return 0;
    KernelAcl inherited, access;
    if (!dir || !acl_of(fs, dir, KERNEL_ACL_DEFAULT, &inherited)) {
        node->mode &= ~(umask & 0777);
        return 0;
    }
    int error = is_directory(node) ? acl_store(fs, index, KERNEL_ACL_DEFAULT, &inherited) : 0;
    uint32_t mode = node->mode;
    if (!error && kernel_acl_create(&inherited, &mode, &access)) error = acl_store(fs, index, KERNEL_ACL_ACCESS, &access);
    node->mode = mode;
    return error;
}

// posix_acl_chmod: a change of node `index`'s permissions changes its access ACL with them.
static void acl_chmod(KernelTmpFs *fs, uint32_t index) {
    KernelAcl acl;
    if (!acl_of(fs, index, KERNEL_ACL_ACCESS, &acl)) return;
    kernel_acl_chmod(&acl, node_at(fs, index)->mode);
    (void)acl_store(fs, index, KERNEL_ACL_ACCESS, &acl); // the same size: it has its room
}

// The permission node `index` gives the calling thread for `access` (KERNEL_MAY_*), its access ACL
// included (generic_permission).
static int node_permission(KernelTmpFs *fs, uint32_t index, unsigned access) {
    const KernelCredentials *cred = kernel_cred_current();
    if (!cred) return 0;
    const Node *node = node_at(fs, index);
    KernelAcl acl;
    (void)acl_of(fs, index, KERNEL_ACL_ACCESS, &acl);
    return kernel_cred_permission_acl(cred, node->mode, node->uid, node->gid, &acl, access);
}

// get, set and remove of an ACL attribute (vfs_get_acl, vfs_set_acl, vfs_remove_acl and
// simple_set_acl): no permission of the file's is asked to read one; to change one the caller
// must own the file or have CAP_FOWNER; an access ACL that says no more than a mode is the mode.
static int64_t acl_xattr(KernelTmpFs *fs, uint32_t index, KernelXattrOperation op, const char *name, void *value,
                         size_t size) {
    KernelTmpStore *store = fs->store;
    Node *node = node_at(fs, index);
    if (is_type(node, MODE_LINK)) return -LINUX_EOPNOTSUPP;
    int access = kernel_acl_kind(name) == 1;
    if (op == KXATTR_GET) {
        const KernelTmpXattr *attr = xattr_find(store, index, name);
        if (!attr) return -LINUX_ENODATA;
        if (size && size < attr->size) return -LINUX_ERANGE;
        if (size) memcpy(value, store->xattr_values + attr->offset, attr->size);
        return attr->size;
    }
    KernelAcl acl = {0};
    int error = op == KXATTR_SET ? kernel_acl_decode(value, size, &acl) : 0;
    if (error) return error;
    if (!access && !is_directory(node)) return acl.count ? -LINUX_EACCES : 0;
    const KernelCredentials *cred = kernel_cred_current();
    if (cred && !kernel_cred_owns(cred, node->uid)) return -LINUX_EPERM;
    if (acl.count && (error = kernel_acl_valid(&acl))) return error;
    uint32_t mode = node->mode;
    if (access) {
        // posix_acl_update_mode
        if (acl.count && !kernel_acl_equiv_mode(&acl, &mode)) acl.count = 0;
        if (cred && !kernel_cred_in_group(cred, node->gid) && !kernel_cred_capable(cred, KERNEL_CAP_FSETID))
            mode &= ~02000u; // S_ISGID
    }
    if ((error = acl_store(fs, index, name, &acl))) return error;
    node->mode = mode;
    node->ctime = now();
    return 0;
}

static int64_t xattr_node(KernelTmpFs *fs, uint32_t index, KernelXattrOperation op,
                          const char *name, void *value, size_t size, unsigned flags) {
    KernelTmpStore *store = fs->store;
    Node *node = node_at(fs, index);
    const KernelCredentials *cred = kernel_cred_current();
    int privileged = !cred || kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN);
    int write = op == KXATTR_SET || op == KXATTR_REMOVE;
    if (write && (node_mount(fs, node)->flags & KERNEL_MOUNT_READ_ONLY)) return -LINUX_EROFS;
    if (op == KXATTR_LIST) {
        size_t total = 0;
        for (unsigned i = 0; i < KERNEL_TMPFS_XATTRS; ++i) {
            const KernelTmpXattr *attr = &store->xattrs[i];
            if (attr->node != index || (!privileged && !strncmp(attr->name, "trusted.", 8))) continue;
            size_t length = strlen(attr->name) + 1;
            if (size && length > size - total) return -LINUX_ERANGE;
            if (size) memcpy((char *)value + total, attr->name, length);
            total += length;
        }
        return (int64_t)total;
    }
    if (kernel_acl_kind(name)) return acl_xattr(fs, index, op, name, value, size);
    // xattr_permission: only a user attribute asks the file's permission; the VFS leaves trusted.*
    // to CAP_SYS_ADMIN and security.* to the file system.
    int error = 0;
    if (!strncmp(name, "user.", 5) && name[5]) {
        if (!is_type(node, MODE_REGULAR) && !is_directory(node)) return write ? -LINUX_EPERM : -LINUX_ENODATA;
        if (write && is_directory(node) && (node->mode & 01000) && cred && cred->fsuid != node->uid &&
            !kernel_cred_capable(cred, KERNEL_CAP_FOWNER)) return -LINUX_EPERM;
        error = node_permission(fs, index, write ? KERNEL_MAY_WRITE : KERNEL_MAY_READ);
    } else if (!strncmp(name, "trusted.", 8) && name[8]) {
        if (!privileged) return write ? -LINUX_EPERM : -LINUX_ENODATA;
    } else if (!strcmp(name, KERNEL_FCAPS_XATTR)) {
        // Checked and converted where the call is (core/fd/sys_file.c); kept as given.
    } else if (!strcmp(name, "security.selinux")) {
        // Without an LSM these labels are inode metadata. No policy decisions use their contents.
        if (write && !privileged) return -LINUX_EPERM;
    } else {
        return -LINUX_EOPNOTSUPP;
    }
    if (error) return error;
    KernelTmpXattr *attr = NULL, *free_slot = NULL;
    for (unsigned i = 0; i < KERNEL_TMPFS_XATTRS; ++i) {
        KernelTmpXattr *candidate = &store->xattrs[i];
        if (candidate->node == index && !strcmp(name, candidate->name)) {
            attr = candidate;
            break;
        }
        if (!candidate->node && !free_slot) free_slot = candidate;
    }
    if (op == KXATTR_GET) {
        if (!attr) return -LINUX_ENODATA;
        if (size && size < attr->size) return -LINUX_ERANGE;
        if (size && attr->size) memcpy(value, store->xattr_values + attr->offset, attr->size);
        return attr->size;
    }
    if (op == KXATTR_REMOVE) {
        if (!attr) return -LINUX_ENODATA;
        xattr_erase(store, attr);
    } else {
        if (attr && (flags & KXATTR_CREATE)) return -LINUX_EEXIST;
        if (!attr && (flags & KXATTR_REPLACE)) return -LINUX_ENODATA;
        error = xattr_assign(store, attr ? attr : free_slot, index, name, value, size);
        if (error) return error;
    }
    node->ctime = now();
    return 0;
}

static void node_unref(KernelTmpFs *fs, uint32_t index) {
    if (!index) return;
    Node *node = node_at(fs, index);
    if (--node->refcount > 0) return;
    if (node->ashmem)
        for (unsigned i = 0; i < KERNEL_ASHMEM_RANGES; ++i)
            if (fs->store->ashmem_ranges[i].node == index) fs->store->ashmem_ranges[i].node = 0;
    if (node_mapped(fs, node)) {
        node->next_free = fs->store->mapped_only;
        fs->store->mapped_only = index;
        return;
    }
    for (unsigned i = 0; node->xattrs && i < KERNEL_TMPFS_XATTRS; ++i)
        if (fs->store->xattrs[i].node == index) xattr_erase(fs->store, &fs->store->xattrs[i]);
    uint32_t own = node->entry;
    KernelTmpMount *mount = node_mount(fs, node);
    mount->bytes -= node->charged;
    --mount->inodes;
    if (node->object) drop_object(fs, index, node->object);
    TmpCached *slot = fs->cache && index <= fs->cache->high ? &fs->cache->slots[index - 1] : NULL;
    if (slot && slot->fifo) release_fifo(slot);
    node->mount = 0;
    node->object = 0;
    ++node->generation;
    node->next_free = fs->store->free_nodes;
    fs->store->free_nodes = index;
    if (own) entry_unref(fs, own);
}

static void entry_unref(KernelTmpFs *fs, uint32_t index) {
    Entry *entry = entry_at(fs, index);
    if (--entry->refcount > 0) return;
    uint32_t dir = entry->dir;
    entry->dir = 0;
    entry->next_free = fs->store->free_entries;
    fs->store->free_entries = index;
    node_unref(fs, dir);
}

// A mapping can outlive every FD. The next store operation reaps orphaned memfds
// after their last shared mapping goes away.
static void reap_mapped_nodes(KernelTmpFs *fs) {
    for (uint32_t *link = &fs->store->mapped_only; *link;) {
        uint32_t index = *link;
        Node *node = node_at(fs, index);
        if (node_mapped(fs, node)) {
            link = &node->next_free;
        } else {
            *link = node->next_free;
            node->refcount = 1;
            node_unref(fs, index);
        }
    }
}

static void reap_descriptions(KernelTmpFs *fs) {
    if (!fs->instance || !fs->instance->objects) return;
    KernelObjectId id;
    uint32_t slot = 0;
    while (kernel_object_valid(id = kernel_object_take_retired_description(fs->instance->objects, &slot))) {
        if (!slot || slot > KERNEL_TMPFS_DESCRIPTIONS) continue;
        KernelTmpDescription *description = &fs->store->descriptions[slot - 1u];
        if (!kernel_object_same(description->id, id)) continue;
        uint32_t node = description->node, entry = description->entry;
        *description = (KernelTmpDescription){0};
        KERNEL_SLOT_POOL_FREE(fs->store, description_pool, slot);
        if (entry) entry_unref(fs, entry);
        node_unref(fs, node);
    }
}

static uint32_t tmp_description_slot(const KernelTmpFs *fs, KernelObjectId id) {
    if (!fs->instance || !fs->instance->objects) return 0;
    uint32_t slot = kernel_object_aux_slot(fs->instance->objects, id);
    if (!slot || slot > KERNEL_TMPFS_DESCRIPTIONS) return 0;
    return kernel_object_same(fs->store->descriptions[slot - 1u].id, id) ? slot : 0;
}

// An entry in `dir` that is not linked yet, with the caller's reference; 0 when the store is full.
static uint32_t entry_new(KernelTmpFs *fs, uint32_t dir, const char *name) {
    if (strlen(name) > KERNEL_NAME_MAX) return 0;
    uint32_t index = entry_alloc(fs->store);
    if (!index) return 0;
    Entry *entry = entry_at(fs, index);
    strcpy(entry->name, name);
    entry->dir = dir;
    ++node_at(fs, dir)->refcount;
    entry->refcount = 1;
    return index;
}

static inline uint32_t entry_name_hash(uint32_t dir, const char *name) {
    uint32_t h = 2166136261u ^ (dir * 2654435761u);
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

// Puts a linked entry at the end of its directory, with the next cookie.
static void entry_append(KernelTmpFs *fs, uint32_t index) {
    Entry *entry = entry_at(fs, index);
    Node *dir = node_at(fs, entry->dir);
    entry->next = 0;
    entry->prev = dir->last;
    entry->cookie = dir->next_cookie++;
    if (dir->last) entry_at(fs, dir->last)->next = index;
    else dir->first = index;
    dir->last = index;
    ++dir->entry_count;
    ++dir->dir_version;
    uint32_t h = entry_name_hash(entry->dir, entry->name);
    uint32_t bucket = h & (KERNEL_TMPFS_HASH_BUCKETS - 1u);
    entry->name_hash = h;
    entry->hash_next = fs->store->entry_hash[bucket];
    fs->store->entry_hash[bucket] = index;
    if (is_directory(node_at(fs, entry->node))) ++dir->subdirectories;
    changed(dir);
}

static void entry_remove(KernelTmpFs *fs, uint32_t index) {
    Entry *entry = entry_at(fs, index);
    Node *dir = node_at(fs, entry->dir);
    if (entry->prev) entry_at(fs, entry->prev)->next = entry->next;
    else dir->first = entry->next;
    if (entry->next) entry_at(fs, entry->next)->prev = entry->prev;
    else dir->last = entry->prev;
    entry->prev = 0;
    entry->next = 0;
    if (dir->entry_count) --dir->entry_count;
    ++dir->dir_version;
    uint32_t bucket = entry->name_hash & (KERNEL_TMPFS_HASH_BUCKETS - 1u);
    uint32_t *link = &fs->store->entry_hash[bucket];
    while (*link) {
        if (*link == index) {
            *link = entry->hash_next;
            entry->hash_next = 0;
            break;
        }
        link = &entry_at(fs, *link)->hash_next;
    }
    if (is_directory(node_at(fs, entry->node))) --dir->subdirectories;
    changed(dir);
}

// Links a new name for `node` in `dir`. Returns the entry, which the directory holds, or 0.
static uint32_t link_node(KernelTmpFs *fs, uint32_t dir, const char *name, uint32_t node) {
    uint32_t index = entry_new(fs, dir, name);
    if (!index) return 0;
    Entry *entry = entry_at(fs, index);
    Node *target = node_at(fs, node);
    entry->node = node;
    ++target->refcount;
    ++target->links;
    entry->linked = 1;
    if (is_directory(target)) {
        target->entry = index;
        ++entry->refcount;
    }
    entry_append(fs, index);
    target->ctime = now();
    return index;
}

// Removes a linked entry from its directory, which drops the node it named.
static void unlink_entry(KernelTmpFs *fs, uint32_t index) {
    Entry *entry = entry_at(fs, index);
    uint32_t node = entry->node;
    entry_remove(fs, index);
    entry->linked = 0;
    entry->node = 0;
    --node_at(fs, node)->links;
    node_at(fs, node)->ctime = now();
    entry_unref(fs, index);
    node_unref(fs, node);
}

// Moves a linked entry to `dir` as `name`.
static void move_entry(KernelTmpFs *fs, uint32_t index, uint32_t dir, const char *name) {
    assert(index && dir); // a linked entry, to a directory: records count from 1
    entry_remove(fs, index);
    Entry *entry = entry_at(fs, index);
    strcpy(entry->name, name);
    uint32_t previous = entry->dir;
    entry->dir = dir;
    ++node_at(fs, dir)->refcount;
    entry_append(fs, index);
    node_at(fs, entry->node)->ctime = now();
    node_unref(fs, previous);
}

static uint32_t find(const KernelTmpFs *fs, uint32_t dir, const char *name) {
    uint32_t h = entry_name_hash(dir, name);
    uint32_t bucket = h & (KERNEL_TMPFS_HASH_BUCKETS - 1u);
    for (uint32_t at = fs->store->entry_hash[bucket]; at; at = entry_at(fs, at)->hash_next) {
        const Entry *e = entry_at(fs, at);
        if (e->name_hash == h && e->dir == dir && !strcmp(e->name, name)) return at;
    }
    return 0;
}

// A directory still in the tree: entries can be added to it.
static int attached(const KernelTmpFs *fs, uint32_t dir) {
    const Node *node = node_at(fs, dir);
    return dir == root_of(fs) || (node->entry && entry_at(fs, node->entry)->linked);
}

// The directory a handle names: the root for 0, else a node of this mount whose generation is the
// handle's; 0 when that node is gone.
static uint32_t directory(const KernelTmpFs *fs, KernelFsNode handle) {
    if (!handle.handle) return root_of(fs);
    uint32_t index = (uint32_t)handle.handle;
    if (!index || index > KERNEL_TMPFS_NODES) return 0;
    const Node *node = node_at(fs, index);
    return node->mount == fs->mount + 1 && node->generation == (uint32_t)(handle.handle >> 32) ? index : 0;
}

// The handle is 64 bits on every host (KernelFsNode): never through uintptr_t, which on a 32-bit
// one (wasm32) would drop the generation, and a directory whose node was used before (a removed
// file's) would then lead nowhere.
static KernelFsNode handle_of_node(const KernelTmpFs *fs, uint32_t index) {
    return (KernelFsNode){.handle = (uint64_t)node_at(fs, index)->generation << 32 | index};
}

// ---- Lookup -----------------------------------------------------------------------------------

// Where a path led. `node` is what it names, 0 when its last component is missing; `entry` is the
// entry its last component is, in directory `dir`. A path that does not end in a name ("", or a
// link's target ending in "." or "..") has neither.
typedef struct {
    uint32_t dir;
    uint32_t entry;
    uint32_t node;
    int trailing_slash; // the last link's target ended in "/": a directory is meant
    KernelWalk walk;    // walk.name is the last component
} TmpLookup;

// Walks `path` below `start`, following symbolic links but the last component's unless `follow`.
// An absolute link target starts from the root, and ".." stops there (tmpfs.h: core/ resolves
// links across mounts).
static int walk(KernelTmpFs *fs, uint32_t start, const char *path, int follow, TmpLookup *out) {
    *out = (TmpLookup){.node = start};
    if (!start) return -LINUX_ENOENT;
    int error = kernel_walk_init(&out->walk, path);
    if (error) return error;
    uint32_t current = start;
    for (;;) {
        int step = kernel_walk_next(&out->walk);
        if (step < 0) return step;
        if (step == KERNEL_WALK_END) {
            out->trailing_slash = out->walk.trailing_slash;
            if (out->node && out->trailing_slash && !is_directory(node_at(fs, out->node))) return -LINUX_ENOTDIR;
            return 0;
        }
        if (!is_directory(node_at(fs, current))) return -LINUX_ENOTDIR;
        out->dir = 0;
        out->entry = 0;
        if (step == KERNEL_WALK_DOT) {
            out->node = current;
            continue;
        }
        if (step == KERNEL_WALK_DOTDOT) {
            if (current == root_of(fs)) continue;
            if (!attached(fs, current)) return -LINUX_ENOENT;
            current = out->node = entry_at(fs, node_at(fs, current)->entry)->dir;
            continue;
        }
        uint32_t entry = find(fs, current, out->walk.name);
        if (!entry) {
            if (!out->walk.last) return -LINUX_ENOENT;
            out->dir = current;
            out->node = 0;
            continue;
        }
        uint32_t index = entry_at(fs, entry)->node;
        Node *node = node_at(fs, index);
        if (is_type(node, MODE_LINK) && (follow || !out->walk.last)) {
            unsigned char *target = NULL;
            if (node->size && (error = view_of(fs, index, node->size, &target))) return error;
            int absolute = kernel_walk_follow(&out->walk, (const char *)target, node->size);
            if (absolute < 0) return absolute;
            if (absolute) current = root_of(fs);
            out->node = current;
            continue;
        }
        out->dir = current;
        out->entry = entry;
        out->node = current = index;
    }
}

// A path that must name something.
static int lookup(KernelTmpFs *fs, KernelFsNode dir, const char *path, int follow, TmpLookup *out) {
    int error = walk(fs, directory(fs, dir), path, follow, out);
    return error ? error : out->node ? 0 : -LINUX_ENOENT;
}

// A path whose last component is to be made: where it goes, checked as Linux checks before it
// adds a name to a directory.
static int lookup_new(KernelTmpFs *fs, KernelFsNode dir, const char *path, TmpLookup *out) {
    int error = walk(fs, directory(fs, dir), path, 0, out);
    if (error) return error;
    if (out->node || !out->dir) return -LINUX_EEXIST;
    return attached(fs, out->dir) ? 0 : -LINUX_ENOENT;
}

// ---- Describing -------------------------------------------------------------------------------

// The path of `entry` inside the file system ("/" for 0, the root), with `suffix` after it.
static int entry_path(const KernelTmpFs *fs, uint32_t entry, const char *suffix, char *out, size_t cap) {
    char buffer[KERNEL_PATH_MAX];
    size_t position = sizeof(buffer);
    buffer[--position] = 0;
    for (uint32_t at = entry; at;) {
        const Entry *record = entry_at(fs, at);
        size_t length = strlen(record->name);
        if (position < length + 1) return -LINUX_ENAMETOOLONG;
        position -= length;
        memcpy(buffer + position, record->name, length);
        buffer[--position] = '/';
        at = record->dir == root_of(fs) ? 0 : node_at(fs, record->dir)->entry;
    }
    if (!entry) buffer[--position] = '/';
    int length = snprintf(out, cap, "%s%s", buffer + position, suffix);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

// Without the store's lock, as Linux reads i_size (i_size_read): the nodes lie in the store's own
// array and an open file's node stays, and its size is stored whole (__atomic_store_n wherever it
// changes). A guest's code in a shared mapping of a memfd (ART's code cache) is checked on every
// run of a block (core/mm, guest_file_end), and under the lock that was a twentieth of an Android
// boot, the instance's processes waiting for one another.
static int64_t file_size(void *object) {
    TmpFile *file = object;
    if (is_shm_object(file->fs)) return -LINUX_ENOTSUP;
    const Node *node = node_at(file->fs, file->node);
    if (__atomic_load_n(&node->ashmem, __ATOMIC_RELAXED) || !is_type(node, MODE_REGULAR)) return -LINUX_ENOTSUP;
    uint64_t size = __atomic_load_n(&node->size, __ATOMIC_RELAXED);
    return size > INT64_MAX ? -LINUX_ENOTSUP : (int64_t)size;
}

// ---- Attributes -------------------------------------------------------------------------------

static void fill_stat(KernelTmpFs *fs, uint32_t index, KernelStat *out) {
    const Node *node = node_at(fs, index);
    memset(out, 0, sizeof(*out));
    out->dev = out->dev_minor = node_mount(fs, node)->device;
    out->ino = node->ino;
    out->mode = node->mode;
    out->uid = node->uid;
    out->gid = node->gid;
    if (is_directory(node)) {
        // "." and the entry in the parent, and each subdirectory's ".."; none once removed.
        out->nlink = attached(fs, index) ? 2 + node->subdirectories : 0;
        int64_t entries = 2 + (int64_t)node->entry_count;
        out->size = entries * DIRENT_SIZE;
    } else {
        out->nlink = node->links;
        out->size = (int64_t)node->size;
    }
    if (is_device(node)) kernel_stat_set_rdev(out, node->rdev_major, node->rdev_minor);
    if (node->xattrs && xattr_find(fs->store, index, KERNEL_ACL_ACCESS)) out->file_flags |= KERNEL_FILE_ACL;
    out->blksize = 4096;
    // The pages its object holds below its size, as Linux counts a sparse file's: the host's
    // answer, a guest's shared mapping's writes included.
    uint64_t held = 0;
    if (is_type(node, MODE_REGULAR) && count_held(fs, index, 0, page_up(node->size), 1, &held)) held = node->charged;
    if (is_type(node, MODE_REGULAR)) out->blocks = (int64_t)((held + 4095) / 4096) * 8;
    out->atime = node->atime;
    out->mtime = node->mtime;
    out->ctime = node->ctime;
}

static void fill_statfs(const KernelTmpFs *fs, KernelStatfs *out) {
    const KernelTmpMount *mount = mount_of(fs);
    memset(out, 0, sizeof(*out));
    uint64_t used = (mount->bytes + 4095) / 4096;
    out->f_type = LINUX_TMPFS_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    uint64_t blocks = mount->max_bytes ? mount->max_bytes / PAGE : TOTAL_BLOCKS;
    uint64_t inodes = mount->max_inodes ? mount->max_inodes : KERNEL_TMPFS_NODES;
    out->f_blocks = blocks;
    out->f_bfree = out->f_bavail = used < blocks ? blocks - used : 0;
    out->f_files = inodes;
    out->f_ffree = mount->inodes < inodes ? inodes - mount->inodes : 0;
    out->f_fsid[0] = (int32_t)mount->device;
    out->f_namelen = KERNEL_NAME_MAX;
}

static int set_mode(Node *node, uint32_t mode) {
    if ((node->seals & SEAL_EXEC) && ((node->mode ^ mode) & 0111)) return -LINUX_EPERM;
    node->mode = (node->mode & MODE_TYPE) | (mode & 07777);
    node->ctime = now();
    return 0;
}

// A write or a change of size by a caller without CAP_FSETID takes a regular file's privileges
// (kernel_mode_without_privs), in the same change, under the lock chmod takes: Linux's
// file_remove_privs and ATTR_KILL_SUID. Under the lock, from the guest's calls only (file_pwrite,
// file_write, file_ftruncate, an O_TRUNC open): a file core/ fills for itself (kernfs text, a restored unlinked
// file) keeps its mode.
// The file capabilities go too, whoever the caller (Linux's ATTR_KILL_PRIV: security_inode_killpriv),
// as they do with a chown of anything but a directory (set_owner).
static void remove_fcaps(KernelTmpFs *fs, uint32_t index) {
    if (!node_at(fs, index)->xattrs) return;
    for (unsigned i = 0; i < KERNEL_TMPFS_XATTRS; ++i) {
        KernelTmpXattr *attr = &fs->store->xattrs[i];
        if (attr->node == index && !strcmp(attr->name, KERNEL_FCAPS_XATTR)) {
            xattr_erase(fs->store, attr);
            return;
        }
    }
}

static void remove_privs(KernelTmpFs *fs, uint32_t index) {
    Node *node = node_at(fs, index);
    const KernelCredentials *cred = kernel_cred_current();
    if (!is_type(node, MODE_REGULAR) || !cred) return;
    remove_fcaps(fs, index);
    uint32_t mode = kernel_mode_without_privs(node->mode);
    if (mode != (node->mode & 07777) && !kernel_cred_capable(cred, KERNEL_CAP_FSETID)) (void)set_mode(node, mode);
}

static void set_times(Node *node, const KernelTimespec times[2]) {
    if (times[0].nsec != KERNEL_UTIME_OMIT) node->atime = times[0];
    if (times[1].nsec != KERNEL_UTIME_OMIT) node->mtime = times[1];
    node->ctime = now();
}

static void set_owner(KernelTmpFs *fs, uint32_t index, uint32_t uid, uint32_t gid, uint32_t mode) {
    Node *node = node_at(fs, index);
    if (!is_directory(node)) remove_fcaps(fs, index);
    node->uid = uid;
    node->gid = gid;
    node->mode = (node->mode & MODE_TYPE) | (mode & 07777);
    node->ctime = now();
}

// A FIFO wrapper may have arrived by SCM_RIGHTS, without a mount of its own in this process.
static KernelTmpFs fifo_store_view(Instance *instance) {
    return (KernelTmpFs){.instance = instance, .store = instance->tmpfs, .table = instance->processes};
}

static uint32_t fifo_inode_locked(const KernelTmpFs *fs, KernelObjectId id) {
    uint32_t slot = tmp_description_slot(fs, id);
    return slot ? fs->store->descriptions[slot - 1u].node : 0;
}

static int fifo_inode_stat(Instance *instance, KernelObjectId id, KernelStat *out) {
    KernelTmpFs fs = fifo_store_view(instance);
    lock(&fs);
    uint32_t node = fifo_inode_locked(&fs, id);
    if (node) fill_stat(&fs, node, out);
    unlock(&fs);
    return node ? 0 : -LINUX_ESTALE;
}

static int fifo_inode_statfs(Instance *instance, KernelObjectId id, KernelStatfs *out) {
    KernelTmpFs fs = fifo_store_view(instance);
    lock(&fs);
    uint32_t node = fifo_inode_locked(&fs, id);
    if (node) {
        fs.mount = node_at(&fs, node)->mount - 1;
        fill_statfs(&fs, out);
    }
    unlock(&fs);
    return node ? 0 : -LINUX_ESTALE;
}

static int fifo_inode_chmod(Instance *instance, KernelObjectId id, uint32_t mode) {
    KernelTmpFs fs = fifo_store_view(instance);
    lock(&fs);
    uint32_t node = fifo_inode_locked(&fs, id);
    int error = node ? set_mode(node_at(&fs, node), mode) : -LINUX_ESTALE;
    unlock(&fs);
    return error;
}

static int fifo_inode_chown(Instance *instance, KernelObjectId id, uint32_t uid, uint32_t gid, uint32_t mode) {
    KernelTmpFs fs = fifo_store_view(instance);
    lock(&fs);
    uint32_t node = fifo_inode_locked(&fs, id);
    if (node) set_owner(&fs, node, uid, gid, mode);
    unlock(&fs);
    return node ? 0 : -LINUX_ESTALE;
}

const KernelFifoInodeOps kernel_tmpfs_fifo_inodes = {
    .stat = fifo_inode_stat, .statfs = fifo_inode_statfs, .chmod = fifo_inode_chmod, .chown = fifo_inode_chown,
};

// ---- Open files -------------------------------------------------------------------------------

static const KernelFileOps file_ops;

static int is_path_only(const TmpFile *file) { return (file->access_flags & KOPEN_PATH) != 0; }

// Under the store lock, which also serializes promotion with updates to the old local state.
static KernelTmpFileState *file_state(TmpFile *file) {
    return file->description_slot ? &file->fs->store->descriptions[file->description_slot - 1u].state : &file->state;
}

static int64_t file_pread_locked(TmpFile *file, void *buffer, size_t length, int64_t offset) {
    KernelTmpFs *fs = file->fs;
    if (is_shm_object(fs)) return -LINUX_ENXIO;
    Node *node = node_at(fs, file->node);
    if (is_directory(node)) return -LINUX_EISDIR;
    if (!is_type(node, MODE_REGULAR)) return -LINUX_EINVAL;
    if (!length) return 0;
    if (node->ashmem && !node->object) return -LINUX_EBADF;
    touch_atime(node);
    if ((uint64_t)offset >= node->size) return 0;
    uint64_t available = node->size - (uint64_t)offset;
    if (length > available) length = (size_t)available;
    int error = read_bytes(fs, file->node, (uint64_t)offset, buffer, length);
    return error ? error : (int64_t)length;
}

static int64_t file_pwrite_locked(TmpFile *file, const void *buffer, size_t length, int64_t offset) {
    KernelTmpFs *fs = file->fs;
    if (is_shm_object(fs)) return -LINUX_ENXIO;
    Node *node = node_at(fs, file->node);
    if (is_directory(node)) return -LINUX_EISDIR;
    if (!is_type(node, MODE_REGULAR)) return -LINUX_EINVAL;
    if (node->ashmem) return -LINUX_EINVAL;
    if (!length) return 0;
    if ((uint64_t)offset > (uint64_t)INT64_MAX - length) return -LINUX_EFBIG;
    uint64_t end = (uint64_t)offset + length;
    if ((node->seals & (SEAL_WRITE | SEAL_FUTURE_WRITE)) ||
        ((node->seals & SEAL_GROW) && end > node->size)) return -LINUX_EPERM;
    // What the write leaves between the old end and itself reads as zero; it holds only the pages
    // it writes.
    unsigned char *view;
    int error = (uint64_t)offset > node->size ? zero_tail(fs, file->node, (uint64_t)offset, page_down((uint64_t)offset)) : 0;
    if (!error) error = hold_view(fs, file->node, (uint64_t)offset, end, &view);
    if (error) return error;
    memcpy(view + offset, buffer, length);
    publish(fs, file->node, (uint64_t)offset, length);
    if (end > node->size) __atomic_store_n(&node->size, end, __ATOMIC_RELAXED);
    settle_holes(fs, file->node);
    changed(node);
    return (int64_t)length;
}

static int readable(const TmpFile *file) {
    return !is_path_only(file) && (file->access_flags & KOPEN_ACCMODE) != KOPEN_WRONLY;
}

static int writable(const TmpFile *file) {
    return !is_path_only(file) && (file->access_flags & KOPEN_ACCMODE) != KOPEN_RDONLY;
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    TmpFile *file = object;
    if (!readable(file)) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    lock(file->fs);
    int64_t result = file_pread_locked(file, buffer, length, offset);
    unlock(file->fs);
    return result;
}

static int64_t file_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    TmpFile *file = object;
    if (!writable(file)) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    lock(file->fs);
    int64_t result = file_pwrite_locked(file, buffer, length, offset);
    if (result > 0) remove_privs(file->fs, file->node);
    unlock(file->fs);
    return result;
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    TmpFile *file = object;
    if (!readable(file)) return -LINUX_EBADF;
    lock(file->fs);
    KernelTmpFileState *state = file_state(file);
    int64_t count = file_pread_locked(file, buffer, length, state->offset);
    if (count > 0) state->offset += count;
    unlock(file->fs);
    return count;
}

static int64_t file_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    TmpFile *file = object;
    if (!writable(file)) return -LINUX_EBADF;
    // Appending takes the size and writes under one lock, so concurrent appends do not overlap.
    lock(file->fs);
    KernelTmpFileState *state = file_state(file);
    int64_t position = (state->flags & KOPEN_APPEND) ? (int64_t)node_at(file->fs, file->node)->size : state->offset;
    int64_t count = file_pwrite_locked(file, buffer, length, position);
    if (count > 0) {
        state->offset = position + count;
        remove_privs(file->fs, file->node);
    }
    unlock(file->fs);
    return count;
}

// lseek's SEEK_DATA and SEEK_HOLE: the pages the object holds are data, the rest holes, as Linux's
// tmpfs answers them, by page. Under the lock.
static int64_t seek_data_hole(KernelTmpFs *fs, uint32_t index, int64_t offset, int whence) {
    uint64_t size = node_at(fs, index)->size;
    int64_t generic = kernel_seek_data_hole((int64_t)size, offset, whence);
    if (generic < 0 || !is_type(node_at(fs, index), MODE_REGULAR)) return generic;
    for (uint64_t at = (uint64_t)offset; at < size;) {
        uint64_t next;
        int held, error = run_at(fs, index, at, size, &next, &held);
        if (error) return error;
        if (held == (whence == KERNEL_SEEK_DATA)) return (int64_t)at;
        at = next;
    }
    return whence == KERNEL_SEEK_DATA ? -LINUX_ENXIO : (int64_t)size;
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    enum { SET, CURRENT, END, DATA, HOLE };
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    if (is_shm_object(file->fs)) return -LINUX_ESPIPE;
    lock(file->fs);
    KernelTmpFileState *state = file_state(file);
    const Node *node = node_at(file->fs, file->node);
    int64_t size = (int64_t)node->size, next = -1;
    int64_t result = -LINUX_EINVAL;
    if (node->ashmem && !node->object) {
        result = -LINUX_EBADF;
    } else if (is_directory(node) && whence != SET && whence != CURRENT) {
        result = -LINUX_EINVAL;
    } else if (whence == DATA || whence == HOLE) {
        result = next = seek_data_hole(file->fs, file->node, offset, whence);
    } else if (whence >= SET && whence <= END) {
        int64_t base = whence == SET ? 0 : whence == CURRENT ? state->offset : size;
        if (!__builtin_add_overflow(base, offset, &next) && next >= 0) result = next;
    }
    if (result >= 0) state->offset = result;
    unlock(file->fs);
    return result;
}

static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    KernelTmpFs *fs = file->fs;
    lock(fs);
    uint32_t dir = file->node;
    Node *node = node_at(fs, dir);
    if (!is_directory(node)) {
        unlock(fs);
        return -LINUX_ENOTDIR;
    }
    if (!attached(fs, dir)) {
        // A removed directory lists nothing, as Linux's IS_DEADDIR.
        unlock(fs);
        return -LINUX_ENOENT;
    }
    KernelTmpFileState *state = file_state(file);
    size_t written = 0, record = 1;
    if (state->offset == 0) {
        record = kernel_dirent64(buffer, capacity, node->ino, 1, KERNEL_DT_DIR, ".");
        if (record) written += record, state->offset = 1;
    }
    if (record && state->offset == 1) {
        uint32_t parent = dir == root_of(fs) ? dir : entry_at(fs, node->entry)->dir;
        record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, node_at(fs, parent)->ino, 2,
                                 KERNEL_DT_DIR, "..");
        if (record) written += record, state->offset = 2;
    }
    uint32_t at = node->first;
    if (state->offset >= 2 && state->dir_cursor &&
        state->dir_version == node->dir_version &&
        state->dir_cursor_offset == state->offset) {
        at = state->dir_cursor == UINT32_MAX ? 0 : state->dir_cursor;
    }
    while (record && at) {
        const Entry *entry = entry_at(fs, at);
        if (entry->cookie < state->offset) {
            at = entry->next;
            continue;
        }
        const Node *named = node_at(fs, entry->node);
        record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, named->ino, entry->cookie + 1,
                                 kernel_dirent_type(named->mode), entry->name);
        if (!record) break;
        written += record;
        state->offset = entry->cookie + 1;
        at = entry->next;
    }
    if (state->offset >= 2) {
        state->dir_cursor = at ? at : UINT32_MAX;
        state->dir_version = node->dir_version;
        state->dir_cursor_offset = state->offset;
    }
    touch_atime(node);
    unlock(fs);
    // A buffer too small for even one entry is EINVAL; the end of the directory is 0.
    return !record && !written ? -LINUX_EINVAL : (int64_t)written;
}

static int resize_shm_object(TmpFile *file, Node *node, uint64_t length) {
    if (node->shm_allocated || !kernel_current || !kernel_current->process->memory) return -LINUX_EINVAL;
    int error = shm_file_policy(file, KERNEL_POLICY_SHM_WRITE);
    if (error) return error;
    uint64_t mask = kernel_current->process->memory->page_size - 1;
    if (length > INT64_MAX - mask) return -LINUX_EFBIG;
    error = resize(file->fs, file->node, (length + mask) & ~mask);
    if (!error) node->shm_allocated = 1;
    return error;
}

static int file_ftruncate(void *object, int64_t length) {
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    int shm = is_shm_object(file->fs);
    if (length < 0 || (!shm && !writable(file))) return -LINUX_EINVAL;
    lock(file->fs);
    Node *node = node_at(file->fs, file->node);
    int error = node->ashmem ? -LINUX_EINVAL
                : shm ? resize_shm_object(file, node, (uint64_t)length)
                : is_directory(node)              ? -LINUX_EISDIR
                : !is_type(node, MODE_REGULAR) ? -LINUX_EINVAL
                : (((uint64_t)length < node->size && (node->seals & SEAL_SHRINK)) ||
                   ((uint64_t)length > node->size && (node->seals & SEAL_GROW))) ? -LINUX_EPERM
                : resize(file->fs, file->node, (uint64_t)length);
    if (!error && !shm) remove_privs(file->fs, file->node);
    if (!error) changed(node);
    unlock(file->fs);
    return error;
}

static int file_stat(void *object, KernelStat *out) {
    TmpFile *file = object;
    lock(file->fs);
    int error = is_shm_object(file->fs) ? shm_file_policy(file, KERNEL_POLICY_SHM_READ) : 0;
    if (node_at(file->fs, file->node)->ashmem) kernel_ashmem_stat(out);
    else if (!error) fill_stat(file->fs, file->node, out);
    unlock(file->fs);
    return error;
}

// A tmpfs file's times are the guest clock's to the nanosecond (now).
static int64_t file_time_granularity(void *object) {
    (void)object;
    return 1;
}

static int file_statfs(void *object, KernelStatfs *out) {
    TmpFile *file = object;
    lock(file->fs);
    fill_statfs(file->fs, out);
    unlock(file->fs);
    return 0;
}

static int file_fsync(void *object, int data_only) {
    (void)object, (void)data_only;
    return 0;
}

static int file_chmod(void *object, uint32_t mode) {
    TmpFile *file = object;
    if (is_shm_object(file->fs)) return -LINUX_EINVAL;
    KernelTmpFs *fs = file->fs;
    lock(fs);
    Node *node = node_at(fs, file->node);
    int error = node_mount(fs, node)->flags & KERNEL_MOUNT_READ_ONLY ? -LINUX_EROFS : set_mode(node, mode);
    if (!error) acl_chmod(fs, file->node);
    unlock(fs);
    return error;
}

static int file_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    TmpFile *file = object;
    if (is_shm_object(file->fs)) return -LINUX_EINVAL;
    lock(file->fs);
    set_owner(file->fs, file->node, uid, gid, mode);
    unlock(file->fs);
    return 0;
}

static int file_utimens(void *object, const KernelTimespec times[2]) {
    TmpFile *file = object;
    if (is_shm_object(file->fs)) return -LINUX_EINVAL;
    lock(file->fs);
    set_times(node_at(file->fs, file->node), times);
    unlock(file->fs);
    return 0;
}

static int file_get_flags(void *object) {
    TmpFile *file = object;
    lock(file->fs);
    unsigned flags = file_state(file)->flags;
    unlock(file->fs);
    return (int)flags;
}

// F_SETFL: what it can change, as Linux's setfl; the rest stays as the open left it.
static int file_set_flags(void *object, unsigned flags) {
    TmpFile *file = object;
    const unsigned settable = KOPEN_NONBLOCK | KOPEN_APPEND | KOPEN_NOATIME;
    lock(file->fs);
    KernelTmpFileState *state = file_state(file);
    state->flags = file->access_flags | (state->flags & ~settable) | (flags & settable);
    unlock(file->fs);
    return 0;
}

// A node's identity in the process: its mount's device number, unique among the process's tmpfs
// mounts, above its inode number.
static uint64_t identity_of(const KernelTmpFs *fs, const Node *node) {
    return (uint64_t)node_mount(fs, node)->device << IDENTITY_SHIFT | node->ino;
}

// The object to map. It reaches the file's size, and from now on whatever size it grows to
// (node->mapped, resize): a mapping may reach any byte below it, and grow (mremap) or see the file
// grow without asking again. For a `lazy` mapping (a shared one that gives all the open file allows)
// where the host holds a page when the guest touches it (held_on_touch: Windows), the object's
// capacity reaches the mapping and the file, and nothing more is held: a page is held on its first
// touch (kernel_tmpfs_touch), as Linux's shmem allocates it on its first fault. Elsewhere, every page
// the mapping reaches is held now, past the end too, the file's size unchanged: on WebAssembly, which
// has no page faults; on Windows for a private mapping, whose pages a fork copies and a snapshot reads
// as the process's own, and for a shared one that gives less than the file allows, whose pages must
// carry their own protection (refactor/03-files.md, "稀疏文件").
static int memory_object_locked(KernelTmpFs *fs, uint32_t index, uint64_t end, int lazy, int64_t *handle,
                                uint64_t *capacity, uint64_t *inode) {
    Node *node = node_at(fs, index);
    if (!is_type(node, MODE_REGULAR)) return -LINUX_ENODEV;
    uint64_t reach = grows_free() || end < node->size ? node->size : end;
    TmpCached *slot;
    int error = lazy && held_on_touch() ? hold(fs, index, page_up(reach), page_up(reach), 0)
                                        : hold(fs, index, 0, reach, 0);
    if (!error) error = handle_of(fs, index, &slot);
    if (error) return error;
    node->mapped = 1;
    *handle = slot->handle;
    if (capacity) *capacity = node->capacity;
    if (inode) *inode = identity_of(fs, node);
    return 0;
}

static int file_memory_object(void *object, uint64_t end, uint64_t *offset, int64_t *handle, uint64_t *capacity,
                              uint64_t *inode) {
    (void)offset; // the file's bytes are the object's
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    if (is_shm_object(file->fs)) return -LINUX_ENODEV;
    lock(file->fs);
    int error = memory_object_locked(file->fs, file->node, end, 0, handle, capacity, inode);
    unlock(file->fs);
    return error;
}

// ---- Pages held when they are touched ----------------------------------------------------------
//
// Where held_on_touch (Windows), a guest's shared mapping of a tmpfs file maps its object's
// capacity, and the pages the object does not hold are only reserved: the guest's first access to one faults, and
// the worker's exception handler asks kernel_tmpfs_touch, which holds the page as hold() holds a
// written one (the mount charged for it) or says the access is SIGBUS, as Linux's shmem_fault does.
// tmpfs itself never touches a page through its views that its object does not hold (read_bytes,
// zero_held, new_object ask run_at first), nor guest memory while it holds its lock
// (kernel_ashmem_ioctl copies before and after), so the fault comes from guest code, or from a
// system call's copy to or from guest memory outside the lock, and the lock is free to take.

static uint32_t node_of_ino(const KernelTmpFs *fs, uint64_t ino);

// The instance's view of the mount of its store whose device is `device`, locked through `view`;
// NULL when none is.
static KernelTmpFs *device_fs(Instance *instance, KernelTmpFs *view, uint64_t device) {
    if (!instance || !instance->tmpfs || !instance->tmpfs_rights_views) return NULL;
    *view = (KernelTmpFs){.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(view);
    for (uint32_t mount = 0; mount < KERNEL_TMPFS_MOUNTS; ++mount) {
        const KernelTmpMount *record = &instance->tmpfs->mounts[mount];
        if (!record->name[0] || record->device != device) continue;
        KernelTmpFs *fs = &instance->tmpfs_rights_views[mount];
        if (!fs->store) {
            *fs = *view;
            fs->mount = mount;
        }
        return fs;
    }
    unlock(view);
    return NULL;
}

int kernel_tmpfs_touch(Instance *instance, const GuestMemory *memory, uint64_t address, unsigned access) {
    size_t at = 0;
    if (!held_on_touch() || !guest_memory_region_near(memory, address, &at)) return 0;
    const GuestRegion *region = guest_region_at(memory, at);
    // A write needs PROT_WRITE, an instruction fetch PROT_EXEC; a read any access (x86's pages that
    // can be written or run can be read).
    unsigned allowed = region->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC);
    if (access & GUEST_READ ? !allowed : (region->permissions & access) != access) return 0;
    uint64_t into = page_down(address) - region->start.value;
    KernelTmpFs view, *fs = NULL;
    uint32_t index = 0;
    KernelObjectKey key;
    // A shared mapping names the file's object by its identity: its mount's device and inode. A
    // private one held all it reaches when it was made (memory_object_locked), and has no such page.
    if (!(region->permissions & GUEST_SHARED) || !memory->objects || !kernel_object_valid(region->object) ||
        kernel_object_key(memory->objects, region->object, &key) || key.kind != KERNEL_OBJECT_TMPFS_NODE ||
        !(fs = device_fs(instance, &view, key.key[0] >> IDENTITY_SHIFT)))
        return 0;
    index = node_of_ino(fs, key.key[0] & ((UINT64_C(1) << IDENTITY_SHIFT) - 1));
    uint64_t offset = region->offset + into;
    int result = -LINUX_EFAULT;
    Node *node = index ? node_at(fs, index) : NULL;
    // Past the end of the file (its last page held whole) is SIGBUS, as on Linux; and past what the
    // object can hold, which a mapping that the file grew under without its object (a memfd that is
    // mapped cannot move to a bigger one) cannot reach.
    if (node && node->object && is_type(node, MODE_REGULAR) && offset < page_up(node->size) &&
        offset + PAGE <= node->capacity) {
        result = hold(fs, index, offset, offset + PAGE, 1);
        if (!result) settle_holes(fs, index), result = 1;
    }
    unlock(&view);
    return result;
}

int kernel_tmpfs_is_memfd(const GuestFdResource *resource) {
    if (resource->ops != &file_ops) return 0;
    const TmpFile *file = resource->metadata;
    return node_at(file->fs, file->node)->memfd;
}

int kernel_tmpfs_is_shm_object(const GuestFdResource *resource) {
    return resource && resource->ops == &file_ops && is_shm_object(((const TmpFile *)resource->metadata)->fs);
}

int64_t kernel_tmpfs_object_map(const GuestFdResource *resource, const uint64_t args[6],
                               KernelTmpfsMap map, void *context) {
    TmpFile *file = resource->metadata;
    if (is_path_only(file)) return -LINUX_EBADF;
    KernelTmpFs *fs = file->fs;
    int shm = is_shm_object(fs);
    if (!shm && !readable(file)) return -LINUX_EACCES;
    int shared = (args[3] & 0x0f) != 2;
    uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
    lock(fs);
    Node *node = node_at(fs, file->node);
    uint64_t identity;
    MmSource source = {.writable = writable(file)};
    int sealed = (node->seals & (SEAL_WRITE | SEAL_FUTURE_WRITE)) != 0;
    int64_t result = 0;
    if (shm) {
        if (!shared || !node->shm_allocated || end > node->size || !node->size) result = -LINUX_EINVAL;
        else result = shm_file_policy(file, KERNEL_POLICY_SHM_READ);
        if (!result && source.writable && shm_file_policy(file, KERNEL_POLICY_SHM_WRITE))
            source.writable = 0;
    } else if (node->ashmem) {
        uint64_t page = kernel_current && kernel_current->process->memory
                      ? kernel_current->process->memory->page_size : 4096;
        uint64_t limit = (node->size + page - 1) & ~(page - 1);
        if (!node->size || end > limit || (args[2] & ~(uint64_t)(node->ashmem & 7))) {
            int error = node->size && end <= limit ? -LINUX_EPERM : -LINUX_EINVAL;
            unlock(fs);
            return error;
        }
        sealed = !(node->ashmem & 2);
        source.forbidden_access = (node->ashmem & 1 ? 0 : GUEST_READ) |
                                  (node->ashmem & 2 ? 0 : GUEST_WRITE) |
                                  (node->ashmem & 4 ? 0 : GUEST_EXEC);
    }
    source.shared_no_write = shared && (!source.writable || sealed);
    if (!result && shared && (args[2] & 2u) && !source.writable) result = shm ? -LINUX_EPERM : -LINUX_EACCES;
    if (!result && shared && (args[2] & 2u) && sealed) result = -LINUX_EPERM;
    // Held as it is touched only where the mapping gives all the open file allows (reading, and
    // writing where it may write): a page committed through another view or process shows in the
    // host's view with what the view allows (host/win32/memory.c, set_protection), which must give
    // the guest nothing it does not have. A mapping that gives less holds all it reaches now.
    int full = (args[2] & 3u) && (!source.writable || source.shared_no_write || (args[2] & 2u));
    if (!result)
        result = memory_object_locked(fs, file->node, end, shared && full, &source.host_file, &source.length,
                                      &identity);
    if (!result) {
        source.object = kernel_object_tmpfs_key(identity);
        if (source.shared_no_write) source.writable = 0;
        result = map(context, args, &source);
        if (result >= 0 && shared && fs->instance)
            node->mapping = kernel_object_lookup(fs->instance->objects, &source.object);
    }
    unlock(fs);
    return result;
}

static int64_t file_fcntl(void *object, uint32_t command, uint64_t argument) {
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    if (command != GET_SEALS && (command != ADD_SEALS || (argument & ~(uint64_t)ALL_SEALS))) return -LINUX_EINVAL;
    lock(file->fs);
    Node *node = node_at(file->fs, file->node);
    int64_t result = -LINUX_EINVAL;
    if (node->ashmem) result = -LINUX_EINVAL;
    else if (node->memfd && command == GET_SEALS) result = node->seals;
    else if (node->memfd) {
        unsigned add = (unsigned)argument;
        if ((add & SEAL_EXEC) && (node->mode & 0111)) add |= SEAL_SHRINK | SEAL_GROW | SEAL_WRITE | SEAL_FUTURE_WRITE;
        if (!writable(file) || (node->seals & SEAL_SEAL)) result = -LINUX_EPERM;
        else if ((add & ~node->seals & SEAL_WRITE) && kernel_object_valid(node->mapping) &&
                 kernel_object_has_writable_mapping(file->fs->instance->objects, node->mapping)) result = -LINUX_EBUSY;
        else {
            node->seals |= add;
            result = 0;
        }
    }
    unlock(file->fs);
    return result;
}

static int file_describe(void *object, char *out, size_t capacity) {
    const TmpFile *file = object;
    KernelTmpFs *fs = file->fs;
    lock(fs);
    const Node *node = node_at(fs, file->node);
    const char *label = node->memfd ? entry_at(fs, node->entry)->name : NULL;
    int length = node->ashmem ? snprintf(out, capacity, "/dev/ashmem") : !label ? -1
                 : node->sysv ? snprintf(out, capacity, "/%s (deleted)", label)
                              : snprintf(out, capacity, "/memfd:%s (deleted)", label);
    unlock(fs);
    return length < 0 ? -LINUX_ENOENT : (size_t)length >= capacity ? -LINUX_ENAMETOOLONG : 0;
}

static int has_shareable_file_state(const Node *node) {
    return is_type(node, MODE_REGULAR) || is_directory(node);
}

static int can_share_file(TmpFile *file) {
    return file->fs->table && file->fs->instance->objects && has_shareable_file_state(node_at(file->fs, file->node));
}

static void file_description_created(void *object, GuestFileDescription *wrapper) {
    TmpFile *file = object;
    file->wrapper = wrapper;
    Instance *instance = file->fs->instance;
    if (instance && instance->description_files && kernel_object_valid(file->description))
        guest_description_publish(instance->description_files, file->description.index, wrapper);
}

// The description takes over the wrapper's existing inode and name references. The wrapper
// stays alive under a hold for this host process, including any vfork children that use it.
static int promote_file(TmpFile *file) {
    if (kernel_object_valid(file->description)) return 0;
    reap_descriptions(file->fs);
    uint32_t slot = KERNEL_SLOT_POOL_ALLOC(file->fs->store, description_pool, KERNEL_TMPFS_DESCRIPTIONS);
    if (!slot) return -LINUX_ENFILE;
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_TMPFS_DESCRIPTION};
    KernelObjectId id;
    int error = kernel_object_get(file->fs->instance->objects, &key, &id);
    if (error) {
        KERNEL_SLOT_POOL_FREE(file->fs->store, description_pool, slot);
        return error;
    }
    file->fs->store->descriptions[slot - 1u] =
        (KernelTmpDescription){.id = id, .node = file->node, .entry = file->entry, .state = file->state};
    kernel_object_set_aux_slot(file->fs->instance->objects, id, slot);
    file->description = id;
    file->description_slot = slot;
    if (file->wrapper) file_description_created(file, file->wrapper);
    return 0;
}

static int file_fork_prepare(void *object, int32_t child, int undo) {
    TmpFile *file = object;
    KernelTmpFs *fs = file->fs;
    if (!fs->table || !fs->instance->objects) return 0;
    lock(fs);
    int error = !undo && can_share_file(file) ? promote_file(file) : 0;
    if (!error && kernel_object_valid(file->description))
        error = kernel_object_hold(fs->instance->objects, file->description, child, undo);
    unlock(fs);
    return error;
}

static int file_lock_description(void *object, KernelObjectId *id) {
    TmpFile *file = object;
    KernelTmpFs *fs = file->fs;
    if (!fs->table || !fs->instance->objects) return 0;
    lock(fs);
    int result = can_share_file(file);
    if (result && id) {
        int error = promote_file(file);
        if (error) result = error;
        else *id = file->description;
    }
    unlock(fs);
    return result;
}

// The parent already reserved holds on promoted files. For local files, the first wrapper to
// hear of the fork takes a reference for each of the wrappers the host copied into the child.
static int file_after_fork(void *object, int in_child) {
    TmpFile *file = object;
    KernelTmpFs *fs = file->fs;
    if (!in_child || !fs->table) return 0;
    lock(fs);
    if (fs->holder != fs->table->self) {
        for (TmpFile *at = fs->files; at; at = at->next) {
            if (at->released || kernel_object_valid(at->description)) continue;
            ++node_at(fs, at->node)->refcount;
            if (at->entry) ++entry_at(fs, at->entry)->refcount;
        }
        fs->holder = fs->table->self;
    }
    int valid = !kernel_object_valid(file->description) ||
                kernel_object_held(fs->instance->objects, file->description, fs->table->self);
    unlock(fs);
    return valid ? 0 : -LINUX_ESTALE;
}

static int file_snapshot(void *object, SnapshotWriter *out) {
    TmpFile *file = object;
    KernelTmpFs *fs = file->fs;
    if (is_shm_object(fs)) return -LINUX_EOPNOTSUPP; // This name space is not in the snapshot's mount table.
    lock(fs);
    // A file the runtime supplies is not in the snapshot (kernel_tmpfs_supply).
    if (node_at(fs, file->node)->ashmem || mount_of(fs)->supplied) {
        unlock(fs);
        return -LINUX_ENOTSUP;
    }
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_TMPFS);
    snapshot_put_string(out, mount_of(fs)->name);
    snapshot_put_u64(out, node_at(fs, file->node)->ino);
    const KernelTmpFileState *state = file_state(file);
    snapshot_put_u64(out, (uint64_t)state->offset);
    snapshot_put_u32(out, state->flags);
    unlock(fs);
    return 0;
}

static void file_release_locked(TmpFile *file) {
    if (file->released) return;
    file->released = 1;
    KernelTmpFs *fs = file->fs;
    if (kernel_object_valid(file->description)) {
        if (fs->instance->description_files)
            guest_description_forget(fs->instance->description_files, file->description.index, file->wrapper);
        kernel_object_put(fs->instance->objects, file->description);
        reap_descriptions(fs);
    } else if (!fs->table || fs->holder == fs->table->self) {
        if (file->entry) entry_unref(fs, file->entry);
        node_unref(fs, file->node);
    }
}

static void forget_file_locked(TmpFile *file) {
    KernelTmpFs *fs = file->fs;
    file_release_locked(file);
    if (file->previous) file->previous->next = file->next;
    else fs->files = file->next;
    if (file->next) file->next->previous = file->previous;
}

static void file_close(void *object) {
    TmpFile *file = object;
    KernelTmpFs *fs = file->fs;
    int shared = kernel_object_valid(file->description);
    if (shared && !file->released) {
        // A received right can replace this dying wrapper before close runs.
        // Serialize with adoption before taking the store lock (adoption
        // itself enters the store). The process owns just one object hold.
        guest_description_put(fs->instance->description_files, fs->instance->objects,
                              file->description, file->wrapper);
        file->released = 1;
    }
    lock(fs);
    forget_file_locked(file);
    unlock(fs);
    if (shared) kernel_instance_file_locks_reap(fs->instance, 0);
    tmp_file_spare_give(file);
}

static int file_reopen(void *object, uint64_t flags, GuestFdResource *out);

// Each read, write and seek moves the offset under the store's lock, but one guest read or writev
// is several of them (core/fd/file_io.h): one at a time per description, as Linux's f_pos_lock.
static unsigned file_atomic_position(void *object) {
    (void)object;
    return KERNEL_POSITION_ATOMIC;
}

// Legacy ashmem uses immediate arguments for size and the protection mask.
enum {
    ASHMEM_SET_NAME = 0x41007701, ASHMEM_GET_NAME = 0x81007702,
    ASHMEM_SET_SIZE = 0x40087703, ASHMEM_GET_SIZE = 0x7704,
    ASHMEM_SET_PROT = 0x40087705, ASHMEM_GET_PROT = 0x7706,
    ASHMEM_PIN = 0x40087707, ASHMEM_UNPIN = 0x40087708,
    ASHMEM_GET_PIN_STATUS = 0x7709, ASHMEM_PURGE = 0x770a,
    // A 32-bit process's numbers for the two whose size is a long (Linux's compat_ashmem_ioctl).
    ASHMEM_SET_SIZE_COMPAT = 0x40047703, ASHMEM_SET_PROT_COMPAT = 0x40047705,
};

void kernel_ashmem_stat(KernelStat *out) {
    *out = (KernelStat){.ino = KERNEL_ASHMEM_INO, .mode = 0020666u, .nlink = 1,
                         .rdev_major = 10, .rdev_minor = KERNEL_ASHMEM_MINOR,
                         .rdev = (10 << 8) | KERNEL_ASHMEM_MINOR, .blksize = 4096};
}

static KernelAshmemRange *ashmem_unused_range(KernelTmpStore *store) {
    for (unsigned i = 0; i < KERNEL_ASHMEM_RANGES; ++i)
        if (!store->ashmem_ranges[i].node) return &store->ashmem_ranges[i];
    return NULL;
}

static int ashmem_unpin(KernelTmpStore *store, uint32_t node, uint64_t start, uint64_t end) {
    KernelAshmemRange *slot = ashmem_unused_range(store);
    unsigned purged = 0;
    for (unsigned i = 0; i < KERNEL_ASHMEM_RANGES; ++i) {
        KernelAshmemRange *range = &store->ashmem_ranges[i];
        if (range->node != node || range->start >= end || range->end <= start) continue;
        if (range->start <= start && range->end >= end) return 0;
        if (range->start < start) start = range->start;
        if (range->end > end) end = range->end;
        purged |= range->purged;
        slot = range;
        range->node = 0;
    }
    if (!slot) return -LINUX_ENOSPC;
    *slot = (KernelAshmemRange){.start = start, .end = end, .node = node, .purged = purged};
    return 0;
}

static int ashmem_pin(KernelTmpStore *store, uint32_t node, uint64_t start, uint64_t end, bool status_only) {
    unsigned purged = 0;
    for (unsigned i = 0; i < KERNEL_ASHMEM_RANGES; ++i) {
        KernelAshmemRange *range = &store->ashmem_ranges[i];
        if (range->node != node || range->start >= end || range->end <= start) continue;
        if (status_only) return 0;
        purged |= range->purged;
        if (range->start < start && range->end > end) {
            KernelAshmemRange *unused = ashmem_unused_range(store);
            if (!unused) return -LINUX_ENOSPC;
            *unused = *range;
            unused->start = end;
            range->end = start;
        } else if (range->start < start) {
            range->end = start;
        } else if (range->end > end) {
            range->start = end;
        } else {
            range->node = 0;
        }
    }
    return status_only ? 1 : (int)purged;
}

static int64_t ashmem_purge(KernelTmpFs *fs, uint64_t page) {
    uint64_t count = 0;
    for (unsigned i = 0; i < KERNEL_ASHMEM_RANGES; ++i) {
        KernelAshmemRange *range = &fs->store->ashmem_ranges[i];
        if (!range->node || range->purged) continue;
        Node *node = node_at(fs, range->node);
        uint64_t end = range->end < node->size ? range->end : node->size;
        int error = node->object ? zero_held(fs, range->node, range->start, end) : 0;
        if (error) return error;
        range->purged = 1;
        count += (range->end - range->start) / page;
    }
    return (int64_t)count;
}

bool kernel_ashmem_file(const GuestFdResource *resource) {
    if (resource->ops != &file_ops) return false;
    TmpFile *file = resource->metadata;
    lock(file->fs);
    bool ashmem = node_at(file->fs, file->node)->ashmem != 0;
    unlock(file->fs);
    return ashmem;
}

int64_t kernel_ashmem_ioctl(const GuestFdResource *resource, const GuestMemory *memory,
                            uint32_t request, uint64_t argument) {
    TmpFile *file = resource->metadata;
    KernelTmpFs *fs = file->fs;
    if (kernel_compat_call(kernel_current))
        request = request == ASHMEM_SET_SIZE_COMPAT ? ASHMEM_SET_SIZE
                : request == ASHMEM_SET_PROT_COMPAT ? ASHMEM_SET_PROT : request;
    // Guest memory is copied before the lock is taken and after it is let go, never under it: a page
    // of a shared mapping of a tmpfs file may be one that is held only once touched, whose fault
    // takes this lock (kernel_tmpfs_touch).
    char label[256] = {0};
    uint32_t range[2] = {0};
    int copied = request == ASHMEM_SET_NAME ? guest_copy_in(memory, argument, label, sizeof(label))
               : request == ASHMEM_PIN || request == ASHMEM_UNPIN || request == ASHMEM_GET_PIN_STATUS
                   ? guest_copy_in(memory, argument, range, sizeof(range)) : 0;
    lock(fs);
    Node *node = node_at(fs, file->node);
    char *name = entry_at(fs, node->entry)->name;
    int64_t result = 0;
    switch (request) {
    case ASHMEM_SET_NAME: {
        if (node->object) result = -LINUX_EINVAL;
        else if (!(result = copied)) {
            memcpy(name, label, sizeof(label) - 1);
            name[sizeof(label) - 1] = 0;
        }
        break;
    }
    case ASHMEM_GET_NAME: {
        const char *given = *name ? name : "dev/ashmem";
        size_t length = strlen(given);
        if (length > sizeof(label) - 1) length = sizeof(label) - 1;
        memcpy(label, given, length);
        label[length] = 0;
        result = 1; // copied out below, once the lock is let go
        break;
    }
    case ASHMEM_SET_SIZE:
        if (node->object || argument > INT64_MAX) result = -LINUX_EINVAL;
        else { // nothing is held until it is mapped
            __atomic_store_n(&node->size, (uint64_t)argument, __ATOMIC_RELAXED);
            node->holes = argument != 0;
        }
        break;
    case ASHMEM_GET_SIZE:
        result = (int64_t)node->size;
        break;
    case ASHMEM_SET_PROT:
        if (argument & ~(uint64_t)(node->ashmem & 7)) result = -LINUX_EINVAL;
        else __atomic_store_n(&node->ashmem, (uint8_t)(8 | argument), __ATOMIC_RELAXED);
        break;
    case ASHMEM_GET_PROT:
        result = node->ashmem & 7;
        break;
    case ASHMEM_PIN: case ASHMEM_UNPIN: case ASHMEM_GET_PIN_STATUS: {
        uint64_t page = memory->page_size, end = (node->size + page - 1) & ~(page - 1);
        if (!node->object) result = -LINUX_EINVAL;
        else if (copied) result = -LINUX_EFAULT;
        else if (((range[0] | range[1]) & (page - 1)) || range[0] >= end || range[1] > end - range[0])
            result = -LINUX_EINVAL;
        else {
            uint64_t to = range[1] ? (uint64_t)range[0] + range[1] : end;
            result = request == ASHMEM_UNPIN ? ashmem_unpin(fs->store, file->node, range[0], to)
                   : ashmem_pin(fs->store, file->node, range[0], to, request == ASHMEM_GET_PIN_STATUS);
        }
        break;
    }
    case ASHMEM_PURGE:
        result = !kernel_current || !kernel_cred_capable(&kernel_current->cred, KERNEL_CAP_SYS_ADMIN)
               ? -LINUX_EPERM : ashmem_purge(fs, memory->page_size);
        break;
    default:
        result = -LINUX_ENOTTY;
    }
    unlock(fs);
    if (request == ASHMEM_GET_NAME && result == 1) result = guest_copy_out(memory, argument, label, strlen(label) + 1);
    return result;
}

static int64_t file_xattr(void *object, KernelXattrOperation op, const char *name, void *value,
                          size_t size, unsigned flags) {
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    KernelTmpFs *fs = file->fs;
    lock(fs);
    int64_t result = xattr_node(fs, file->node, op, name, value, size, flags);
    unlock(fs);
    return result;
}

static const KernelFileOps file_ops = {
    .concurrent = 1,
    .atomic_position = file_atomic_position,
    .scope = KSCOPE_INSTANCE,
    .description_created = file_description_created,
    .after_fork = file_after_fork,
    .fork_prepare = file_fork_prepare,
    .snapshot = file_snapshot,
    .read = file_read,
    .write = file_write,
    .pread = file_pread,
    .pwrite = file_pwrite,
    .lseek = file_lseek,
    .getdents = file_getdents,
    .ftruncate = file_ftruncate,
    .removes_privs = 1,
    .get_flags = file_get_flags,
    .reopen = file_reopen,
    .set_flags = file_set_flags,
    .stat = file_stat,
    .size = file_size,
    .time_granularity = file_time_granularity,
    .statfs = file_statfs,
    .fsync = file_fsync,
    .fcntl = file_fcntl,
    .describe = file_describe,
    .chmod = file_chmod,
    .chown = file_chown,
    .utimens = file_utimens,
    .xattr = file_xattr,
    .lock_description = file_lock_description,
    .memory_object = file_memory_object,
    .close = file_close,
};

// This worker's wrapper for an open file. The caller accounts for its backing references.
static TmpFile *file_wrap(KernelTmpFs *fs, uint32_t node, uint32_t entry, unsigned flags) {
    TmpFile *file = tmp_file_spare_take();
    if (!file) return NULL;
    *file = (TmpFile){
        .fs = fs,
        .node = node,
        .entry = entry,
        .access_flags = flags & (KOPEN_ACCMODE | KOPEN_DIRECTORY | KOPEN_PATH),
        .state.flags = flags,
        .next = fs->files,
    };
    // The references of the process's files are its own (a fork child takes them in file_after_fork).
    if (!fs->files && fs->table) fs->holder = fs->table->self;
    if (fs->files) fs->files->previous = file;
    fs->files = file;
    return file;
}

static GuestFdResource file_resource(TmpFile *file) {
    return (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &file_ops};
}

// An open file of `node` by `entry`, taking a reference to each.
static int file_new(KernelTmpFs *fs, uint32_t node, uint32_t entry, uint64_t kflags, KernelOpened *out) {
    unsigned flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND | KOPEN_PATH)) |
                     (is_directory(node_at(fs, node)) ? KOPEN_DIRECTORY : 0);
    TmpFile *file = file_wrap(fs, node, entry, flags);
    if (!file) return -LINUX_ENOMEM;
    ++node_at(fs, node)->refcount;
    if (entry) ++entry_at(fs, entry)->refcount;
    const Node *inode = node_at(fs, node);
    int track = node_mount(fs, inode)->runtime || (fs->track_regular_opens && is_type(inode, MODE_REGULAR));
    if (track && can_share_file(file)) {
        int error = promote_file(file);
        if (error) {
            forget_file_locked(file);
            tmp_file_spare_give(file);
            return error;
        }
    }
    *out = (KernelOpened){.resource = file_resource(file)};
    return 0;
}

int kernel_tmpfs_shm_open(KernelTmpFs *fs, GuestFdTable *files, const char *name, uint64_t flags, uint32_t mode) {
    if (!fs) return -LINUX_ENOSYS;
    int error = flags & KOPEN_CREAT ? kernel_policy_errno(kernel_policy_shm(KERNEL_POLICY_SHM_CREATE, name)) : 0;
    if (error) return error;
    lock(fs);
    uint32_t root = root_of(fs);
    uint32_t entry = find(fs, root, name);
    uint32_t index = entry ? entry_at(fs, entry)->node : 0;
    int created = 0;
    const KernelCredentials *cred = kernel_cred_current();
    if (entry) {
        const Node *node = node_at(fs, index);
        if ((flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) error = -LINUX_EEXIST;
        else if ((flags & KOPEN_TRUNC) && node->shm_allocated) error = -LINUX_EINVAL;
        else {
            unsigned access = 0;
            if ((flags & KOPEN_ACCMODE) != KOPEN_WRONLY) access |= KERNEL_MAY_READ;
            if ((flags & KOPEN_ACCMODE) != KOPEN_RDONLY) access |= KERNEL_MAY_WRITE;
            if (access & KERNEL_MAY_READ) error = kernel_policy_errno(kernel_policy_shm(KERNEL_POLICY_SHM_READ, name));
            if (!error && (access & KERNEL_MAY_WRITE)) error = kernel_policy_errno(kernel_policy_shm(KERNEL_POLICY_SHM_WRITE, name));
            if (!error) error = kernel_cred_permission(cred, node->mode, node->uid, node->gid, access);
        }
    } else if (!(flags & KOPEN_CREAT)) {
        error = -LINUX_ENOENT;
    } else {
        index = node_new(fs, fs->mount + 1, MODE_REGULAR | (mode & 07777), 0, NULL);
        if (index) {
            entry = link_node(fs, root, name, index);
            node_unref(fs, index);
        }
        if (!entry) error = -LINUX_ENOSPC;
        else created = 1;
    }
    KernelOpened opened;
    if (!error) error = file_new(fs, index, entry, flags, &opened);
    if (created) {
        if (error) unlink_entry(fs, entry);
        else ++entry_at(fs, entry)->refcount; // retain the exact entry until the FD is installed
    }
    unlock(fs);
    if (error) return error;

    int fd = guest_fd_add(files, opened.resource, GUEST_FD_CLOEXEC);
    if (created) {
        lock(fs);
        if (fd < 0 && entry_at(fs, entry)->linked) unlink_entry(fs, entry);
        entry_unref(fs, entry);
        unlock(fs);
    }
    return fd;
}

int kernel_tmpfs_shm_unlink(KernelTmpFs *fs, const char *name) {
    if (!fs) return -LINUX_ENOSYS;
    lock(fs);
    uint32_t entry = find(fs, root_of(fs), name);
    int error = -LINUX_ENOENT;
    if (entry) {
        const Node *node = node_at(fs, entry_at(fs, entry)->node);
        const KernelCredentials *cred = kernel_cred_current();
        error = kernel_policy_errno(kernel_policy_shm(KERNEL_POLICY_SHM_UNLINK, name));
        if (!error && cred->euid != node->uid)
            error = kernel_cred_permission(cred, node->mode, node->uid, node->gid, KERNEL_MAY_WRITE);
        if (!error) unlink_entry(fs, entry);
    }
    unlock(fs);
    return error;
}

static int file_reopen(void *object, uint64_t flags, GuestFdResource *out) {
    TmpFile *file = object;
    KernelTmpFs *fs = file->fs;
    lock(fs);
    Node *node = node_at(fs, file->node);
    int error = -LINUX_ENOSYS;
    if (flags & KOPEN_PATH) {
        KernelOpened opened;
        error = (flags & KOPEN_DIRECTORY) && !is_directory(node) ? -LINUX_ENOTDIR
              : file_new(fs, file->node, file->entry, flags, &opened);
        if (!error) *out = opened.resource;
    } else if (node->memfd) {
        unsigned access = 0;
        if (!(flags & KOPEN_PATH)) {
            if ((flags & KOPEN_ACCMODE) != KOPEN_WRONLY) access |= KERNEL_MAY_READ;
            if ((flags & KOPEN_ACCMODE) != KOPEN_RDONLY || (flags & KOPEN_TRUNC)) access |= KERNEL_MAY_WRITE;
        }
        error = flags & KOPEN_DIRECTORY ? -LINUX_ENOTDIR :
                kernel_cred_permission(kernel_cred_current(), node->mode, node->uid, node->gid, access);
        if (!error && (flags & KOPEN_TRUNC)) {
            error = node->size && (node->seals & SEAL_SHRINK) ? -LINUX_EPERM : resize(fs, file->node, 0);
            if (!error) remove_privs(fs, file->node), changed(node); // do_truncate's ATTR_KILL_*
        }
        if (!error) {
            KernelOpened opened;
            error = file_new(fs, file->node, 0, flags, &opened);
            if (!error) *out = opened.resource;
        }
    }
    unlock(fs);
    return error;
}

static TmpFile *own_file(const KernelTmpFs *fs, const GuestFdResource *resource) {
    if (resource->kind != GUEST_FILE_KERNEL || resource->ops != &file_ops) return NULL;
    TmpFile *file = resource->metadata;
    return file->fs->store == fs->store && file->fs->mount == fs->mount ? file : NULL;
}

// ---- KernelFsOps ------------------------------------------------------------------------------

// This process's pipe of FIFO `node`.
static KernelFifo *fifo_of(KernelTmpFs *fs, uint32_t node) {
    TmpCached *slot = cached(fs, node);
    if (!slot) return NULL;
    uint32_t generation = node_at(fs, node)->generation;
    if (slot->fifo && slot->fifo_generation != generation) release_fifo(slot);
    if (!slot->fifo && (slot->fifo = kernel_fifo_new())) slot->fifo_generation = generation;
    return slot->fifo;
}

typedef struct {
    KernelFifo *local;
    KernelOpened backing;
    KernelObjectId id;
    uint64_t device, ino;
} FifoOpen;

// Establish the inode and dentry's lifetime before the FIFO open can block.
static int prepare_fifo_open(KernelTmpFs *fs, uint32_t index, uint32_t entry, FifoOpen *fifo) {
    Instance *instance = fs->instance;
    if (!fs->table || !instance || !instance->fifos || !instance->fifo_inodes) {
        fifo->local = fifo_of(fs, index);
        return fifo->local ? file_new(fs, index, entry, KOPEN_RDONLY, &fifo->backing) : -LINUX_ENOMEM;
    }
    reap_descriptions(fs);
    uint32_t slot = KERNEL_SLOT_POOL_ALLOC(fs->store, description_pool, KERNEL_TMPFS_DESCRIPTIONS);
    if (!slot) return -LINUX_ENFILE;
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_TMPFS_FIFO_END};
    int error = kernel_object_get(instance->objects, &key, &fifo->id);
    if (error) {
        KERNEL_SLOT_POOL_FREE(fs->store, description_pool, slot);
        return error;
    }
    Node *node = node_at(fs, index);
    ++node->refcount;
    if (entry) ++entry_at(fs, entry)->refcount;
    fs->store->descriptions[slot - 1u] = (KernelTmpDescription){.id = fifo->id, .node = index, .entry = entry};
    kernel_object_set_aux_slot(instance->objects, fifo->id, slot);
    fifo->device = node_mount(fs, node)->device;
    fifo->ino = node->ino;
    return 0;
}

// Opens what `path` names, or creates it. A FIFO joins its queue after dropping the filesystem lock.
static int open_locked(KernelTmpFs *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                       const KernelNewOwner *owner, KernelOpened *out, FifoOpen *fifo) {
    int create = (kflags & KOPEN_CREAT) != 0, exclusive = create && (kflags & KOPEN_EXCL);
    TmpLookup found;
    int error = walk(fs, directory(fs, dir), path, !(kflags & KOPEN_NOFOLLOW) && !exclusive, &found);
    if (error) return error;
    uint32_t index = found.node, entry = found.entry;
    if (!index) {
        if (!create) return -LINUX_ENOENT;
        if (found.trailing_slash) return -LINUX_EISDIR;
        if (kflags & KOPEN_DIRECTORY) return -LINUX_EINVAL;
        if (!attached(fs, found.dir)) return -LINUX_ENOENT;
        if (!(index = node_new(fs, fs->mount + 1, MODE_REGULAR | (mode & 07777), found.dir, owner))) return -LINUX_ENOSPC;
        entry = link_node(fs, found.dir, found.walk.name, index);
        node_unref(fs, index);
        if (!entry) return -LINUX_ENOSPC;
        // A file this open made can be written whatever its mode, as Linux.
        return file_new(fs, index, entry, kflags, out);
    }
    if (exclusive) return -LINUX_EEXIST;
    Node *node = node_at(fs, index);
    if (is_type(node, MODE_LINK) && !(kflags & KOPEN_PATH)) return -LINUX_ELOOP;
    if ((kflags & KOPEN_DIRECTORY) && !is_directory(node)) return -LINUX_ENOTDIR;
    if (!entry) entry = node->entry;
    if (!(kflags & KOPEN_PATH)) {
        unsigned access = kflags & KOPEN_ACCMODE;
        int truncates = (kflags & KOPEN_TRUNC) && is_type(node, MODE_REGULAR);
        if (is_directory(node) && (access != KOPEN_RDONLY || create)) return -LINUX_EISDIR;
        if (is_type(node, MODE_SOCKET)) return -LINUX_ENXIO;
        if (is_type(node, MODE_FIFO)) return prepare_fifo_open(fs, index, entry, fifo);
        // A device node opens its device's driver (init_special_inode); no block device has one.
        if (is_type(node, MODE_CHARACTER)) return kernel_chrdev_open(node->rdev_major, node->rdev_minor, kflags, out);
        if (is_type(node, MODE_BLOCK)) return -LINUX_ENXIO;
        if (truncates && (error = resize(fs, index, 0))) return error;
        if (truncates) remove_privs(fs, index), changed(node); // do_truncate's ATTR_KILL_*
    }
    return file_new(fs, index, entry, kflags, out);
}

static int tmpfs_open(void *instance, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                      const KernelNewOwner *owner, KernelOpened *out) {
    KernelTmpFs *fs = instance;
    FifoOpen fifo = {0};
    *out = (KernelOpened){0};
    lock(fs);
    int error = open_locked(fs, dir, path, kflags, mode, owner, out, &fifo);
    unlock(fs);
    if (error) return error;
    if (fifo.local) {
        error = kernel_fifo_open(fifo.local, (unsigned)kflags, fs->block, &out->resource);
        if (error) kernel_opened_release(&fifo.backing);
        else kernel_fifo_set_inode(&out->resource, fifo.backing.resource);
    } else if (kernel_object_valid(fifo.id)) {
        error = kernel_shared_fifo_open(fs->instance, fifo.id, fifo.device, fifo.ino, (unsigned)kflags,
                                        fs->block, &out->resource);
    }
    return error;
}

static int tmpfs_tmpfile(void *instance, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                         KernelOpened *out) {
    KernelTmpFs *fs = instance;
    if ((kflags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EINVAL;
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, dir, path, 1, &found);
    uint32_t parent = found.node;
    if (!error && !is_directory(node_at(fs, parent))) error = -LINUX_ENOTDIR;
    if (!error && !attached(fs, parent)) error = -LINUX_ENOENT;
    uint32_t index = error ? 0 : node_new(fs, fs->mount + 1, MODE_REGULAR | (mode & 07777), parent, NULL);
    if (!error && !index) error = -LINUX_ENOSPC;
    if (!error) {
        // Never linked: its name is what /proc/self/fd shows, as Linux's "#inode".
        char name[32];
        snprintf(name, sizeof(name), "#%llu", (unsigned long long)node_at(fs, index)->ino);
        node_at(fs, index)->linkable = !(kflags & KOPEN_EXCL);
        uint32_t entry = entry_new(fs, parent, name);
        error = entry ? file_new(fs, index, entry, kflags & ~(uint64_t)KOPEN_DIRECTORY, out) : -LINUX_ENOSPC;
        if (entry) entry_unref(fs, entry);
    }
    node_unref(fs, index);
    unlock(fs);
    return error;
}

static int tmpfs_stat(void *instance, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    KernelTmpFs *fs = instance;
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, dir, path, !nofollow, &found);
    if (!error) fill_stat(fs, found.node, out);
    unlock(fs);
    return error;
}

// One step of a walk (KernelFsOps.lookup): the entry `name` of directory `dir`, and its handle when
// it is a directory, as node_of gives one (a handle holds nothing: node_release does nothing).
static int tmpfs_lookup(void *instance, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    KernelTmpFs *fs = instance;
    lock(fs);
    uint32_t parent = directory(fs, dir);
    int error = !parent ? -LINUX_ENOENT : !is_directory(node_at(fs, parent)) ? -LINUX_ENOTDIR : 0;
    uint32_t entry = error ? 0 : find(fs, parent, name);
    if (!error && !entry) error = -LINUX_ENOENT;
    if (!error) {
        uint32_t index = entry_at(fs, entry)->node;
        fill_stat(fs, index, out);
        if (child && is_directory(node_at(fs, index))) *child = handle_of_node(fs, index);
    }
    unlock(fs);
    return error;
}

// What the directory entry cache keeps of its names (core/fs/dcache.h): everything, until a change
// says otherwise (TRUST). Nothing outside the instance reaches a tmpfs, and every change to its
// names and modes is a call of core/, which reports it: in this process, and through the
// instance's journal in the others that share its store. A store of the process's own is copied
// by a host fork; a change one copy reports only makes the other forget more than it must.
// kernel_tmpfs_attach forgets what was cached of a store it lets go of.
static int tmpfs_cache_policy(void *instance) {
    (void)instance;
    return KERNEL_FS_CACHE_TRUST;
}

static int tmpfs_statfs(void *instance, KernelFsNode dir, const char *path, KernelStatfs *out) {
    KernelTmpFs *fs = instance;
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, dir, path, 1, &found);
    if (!error) fill_statfs(fs, out);
    unlock(fs);
    return error;
}

static int64_t tmpfs_readlink(void *instance, KernelFsNode dir, const char *path, char *out, size_t cap) {
    KernelTmpFs *fs = instance;
    lock(fs);
    TmpLookup found;
    int64_t result = lookup(fs, dir, path, 0, &found);
    if (!result && !is_type(node_at(fs, found.node), MODE_LINK)) result = -LINUX_EINVAL;
    if (!result) {
        Node *node = node_at(fs, found.node);
        size_t length = node->size < cap ? (size_t)node->size : cap;
        unsigned char *target = NULL;
        if (length && (result = view_of(fs, found.node, length, &target))) goto done;
        if (length) memcpy(out, target, length);
        touch_atime(node);
        result = (int64_t)length;
    }
done:
    unlock(fs);
    return result;
}

// Makes a node of `mode` (type and permissions) named by the last component of `path`, a
// symbolic link to `target` when it is one.
static int make(KernelTmpFs *fs, KernelFsNode dir, const char *path, uint32_t mode, const char *target,
                uint64_t device, const KernelNewOwner *owner) {
    lock(fs);
    TmpLookup found;
    int error = lookup_new(fs, dir, path, &found);
    uint32_t index = error ? 0 : node_new(fs, fs->mount + 1, mode, found.dir, owner);
    if (!error && !index) error = -LINUX_ENOSPC;
    if (!error && is_device(node_at(fs, index))) {
        node_at(fs, index)->rdev_major = kernel_dev_major(device);
        node_at(fs, index)->rdev_minor = kernel_dev_minor(device);
    }
    if (!error && target && *target) {
        size_t length = strlen(target);
        unsigned char *view;
        error = resize(fs, index, length);
        if (!error) error = hold_view(fs, index, 0, length, &view);
        if (!error) memcpy(view, target, length);
    }
    if (!error && !link_node(fs, found.dir, found.walk.name, index)) error = -LINUX_ENOSPC;
    node_unref(fs, index);
    unlock(fs);
    return error;
}

static int tmpfs_mkdir(void *instance, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    return make(instance, dir, path, MODE_DIRECTORY | (mode & 01777), NULL, 0, owner);
}

static int tmpfs_mknod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                 const KernelNewOwner *owner) {
    uint32_t type = mode & MODE_TYPE;
    if (type != MODE_FIFO && type != MODE_SOCKET && type != MODE_REGULAR && type != MODE_CHARACTER && type != MODE_BLOCK)
        return -LINUX_EPERM;
    return make(instance, dir, path, type | (mode & 07777), NULL, device, owner);
}

static int tmpfs_symlink(void *instance, const char *target, KernelFsNode dir, const char *path, const KernelNewOwner *owner) {
    return make(instance, dir, path, MODE_LINK | 0777, target, 0, owner);
}

static int tmpfs_unlink(void *instance, KernelFsNode dir, const char *path, int remove_directory) {
    KernelTmpFs *fs = instance;
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, dir, path, 0, &found);
    if (!error && !found.entry) error = remove_directory ? -LINUX_EBUSY : -LINUX_EISDIR;
    if (!error) {
        const Node *node = node_at(fs, found.node);
        if (remove_directory && !is_directory(node)) error = -LINUX_ENOTDIR;
        else if (!remove_directory && is_directory(node)) error = -LINUX_EISDIR;
        else if (node->first) error = -LINUX_ENOTEMPTY;
    }
    if (!error) unlink_entry(fs, found.entry);
    unlock(fs);
    return error;
}

// Whether `node` is `dir` or a directory above it.
static int contains(const KernelTmpFs *fs, uint32_t node, uint32_t dir) {
    for (uint32_t up = dir; up; up = up == root_of(fs) ? 0 : entry_at(fs, node_at(fs, up)->entry)->dir)
        if (up == node) return 1;
    return 0;
}

// Whether `node` may move out of directory `from` into directory `to`: a directory not below
// itself.
static int may_move(const KernelTmpFs *fs, uint32_t from, uint32_t node, uint32_t to) {
    if (!is_directory(node_at(fs, node)) || from == to) return 0;
    return contains(fs, node, to) ? -LINUX_EINVAL : 0;
}

static int rename_locked(KernelTmpFs *fs, KernelFsNode from, const char *from_path, KernelFsNode to,
                         const char *to_path, unsigned flags, TmpLookup *source, TmpLookup *target) {
    if (flags & ~(unsigned)(KERNEL_RENAME_NOREPLACE | KERNEL_RENAME_EXCHANGE)) return -LINUX_EINVAL;
    int error = lookup(fs, from, from_path, 0, source);
    if (error) return error;
    if ((error = walk(fs, directory(fs, to), to_path, 0, target))) return error;
    if (!source->entry || !target->dir) return -LINUX_EBUSY;
    if (!attached(fs, target->dir)) return -LINUX_ENOENT;
    uint32_t moved = source->node, replaced = target->node;
    if ((flags & KERNEL_RENAME_EXCHANGE) && !replaced) return -LINUX_ENOENT;
    if (replaced && (flags & KERNEL_RENAME_NOREPLACE)) return -LINUX_EEXIST;
    // Two names of one file: nothing to do, as POSIX says.
    if (replaced == moved) return 0;
    if ((error = may_move(fs, source->dir, moved, target->dir))) return error;
    if (flags & KERNEL_RENAME_EXCHANGE) {
        // The other file moves the other way.
        if ((error = may_move(fs, target->dir, replaced, source->dir))) return error;
        char source_name[KERNEL_NAME_MAX + 1], target_name[KERNEL_NAME_MAX + 1];
        strcpy(source_name, target->walk.name);
        strcpy(target_name, source->walk.name);
        uint32_t source_dir = source->dir;
        move_entry(fs, source->entry, target->dir, source_name);
        move_entry(fs, target->entry, source_dir, target_name);
        return 0;
    }
    if (replaced) {
        const Node *old = node_at(fs, replaced), *new = node_at(fs, moved);
        if (is_directory(new) && !is_directory(old)) return -LINUX_ENOTDIR;
        if (!is_directory(new) && is_directory(old)) return -LINUX_EISDIR;
        if (old->first) return -LINUX_ENOTEMPTY;
    }
    if (replaced) unlink_entry(fs, target->entry);
    move_entry(fs, source->entry, target->dir, target->walk.name);
    return 0;
}

static int tmpfs_rename(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to,
                        const char *to_path, unsigned flags) {
    KernelTmpFs *fs = instance;
    TmpLookup *found = malloc(2 * sizeof(*found));
    if (!found) return -LINUX_ENOMEM;
    lock(fs);
    int error = rename_locked(fs, from, from_path, to, to_path, flags, &found[0], &found[1]);
    unlock(fs);
    free(found);
    return error;
}

static int tmpfs_link(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                      int follow) {
    KernelTmpFs *fs = instance;
    TmpLookup *found = malloc(2 * sizeof(*found));
    if (!found) return -LINUX_ENOMEM;
    lock(fs);
    int error = lookup(fs, from, from_path, follow, &found[0]);
    uint32_t node = found[0].node;
    if (!error && is_directory(node_at(fs, node))) error = -LINUX_EPERM;
    if (!error) error = lookup_new(fs, to, to_path, &found[1]);
    if (!error && !node_at(fs, node)->links) error = -LINUX_ENOENT;
    if (!error && !link_node(fs, found[1].dir, found[1].walk.name, node)) error = -LINUX_ENOSPC;
    unlock(fs);
    free(found);
    return error;
}

// An open file of this mount gets a name (KernelFsOps.link_file).
static int tmpfs_link_file(void *instance, const GuestFdResource *file, KernelFsNode to, const char *to_path) {
    KernelTmpFs *fs = instance;
    if (file->ops != &file_ops) return -LINUX_EXDEV;
    const TmpFile *open = file->metadata;
    if (open->fs->store != fs->store || open->fs->mount != fs->mount) return -LINUX_EXDEV;
    lock(fs);
    Node *node = node_at(fs, open->node);
    TmpLookup found;
    int error = is_directory(node) ? -LINUX_EPERM : lookup_new(fs, to, to_path, &found);
    if (!error && !node->links && !node->linkable) error = -LINUX_ENOENT;
    if (!error && !link_node(fs, found.dir, found.walk.name, open->node)) error = -LINUX_ENOSPC;
    if (!error) node->linkable = 0;
    unlock(fs);
    return error;
}

static int tmpfs_chmod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    KernelTmpFs *fs = instance;
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, dir, path, !nofollow, &found);
    // Linux has no mode for a symbolic link to change.
    if (!error && is_type(node_at(fs, found.node), MODE_LINK)) error = -LINUX_EOPNOTSUPP;
    if (!error) error = set_mode(node_at(fs, found.node), mode);
    if (!error) acl_chmod(fs, found.node);
    unlock(fs);
    return error;
}

static int tmpfs_chown(void *instance, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                       int nofollow) {
    KernelTmpFs *fs = instance;
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, dir, path, !nofollow, &found);
    if (!error) {
        Node *node = node_at(fs, found.node);
        set_owner(fs, found.node, uid, gid, is_type(node, MODE_LINK) ? 0777 : mode);
    }
    unlock(fs);
    return error;
}

static int tmpfs_utimens(void *instance, KernelFsNode dir, const char *path, const KernelTimespec times[2],
                         int nofollow) {
    KernelTmpFs *fs = instance;
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, dir, path, !nofollow, &found);
    if (!error) set_times(node_at(fs, found.node), times);
    unlock(fs);
    return error;
}

int kernel_tmpfs_list_root(KernelTmpFs *fs, KernelDirEntry **entries, size_t *count) {
    lock(fs);
    uint32_t first = node_at(fs, root_of(fs))->first;
    size_t length = *count;
    for (uint32_t i = first; i; i = entry_at(fs, i)->next) ++length;
    if (length != *count) {
        KernelDirEntry *grown = realloc(*entries, length * sizeof(*grown));
        if (!grown) {
            unlock(fs);
            return -LINUX_ENOMEM;
        }
        *entries = grown;
        for (uint32_t i = first; i; i = entry_at(fs, i)->next) {
            const Entry *entry = entry_at(fs, i);
            const Node *node = node_at(fs, entry->node);
            KernelDirEntry *item = &grown[(*count)++];
            *item = (KernelDirEntry){.ino = node->ino, .type = kernel_dirent_type(node->mode)};
            strcpy(item->name, entry->name);
        }
    }
    unlock(fs);
    return 0;
}

static int tmpfs_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    KernelTmpFs *fs = instance;
    lock(fs);
    uint32_t dir = directory(fs, node);
    int error = dir && attached(fs, dir) ? entry_path(fs, dir == root_of(fs) ? 0 : node_at(fs, dir)->entry, "", out, cap)
                                         : -LINUX_ENOENT;
    unlock(fs);
    return error;
}

static int tmpfs_describe_file(void *instance, const GuestFdResource *resource, char *out, size_t cap) {
    KernelTmpFs *fs = instance;
    const GuestFdResource *backing = kernel_fifo_inode(resource);
    TmpFile *file = own_file(fs, backing ? backing : resource);
    KernelObjectId id;
    if (!file && (!fs->table || !kernel_shared_fifo_file_id(resource, &id))) return -LINUX_ENOENT;
    lock(fs);
    uint32_t node = 0, entry = 0;
    if (file) {
        node = file->node;
        entry = file->entry;
    } else {
        uint32_t slot = tmp_description_slot(fs, id);
        if (slot) {
            const KernelTmpDescription *description = &fs->store->descriptions[slot - 1u];
            if (node_at(fs, description->node)->mount == fs->mount + 1) {
                node = description->node;
                entry = description->entry;
            }
        }
    }
    int error = -LINUX_ENOENT;
    if (node && !node_at(fs, node)->memfd) {
        int deleted = entry ? !entry_at(fs, entry)->linked : node != root_of(fs);
        error = entry_path(fs, entry, deleted ? " (deleted)" : "", out, cap);
    }
    unlock(fs);
    return error;
}

static int tmpfs_node_of(void *instance, const GuestFdResource *resource, KernelFsNode *out) {
    KernelTmpFs *fs = instance;
    TmpFile *file = own_file(fs, resource);
    if (!file) return -LINUX_ENOTDIR;
    lock(fs);
    int error = is_directory(node_at(fs, file->node)) ? 0 : -LINUX_ENOTDIR;
    // The root is handle 0, as the mount table has it.
    if (!error)
        *out = file->node == root_of(fs) && !node_mount(fs, node_at(fs, file->node))->runtime
                   ? (KernelFsNode){0} : handle_of_node(fs, file->node);
    unlock(fs);
    return error;
}

static void tmpfs_node_release(void *instance, KernelFsNode node) { (void)instance, (void)node; }

// A file of this tmpfs, however it came to the process: opened here, or received from another
// process through the instance's view of the store (kernel_tmpfs_adopt_description), which no
// mount of this process opened (GuestFdResource.mount_id).
static int tmpfs_owns(void *instance, const GuestFdResource *resource) { return own_file(instance, resource) != NULL; }

// A tmpfs is what its store's mount of its name holds, which a snapshot saves (kernel_tmpfs_snapshot_save):
// its kind and name are what the restoring worker must mount at the same place.
static int tmpfs_snapshot(void *instance, KernelFsSnapshot *out) {
    KernelTmpFs *fs = instance;
    strcpy(out->kind, "tmpfs");
    snprintf(out->identity, sizeof(out->identity), "%s", mount_of(fs)->name);
    out->supplied = mount_of(fs)->supplied;
    return 0;
}

static int64_t tmpfs_xattr(KernelTmpFs *fs, KernelFsNode dir, const char *path, int nofollow,
                           KernelXattrOperation op, const char *name, void *value, size_t size, unsigned flags) {
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, dir, path, !nofollow, &found);
    int64_t result = error ? error : xattr_node(fs, found.node, op, name, value, size, flags);
    unlock(fs);
    return result;
}

static int64_t tmpfs_getxattr(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name,
                              void *out, size_t size) {
    return tmpfs_xattr(fs, dir, path, nofollow, KXATTR_GET, name, out, size, 0);
}

static int tmpfs_setxattr(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name,
                         const void *value, size_t size, int flags) {
    return (int)tmpfs_xattr(fs, dir, path, nofollow, KXATTR_SET, name, (void *)value, size, (unsigned)flags);
}

static int64_t tmpfs_listxattr(void *fs, KernelFsNode dir, const char *path, int nofollow, char *out, size_t size) {
    return tmpfs_xattr(fs, dir, path, nofollow, KXATTR_LIST, NULL, out, size, 0);
}

static int tmpfs_removexattr(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name) {
    return (int)tmpfs_xattr(fs, dir, path, nofollow, KXATTR_REMOVE, name, NULL, 0, 0);
}

const KernelFsOps kernel_tmpfs_ops = {
    .concurrent = 1,
    .posix_acl = 1,
    .open = tmpfs_open,
    .open_exclusive = tmpfs_open,
    .stat = tmpfs_stat,
    .statfs = tmpfs_statfs,
    .readlink = tmpfs_readlink,
    .mkdir = tmpfs_mkdir,
    .mknod = tmpfs_mknod,
    .unlink = tmpfs_unlink,
    .rename = tmpfs_rename,
    .link = tmpfs_link,
    .link_file = tmpfs_link_file,
    .symlink = tmpfs_symlink,
    .chmod = tmpfs_chmod,
    .chown = tmpfs_chown,
    .utimens = tmpfs_utimens,
    .getxattr = tmpfs_getxattr,
    .setxattr = tmpfs_setxattr,
    .listxattr = tmpfs_listxattr,
    .removexattr = tmpfs_removexattr,
    .describe = tmpfs_describe,
    .lookup = tmpfs_lookup,
    .cache_policy = tmpfs_cache_policy,
    .node_of = tmpfs_node_of,
    .owns = tmpfs_owns,
    .node_release = tmpfs_node_release,
    .describe_file = tmpfs_describe_file,
    .tmpfile = tmpfs_tmpfile,
    .snapshot = tmpfs_snapshot,
};

// ---- Stores and mounts --------------------------------------------------------------------------

void kernel_tmpfs_store_format(KernelTmpStore *store) {
    store->magic = KERNEL_TMPFS_MAGIC;
    store->version = KERNEL_TMPFS_VERSION;
    store->size = (uint32_t)(sizeof(*store) > UINT32_MAX ? UINT32_MAX : sizeof(*store));
    atomic_store(&store->lock, 0);
    atomic_store(&store->dropped, 0);
    store->free_nodes = store->free_entries = store->used_nodes = store->used_entries = store->mapped_only = 0;
    store->next_ino = store->next_object = store->next_mount = 0;
    memset(store->mounts, 0, sizeof(store->mounts));
}

int kernel_tmpfs_store_check(const KernelTmpStore *store) {
    return store->magic == KERNEL_TMPFS_MAGIC && store->version == KERNEL_TMPFS_VERSION &&
                   store->size == (uint32_t)(sizeof(*store) > UINT32_MAX ? UINT32_MAX : sizeof(*store))
               ? 0
               : -LINUX_EINVAL;
}

// The mount named `name` of the store, made with an empty root when the store has none: its
// index, or a negative Linux errno. Under the lock.
// The mount of the store named `name`; with `make`, made when there is none, its root `root`'s
// owner, permissions and times if given (kernel_tmpfs_attach_as), else root's with mode 01777.
static int find_mount(KernelTmpFs *fs, const char *name, int make, uint32_t device, const KernelStat *root_as) {
    KernelTmpStore *store = fs->store;
    int free_slot = -1;
    for (int index = 0; index < KERNEL_TMPFS_MOUNTS; ++index) {
        if (!store->mounts[index].name[0]) {
            if (free_slot < 0) free_slot = index;
        } else if (!strcmp(store->mounts[index].name, name)) {
            return index;
        }
    }
    if (!make) return -LINUX_ENOENT;
    if (free_slot < 0) return -LINUX_ENOSPC;
    KernelTmpMount *mount = &store->mounts[free_slot];
    *mount = (KernelTmpMount){.device = device ? device : 0x40 + (uint32_t)free_slot};
    snprintf(mount->name, sizeof(mount->name), "%s", name);
    // The root belongs to root and anyone may add to it, as Linux's /tmp: mode 01777.
    uint32_t root = node_new(fs, (uint32_t)free_slot + 1, MODE_DIRECTORY | 01777, 0, NULL);
    if (!root) {
        mount->name[0] = 0;
        return -LINUX_ENOSPC;
    }
    Node *top = node_at(fs, root);
    top->uid = top->gid = 0;
    if (root_as) {
        top->uid = root_as->uid;
        top->gid = root_as->gid;
        top->mode = MODE_DIRECTORY | (root_as->mode & 07777);
        top->atime = root_as->atime;
        top->mtime = root_as->mtime;
        top->ctime = root_as->ctime;
    }
    mount->root = root; // the mount holds the root's reference
    return free_slot;
}

// Runtime mounts own their tree until the last open file or mapped inode goes away. Count
// the references internal to the tree (its names and each name's parent) and the mount root.
static int mount_has_users(KernelTmpFs *fs, uint32_t slot) {
    KernelTmpStore *store = fs->store;
    uint64_t references = 0, internal = 1;
    for (uint32_t i = 0; i < store->used_nodes; ++i) {
        const Node *node = &store->nodes[i];
        if (node->mount != slot + 1) continue;
        if (node_mapped(fs, node)) return 1;
        references += node->refcount;
        internal += node->links;
    }
    for (uint32_t i = 0; i < store->used_entries; ++i) {
        const Entry *entry = &store->entries[i];
        if (entry->linked && node_at(fs, entry->dir)->mount == slot + 1) ++internal;
    }
    return references > internal;
}

static void reap_mounts(KernelTmpFs *fs) {
    for (uint32_t slot = 0; slot < KERNEL_TMPFS_MOUNTS; ++slot) {
        KernelTmpMount *mount = &fs->store->mounts[slot];
        if (!mount->retired || mount_has_users(fs, slot)) continue;
        // Unlinking a nonempty directory would leave the children holding its inode. The
        // directory is still reachable by index until those children are unlinked too.
        for (uint32_t i = 1; i <= fs->store->used_entries; ++i) {
            Entry *entry = entry_at(fs, i);
            if (entry->linked && node_at(fs, entry->dir)->mount == slot + 1) unlink_entry(fs, i);
        }
        node_unref(fs, mount->root);
        *mount = (KernelTmpMount){0};
    }
}

static int parse_mount_number(const char *text, int base, const char *units, uint64_t *out) {
    if (*text < '0' || *text > '9') return -LINUX_EINVAL;
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, base);
    if (errno == ERANGE) return -LINUX_EINVAL;
    for (unsigned i = 0; units[i] && *end; ++i) {
        if ((*end | 32) != units[i] || end[1]) continue;
        unsigned shift = (i + 1) * 10;
        if (value > UINT64_MAX >> shift) return -LINUX_EINVAL;
        value <<= shift;
        ++end;
        break;
    }
    if (*end) return -LINUX_EINVAL;
    *out = value;
    return 0;
}

static int tmp_type_mount(Instance *instance, GuestFdTable *files, const char *source, const char *data,
                          KernelMountRecord *record) {
    (void)files;
    (void)source;
    if (!instance || !instance->tmpfs || !instance->tmpfs_rights_views) return -LINUX_ENODEV;
    const KernelCredentials *cred = kernel_cred_current();
    KernelStat root = {.mode = 01777, .uid = cred->fsuid, .gid = cred->fsgid};
    root.atime = root.mtime = root.ctime = now();
    uint64_t max_bytes = 0, max_inodes = 0;
    char *options = strdup(data);
    if (!options) return -LINUX_ENOMEM;
    int error = 0;
    for (char *state = NULL, *part = strtok_r(options, ",", &state); part; part = strtok_r(NULL, ",", &state)) {
        char *value = strchr(part, '=');
        if (!value) {
            error = -LINUX_EINVAL;
            break;
        }
        *value++ = 0;
        uint64_t number;
        int mode = !strcmp(part, "mode"), size = !strcmp(part, "size"), blocks = !strcmp(part, "nr_blocks");
        int inodes = !strcmp(part, "nr_inodes");
        error = parse_mount_number(value, mode ? 8 : 10, size || blocks || inodes ? "kmg" : "", &number);
        if (error) break;
        if (mode && number <= 07777) root.mode = (uint32_t)number;
        else if (size && number < UINT64_MAX - PAGE) max_bytes = (number + PAGE - 1) & ~(uint64_t)(PAGE - 1);
        else if (blocks && number <= UINT64_MAX / PAGE) max_bytes = number * PAGE;
        else if (inodes) max_inodes = number;
        else if (number < UINT32_MAX && (!strcmp(part, "uid") || !strcmp(part, "gid"))) {
            int uid = part[0] == 'u';
            uint32_t id = kernel_cred_canonical_id(kernel_current, uid ? KERNEL_UID_MAP : KERNEL_GID_MAP, (uint32_t)number);
            if (id == UINT32_MAX) {
                error = -LINUX_EINVAL;
                break;
            }
            if (uid) root.uid = id;
            else root.gid = id;
        } else {
            error = -LINUX_EINVAL;
            break;
        }
    }
    free(options);
    if (error) return error;
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(&view);
    reap_mounts(&view);
    char identity[KERNEL_TMPFS_MOUNT_NAME];
    uint64_t serial = ++view.store->next_mount;
    snprintf(identity, sizeof(identity), "tmpfs:%llu", (unsigned long long)serial);
    int slot = find_mount(&view, identity, 1, 0, &root);
    if (slot >= 0) {
        KernelTmpMount *mount = &view.store->mounts[slot];
        mount->max_bytes = max_bytes;
        mount->max_inodes = max_inodes;
        mount->flags = record->flags;
        mount->runtime = 1;
        record->key = (uint32_t)slot;
        strcpy((char *)record->options, identity);
    }
    unlock(&view);
    return slot < 0 ? slot : 0;
}

static int tmp_record_matches(Instance *instance, const KernelMountRecord *record) {
    return record->key < KERNEL_TMPFS_MOUNTS &&
           !strcmp(instance->tmpfs->mounts[record->key].name, (const char *)record->options);
}

// Takes the lock to let go of a mount or of a bind mount's directory, which lets go of the
// objects of the files that go with it: 1, or 0 when the caller is to leave the work in the store
// for the lock's next holder (drain_deferred), and to call again with `again` if the store has no
// room for it.
// Mounts go under the mount space's lock (core/fs/mount_space.c), a word the broker waits for as
// it takes in the end of a process, so:
//   - a process of the instance does not take this lock there at all: letting go of an object
//     asks the broker (refactor/13-broker.md, section 3.1), and so does what the lock's holder
//     does first for the others (locked);
//   - the broker, whose own requests are calls, does it now if the lock is free, and does not wait
//     for it: its holder may be waiting for the broker's answer.
// `again`: the store had no room. Then the lock is waited for and the work done all the same,
// which is the wait, or the request, that must not be (refactor/90-known-defects.md).
static int lock_to_release(KernelTmpFs *fs, int again) {
    if (!fs->table) {
        lock(fs);
        return 1;
    }
    if (!fs->table->broker && kernel_ptable_may_ask_broker()) {
        lock(fs);
        return 1;
    }
    if (fs->table->broker && kernel_ptable_try_lock_member_word(fs->table, &fs->store->lock)) {
        locked(fs);
        return 1;
    }
    if (!again) return 0;
    kernel_ptable_wait_member_word(fs->table, &fs->store->lock);
    locked(fs);
    return 1;
}

// Leaves the retiring of the record's mount to the lock's next holder (drain_deferred): 1, or 0
// when every slot is taken. The record is copied, not looked at: the mounts are the lock's.
static int defer_unmount(KernelTmpStore *store, const KernelMountRecord *record) {
    for (uint32_t i = 0; i < KERNEL_TMPFS_UNMOUNTS; ++i) {
        uint32_t empty = 0;
        if (!atomic_compare_exchange_strong_explicit(&store->unmounts[i].state, &empty, 1, memory_order_acquire,
                                                     memory_order_relaxed))
            continue;
        store->unmounts[i].key = record->key;
        memset(store->unmounts[i].name, 0, sizeof(store->unmounts[i].name));
        strncpy(store->unmounts[i].name, (const char *)record->options, sizeof(store->unmounts[i].name) - 1);
        atomic_store_explicit(&store->unmounts[i].state, 2, memory_order_release);
        atomic_store_explicit(&store->deferred_pending, 1, memory_order_release);
        return 1;
    }
    return 0;
}

// Under the lock: the mount is out of the namespace, and goes once nothing has it open.
static void retire_mount(KernelTmpFs *fs, uint32_t key, const char *name) {
    if (key >= KERNEL_TMPFS_MOUNTS || !*name || strcmp(fs->store->mounts[key].name, name)) return;
    fs->store->mounts[key].retired = 1;
    reap_mounts(fs);
}

// A mount goes with its record, under the mount space's lock (core/fs/mount_space.c): see
// lock_to_release.
static void tmp_type_unmount(Instance *instance, const KernelMountRecord *record, int force) {
    (void)force;
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    if (!lock_to_release(&view, 0)) {
        if (defer_unmount(view.store, record)) return;
        lock_to_release(&view, 1);
    }
    retire_mount(&view, record->key, (const char *)record->options);
    unlock(&view);
}

static int tmp_type_busy(Instance *instance, const KernelMountRecord *record) {
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(&view);
    int busy = tmp_record_matches(instance, record) && mount_has_users(&view, record->key);
    unlock(&view);
    return busy;
}

static int tmp_type_attach(Instance *instance, const KernelMountRecord *record, void **out,
                           const KernelFsOps **ops, KernelFsNode *root, const struct KernelFiles *files) {
    (void)files;
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(&view);
    int error = -LINUX_ESTALE;
    if (tmp_record_matches(instance, record) && !view.store->mounts[record->key].retired) {
        KernelTmpFs *fs = &instance->tmpfs_rights_views[record->key];
        if (!fs->store) {
            *fs = view;
            fs->mount = record->key;
            fs->track_regular_opens = 1;
        }
        *out = fs;
        *ops = &kernel_tmpfs_ops;
        *root = handle_of_node(fs, root_of(fs));
        error = 0;
    }
    unlock(&view);
    return error;
}

int kernel_tmpfs_bind(KernelTmpFs *fs, KernelFsNode start, const char *path, uint32_t *slot, uint64_t *handle) {
    if (!fs->instance || fs->store != fs->instance->tmpfs) return -LINUX_EOPNOTSUPP;
    lock(fs);
    TmpLookup found;
    int error = lookup(fs, start, path, 0, &found);
    if (!error && !is_directory(node_at(fs, found.node))) error = -LINUX_ENOTDIR;
    if (!error) {
        ++node_at(fs, found.node)->refcount;
        *slot = fs->mount;
        *handle = handle_of_node(fs, found.node).handle;
    }
    unlock(fs);
    return error;
}

int kernel_tmpfs_attach_bind(Instance *instance, uint32_t slot, uint64_t handle, void **out, KernelFsNode *root) {
    if (slot >= KERNEL_TMPFS_MOUNTS) return -LINUX_ESTALE;
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance, .mount = slot};
    KernelFsNode node = {.handle = handle};
    lock(&view);
    uint32_t inode = directory(&view, node);
    if (inode) {
        KernelTmpFs *fs = &instance->tmpfs_rights_views[slot];
        if (!fs->store) {
            *fs = view;
            fs->track_regular_opens = 1;
        }
        ++node_at(&view, inode)->refcount;
        *out = fs;
        *root = node;
    }
    unlock(&view);
    return inode ? 0 : -LINUX_ESTALE;
}

// What kernel_tmpfs_bind_reference and tmp_type_unmount left in the store for the lock's next
// holder. Under the lock.
static void drain_deferred(KernelTmpFs *fs) {
    if (!atomic_exchange_explicit(&fs->store->deferred_pending, 0, memory_order_acquire)) return;
    int any = 0;
    for (uint32_t i = 0; i < KERNEL_TMPFS_DEFERRED; ++i) {
        uint32_t node = atomic_exchange_explicit(&fs->store->deferred[i], 0, memory_order_acquire);
        if (!node) continue;
        node_unref(fs, node);
        any = 1;
    }
    if (any) reap_mounts(fs);
    for (uint32_t i = 0; i < KERNEL_TMPFS_UNMOUNTS; ++i) {
        if (atomic_load_explicit(&fs->store->unmounts[i].state, memory_order_acquire) != 2) continue;
        retire_mount(fs, fs->store->unmounts[i].key, fs->store->unmounts[i].name);
        atomic_store_explicit(&fs->store->unmounts[i].state, 0, memory_order_release);
    }
}

// Leaves the release of `node`'s hold to the lock's next holder: 1, or 0 when every slot is taken.
// The hold keeps the node what it is until then.
static int defer_unref(KernelTmpStore *store, uint32_t node) {
    for (uint32_t i = 0; i < KERNEL_TMPFS_DEFERRED; ++i) {
        uint32_t empty = 0;
        if (atomic_compare_exchange_strong_explicit(&store->deferred[i], &empty, node, memory_order_release,
                                                    memory_order_relaxed)) {
            atomic_store_explicit(&store->deferred_pending, 1, memory_order_release);
            return 1;
        }
    }
    return 0;
}

// A bind mount's hold on its root directory: taken as a process's mount namespace takes the mount,
// let go of as the last one that has it goes, under the mount space's lock, by a process of the
// instance or by the broker as a process's namespace goes with it (lock_to_release); and by a
// process as it drops its own view of a mount that is gone, with no lock held.
void kernel_tmpfs_bind_reference(void *object, KernelFsNode root, int retain) {
    KernelTmpFs *fs = object;
    if (retain) {
        lock(fs);
    } else if (!lock_to_release(fs, 0)) {
        uint32_t node = (uint32_t)root.handle;
        // The hold being let go of keeps the node, and its generation, until it is drained.
        if (node && node <= KERNEL_TMPFS_NODES && defer_unref(fs->store, node)) return;
        lock_to_release(fs, 1);
    }
    uint32_t node = directory(fs, root);
    if (node) {
        if (retain) ++node_at(fs, node)->refcount;
        else {
            node_unref(fs, node);
            reap_mounts(fs);
        }
    }
    unlock(fs);
}

void kernel_tmpfs_release_bind(Instance *instance, uint32_t slot, uint64_t handle) {
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance, .mount = slot};
    kernel_tmpfs_bind_reference(&view, (KernelFsNode){.handle = handle}, 0);
}

static int tmp_type_keep_detached(void *object, KernelFsNode root) {
    KernelTmpFs *fs = object;
    lock(fs);
    int keep = directory(fs, root) && mount_has_users(fs, fs->mount);
    unlock(fs);
    return keep;
}

const KernelFsType kernel_tmpfs_type = {
    .name = "tmpfs",
    .nodev = 1,
    .mount = tmp_type_mount,
    .unmount = tmp_type_unmount,
    .attach = tmp_type_attach,
    .busy = tmp_type_busy,
    .keep_detached = tmp_type_keep_detached,
};

static int setup(KernelTmpFs *fs, KernelTmpStore *store, Instance *instance, KernelProcessTable *table,
                 const char *name, uint32_t device, const KernelStat *root_as) {
    *fs = (KernelTmpFs){.store = store, .table = table, .instance = instance};
    if (!table) kernel_mutex_init(&fs->lock);
    lock(fs);
    int mount = find_mount(fs, name, 1, device, root_as);
    unlock(fs);
    if (mount < 0) return mount;
    fs->mount = (uint32_t)mount;
    return 0;
}

static int init_as(KernelTmpFs *fs, const KernelStat *root_as) {
    KernelTmpStore *store = calloc(1, sizeof(*store));
    if (!store) return -LINUX_ENOMEM;
    kernel_tmpfs_store_format(store);
    int error = setup(fs, store, NULL, NULL, "tmpfs", next_device++, root_as);
    if (error) {
        free(store);
        return error;
    }
    fs->owns_store = 1;
    return 0;
}

int kernel_tmpfs_init(KernelTmpFs *fs) { return init_as(fs, NULL); }

// Lets go of a tmpfs of the process's own that nothing is open on.
static void leave(KernelTmpFs *fs) {
    if (fs->cache) {
        for (uint32_t index = 1; index <= fs->cache->high; ++index) {
            TmpCached *slot = &fs->cache->slots[index - 1];
            release_slot(slot);
            if (slot->fifo) release_fifo(slot);
        }
        free(fs->cache);
    }
    if (fs->owns_store) free(fs->store);
    free(fs->restored);
    *fs = (KernelTmpFs){0};
}

int kernel_tmpfs_destroy(KernelTmpFs *fs) {
    if (!fs->store) return 0;
    if (fs->files) return -LINUX_EBUSY;
    kernel_dcache_forget_fs(fs);
    leave(fs);
    return 0;
}

int kernel_tmpfs_attach(KernelTmpFs *fs, Instance *instance, const char *name) {
    return kernel_tmpfs_attach_as(fs, instance, name, NULL);
}

int kernel_tmpfs_attach_as(KernelTmpFs *fs, Instance *instance, const char *name, const KernelStat *root) {
    const KernelBlockHooks *block = fs->store ? fs->block : NULL;
    int shared = instance && instance->tmpfs && instance->processes;
    if (fs->store && (!shared || fs->store == instance->tmpfs)) return 0; // as asked already
    // Its names are another store's now: the cache knows them by the same file system.
    int error = kernel_tmpfs_destroy(fs);
    if (error) return error;
    error = shared ? setup(fs, instance->tmpfs, instance, instance->processes, name, 0, root) : init_as(fs, root);
    if (error) return error;
    if (!shared) snprintf(mount_of(fs)->name, sizeof(mount_of(fs)->name), "%s", name);
    fs->block = block;
    return 0;
}

int kernel_ashmem_open(Instance *instance, unsigned flags, KernelOpened *out) {
    if (!instance || !instance->tmpfs || !instance->tmpfs_rights_views) return -LINUX_ENODEV;
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(&view);
    int mount = find_mount(&view, "/dev/shm", 1, 0, NULL);
    int error = mount < 0 ? mount : 0;
    if (!error) {
        KernelTmpFs *fs = &instance->tmpfs_rights_views[mount];
        if (!fs->store) {
            *fs = view;
            fs->mount = (uint32_t)mount;
        }
        uint32_t index = node_new(fs, (uint32_t)mount + 1, MODE_REGULAR | 0666, 0, NULL);
        if (!index) error = -LINUX_ENOSPC;
        else {
            Node *node = node_at(fs, index);
            node->memfd = 1;
            node->ashmem = 8 | 7;
            node->entry = entry_new(fs, root_of(fs), "");
            error = node->entry ? file_new(fs, index, 0, flags, out) : -LINUX_ENOSPC;
            node_unref(fs, index);
        }
    }
    unlock(&view);
    return error;
}

int kernel_tmpfs_memfd_create(Instance *instance, GuestFdTable *files, const GuestMemory *memory,
                              uint64_t address, uint32_t flags) {
    if (flags & ~(MEMFD_CLOEXEC | MEMFD_ALLOW_SEALING | MEMFD_NOEXEC_SEAL | MEMFD_EXEC) ||
        ((flags & MEMFD_NOEXEC_SEAL) && (flags & MEMFD_EXEC))) return -LINUX_EINVAL;
    char name[MEMFD_NAME_CAPACITY];
    int error = guest_copy_string(memory, address, name, sizeof(name));
    if (error) return error == -LINUX_ENAMETOOLONG ? -LINUX_EINVAL : error;

    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(&view);
    int mount = find_mount(&view, "/dev/shm", 1, 0, NULL);
    GuestFdResource resource = {0};
    if (mount < 0) error = mount;
    else {
        KernelTmpFs *fs = &instance->tmpfs_rights_views[mount];
        if (!fs->store) {
            *fs = view;
            fs->mount = (uint32_t)mount;
        }
        uint32_t index = node_new(fs, (uint32_t)mount + 1,
                                  MODE_REGULAR | (flags & MEMFD_NOEXEC_SEAL ? 0666 : 0777), 0, NULL);
        if (!index) error = -LINUX_ENOSPC;
        else {
            Node *node = node_at(fs, index);
            node->memfd = 1;
            node->seals = flags & MEMFD_NOEXEC_SEAL ? SEAL_EXEC : flags & MEMFD_ALLOW_SEALING ? 0 : SEAL_SEAL;
            node->entry = entry_new(fs, root_of(fs), name);
            KernelOpened opened;
            error = node->entry ? file_new(fs, index, 0, KOPEN_RDWR, &opened) : -LINUX_ENOSPC;
            if (!error) resource = opened.resource;
            node_unref(fs, index); // the descriptor owns its own reference
        }
    }
    unlock(&view);
    return error ? error : guest_fd_add(files, resource, flags & MEMFD_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

int kernel_tmpfs_text_create(Instance *instance, const void *text, size_t size, unsigned flags, int64_t offset,
                             GuestFdResource *out, KernelObjectId *id) {
    if (!instance || !instance->tmpfs || !instance->tmpfs_rights_views || !instance->objects) return 0;
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(&view);
    int mount = find_mount(&view, "/dev/shm", 1, 0, NULL), error = mount < 0 ? mount : 0;
    KernelTmpFs *fs = error ? NULL : &instance->tmpfs_rights_views[mount];
    assert(error || fs); // an element of the instance's views
    if (fs && !fs->store) {
        *fs = view;
        fs->mount = (uint32_t)mount;
    }
    uint32_t index = error ? 0 : node_new(fs, (uint32_t)mount + 1, MODE_REGULAR | 0444, 0, NULL);
    if (!error && !index) error = -LINUX_ENOSPC;
    TmpFile *file = NULL;
    if (!error) {
        // Unnamed and read by no name: a memfd's detached label keeps it a file of no directory.
        Node *node = node_at(fs, index);
        node->memfd = 1;
        node->seals = SEAL_SEAL;
        node->entry = entry_new(fs, root_of(fs), "kernfs");
        KernelOpened opened;
        error = node->entry ? file_new(fs, index, 0, KOPEN_RDWR, &opened) : -LINUX_ENOSPC;
        if (!error) file = opened.resource.metadata;
        assert(error || file); // an open file is its resource's metadata
        node_unref(fs, index); // the open file owns its own reference
    }
    int64_t written = file && size ? file_pwrite_locked(file, text, size, 0) : 0;
    if (written < 0) error = (int)written;
    if (file && !error) {
        // The text is in it: the file is the one the caller had, its access and position.
        node_at(fs, file->node)->seals |= SEAL_WRITE | SEAL_GROW | SEAL_SHRINK;
        // O_DIRECTORY stays, as in file_new: F_SETFL keeps what access_flags holds, and a shared
        // directory's text (kernel_text_share_directory) answers its F_GETFL.
        file->access_flags = flags & (KOPEN_ACCMODE | KOPEN_DIRECTORY | KOPEN_PATH);
        file->state.flags = flags;
        file->state.offset = offset;
        error = promote_file(file);
    }
    GuestFdResource resource = file ? file_resource(file) : (GuestFdResource){0};
    if (!error) *id = file->description;
    unlock(&view);
    if (error && file) file_close(file);
    if (error) return error;
    *out = resource;
    return 1;
}

// A write of a text's bytes from `at`, under the lock: its seals are against the guest, which never
// holds it; its size stays.
static int text_write_locked(TmpFile *file, size_t at, const void *bytes, size_t size) {
    Node *node = node_at(file->fs, file->node);
    if (!node->memfd || at > node->size || size > node->size - at) return -LINUX_EINVAL;
    unsigned seals = node->seals;
    node->seals &= ~(unsigned)(SEAL_WRITE | SEAL_FUTURE_WRITE);
    int64_t written = file_pwrite_locked(file, bytes, size, (int64_t)at);
    node->seals = seals;
    return written < 0 ? (int)written : 0;
}

int kernel_tmpfs_text_write(const GuestFdResource *resource, size_t at, const void *text, size_t size) {
    if (resource->ops != &file_ops) return -LINUX_EINVAL;
    TmpFile *file = resource->metadata;
    lock(file->fs);
    int error = text_write_locked(file, at, text, size);
    unlock(file->fs);
    return error;
}

// The count at byte `at` of the text, under the lock.
static int text_count_locked(TmpFile *file, size_t at, uint64_t *count) {
    int64_t read = file_pread_locked(file, count, sizeof(*count), (int64_t)at);
    return read == (int64_t)sizeof(*count) ? 0 : read < 0 ? (int)read : -LINUX_EINVAL;
}

int kernel_tmpfs_text_mark(const GuestFdResource *resource, size_t at, int64_t *offset, uint64_t *count) {
    if (resource->ops != &file_ops) return -LINUX_EINVAL;
    TmpFile *file = resource->metadata;
    lock(file->fs);
    int error = text_count_locked(file, at, count);
    *offset = file_state(file)->offset;
    unlock(file->fs);
    return error;
}

int kernel_tmpfs_text_move(const GuestFdResource *resource, size_t at, int64_t *offset, uint64_t *count, int64_t next) {
    if (resource->ops != &file_ops || next < 0) return -LINUX_EINVAL;
    TmpFile *file = resource->metadata;
    lock(file->fs);
    KernelTmpFileState *state = file_state(file);
    uint64_t now = 0; // read whole or not at all (text_count_locked)
    int moved = text_count_locked(file, at, &now);
    if (!moved) {
        moved = state->offset == *offset && now == *count;
        if (!moved) {
            *offset = state->offset, *count = now;
        } else if (*offset == 0) {
            // A move from the start counts, in the same step: no two holders' moves both do.
            ++now;
            moved = text_write_locked(file, at, &now, sizeof(now));
            if (!moved) state->offset = next, *count = now, moved = 1;
        } else {
            state->offset = next;
        }
    }
    unlock(file->fs);
    return moved;
}

int kernel_tmpfs_unlinked_create(Instance *instance, const void *bytes, size_t size, uint32_t mode,
                                 unsigned flags, int64_t offset, GuestFdResource *out) {
    if (!instance || !instance->tmpfs || !instance->tmpfs_rights_views || !instance->objects) return -LINUX_ENOSYS;
    KernelTmpFs view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(&view);
    int mount = find_mount(&view, "/dev/shm", 1, 0, NULL), error = mount < 0 ? mount : 0;
    KernelTmpFs *fs = error ? NULL : &instance->tmpfs_rights_views[mount];
    assert(error || fs); // an element of the instance's views
    if (fs && !fs->store) {
        *fs = view;
        fs->mount = (uint32_t)mount;
    }
    uint32_t index = error ? 0 : node_new(fs, (uint32_t)mount + 1, MODE_REGULAR | (mode & 07777), 0, NULL);
    if (!error && !index) error = -LINUX_ENOSPC;
    TmpFile *file = NULL;
    if (!error) {
        Node *node = node_at(fs, index);
        node->memfd = 1;
        node->seals = SEAL_SEAL;
        node->entry = entry_new(fs, root_of(fs), "unlinked");
        KernelOpened opened;
        error = node->entry ? file_new(fs, index, 0, KOPEN_RDWR, &opened) : -LINUX_ENOSPC;
        if (!error) file = opened.resource.metadata;
        assert(error || file); // an open file is its resource's metadata
        node_unref(fs, index);
    }
    int64_t written = file && size ? file_pwrite_locked(file, bytes, size, 0) : 0;
    if (written < 0) error = (int)written;
    if (file && !error) {
        file->access_flags = flags & (KOPEN_ACCMODE | KOPEN_PATH);
        file->state.flags = flags;
        file->state.offset = offset;
    }
    GuestFdResource resource = file ? file_resource(file) : (GuestFdResource){0};
    unlock(&view);
    if (error && file) file_close(file);
    if (error) return error;
    *out = resource;
    return 0;
}

// ---- System V shared memory -----------------------------------------------------------------------

static uint32_t node_of_ino(const KernelTmpFs *fs, uint64_t ino);

// The instance's view of its store's mount `mount` (by index, or by `name` when `mount` is -1,
// made when `make`), locked through `view`; NULL with *error.
static KernelTmpFs *segment_fs(Instance *instance, KernelTmpFs *view, int mount, const char *name, int make,
                               int *error) {
    *error = 0;
    if (!instance || !instance->tmpfs || !instance->tmpfs_rights_views) {
        *error = -LINUX_ENOSYS;
        return NULL;
    }
    *view = (KernelTmpFs){.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(view);
    if (mount < 0) mount = find_mount(view, name, make, 0, NULL);
    else if (mount >= KERNEL_TMPFS_MOUNTS || !instance->tmpfs->mounts[mount].name[0]) mount = -LINUX_ENOENT;
    if (mount < 0) {
        *error = mount;
        unlock(view);
        return NULL;
    }
    KernelTmpFs *fs = &instance->tmpfs_rights_views[mount];
    if (!fs->store) {
        *fs = *view;
        fs->mount = (uint32_t)mount;
    }
    return fs;
}

int kernel_tmpfs_segment_create(Instance *instance, uint64_t size, int32_t key, uint32_t *mount, uint64_t *ino,
                                uint64_t *identity) {
    KernelTmpFs view;
    int error;
    KernelTmpFs *fs = segment_fs(instance, &view, -1, "/dev/shm", 1, &error);
    if (!fs) return error;
    uint32_t index = node_new(fs, fs->mount + 1, MODE_REGULAR | 0600, 0, NULL); // its reference is the caller's
    if (!index) error = -LINUX_ENOSPC;
    else {
        char label[16];
        snprintf(label, sizeof(label), "SYSV%08x", (uint32_t)key);
        Node *node = node_at(fs, index);
        node->memfd = 1;
        node->sysv = 1;
        node->seals = SEAL_SEAL;
        node->entry = entry_new(fs, root_of(fs), label);
        error = node->entry ? resize(fs, index, size) : -LINUX_ENOSPC;
        if (error) node_unref(fs, index);
        else {
            *mount = fs->mount;
            *ino = node->ino;
            *identity = identity_of(fs, node);
        }
    }
    unlock(&view);
    return error;
}

void kernel_tmpfs_segment_release(Instance *instance, uint32_t mount, uint64_t ino) {
    KernelTmpFs view;
    int error;
    KernelTmpFs *fs = segment_fs(instance, &view, (int)mount, NULL, 0, &error);
    if (!fs) return;
    uint32_t index = node_of_ino(fs, ino);
    if (index && node_at(fs, index)->refcount) node_unref(fs, index);
    unlock(&view);
}

// A node only mappings held (on the mapped_only list) is held again by whoever opens it.
static void revive(KernelTmpFs *fs, uint32_t index) {
    for (uint32_t *link = &fs->store->mapped_only; *link; link = &node_at(fs, *link)->next_free)
        if (*link == index) {
            *link = node_at(fs, index)->next_free;
            node_at(fs, index)->next_free = 0;
            return;
        }
}

int kernel_tmpfs_segment_open(Instance *instance, uint32_t mount, uint64_t ino, int writable, GuestFdResource *out) {
    KernelTmpFs view;
    int error;
    KernelTmpFs *fs = segment_fs(instance, &view, (int)mount, NULL, 0, &error);
    if (!fs) return error;
    reap_mapped_nodes(fs);
    uint32_t index = node_of_ino(fs, ino);
    if (!index || !node_at(fs, index)->sysv) error = -LINUX_ENOENT;
    else {
        if (!node_at(fs, index)->refcount) revive(fs, index);
        unsigned flags = writable ? KOPEN_RDWR : KOPEN_RDONLY;
        KernelOpened opened;
        error = file_new(fs, index, 0, flags, &opened);
        if (!error) {
            TmpFile *file = opened.resource.metadata;
            file->access_flags = flags;
            file->state = (KernelTmpFileState){.flags = flags};
            *out = opened.resource;
        }
    }
    unlock(&view);
    return error;
}

const char *kernel_tmpfs_segment_mount(Instance *instance, uint32_t mount) {
    if (!instance || !instance->tmpfs || mount >= KERNEL_TMPFS_MOUNTS || !instance->tmpfs->mounts[mount].name[0])
        return NULL;
    return instance->tmpfs->mounts[mount].name;
}

int kernel_tmpfs_segment_adopt(Instance *instance, const char *name, uint64_t ino, int32_t key, int hold,
                               uint32_t *mount, uint64_t *identity) {
    KernelTmpFs view;
    int error;
    KernelTmpFs *fs = segment_fs(instance, &view, -1, name, 0, &error);
    if (!fs) return error;
    uint32_t index = node_of_ino(fs, ino);
    if (!index || !is_type(node_at(fs, index), MODE_REGULAR)) error = -LINUX_EINVAL;
    else {
        // The tmpfs's restore made it an unnamed file: it is a segment's again, with its label.
        Node *node = node_at(fs, index);
        if (!node->entry) {
            char label[16];
            snprintf(label, sizeof(label), "SYSV%08x", (uint32_t)key);
            node->entry = entry_new(fs, root_of(fs), label);
        }
        node->memfd = node->sysv = 1;
        node->seals = SEAL_SEAL;
        if (hold) {
            if (!node->refcount) revive(fs, index);
            ++node->refcount;
        }
        *mount = fs->mount;
        *identity = identity_of(fs, node);
    }
    unlock(&view);
    return error;
}

int kernel_tmpfs_segment_object(Instance *instance, uint32_t mount, uint64_t ino, uint64_t end, int64_t *handle,
                                uint64_t *capacity, uint64_t *identity) {
    KernelTmpFs view;
    int error;
    KernelTmpFs *fs = segment_fs(instance, &view, (int)mount, NULL, 0, &error);
    if (!fs) return error;
    uint32_t index = node_of_ino(fs, ino);
    error = index ? memory_object_locked(fs, index, end, 1, handle, capacity, identity) : -LINUX_ENOENT;
    unlock(&view);
    return error;
}

int kernel_tmpfs_segment_write(Instance *instance, uint32_t mount, uint64_t ino, const void *bytes, uint64_t size,
                               uint64_t offset) {
    KernelTmpFs view;
    int error;
    KernelTmpFs *fs = segment_fs(instance, &view, (int)mount, NULL, 0, &error);
    if (!fs) return error;
    uint32_t index = node_of_ino(fs, ino);
    unsigned char *target = NULL;
    error = !index ? -LINUX_ENOENT : offset > UINT64_MAX - size || offset + size > node_at(fs, index)->size
                                         ? -LINUX_EINVAL : hold_view(fs, index, offset, offset + size, &target);
    if (!error) {
        memcpy(target + offset, bytes, (size_t)size);
        publish(fs, index, offset, size);
    }
    unlock(&view);
    return error;
}

void kernel_tmpfs_process_exit(KernelTmpFs *fs) {
    if (!fs->store) return;
    lock(fs);
    // Only references the process holds: a fork child that never took its own has none.
    if (!fs->table || fs->holder == fs->table->self)
        for (TmpFile *file = fs->files; file; file = file->next) file_release_locked(file);
    unlock(fs);
}

void kernel_tmpfs_rights_exit(Instance *instance) {
    if (!instance || !instance->tmpfs_rights_views) return;
    for (unsigned index = 0; index < KERNEL_TMPFS_MOUNTS; ++index)
        kernel_tmpfs_process_exit(&instance->tmpfs_rights_views[index]);
}

void kernel_tmpfs_rights_destroy(Instance *instance) {
    for (unsigned index = 0; index < KERNEL_TMPFS_MOUNTS; ++index)
        leave(&instance->tmpfs_rights_views[index]);
}

// ---- Snapshots ------------------------------------------------------------------------------------
//
// The payload of a SNAPSHOT_TMPFS section: the mount's name; then each node (its root first, then
// each directory's entries in their order, then the nodes no name leads to): u64 ino, u32 mode,
// u32 uid, u32 gid, three times (i64 seconds, i64 nanoseconds), u64 size; a symbolic link's
// target, or a regular file's bytes as runs of pages that hold something (u64 offset, u64 length,
// the bytes), ended by a run of length 0. Ended by an ino of 0. Then each name: u64 ino of its
// directory, u64 ino of its node, its name (a string), in each directory's order. Ended by a
// directory ino of 0.

static void put_time(SnapshotWriter *out, KernelTimespec time) {
    snapshot_put_u64(out, (uint64_t)time.sec);
    snapshot_put_u64(out, (uint64_t)time.nsec);
}

static KernelTimespec get_time(SnapshotReader *in) {
    KernelTimespec time;
    time.sec = (int64_t)snapshot_get_u64(in);
    time.nsec = (int64_t)snapshot_get_u64(in);
    return time;
}

static int all_zero(const unsigned char *bytes, size_t size) {
    for (size_t index = 0; index < size; ++index)
        if (bytes[index]) return 0;
    return 1;
}

static int put_node(KernelTmpFs *fs, SnapshotWriter *out, uint32_t index) {
    const Node *node = node_at(fs, index);
    if (node->ashmem) return -LINUX_ENOTSUP;
    snapshot_put_u64(out, node->ino);
    snapshot_put_u32(out, node->mode | (node->memfd ? SNAPSHOT_MEMFD : 0) | (node->xattrs ? SNAPSHOT_XATTRS : 0));
    snapshot_put_u32(out, node->uid);
    snapshot_put_u32(out, node->gid);
    put_time(out, node->atime);
    put_time(out, node->mtime);
    put_time(out, node->ctime);
    // The size of a file or a link; a device node's number (major high, minor low); 0 otherwise.
    snapshot_put_u64(out, is_type(node, MODE_REGULAR) || is_type(node, MODE_LINK) ? node->size
                          : is_device(node) ? (uint64_t)node->rdev_major << 32 | node->rdev_minor
                                            : 0);
    if (node->memfd) {
        snapshot_put_u32(out, node->seals);
        snapshot_put_string(out, entry_at(fs, node->entry)->name);
    }
    if (node->xattrs) {
        snapshot_put_u32(out, node->xattrs);
        for (unsigned i = 0; i < KERNEL_TMPFS_XATTRS; ++i) {
            const KernelTmpXattr *attr = &fs->store->xattrs[i];
            if (attr->node != index) continue;
            snapshot_put_string(out, attr->name);
            snapshot_put_u32(out, attr->size);
            snapshot_put_bytes(out, fs->store->xattr_values + attr->offset, attr->size);
        }
    }
    if (!is_type(node, MODE_REGULAR) && !is_type(node, MODE_LINK)) return 0;
    // A link's object holds its target (make, restore_contents).
    uint64_t size = node->size;
    unsigned char *view = NULL;
    int error = 0;
    if (is_type(node, MODE_LINK)) {
        if (size && !node->object) return -LINUX_EIO;
        if (size && (error = view_of(fs, index, size, &view))) return error;
        snapshot_put_bytes(out, view, (size_t)size);
        return 0;
    }
    // Runs of pages that hold something, among those the object holds: the rest reads as zero, and
    // what the object does not hold is not looked at, so a sparse file costs what it holds.
    for (uint64_t from = 0; from < size;) {
        uint64_t stop;
        int held;
        if ((error = run_at(fs, index, from, size, &stop, &held))) return error;
        if (held && (error = view_of(fs, index, stop, &view))) return error;
        if (held) fetch(fs, index, from, stop - from);
        for (uint64_t at = from; held && at < stop;) {
            uint64_t page = stop - at < PAGE ? stop - at : PAGE;
            if (all_zero(view + at, (size_t)page)) {
                at += page;
                continue;
            }
            uint64_t end = at + page;
            while (end < stop) {
                uint64_t next = stop - end < PAGE ? stop - end : PAGE;
                if (all_zero(view + end, (size_t)next)) break;
                end += next;
            }
            snapshot_put_u64(out, at);
            snapshot_put_u64(out, end - at);
            snapshot_put_bytes(out, view + at, (size_t)(end - at));
            at = end;
        }
        from = stop;
    }
    snapshot_put_u64(out, 0);
    snapshot_put_u64(out, 0);
    return 0;
}

// Writes the nodes below directory `dir` (whose own record is out already), depth first, each
// once: a node with several names goes with the first (`seen`, by node index).
static int put_tree(KernelTmpFs *fs, SnapshotWriter *out, uint32_t dir, unsigned depth, unsigned char *seen) {
    if (depth > KERNEL_PATH_MAX) return -LINUX_ELOOP;
    for (uint32_t at = node_at(fs, dir)->first; at; at = entry_at(fs, at)->next) {
        uint32_t index = entry_at(fs, at)->node;
        if (seen[index - 1]) continue;
        seen[index - 1] = 1;
        int error = put_node(fs, out, index);
        if (!error && is_directory(node_at(fs, index))) error = put_tree(fs, out, index, depth + 1, seen);
        if (error) return error;
    }
    return 0;
}

static void put_names(KernelTmpFs *fs, SnapshotWriter *out, uint32_t dir, unsigned depth) {
    for (uint32_t at = node_at(fs, dir)->first; at; at = entry_at(fs, at)->next) {
        const Entry *entry = entry_at(fs, at);
        snapshot_put_u64(out, node_at(fs, dir)->ino);
        snapshot_put_u64(out, node_at(fs, entry->node)->ino);
        snapshot_put_string(out, entry->name);
        if (is_directory(node_at(fs, entry->node)) && depth < KERNEL_PATH_MAX) put_names(fs, out, entry->node, depth + 1);
    }
}

int kernel_tmpfs_snapshot_save(KernelTmpFs *fs, SnapshotWriter *out) {
    lock(fs);
    uint32_t root = root_of(fs);
    snapshot_put_string(out, mount_of(fs)->name);
    unsigned char *seen = calloc(KERNEL_TMPFS_NODES, 1);
    int error = seen ? put_node(fs, out, root) : -LINUX_ENOMEM;
    if (!error) error = put_tree(fs, out, root, 0, seen);
    free(seen);
    // Files no name leads to, which a process still holds open.
    for (uint32_t index = 1; !error && index <= fs->store->used_nodes; ++index) {
        const Node *node = node_at(fs, index);
        if (node->mount != fs->mount + 1 || node->links || index == root || !is_type(node, MODE_REGULAR)) continue;
        error = put_node(fs, out, index);
    }
    snapshot_put_u64(out, 0);
    if (!error) put_names(fs, out, root, 0);
    snapshot_put_u64(out, 0);
    unlock(fs);
    return error;
}

void kernel_tmpfs_snapshot_name(SnapshotReader *in, char *name, size_t capacity) {
    snapshot_get_string(in, name, capacity);
}

// The node of this mount whose inode number is `ino`, or 0.
static uint32_t node_of_ino(const KernelTmpFs *fs, uint64_t ino) {
    for (uint32_t index = 1; index <= fs->store->used_nodes; ++index) {
        const Node *node = node_at(fs, index);
        if (node->mount == fs->mount + 1 && node->ino == ino) return index;
    }
    return 0;
}

// The bytes of the file's next `length` the snapshot holds, or NULL (in->error set) where it holds
// fewer: a damaged snapshot fails here, before anything is written for it.
static const void *restore_bytes(SnapshotReader *in, uint64_t length) {
    if (length > SIZE_MAX) in->error = -LINUX_EINVAL;
    return in->error ? NULL : snapshot_get_view(in, (size_t)length);
}

// A file's size and the runs of its bytes the snapshot holds (put_node): the rest is a hole. The
// work and the memory are what the runs hold, whatever the size says: the size alone does not grow
// the object (resize), and each run makes it hold only up to the run's end (hold_view).
static int restore_contents(KernelTmpFs *fs, uint32_t index, uint64_t size, SnapshotReader *in) {
    Node *node = node_at(fs, index);
    // A link's target is a path, as symlink() takes it.
    if (is_type(node, MODE_LINK) && size >= KERNEL_PATH_MAX) return -LINUX_EINVAL;
    int error = size ? resize(fs, index, size) : 0;
    unsigned char *view = NULL;
    if (error) return error;
    if (is_type(node, MODE_LINK)) {
        const void *target = restore_bytes(in, size);
        if (target && size && !(error = hold_view(fs, index, 0, size, &view))) memcpy(view, target, (size_t)size);
        return error ? error : in->error;
    }
    for (;;) {
        uint64_t at = snapshot_get_u64(in), length = snapshot_get_u64(in);
        if (in->error) return in->error;
        if (!length) return 0;
        if (at > size || length > size - at) return -LINUX_EINVAL;
        const void *bytes = restore_bytes(in, length);
        if (!bytes) return in->error;
        if ((error = hold_view(fs, index, at, at + length, &view))) return error;
        memcpy(view + at, bytes, (size_t)length);
    }
}

static int restore_xattrs(KernelTmpFs *fs, SnapshotReader *in, uint32_t index) {
    KernelTmpStore *store = fs->store;
    uint32_t count = snapshot_get_u32(in);
    if (!count || count > KERNEL_TMPFS_XATTRS) return -LINUX_EINVAL;
    for (uint32_t n = 0; n < count; ++n) {
        char name[KXATTR_NAME_MAX + 1];
        snapshot_get_string(in, name, sizeof(name));
        uint32_t size = snapshot_get_u32(in);
        if (in->error) return in->error;
        if (!name[0] || size > KXATTR_VALUE_MAX) return -LINUX_EINVAL;
        if (size > KERNEL_TMPFS_XATTR_BYTES - store->xattr_bytes) return -LINUX_ENOSPC;
        KernelTmpXattr *slot = NULL;
        for (unsigned i = 0; i < KERNEL_TMPFS_XATTRS; ++i) {
            KernelTmpXattr *attr = &store->xattrs[i];
            if (attr->node == index && !strcmp(attr->name, name)) return -LINUX_EINVAL;
            if (!attr->node && !slot) slot = attr;
        }
        if (!slot) return -LINUX_ENOSPC;
        snapshot_get_bytes(in, store->xattr_values + store->xattr_bytes, size);
        if (in->error) return in->error;
        *slot = (KernelTmpXattr){.node = index, .offset = size ? store->xattr_bytes : 0, .size = size};
        strcpy(slot->name, name);
        store->xattr_bytes += size;
        ++node_at(fs, index)->xattrs;
    }
    return 0;
}

static int restore_locked(KernelTmpFs *fs, SnapshotReader *in) {
    uint32_t root = root_of(fs);
    if (node_at(fs, root)->first) return -LINUX_EEXIST; // only into an empty tmpfs
    int error = 0;
    for (int first = 1; !error; first = 0) {
        uint64_t ino = snapshot_get_u64(in);
        if (in->error) return in->error;
        if (!ino) break;
        uint32_t mode = snapshot_get_u32(in), uid = snapshot_get_u32(in), gid = snapshot_get_u32(in);
        int memfd = (mode & SNAPSHOT_MEMFD) != 0;
        int xattrs = (mode & SNAPSHOT_XATTRS) != 0;
        mode &= ~(SNAPSHOT_MEMFD | SNAPSHOT_XATTRS);
        KernelTimespec atime = get_time(in), mtime = get_time(in), ctime = get_time(in);
        uint64_t size = snapshot_get_u64(in);
        uint32_t seals = 0;
        char label[MEMFD_NAME_CAPACITY];
        if (memfd) {
            if (first || (mode & MODE_TYPE) != MODE_REGULAR) return -LINUX_EINVAL;
            seals = snapshot_get_u32(in);
            snapshot_get_string(in, label, sizeof(label));
            if (seals & ~ALL_SEALS) return -LINUX_EINVAL;
        }
        if (in->error) return in->error;
        uint32_t existing = !first ? node_of_ino(fs, ino) : 0;
        int reuse_existing = 0;
        if (existing) {
            const Node *en = node_at(fs, existing);
            if (existing == root || en->links || !is_type(en, MODE_REGULAR) ||
                !is_type(&(Node){.mode = mode}, MODE_REGULAR))
                return -LINUX_EINVAL;
            reuse_existing = 1;
        }
        uint32_t index = first ? root : reuse_existing ? existing : node_new(fs, fs->mount + 1, mode, 0, NULL);
        if (!index) return -LINUX_ENOSPC;
        Node *node = node_at(fs, index);
        if (first && !is_directory(&(Node){.mode = mode})) return -LINUX_EINVAL;
        node->mode = mode;
        node->uid = uid;
        node->gid = gid;
        node->ino = ino;
        if (ino > fs->store->next_ino) fs->store->next_ino = ino;
        if (is_device(node)) {
            node->rdev_major = (uint32_t)(size >> 32);
            node->rdev_minor = (uint32_t)size;
        }
        if (xattrs) error = restore_xattrs(fs, in, index);
        if (!error && (is_type(node, MODE_REGULAR) || is_type(node, MODE_LINK)))
            error = restore_contents(fs, index, size, in);
        if (error) {
            if (!first && !reuse_existing) node_unref(fs, index);
            break;
        }
        node->atime = atime;
        node->mtime = mtime;
        node->ctime = ctime;
        if (memfd && !reuse_existing) {
            node->entry = entry_new(fs, root, label);
            if (!node->entry) {
                node_unref(fs, index);
                return -LINUX_ENOSPC;
            }
            node->memfd = 1;
            node->seals = seals;
        }
        // Its reference stays until the restore is over (kernel_tmpfs_snapshot_finish).
        if (!first && !reuse_existing) {
            uint32_t *grown = realloc(fs->restored, (fs->restored_count + 1) * sizeof(*grown));
            if (!grown) {
                node_unref(fs, index);
                return -LINUX_ENOMEM;
            }
            fs->restored = grown;
            fs->restored[fs->restored_count++] = index;
        }
    }
    while (!error) {
        uint64_t dir_ino = snapshot_get_u64(in);
        if (in->error) return in->error;
        if (!dir_ino) break;
        uint64_t ino = snapshot_get_u64(in);
        char name[KERNEL_NAME_MAX + 1];
        snapshot_get_string(in, name, sizeof(name));
        if (in->error) return in->error;
        uint32_t dir = dir_ino == node_at(fs, root)->ino ? root : node_of_ino(fs, dir_ino), index = node_of_ino(fs, ino);
        if (!dir || !index || index == root || !is_directory(node_at(fs, dir)) || find(fs, dir, name) ||
            node_at(fs, index)->memfd || (is_directory(node_at(fs, index)) && node_at(fs, index)->links))
            return -LINUX_EINVAL;
        KernelTimespec times[3] = {node_at(fs, dir)->atime, node_at(fs, dir)->mtime, node_at(fs, dir)->ctime};
        KernelTimespec ctime = node_at(fs, index)->ctime;
        if (!link_node(fs, dir, name, index)) return -LINUX_ENOSPC;
        // Linking changes times the snapshot holds as they were.
        node_at(fs, dir)->atime = times[0], node_at(fs, dir)->mtime = times[1], node_at(fs, dir)->ctime = times[2];
        node_at(fs, index)->ctime = ctime;
    }
    return error;
}

int kernel_tmpfs_snapshot_restore(KernelTmpFs *fs, SnapshotReader *in) {
    lock(fs);
    int error = restore_locked(fs, in);
    unlock(fs);
    return error;
}

void kernel_tmpfs_snapshot_finish(KernelTmpFs *fs) {
    lock(fs);
    for (uint32_t index = 0; index < fs->restored_count; ++index) node_unref(fs, fs->restored[index]);
    unlock(fs);
    free(fs->restored);
    fs->restored = NULL;
    fs->restored_count = 0;
}

int kernel_tmpfs_file_identity(const GuestFdResource *resource, char *mount, size_t capacity, uint64_t *ino,
                               int64_t *offset, unsigned *open_flags) {
    if (resource->kind != GUEST_FILE_KERNEL || resource->ops != &file_ops) return -LINUX_ENOENT;
    TmpFile *file = resource->metadata;
    KernelTmpFs *fs = file->fs;
    lock(fs);
    snprintf(mount, capacity, "%s", mount_of(fs)->name);
    *ino = node_at(fs, file->node)->ino;
    const KernelTmpFileState *state = file_state(file);
    *offset = state->offset;
    *open_flags = state->flags;
    unlock(fs);
    return 0;
}

int kernel_tmpfs_open_node(KernelTmpFs *fs, uint64_t ino, unsigned open_flags, int64_t offset, GuestFdResource *out) {
    lock(fs);
    uint32_t index = ino == node_at(fs, root_of(fs))->ino ? root_of(fs) : node_of_ino(fs, ino);
    int error = index ? 0 : -LINUX_ENOENT;
    uint32_t entry = 0;
    if (!error && index != root_of(fs) && !node_at(fs, index)->memfd) {
        // The name it is open by: one it has, else a name of no directory's, as Linux's "#inode".
        for (uint32_t at = 1; !entry && at <= fs->store->used_entries; ++at)
            if (entry_at(fs, at)->dir && entry_at(fs, at)->linked && entry_at(fs, at)->node == index) entry = at;
        if (entry) {
            ++entry_at(fs, entry)->refcount;
        } else {
            char name[32];
            snprintf(name, sizeof(name), "#%llu", (unsigned long long)ino);
            if (!(entry = entry_new(fs, root_of(fs), name))) error = -LINUX_ENOSPC;
        }
    }
    KernelOpened opened;
    if (!error) error = file_new(fs, index, entry, open_flags, &opened);
    if (entry) entry_unref(fs, entry);
    if (!error) {
        TmpFile *file = opened.resource.metadata;
        file->access_flags = open_flags & (KOPEN_ACCMODE | KOPEN_DIRECTORY | KOPEN_PATH);
        file->state = (KernelTmpFileState){.offset = offset, .flags = open_flags};
        *out = opened.resource;
    }
    unlock(fs);
    return error;
}

int kernel_tmpfs_share_file(const GuestFdResource *resource, char *mount, size_t capacity, KernelObjectId *id) {
    if (resource->ops != &file_ops) return 0;
    TmpFile *file = resource->metadata;
    KernelTmpFs *fs = file->fs;
    lock(fs);
    int result = 0;
    if (can_share_file(file)) {
        result = promote_file(file);
        if (!result) {
            if (mount) snprintf(mount, capacity, "%s", mount_of(fs)->name);
            *id = file->description;
            result = 1;
        }
    }
    unlock(fs);
    return result;
}

// The caller holds the store lock and has checked the description's generation and mount.
static int adopt_description_locked(KernelTmpFs *fs, const KernelTmpDescription *description, GuestFdResource *out) {
    if (!has_shareable_file_state(node_at(fs, description->node)) ||
        !kernel_object_held(fs->instance->objects, description->id, fs->table->self))
        return -LINUX_ESTALE;
    TmpFile *file = file_wrap(fs, description->node, description->entry, description->state.flags);
    if (!file) return -LINUX_ENOMEM;
    file->description = description->id;
    file->description_slot = (uint32_t)(description - fs->store->descriptions) + 1u;
    *out = file_resource(file);
    return 0;
}

int kernel_tmpfs_adopt_file(KernelTmpFs *fs, KernelObjectId id, GuestFdResource *out) {
    if (!fs->table || !fs->instance->objects || !id.index || id.index >= KERNEL_OBJECTS) return -LINUX_EINVAL;
    lock(fs);
    uint32_t slot = tmp_description_slot(fs, id);
    const KernelTmpDescription *description = slot ? &fs->store->descriptions[slot - 1u] : NULL;
    int error = -LINUX_ESTALE;
    if (description && node_at(fs, description->node)->mount == fs->mount + 1)
        error = adopt_description_locked(fs, description, out);
    unlock(fs);
    return error;
}

int kernel_tmpfs_adopt_description(Instance *instance, KernelObjectId id, const char *mount, GuestFdResource *out) {
    if (!instance || !instance->tmpfs_rights_views || !id.index || id.index >= KERNEL_OBJECTS) return -LINUX_EINVAL;
    KernelTmpFs store_view = {.store = instance->tmpfs, .table = instance->processes, .instance = instance};
    lock(&store_view);
    uint32_t slot = tmp_description_slot(&store_view, id);
    const KernelTmpDescription *description = slot ? &store_view.store->descriptions[slot - 1u] : NULL;
    int error = -LINUX_ESTALE;
    if (description) {
        unsigned index = node_at(&store_view, description->node)->mount - 1;
        if (!mount || !strcmp(store_view.store->mounts[index].name, mount)) {
            // The receiving process need not have the original mount in its namespace.
            KernelTmpFs *fs = &instance->tmpfs_rights_views[index];
            if (!fs->store) {
                *fs = store_view;
                fs->mount = index;
            }
            error = adopt_description_locked(fs, description, out);
        }
    }
    unlock(&store_view);
    return error;
}

// Under the process's adopt lock (core/fd/fd_table.h).
static int install_right_adopting(Instance *instance, GuestFdTable *files, KernelObjectId id, unsigned fd_flags) {
    // The receiver's receipt keeps this generation live. Use one local wrapper and one process hold.
    GuestFileDescription *wrapper = guest_description_find(instance->description_files, id.index);
    if (wrapper) return guest_fd_add_file(files, wrapper, fd_flags);

    KernelObjects *objects = instance->objects;
    int error = kernel_object_hold(objects, id, objects->processes->self, 0);
    if (error) return error;
    GuestFdResource resource;
    error = kernel_tmpfs_adopt_description(instance, id, NULL, &resource);
    if (error) {
        kernel_object_put(objects, id);
        return error;
    }
    return guest_fd_add(files, resource, fd_flags);
}

int kernel_tmpfs_install_right(Instance *instance, GuestFdTable *files, KernelObjectId id, unsigned fd_flags) {
    if (!instance || !instance->description_files || !id.index || id.index >= KERNEL_OBJECTS) return -LINUX_EINVAL;
    guest_description_adopt_lock(instance->description_files);
    int fd = install_right_adopting(instance, files, id, fd_flags);
    guest_description_adopt_unlock(instance->description_files);
    return fd;
}

const char *kernel_tmpfs_name(const KernelTmpFs *fs) { return mount_of(fs)->name; }

void kernel_tmpfs_supply(KernelTmpFs *fs) {
    lock(fs);
    mount_of(fs)->supplied = 1;
    unlock(fs);
}

int kernel_tmpfs_supplied(const KernelTmpFs *fs) { return fs->store && mount_of(fs)->supplied; }

int kernel_tmpfs_identity_ino(const KernelTmpFs *fs, uint64_t identity, uint64_t *ino) {
    if (!fs->store || identity >> IDENTITY_SHIFT != mount_of(fs)->device) return -LINUX_ENOENT;
    *ino = identity & ((UINT64_C(1) << IDENTITY_SHIFT) - 1);
    return 0;
}

void kernel_tmpfs_note_mapping(KernelTmpFs *fs, uint64_t ino, KernelObjectId mapping) {
    if (!kernel_object_valid(mapping)) return;
    lock(fs);
    uint32_t index = node_of_ino(fs, ino);
    if (index && node_at(fs, index)->memfd) node_at(fs, index)->mapping = mapping;
    unlock(fs);
}

int kernel_tmpfs_node_object(KernelTmpFs *fs, uint64_t ino, uint64_t end, int64_t *handle, uint64_t *capacity,
                             uint64_t *identity) {
    lock(fs);
    uint32_t index = node_of_ino(fs, ino);
    int error = index ? memory_object_locked(fs, index, end, 1, handle, capacity, identity) : -LINUX_ENOENT;
    unlock(fs);
    return error;
}

int kernel_tmpfs_node_read(KernelTmpFs *fs, uint64_t ino, uint64_t offset, void *dst, size_t size) {
    memset(dst, 0, size);
    lock(fs);
    uint32_t index = node_of_ino(fs, ino);
    if (!index) {
        unlock(fs);
        return -LINUX_ENOENT;
    }
    uint64_t file_size = node_at(fs, index)->size;
    int error = 0;
    if (offset < file_size && size) {
        uint64_t avail = file_size - offset;
        size_t take = avail < size ? (size_t)avail : size;
        unsigned char *src = NULL;
        error = hold_view(fs, index, offset, offset + take, &src);
        if (!error) memcpy(dst, src + offset, take);
    }
    unlock(fs);
    return error;
}

int kernel_tmpfs_counter_add(KernelTmpFs *fs, const char *name) {
    lock(fs);
    int error = 0;
    if (!find(fs, root_of(fs), name)) {
        uint32_t index = node_new(fs, fs->mount + 1, MODE_REGULAR | 0444, 0, NULL);
        // Whole before it has its name: who finds it can map and read it.
        error = index ? resize(fs, index, sizeof(uint32_t)) : -LINUX_ENOSPC;
        if (index) node_at(fs, index)->uid = node_at(fs, index)->gid = 0; // the kernel's, whoever looks
        if (!error && !link_node(fs, root_of(fs), name, index)) error = -LINUX_ENOSPC;
        if (index) node_unref(fs, index); // the directory's entry holds it
    }
    unlock(fs);
    return error;
}

int kernel_tmpfs_counter_advance(KernelTmpFs *fs, const char *name) {
    lock(fs);
    uint32_t entry = find(fs, root_of(fs), name), index = entry ? entry_at(fs, entry)->node : 0;
    unsigned char *view = NULL;
    int error = 0;
    if (index && is_type(node_at(fs, index), MODE_REGULAR) && node_at(fs, index)->size >= sizeof(uint32_t) &&
        !(error = hold_view(fs, index, 0, sizeof(uint32_t), &view))) {
        fetch(fs, index, 0, sizeof(uint32_t));
        // One store: a guest thread reads it from its mapping without a lock.
        __atomic_fetch_add((uint32_t *)(void *)view, 1, __ATOMIC_RELEASE);
        publish(fs, index, 0, sizeof(uint32_t));
        changed(node_at(fs, index));
    }
    unlock(fs);
    return error;
}
