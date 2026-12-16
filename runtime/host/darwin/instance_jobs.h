#ifndef ELF_RUNTIME_INSTANCE_JOBS_H
#define ELF_RUNTIME_INSTANCE_JOBS_H

#include "core/instance/process_table.h"
#include "core/instance/instance.h"
#include "core/instance/broker.h"
#include "core/net/dialer.h"
#include "instance_control.h"
#include "serial.h"
#include "tty_mode.h"
#include "vp_store.h"
#include <sys/types.h>
#include <pthread.h>

enum { INSTANCE_JOB_MAGIC = 0x33464c45 };
// What a worker asks the supervisor (JobRequest.operation): what the sandboxed worker cannot do
// itself. The guest's process groups, sessions and controlling terminals are the instance's
// process table's, which the workers keep (core/task/sys_process.h, "Terminals").
enum DarwinJobOperation {
    JOB_FORK = 1,     // a host child of the sender (target) is guest process `argument`: watch its end
    JOB_TTY_SET_STREAM_MODE,
    JOB_INSTANCE_SHARE, JOB_INSTANCE_MEMBER, JOB_INSTANCE_DEATH_EPOCH,
    JOB_SERIAL_LIST, JOB_SERIAL_OPEN, JOB_SERIAL_IDENTIFY, JOB_SERIAL_CONTROL, JOB_CHECKPOINT_RESTORED,
    JOB_CHECKPOINT_REJECTED, JOB_INSTANCE_HOST_MEMBER, JOB_WAIT_USAGE,
    JOB_INSTANCE_EXIT, JOB_INSTANCE_EXIT_ACK,
    JOB_GPU_CONNECT, JOB_RECORDING,
};
enum { JOB_FORK_INHERIT_PARENT = 1 };

typedef struct {
    uint64_t user_ns, system_ns;
} DarwinChildCpuTimes;

typedef struct {
    uint32_t magic, operation;
    union { uint32_t serial_port, fork_options; };
    int32_t target, argument;
    uint64_t exit_identity; // a shared process allocation to observe, for JOB_FORK and JOB_INSTANCE_EXIT
    LinuxTermios mode;
} JobRequest;

typedef struct {
    int error;
    int32_t value;
    union {
        LinuxTermios mode;
        uint64_t serial_ports;
        struct { int recording, restoring; };
        DarwinChildCpuTimes child_times;
    };
} JobReply;

typedef struct InstanceDials InstanceDials;
typedef struct InstanceExitWatch InstanceExitWatch;
// The supervisor's part of an instance: which host processes are its members, by their guest pids,
// in a process table of its own (core/instance/process_table.h), which only it reads and writes:
// the trusted side never follows the instance's shared memory. With that, the handles it holds,
// and the ends of members it watches.
typedef struct InstanceJobs {
    KernelPidTable *records;
    KernelProcessTable table;
    DarwinVPStore vp_store; // supervisor only, borrowed upper for boot-darwin
    int events;
    int (*start_gpu_server)(int fd); // Optional local Metal service supplied by the macOS launcher.
    int gpu_channel; // borrowed from the private supervisor, zero for a local service
    unsigned calendar_port[2]; // distinct receive rights for CHANGE and SET
    int stop_signal; // standalone supervisor only
    int record_fd;
    struct KernelRecording *history; // borrowed by the supervisor loop only
    int shared_fd; // the supervisor holds the backing, with no writable mapping of the shared tables after formatting
    KernelInstanceShared *local_shared; // owned anonymous backing for an in-process service
    const KernelInstanceShared *shared_ro; // read-only mapping for fast serial checks without mmap/munmap churn
    _Atomic uint32_t *death_epoch_shared; // first shared page word updated monotonically on exit
    size_t death_epoch_map_size;
    pthread_t local_relay; // joined by the worker before the service releases the mapping
    KernelBrokerHolds *holds;
    InstanceExitWatch *exit_watches;
    unsigned exit_watch_count;
    uint32_t death_epoch;
    int32_t restoring;
    int started; // the initial process received the instance's PID 1
    const HostSerialConfig *serial;
    InstanceDials *dials; // the connections it makes through the proxy; NULL: it does not dial
} InstanceJobs;

// ---- The supervisor's dials (core/net/dialer.h) -----------------------------------------------------
// The supervisor makes the instance's proxied connections, as the Linux and Windows brokers do
// (refactor/10-network.md, "Who makes a proxied connection"), with the proxy of its own egress
// setting (instance_jobs_init; the macOS supervisor's is the run's --egress). It keeps a connection it made as a hold, which the members fetch
// (KernelSocketDial.hold), and publishes the result in the description's
// state through a mapping of the instance it makes for that and lets go of, as the camera's state
// is set (instance_jobs_camera).

// A KERNEL_BROKER_DIAL message of `size` bytes, answered on `reply`.
void instance_jobs_dial(InstanceJobs *jobs, const void *message, size_t size, int reply);
// What the dials wait for (into `out`, at most `capacity`), and a step of the one on `socket` once
// it is ready.
size_t instance_jobs_dial_waits(InstanceJobs *jobs, KernelDialerWait *out, size_t capacity);
void instance_jobs_dial_step(InstanceJobs *jobs, uintptr_t socket);

// `egress` is the instance's egress setting (core/net/egress.h), whose proxy the service dials through;
// NULL: no proxy.
int instance_jobs_init(InstanceJobs *instance, const char *egress);
int instance_jobs_configure_darwin(InstanceJobs *instance, int boot_darwin, int external_darwin_root,
                                   unsigned sandbox_schema, int upper_fd, const uint8_t *vp_key);
void instance_jobs_destroy(InstanceJobs *instance);
void instance_jobs_reap(InstanceJobs *instance);
int instance_jobs_start(InstanceJobs *instance, pid_t host, int32_t guest);
int instance_jobs_camera(InstanceJobs *instance, int present);
void instance_jobs_pointer(InstanceJobs *instance, uint32_t x, uint32_t y, uint32_t buttons);
void instance_jobs_keyboard(InstanceJobs *instance, uint64_t report);
void instance_jobs_hid_event(InstanceJobs *instance, uint32_t kind, uint32_t flags, int32_t x, int32_t y, int32_t z);
void instance_jobs_clipboard_set(InstanceJobs *instance, const char *utf8, uint32_t length);
int instance_jobs_clipboard_get(InstanceJobs *instance, uint64_t previous, DarwinInstanceClipboardReply *reply,
                                char *buf, size_t cap);
int instance_jobs_open_url_get(InstanceJobs *instance, uint64_t previous, DarwinInstanceOpenUrlReply *reply,
                               char *buf, size_t cap);
void instance_jobs_display_resize(InstanceJobs *instance, uint32_t width, uint32_t height, uint32_t scale);
int instance_jobs_display_frame(InstanceJobs *instance, uint64_t previous, DarwinInstanceFrame *frame, int *file);
void instance_jobs_serve(InstanceJobs *instance, const JobRequest *request, int reply, int argument);
void instance_jobs_broker(InstanceJobs *instance, const KernelBrokerRequest *request, int reply, int argument);
int instance_job_call(int broker, JobRequest request, int argument, JobReply *reply, int *file);
int darwin_child_cpu_times(int broker, pid_t child, DarwinChildCpuTimes *times);

#endif
