#ifndef VMIA_MEMORY_USAGE_H
#define VMIA_MEMORY_USAGE_H

#include "core/instance/process_table.h"

struct KernelProcess;
struct KernelTask;

// Materialize the memory fields for a reader of meminfo or sysinfo.
int kernel_memory_usage(struct KernelTask *task, KernelUsageSample *sample);

// Called in the owner under its mm lock. The reply fits one remote transfer
// block, regardless of the address space size.
int kernel_memory_report(struct KernelProcess *process, uint64_t identity, uint64_t skip,
                         void *output, size_t *size);

#endif
