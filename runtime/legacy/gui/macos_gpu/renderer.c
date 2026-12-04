#define _DARWIN_C_SOURCE
#include "renderer.h"
#include "surface_wire.h"
#include "../../core/gpu_device.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct MacVirgl {
    GpuDevice device;
    const char *renderer, *frameworks, *socket_path;
    char pending_path[PATH_MAX];
    bool direct;
    pid_t pid;
    mach_port_t surface_port;
    CocoaDisplay *display;
    WaylandCompositor *compositor;
    bool recover_crashes, controller_started;
    int control;
    pthread_t thread;
    atomic_bool stopping;
};

extern char **environ;

MacVirgl *mac_virgl_create(const char *renderer, const char *frameworks, const char *socket_path, bool direct) {
    MacVirgl *gpu = calloc(1, sizeof(*gpu));
    if (!gpu) return NULL;
    gpu->renderer = renderer;
    gpu->frameworks = frameworks;
    gpu->socket_path = socket_path;
    gpu->direct = direct;
    gpu->control = -1;
    atomic_init(&gpu->stopping, false);
    int size = snprintf(gpu->pending_path, sizeof(gpu->pending_path), "%s.new", socket_path);
    if (size < 0 || (size_t)size >= sizeof(gpu->pending_path)) {
        free(gpu);
        errno = ENAMETOOLONG;
        return NULL;
    }
    return gpu;
}

void mac_virgl_set_display(MacVirgl *gpu, CocoaDisplay *display) {
    gpu->display = display;
    if (display) cocoa_display_set_surface_port(display, gpu->surface_port);
}

void mac_virgl_set_compositor(MacVirgl *gpu, WaylandCompositor *compositor, bool recover_crashes) {
    gpu->compositor = compositor;
    gpu->recover_crashes = recover_crashes;
}

static void release_surface_port(MacVirgl *gpu) {
    if (!gpu->surface_port) return;
    if (gpu->display) cocoa_display_set_surface_port(gpu->display, MACH_PORT_NULL);
    (void)mach_port_mod_refs(mach_task_self(), gpu->surface_port, MACH_PORT_RIGHT_RECEIVE, -1);
    (void)mach_port_deallocate(mach_task_self(), gpu->surface_port);
    gpu->surface_port = MACH_PORT_NULL;
}

static int spawn_renderer(MacVirgl *gpu) {
    char *args[] = {(char *)gpu->renderer, "--no-fork", "--use-gles", "--use-egl-surfaceless",
                    "--socket-path", gpu->pending_path, NULL};
    size_t envc = 0;
    while (environ[envc]) ++envc;
    char **env = calloc(envc + 3, sizeof(*env));
    if (!env) return ENOMEM;
    char angle_path[PATH_MAX + 32];
    snprintf(angle_path, sizeof(angle_path), "DYLD_FRAMEWORK_PATH=%s", gpu->frameworks);
    size_t stored = 0;
    for (size_t i = 0; i < envc; ++i) {
        if (strncmp(environ[i], "DYLD_FRAMEWORK_PATH=", 20) && strncmp(environ[i], "VMIA_IOSURFACE=", 15))
            env[stored++] = environ[i];
    }
    env[stored++] = angle_path;
    if (gpu->direct) env[stored++] = "VMIA_IOSURFACE=1";

    int error = 0;
    mach_port_t self = mach_task_self();
    mach_port_array_t previous = NULL;
    mach_msg_type_number_t count = 0;
    bool registered = false;
    if (gpu->direct) {
        mach_port_t ports[VMIA_SURFACE_PORT_SLOT + 1] = {0};
        if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &gpu->surface_port) != KERN_SUCCESS ||
            mach_port_insert_right(self, gpu->surface_port, gpu->surface_port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
            mach_ports_lookup(self, &previous, &count) != KERN_SUCCESS) {
            error = EIO;
        } else {
            for (mach_msg_type_number_t i = 0; i < count && i < VMIA_SURFACE_PORT_SLOT; ++i) ports[i] = previous[i];
            ports[VMIA_SURFACE_PORT_SLOT] = gpu->surface_port;
            registered = mach_ports_register(self, ports, VMIA_SURFACE_PORT_SLOT + 1) == KERN_SUCCESS;
            if (!registered) error = EIO;
        }
    }
    if (!error) error = posix_spawn(&gpu->pid, gpu->renderer, NULL, NULL, args, env);
    if (registered) (void)mach_ports_register(self, previous, count);
    for (mach_msg_type_number_t i = 0; i < count; ++i)
        if (MACH_PORT_VALID(previous[i])) mach_port_deallocate(self, previous[i]);
    if (previous) vm_deallocate(self, (vm_address_t)previous, count * sizeof(*previous));
    free(env);
    if (error) gpu->pid = 0;
    return error;
}

static const struct timespec renderer_poll_interval = {.tv_nsec = 20000000};

static bool renderer_exited(MacVirgl *gpu) {
    if (!gpu->pid) return true;
    pid_t result;
    do { result = waitpid(gpu->pid, NULL, WNOHANG); } while (result < 0 && errno == EINTR);
    if (result == gpu->pid || (result < 0 && errno == ECHILD)) gpu->pid = 0;
    return !gpu->pid;
}

static void stop_renderer(MacVirgl *gpu) {
    if (renderer_exited(gpu)) return;
    (void)kill(gpu->pid, SIGTERM);
    for (unsigned attempt = 0; attempt < 50; ++attempt) {
        if (renderer_exited(gpu)) return;
        nanosleep(&renderer_poll_interval, NULL);
    }
    (void)kill(gpu->pid, SIGKILL);
    while (waitpid(gpu->pid, NULL, 0) < 0 && errno == EINTR) {}
    gpu->pid = 0;
}

static int detach_renderer(MacVirgl *gpu) {
    uint64_t generation = gpu->device.generation;
    if (!gpu_device_begin_remove(&gpu->device, generation)) return ENODEV;

    // Unpublish the listener, then retire the process and every connection to
    // it. Pending VirGL work can fail as it would on a surprise removal.
    (void)unlink(gpu->socket_path);
    stop_renderer(gpu);
    if (!gpu_device_drained(&gpu->device, generation)) return EIO;
    release_surface_port(gpu);
    // Vtest connection loss is the guest removal signal. New connections are
    // opened against a different listener and cannot revive old resources.
    return gpu_device_removed(&gpu->device, generation) ? 0 : EIO;
}

static int prepare_and_detach(MacVirgl *gpu) {
    if (!gpu->compositor || gpu->device.phase != GPU_DEVICE_ATTACHED) return detach_renderer(gpu);

    // Let current clients destroy resources against the old renderer while
    // keeping new connections from entering that generation.
    if (rename(gpu->socket_path, gpu->pending_path)) return errno;
    int error = wayland_compositor_prepare_gpu(gpu->compositor);
    if (!error) {
        error = detach_renderer(gpu);
        (void)unlink(gpu->pending_path);
        return error;
    }
    if (rename(gpu->pending_path, gpu->socket_path)) {
        (void)detach_renderer(gpu);
        return EIO;
    }
    (void)wayland_compositor_resume_gpu(gpu->compositor, gpu->device.generation);
    return error;
}

int mac_virgl_attach(MacVirgl *gpu) {
    if (!gpu_device_can_attach(&gpu->device)) return gpu->device.generation == UINT64_MAX ? EOVERFLOW : EBUSY;
    (void)unlink(gpu->pending_path);
    int error = spawn_renderer(gpu);
    if (!error) {
        error = ETIMEDOUT;
        for (unsigned attempt = 0; attempt < 150; ++attempt) {
            if (renderer_exited(gpu)) { error = EIO; break; }
            struct stat status;
            if (!lstat(gpu->pending_path, &status) && S_ISSOCK(status.st_mode)) { error = 0; break; }
            nanosleep(&renderer_poll_interval, NULL);
        }
    }
    if (!error) {
        if (gpu->display) cocoa_display_set_surface_port(gpu->display, gpu->surface_port);
        if (!rename(gpu->pending_path, gpu->socket_path)) {
            (void)gpu_device_attach(&gpu->device);
            return 0;
        }
        error = errno;
    }
    stop_renderer(gpu);
    release_surface_port(gpu);
    (void)unlink(gpu->pending_path);
    return error;
}

static int attach_and_resume(MacVirgl *gpu) {
    int error = mac_virgl_attach(gpu);
    return error ? error : wayland_compositor_resume_gpu(gpu->compositor, gpu->device.generation);
}

static void monitor_renderer(MacVirgl *gpu) {
    if (gpu->device.phase == GPU_DEVICE_ATTACHED && renderer_exited(gpu)) {
        if (!gpu->recover_crashes) { (void)detach_renderer(gpu); return; }
        (void)gpu_device_backend_lost(&gpu->device, gpu->device.generation);
        (void)unlink(gpu->socket_path);
        release_surface_port(gpu);
    }
    if (gpu->device.phase == GPU_DEVICE_RECOVERING && !wayland_compositor_prepare_gpu(gpu->compositor))
        (void)gpu_device_recovery_ready(&gpu->device, gpu->device.generation);
    if (gpu->device.phase == GPU_DEVICE_REATTACHING &&
        !atomic_load_explicit(&gpu->stopping, memory_order_relaxed)) (void)attach_and_resume(gpu);
}

static void *control_renderer(void *arg) {
    MacVirgl *gpu = arg;
    struct pollfd input = {gpu->control, POLLIN, 0};
    while (!atomic_load_explicit(&gpu->stopping, memory_order_relaxed)) {
        monitor_renderer(gpu);
        int ready = poll(&input, 1, 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) break;
        if (input.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            input.fd = -1;
            if (!gpu->recover_crashes) break;
            continue;
        }
        if (!ready) continue;
        char command[16];
        ssize_t length = recv(gpu->control, command, sizeof(command), MSG_DONTWAIT);
        if (length <= 0) continue;
        int error = 0;
        if (length == 6 && !memcmp(command, "detach", 6)) error = prepare_and_detach(gpu);
        else if (length == 6 && !memcmp(command, "attach", 6)) error = attach_and_resume(gpu);
        else if (length != 6 || memcmp(command, "status", 6)) error = EINVAL;
        char reply[96];
        const char *phase = gpu->device.phase == GPU_DEVICE_ATTACHED ? "attached" :
                            gpu->device.phase == GPU_DEVICE_ABSENT ? "absent" : "recovering";
        int size = error ? snprintf(reply, sizeof(reply), "error %s", strerror(error)) :
            snprintf(reply, sizeof(reply), "ok %s %" PRIu64, phase, gpu->device.generation);
        if (size > 0 && (size_t)size < sizeof(reply))
            (void)send(gpu->control, reply, (size_t)size, MSG_DONTWAIT);
    }
    return NULL;
}

int mac_virgl_start_control(MacVirgl *gpu, int fd) {
    gpu->control = fd;
    int error = pthread_create(&gpu->thread, NULL, control_renderer, gpu);
    if (!error) gpu->controller_started = true;
    else if (fd >= 0) { close(fd); gpu->control = -1; }
    return error;
}

void mac_virgl_destroy(MacVirgl *gpu) {
    if (!gpu) return;
    if (gpu->controller_started) {
        atomic_store_explicit(&gpu->stopping, true, memory_order_relaxed);
        pthread_join(gpu->thread, NULL);
    }
    if (gpu->control >= 0) close(gpu->control);
    if (gpu->device.phase == GPU_DEVICE_ATTACHED) (void)detach_renderer(gpu);
    free(gpu);
}
