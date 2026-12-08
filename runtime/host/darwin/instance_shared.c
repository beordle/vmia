#include "instance_shared.h"
#include "darwin_guest.h"
#include "instance_jobs.h"
#include "../posix/host_events.h"
#include "../posix/ipc.h"
#include "host/posix/errno_map.h"
#include "core/host_memory.h"
#include "core/net/dialer.h"

#include <errno.h>
#include <os/os_sync_wait_on_address.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

// The broker channel is inherited by fork, and each call has its own reply socket.
static int broker_channel;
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

static int hold_guarded_handle(Instance *instance, int64_t handle, int64_t *id, int64_t *lifetime) {
    (void)instance;
    KernelBrokerReply reply;
    int file = -1;
    int error = handle_call(KERNEL_BROKER_HOLD_GUARDED, handle, 0, (int)handle, &reply, &file);
    if (error || file < 0) {
        if (file >= 0) close(file);
        return error ? error : -LINUX_EIO;
    }
    *id = reply.handle;
    *lifetime = file;
    return 0;
}

static int replace_guarded_handle(Instance *instance, int64_t id, int64_t handle) {
    (void)instance;
    KernelBrokerReply reply;
    int file = -1;
    int error = handle_call(KERNEL_BROKER_REPLACE_GUARDED, id, 0, (int)handle, &reply, &file);
    if (file >= 0) close(file);
    return error;
}

static int reap_guarded_handles(Instance *instance) {
    (void)instance;
    JobReply reply;
    // The supervisor drains lifetime events before servicing broker requests.
    return member_job(JOB_INSTANCE_DEATH_EPOCH, 0, &reply);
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

void darwin_instance_shared_import(KernelLocalInstance *local) {
    JobReply reply;
    if (member_job(JOB_INSTANCE_DEATH_EPOCH, 0, &reply) || (uint32_t)reply.value == death_epoch) return;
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
                    error = member_job(JOB_INSTANCE_MEMBER, ids[i], &member);
                    if (error == ESRCH) {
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
    if (!retry) death_epoch = (uint32_t)reply.value;
}

// The relay publishes native readiness and imports the ends the supervisor's kqueue attests.
// The supervisor never follows data from the instance mapping.
static int service_instance(void *context) {
    KernelLocalInstance *local = context;
    darwin_guest_service_children();
    int poll_ms = kernel_host_ready_sample(&local->host_ready);
    return poll_ms >= 0 && poll_ms < 250 ? poll_ms : 250;
}

void darwin_instance_wait_word(_Atomic uint32_t *word, uint32_t seen, int timeout_ms) {
    if (!timeout_ms || atomic_load(word) != seen) return;
    if (__builtin_available(macOS 14.4, *)) {
        if (timeout_ms < 0)
            os_sync_wait_on_address(word, seen, sizeof(*word), OS_SYNC_WAIT_ON_ADDRESS_SHARED);
        else
            os_sync_wait_on_address_with_timeout(word, seen, sizeof(*word), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
                                                OS_CLOCK_MACH_ABSOLUTE_TIME, (uint64_t)timeout_ms * 1000000);
    } else {
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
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
    if (!error) pthread_detach(thread);
    return -linux_errno_from_posix(error);
}

static const KernelWakeHost wake_host = {.wait = wait_word, .wake = wake_word, .thread = relay_thread};

// The table holds the signal (core/instance/process_table.h, notify): this wakes the waits, and
// the recipient's relay for a SIGCHLD in the child mailbox.
static void notify_parent(void *context, const KernelPidNotice *notice) {
    KernelLocalInstance *local = context;
    wake_word(context, notice->host, notice->events);
    if (notice->mailbox) kernel_wake_notify(&local->wake, &local->shared->events.host_requests, GUEST_EVENT_IN);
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

int darwin_instance_shared_attach(KernelLocalInstance *local, int broker) {
    JobReply reply;
    int file = -1;
    int error = instance_job_call(broker, (JobRequest){.operation = JOB_INSTANCE_SHARE}, -1, &reply, &file);
    if (error || file < 0) return error ? -linux_errno_from_posix(error) : -LINUX_EIO;
    KernelInstanceShared *shared = host_memory_map(file, sizeof(*shared));
    close(file);
    if (!shared) return -LINUX_ENOMEM;
    broker_channel = broker;
    error = kernel_local_instance_init(local, shared, 0, &process_host, &wake_host, local);
    if (error) {
        host_memory_unmap(shared, sizeof(*shared));
        return error;
    }
    int32_t pid = reply.value;
    local->processes.lock_host = getpid();
    error = kernel_ptable_add_process(&local->processes, pid, 0, 17, local->processes.lock_host, 0, NULL);
    if (error < 0) {
        kernel_local_instance_destroy(local);
        host_memory_unmap(shared, sizeof(*shared));
        return error;
    }
    local->processes.self = pid;
    local->instance.hold_handle = hold_handle;
    local->instance.fetch_handle = fetch_handle;
    local->instance.release_handle = release_handle;
    local->instance.hold_guarded_handle = hold_guarded_handle;
    local->instance.replace_guarded_handle = replace_guarded_handle;
    local->instance.reap_guarded_handles = reap_guarded_handles;
    local->instance.dial = dial;
    kernel_host_ready_set_poll(&local->host_ready, host_events_poll_ready);
    kernel_wake_set_service(&local->wake, &shared->events.host_requests, service_instance, local);
    return 0;
}

void darwin_instance_shared_exited(KernelLocalInstance *local, int32_t host, int status) {
    kernel_instance_process_gone(&local->instance, host, status, 0, 0);
}

