// The queue of a GPU that one host thread has (host/common/gpu_home.h), under the device guests use
// (core/gpu/virtgpu.h): what waits is carried out in order, with the bytes it was asked with and the
// memory it names still there; a fence retires when its submission was carried out, failed ones too;
// and a thread that submits, waits and lets go of buffers while the home thread carries them out.

#include "check.h"
#include "core/gpu/virtgpu.h"
#include "core/host_memory.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "host/common/gpu_home.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

// ---- A backend that writes down what it is asked --------------------------------------------------

static _Thread_local int home_thread;
static _Atomic int wanted_count, retired_count;
static char asked[4096];
static uint64_t last_fence;
static int hold_fences; // the backend's own fences do not retire
static unsigned char *backings[64];

static void note(const char *format, unsigned a, unsigned b) {
    CHECK(home_thread);
    size_t used = strlen(asked);
    snprintf(asked + used, sizeof(asked) - used, format, a, b);
}
static int context_create(void *ctx, uint32_t context, uint32_t capset, const char *name) {
    (void)ctx, (void)capset;
    note("C%u%.0u ", context, 0);
    CHECK_EQ(strcmp(name, "one"), 0);
    return 0;
}
static void context_destroy(void *ctx, uint32_t context) { (void)ctx, note("c%u%.0u ", context, 0); }
static int resource_create(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size) {
    (void)ctx, (void)size;
    note("R%u:%u ", resource, info->width);
    backings[resource] = backing;
    return 0;
}
static void resource_destroy(void *ctx, uint32_t resource) { (void)ctx, note("r%u%.0u ", resource, 0); }
static void context_attach(void *ctx, uint32_t context, uint32_t resource) { (void)ctx, note("A%u:%u ", context, resource); }
static void context_detach(void *ctx, uint32_t context, uint32_t resource) { (void)ctx, note("a%u:%u ", context, resource); }
static int submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    (void)ctx, (void)context;
    note("S%u:%u ", size, size ? *(const unsigned char *)commands : 0);
    if (size == 13) return -LINUX_EINVAL;
    last_fence = fence;
    return 0;
}
static int transfer(void *ctx, uint32_t context, uint32_t resource, int to_host, uint32_t level, const HostGpuBox *box,
                    uint64_t offset, uint32_t stride, uint32_t layer_stride) {
    (void)ctx, (void)context, (void)to_host, (void)level, (void)box, (void)offset, (void)stride, (void)layer_stride;
    note("t%u%.0u ", resource, 0);
    return 0;
}
static uint64_t retired(void *ctx) {
    (void)ctx;
    CHECK(home_thread);
    return hold_fences ? 0 : last_fence;
}

static int at_home(void) { return home_thread; }
static void wanted(void) { ++wanted_count; }
static void fence_retired(void *context) {
    CHECK(context == &last_fence);
    ++retired_count;
}
static void then_note(void *of) { note("T%u%.0u ", *(unsigned *)of, 0); }

static const HostGpu recorder = {
    .context_create = context_create, .context_destroy = context_destroy, .resource_create = resource_create,
    .resource_destroy = resource_destroy, .context_attach = context_attach, .context_detach = context_detach,
    .transfer = transfer, .submit = submit, .retired = retired,
};
static const HostGpuHomeThread thread = {
    .at_home = at_home, .wanted = wanted, .retired = fence_retired, .context = &last_fence,
};

static void test_order(void) {
    HostGpuHome *home = host_gpu_home_new(&recorder, &thread);
    CHECK(home != NULL);
    const HostGpu *gpu = host_gpu_home_gpu(home);
    unsigned char commands[200000];
    memset(commands, 7, sizeof(commands));
    unsigned done = 5;

    home_thread = 0;
    CHECK_EQ(gpu->context_create(gpu->ctx, 1, 0, "one"), 0);
    CHECK_EQ(gpu->resource_create(gpu->ctx, 3, &(HostGpuResource){.width = 64}, commands, 4096), 0);
    gpu->context_attach(gpu->ctx, 1, 3);
    CHECK_EQ(atomic_load(&wanted_count), 0); // of no use before something is drawn with them
    CHECK_EQ(gpu->submit(gpu->ctx, 1, commands, 8, 1), 0);
    commands[0] = 9; // the first has its bytes already
    CHECK_EQ(gpu->submit(gpu->ctx, 1, commands, sizeof(commands), 2), 0); // more than there was room for
    CHECK_EQ(gpu->submit(gpu->ctx, 1, NULL, 0, 3), 0);
    CHECK_EQ(atomic_load(&wanted_count), 3);
    gpu->context_detach(gpu->ctx, 1, 3);
    gpu->resource_destroy(gpu->ctx, 3);
    gpu->after(gpu->ctx, then_note, &done);
    CHECK_EQ(gpu->resource_create(gpu->ctx, 3, &(HostGpuResource){.width = 65}, commands, 4096), 0); // its number again
    CHECK_EQ(gpu->retired(gpu->ctx), 0);
    CHECK_EQ(asked[0], 0); // nothing was carried out here

    home_thread = 1;
    host_gpu_home_settle(home);
    CHECK_EQ(strcmp(asked, "C1 R3:64 A1:3 S8:7 S200000:9 S0:0 a1:3 r3 T5 R3:65 "), 0);
    CHECK_EQ(atomic_load(&retired_count), 1); // of three submissions at once
    home_thread = 0;
    CHECK_EQ(gpu->retired(gpu->ctx), 3);

    // At home it waits for the turn too: who asks is within a system call. What has an answer comes after it.
    asked[0] = 0;
    CHECK_EQ(gpu->submit(gpu->ctx, 1, commands, 4, 4), 0);
    home_thread = 1;
    CHECK_EQ(gpu->submit(gpu->ctx, 1, commands, 5, 5), 0);
    CHECK_EQ(host_gpu_home_after(home, then_note, &done), 0);
    CHECK_EQ(asked[0], 0);
    CHECK_EQ(gpu->retired(gpu->ctx), 3);
    CHECK_EQ(gpu->transfer(gpu->ctx, 1, 3, 1, 0, &(HostGpuBox){0}, 0, 0, 0), 0);
    CHECK_EQ(strcmp(asked, "S4:9 S5:9 T5 t3 "), 0);
    CHECK_EQ(gpu->retired(gpu->ctx), 5);

    // One that failed holds nobody, but not before what came ahead of it is done.
    hold_fences = 1;
    home_thread = 0;
    CHECK_EQ(gpu->submit(gpu->ctx, 1, commands, 4, 6), 0);
    CHECK_EQ(gpu->submit(gpu->ctx, 1, commands, 13, 7), 0);
    home_thread = 1;
    host_gpu_home_settle(home);
    home_thread = 0;
    CHECK_EQ(gpu->retired(gpu->ctx), 5);
    hold_fences = 0;
    home_thread = 1;
    int before = atomic_load(&retired_count);
    host_gpu_home_look(home); // the backend finished it by itself
    CHECK_EQ(atomic_load(&retired_count), before + 1);
    home_thread = 0;
    CHECK_EQ(gpu->retired(gpu->ctx), 7);

    // So much waits that who asks for more goes home.
    CHECK(!host_gpu_home_full(home));
    for (int i = 0; i < 1000 && !host_gpu_home_full(home); ++i)
        CHECK_EQ(gpu->submit(gpu->ctx, 1, commands, 4, 8 + (uint64_t)i), 0);
    CHECK(host_gpu_home_full(home));
    home_thread = 1;
    CHECK_EQ(gpu->submit(gpu->ctx, 1, commands, 4, 9000), 0); // carries out the others itself
    CHECK(!host_gpu_home_full(home));
    host_gpu_home_settle(home);
    CHECK_EQ(gpu->retired(gpu->ctx), 9000);

    // What waits when the GPU goes is carried out first.
    asked[0] = 0;
    home_thread = 0;
    gpu->resource_destroy(gpu->ctx, 3);
    gpu->after(gpu->ctx, then_note, &done);
    home_thread = 1;
    host_gpu_home_free(home);
    CHECK_EQ(strcmp(asked, "r3 T5 "), 0);
}

// ---- A guest's thread beside the home thread ------------------------------------------------------

enum { ROUNDS = 20000, SIZE = 4096 };

static _Atomic int over;
static uint64_t sum_seen; // the home thread's

// Commands: which resource, and what its backing holds now.
static int check_submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    (void)ctx, (void)context;
    const uint32_t *words = commands;
    CHECK_EQ(size, 8);
    const unsigned char *backing = backings[words[0]];
    if (backing[0] != (unsigned char)words[1] || backing[SIZE - 1] != (unsigned char)words[1])
        CHECK_EQ(backing[0], (unsigned char)words[1]);
    sum_seen += words[1];
    last_fence = fence;
    return 0;
}
static int check_create(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size) {
    (void)ctx, (void)info, (void)size;
    CHECK(!backings[resource]); // let go of before its number is given again
    backings[resource] = backing;
    return 0;
}
static void check_destroy(void *ctx, uint32_t resource) { (void)ctx, backings[resource] = NULL; }
static void nothing(void *ctx, uint32_t context, uint32_t resource) { (void)ctx, (void)context, (void)resource; }
static void not_counted(void *context) { (void)context; }

typedef struct { int64_t handle; unsigned char *view; } Backing;
static Backing old[ROUNDS];
static void let_go(void *of) {
    Backing *backing = of;
    memset(backing->view, 0xdd, SIZE); // who reads it later finds it so
    host_memory_unmap(backing->view, SIZE);
    host_memory_close(backing->handle);
}

static void *guest(void *of) {
    const HostGpu *gpu = of;
    uint64_t fence = 0;
    for (uint32_t i = 0; i < ROUNDS; ++i) {
        Backing *backing = &old[i];
        CHECK_EQ(host_memory_create(SIZE, &backing->handle), 0);
        backing->view = host_memory_map(backing->handle, SIZE);
        CHECK_EQ(host_memory_grow(backing->handle, backing->view, 0, SIZE), 0);
        uint32_t resource = 1 + i % 8, words[2] = {resource, i & 0xff};
        CHECK_EQ(gpu->resource_create(gpu->ctx, resource, &(HostGpuResource){.width = SIZE}, backing->view, SIZE), 0);
        memset(backing->view, (int)words[1], SIZE);
        CHECK_EQ(gpu->submit(gpu->ctx, 1, words, sizeof(words), ++fence), 0);
        if (i % 16 == 0) { // writes it again once the submission is done
            while (gpu->retired(gpu->ctx) < fence) sched_yield();
            words[1] = 0xaa;
            memset(backing->view, 0xaa, SIZE);
            CHECK_EQ(gpu->submit(gpu->ctx, 1, words, sizeof(words), ++fence), 0);
        }
        gpu->resource_destroy(gpu->ctx, resource);
        gpu->after(gpu->ctx, let_go, backing);
    }
    atomic_store(&over, 1);
    return NULL;
}

static void test_threads(void) {
    HostGpu backend = recorder;
    backend.submit = check_submit, backend.resource_create = check_create, backend.resource_destroy = check_destroy;
    backend.context_attach = backend.context_detach = nothing;
    HostGpuHomeThread quiet = thread;
    quiet.retired = not_counted;
    memset(backings, 0, sizeof(backings));
    last_fence = 0;
    HostGpuHome *home = host_gpu_home_new(&backend, &quiet);
    home_thread = 1;
    pthread_t other;
    CHECK_EQ(pthread_create(&other, NULL, guest, (void *)(uintptr_t)host_gpu_home_gpu(home)), 0);
    while (!atomic_load(&over)) {
        host_gpu_home_settle(home);
        sched_yield();
    }
    CHECK_EQ(pthread_join(other, NULL), 0);
    host_gpu_home_free(home);
    uint64_t sum = 0;
    for (uint32_t i = 0; i < ROUNDS; ++i) sum += (i & 0xff) + (i % 16 == 0 ? 0xaa : 0);
    CHECK_EQ(sum_seen, sum);
}

int main(void) {
    test_order();
    test_threads();
    return check_result();
}
