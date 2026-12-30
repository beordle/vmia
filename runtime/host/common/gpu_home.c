// A GPU backend with a home thread (gpu_home.h).

#include "host/common/gpu_home.h"

#include "core/host_sync.h"
#include "core/linux_errno.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// What may wait before who asks waits for it (host_gpu_home_full): a frame or two of a program that
// draws much, not a program that runs away from its GPU.
enum { SUBMISSIONS_MAX = 64, BYTES_MAX = 8 << 20, NAME_MAX_BYTES = 32 };

typedef enum {
    ASK_SUBMIT, ASK_RESOURCE_CREATE, ASK_RESOURCE_DESTROY, ASK_CONTEXT_CREATE, ASK_CONTEXT_DESTROY, ASK_ATTACH,
    ASK_DETACH, ASK_AFTER,
} AskKind;

typedef struct {
    AskKind kind;
    uint32_t context, resource;
    union {
        struct { size_t at; uint64_t fence; uint32_t size; } submit; // its commands in Asked.bytes
        struct { HostGpuResource info; void *backing; uint64_t size; } create;
        struct { uint32_t capset; char name[NAME_MAX_BYTES]; } made;
        struct { void (*then)(void *of); void *of; } after;
    };
} Ask;

typedef struct {
    Ask *asks; // in the order they were asked
    size_t count, capacity;
    unsigned char *bytes; // the submissions' commands
    size_t used, bytes_capacity;
    unsigned submissions;
} Asked;

struct HostGpuHome {
    HostGpu gpu, inner;
    HostGpuHomeThread thread;
    KernelMutex lock; // of `waiting`
    Asked waiting;
    Asked running; // what the home thread took of it, whose memory it gives back to be filled again
    int settling;  // the home thread's
    _Atomic int any;
    int kept; // the last resource let go of is still the backend's: no memory to ask for it (the device's lock)
    _Atomic uint64_t retired; // what a thread elsewhere sees
    uint64_t given, failed;   // the last fence the backend has, and the last it will never retire: at home
};

// ---- At home -------------------------------------------------------------------------------------

// The highest fence retired: the backend's, or a failed submission's when all before it is done.
static uint64_t look(HostGpuHome *home) {
    uint64_t retired = home->inner.retired(home->inner.ctx);
    if (retired >= home->given && home->failed > retired) retired = home->failed;
    if (retired > atomic_load_explicit(&home->retired, memory_order_relaxed)) {
        atomic_store_explicit(&home->retired, retired, memory_order_release);
        home->thread.retired(home->thread.context);
    }
    return retired;
}

static int give(HostGpuHome *home, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    int error = home->inner.submit(home->inner.ctx, context, commands, size, fence);
    if (!error) home->given = fence;
    return error;
}

static void carry_out(HostGpuHome *home, const Asked *asked, const Ask *ask) {
    const HostGpu *inner = &home->inner;
    switch (ask->kind) {
    case ASK_SUBMIT:
        // Who submitted was told that it went well, and may wait for its fence.
        if (give(home, ask->context, asked->bytes + ask->submit.at, ask->submit.size, ask->submit.fence))
            home->failed = ask->submit.fence;
        look(home);
        break;
    case ASK_RESOURCE_CREATE:
        inner->resource_create(inner->ctx, ask->resource, &ask->create.info, ask->create.backing, ask->create.size);
        break;
    case ASK_RESOURCE_DESTROY: inner->resource_destroy(inner->ctx, ask->resource); break;
    case ASK_CONTEXT_CREATE: inner->context_create(inner->ctx, ask->context, ask->made.capset, ask->made.name); break;
    case ASK_CONTEXT_DESTROY: inner->context_destroy(inner->ctx, ask->context); break;
    case ASK_ATTACH: inner->context_attach(inner->ctx, ask->context, ask->resource); break;
    case ASK_DETACH: inner->context_detach(inner->ctx, ask->context, ask->resource); break;
    case ASK_AFTER: ask->after.then(ask->after.of); break;
    }
}

void host_gpu_home_settle(HostGpuHome *home) {
    assert(home->thread.at_home() && !home->settling);
    home->settling = 1;
    if (atomic_load_explicit(&home->any, memory_order_acquire)) {
        kernel_mutex_lock(&home->lock);
        Asked asked = home->waiting;
        home->waiting = home->running;
        home->running = asked;
        atomic_store_explicit(&home->any, 0, memory_order_relaxed);
        kernel_mutex_unlock(&home->lock);
        for (size_t i = 0; i < asked.count; ++i) carry_out(home, &asked, &asked.asks[i]);
        home->running.count = home->running.used = home->running.submissions = 0;
    }
    home->settling = 0;
}

void host_gpu_home_look(HostGpuHome *home) {
    host_gpu_home_settle(home);
    look(home);
}

// ---- Anywhere -----------------------------------------------------------------------------------

// Whether this is the home thread, which then has carried out all that was asked before.
static int home_now(HostGpuHome *home) {
    if (!home->thread.at_home()) return 0;
    host_gpu_home_settle(home);
    return 1;
}

static int room(void **items, size_t *capacity, size_t needed, size_t least, size_t size) {
    if (needed <= *capacity) return 1;
    size_t grown = *capacity ? *capacity : least;
    while (grown < needed) grown *= 2;
    void *larger = realloc(*items, grown * size);
    if (!larger) return 0;
    *items = larger;
    *capacity = grown;
    return 1;
}

// Has `ask` wait for the home thread, a submission with its commands. -ENOMEM: it does not, and what
// was to be let go of stays the backend's: nothing else can be done with it here.
static int wait_for_home(HostGpuHome *home, Ask ask, const void *commands) {
    Asked *waiting = &home->waiting;
    kernel_mutex_lock(&home->lock);
    int has_room = room((void **)&waiting->asks, &waiting->capacity, waiting->count + 1, 64, sizeof(Ask));
    if (has_room && ask.kind == ASK_SUBMIT) {
        has_room = room((void **)&waiting->bytes, &waiting->bytes_capacity, waiting->used + ask.submit.size, 1 << 16, 1);
        if (has_room) {
            ask.submit.at = waiting->used;
            memcpy(waiting->bytes + waiting->used, commands, ask.submit.size);
            waiting->used += ask.submit.size;
            ++waiting->submissions;
        }
    }
    if (has_room) {
        waiting->asks[waiting->count++] = ask;
        atomic_store_explicit(&home->any, 1, memory_order_release);
    }
    kernel_mutex_unlock(&home->lock);
    if (!has_room) return -LINUX_ENOMEM;
    // A resource made or let go of is of no use to anyone until a submission or a turn comes by.
    if (ask.kind == ASK_SUBMIT) home->thread.wanted();
    return 0;
}

int host_gpu_home_full(HostGpuHome *home) {
    if (!atomic_load_explicit(&home->any, memory_order_acquire)) return 0;
    kernel_mutex_lock(&home->lock);
    int full = home->waiting.submissions >= SUBMISSIONS_MAX || home->waiting.used >= BYTES_MAX;
    kernel_mutex_unlock(&home->lock);
    return full;
}

static int submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    HostGpuHome *home = ctx;
    if (home_now(home)) {
        int error = give(home, context, commands, size, fence);
        look(home);
        return error;
    }
    return wait_for_home(home, (Ask){.kind = ASK_SUBMIT, .context = context, .submit = {.size = size, .fence = fence}},
                         commands);
}
static uint64_t retired(void *ctx) {
    HostGpuHome *home = ctx;
    return home_now(home) ? look(home) : atomic_load_explicit(&home->retired, memory_order_acquire);
}
static int resource_create(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size) {
    HostGpuHome *home = ctx;
    if (home_now(home)) return home->inner.resource_create(home->inner.ctx, resource, info, backing, size);
    return wait_for_home(home, (Ask){.kind = ASK_RESOURCE_CREATE, .resource = resource, .create = {*info, backing, size}},
                         NULL);
}
static void resource_destroy(void *ctx, uint32_t resource) {
    HostGpuHome *home = ctx;
    home->kept = 0;
    if (home_now(home)) home->inner.resource_destroy(home->inner.ctx, resource);
    else home->kept = wait_for_home(home, (Ask){.kind = ASK_RESOURCE_DESTROY, .resource = resource}, NULL) != 0;
}
static int context_create(void *ctx, uint32_t context, uint32_t capset, const char *name) {
    HostGpuHome *home = ctx;
    if (home_now(home)) return home->inner.context_create(home->inner.ctx, context, capset, name);
    Ask ask = {.kind = ASK_CONTEXT_CREATE, .context = context, .made = {.capset = capset}};
    snprintf(ask.made.name, sizeof(ask.made.name), "%s", name);
    return wait_for_home(home, ask, NULL);
}
static void context_destroy(void *ctx, uint32_t context) {
    HostGpuHome *home = ctx;
    if (home_now(home)) home->inner.context_destroy(home->inner.ctx, context);
    else (void)wait_for_home(home, (Ask){.kind = ASK_CONTEXT_DESTROY, .context = context}, NULL);
}
static void context_attach(void *ctx, uint32_t context, uint32_t resource) {
    HostGpuHome *home = ctx;
    if (home_now(home)) home->inner.context_attach(home->inner.ctx, context, resource);
    else (void)wait_for_home(home, (Ask){.kind = ASK_ATTACH, .context = context, .resource = resource}, NULL);
}
static void context_detach(void *ctx, uint32_t context, uint32_t resource) {
    HostGpuHome *home = ctx;
    if (home_now(home)) home->inner.context_detach(home->inner.ctx, context, resource);
    else (void)wait_for_home(home, (Ask){.kind = ASK_DETACH, .context = context, .resource = resource}, NULL);
}
static void after(void *ctx, void (*then)(void *of), void *of) {
    HostGpuHome *home = ctx;
    if (home->kept) return; // the backend may read it for good: its memory stays
    if (!home_now(home)) (void)wait_for_home(home, (Ask){.kind = ASK_AFTER, .after = {then, of}}, NULL);
    else if (home->inner.after) home->inner.after(home->inner.ctx, then, of);
    else then(of);
}

// ---- What has an answer: at home ------------------------------------------------------------------

static const HostGpu *inner_of(void *ctx) {
    HostGpuHome *home = ctx;
    int now = home_now(home);
    assert(now);
    (void)now;
    return &home->inner;
}
static int capset_info(void *ctx, uint32_t index, uint32_t *id, uint32_t *version, uint32_t *size) {
    const HostGpu *inner = inner_of(ctx);
    return inner->capset_info(inner->ctx, index, id, version, size);
}
static int capset(void *ctx, uint32_t id, uint32_t version, void *out, uint32_t size) {
    const HostGpu *inner = inner_of(ctx);
    return inner->capset(inner->ctx, id, version, out, size);
}
static int blob_create(void *ctx, uint32_t context, uint32_t resource, const void *commands, uint32_t commands_size,
                       uint64_t blob, void *backing, uint64_t size) {
    const HostGpu *inner = inner_of(ctx);
    return inner->blob_create(inner->ctx, context, resource, commands, commands_size, blob, backing, size);
}
static int transfer(void *ctx, uint32_t context, uint32_t resource, int to_host, uint32_t level, const HostGpuBox *box,
                    uint64_t offset, uint32_t stride, uint32_t layer_stride) {
    const HostGpu *inner = inner_of(ctx);
    return inner->transfer(inner->ctx, context, resource, to_host, level, box, offset, stride, layer_stride);
}

static int64_t image_size(void *ctx, uint32_t resource, uint32_t level) {
    const HostGpu *inner = inner_of(ctx);
    return inner->image_size(inner->ctx, resource, level);
}
static int read_image(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, void *out, uint64_t size,
                      uint64_t *place) {
    const HostGpu *inner = inner_of(ctx);
    return inner->read(inner->ctx, resource, level, layer, out, size, place);
}
static int write_image(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, const void *bytes, uint64_t size,
                       uint64_t place) {
    const HostGpu *inner = inner_of(ctx);
    return inner->write(inner->ctx, resource, level, layer, bytes, size, place);
}
static int context_failed(void *ctx, uint32_t context) {
    const HostGpu *inner = inner_of(ctx);
    return inner->context_failed(inner->ctx, context);
}

// ---- The table ------------------------------------------------------------------------------------

HostGpuHome *host_gpu_home_new(const HostGpu *inner, const HostGpuHomeThread *thread) {
    HostGpuHome *home = calloc(1, sizeof(*home));
    if (!home) return NULL;
    home->inner = *inner;
    home->thread = *thread;
    home->gpu = (HostGpu){
        .ctx = home, .capset_info = capset_info, .capset = capset, .context_create = context_create,
        .context_destroy = context_destroy, .resource_create = resource_create,
        .blob_create = inner->blob_create ? blob_create : NULL, .resource_destroy = resource_destroy,
        .after = after, .context_attach = context_attach, .context_detach = context_detach, .transfer = transfer,
        .submit = submit, .retired = retired,
    };
    if (inner->read) {
        home->gpu.image_size = image_size, home->gpu.read = read_image, home->gpu.write = write_image;
        home->gpu.context_failed = context_failed;
    }
    kernel_mutex_init(&home->lock);
    return home;
}

void host_gpu_home_free(HostGpuHome *home) {
    if (!home) return;
    host_gpu_home_settle(home);
    kernel_mutex_destroy(&home->lock);
    free(home->waiting.asks), free(home->waiting.bytes);
    free(home->running.asks), free(home->running.bytes);
    free(home);
}

const HostGpu *host_gpu_home_gpu(HostGpuHome *home) { return &home->gpu; }
