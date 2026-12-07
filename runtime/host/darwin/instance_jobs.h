#ifndef ELF_RUNTIME_INSTANCE_JOBS_H
#define ELF_RUNTIME_INSTANCE_JOBS_H

#include "core/instance/process_table.h"
#include "core/instance/broker.h"
#include "instance_control.h"
#include "serial.h"
#include "tty_mode.h"
#include <sys/types.h>

enum {
    INSTANCE_JOB_MAGIC = 0x32464c45, JOB_TTY_SET_STREAM_MODE = JOB_TTY_IDENTIFY + 1,
    JOB_INSTANCE_SHARE, JOB_INSTANCE_MEMBER, JOB_INSTANCE_DEATH_EPOCH,
    JOB_SERIAL_LIST, JOB_SERIAL_OPEN, JOB_SERIAL_IDENTIFY, JOB_SERIAL_CONTROL, JOB_CHECKPOINT_RESTORED,
    JOB_CHECKPOINT_REJECTED, JOB_INSTANCE_HOST_MEMBER, JOB_WAIT_USAGE,
    JOB_INSTANCE_EXIT, JOB_INSTANCE_EXIT_ACK,
};
enum { JOB_FORK_INHERIT_PARENT = 1 };

typedef struct {
    uint64_t user_ns, system_ns;
} DarwinChildCpuTimes;

typedef struct {
    uint32_t magic, operation;
    union { uint32_t terminal, serial_port, fork_options; };
    int32_t target, argument;
    uint64_t exit_identity; // a shared process allocation to observe, for JOB_FORK and JOB_INSTANCE_EXIT
    union {
        uint16_t window[4];
        LinuxTermios mode;
    };
} JobRequest;

typedef struct {
    int error;
    int32_t value;
    union {
        LinuxTermios mode;
        uint64_t serial_ports;
        DarwinChildCpuTimes child_times;
    };
} JobReply;

typedef struct InstancePty InstancePty;
typedef struct InstanceGuardedHold InstanceGuardedHold;
typedef struct InstanceExitWatch InstanceExitWatch;
// The supervisor's part of an instance: its processes' groups, sessions and controlling terminals
// in a process table of its own (core/instance/process_table.h), which only it reads and writes. The
// table records both a logical guest PID and the process that currently runs it.
typedef struct InstanceJobs {
    KernelPidTable *records;
    KernelProcessTable table;
    InstancePty *terminals;
    uint32_t next_terminal;
    int events;
    int shared_fd; // the supervisor holds the backing, with no writable mapping after formatting
    KernelBrokerHolds *holds;
    InstanceGuardedHold *guarded_holds;
    InstanceExitWatch *exit_watches;
    unsigned exit_watch_count;
    uint32_t death_epoch;
    int32_t restoring;
    int restored;
    int capture_rejected;
    const DarwinSerialConfig *serial;
} InstanceJobs;

int instance_jobs_init(InstanceJobs *instance, int boot_darwin, int external_darwin_root, unsigned sandbox_schema);
void instance_jobs_destroy(InstanceJobs *instance);
void instance_jobs_reap(InstanceJobs *instance);
int instance_jobs_start(InstanceJobs *instance, pid_t host, int32_t guest);
int instance_jobs_camera(InstanceJobs *instance, int present);
void instance_jobs_pointer(InstanceJobs *instance, uint32_t x, uint32_t y, uint32_t buttons);
int instance_jobs_display_frame(InstanceJobs *instance, uint64_t previous, DarwinInstanceFrame *frame, int *file);
void instance_jobs_serve(InstanceJobs *instance, const JobRequest *request, int reply, int argument);
void instance_jobs_broker(InstanceJobs *instance, const KernelBrokerRequest *request, int reply, int argument);
int instance_job_call(int broker, JobRequest request, int argument, JobReply *reply, int *file);
int darwin_child_cpu_times(int broker, pid_t child, DarwinChildCpuTimes *times);

#endif
