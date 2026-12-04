#ifndef ELF_RUNTIME_INSTANCE_JOBS_H
#define ELF_RUNTIME_INSTANCE_JOBS_H

#include "../core/job_control.h"
#include "tty_mode.h"
#include <sys/types.h>

enum {
    INSTANCE_JOB_MAGIC = 0x32464c45,
    JOB_TTY_SET_STREAM_MODE = JOB_TTY_IDENTIFY + 1,
    JOB_PROC_IDENTITY, JOB_PROC_SUMMARY, JOB_PROC_TASK,
};

typedef struct {
    uint32_t magic, operation, terminal;
    int32_t target, argument;
    uint64_t proc_version;
    union {
        uint16_t window[4];
        LinuxTermios mode;
        KernelProcIdentity identity;
    };
} JobRequest;

typedef struct {
    int error;
    int32_t value;
    union {
        LinuxTermios mode;
        KernelProcSummary summary;
        KernelProcTask task;
    };
} JobReply;

typedef struct InstancePty InstancePty;
typedef struct InstanceJobs {
    GuestJobs jobs;
    InstancePty *terminals;
    uint32_t next_terminal;
    int events;
    uint64_t start_ns, memory_capacity;
    uint32_t cpus;
} InstanceJobs;

int instance_jobs_init(InstanceJobs *instance);
void instance_jobs_destroy(InstanceJobs *instance);
void instance_jobs_reap(InstanceJobs *instance);
int instance_jobs_start(InstanceJobs *instance, pid_t pid);
void instance_jobs_signal_foreground(InstanceJobs *instance, pid_t host_leader, int signal);
int instance_jobs_attach_stdio(InstanceJobs *instance, pid_t pid, int slave, int lifetime);
void instance_jobs_serve(InstanceJobs *instance, const JobRequest *request, int reply, int argument);
int instance_job_call(int broker, JobRequest request, int argument, JobReply *reply, int *file);

#endif
