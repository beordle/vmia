// Present a guest pthread frame and TSD on a separate Darwin host pthread.
#include "vtrace.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/semaphore.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    AArch64ThreadState guest;
    const VtraceThreadEngine *engine;
    uint64_t entry;
    uint64_t workqueue_args[6];
    sigjmp_buf exit;
    uint64_t free_address;
    size_t free_size;
    semaphore_t join_semaphore;
    mach_port_t guest_port;
} VtracePthread;

static _Thread_local VtracePthread *current_pthread;

static _Noreturn void thread_setup_failed(const char *message) {
    fprintf(stderr, "vtrace_darwin: %s\n", message);
    _exit(125);
}

static void *enter_pthread(void *context) {
    VtracePthread *thread = context;
    current_pthread = thread;
    if (sigsetjmp(thread->exit, 0) == 0) thread->engine->run(&thread->guest, thread->entry);
    if (thread->engine->finish) thread->engine->finish();
    if (thread->free_address && thread->free_size)
        thread->engine->release_stack(thread->free_address, thread->free_size);
    if (thread->join_semaphore != MACH_PORT_NULL) semaphore_signal(thread->join_semaphore);
    if (thread->guest_port != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), thread->guest_port);
    current_pthread = NULL;
    munmap(thread, sizeof(*thread) + thread->engine->dispatch_stack_size);
    return NULL;
}

int vtrace_pthread_start(const uint64_t args[8], const VtraceThreadEngine *engine) {
    enum { GUEST_PTHREAD_CUSTOM = 0x01000000, GUEST_PTHREAD_TSD_SET = 0x10000000,
           GUEST_PTHREAD_SUSPENDED = 0x20000000 };
    uint32_t flags = (uint32_t)args[4];
    if (!(flags & GUEST_PTHREAD_CUSTOM) || !args[2] || !args[3] ||
        !g_vtrace.guest_tsd_offset || !g_vtrace.guest_mach_self_offset)
        return EINVAL;

    AArch64ThreadState initial = {0};
    AArch64ThreadState *state = &initial;
    state->saved_sp = args[2];
    state->tls = args[3] + g_vtrace.guest_tsd_offset;
    state->saved_x[0] = args[3];
    state->saved_x[2] = args[0];
    state->saved_x[3] = args[1];
    state->saved_x[4] = args[2];
    state->saved_x[5] = (flags | GUEST_PTHREAD_TSD_SET) & ~GUEST_PTHREAD_SUSPENDED;
    return vtrace_pthread_launch(state, g_vtrace.guest_bsdthread_start,
                                flags & GUEST_PTHREAD_SUSPENDED, engine);
}

int vtrace_pthread_launch(AArch64ThreadState *initial, uint64_t pc, int suspended,
                         const VtraceThreadEngine *engine) {
    const size_t size = sizeof(VtracePthread) + engine->dispatch_stack_size;
    VtracePthread *thread = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (thread == MAP_FAILED) return errno;
    thread->entry = pc;
    thread->engine = engine;
    AArch64ThreadState *state = &thread->guest;
    *state = *initial;
    if (engine->dispatch_stack_size)
        state->dispatch_sp = (void *)(((uintptr_t)thread + size) & ~(uintptr_t)15);
    // Keep the native TSD usable from the syscall dispatcher and give the guest its own TSD.
    // The new pthread cannot enter the guest until its Mach port has been installed there.
    pthread_t host;
    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);
    if (!error) {
        error = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        if (!error) error = pthread_create_suspended_np(&host, &attributes, enter_pthread, thread);
        pthread_attr_destroy(&attributes);
    }
    if (error) {
        munmap(thread, size);
        return error;
    }
    thread_t port = pthread_mach_thread_np(host);
    if (mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS)
        thread_setup_failed("cannot acquire the guest pthread port");
    state->saved_x[1] = port;
    if (pc == g_vtrace.guest_wqthread_start)
        memcpy(thread->workqueue_args, state->saved_x, sizeof(thread->workqueue_args));
    uint64_t *guest_port = (void *)(uintptr_t)(state->tls + g_vtrace.guest_mach_self_offset);
    *guest_port = port;
    if (!suspended && thread_resume(port) != KERN_SUCCESS)
        thread_setup_failed("cannot start the native pthread");
    return 0;
}

int vtrace_pthread_restart_workqueue(void) {
    VtracePthread *thread = current_pthread;
    if (!thread || thread->entry != g_vtrace.guest_wqthread_start) return EINVAL;
    AArch64ThreadState *state = &thread->guest;
    // Restore the entry frame to ask guest libpthread to run its normal worker cleanup.
    state->saved_sp = thread->workqueue_args[0];
    memcpy(state->saved_x, thread->workqueue_args, sizeof(thread->workqueue_args));
    state->saved_x[4] |= 0x20000; // WQ_FLAG_THREAD_REUSE
    state->saved_x[5] = UINT64_MAX; // WORKQ_EXIT_THREAD_NKEVENT
    thread->engine->run(state, thread->entry);
    thread_setup_failed("workqueue exit returned");
}

int vtrace_pthread_workqueue_id(uint64_t *id) {
    VtracePthread *thread = current_pthread;
    if (!thread || thread->entry != g_vtrace.guest_wqthread_start) return EINVAL;
    uint64_t *args = thread->workqueue_args;
    *id = (args[4] & 0x400000) ? *((uint64_t *)(uintptr_t)args[3] - 1) : 0;
    return 0;
}

void vtrace_pthread_finish(const uint64_t args[8]) {
    VtracePthread *thread = current_pthread;
    if (!thread) return;
    thread->free_address = args[0];
    thread->free_size = args[1];
    thread->guest_port = (mach_port_t)args[2];
    thread->join_semaphore = (semaphore_t)args[3];
    siglongjmp(thread->exit, 1);
}
