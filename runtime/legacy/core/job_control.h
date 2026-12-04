#ifndef ELF_RUNTIME_JOB_CONTROL_H
#define ELF_RUNTIME_JOB_CONTROL_H

#include "proc.h"
#include <stdint.h>

typedef struct GuestProcess GuestProcess;
typedef struct GuestProcessGroup GuestProcessGroup;
typedef struct GuestSession GuestSession;

typedef struct {
    GuestProcess *processes;
    GuestProcessGroup *groups;
    GuestSession *sessions;
    uint64_t proc_boot_epoch_ns, retired_user_ns, retired_system_ns;
    uint64_t load_sample_ns;
    double load[3];
} GuestJobs;

enum GuestJobOperation {
    JOB_FORK, JOB_EXEC, JOB_GET_PARENT, JOB_GET_GROUP, JOB_GET_SESSION, JOB_SET_GROUP, JOB_SET_SESSION,
    JOB_TTY_OPEN, JOB_TTY_PEER, JOB_TTY_LOCK, JOB_TTY_ATTACH, JOB_TTY_DETACH,
    JOB_TTY_GET_GROUP, JOB_TTY_SET_GROUP, JOB_TTY_GET_SESSION, JOB_TTY_CURRENT, JOB_TTY_SET_SIZE,
    JOB_TTY_GET_MODE, JOB_TTY_SET_MODE, JOB_TTY_BYTES, JOB_TTY_IDENTIFY,
};

// Guest and host process identities are unique in their respective namespaces.
// Terminal identities are positive and never reused within the table. The
// instance serializes all operations on the table.
int guest_jobs_start(GuestJobs *jobs, int32_t pid, int32_t parent);
int guest_jobs_start_bound(GuestJobs *jobs, int32_t pid, int32_t parent, int32_t host_pid);
// Translate a worker identity from the host. Zero means the worker is unknown.
int32_t guest_jobs_guest_pid(const GuestJobs *jobs, int32_t host_pid);
void guest_jobs_exit(GuestJobs *jobs, int32_t pid);
void guest_jobs_destroy(GuestJobs *jobs);
void guest_jobs_hangup(GuestJobs *jobs, uint32_t terminal);
// The leader is a guest PID. The signal and sample callbacks receive host PIDs.
void guest_jobs_signal_foreground(GuestJobs *jobs, int32_t leader, int signal,
                                  int (*send_signal)(int32_t host_pid, int signal));
int guest_jobs_proc_identity(GuestJobs *jobs, int32_t pid, const KernelProcIdentity *identity, uint64_t version);
int guest_jobs_proc_task(GuestJobs *jobs, int32_t pid, int (*sample)(int32_t host_pid, KernelProcSample *),
                         KernelProcTask *task);
int guest_jobs_proc_summary(GuestJobs *jobs, int (*sample)(int32_t host_pid, KernelProcSample *),
                            KernelProcSummary *summary, int32_t **pids);
void guest_proc_update_load(double load[3], uint64_t *last_sample, KernelProcSummary *summary);
int guest_jobs_apply(GuestJobs *jobs, int32_t caller, enum GuestJobOperation operation,
                     int32_t target, uint32_t terminal, int32_t argument, int32_t *value);

#endif
