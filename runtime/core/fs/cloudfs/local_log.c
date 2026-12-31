// The write log of one machine (local_log.h).

#include "core/fs/cloudfs/local_log.h"
#include "core/linux_errno.h"

#define LOG_MAGIC UINT64_C(0x31474f4c44434d56) // "VMCDLOG1"

enum { LOOK_BACK = 8 }; // how many records a change may join: a database's file and its log's take turns

static CloudfsLogSlot *slot_of(CloudfsLocalLog *log, uint64_t position) { return &log->ring[position % log->slots]; }

// Whether a record since the last cut already says it, or now does: a file that grows by small writes,
// or a page written again and again, is one record.
static int joined(CloudfsLocalLog *log, const CloudfsChange *change, uint64_t head) {
    uint64_t oldest = atomic_load_explicit(&log->cut, memory_order_relaxed);
    if (change->kind == CLOUDFS_CHANGE_NAMES) return atomic_load_explicit(&log->names_at, memory_order_relaxed) > oldest;
    if (change->kind != CLOUDFS_CHANGE_DATA) return 0;
    uint64_t end = change->offset + change->length;
    for (uint64_t position = head, looks = LOOK_BACK; position > oldest && looks; --position, --looks) {
        CloudfsLogSlot *slot = slot_of(log, position);
        if (slot->position != position || slot->kind == CLOUDFS_CHANGE_GONE) return 0;
        if (slot->kind != CLOUDFS_CHANGE_DATA || slot->file != change->file) continue;
        uint64_t slot_end = slot->offset + slot->length;
        if (change->offset < slot->offset || change->offset > slot_end) continue;
        if (end > slot_end) slot->length = end - slot->offset; // one store: whole, whenever this process ends
        return 1;
    }
    return 0;
}

static int append(void *context, const CloudfsChange *change, const void *data) {
    (void)data;
    CloudfsLocalLog *log = context;
    uint64_t head = atomic_load_explicit(&log->head, memory_order_relaxed);
    if (joined(log, change, head)) return 0;
    uint64_t position = head + 1;
    if (position - atomic_load_explicit(&log->tail, memory_order_acquire) > log->slots) {
        atomic_store_explicit(&log->lost, position, memory_order_relaxed);
    } else {
        *slot_of(log, position) =
            (CloudfsLogSlot){position, change->file, change->offset, change->length, change->kind, 0};
        if (change->kind == CLOUDFS_CHANGE_NAMES) atomic_store_explicit(&log->names_at, position, memory_order_relaxed);
    }
    // Last: a process that ends before this appended nothing.
    atomic_store_explicit(&log->head, position, memory_order_release);
    return 0;
}

static int wait(void *context, uint64_t position) {
    (void)context;
    (void)position; // the page cache has it
    return 0;
}

static int cut(void *context, uint64_t *position) {
    CloudfsLocalLog *log = context;
    *position = atomic_load_explicit(&log->head, memory_order_acquire);
    atomic_store_explicit(&log->cut, *position, memory_order_relaxed);
    return 0;
}

static int replay(void *context, uint64_t after, int (*each)(void *, const CloudfsChange *), void *argument) {
    CloudfsLocalLog *log = context;
    uint64_t tail = atomic_load_explicit(&log->tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&log->head, memory_order_acquire);
    if (after < tail) after = tail;
    int error = 0;
    if (atomic_load_explicit(&log->lost, memory_order_relaxed) > after)
        error = each(argument, &(CloudfsChange){.kind = CLOUDFS_CHANGE_ANY});
    for (uint64_t position = after + 1; !error && position <= head; ++position) {
        const CloudfsLogSlot *slot = slot_of(log, position);
        if (slot->position != position) continue; // one that was lost
        error = each(argument, &(CloudfsChange){slot->kind, slot->file, slot->offset, slot->length});
    }
    return error;
}

static int truncate(void *context, uint64_t position) {
    CloudfsLocalLog *log = context;
    if (position > atomic_load_explicit(&log->tail, memory_order_relaxed))
        atomic_store_explicit(&log->tail, position, memory_order_release);
    return 0;
}

int cloudfs_local_log_init(CloudfsLog *log, void *memory) {
    CloudfsLocalLog *local = memory;
    if (!local->magic) {
        local->slots = CLOUDFS_LOG_SLOTS;
        local->magic = LOG_MAGIC;
    }
    if (local->magic != LOG_MAGIC || local->slots != CLOUDFS_LOG_SLOTS) return -LINUX_EIO;
    *log = (CloudfsLog){local, CLOUDFS_SURVIVES_PROCESS, append, wait, cut, replay, truncate};
    return 0;
}
