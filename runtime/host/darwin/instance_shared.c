#include "instance_shared.h"
#include "core/util/debug_options.h"
#include "core/task/clock.h"
#include "host/posix/record_file.h"
#include "darwin_guest.h"
#include "instance_jobs.h"
#include "../posix/host_events.h"
#include "../posix/ipc.h"
#include "host/posix/errno_map.h"
#include "core/host_memory.h"
#include "core/net/dialer.h"
#include "personality/darwin/shared.h"

#include <pthread.h>
#include <errno.h>
#include <os/os_sync_wait_on_address.h>
#include <sched.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

// The broker channel is inherited by fork, and each call has its own reply socket.
static int broker_channel = -1;
static uint32_t death_epoch;

static int member_job(unsigned operation, pid_t target, JobReply *reply) {
    int file = -1;
    int error = instance_job_call(broker_channel, (JobRequest){.operation = operation, .target = target},
                                  -1, reply, &file);
    if (file >= 0) close(file);
    return error;
}

static int exit_job(unsigned operation, int32_t pid, int32_t host, uint64_t identity, JobReply *reply) {
    int file = -1;
    int error = instance_job_call(broker_channel, (JobRequest){.operation = operation, .target = pid,
                                 .argument = host, .exit_identity = identity}, -1, reply, &file);
    if (file >= 0) close(file);
    return error;
}

void darwin_instance_ack_exit(int32_t pid, int32_t host, uint64_t identity) {
    JobReply reply;
    (void)exit_job(JOB_INSTANCE_EXIT_ACK, pid, host, identity, &reply);
}

static int handle_call(unsigned operation, int64_t handle, int flag, int argument,
                       KernelBrokerReply *reply, int *file) {
    KernelBrokerRequest request = kernel_broker_request(operation, getpid(), handle);
    request.reserved = flag;
    if (ipc_call(broker_channel, &request, sizeof(request), argument, reply, sizeof(*reply), file))
        return -linux_errno_from_posix(errno);
    return reply->error;
}

// KERNEL_BROKER_DIAL: the supervisor connects the description through the instance's proxy.
static int dial(Instance *instance, KernelObjectId description, uint32_t serial, unsigned command, unsigned family,
                const KernelNetEndpoint *destination) {
    (void)instance;
    unsigned char message[sizeof(KernelBrokerRequest) + sizeof(KernelDialRequest)];
    size_t size;
    kernel_dial_request(description, serial, command, family, destination, getpid(), message, &size);
    KernelBrokerReply reply;
    int file = -1;
    if (ipc_call(broker_channel, message, size, -1, &reply, sizeof(reply), &file)) return -linux_errno_from_posix(errno);
    if (file >= 0) close(file);
    return reply.error;
}

static int hold_handle(Instance *instance, int64_t handle, int64_t *id) {
    (void)instance;
    KernelBrokerReply reply;
    int file = -1;
    int error = handle_call(KERNEL_BROKER_HOLD, handle, 0, (int)handle, &reply, &file);
    if (file >= 0) close(file);
    if (!error) *id = reply.handle;
    return error;
}

static int fetch_handle(Instance *instance, int64_t id, int release, int64_t *out) {
    (void)instance;
    KernelBrokerReply reply;
    int file = -1;
    int error = handle_call(KERNEL_BROKER_FETCH, id, release ? KERNEL_BROKER_FETCH_RELEASE : 0, -1, &reply, &file);
    if (error && file >= 0) close(file);
    if (error) return error;
    if (file < 0) return -LINUX_EIO;
    *out = file;
    return 0;
}

static int release_handle(Instance *instance, int64_t id) {
    (void)instance;
    KernelBrokerReply reply;
    int file = -1;
    int error = handle_call(KERNEL_BROKER_RELEASE, id, 0, -1, &reply, &file);
    if (file >= 0) close(file);
    return error;
}

static void yield(void) { sched_yield(); }

static int alive(void *context, int64_t host) {
    (void)context;
    if (host == getpid()) return 1;
    JobReply reply;
    if (!member_job(JOB_INSTANCE_HOST_MEMBER, (pid_t)host, &reply)) return reply.value != 0;
    return !kill((pid_t)host, 0) || errno != ESRCH;
}

// The end of host process `record` as the supervisor attests it (JOB_INSTANCE_EXIT): imported into
// the table by the guest parent's worker, whose threads and masks take its signal. 0 when done or
// still alive (EAGAIN); -1 when a death was imported (caller should re-scan in case children were
// reparented); positive errno on failure (ESRCH when the supervisor watches no end of it).
static int import_child_exit(KernelLocalInstance *local, const KernelPidRecord *record) {
    if (record->flags & KERNEL_PID_HOST_GONE) {
        darwin_instance_ack_exit(record->id, (int32_t)record->host, record->identity);
        return 0;
    }
    JobReply exit;
    int error = exit_job(JOB_INSTANCE_EXIT, record->id, (int32_t)record->host, record->identity, &exit);
    if (error) return error == EAGAIN ? 0 : error;
    // A pending death remains available after reparenting.
    if (record->parent && record->parent != local->processes.self) return 0;
    int status = exit.value;
    if (WIFSIGNALED(status)) status = (status & 0x80) | darwin_darwin_to_linux_sig(WTERMSIG(status));
    kernel_instance_process_gone(&local->instance, record->host, status, exit.child_times.user_ns,
                                 exit.child_times.system_ns);
    darwin_instance_ack_exit(record->id, (int32_t)record->host, record->identity);
    return -1;
}

static int import_exits(KernelLocalInstance *local, int force_reap);

// One thread imports at a time: what it found the epoch at, it records once it is done.
static pthread_mutex_t import_lock = PTHREAD_MUTEX_INITIALIZER;

void darwin_instance_shared_import(KernelLocalInstance *local) {
    (void)darwin_instance_shared_import_if_needed(local, 1);
}

int darwin_instance_shared_import_if_needed(KernelLocalInstance *local, int force_reap) {
    pthread_mutex_lock(&import_lock);
    int retry = import_exits(local, force_reap);
    pthread_mutex_unlock(&import_lock);
    return retry;
}

void darwin_instance_shared_before_fork(void) { pthread_mutex_lock(&import_lock); }

void darwin_instance_shared_after_fork_parent(void) { pthread_mutex_unlock(&import_lock); }

void darwin_instance_shared_forked(void) {
    memset(&import_lock, 0, sizeof(import_lock));
    pthread_mutex_init(&import_lock, NULL);
}

static int import_exits(KernelLocalInstance *local, int force_reap) {
    uint32_t target_epoch = local->shared
        ? atomic_load_explicit(&local->shared->death_epoch, memory_order_acquire)
        : 0;
    if (!local->shared || target_epoch == death_epoch) {
        if (!force_reap) return 0;
        JobReply reply;
        if (member_job(JOB_INSTANCE_DEATH_EPOCH, 0, &reply)) return 0;
        target_epoch = (uint32_t)reply.value;
        if (target_epoch == death_epoch) return 0;
    }
    int retry = 0;
    for (int pass = 0; pass < 4; ++pass) {
        int32_t ids[32], after = 0;
        int count, imported = 0;
        while ((count = kernel_ptable_list(&local->processes, after, 0, ids, 32)) > 0) {
            for (int i = 0; i < count; ++i) {
                if (ids[i] == local->processes.self) continue;
                KernelPidRecord record;
                // A process of this host process (a vfork child on one of its threads, or one it runs
                // beside its own: refactor/22-single-process.md, section 15) ends in it, not as a host
                // process the supervisor watches.
                if (kernel_ptable_get(&local->processes, ids[i], &record) || !record.host || record.host == getpid())
                    continue;
                if (record.parent && record.parent != local->processes.self) continue;
                int error = import_child_exit(local, &record);
                if (error < 0) {
                    imported = 1;
                } else if (error == ESRCH) {
                    // Not watched: gone once the supervisor no longer has it.
                    JobReply member;
                    error = member_job(JOB_INSTANCE_HOST_MEMBER, (int32_t)record.host, &member);
                    if (!error && !member.value) {
                        darwin_instance_shared_exited(local, (int32_t)record.host, 0);
                        imported = 1;
                    } else if (error) {
                        retry = 1;
                    }
                } else if (error) {
                    retry = 1;
                }
            }
            after = ids[count - 1];
        }
        if (!imported) break;
    }
    if (!retry) death_epoch = target_epoch;
    return retry ? 1 : 0;
}

// The relay publishes native readiness and imports the ends the supervisor's kqueue attests.
// The supervisor never follows data from the instance mapping.
static int service_instance(void *context) {
    KernelLocalInstance *local = context;
    int child_ms = darwin_guest_service_children();
    int poll_ms = kernel_host_ready_sample(&local->host_ready);
    if (child_ms >= 0 && (poll_ms < 0 || child_ms < poll_ms)) poll_ms = child_ms;
    return poll_ms >= 0 && poll_ms < 250 ? poll_ms : 250;
}

static void wait_word_ns(void *context, _Atomic uint32_t *word, uint32_t seen, int64_t duration) {
    (void)context;
    if (!duration || atomic_load(word) != seen) return;
    if (__builtin_available(macOS 14.4, *)) {
        if (duration < 0)
            os_sync_wait_on_address(word, seen, sizeof(*word), OS_SYNC_WAIT_ON_ADDRESS_SHARED);
        else
            os_sync_wait_on_address_with_timeout(word, seen, sizeof(*word), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
                                                OS_CLOCK_MACH_ABSOLUTE_TIME, (uint64_t)duration);
    } else {
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
}

void darwin_instance_wait_word(_Atomic uint32_t *word, uint32_t seen, int timeout_ms) {
    wait_word_ns(NULL, word, seen, (int64_t)timeout_ms * 1000000);
}

static void wait_word(void *context, _Atomic uint32_t *word, uint32_t seen, int timeout_ms) {
    (void)context;
    darwin_instance_wait_word(word, seen, timeout_ms);
}

static void wake_word(void *context, int64_t host, _Atomic uint32_t *word) {
    (void)context;
    (void)host;
    if (__builtin_available(macOS 14.4, *))
        os_sync_wake_by_address_all(word, sizeof(*word), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}

static void *run_relay(void *argument) {
    const KernelWakeThread *start = argument;
    start->run(start->argument);
    return NULL;
}

static int relay_thread(void *context, const KernelWakeThread *start) {
    (void)context;
    pthread_t thread;
    int error = darwin_guest_create_host_thread(&thread, run_relay, (void *)start);
    InstanceJobs *jobs = darwin_guest_local_jobs();
    if (!error && jobs) jobs->local_relay = thread;
    else if (!error) pthread_detach(thread);
    return -linux_errno_from_posix(error);
}

static const KernelWakeHost wake_host = {
    .wait = wait_word, .wake = wake_word, .thread = relay_thread, .wait_ns = wait_word_ns,
};

// The table holds the signal (core/instance/process_table.h, notify): this wakes the waits, and
// the recipient's relay for a SIGCHLD in the child mailbox.
static void notify_parent(void *context, const KernelPidNotice *notice) {
    KernelLocalInstance *local = context;
    int remote = notice->channel && notice->pid > 0 && notice->pid != local->processes.self;
    if (remote && kernel_wake_channel_notify(&local->wake, notice->pid, notice->channel)) return;
    wake_word(context, notice->host, notice->events);
    // M:N guest threads can be parked on this word; their host workers are
    // polling the scheduler, not sleeping in os_sync_wait_on_address.
    kernel_wake_ring_host(&local->wake, notice->host);
    if (notice->mailbox) kernel_wake_notify(&local->wake, &local->shared->events.host_requests, GUEST_EVENT_IN);
    else if (remote)
        kernel_wake_ring_pid(&local->wake, notice->pid);
}

static void notify_lifecycle(void *context) {
    KernelLocalInstance *local = context;
    kernel_wake_notify(&local->wake, &local->shared->events.host_requests, GUEST_EVENT_IN);
}

static int wait_children(void *context, KernelTask *task, _Atomic uint32_t *events, uint32_t seen) {
    (void)context;
    return darwin_guest_wait_children(task, events, seen);
}

static void collect_children(void *context) {
    (void)context;
    darwin_guest_collect_children();
}

static void receive_children(void *context) {
    (void)context;
    darwin_guest_receive_child_signals();
}

static const KernelProcessTableHost process_host = {
    .child_signal_mailbox = 1, .yield = yield, .alive = alive, .wait = wait_children,
    .collect = collect_children, .notify = notify_parent, .lifecycle = notify_lifecycle,
    .receive = receive_children,
};

void darwin_instance_shared_detach(KernelLocalInstance *local) {
    InstanceJobs *jobs = darwin_guest_local_jobs();
    KernelInstanceShared *shared = local->shared;
    kernel_local_instance_destroy(local);
    if (!jobs->local_shared) host_memory_unmap(shared, KERNEL_DARWIN_INSTANCE_BYTES);
    local->shared = NULL;
}

int darwin_instance_shared_attach(KernelLocalInstance *local, int broker) {
    JobReply reply;
    int file = -1;
    int error = instance_job_call(broker, (JobRequest){.operation = JOB_INSTANCE_SHARE}, -1, &reply, &file);
    if (error) return -linux_errno_from_posix(error);
    InstanceJobs *jobs = darwin_guest_local_jobs();
    KernelInstanceShared *shared = jobs ? jobs->local_shared : NULL;
    if (file >= 0) {
        if (!shared) shared = host_memory_map(file, KERNEL_DARWIN_INSTANCE_BYTES);
        close(file);
    } else if (!shared) return -LINUX_EIO;
    if (!shared) return -LINUX_ENOMEM;
    broker_channel = broker;
    error = kernel_local_instance_init(local, shared, 0, &process_host, &wake_host, local);
    if (error) {
        if (!jobs || !jobs->local_shared) host_memory_unmap(shared, KERNEL_DARWIN_INSTANCE_BYTES);
        return error;
    }
    kernel_darwin_instance_attach(local);
    local->processes.lock_host = getpid();
    int32_t pid = reply.value;
    int restoring = reply.restoring;
    if (!restoring && debug_option("boot-clock") && !kernel_clock_published(&shared->clock)) {
        // One origin for PID 1 and later exec workers. A fork inherits it. Not in a restored
        // instance, whose clock the restore set and the exec worker took (kernel_clock_join).
        kernel_ptable_lock_word(&local->processes, &shared->power.lock);
        if (!shared->boot_mono_ns) {
            int64_t t[2];
            shared->boot_mono_ns = host_clock_monotonic_ns();
            shared->boot_continuous_ns = host_clock_sample(KERNEL_CLOCK_BOOTTIME, 0, t)
                ? shared->boot_mono_ns : t[0] * INT64_C(1000000000) + t[1];
        }
        kernel_clock_start(shared->boot_mono_ns, shared->boot_continuous_ns);
        kernel_ptable_unlock_word(&shared->power.lock);
    }
    if (reply.recording) {
        int fd = -1;
        error = instance_job_call(broker, (JobRequest){.operation = JOB_RECORDING}, -1, &reply, &fd);
        if (!error && fd >= 0) local->instance.record = record_file_map(fd);
        if (fd >= 0) close(fd);
        if (!local->instance.record) {
            kernel_local_instance_destroy(local);
            if (!jobs || !jobs->local_shared) host_memory_unmap(shared, KERNEL_DARWIN_INSTANCE_BYTES);
            return -LINUX_EIO;
        }
    }
    error = kernel_ptable_add_process(&local->processes, pid, 0, 17, local->processes.lock_host, 0, NULL);
    if (error == -LINUX_EEXIST && restoring)
        error = kernel_ptable_set_host(&local->processes, pid, local->processes.lock_host, 0);
    if (error < 0) {
        if (local->instance.record) host_memory_unmap(local->instance.record, sizeof(*local->instance.record));
        kernel_local_instance_destroy(local);
        if (!jobs || !jobs->local_shared) host_memory_unmap(shared, KERNEL_DARWIN_INSTANCE_BYTES);
        return error;
    }
    local->processes.self = pid;
    local->instance.hold_handle = hold_handle;
    local->instance.fetch_handle = fetch_handle;
    local->instance.release_handle = release_handle;
    local->instance.dial = dial;
    kernel_host_ready_set_poll(&local->host_ready, host_events_poll_ready);
    kernel_host_ready_set_poll_many(&local->host_ready, host_events_poll_ready_many);
    kernel_wake_set_service(&local->wake, &shared->events.host_requests, service_instance, local);
    return 0;
}

void darwin_instance_shared_exited(KernelLocalInstance *local, int32_t host, int status) {
    kernel_instance_process_gone(&local->instance, host, status, 0, 0);
}

int darwin_instance_gpu_connect(void) {
    if (broker_channel < 0) return DARWIN_GPU_STANDALONE;
    // Keep both ends alive until the supervisor acknowledges the server end.
    // The reply carries no socket, so descriptor transfers are never nested.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -1;
    JobReply reply;
    int file = -1;
    int error = fcntl(pair[0], F_SETFD, FD_CLOEXEC) || fcntl(pair[1], F_SETFD, FD_CLOEXEC) ||
        instance_job_call(broker_channel, (JobRequest){.operation = JOB_GPU_CONNECT}, pair[1], &reply, &file);
    close(pair[1]);
    if (file >= 0) close(file);
    if (error || file >= 0 || reply.value != 0) {
        close(pair[0]);
        return -1;
    }
    return pair[0];
}
