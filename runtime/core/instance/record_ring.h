#ifndef VMIA_CORE_RECORD_RING_H
#define VMIA_CORE_RECORD_RING_H
#include "core/instance/record.h"

// A slow or dead writer can lose one slot, never block another worker.
// Refuse a late reservation when the shard has already wrapped past it.
static inline int record_publish(RecordSlot *slot, uint64_t sequence, const RecordEvent *event) {
    uint64_t before = __atomic_load_n(&slot->version, __ATOMIC_RELAXED);
    if ((before & 1) || before >= sequence * 2 ||
        !__atomic_compare_exchange_n(&slot->version, &before, sequence * 2 - 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 0;
    slot->event = *event;
    __atomic_store_n(&slot->version, sequence * 2, __ATOMIC_RELEASE);
    return 1;
}

static inline void record_emit(TaskRecording *r, const RecordEvent *event) {
    RecordShard *s = &r->log->shards[event->identity % RECORD_SHARDS];
    uint64_t n = __atomic_add_fetch(&s->next, 1, __ATOMIC_RELAXED);
    if (!record_publish(&s->slots[(n - 1) % RECORD_CAPACITY], n, event))
        __atomic_fetch_add(&s->lost, 1, __ATOMIC_RELAXED);
}

static inline void record_update(TaskRecording *r, int history) {
    if (r->state) {
        uint64_t n = __atomic_load_n(&r->state->version, __ATOMIC_RELAXED) / 2 + 1;
        if (!record_publish(r->state, n, &r->current))
            __atomic_fetch_add(&r->log->dropped_states, 1, __ATOMIC_RELAXED);
    }
    if (history) record_emit(r, &r->current);
}

static inline void record_claim_state(TaskRecording *r) {
    KernelRecording *log = r->log;
    uint64_t identity = r->current.identity;
    for (unsigned i = 0; i < RECORD_TASKS; ++i) {
        RecordSlot *slot = &log->states[(identity + i) % RECORD_TASKS];
        uint64_t empty = 0;
        if (__atomic_compare_exchange_n(&slot->owner, &empty, identity, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            r->state = slot;
            break;
        }
    }
    if (!r->state) __atomic_fetch_add(&log->dropped_states, 1, __ATOMIC_RELAXED);
}

#endif
