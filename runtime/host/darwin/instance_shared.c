#include "instance_shared.h"
#include "darwin_guest.h"
#include "instance_jobs.h"
#include "../posix/host_events.h"
#include "../posix/ipc.h"
#include "core/errno_map.h"
#include "core/host_memory.h"

#include <errno.h>
#include <os/os_sync_wait_on_address.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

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

static int handle_call(unsigned operation, int64_t handle, int flag, int argument,
                       KernelBrokerReply *reply, int *file) {
    KernelBrokerRequest request = kernel_broker_request(operation, getpid(), handle);
    request.reserved = flag;
    if (ipc_call(broker_channel, &request, sizeof(request), argument, reply, sizeof(*reply), file))
        return -linux_errno_from_posix(errno);
    return reply->error;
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

// The relay publishes native readiness and applies deaths attested by the supervisor's private
// kqueue. The supervisor never follows data from the instance mapping.
static int service_instance(void *context) {
    KernelLocalInstance *local = context;
    JobReply reply;
    if (!member_job(JOB_INSTANCE_DEATH_EPOCH, 0, &reply) && (uint32_t)reply.value != death_epoch) {
        int32_t ids[32], after = 0;
        int count;
        int retry = 0;
        while ((count = kernel_ptable_list(&local->processes, after, 0, ids, 32)) > 0) {
            for (int i = 0; i < count; ++i) {
                if (ids[i] == local->processes.self) continue;
                KernelPidRecord record;
                if (kernel_ptable_get(&local->processes, ids[i], &record) || !record.host) continue;
                JobReply member;
                int error = member_job(JOB_INSTANCE_MEMBER, ids[i], &member);
                if (error == ESRCH) darwin_instance_shared_exited(local, (int32_t)record.host, 0);
                else if (error) retry = 1;
            }
            after = ids[count - 1];
        }
        if (!retry) death_epoch = (uint32_t)reply.value;
    }
    int poll_ms = kernel_host_ready_sample(&local->host_ready);
    return poll_ms >= 0 && poll_ms < 250 ? poll_ms : 250;
}

static void wait_word(void *context, _Atomic uint32_t *word, uint32_t seen, int timeout_ms) {
    (void)context;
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

static void wake_word(void *context, int64_t host, _Atomic uint32_t *word) {
    (void)context;
    (void)host;
    if (__builtin_available(macOS 14.4, *))
        os_sync_wake_by_address_all(word, sizeof(*word), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}

typedef struct { void (*run)(void *); void *argument; } Relay;

static void *run_relay(void *argument) {
    Relay relay = *(Relay *)argument;
    free(argument);
    relay.run(relay.argument);
    return NULL;
}

static int relay_thread(void *context, void (*run)(void *), void *argument) {
    (void)context;
    Relay *relay = malloc(sizeof(*relay));
    if (!relay) return -LINUX_ENOMEM;
    *relay = (Relay){run, argument};
    pthread_t thread;
    int error = darwin_guest_create_host_thread(&thread, run_relay, relay);
    if (error) free(relay);
    else pthread_detach(thread);
    return -linux_errno_from_posix(error);
}

static const KernelWakeHost wake_host = {.wait = wait_word, .wake = wake_word, .thread = relay_thread};

static void signal_process(void *context, int64_t host, int64_t thread, int signal) {
    (void)context;
    (void)thread;
    (void)kill((pid_t)host, darwin_linux_to_darwin_sig(signal));
}

static const KernelProcessTableHost process_host = {
    .yield = yield, .alive = alive, .signal = signal_process, .notify = darwin_guest_child_notice,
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
    kernel_host_ready_set_poll(&local->host_ready, host_events_poll_ready);
    kernel_wake_set_service(&local->wake, &shared->events.host_requests, service_instance, local);
    return 0;
}

void darwin_instance_shared_exited(KernelLocalInstance *local, int32_t host, int status) {
    if (!local->shared) return;
    int32_t reaped = kernel_instance_process_gone(&local->instance, host, status, 0, 0);
    // Keep aliases for native wait results and SIGCHLD until the parent collects the child.
    if (reaped == host && !kernel_ptable_pidns_id(&local->processes, reaped))
        kernel_ptable_discard(&local->processes, reaped);
}

void darwin_instance_shared_reaped(KernelLocalInstance *local, int32_t host, int status) {
    if (!local->shared) return;
    int32_t guest = kernel_ptable_pid_of_host(&local->processes, host);
    darwin_instance_shared_exited(local, host, status);
    if (guest) kernel_ptable_discard(&local->processes, guest);
}
