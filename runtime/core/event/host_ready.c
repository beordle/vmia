#include "core/event/host_ready.h"
#include "core/instance/instance.h"
#include "core/task/task.h" // the clocks

enum { HOST_READY_RECHECK_MS = 5 };

void kernel_host_ready_init(KernelHostReadyLocal *local, Instance *instance) {
    local->instance = instance;
    kernel_mutex_init(&local->lock);
    local->requests_seen = atomic_load(&instance->events->host_requests.in);
    atomic_store(&local->kick, 1);
    local->next_ns = 0;
    kernel_wake_set_service(instance->wake, &instance->events->host_requests, kernel_host_ready_sample, local);
}

void kernel_host_ready_set_poll(KernelHostReadyLocal *local, KernelHostReadyPoll poll) {
    kernel_mutex_lock(&local->lock);
    local->poll = poll;
    kernel_mutex_unlock(&local->lock);
}

void kernel_host_ready_set_poll_many(KernelHostReadyLocal *local, KernelHostReadyPollMany poll_many) {
    kernel_mutex_lock(&local->lock);
    local->poll_many = poll_many;
    kernel_mutex_unlock(&local->lock);
}

void kernel_host_ready_forked(KernelHostReadyLocal *local) {
    kernel_mutex_init(&local->lock);
    atomic_store(&local->kick, 1); // the child's relay looks at what it inherited at its first pass
}

void kernel_host_ready_resume(KernelHostReadyLocal *local) {
    kernel_mutex_lock(&local->lock);
    if (local->sources) {
        atomic_store(&local->kick, 1);
        kernel_wake_service_arm(local->instance->wake, 1);
    }
    kernel_mutex_unlock(&local->lock);
}

void kernel_host_ready_register(Instance *instance, KernelHostReadySource *source, KernelObjectId id,
                                uintptr_t native, unsigned kind, KernelHostReadyFilter filter, void *context) {
    KernelHostReadyLocal *local = instance ? instance->host_ready : NULL;
    if (!local || source->local) return;
    kernel_mutex_lock(&local->lock);
    *source = (KernelHostReadySource){.local = local, .next = local->sources, .id = id, .native = native, .kind = kind,
                                      .filter = filter, .context = context};
    if (local->sources) local->sources->previous = source;
    local->sources = source;
    atomic_store(&local->kick, 1);
    kernel_wake_service_arm(instance->wake, 1);
    kernel_mutex_unlock(&local->lock);
}

void kernel_host_ready_set_prepare(KernelHostReadySource *source, KernelHostReadyPrepare prepare, void *context) {
    KernelHostReadyLocal *local = source->local;
    if (!local) return;
    kernel_mutex_lock(&local->lock);
    source->prepare = prepare;
    source->prepare_context = context;
    kernel_mutex_unlock(&local->lock);
}

int kernel_host_ready_prepare(KernelHostReadySource *source) {
    KernelHostReadyLocal *local = source->local;
    if (!local) return 0;
    kernel_mutex_lock(&local->lock);
    int result = source->prepare ? source->prepare(source->prepare_context) : 0;
    kernel_mutex_unlock(&local->lock);
    return result;
}

Instance *kernel_host_ready_unregister(KernelHostReadySource *source) {
    KernelHostReadyLocal *local = source->local;
    if (!local) return NULL;
    kernel_mutex_lock(&local->lock);
    if (source->previous) source->previous->next = source->next;
    else local->sources = source->next;
    if (source->next) source->next->previous = source->previous;
    source->local = NULL;
    if (!local->sources) kernel_wake_service_arm(local->instance->wake, 0);
    kernel_mutex_unlock(&local->lock);
    return local->instance;
}

void kernel_host_ready_replace(KernelHostReadySource *source, uintptr_t native) {
    KernelHostReadyLocal *local = source->local;
    if (!local) return;
    kernel_mutex_lock(&local->lock);
    source->native = native;
    kernel_mutex_unlock(&local->lock);
}

void kernel_host_ready_replace_locked(KernelHostReadySource *source, uintptr_t native) { source->native = native; }

// Whether `source` is to be sampled: someone watches its description, which this process holds.
// Under the events lock; the sample's number, or 0.
static uint64_t sample_number(Instance *instance, const KernelHostReadySource *source) {
    KernelSharedEvents *events = instance->events;
    KernelHostReady *ready = &events->host_ready[source->id.index];
    if (ready->generation == source->id.generation && ready->watchers &&
        kernel_object_held(instance->objects, source->id, instance->processes->self))
        return ++events->host_poll_epoch;
    return 0;
}

// What sample `sample` of `source` found, `mask`, under the events lock.
static void apply_sample(Instance *instance, const KernelHostReadySource *source, uint64_t sample, uint32_t mask,
                         int *changed) {
    KernelHostReady *ready = &instance->events->host_ready[source->id.index];
    // A newer sample or a drain may have arrived while the host was being queried.
    if (ready->generation != source->id.generation || !ready->watchers || sample <= ready->sampled) return;
    uint32_t rising = mask & ~(ready->mask | ready->synthetic);
    if (rising & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_RDHUP | GUEST_EVENT_HUP | GUEST_EVENT_ERR |
                  GUEST_EVENT_PRI))
        ++ready->read_generation;
    if (rising & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_HUP | GUEST_EVENT_ERR)) ++ready->write_generation;
    *changed |= (mask | ready->synthetic) != (ready->mask | ready->synthetic);
    ready->mask = mask;
    ready->sampled = sample;
    if (rising) kernel_shared_epoll_host_changed_locked(instance, source->id, rising); // the epolls that watch it
}

// Called with the local lock held so a wrapper cannot close or replace the handle during a query.
static int sample_source(KernelHostReadyLocal *local, const KernelHostReadySource *source, int *changed) {
    Instance *instance = local->instance;
    KernelSharedEvents *events = instance->events;
    kernel_ptable_lock_word(instance->processes, &events->lock);
    uint64_t sample = sample_number(instance, source);
    kernel_ptable_unlock_word(&events->lock);
    if (!sample) return 0;
    if (source->prepare && source->prepare(source->prepare_context)) return 1;

    uint32_t mask = local->poll(source->native, source->kind);
    if (source->filter) mask = source->filter(source->native, mask, source->context);
    kernel_ptable_lock_word(instance->processes, &events->lock);
    apply_sample(instance, source, sample, mask, changed);
    kernel_ptable_unlock_word(&events->lock);
    return 1;
}

enum { HOST_READY_BATCH = 64 };

// The sources of `set` (all when NULL) from `*next` on, up to HOST_READY_BATCH of them, with one
// question to the host (KernelHostReadyPollMany) and the events lock taken twice: an epoll_wait
// of a server that watches many host descriptors samples them all before it sleeps. With the
// local lock held. Whether any was sampled.
static int sample_batch(KernelHostReadyLocal *local, const KernelHostReadySet *set,
                        const KernelHostReadySource **next, int *changed) {
    Instance *instance = local->instance;
    KernelSharedEvents *events = instance->events;
    const KernelHostReadySource *picked[HOST_READY_BATCH];
    uint64_t samples[HOST_READY_BATCH];
    uintptr_t natives[HOST_READY_BATCH];
    unsigned kinds[HOST_READY_BATCH];
    uint32_t masks[HOST_READY_BATCH];
    size_t count = 0;
    const KernelHostReadySource *source = *next;
    kernel_ptable_lock_word(instance->processes, &events->lock);
    for (; source && count < HOST_READY_BATCH; source = source->next) {
        unsigned index = source->id.index;
        if (set && !(set->bits[index / 64] & (UINT64_C(1) << (index % 64)))) continue;
        uint64_t sample = sample_number(instance, source);
        if (!sample) continue;
        picked[count] = source;
        samples[count++] = sample;
    }
    kernel_ptable_unlock_word(&events->lock);
    *next = source;
    size_t asked = 0;
    for (size_t i = 0; i < count; ++i) {
        if (picked[i]->prepare && picked[i]->prepare(picked[i]->prepare_context)) {
            samples[i] = 0; // not sampled now, as sample_source
            continue;
        }
        natives[asked] = picked[i]->native;
        kinds[asked++] = picked[i]->kind;
    }
    if (asked) local->poll_many(natives, kinds, masks, asked);
    for (size_t i = 0, k = 0; i < count; ++i) {
        if (!samples[i]) continue;
        uint32_t mask = masks[k++];
        masks[k - 1] = picked[i]->filter ? picked[i]->filter(picked[i]->native, mask, picked[i]->context) : mask;
    }
    kernel_ptable_lock_word(instance->processes, &events->lock);
    for (size_t i = 0, k = 0; i < count; ++i)
        if (samples[i]) apply_sample(instance, picked[i], samples[i], masks[k++], changed);
    kernel_ptable_unlock_word(&events->lock);
    return count != 0;
}

static void notify_ready(Instance *instance) {
    kernel_wake_notify(instance->wake, &instance->events->changed, GUEST_EVENT_IN);
}

void kernel_host_ready_set_pipe_writer(Instance *instance, KernelObjectId id, uint64_t device, uint64_t inode) {
    KernelSharedEvents *events = instance->events;
    if (!events || !inode) return;
    kernel_ptable_lock_word(instance->processes, &events->lock);
    KernelHostReady *ready = &events->host_ready[id.index];
    if (events->host_ready_used <= id.index) events->host_ready_used = id.index + 1u;
    if (ready->generation != id.generation) *ready = (KernelHostReady){.generation = id.generation};
    ready->pipe_device = device;
    ready->pipe_inode = inode;
    kernel_ptable_unlock_word(&events->lock);
}

void kernel_host_ready_pipe_resized(Instance *instance, uint64_t device, uint64_t inode) {
    KernelSharedEvents *events = instance ? instance->events : NULL;
    if (!events || !inode) return;
    int notify = 0;
    kernel_ptable_lock_word(instance->processes, &events->lock);
    for (uint32_t i = 1; i < events->host_ready_used; ++i) {
        KernelHostReady *ready = &events->host_ready[i];
        if (!ready->watchers || ready->pipe_inode != inode || ready->pipe_device != device) continue;
        if (!kernel_object_live(instance->objects, (KernelObjectId){.index = i, .generation = ready->generation}))
            continue;
        ++ready->write_generation;
        kernel_shared_epoll_host_changed_locked(instance, (KernelObjectId){.index = i, .generation = ready->generation},
                                                GUEST_EVENT_OUT);
        notify = 1;
    }
    kernel_ptable_unlock_word(&events->lock);
    if (notify) notify_ready(instance);
}

void kernel_host_ready_refresh(const KernelHostReadySource *source) {
    KernelHostReadyLocal *local = source->local;
    if (!local) return;
    int changed = 0;
    kernel_mutex_lock(&local->lock);
    if (local->poll) sample_source(local, source, &changed);
    kernel_mutex_unlock(&local->lock);
    if (changed) notify_ready(local->instance);
}

static int sample_sources(KernelHostReadyLocal *local, const KernelHostReadySet *set) {
    int active = 0, changed = 0;
    kernel_mutex_lock(&local->lock);
    if (local->poll && local->poll_many) {
        for (const KernelHostReadySource *next = local->sources; next;)
            active |= sample_batch(local, set, &next, &changed);
    } else if (local->poll) {
        for (const KernelHostReadySource *source = local->sources; source; source = source->next) {
            unsigned index = source->id.index;
            if (set && !(set->bits[index / 64] & (UINT64_C(1) << (index % 64)))) continue;
            active |= sample_source(local, source, &changed);
        }
    }
    kernel_mutex_unlock(&local->lock);
    if (changed) notify_ready(local->instance);
    return active ? HOST_READY_RECHECK_MS : -1;
}

int kernel_host_ready_sample(void *context) {
    KernelHostReadyLocal *local = context;
    uint32_t requests = atomic_load(&local->instance->events->host_requests.in);
    int64_t now = kernel_clock_monotonic_ns();
    if (!atomic_exchange(&local->kick, 0) && requests == local->requests_seen &&
        (local->next_ns < 0 || now < local->next_ns))
        return local->next_ns < 0 ? -1 : (int)((local->next_ns - now + 999999) / 1000000);
    // Read before the sample: a request that comes while it runs asks for the next one.
    local->requests_seen = requests;
    int next = sample_sources(local, NULL);
    local->next_ns = next < 0 ? -1 : now + (int64_t)next * 1000000;
    return next;
}

void kernel_host_ready_sample_selected(KernelHostReadyLocal *local, const KernelHostReadySet *set) {
    sample_sources(local, set);
}

void kernel_host_ready_drained(Instance *instance, KernelObjectId id, int writing) {
    if (!instance || !instance->events || !kernel_object_valid(id)) return;
    KernelSharedEvents *events = instance->events;
    kernel_ptable_lock_word(instance->processes, &events->lock);
    KernelHostReady *ready = &events->host_ready[id.index];
    if (ready->generation == id.generation && ready->watchers) {
        uint32_t drained = writing ? GUEST_EVENT_OUT | GUEST_EVENT_WRNORM
                                   : GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_PRI;
        ready->mask &= ~drained;
        ready->sampled = ++events->host_poll_epoch;
    }
    kernel_ptable_unlock_word(&events->lock);
}

void kernel_host_ready_input(Instance *instance, KernelObjectId id, int readable) {
    KernelSharedEvents *events = instance->events;
    kernel_ptable_lock_word(instance->processes, &events->lock);
    if (!kernel_object_live(instance->objects, id)) {
        kernel_ptable_unlock_word(&events->lock);
        return;
    }
    KernelHostReady *ready = &events->host_ready[id.index];
    if (events->host_ready_used <= id.index) events->host_ready_used = id.index + 1u;
    if (ready->generation != id.generation) *ready = (KernelHostReady){.generation = id.generation};
    uint32_t old = ready->mask | ready->synthetic;
    ready->synthetic = readable ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM : 0;
    uint32_t current = ready->mask | ready->synthetic;
    if ((current & ~old) & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM)) ++ready->read_generation;
    int notify = current != old && ready->watchers;
    if (notify && (current & ~old)) kernel_shared_epoll_host_changed_locked(instance, id, current & ~old);
    kernel_ptable_unlock_word(&events->lock);
    if (notify) notify_ready(instance);
}
