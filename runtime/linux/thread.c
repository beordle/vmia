// The per-thread block shared by the Linux engines (linux/engine.h).

#include "engine.h"
#include "../core/errno_map.h"

#include <stdlib.h>

enum { SIGNAL_STACK_BYTES = 256 * 1024 };

static __thread LinuxGuestThread *current;

int linux_thread_prepare(LinuxGuestThread *thread, uint64_t host_fs) {
    thread->host_fs = host_fs;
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

LinuxGuestThread *linux_thread_current(void) { return current; }
