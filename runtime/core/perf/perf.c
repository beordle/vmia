// Linux's perf events (core/perf/perf.h; refactor/perf-events.md).

#include "core/perf/perf.h"
#include "abi/guest_abi.h"
#include "core/errno_map.h"
#include "core/fd/fd_events.h"
#include "core/fd/fd_table.h"
#include "core/fs/kernfs.h"
#include "core/guest.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

enum {
    // syscalls:sys_enter_NAME is tracepoint FIRST_SYSCALL_TRACE + its number (core/fs/sysfs.c).
    FIRST_SYSCALL_TRACE = 400,
    // A task's counters take their share of its host thread's time at least this often while it
    // makes system calls, besides each time it blocks, execs or ends.
    FOLD_INTERVAL_NS = 4 * 1000 * 1000,
    // A reader without wake-ups (KernelPerf.wake) looks again this often.
    POLL_INTERVAL_NS = 5 * 1000 * 1000,
    CAP_PERFMON = 38,
    LONGEST_FILTER = 64 * 1024,
    RECORD_WORDS = 48,
};

#define KIND(kind) (1u << (kind))
#define FOLD_KINDS                                                                                                   \
    (KIND(KERNEL_PERF_TASK_TIME) | KIND(KERNEL_PERF_FAULTS) | KIND(KERNEL_PERF_FAULTS_MIN) |                       \
     KIND(KERNEL_PERF_FAULTS_MAJ))
#define FAULT_KINDS (KIND(KERNEL_PERF_FAULTS) | KIND(KERNEL_PERF_FAULTS_MIN) | KIND(KERNEL_PERF_FAULTS_MAJ))
// Where a ring's identity lives in the space of memory object identities (KernelFileOps.memory_object):
// above every tmpfs device's (core/fs/tmpfs.h).
#define RING_IDENTITY(serial) ((UINT64_C(0xffff) << 48) | ((serial) & ((UINT64_C(1) << 48) - 1)))

static KernelPerfGate idle_gate;
KernelPerfLocal kernel_perf_local = {.gate = &idle_gate};

// ---- The records --------------------------------------------------------------------------------

static void lock(KernelPerf *perf) {
    if (perf->host && perf->host->lock) perf->host->lock(perf->context, &perf->shared->lock);
    else kernel_ptable_lock_word(perf->processes, &perf->shared->lock);
}

static void unlock(KernelPerf *perf) {
    if (perf->host && perf->host->unlock) perf->host->unlock(perf->context, &perf->shared->lock);
    else kernel_ptable_unlock_word(&perf->shared->lock);
}

static int32_t self_pid(KernelPerf *perf) {
    if (perf->processes) return perf->processes->self;
    return perf->host && perf->host->self ? perf->host->self(perf->context) : 0;
}

// The event at `index` if it is still `id`.
static KernelPerfEvent *live(KernelPerf *perf, unsigned index, uint64_t id) {
    if (index >= KERNEL_PERF_EVENTS || !id) return NULL;
    KernelPerfEvent *event = &perf->shared->events[index];
    return atomic_load_explicit(&event->id, memory_order_acquire) == id ? event : NULL;
}

// Whether an event of `kind` on `cpu` counts tasks (KernelPerfGate.tasks), and their blocking and
// faults (.software). An event on a CPU other than 0 counts nothing: tasks run on CPU 0.
static int on_tasks(unsigned kind, int32_t cpu) {
    return cpu <= 0 && kind >= KERNEL_PERF_SYS_ENTER && kind <= KERNEL_PERF_SWITCHES;
}

static int software(unsigned kind, int32_t cpu) {
    return cpu <= 0 && kind >= KERNEL_PERF_TASK_TIME && kind <= KERNEL_PERF_SWITCHES;
}

static void gate_add(KernelPerf *perf, const KernelPerfEvent *event, int32_t delta) {
    atomic_fetch_add(&perf->gate->live, (uint32_t)delta);
    if (on_tasks(event->kind, event->cpu)) atomic_fetch_add(&perf->gate->tasks, (uint32_t)delta);
    if (software(event->kind, event->cpu)) atomic_fetch_add(&perf->gate->software, (uint32_t)delta);
}

static uint64_t enabled_time(const KernelPerfEvent *event, int64_t now) {
    uint64_t total = atomic_load(&event->enabled_ns);
    int64_t since = atomic_load(&event->enabled_since);
    return since && now > since ? total + (uint64_t)(now - since) : total;
}

// Under the lock.
static void set_enabled(KernelPerfEvent *event, int enabled) {
    int64_t now = kernel_clock_monotonic_ns();
    if (enabled) {
        atomic_store(&event->exec_pending, 0);
        if (!atomic_exchange(&event->enabled, 1)) atomic_store(&event->enabled_since, now > 0 ? now : 1);
    } else if (atomic_exchange(&event->enabled, 0)) {
        int64_t since = atomic_exchange(&event->enabled_since, 0);
        if (since && now > since) atomic_fetch_add(&event->enabled_ns, (uint64_t)(now - since));
    }
}

// What a counter reads: its count, or for the time of a CPU, the time enabled since its last reset
// (whose mark `count` keeps).
static uint64_t event_value(const KernelPerfEvent *event, int64_t now) {
    uint64_t count = atomic_load(&event->count);
    if (event->kind == KERNEL_PERF_WALL_TIME) return enabled_time(event, now) - count;
    return event->kind == KERNEL_PERF_ZERO ? 0 : count;
}

static int holder_index(const KernelPerfEvent *event, int32_t pid) {
    for (uint32_t i = 0; i < event->holder_count; ++i)
        if (event->holders[i] == pid) return (int)i;
    return -1;
}

static int holder_add(KernelPerfEvent *event, int32_t pid) {
    if (holder_index(event, pid) >= 0) return 0;
    if (event->holder_count >= KERNEL_PERF_HOLDERS) return -LINUX_EMFILE;
    event->holders[event->holder_count++] = pid;
    return 0;
}

static void holder_remove(KernelPerfEvent *event, int32_t pid) {
    int index = holder_index(event, pid);
    if (index >= 0) event->holders[index] = event->holders[--event->holder_count];
}

// A free record, made the caller's (under the lock): its fields are the caller's to fill in
// before it publishes the id (publish). NULL when the table is full.
static KernelPerfEvent *event_alloc(KernelPerf *perf, unsigned *index) {
    KernelPerfShared *shared = perf->shared;
    // Next fit: a record that was just freed is the last to be used again, so that a producer
    // that looked at it just before is long done with it.
    for (unsigned step = 0; step < KERNEL_PERF_EVENTS; ++step) {
        unsigned at = (shared->next + step) % KERNEL_PERF_EVENTS;
        KernelPerfEvent *event = &shared->events[at];
        if (atomic_load(&event->id)) continue;
        shared->next = (at + 1) % KERNEL_PERF_EVENTS;
        *index = at;
        return event;
    }
    return NULL;
}

static void publish(KernelPerf *perf, KernelPerfEvent *event, unsigned index) {
    KernelPerfShared *shared = perf->shared;
    atomic_store_explicit(&event->id, ++shared->serial, memory_order_release);
    if (atomic_load(&shared->used) <= index) atomic_store(&shared->used, index + 1);
    atomic_fetch_add_explicit(&perf->gate->generation, 1, memory_order_release);
    gate_add(perf, event, 1);
}

// The event goes (under the lock): *ring is its ring's name for the host, or -1.
static void event_free(KernelPerf *perf, KernelPerfEvent *event, int64_t *ring, int *has_ring) {
    KernelPerfShared *shared = perf->shared;
    *has_ring = atomic_load(&event->ring.serial) != 0;
    *ring = event->ring.object;
    gate_add(perf, event, -1);
    atomic_store_explicit(&event->id, 0, memory_order_release);
    atomic_fetch_add_explicit(&perf->gate->generation, 1, memory_order_release);
    uint32_t used = atomic_load(&shared->used);
    while (used && !atomic_load(&shared->events[used - 1].id)) --used;
    atomic_store(&shared->used, used);
}

// A record about to be filled in for a new event: everything but its wake point, whose watchers may
// still be counted by a reader of the record's last event.
static void event_reset(KernelPerfEvent *event) {
    KernelWakePoint wake;
    memcpy(&wake, &event->wake, sizeof(wake));
    memset(event, 0, sizeof(*event));
    memcpy(&event->wake, &wake, sizeof(wake));
}

// ---- Rings in this process ------------------------------------------------------------------------

static void unmap_retired(KernelPerf *perf) {
    if (atomic_load(&perf->writers)) return;
    for (uint32_t i = 0; i < perf->retired_count; ++i) {
        host_memory_unmap(perf->retired[i].bytes, perf->retired[i].length);
        host_memory_close(perf->retired[i].handle);
    }
    perf->retired_count = 0;
}

static void views_changed(KernelPerf *perf) {
    if (perf->gate == kernel_perf_local.gate) kernel_perf_local.views = perf->view_count || perf->retired_count;
}

// Under the views' lock: the view at `index` stops being used; it is unmapped once no producer of
// this process may still be writing through it. 0, or -EAGAIN when there is no room to keep it.
static int view_retire(KernelPerf *perf, KernelPerfView *view) {
    if (perf->retired_count == KERNEL_PERF_RETIRED) {
        unmap_retired(perf);
        if (perf->retired_count == KERNEL_PERF_RETIRED) return -LINUX_EAGAIN;
    }
    perf->retired[perf->retired_count++] =
        (KernelPerfRetired){atomic_load(&view->bytes), view->length, view->handle};
    atomic_store(&view->serial, 0);
    atomic_store(&view->bytes, NULL);
    --perf->view_count;
    return 0;
}

// Lets go of the views of rings that are gone.
static void sweep(KernelPerf *perf) {
    uint32_t generation = atomic_load_explicit(&perf->gate->generation, memory_order_acquire);
    kernel_mutex_lock(&perf->views_lock);
    perf->swept = generation;
    for (unsigned i = 0; perf->view_count && i < KERNEL_PERF_EVENTS; ++i) {
        KernelPerfView *view = &perf->views[i];
        uint64_t serial = atomic_load(&view->serial);
        if (!serial) continue;
        KernelPerfEvent *event = &perf->shared->events[i];
        if (atomic_load(&event->id) && atomic_load(&event->ring.serial) == serial) continue;
        view_retire(perf, view);
    }
    unmap_retired(perf);
    views_changed(perf);
    kernel_mutex_unlock(&perf->views_lock);
}

// Puts a mapping of a ring at `index` in place (under the views' lock).
static int view_install(KernelPerf *perf, unsigned index, uint64_t serial, unsigned char *bytes, uint64_t length,
                        int64_t handle) {
    KernelPerfView *view = &perf->views[index];
    if (atomic_load(&view->serial)) {
        int error = view_retire(perf, view);
        if (error) return error;
    }
    view->handle = handle;
    view->length = length;
    atomic_store(&view->bytes, bytes);
    atomic_store(&view->serial, serial);
    ++perf->view_count;
    views_changed(perf);
    return 0;
}

// This process's mapping of `ring`, of serial `serial`, at `index`: mapped now when it is not yet.
// NULL when the host has none. A producer calls it with KernelPerf.writers counting it.
static unsigned char *view_bytes(KernelPerf *perf, unsigned index, uint64_t serial, const KernelPerfRing *ring) {
    KernelPerfView *view = &perf->views[index];
    if (atomic_load(&view->serial) == serial) {
        unsigned char *bytes = atomic_load(&view->bytes);
        if (bytes && atomic_load(&view->serial) == serial) return bytes;
    }
    kernel_mutex_lock(&perf->views_lock);
    unsigned char *bytes = atomic_load(&view->serial) == serial ? atomic_load(&view->bytes) : NULL;
    if (!bytes && perf->host && perf->host->ring_open) {
        int64_t object = ring->object;
        uint64_t length = ring->length;
        int64_t handle;
        // The ring's fields are fixed once its serial is set: read again, they were its.
        if (atomic_load(&ring->serial) == serial && !perf->host->ring_open(perf->context, object, &handle)) {
            bytes = host_memory_map(handle, length);
            if (!bytes || view_install(perf, index, serial, bytes, length, handle)) {
                if (bytes) host_memory_unmap(bytes, length);
                host_memory_close(handle);
                bytes = NULL;
            }
        }
    }
    kernel_mutex_unlock(&perf->views_lock);
    return bytes;
}

static _Atomic uint64_t *page_word(unsigned char *bytes, unsigned offset) {
    return (_Atomic uint64_t *)(void *)(bytes + offset);
}

// ---- Writing samples ------------------------------------------------------------------------------

static void store_max(_Atomic uint64_t *word, uint64_t value) {
    uint64_t now = atomic_load(word);
    while (now < value && !atomic_compare_exchange_weak(word, &now, value)) {}
}

static void copy_in_ring(unsigned char *data, uint64_t size, uint64_t at, const void *record, uint64_t length) {
    uint64_t start = at & (size - 1), first = size - start;
    if (first > length) first = length;
    memcpy(data + start, record, first);
    if (first < length) memcpy(data, (const unsigned char *)record + first, length - first);
}

// The readers of `owner`'s ring are woken: what was published is announced.
static void announce(KernelPerf *perf, KernelPerfEvent *owner, uint32_t events) {
    store_max(&owner->ring.announced, atomic_load(&owner->ring.published));
    if (perf->wake) kernel_wake_notify(perf->wake, &owner->wake, events);
}

// The fields a non-sample record carries with attr.sample_id_all (struct sample_id).
static size_t sample_id(const KernelPerfEvent *event, uint64_t pid_tid, uint64_t time, uint64_t *words) {
    size_t next = 0;
    if (!(event->attr_flags & LINUX_PERF_ATTR_SAMPLE_ID_ALL)) return 0;
    uint64_t type = event->sample_type, id = atomic_load(&event->id);
    if (type & LINUX_PERF_SAMPLE_TID) words[next++] = pid_tid;
    if (type & LINUX_PERF_SAMPLE_TIME) words[next++] = time;
    if (type & LINUX_PERF_SAMPLE_ID) words[next++] = id;
    if (type & LINUX_PERF_SAMPLE_STREAM_ID) words[next++] = id;
    if (type & LINUX_PERF_SAMPLE_CPU) words[next++] = 0;
    if (type & LINUX_PERF_SAMPLE_IDENTIFIER) words[next++] = id;
    return next;
}

static uint32_t lost_record(const KernelPerfEvent *event, uint64_t lost, uint64_t pid_tid, uint64_t time,
                            uint64_t words[16]) {
    LinuxPerfRecordHeader header = {.type = LINUX_PERF_RECORD_LOST};
    words[1] = atomic_load(&event->id);
    words[2] = lost;
    size_t count = 3 + sample_id(event, pid_tid, time, words + 3);
    header.size = (uint16_t)(count * sizeof(uint64_t));
    memcpy(&words[0], &header, sizeof(header));
    return header.size;
}

// Writes `record` (`size` bytes, a sample of `event`) into the ring of `owner`, the event at `index`
// whose ring has serial `serial`. No lock: room is reserved by a compare-and-swap of the head, and
// data_head moves once no writer is between its reservation and the end of its copy.
static void ring_write(KernelPerf *perf, KernelPerfEvent *owner, unsigned index, uint64_t serial,
                       KernelPerfEvent *event, const void *record, uint32_t size, uint64_t pid_tid, uint64_t time) {
    KernelPerfRing *ring = &owner->ring;
    atomic_fetch_add(&perf->writers, 1);
    unsigned char *bytes = view_bytes(perf, index, serial, ring);
    if (!bytes) {
        atomic_fetch_sub(&perf->writers, 1);
        return;
    }
    atomic_fetch_add(&ring->nest, 1);
    // The record may have been made another event's meanwhile: then none of this is its.
    if (atomic_load(&ring->serial) != serial) {
        atomic_fetch_sub(&ring->nest, 1);
        atomic_fetch_sub(&perf->writers, 1);
        return;
    }
    uint64_t data_size = ring->data_size;
    if (atomic_load(&ring->paused) || !data_size) {
        atomic_fetch_add(&ring->lost, 1);
        atomic_fetch_add(&event->lost_total, 1);
    } else {
        uint64_t lost = atomic_exchange(&ring->lost, 0), lost_words[16];
        uint32_t lost_size = lost ? lost_record(event, lost, pid_tid, time, lost_words) : 0;
        uint64_t need = size + lost_size, head = atomic_load(&ring->head);
        int reserved = 0;
        for (;;) {
            uint64_t tail = atomic_load_explicit(page_word(bytes, LINUX_PERF_PAGE_DATA_TAIL), memory_order_acquire);
            uint64_t used = head - tail;
            if (used > data_size || data_size - used < need) break;
            if (atomic_compare_exchange_weak(&ring->head, &head, head + need)) {
                reserved = 1;
                break;
            }
        }
        if (!reserved) {
            atomic_fetch_add(&ring->lost, lost + 1);
            atomic_fetch_add(&event->lost_total, 1);
        } else {
            unsigned char *data = bytes + ring->page;
            if (lost_size) copy_in_ring(data, data_size, head, lost_words, lost_size);
            copy_in_ring(data, data_size, head + lost_size, record, size);
            // The marks that wake readers: wakeup_events samples, or the watermark's bytes.
            if (event->wakeup_events) {
                uint32_t count = atomic_fetch_add(&ring->events, 1) + 1;
                if (count >= event->wakeup_events) {
                    atomic_fetch_sub(&ring->events, event->wakeup_events);
                    atomic_store(&ring->pending, 1);
                }
            }
            uint64_t end = head + need, mark = atomic_load(&ring->wakeup);
            if (ring->watermark && end - mark >= ring->watermark &&
                atomic_compare_exchange_strong(&ring->wakeup, &mark, end))
                atomic_store(&ring->pending, 1);
        }
    }
    // The writer that leaves no other behind publishes what was reserved before it left: every
    // reservation up to there was made by a writer that has left too.
    uint64_t reserved_end = atomic_load(&ring->head);
    if (atomic_fetch_sub(&ring->nest, 1) == 1) {
        store_max(&ring->published, reserved_end);
        _Atomic uint64_t *head_word = page_word(bytes, LINUX_PERF_PAGE_DATA_HEAD);
        for (;;) { // a writer that stored an older value meanwhile looks again too
            uint64_t value = atomic_load(&ring->published);
            atomic_store_explicit(head_word, value, memory_order_release);
            if (atomic_load(&ring->published) == value) break;
        }
        if (atomic_exchange(&ring->pending, 0)) announce(perf, owner, GUEST_EVENT_IN);
    }
    atomic_fetch_sub(&perf->writers, 1);
}

// ---- A task's events ------------------------------------------------------------------------------

static int task_has(const KernelPerfTask *list, uint64_t id) {
    for (unsigned i = 0; i < list->count; ++i)
        if (list->id[i] == id) return 1;
    return 0;
}

static void task_add(KernelPerfTask *list, unsigned slot, uint64_t id, unsigned kind, int inherited) {
    if (list->count == KERNEL_PERF_TASK_EVENTS || task_has(list, id)) return;
    list->slot[list->count] = (uint16_t)slot;
    list->id[list->count] = id;
    if (inherited) list->inherited |= (uint16_t)(1u << list->count);
    list->kinds |= (uint16_t)KIND(kind);
    ++list->count;
}

static void take_marks(KernelPerfTask *list) {
    list->cpu_mark = host_thread_cpu_ns();
    host_thread_faults(&list->minor_mark, &list->major_mark);
    list->folded_at = host_clock_coarse_ns();
}

// Makes the task's list again from the table at `generation`. No lock: a record is read between
// two looks at its id, and its fields do not change while it has one.
static void refresh(KernelPerf *perf, KernelTask *task, uint32_t generation) {
    KernelPerfTask *old = &task->perf;
    KernelPerfTask next = {.generation = generation, .tid = task->tid, .cpu_mark = old->cpu_mark,
                           .minor_mark = old->minor_mark, .major_mark = old->major_mark, .folded_at = old->folded_at};
    int fresh = old->tid != task->tid;
    // What the creator's list had of inheriting events, in a new task; what it inherited, in the
    // same task (its own events are found below).
    for (unsigned i = 0; i < old->count; ++i) {
        KernelPerfEvent *event = live(perf, old->slot[i], old->id[i]);
        if (!event || (fresh ? !event->inherit : !(old->inherited & (1u << i)))) continue;
        task_add(&next, old->slot[i], old->id[i], event->kind, 1);
    }
    uint32_t used = atomic_load_explicit(&perf->shared->used, memory_order_acquire);
    for (unsigned i = 0; i < used && i < KERNEL_PERF_EVENTS; ++i) {
        KernelPerfEvent *event = &perf->shared->events[i];
        uint64_t id = atomic_load_explicit(&event->id, memory_order_acquire);
        if (!id) continue;
        int32_t target = event->target, cpu = event->cpu;
        unsigned kind = event->kind;
        int ended = atomic_load(&event->ended) != 0;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&event->id, memory_order_relaxed) != id) continue;
        if (!on_tasks(kind, cpu) || ended || (target && target != task->tid)) continue;
        task_add(&next, i, id, kind, 0);
    }
    if ((next.kinds & FOLD_KINDS) && (fresh || !(old->kinds & FOLD_KINDS))) take_marks(&next);
    *old = next;
}

// The task's list as of now. A process that maps rings also lets go of those whose events went.
static KernelPerfTask *task_events(KernelPerf *perf, KernelTask *task) {
    uint32_t generation = atomic_load_explicit(&perf->gate->generation, memory_order_acquire);
    if (perf->swept != generation && (perf->view_count || perf->retired_count)) sweep(perf);
    KernelPerfTask *list = &task->perf;
    if (list->generation != generation || list->tid != task->tid) refresh(perf, task, generation);
    return list;
}

// The counters of host time take their share of what the thread used since they last did.
static void fold(KernelPerf *perf, KernelPerfTask *list) {
    if (!(list->kinds & FOLD_KINDS)) return;
    int64_t cpu = host_thread_cpu_ns();
    uint64_t minor = list->minor_mark, major = list->major_mark;
    if (list->kinds & FAULT_KINDS) host_thread_faults(&minor, &major);
    uint64_t spent = cpu > list->cpu_mark ? (uint64_t)(cpu - list->cpu_mark) : 0;
    uint64_t minor_faults = minor - list->minor_mark, major_faults = major - list->major_mark;
    list->cpu_mark = cpu;
    list->minor_mark = minor;
    list->major_mark = major;
    list->folded_at = host_clock_coarse_ns();
    for (unsigned i = 0; i < list->count; ++i) {
        KernelPerfEvent *event = live(perf, list->slot[i], list->id[i]);
        if (!event || !atomic_load(&event->enabled)) continue;
        uint64_t add = 0;
        switch (event->kind) {
        case KERNEL_PERF_TASK_TIME: add = spent; break;
        case KERNEL_PERF_FAULTS: add = minor_faults + major_faults; break;
        case KERNEL_PERF_FAULTS_MIN: add = minor_faults; break;
        case KERNEL_PERF_FAULTS_MAJ: add = major_faults; break;
        default: break;
        }
        if (add) atomic_fetch_add(&event->count, add);
    }
}

static void count_kind(KernelPerf *perf, KernelPerfTask *list, unsigned kind) {
    for (unsigned i = 0; i < list->count; ++i) {
        KernelPerfEvent *event = live(perf, list->slot[i], list->id[i]);
        if (event && event->kind == kind && atomic_load(&event->enabled)) atomic_fetch_add(&event->count, 1);
    }
}

// Whether the event's filter lets system call `number` of thread `tid` through.
static int filter_passes(const KernelPerfEvent *event, uint64_t number, int32_t tid) {
    uint32_t mode = atomic_load_explicit(&event->filter, memory_order_acquire);
    if (!mode) return 1;
    if ((mode & KERNEL_PERF_FILTER_IDS) &&
        !(number < KERNEL_PERF_SYSCALLS ? (event->filter_bits[number / 64] >> (number % 64)) & 1
                                        : event->filter_beyond))
        return 0;
    if (mode & (KERNEL_PERF_FILTER_INCLUDE | KERNEL_PERF_FILTER_EXCLUDE)) {
        int found = 0;
        for (unsigned i = 0; i < KERNEL_PERF_FILTER_PIDS; ++i)
            found |= event->filter_pids[i] && event->filter_pids[i] == tid;
        if ((mode & KERNEL_PERF_FILTER_INCLUDE) ? !found : found) return 0;
    }
    return 1;
}

// A sample of `event` for system call `call` of `task`, entering it or leaving it with `result`.
static void sample(KernelPerf *perf, KernelTask *task, KernelPerfEvent *event, unsigned index,
                   const GuestSyscall *call, int entering, int64_t result) {
    KernelPerfEvent *owner = event;
    uint32_t output = atomic_load(&event->output);
    if (output) {
        index = output - 1;
        owner = live(perf, index, atomic_load(&event->output_id));
        if (!owner) return;
    }
    uint64_t serial = atomic_load_explicit(&owner->ring.serial, memory_order_acquire);
    if (!serial) return;
    union {
        uint64_t words[RECORD_WORDS];
        LinuxPerfRecordHeader header;
    } record = {.header = {.type = LINUX_PERF_RECORD_SAMPLE, .misc = LINUX_PERF_MISC_USER}};
    uint64_t type = event->sample_type, id = atomic_load(&event->id);
    uint64_t pid_tid = (uint32_t)task->process->pid | ((uint64_t)(uint32_t)task->tid << 32);
    uint64_t time = (uint64_t)kernel_clock_monotonic_ns();
    const struct GuestAbi *abi = task->process->abi;
    size_t next = 1;
    if (type & LINUX_PERF_SAMPLE_IDENTIFIER) record.words[next++] = id;
    if (type & LINUX_PERF_SAMPLE_IP) record.words[next++] = abi && call->regs ? abi->program_counter(call->regs) : 0;
    if (type & LINUX_PERF_SAMPLE_TID) record.words[next++] = pid_tid;
    if (type & LINUX_PERF_SAMPLE_TIME) record.words[next++] = time;
    if (type & LINUX_PERF_SAMPLE_ADDR) record.words[next++] = 0;
    if (type & LINUX_PERF_SAMPLE_ID) record.words[next++] = id;
    if (type & LINUX_PERF_SAMPLE_STREAM_ID) record.words[next++] = id;
    if (type & LINUX_PERF_SAMPLE_CPU) record.words[next++] = 0;
    if (type & LINUX_PERF_SAMPLE_PERIOD) record.words[next++] = atomic_load(&event->period);
    if (type & LINUX_PERF_SAMPLE_RAW) {
        LinuxRawSyscall raw = {.type = event->trace_type, .pid = task->tid, .syscall = (int64_t)call->number};
        if (entering) memcpy(raw.args, call->args, sizeof(raw.args));
        else raw.args[0] = (uint64_t)result;
        uint32_t length = entering ? (uint32_t)sizeof(raw) : (uint32_t)(offsetof(LinuxRawSyscall, args) + 8);
        // The size word and the data end on a multiple of 8 bytes, as Linux pads them.
        uint32_t padded = ((4 + length + 7) & ~7u) - 4;
        unsigned char *at = (unsigned char *)&record.words[next];
        memcpy(at, &padded, sizeof(padded));
        memcpy(at + sizeof(padded), &raw, length);
        memset(at + sizeof(padded) + length, 0, padded - length);
        next += (sizeof(padded) + padded) / 8;
    }
    record.header.size = (uint16_t)(next * sizeof(uint64_t));
    ring_write(perf, owner, index, serial, event, &record, record.header.size, pid_tid, time);
}

static void trace(KernelPerf *perf, KernelTask *task, KernelPerfTask *list, const GuestSyscall *call, unsigned kind,
                  int64_t result) {
    for (unsigned i = 0; i < list->count; ++i) {
        KernelPerfEvent *event = live(perf, list->slot[i], list->id[i]);
        if (!event || event->kind != kind || !atomic_load_explicit(&event->enabled, memory_order_relaxed)) continue;
        // syscalls:sys_enter_NAME: only its own system call.
        uint64_t only = (uint64_t)event->trace_type - FIRST_SYSCALL_TRACE;
        if (event->trace_type >= FIRST_SYSCALL_TRACE && call->number != only) continue;
        if (!filter_passes(event, call->number, task->tid)) continue;
        uint64_t count = atomic_fetch_add(&event->count, 1) + 1;
        uint64_t period = atomic_load(&event->period);
        if (period && !(count % period))
            sample(perf, task, event, list->slot[i], call, kind == KERNEL_PERF_SYS_ENTER, result);
    }
}

void kernel_perf_syscall_enter(KernelTask *task, const GuestSyscall *call) {
    KernelPerf *perf = kernel_perf_of(task->process);
    if (!perf) return;
    KernelPerfTask *list = task_events(perf, task);
    if (!list->kinds) return;
    if ((list->kinds & FOLD_KINDS) && host_clock_coarse_ns() - list->folded_at >= FOLD_INTERVAL_NS) fold(perf, list);
    if (list->kinds & KIND(KERNEL_PERF_SYS_ENTER)) trace(perf, task, list, call, KERNEL_PERF_SYS_ENTER, 0);
}

void kernel_perf_syscall_exit(KernelTask *task, const GuestSyscall *call, int64_t result) {
    KernelPerf *perf = kernel_perf_of(task->process);
    if (!perf) return;
    KernelPerfTask *list = task_events(perf, task);
    if (list->kinds & KIND(KERNEL_PERF_SYS_EXIT)) trace(perf, task, list, call, KERNEL_PERF_SYS_EXIT, result);
}

void kernel_perf_switch(KernelTask *task) {
    KernelPerf *perf = kernel_perf_of(task->process);
    if (!perf) return;
    KernelPerfTask *list = task_events(perf, task);
    if (list->kinds & KIND(KERNEL_PERF_SWITCHES)) count_kind(perf, list, KERNEL_PERF_SWITCHES);
    fold(perf, list);
}

void kernel_perf_guest_fault(KernelTask *task) {
    KernelPerf *perf = kernel_perf_of(task->process);
    if (!perf) return;
    KernelPerfTask *list = task_events(perf, task);
    if (list->kinds & KIND(KERNEL_PERF_FAULTS)) count_kind(perf, list, KERNEL_PERF_FAULTS);
    if (list->kinds & KIND(KERNEL_PERF_FAULTS_MIN)) count_kind(perf, list, KERNEL_PERF_FAULTS_MIN);
}

void kernel_perf_exec(KernelTask *task) {
    if (!atomic_load_explicit(&kernel_perf_local.gate->live, memory_order_relaxed)) return;
    KernelPerf *perf = kernel_perf_of(task->process);
    if (!perf) return;
    KernelPerfTask *list = task_events(perf, task);
    fold(perf, list); // what the old program used is not the new one's
    lock(perf);
    for (unsigned i = 0; i < list->count; ++i) {
        KernelPerfEvent *event = live(perf, list->slot[i], list->id[i]);
        if (event && atomic_load(&event->exec_pending)) set_enabled(event, 1);
    }
    // Those that count nothing of the task (no list has them) start with its new program too.
    uint32_t used = atomic_load_explicit(&perf->shared->used, memory_order_acquire);
    for (unsigned i = 0; i < used && i < KERNEL_PERF_EVENTS; ++i) {
        KernelPerfEvent *event = &perf->shared->events[i];
        if (atomic_load(&event->id) && event->target == task->tid && atomic_load(&event->exec_pending))
            set_enabled(event, 1);
    }
    unlock(perf);
}

// The events that count only thread `tid` (of process `pid` when `tid` is 0: all of its threads)
// end: POLLHUP, and what their rings hold is announced.
static void end_targets(KernelPerf *perf, int32_t tid, int32_t pid) {
    uint32_t used = atomic_load_explicit(&perf->shared->used, memory_order_acquire);
    for (unsigned i = 0; i < used && i < KERNEL_PERF_EVENTS; ++i) {
        KernelPerfEvent *event = &perf->shared->events[i];
        uint64_t id = atomic_load_explicit(&event->id, memory_order_acquire);
        if (!id || !(tid ? event->target == tid : event->target_pid == pid)) continue;
        if (atomic_load(&event->id) != id || atomic_exchange(&event->ended, 1)) continue;
        announce(perf, event, GUEST_EVENT_IN | GUEST_EVENT_HUP);
    }
}

void kernel_perf_task_exit(KernelTask *task) {
    if (!atomic_load_explicit(&kernel_perf_local.gate->live, memory_order_relaxed)) return;
    KernelPerf *perf = kernel_perf_of(task->process);
    if (!perf) return;
    KernelPerfTask *list = task_events(perf, task);
    fold(perf, list);
    end_targets(perf, task->tid, 0);
}

// ---- Attaching ------------------------------------------------------------------------------------

void kernel_perf_attach(KernelPerf *perf, KernelPerfGate *gate, KernelPerfShared *shared, const KernelPerfHost *host,
                        void *context, struct KernelProcessTable *processes, KernelWake *wake) {
    memset(perf, 0, sizeof(*perf));
    perf->gate = gate;
    perf->shared = shared;
    perf->host = host;
    perf->context = context;
    perf->processes = processes;
    perf->wake = wake;
    kernel_mutex_init(&perf->views_lock);
    kernel_perf_local.gate = gate;
    kernel_perf_local.views = 0;
}

void kernel_perf_detach(KernelPerf *perf) {
    if (kernel_perf_local.gate == perf->gate) {
        kernel_perf_local.gate = &idle_gate;
        kernel_perf_local.views = 0;
    }
    kernel_mutex_lock(&perf->views_lock);
    for (unsigned i = 0; perf->view_count && i < KERNEL_PERF_EVENTS; ++i)
        if (atomic_load(&perf->views[i].serial)) view_retire(perf, &perf->views[i]);
    unmap_retired(perf);
    kernel_mutex_unlock(&perf->views_lock);
    kernel_mutex_destroy(&perf->views_lock);
}

void kernel_perf_forked(KernelPerf *perf) {
    kernel_mutex_init(&perf->views_lock);
    atomic_store(&perf->writers, 0);
}

KernelPerf *kernel_perf_of(const KernelProcess *process) {
    if (!process) return NULL;
    if (process->instance && process->instance->perf) return process->instance->perf;
    return process->perf;
}

int kernel_perf_busy(const KernelProcess *process) {
    KernelPerf *perf = kernel_perf_of(process);
    return perf && atomic_load(&perf->gate->live) != 0;
}

void kernel_perf_process_gone(KernelPerf *perf, int32_t pid) {
    if (!perf || pid <= 0 || !atomic_load(&perf->gate->live)) return;
    int64_t rings[KERNEL_PERF_EVENTS];
    unsigned released = 0;
    end_targets(perf, 0, pid);
    lock(perf);
    uint32_t used = atomic_load(&perf->shared->used);
    for (unsigned i = 0; i < used && i < KERNEL_PERF_EVENTS; ++i) {
        KernelPerfEvent *event = &perf->shared->events[i];
        if (!atomic_load(&event->id) || holder_index(event, pid) < 0) continue;
        holder_remove(event, pid);
        if (event->holder_count) continue;
        int has_ring;
        event_free(perf, event, &rings[released], &has_ring);
        released += has_ring != 0;
    }
    unlock(perf);
    for (unsigned i = 0; i < released; ++i)
        if (perf->host && perf->host->ring_release) perf->host->ring_release(perf->context, rings[i]);
    if (perf->view_count || perf->retired_count) sweep(perf);
}

static int instance_ring_create(void *context, uint64_t length, int64_t *handle, int64_t *id) {
    Instance *instance = context;
    if (!instance->hold_handle || !instance->fetch_handle) return -LINUX_ENODEV;
    int error = host_memory_create(length, handle);
    if (error) return error;
    error = instance->hold_handle(instance, *handle, id);
    if (error) host_memory_close(*handle);
    return error;
}

static int instance_ring_open(void *context, int64_t id, int64_t *handle) {
    Instance *instance = context;
    return instance->fetch_handle ? instance->fetch_handle(instance, id, 0, handle) : -LINUX_ENODEV;
}

static void instance_ring_release(void *context, int64_t id) {
    Instance *instance = context;
    if (instance->release_handle) instance->release_handle(instance, id);
}

const KernelPerfHost kernel_perf_instance_host = {
    .ring_create = instance_ring_create, .ring_open = instance_ring_open, .ring_release = instance_ring_release,
};

// ---- Filters --------------------------------------------------------------------------------------
//
// PERF_EVENT_IOC_SET_FILTER takes ftrace's filter language. What a system call tracepoint is
// filtered by here: its number (id, or __syscall_nr) and the calling thread (common_pid), compared
// with constants (==, !=, <, <=, >, >=) and joined with &&, || and !, as perf trace writes them
// ("id == 0 || id == 1", "id != 202", "(...) && common_pid != 1234"). The top-level conjuncts
// are each about one field: those about the number become a bitmap, those about the thread a list
// of threads it must be (==, joined with ||) or must not be (!=, joined with &&). Anything else is
// EINVAL.

enum { NODE_ATOM, NODE_AND, NODE_OR, NODE_NOT };
enum { FIELD_ID = 1, FIELD_PID = 2 };
enum { OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE };

typedef struct {
    uint8_t type, field, op;
    int left, right;
    int64_t value;
} FilterNode;

typedef struct {
    const char *at;
    FilterNode *nodes;
    int count, capacity;
} FilterParser;

static void skip_space(FilterParser *parser) {
    while (isspace((unsigned char)*parser->at)) ++parser->at;
}

static int node_new(FilterParser *parser, FilterNode node) {
    if (parser->count == parser->capacity) return -LINUX_EINVAL;
    parser->nodes[parser->count] = node;
    return parser->count++;
}

static int parse_or(FilterParser *parser);

static int parse_atom(FilterParser *parser) {
    skip_space(parser);
    if (*parser->at == '(') {
        ++parser->at;
        int inner = parse_or(parser);
        if (inner < 0) return inner;
        skip_space(parser);
        if (*parser->at != ')') return -LINUX_EINVAL;
        ++parser->at;
        return inner;
    }
    if (*parser->at == '!' && parser->at[1] != '=') {
        ++parser->at;
        int inner = parse_atom(parser);
        return inner < 0 ? inner : node_new(parser, (FilterNode){.type = NODE_NOT, .left = inner});
    }
    const char *name = parser->at;
    while (isalnum((unsigned char)*parser->at) || *parser->at == '_') ++parser->at;
    size_t length = (size_t)(parser->at - name);
    uint8_t field = 0;
    if ((length == 2 && !memcmp(name, "id", 2)) || (length == 12 && !memcmp(name, "__syscall_nr", 12)))
        field = FIELD_ID;
    else if (length == 10 && !memcmp(name, "common_pid", 10))
        field = FIELD_PID;
    if (!field) return -LINUX_EINVAL;
    skip_space(parser);
    static const struct {
        const char *text;
        uint8_t op;
    } ops[] = {{"==", OP_EQ}, {"!=", OP_NE}, {"<=", OP_LE}, {">=", OP_GE}, {"<", OP_LT}, {">", OP_GT}};
    int op = -1;
    for (size_t i = 0; op < 0 && i < sizeof(ops) / sizeof(ops[0]); ++i) {
        size_t size = strlen(ops[i].text);
        if (!strncmp(parser->at, ops[i].text, size)) {
            op = ops[i].op;
            parser->at += size;
        }
    }
    if (op < 0) return -LINUX_EINVAL;
    skip_space(parser);
    char *end;
    long long value = strtoll(parser->at, &end, 0);
    if (end == parser->at) return -LINUX_EINVAL;
    parser->at = end;
    return node_new(parser, (FilterNode){.type = NODE_ATOM, .field = field, .op = (uint8_t)op, .value = value});
}

static int parse_and(FilterParser *parser) {
    int left = parse_atom(parser);
    for (;;) {
        if (left < 0) return left;
        skip_space(parser);
        if (strncmp(parser->at, "&&", 2)) return left;
        parser->at += 2;
        int right = parse_atom(parser);
        if (right < 0) return right;
        left = node_new(parser, (FilterNode){.type = NODE_AND, .left = left, .right = right});
    }
}

static int parse_or(FilterParser *parser) {
    int left = parse_and(parser);
    for (;;) {
        if (left < 0) return left;
        skip_space(parser);
        if (strncmp(parser->at, "||", 2)) return left;
        parser->at += 2;
        int right = parse_and(parser);
        if (right < 0) return right;
        left = node_new(parser, (FilterNode){.type = NODE_OR, .left = left, .right = right});
    }
}

static unsigned node_fields(const FilterNode *nodes, int node) {
    const FilterNode *at = &nodes[node];
    if (at->type == NODE_ATOM) return at->field;
    return node_fields(nodes, at->left) | (at->type == NODE_NOT ? 0 : node_fields(nodes, at->right));
}

static int node_eval(const FilterNode *nodes, int node, int64_t id, int64_t pid) {
    const FilterNode *at = &nodes[node];
    switch (at->type) {
    case NODE_AND: return node_eval(nodes, at->left, id, pid) && node_eval(nodes, at->right, id, pid);
    case NODE_OR: return node_eval(nodes, at->left, id, pid) || node_eval(nodes, at->right, id, pid);
    case NODE_NOT: return !node_eval(nodes, at->left, id, pid);
    }
    int64_t value = at->field == FIELD_ID ? id : pid;
    switch (at->op) {
    case OP_EQ: return value == at->value;
    case OP_NE: return value != at->value;
    case OP_LT: return value < at->value;
    case OP_LE: return value <= at->value;
    case OP_GT: return value > at->value;
    default: return value >= at->value;
    }
}

typedef struct {
    uint32_t mode, beyond;
    uint64_t bits[KERNEL_PERF_SYSCALLS / 64];
    int32_t pids[KERNEL_PERF_FILTER_PIDS];
    unsigned pid_count;
} Filter;

// The pids of a conjunct about the thread: `op` atoms joined by `join` (an include list: ==
// and ||; an exclude list: != and &&).
static int collect_pids(const FilterNode *nodes, int node, uint8_t op, uint8_t join, Filter *out) {
    const FilterNode *at = &nodes[node];
    if (at->type == join) {
        int error = collect_pids(nodes, at->left, op, join, out);
        return error ? error : collect_pids(nodes, at->right, op, join, out);
    }
    if (at->type != NODE_ATOM || at->op != op || at->value <= 0 || at->value > INT32_MAX ||
        out->pid_count == KERNEL_PERF_FILTER_PIDS)
        return -LINUX_EINVAL;
    out->pids[out->pid_count++] = (int32_t)at->value;
    return 0;
}

static int compile_conjuncts(const FilterNode *nodes, int node, Filter *out) {
    const FilterNode *at = &nodes[node];
    if (at->type == NODE_AND) {
        int error = compile_conjuncts(nodes, at->left, out);
        return error ? error : compile_conjuncts(nodes, at->right, out);
    }
    unsigned fields = node_fields(nodes, node);
    if (fields == FIELD_ID) {
        if (!(out->mode & KERNEL_PERF_FILTER_IDS)) {
            memset(out->bits, 0xff, sizeof(out->bits));
            out->beyond = 1;
            out->mode |= KERNEL_PERF_FILTER_IDS;
        }
        for (unsigned number = 0; number < KERNEL_PERF_SYSCALLS; ++number)
            if (!node_eval(nodes, node, number, 0)) out->bits[number / 64] &= ~(UINT64_C(1) << (number % 64));
        if (!node_eval(nodes, node, KERNEL_PERF_SYSCALLS, 0)) out->beyond = 0;
        return 0;
    }
    if (fields != FIELD_PID) return -LINUX_EINVAL;
    int include = at->type == NODE_OR || (at->type == NODE_ATOM && at->op == OP_EQ);
    uint32_t mode = include ? KERNEL_PERF_FILTER_INCLUDE : KERNEL_PERF_FILTER_EXCLUDE;
    if (out->mode & (KERNEL_PERF_FILTER_INCLUDE | KERNEL_PERF_FILTER_EXCLUDE) & ~mode) return -LINUX_EINVAL;
    if (include && (out->mode & KERNEL_PERF_FILTER_INCLUDE)) return -LINUX_EINVAL; // two lists to meet
    out->mode |= mode;
    return include ? collect_pids(nodes, node, OP_EQ, NODE_OR, out) : collect_pids(nodes, node, OP_NE, NODE_AND, out);
}

static int filter_parse(const char *text, Filter *out) {
    memset(out, 0, sizeof(*out));
    FilterParser parser = {.at = text, .capacity = 4096};
    while (isspace((unsigned char)*parser.at)) ++parser.at;
    if (!*parser.at) return 0; // no filter
    parser.nodes = malloc((size_t)parser.capacity * sizeof(*parser.nodes));
    if (!parser.nodes) return -LINUX_ENOMEM;
    int root = parse_or(&parser);
    if (root >= 0) {
        skip_space(&parser);
        if (*parser.at) root = -LINUX_EINVAL;
    }
    int error = root < 0 ? root : compile_conjuncts(parser.nodes, root, out);
    free(parser.nodes);
    return error;
}

// ---- The open file --------------------------------------------------------------------------------

typedef struct {
    KernelPerf *perf;
    unsigned index;
    uint64_t id;
    GuestFdTable *files; // where SET_OUTPUT finds its argument
    unsigned flags;      // its open flags
    KernelWakeWatch watch;
} PerfFile;

static const KernelFileOps perf_ops;

static KernelPerfEvent *file_event(const PerfFile *file) { return live(file->perf, file->index, file->id); }

static void file_close(void *object) {
    PerfFile *file = object;
    KernelPerf *perf = file->perf;
    if (perf->wake) kernel_wake_unwatch(perf->wake, &file->watch);
    else kernel_wq_destroy(&file->watch.queue);
    int64_t ring = -1;
    int has_ring = 0;
    lock(perf);
    KernelPerfEvent *event = file_event(file);
    if (event) {
        holder_remove(event, self_pid(perf));
        if (!event->holder_count) event_free(perf, event, &ring, &has_ring);
    }
    unlock(perf);
    if (has_ring && perf->host && perf->host->ring_release) perf->host->ring_release(perf->context, ring);
    if (perf->view_count || perf->retired_count) sweep(perf);
    free(file);
}

static void resource_close(GuestFdResource resource) {
    if (resource.metadata) file_close(resource.metadata);
}

static int file_fork_prepare(void *object, int32_t child, int undo) {
    PerfFile *file = object;
    lock(file->perf);
    KernelPerfEvent *event = file_event(file);
    if (event && undo) holder_remove(event, child);
    else if (event) holder_add(event, child); // without room, the child finds itself missing and closes it
    unlock(file->perf);
    return 0;
}

// The child holds the event: its parent counted it in (fork_prepare), or, where the host's fork
// does not ask (a host without a process table), it counts itself in now.
static int file_after_fork(void *object, int in_child) {
    PerfFile *file = object;
    if (!in_child) return 0;
    if (!file->perf->wake) kernel_wq_init(&file->watch.queue);
    lock(file->perf);
    KernelPerfEvent *event = file_event(file);
    int error = event ? holder_add(event, self_pid(file->perf)) : -LINUX_EBADF;
    unlock(file->perf);
    return error;
}

static int64_t file_read(void *object, void *buffer, size_t size, unsigned open_flags) {
    (void)open_flags;
    PerfFile *file = object;
    KernelPerfEvent *event = file_event(file);
    if (!event) return -LINUX_EBADF;
    // A thread that reads its own clock gets what it used up to now.
    KernelTask *task = kernel_current;
    if (task && event->kind == KERNEL_PERF_TASK_TIME && kernel_perf_of(task->process) == file->perf) {
        KernelPerfTask *list = task_events(file->perf, task);
        if (task_has(list, file->id)) fold(file->perf, list);
    }
    int64_t now = kernel_clock_monotonic_ns();
    uint64_t format = event->read_format, values[8];
    uint64_t enabled = enabled_time(event, now);
    size_t count = 0;
    if (format & LINUX_PERF_FORMAT_GROUP) {
        values[count++] = 1; // a group of one: this event leads itself
        if (format & LINUX_PERF_FORMAT_TOTAL_TIME_ENABLED) values[count++] = enabled;
        if (format & LINUX_PERF_FORMAT_TOTAL_TIME_RUNNING) values[count++] = enabled;
        values[count++] = event_value(event, now);
    } else {
        values[count++] = event_value(event, now);
        if (format & LINUX_PERF_FORMAT_TOTAL_TIME_ENABLED) values[count++] = enabled;
        if (format & LINUX_PERF_FORMAT_TOTAL_TIME_RUNNING) values[count++] = enabled;
    }
    if (format & LINUX_PERF_FORMAT_ID) values[count++] = file->id;
    if (format & LINUX_PERF_FORMAT_LOST) values[count++] = atomic_load(&event->lost_total);
    size_t bytes = count * sizeof(values[0]);
    if (size < bytes) return -LINUX_ENOSPC;
    memcpy(buffer, values, bytes);
    return (int64_t)bytes;
}

static int set_output(PerfFile *file, KernelPerfEvent *event, int fd) {
    if (fd == -1) {
        atomic_store(&event->output, 0);
        atomic_store(&event->output_id, 0);
        return 0;
    }
    const GuestFdResource *resource = file->files ? guest_fd_get(file->files, fd) : NULL;
    if (!resource) return -LINUX_EBADF;
    const PerfFile *other = resource->ops == &perf_ops ? resource->metadata : NULL;
    KernelPerfEvent *target = other && other->perf == file->perf ? file_event(other) : NULL;
    // As Linux's perf_event_set_output: another event, on the same CPU (of the same task when
    // it counts one task on every CPU), which writes into its own ring.
    if (!target || target == event || target->cpu != event->cpu ||
        (event->cpu == -1 && target->target != event->target) || atomic_load(&target->output))
        return -LINUX_EINVAL;
    if (atomic_load(&event->ring.serial)) return -LINUX_EBUSY;
    atomic_store(&event->output_id, other->id);
    atomic_store(&event->output, other->index + 1);
    return 0;
}

static int set_filter(PerfFile *file, KernelPerfEvent *event, uint64_t address) {
    if (event->kind != KERNEL_PERF_SYS_ENTER && event->kind != KERNEL_PERF_SYS_EXIT) return -LINUX_EINVAL;
    KernelTask *task = kernel_current;
    if (!task || !task->process->memory) return -LINUX_EFAULT;
    char *text = malloc(LONGEST_FILTER);
    if (!text) return -LINUX_ENOMEM;
    int error = guest_copy_string(task->process->memory, address, text, LONGEST_FILTER);
    Filter filter;
    if (!error) error = filter_parse(text, &filter);
    free(text);
    if (error) return error;
    lock(file->perf);
    if (file_event(file) == event) {
        atomic_store_explicit(&event->filter, 0, memory_order_release);
        memcpy(event->filter_bits, filter.bits, sizeof(filter.bits));
        event->filter_beyond = filter.beyond;
        memset(event->filter_pids, 0, sizeof(event->filter_pids));
        memcpy(event->filter_pids, filter.pids, filter.pid_count * sizeof(filter.pids[0]));
        atomic_store_explicit(&event->filter, filter.mode, memory_order_release);
    }
    unlock(file->perf);
    return 0;
}

static int64_t file_ioctl(void *object, uint32_t request, void *argument) {
    PerfFile *file = object;
    KernelPerfEvent *event = file_event(file);
    if (!event) return -LINUX_EBADF;
    uint64_t value;
    memcpy(&value, argument, sizeof(value));
    int64_t result = 0;
    switch (request) {
    case LINUX_PERF_IOC_SET_FILTER: return set_filter(file, event, value);
    case LINUX_PERF_IOC_ID:
        memcpy(argument, &file->id, sizeof(file->id));
        return 0;
    case LINUX_PERF_IOC_REFRESH: return -LINUX_EINVAL; // no event here overflows
    }
    lock(file->perf);
    if (file_event(file) != event) {
        unlock(file->perf);
        return -LINUX_EBADF;
    }
    switch (request) {
    case LINUX_PERF_IOC_ENABLE: set_enabled(event, 1); break;
    case LINUX_PERF_IOC_DISABLE: set_enabled(event, 0); break;
    case LINUX_PERF_IOC_RESET:
        atomic_store(&event->count,
                     event->kind == KERNEL_PERF_WALL_TIME ? enabled_time(event, kernel_clock_monotonic_ns()) : 0);
        break;
    case LINUX_PERF_IOC_PERIOD:
        if (!value || !atomic_load(&event->period) || (event->attr_flags & LINUX_PERF_ATTR_FREQ))
            result = -LINUX_EINVAL;
        else atomic_store(&event->period, value);
        break;
    case LINUX_PERF_IOC_SET_OUTPUT: result = set_output(file, event, (int)(int32_t)value); break;
    case LINUX_PERF_IOC_PAUSE_OUTPUT:
        if (!atomic_load(&event->ring.serial)) result = -LINUX_EINVAL;
        else atomic_store(&event->ring.paused, value != 0);
        break;
    default: result = -LINUX_ENOTTY; break;
    }
    unlock(file->perf);
    return result;
}

static uint32_t file_poll(void *object) {
    PerfFile *file = object;
    KernelPerf *perf = file->perf;
    KernelPerfEvent *event = &perf->shared->events[file->index];
    if (perf->wake) kernel_wake_arm(perf->wake, &event->wake);
    if (file_event(file) != event) return GUEST_EVENT_HUP;
    uint32_t ready = atomic_load(&event->ended) ? GUEST_EVENT_HUP : 0;
    uint64_t serial = atomic_load_explicit(&event->ring.serial, memory_order_acquire);
    if (!serial) return GUEST_EVENT_HUP; // as Linux: nothing to wait for without a ring
    atomic_fetch_add(&perf->writers, 1);
    unsigned char *bytes = view_bytes(perf, file->index, serial, &event->ring);
    if (bytes) {
        uint64_t tail = atomic_load_explicit(page_word(bytes, LINUX_PERF_PAGE_DATA_TAIL), memory_order_acquire);
        if (atomic_load(&event->ring.announced) > tail) ready |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
    }
    atomic_fetch_sub(&perf->writers, 1);
    return ready;
}

static KernelWaiterQueue *file_wait_queue(void *object, int for_write) {
    (void)for_write;
    return &((PerfFile *)object)->watch.queue;
}

static int64_t file_next_deadline(void *object, uint32_t interest) {
    const PerfFile *file = object;
    if (file->perf->wake || !(interest & GUEST_EVENT_IN)) return -1;
    return kernel_clock_monotonic_ns() + POLL_INTERVAL_NS;
}

static int file_get_flags(void *object) { return (int)((PerfFile *)object)->flags; }

static int file_set_flags(void *object, unsigned flags) {
    PerfFile *file = object;
    file->flags = (file->flags & ~(unsigned)KOPEN_NONBLOCK) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static int file_stat(void *object, KernelStat *out) {
    (void)object;
    memset(out, 0, sizeof(*out));
    out->mode = 0600u;
    out->nlink = 1;
    out->blksize = 4096;
    return 0;
}

static int file_describe(void *object, char *out, size_t cap) {
    (void)object;
    return kernel_file_anon_name("perf_event", out, cap);
}

// A new ring for `event` of `length` bytes (a page of metadata, then the data), made by this
// process: 0 with the ring set up, or a negative errno. Another process that made one first wins.
static int ring_create(PerfFile *file, KernelPerfEvent *event, uint64_t length, uint64_t page) {
    KernelPerf *perf = file->perf;
    if (!perf->host || !perf->host->ring_create) return -LINUX_ENODEV;
    int64_t handle, object;
    int error = perf->host->ring_create(perf->context, length, &handle, &object);
    if (error) return error;
    unsigned char *bytes = host_memory_map(handle, length);
    if (!bytes) error = -LINUX_ENOMEM;
    if (!error) error = host_memory_grow(handle, bytes, 0, length);
    uint64_t data_size = length - page;
    if (!error) {
        uint32_t size = LINUX_PERF_PAGE_STRUCT_SIZE;
        uint64_t capabilities = LINUX_PERF_CAP_BIT0_IS_DEPRECATED;
        memcpy(bytes + LINUX_PERF_PAGE_SIZE, &size, sizeof(size));
        memcpy(bytes + LINUX_PERF_PAGE_CAPABILITIES, &capabilities, sizeof(capabilities));
        atomic_store(page_word(bytes, LINUX_PERF_PAGE_DATA_OFFSET), page);
        atomic_store(page_word(bytes, LINUX_PERF_PAGE_DATA_SIZE), data_size);
    }
    int installed = 0;
    if (!error) {
        kernel_mutex_lock(&perf->views_lock);
        lock(perf);
        if (file_event(file) == event && !atomic_load(&event->ring.serial)) {
            KernelPerfRing *ring = &event->ring;
            ring->object = object;
            ring->length = length;
            ring->page = page;
            ring->data_size = data_size;
            // Without attr.watermark, Linux wakes readers each half ring as well.
            uint64_t watermark = event->wakeup_watermark;
            ring->watermark = watermark && watermark < data_size ? watermark : data_size / 2;
            uint64_t serial = ++perf->shared->serial;
            unlock(perf);
            if (!view_install(perf, file->index, serial, bytes, length, handle)) {
                atomic_store_explicit(&ring->serial, serial, memory_order_release);
                installed = 1;
            } else {
                ring->object = 0;
                error = -LINUX_ENOMEM;
            }
        } else {
            unlock(perf);
        }
        kernel_mutex_unlock(&perf->views_lock);
    }
    if (!installed) {
        if (bytes) host_memory_unmap(bytes, length);
        host_memory_close(handle);
        if (perf->host->ring_release) perf->host->ring_release(perf->context, object);
    }
    return error;
}

// mmap of the event: its ring, made at the first one. As Linux: offset 0 (`end` is the length), a
// page of metadata and a power of two of data pages, the same length every time.
static int file_memory_object(void *object, uint64_t end, int64_t *handle, uint64_t *capacity, uint64_t *inode) {
    PerfFile *file = object;
    KernelPerf *perf = file->perf;
    KernelPerfEvent *event = file_event(file);
    if (!event) return -LINUX_EBADF;
    // Inheriting events of one task on every CPU share no ring (Linux's perf_mmap).
    if (event->inherit && event->cpu == -1) return -LINUX_EINVAL;
    KernelTask *task = kernel_current;
    uint64_t page = task && task->process->abi ? task->process->abi->page_size : 4096;
    for (int attempt = 0; attempt < 2; ++attempt) {
        uint64_t serial = atomic_load_explicit(&event->ring.serial, memory_order_acquire);
        if (serial) {
            if (end != event->ring.length) return -LINUX_EINVAL;
            atomic_fetch_add(&perf->writers, 1);
            unsigned char *bytes = view_bytes(perf, file->index, serial, &event->ring);
            atomic_fetch_sub(&perf->writers, 1);
            if (!bytes) return -LINUX_ENOMEM;
            *handle = perf->views[file->index].handle;
            *capacity = end;
            *inode = RING_IDENTITY(serial);
            return 0;
        }
        if (end < page || end % page || end > KERNEL_PERF_RING_MAX) return -LINUX_EINVAL;
        uint64_t pages = (end - page) / page;
        if (pages & (pages - 1)) return -LINUX_EINVAL;
        int error = ring_create(file, event, end, page);
        if (error) return error;
        if (file_event(file) != event) return -LINUX_EBADF;
    }
    return -LINUX_EAGAIN;
}

static const KernelFileOps perf_ops = {
    .scope = KSCOPE_INSTANCE,
    .fork_prepare = file_fork_prepare,
    .after_fork = file_after_fork,
    .read = file_read,
    .ioctl = file_ioctl,
    .poll_mask = file_poll,
    .wait_queue = file_wait_queue,
    .next_deadline_ns = file_next_deadline,
    .get_flags = file_get_flags,
    .set_flags = file_set_flags,
    .stat = file_stat,
    .describe = file_describe,
    .memory_object = file_memory_object,
    .close = file_close,
    .no_stream_write = 1,
};

// ---- perf_event_open ------------------------------------------------------------------------------

// What `attr` asks to count: *kind, and a tracepoint's id (*trace). 0, -ENOENT (no such event
// here) or -EOPNOTSUPP (an event there is, in a way this source does not offer).
static int classify(const LinuxPerfAttr *attr, GuestMachine machine, unsigned *kind, uint16_t *trace) {
    *trace = 0;
    if (attr->type == LINUX_PERF_TYPE_TRACEPOINT) {
        if (attr->config == LINUX_TRACE_SYS_ENTER) *kind = KERNEL_PERF_SYS_ENTER;
        else if (attr->config == LINUX_TRACE_SYS_EXIT) *kind = KERNEL_PERF_SYS_EXIT;
        else if (attr->config >= FIRST_SYSCALL_TRACE && attr->config < FIRST_SYSCALL_TRACE + KERNEL_PERF_SYSCALLS) {
            const char *name = linux_syscall_name(machine, attr->config - FIRST_SYSCALL_TRACE, NULL);
            if (!name || !strcmp(name, "unknown")) return -LINUX_ENOENT;
            *kind = KERNEL_PERF_SYS_ENTER;
        } else {
            return -LINUX_ENOENT;
        }
        *trace = (uint16_t)attr->config;
        return 0;
    }
    if (attr->type != LINUX_PERF_TYPE_SOFTWARE) return -LINUX_ENOENT; // no PMU: cycles, caches, raw
    switch (attr->config) {
    case LINUX_PERF_SW_TASK_CLOCK:
    case LINUX_PERF_SW_CPU_CLOCK: *kind = KERNEL_PERF_TASK_TIME; break;
    case LINUX_PERF_SW_PAGE_FAULTS: *kind = KERNEL_PERF_FAULTS; break;
    case LINUX_PERF_SW_PAGE_FAULTS_MIN: *kind = KERNEL_PERF_FAULTS_MIN; break;
    case LINUX_PERF_SW_PAGE_FAULTS_MAJ: *kind = KERNEL_PERF_FAULTS_MAJ; break;
    case LINUX_PERF_SW_CONTEXT_SWITCHES: *kind = KERNEL_PERF_SWITCHES; break;
    case LINUX_PERF_SW_CPU_MIGRATIONS:
    case LINUX_PERF_SW_ALIGNMENT_FAULTS:
    case LINUX_PERF_SW_EMULATION_FAULTS:
    case LINUX_PERF_SW_DUMMY: *kind = KERNEL_PERF_ZERO; break;
    default: return -LINUX_ENOENT;
    }
    // Software counters count; sampling them would take a timer per event.
    if (attr->config != LINUX_PERF_SW_DUMMY && (attr->period || (attr->flags & LINUX_PERF_ATTR_FREQ)))
        return -LINUX_EOPNOTSUPP;
    return 0;
}

static int check_attr(const LinuxPerfAttr *attr) {
    const uint64_t samples = LINUX_PERF_SAMPLE_IP | LINUX_PERF_SAMPLE_TID | LINUX_PERF_SAMPLE_TIME |
                             LINUX_PERF_SAMPLE_ADDR | LINUX_PERF_SAMPLE_ID | LINUX_PERF_SAMPLE_CPU |
                             LINUX_PERF_SAMPLE_PERIOD | LINUX_PERF_SAMPLE_STREAM_ID | LINUX_PERF_SAMPLE_RAW |
                             LINUX_PERF_SAMPLE_IDENTIFIER;
    const uint64_t formats = LINUX_PERF_FORMAT_TOTAL_TIME_ENABLED | LINUX_PERF_FORMAT_TOTAL_TIME_RUNNING |
                             LINUX_PERF_FORMAT_ID | LINUX_PERF_FORMAT_GROUP | LINUX_PERF_FORMAT_LOST;
    if (attr->read_format & ~(uint64_t)0x1f) return -LINUX_EINVAL;
    if ((attr->sample_type & ~samples) || (attr->read_format & ~formats)) return -LINUX_EOPNOTSUPP;
    if (attr->flags & (LINUX_PERF_ATTR_WRITE_BACKWARD | LINUX_PERF_ATTR_AUX_OUTPUT | LINUX_PERF_ATTR_REMOVE_ON_EXEC |
                       LINUX_PERF_ATTR_SIGTRAP))
        return -LINUX_EOPNOTSUPP;
    if ((attr->flags & LINUX_PERF_ATTR_FREQ) && attr->type == LINUX_PERF_TYPE_TRACEPOINT) return -LINUX_EINVAL;
    if (attr->period >> 63) return -LINUX_EINVAL;
    return 0;
}

// Whether `task` may count thread `tid` (as Linux's perf_check_permission: ptrace's read access
// with real credentials, PTRACE_MODE_READ_REALCREDS): its own process; CAP_SYS_PTRACE; or a dumpable
// process of the same user namespace, uids, gids and no capability the caller lacks. 0, -ESRCH or
// -EACCES; *pid is the thread's process.
static int check_target(KernelPerf *perf, KernelTask *task, int32_t tid, int32_t *pid) {
    KernelPerfTarget target;
    if (perf->processes) {
        KernelPidRecord thread, process;
        if (kernel_ptable_get(perf->processes, tid, &thread) || thread.state == KERNEL_PID_ZOMBIE) return -LINUX_ESRCH;
        if (thread.kind == KERNEL_PID_THREAD) {
            if (kernel_ptable_get(perf->processes, thread.tgid, &process)) return -LINUX_ESRCH;
        } else {
            process = thread;
        }
        target = (KernelPerfTarget){.pid = process.id, .parent = process.parent, .dumpable = process.dumpable != 0,
                                    .cred = thread.cred};
    } else {
        int error = perf->host && perf->host->target ? perf->host->target(perf->context, tid, &target) : -LINUX_ESRCH;
        if (error) return error;
    }
    *pid = target.pid;
    if (target.pid == task->process->pid) return 0;
    const KernelCredentials *cred = kernel_task_cred(task);
    if (kernel_cred_effective_cap(cred, KERNEL_CAP_SYS_PTRACE)) return 0;
    const KernelCredentials *other = &target.cred;
    int same = cred->user_namespace == other->user_namespace && other->uid == cred->uid &&
               other->euid == cred->uid && other->suid == cred->uid && other->gid == cred->gid &&
               other->egid == cred->gid && other->sgid == cred->gid && !(other->cap_permitted & ~cred->cap_permitted);
    return same && target.dumpable ? 0 : -LINUX_EACCES;
}

// The attributes the guest passed: at least PERF_ATTR_SIZE_VER0, and zeroes past what this
// source knows (E2BIG otherwise, with the size it knows written back, as Linux).
static int read_attr(const GuestMemory *memory, uint64_t address, LinuxPerfAttr *attr) {
    memset(attr, 0, sizeof(*attr));
    uint32_t head[2];
    if (guest_copy_in(memory, address, head, sizeof(head))) return -LINUX_EFAULT;
    uint32_t size = head[1] ? head[1] : LINUX_PERF_ATTR_SIZE_VER0;
    if (size < LINUX_PERF_ATTR_SIZE_VER0 || size > 4096) goto too_big;
    if (guest_copy_in(memory, address, attr, size < sizeof(*attr) ? size : sizeof(*attr))) return -LINUX_EFAULT;
    for (uint32_t at = sizeof(*attr); at < size; ++at) {
        unsigned char byte;
        if (guest_copy_in(memory, address + at, &byte, 1)) return -LINUX_EFAULT;
        if (byte) goto too_big;
    }
    attr->size = size;
    return 0;
too_big: {
        uint32_t known = sizeof(*attr);
        guest_copy_out(memory, address + 4, &known, sizeof(known));
        return -LINUX_E2BIG;
    }
}

int64_t kernel_perf_open(KernelTask *task, GuestFdTable *files, const uint64_t args[6]) {
    KernelPerf *perf = kernel_perf_of(task->process);
    if (!perf) return -LINUX_ENOSYS;
    int32_t pid = (int32_t)args[1], cpu = (int32_t)args[2], group = (int32_t)args[3];
    uint64_t flags = args[4];
    if (flags & ~(uint64_t)(LINUX_PERF_FLAG_FD_NO_GROUP | LINUX_PERF_FLAG_FD_OUTPUT | LINUX_PERF_FLAG_PID_CGROUP |
                            LINUX_PERF_FLAG_FD_CLOEXEC))
        return -LINUX_EINVAL;
    if (flags & LINUX_PERF_FLAG_FD_OUTPUT) return -LINUX_EINVAL;
    if (flags & LINUX_PERF_FLAG_PID_CGROUP) return -LINUX_EOPNOTSUPP;
    LinuxPerfAttr attr;
    int error = read_attr(task->process->memory, args[0], &attr);
    if (error) return error;
    unsigned kind;
    uint16_t trace;
    error = check_attr(&attr);
    if (!error) error = classify(&attr, task->process->machine, &kind, &trace);
    if (error) return error;
    if (group != -1) return -LINUX_EOPNOTSUPP; // groups: each event is read by itself
    if (cpu < -1 || (pid == -1 && cpu == -1)) return -LINUX_EINVAL;
    if (cpu >= kernel_online_cpus()) return -LINUX_ENODEV;
    if (pid < -1) return -LINUX_ESRCH;
    int32_t tid = 0, target_pid = 0;
    const KernelCredentials *cred = kernel_task_cred(task);
    if (pid == -1) {
        // Every task on a CPU. Its time and the counters that stay 0 tell nothing of anyone; the
        // rest is CAP_PERFMON's (or CAP_SYS_ADMIN's), as with perf_event_paranoid above 0.
        if (kind == KERNEL_PERF_TASK_TIME) kind = KERNEL_PERF_WALL_TIME;
        if (kind != KERNEL_PERF_WALL_TIME && kind != KERNEL_PERF_ZERO &&
            !kernel_cred_effective_cap(cred, CAP_PERFMON) && !kernel_cred_effective_cap(cred, KERNEL_CAP_SYS_ADMIN))
            return -LINUX_EACCES;
    } else {
        tid = pid ? pid : task->tid;
        if (pid && perf->processes) {
            tid = kernel_ptable_pid_resolve(perf->processes, task->process->pid, pid);
            if (tid <= 0) return -LINUX_ESRCH;
        }
        if (tid == task->tid) target_pid = task->process->pid;
        else if ((error = check_target(perf, task, tid, &target_pid))) return error;
    }
    PerfFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->perf = perf;
    file->files = files;
    file->flags = KOPEN_RDWR;
    lock(perf);
    unsigned index;
    KernelPerfEvent *event = event_alloc(perf, &index);
    if (!event) {
        unlock(perf);
        free(file);
        return -LINUX_ENFILE;
    }
    event_reset(event);
    event->target = tid;
    event->target_pid = target_pid;
    event->cpu = cpu;
    event->trace_type = trace;
    event->kind = (uint8_t)kind;
    event->inherit = (attr.flags & LINUX_PERF_ATTR_INHERIT) != 0;
    event->sample_type = attr.sample_type;
    event->read_format = attr.read_format;
    event->attr_flags = attr.flags;
    // attr.wakeup_events is attr.wakeup_watermark with attr.watermark.
    if (attr.flags & LINUX_PERF_ATTR_WATERMARK) event->wakeup_watermark = attr.wakeup_events;
    else event->wakeup_events = attr.wakeup_events;
    if (kind == KERNEL_PERF_SYS_ENTER || kind == KERNEL_PERF_SYS_EXIT) atomic_store(&event->period, attr.period);
    event->holders[event->holder_count++] = self_pid(perf);
    if (attr.flags & LINUX_PERF_ATTR_ENABLE_ON_EXEC) atomic_store(&event->exec_pending, 1);
    if (!(attr.flags & LINUX_PERF_ATTR_DISABLED)) set_enabled(event, 1);
    publish(perf, event, index);
    file->index = index;
    file->id = atomic_load(&event->id);
    unlock(perf);
    if (perf->wake) kernel_wake_watch(perf->wake, &file->watch, &event->wake);
    else kernel_wq_init(&file->watch.queue);
    GuestFdResource resource = {.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &perf_ops, .close = resource_close};
    return guest_fd_add(files, resource, (flags & LINUX_PERF_FLAG_FD_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}
