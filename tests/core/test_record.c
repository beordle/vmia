// A syscall can span several scheduler slices. History may wrap or lose a
// reservation without losing its current wait, corrupting a newer event or
// forcing a worker to wait for a stalled writer.
#include "check.h"
#include "core/instance/instance.h"
#include "core/instance/record_ring.h"
#include "core/task/task.h"

static KernelRecording log_area;
static Instance instance = {.record = &log_area};
static KernelProcess process = {.pid = 9, .instance = &instance};
static KernelTask task = {.tid = 9, .process = &process};

static void on_signal(void *ctx, uint32_t events) {
    (void)ctx;
    (void)events;
}

int main(void) {
    log_area.full = 1;
    log_area.filter_tid = 8;
    record_bind(&task, 11);
    CHECK(!task.record.log);
    log_area.filter_tid = 9;
    record_bind(&task, 11);
    RecordSlot *state = task.record.state;
    CHECK(state && state->owner == 11);
    if (!state) return 1;
    record_enter(&task, REC_LINUX_ARM, 29, 123);
    record_ipc(&task, REC_BINDER_WAIT, 3, 42, 77, 12, 0, 5, 0, 0);
    uint64_t entered = state->event.entered;
    RecordShard *s = &log_area.shards[11];
    uint64_t head = s->next;
    record_limit(&task, POOL_MOUNT_NAMESPACES, 128, 128, 1, -28);
    CHECK_EQ(s->next, head + 1);
    const RecordEvent *limit = &s->slots[head % RECORD_CAPACITY].event;
    CHECK_EQ(limit->kind, REC_LIMIT);
    CHECK_EQ(limit->code, POOL_MOUNT_NAMESPACES);
    CHECK_EQ(limit->limit.used, 128);
    CHECK_EQ(limit->limit.capacity, 128);
    CHECK_EQ(limit->limit.requested, 1);
    CHECK_EQ(limit->result, -28);
    CHECK_EQ(state->event.kind, REC_BINDER_WAIT);
    CHECK_EQ(task.record.current.transaction, 42);
    for (unsigned i = 0; i < 3; ++i) {
        record_return(&task, KERNEL_PARK, 0);
        record_step(&task, REC_BLOCK, 0);
        record_step(&task, REC_PARK, -1);
        CHECK_EQ(state->event.wait, i + 1);
        CHECK_EQ(state->event.transaction, 42);
        CHECK_EQ(state->event.parent, 77);
        uint64_t parked = state->event.time;
        record_step(&task, REC_READY, REC_WORD);
        const RecordEvent *ready = &s->slots[(s->next - 1) % RECORD_CAPACITY].event;
        CHECK_EQ(ready->kind, REC_READY);
        CHECK_EQ(ready->since, parked);
        CHECK_EQ(state->event.since, ready->time);
        record_step(&task, REC_RUN, i);
        CHECK_EQ(task.record.queue_ns, state->event.time - ready->time);
        record_step(&task, REC_UNBLOCK, 0);
        record_enter(&task, REC_LINUX_ARM, 29, 123);
        CHECK_EQ(state->event.kind, REC_RETRY);
        CHECK_EQ(state->event.entered, entered);
        CHECK_EQ(state->event.call, 1);
    }
    // Duplicate notifications retain the first publisher. Never leak
    // another session's identity or overwrite a live Binder dependency.
    KernelThreadBlocker *blocker = &task.park.blocker;
    kernel_blocker_init_callback(blocker, on_signal, NULL);
    record_producer = (RecordProducer){.session = log_area.session, .identity = 123, .pid = 4, .tid = 5};
    kernel_blocker_signal(blocker, 1);
    record_producer.identity = 456;
    kernel_blocker_signal(blocker, 2);
    head = s->next;
    record_step(&task, REC_READY, REC_IO);
    CHECK_EQ(s->next, head + 2);
    const RecordEvent *source = &s->slots[head % RECORD_CAPACITY].event;
    CHECK_EQ(source->kind, REC_WAKE_SOURCE);
    CHECK_EQ(source->object, 123);
    CHECK_EQ(source->peer_tid, 5);
    CHECK_EQ(state->event.transaction, 42);
    kernel_blocker_reset(blocker);
    ++record_producer.session;
    kernel_blocker_signal(blocker, 1);
    head = s->next;
    record_step(&task, REC_READY, REC_IO);
    CHECK_EQ(s->next, head + 1);
    record_producer = (RecordProducer){0};
    kernel_blocker_destroy(blocker);
    log_area.full = 0;
    head = s->next;
    record_mapping(&task, 65536, 41, 1, 0);
    record_mapping(&task, 16384, 29, 0, 1);
    CHECK_EQ(s->next, head);
    record_slice(&task, 1, REC_SLICE_PARK, 0);
    const RecordEvent *map = &s->slots[head % RECORD_CAPACITY].event;
    CHECK_EQ(map->kind, REC_MAPPING);
    CHECK_EQ(map->mapping.calls, 2);
    CHECK_EQ(map->mapping.bytes, 16384);
    CHECK_EQ(map->mapping.elapsed_ns, 70);
    CHECK_EQ(map->flags, 1);
    CHECK_EQ(map->code, 0);
    CHECK_EQ(state->event.transaction, 42);
    log_area.full = 1;
    for (unsigned i = 0; i < RECORD_CAPACITY; ++i) record_emit(&task.record, &state->event);
    CHECK(s->next > RECORD_CAPACITY);
    CHECK_EQ(state->event.transaction, 42);
    CHECK(!record_publish(&s->slots[0], 1, &state->event));
    RecordSlot *busy = &s->slots[s->next % RECORD_CAPACITY];
    busy->version |= 1;
    record_emit(&task.record, &state->event);
    CHECK_EQ(s->lost, 1);
    record_return(&task, 0, 0);
    CHECK_EQ(state->event.call, 0);
    record_end(&task);
    CHECK_EQ(state->owner, 0);
    record_bind(&task, 11 + RECORD_TASKS);
    CHECK(task.record.state == state);
    CHECK_EQ(state->event.identity, 11 + RECORD_TASKS);
    CHECK_EQ(state->event.transaction, 0);
    record_enter(&task, REC_LINUX_ARM, 98, 456);
    record_return(&task, 0, 1);
    CHECK_EQ(state->owner, 0);
    return check_result();
}
