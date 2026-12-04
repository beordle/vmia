#ifndef ELF_RUNTIME_CORE_PROC_H
#define ELF_RUNTIME_CORE_PROC_H

#include <stdint.h>

enum { PROC_COMM_SIZE = 16, PROC_CMDLINE_SIZE = 256, PROC_TICK_NS = 10000000 };

typedef struct {
    uint64_t virtual_bytes;
    uint32_t uid, gid, cmdline_len;
    char comm[PROC_COMM_SIZE];
    char cmdline[PROC_CMDLINE_SIZE];
} KernelProcIdentity;

typedef struct {
    uint64_t start_epoch_ns, user_ns, system_ns, resident_bytes;
    uint32_t threads;
    char state;
} KernelProcSample;

typedef struct {
    int32_t pid, parent, group, session, foreground;
    uint64_t start_ns;
    KernelProcIdentity identity;
    KernelProcSample sample;
} KernelProcTask;

typedef struct {
    uint64_t boot_epoch_ns, elapsed_ns, memory_capacity_bytes, resident_bytes;
    uint64_t user_ns, system_ns;
    uint32_t cpus, processes, running;
    double load[3];
} KernelProcSummary;

#endif
