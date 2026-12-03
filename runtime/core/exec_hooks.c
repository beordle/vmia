#include "exec_hooks.h"

static void no_invalidate(uint64_t start, size_t size) {
    (void)start;
    (void)size;
}

static void no_op(void) {}

static int no_signal(void) { return 0; }

static const ExecHooks no_hooks = {
    .invalidate = no_invalidate,
    .host_block = no_op,
    .host_unblock = no_op,
    .thread_signal_pending = no_signal,
};

static const ExecHooks *current = &no_hooks;

void exec_hooks_set(const ExecHooks *hooks) {
    current = hooks ? hooks : &no_hooks;
}

const ExecHooks *exec_hooks(void) {
    return current;
}
