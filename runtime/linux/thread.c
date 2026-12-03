// The per-thread block shared by the Linux engines (linux/engine.h).

#include "engine.h"
#include "../core/errno_map.h"

#include <stdlib.h>

enum { SIGNAL_STACK_BYTES = 256 * 1024 };

static __thread LinuxGuestThread *current;

int linux_thread_prepare(LinuxGuestThread *thread) {
    thread->self = thread;
    current = thread;
    if (thread->signal_stack.ss_sp) return 0; // prepared by an engine that then could not attach
    // Signals that arrive in guest code must not run on the guest's stack.
    void *stack = malloc(SIGNAL_STACK_BYTES);
    if (!stack) return -LINUX_ENOMEM;
    thread->signal_stack = (stack_t){.ss_sp = stack, .ss_size = SIGNAL_STACK_BYTES};
    if (sigaltstack(&thread->signal_stack, NULL)) {
        free(stack);
        current = NULL;
        return -LINUX_ENOMEM;
    }
    return 0;
}

void linux_thread_release(LinuxGuestThread *thread) {
    if (!thread->signal_stack.ss_sp) return; // never prepared
    stack_t off = {.ss_flags = SS_DISABLE};
    sigaltstack(&off, NULL);
    free(thread->signal_stack.ss_sp);
    thread->signal_stack = (stack_t){0};
    if (current == thread) current = NULL;
}

LinuxGuestThread *linux_thread_current(void) { return current; }
