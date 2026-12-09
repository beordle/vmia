#ifndef ELF_RUNTIME_HOST_LINUX_PROCESS_TABLE_H
#define ELF_RUNTIME_HOST_LINUX_PROCESS_TABLE_H

#include "core/instance/process_table.h"

#include <stdint.h>
#include <sys/types.h>

struct Instance;
struct KernelFiles;

typedef struct {
    struct Instance *instance;
    int64_t (*blocking_syscall)(struct KernelTask *task, long number, const uint64_t args[6]);
    // Optional: host child `host` ended with wait status `status`, told before the table hears of
    // it (the zygote answers the client of a process it started for vmia exec: host/linux/zygote.h).
    void (*ended)(struct Instance *instance, pid_t host, int status);
} LinuxProcessHost;

extern const KernelProcessTableHost linux_process_table_host;

// Starts the host child and publishes its host PID before the reaper can report it.
pid_t linux_process_fork(LinuxProcessHost *process_host, struct KernelFiles *files, struct KernelTask *task,
                         int32_t pid, uint64_t flags);

// Ensures the host child reaper thread is running (used after multi-process snapshot restore
// forks peer workers directly).
void linux_reaper_watch(LinuxProcessHost *process_host);

#endif
