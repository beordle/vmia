#include "core/task/exec_hooks.h"

#include <string.h>

static void no_invalidate(uint64_t start, size_t size) {
    (void)start;
    (void)size;
}

static void no_op(void) {}

static const ExecHooks no_hooks = {
    .invalidate = no_invalidate,
    .host_block = no_op,
    .host_unblock = no_op,
};

static const ExecHooks *current = &no_hooks;

void exec_hooks_set(const ExecHooks *hooks) {
    current = hooks ? hooks : &no_hooks;
}

const ExecHooks *exec_hooks(void) {
    return current;
}

size_t exec_copy_out(const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                     const void *src, size_t size) {
    if (current->copy_out) return current->copy_out(memory, region, dst, src, size);
    memcpy(guest_memory_data(memory, dst.value), src, size);
    return size;
}
