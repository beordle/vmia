#include "core/task/exec_hooks.h"

#include <string.h>

void exec_hooks_set(GuestMemory *memory, const ExecHooks *hooks, void *backend) {
    memory->exec = hooks;
    memory->exec_backend = hooks ? backend : NULL;
}

void exec_hooks_also(GuestMemory *memory, const ExecHooks *hooks, void *backend) {
    memory->exec_also = hooks;
    memory->exec_also_backend = hooks ? backend : NULL;
}

size_t exec_copy_out(const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                     const void *src, size_t size) {
    if (memory->exec && memory->exec->copy_out)
        return memory->exec->copy_out(memory->exec_backend, memory, region, dst, src, size);
    guest_memory_write(memory, dst.value, src, size);
    return size;
}
