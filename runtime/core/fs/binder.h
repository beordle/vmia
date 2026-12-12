#ifndef VMIA_CORE_BINDER_H
#define VMIA_CORE_BINDER_H

#include "core/fs/fs.h"
#include "core/instance/binder_state.h"
#include <stddef.h>

extern const char *const kernel_binder_names[KERNEL_BINDER_DOMAINS];
void kernel_binder_stat(unsigned domain, KernelStat *out);
int kernel_binder_open(struct Instance *instance, unsigned domain, unsigned flags, KernelOpened *out);
// A bounded, shared, read-only trace snapshot. Caller frees the returned text.
char *kernel_binder_trace_render(struct Instance *instance, int events, size_t *length);

#endif
