// An instance's service on a Darwin host (instance_service.h).

#include "instance_service.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int instance_service_init(InstanceService *service, const RootfsConfig *rootfs, const char *scratch,
                          const char *sockets, int sockets_optional, const DarwinSerialConfig *serial,
                          const char *egress) {
    *service = (InstanceService){.jobs = {.events = -1, .shared_fd = -1}, .broker = {-1, -1}, .stop = {-1, -1}};
    if (rootfs_init(&service->root, rootfs, scratch)) return errno;
    int error = 0;
    service->local_ready = !local_namespace_init(&service->local, sockets);
    if (!service->local_ready && !sockets_optional) error = errno;
    if (!error) error = instance_jobs_init(&service->jobs, egress);
    service->jobs.serial = serial;
    if (!error && socketpair(AF_UNIX, SOCK_DGRAM, 0, service->broker)) error = errno;
    for (int end = 0; !error && end < 2; ++end)
        if (fcntl(service->broker[end], F_SETFD, FD_CLOEXEC)) error = errno;
    if (error) instance_service_destroy(service);
    return error;
}

void instance_service_destroy(InstanceService *service) {
    instance_jobs_destroy(&service->jobs);
    for (int end = 0; end < 2; ++end) {
        if (service->broker[end] >= 0) close(service->broker[end]);
        service->broker[end] = -1;
    }
    if (service->local_ready) local_namespace_destroy(&service->local);
    service->local_ready = 0;
    rootfs_destroy(&service->root);
}

size_t instance_service_waits(InstanceService *service, struct pollfd *out, size_t capacity) {
    if (!capacity) return 0;
    size_t base = 1;
    out[0] = (struct pollfd){service->broker[0], POLLIN, 0};
    if (capacity >= 2 && service->jobs.events >= 0) {
        out[1] = (struct pollfd){service->jobs.events, POLLIN, 0};
        base = 2;
    }
    // The connections the service makes through the proxy (instance_jobs_dial).
    size_t room = capacity - base < KERNEL_DIALS ? capacity - base : KERNEL_DIALS;
    service->dialing = instance_jobs_dial_waits(&service->jobs, service->dials, room);
    for (size_t i = 0; i < service->dialing; ++i)
        out[base + i] = (struct pollfd){(int)service->dials[i].socket,
                                        service->dials[i].events & KERNEL_DIAL_WAIT_OUT ? POLLOUT : POLLIN, 0};
    return base + service->dialing;
}

void instance_service_step(InstanceService *service, const struct pollfd *ready, size_t count) {
    size_t base = (count >= 2 && service->jobs.events >= 0 && ready[1].fd == service->jobs.events) ? 2 : 1;
    for (size_t i = 0; i < service->dialing && base + i < count; ++i)
        if (ready[base + i].revents) instance_jobs_dial_step(&service->jobs, service->dials[i].socket);
    if (base == 1 || (ready[1].revents & (POLLIN | POLLERR | POLLHUP)))
        instance_jobs_reap(&service->jobs);
    if (count && (ready[0].revents & POLLIN))
        rootfs_serve(&service->root, service->broker[0], service->local_ready ? &service->local : NULL,
                     &service->jobs);
}

// ---- The thread transport ---------------------------------------------------------------------

static void *serve(void *argument) {
    InstanceService *service = argument;
    struct pollfd pollers[3 + KERNEL_DIALS];
    for (;;) {
        size_t count = instance_service_waits(service, pollers + 1, 2 + KERNEL_DIALS);
        pollers[0] = (struct pollfd){service->stop[0], POLLIN, 0};
        // A short timeout, as the supervisor's: the ends of the jobs' watches come on a kqueue.
        if (poll(pollers, 1 + count, 20) < 0 && errno != EINTR) break;
        if (pollers[0].revents) break;
        instance_service_step(service, pollers + 1, count);
    }
    return NULL;
}

int instance_service_start(InstanceService *service, pid_t member) {
    int error = instance_jobs_start(&service->jobs, member, 0);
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
