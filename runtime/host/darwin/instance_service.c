// An instance's service on a Darwin host (instance_service.h).

#include "instance_service.h"
#include "gui_qos.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread/qos.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int64_t service_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *fs_shard_loop(void *argument) {
    InstanceFsShard *shard = argument;
    int local[INSTANCE_SHARD_LIMIT];
    size_t local_count = 0;
    struct pollfd pollers[1 + INSTANCE_SHARD_LIMIT];
    for (;;) {
        pollers[0] = (struct pollfd){shard->wake[0], POLLIN, 0};
        for (size_t i = 0; i < local_count; ++i)
            pollers[1 + i] = (struct pollfd){local[i], POLLIN, 0};
        if (poll(pollers, 1 + local_count, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        size_t write_idx = 0;
        for (size_t i = 0; i < local_count; ++i) {
            int fd = local[i];
            short rev = pollers[1 + i].revents;
            int dead = 0;
            if (rev & POLLIN) {
                int r;
                while ((r = rootfs_serve_direct(shard->root, fd)) > 0) {}
                if (r < 0) dead = 1;
            }
            if (rev & (POLLHUP | POLLERR | POLLNVAL)) dead = 1;
            if (dead) close(fd);
            else local[write_idx++] = fd;
        }
        local_count = write_idx;
        if (pollers[0].revents & POLLIN) {
            char drain[32];
            while (read(shard->wake[0], drain, sizeof(drain)) > 0) {}
            pthread_mutex_lock(&shard->lock);
            int stopping = shard->stop;
            for (size_t i = 0; i < shard->pending_count; ++i) {
                if (local_count < INSTANCE_SHARD_LIMIT) local[local_count++] = shard->pending[i];
                else close(shard->pending[i]);
            }
            shard->pending_count = 0;
            pthread_mutex_unlock(&shard->lock);
            if (stopping) break;
        }
    }
    for (size_t i = 0; i < local_count; ++i) close(local[i]);
    return NULL;
}

// Only the service loop attaches channels. Start a shard on its first
// attachment, before publishing the fd. Failed starts leave the channel
// with the caller, which can still try another shard or the direct list.
static int fs_shard_start(InstanceFsShard *shard, const Rootfs *root, int gui_host) {
    if (pthread_mutex_init(&shard->lock, NULL)) return -1;
    shard->root = root;
    if (pipe(shard->wake) == 0) {
        sigset_t all, saved;
        sigfillset(&all);
        if (!fcntl(shard->wake[0], F_SETFD, FD_CLOEXEC) && !fcntl(shard->wake[1], F_SETFD, FD_CLOEXEC) &&
            !fcntl(shard->wake[0], F_SETFL, O_NONBLOCK) && !pthread_sigmask(SIG_SETMASK, &all, &saved)) {
            // Match the priority of the GUI thread waiting for a direct reply.
            pthread_attr_t attr;
            int have_attr = gui_host && pthread_attr_init(&attr) == 0;
            if (have_attr) (void)pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INITIATED, 0);
            int error = pthread_create(&shard->thread, have_attr ? &attr : NULL, fs_shard_loop, shard);
            if (have_attr) pthread_attr_destroy(&attr);
            pthread_sigmask(SIG_SETMASK, &saved, NULL);
            if (!error) {
                shard->started = 1;
                return 0;
            }
        }
        close(shard->wake[0]);
        close(shard->wake[1]);
        shard->wake[0] = shard->wake[1] = -1;
    }
    pthread_mutex_destroy(&shard->lock);
    return -1;
}

static void fs_shard_wake(InstanceFsShard *shard) {
    char byte = 1;
    while (write(shard->wake[1], &byte, 1) < 0 && errno == EINTR) {}
}

static int fs_shard_attach(InstanceService *service, int fd) {
    for (size_t tries = 0; tries < INSTANCE_FS_SHARDS; ++tries) {
        InstanceFsShard *shard = &service->shards[(service->next_shard++) % INSTANCE_FS_SHARDS];
        if (!shard->started && fs_shard_start(shard, &service->root, service->gui_host)) continue;
        pthread_mutex_lock(&shard->lock);
        int ok = !shard->stop && shard->pending_count < INSTANCE_SHARD_LIMIT;
        if (ok) shard->pending[shard->pending_count++] = fd;
        pthread_mutex_unlock(&shard->lock);
        if (ok) {
            fs_shard_wake(shard);
            return 1;
        }
    }
    return 0;
}

int instance_service_init(InstanceService *service, const RootfsConfig *rootfs, const char *scratch,
                          const HostSerialConfig *serial, const char *egress, int gui_host) {
    *service = (InstanceService){.gui_host = gui_host, .jobs = {.events = -1, .shared_fd = -1, .record_fd = -1}, .broker = {-1, -1}, .stop = {-1, -1}};
    for (size_t i = 0; i < INSTANCE_FS_SHARDS; ++i) {
        service->shards[i].wake[0] = -1;
        service->shards[i].wake[1] = -1;
    }
    if (rootfs_init(&service->root, rootfs, scratch)) return errno;
    int error = instance_jobs_init(&service->jobs, egress);
    service->jobs.serial = serial;
    if (!error && socketpair(AF_UNIX, SOCK_DGRAM, 0, service->broker)) error = errno;
    for (int end = 0; !error && end < 2; ++end)
        if (fcntl(service->broker[end], F_SETFD, FD_CLOEXEC)) error = errno;
    if (!error) {
        umask(0);
        if (gui_host) darwin_gui_application_role();
    }
    if (error) instance_service_destroy(service);
    return error;
}

void instance_service_destroy(InstanceService *service) {
    // Wake all active shards before waiting for any one of them.
    for (size_t i = 0; i < INSTANCE_FS_SHARDS; ++i) {
        InstanceFsShard *shard = &service->shards[i];
        if (!shard->started) continue;
        pthread_mutex_lock(&shard->lock);
        shard->stop = 1;
        pthread_mutex_unlock(&shard->lock);
        fs_shard_wake(shard);
    }
    for (size_t i = 0; i < INSTANCE_FS_SHARDS; ++i) {
        InstanceFsShard *shard = &service->shards[i];
        if (!shard->started) continue;
        pthread_join(shard->thread, NULL);
        shard->started = 0;
        for (size_t j = 0; j < shard->pending_count; ++j) close(shard->pending[j]);
        shard->pending_count = 0;
        if (shard->wake[0] >= 0) close(shard->wake[0]);
        if (shard->wake[1] >= 0) close(shard->wake[1]);
        shard->wake[0] = shard->wake[1] = -1;
        pthread_mutex_destroy(&shard->lock);
    }
    instance_jobs_destroy(&service->jobs);
    for (size_t i = 0; i < service->direct_count; ++i) close(service->direct[i]);
    service->direct_count = 0;
    for (int end = 0; end < 2; ++end) {
        if (service->broker[end] >= 0) close(service->broker[end]);
        service->broker[end] = -1;
    }
    rootfs_destroy(&service->root);
}

size_t instance_service_waits(InstanceService *service, struct pollfd *out, size_t capacity) {
    if (!capacity) return 0;
    size_t n = 0;
    out[n++] = (struct pollfd){service->broker[0], POLLIN, 0};
    if (n < capacity) out[n++] = (struct pollfd){service->jobs.events, POLLIN, 0};
    for (size_t i = 0; i < service->direct_count && n < capacity; ++i)
        out[n++] = (struct pollfd){service->direct[i], POLLIN, 0};
    // The connections the service makes through the proxy (instance_jobs_dial).
    size_t room = capacity > n ? (capacity - n < KERNEL_DIALS ? capacity - n : KERNEL_DIALS) : 0;
    service->dialing = instance_jobs_dial_waits(&service->jobs, service->dials, room);
    for (size_t i = 0; i < service->dialing; ++i)
        out[n++] = (struct pollfd){(int)service->dials[i].socket,
                                   service->dials[i].events & KERNEL_DIAL_WAIT_OUT ? POLLOUT : POLLIN, 0};
    return n;
}

void instance_service_step(InstanceService *service, const struct pollfd *ready, size_t count) {
    size_t direct_n = service->direct_count;
    size_t direct_base = 2;
    size_t dial_base = direct_base + direct_n;
    for (size_t i = 0; i < service->dialing && dial_base + i < count; ++i)
        if (ready[dial_base + i].revents) instance_jobs_dial_step(&service->jobs, service->dials[i].socket);

    // Serve persistent direct channels first (zero per-call SCM_RIGHTS).
    size_t write_idx = 0;
    for (size_t i = 0; i < direct_n && direct_base + i < count; ++i) {
        int fd = service->direct[i];
        short rev = ready[direct_base + i].revents;
        int dead = 0;
        if (rev & POLLIN) {
            int r;
            while ((r = rootfs_serve_direct(&service->root, fd)) > 0) {}
            if (r < 0) dead = 1;
        }
        if (rev & (POLLHUP | POLLERR | POLLNVAL)) dead = 1;
        if (dead) close(fd);
        else service->direct[write_idx++] = fd;
    }
    service->direct_count = write_idx;

    if (count && (ready[0].revents & POLLIN)) {
        for (;;) {
            int attached = -1;
            int *slot = service->direct_count < INSTANCE_DIRECT_LIMIT ? &attached : NULL;
            if (!rootfs_serve_one(&service->root, service->broker[0], &service->jobs, slot)) break;
            if (attached >= 0) {
                if (!fs_shard_attach(service, attached))
                    service->direct[service->direct_count++] = attached;
            }
        }
    }

    // jobs.events is a pollable kqueue fd; only reap when it is readable (process exit / signal)
    // or on a 200 ms fallback cadence for calendar Mach port notifications.
    int jobs_ready = count >= 2 && (ready[1].revents & (POLLIN | POLLERR | POLLNVAL)) != 0;
    int64_t now = service_now_ns();
    if (jobs_ready || now - service->last_reap_ns >= 200000000LL) {
        instance_jobs_reap(&service->jobs);
        service->last_reap_ns = now;
        service->jobs_reaped = 1;
    } else {
        service->jobs_reaped = 0;
    }
}

// ---- The thread transport ---------------------------------------------------------------------

static void *serve(void *argument) {
    InstanceService *service = argument;
    struct pollfd pollers[1 + INSTANCE_SERVICE_WAITS_MAX];
    for (;;) {
        size_t count = instance_service_waits(service, pollers + 1, INSTANCE_SERVICE_WAITS_MAX);
        pollers[0] = (struct pollfd){service->stop[0], POLLIN, 0};
        // jobs.events wakes poll immediately on process exit/signal; 200 ms is only for calendar notifications.
        if (poll(pollers, (nfds_t)(1 + count), 200) < 0 && errno != EINTR) break;
        if (pollers[0].revents) break;
        instance_service_step(service, pollers + 1, count);
    }
    return NULL;
}

int instance_service_start_restore(InstanceService *service, pid_t member, int32_t guest_pid) {
    int error = instance_jobs_start(&service->jobs, member, guest_pid);
    if (!error && pipe(service->stop)) error = errno;
    if (error) return error;
    // The thread takes no host signal: they are the guest's (darwin_guest.c).
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_attr_t attributes;
    error = pthread_attr_init(&attributes);
    if (!error) {
        pthread_attr_setstacksize(&attributes, 512 << 10);
        error = pthread_create(&service->thread, &attributes, serve, service);
        pthread_attr_destroy(&attributes);
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        close(service->stop[0]);
        close(service->stop[1]);
        service->stop[0] = service->stop[1] = -1;
        return error;
    }
    service->thread_started = 1;
    return 0;
}

int instance_service_start(InstanceService *service, pid_t member) {
    return instance_service_start_restore(service, member, 0);
}

void instance_service_stop(InstanceService *service) {
    if (!service->thread_started) return;
    char byte = 0;
    while (write(service->stop[1], &byte, 1) < 0 && errno == EINTR) {}
    pthread_join(service->thread, NULL);
    service->thread_started = 0;
    close(service->stop[0]);
    close(service->stop[1]);
    service->stop[0] = service->stop[1] = -1;
}
