#include "instance_jobs.h"
#include "../posix/ipc.h"
#include "abi/darwin/iokit.h"
#include "../posix/dialer_host.h"
#include "core/net/egress.h"
#include "core/net/socket_state.h"
#include "host/posix/errno_map.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <os/os_sync_wait_on_address.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>

struct InstancePty {
    InstancePty *next;
    uint32_t id;
    int lifetime, locked;
    char path[PATH_MAX];
};

struct InstanceGuardedHold {
    InstanceGuardedHold *next;
    int64_t id;
    int watch;
};

struct InstanceExitWatch {
    InstanceExitWatch *next;
    int32_t pid;
    pid_t host;
    uint64_t identity;
    int exited, status;
    struct timeval started;
    DarwinChildCpuTimes times;
};

enum { LINUX_SIGCHLD = 17 };

// The table's errors are Linux's; the reply carries Darwin's, which are the same numbers for all
// it returns but EAGAIN (a full table).
static int darwin_error(int linux_error) {
    int error = -linux_error;
    return error == LINUX_EAGAIN ? EAGAIN : error;
}

// A process ended: nothing waits for it through the table, so it leaves no zombie there.
static void jobs_exit(InstanceJobs *instance, int32_t pid) {
    kernel_ptable_exit(&instance->table, pid, 0);
    kernel_ptable_discard(&instance->table, pid);
    ++instance->death_epoch;
    if (instance->restoring == pid) instance->restoring = 0;
}

int instance_job_call(int broker, JobRequest request, int argument, JobReply *reply, int *file) {
    request.magic = INSTANCE_JOB_MAGIC;
    if (ipc_call(broker, &request, sizeof(request), argument, reply, sizeof(*reply), file)) return errno;
    if (reply->error && *file >= 0) { close(*file); *file = -1; }
    return reply->error;
}

static int child_cpu_times(pid_t child, int include_children, DarwinChildCpuTimes *times) {
    struct rusage_info_v1 sample;
    if (proc_pid_rusage(child, RUSAGE_INFO_V1, (rusage_info_t *)&sample)) return errno;
    mach_timebase_info_data_t scale;
    if (mach_timebase_info(&scale) != KERN_SUCCESS || !scale.denom) return EIO;
    // libproc reports CPU time in Mach absolute-time units, including for zombies.
    __uint128_t user = sample.ri_user_time;
    __uint128_t system = sample.ri_system_time;
    if (include_children) {
        user += sample.ri_child_user_time;
        system += sample.ri_child_system_time;
    }
    *times = (DarwinChildCpuTimes){.user_ns = (uint64_t)(user * scale.numer / scale.denom),
                                    .system_ns = (uint64_t)(system * scale.numer / scale.denom)};
    return 0;
}

int darwin_child_cpu_times(int broker, pid_t child, DarwinChildCpuTimes *times) {
    if (broker < 0) return child_cpu_times(child, 1, times);
    JobReply reply;
    int file = -1;
    int error = instance_job_call(broker, (JobRequest){.operation = JOB_WAIT_USAGE, .target = child}, -1, &reply, &file);
    if (file >= 0) close(file);
    if (!error) *times = reply.child_times;
    return error;
}

// Format on the trusted side before the descriptor is offered to any worker.
static int create_shared(int *fd, int boot_darwin, int external_darwin_root, unsigned sandbox_schema) {
    int64_t handle;
    int error = host_memory_create(sizeof(KernelInstanceShared), &handle);
    if (error) return error;
    error = host_memory_grow(handle, NULL, 0, sizeof(KernelInstanceShared));
    KernelInstanceShared *shared = error ? NULL : host_memory_map(handle, sizeof(*shared));
    KernelLocalInstance *format = shared ? calloc(1, sizeof(*format)) : NULL;
    if (format) {
        error = kernel_local_instance_init(format, shared, 1, NULL, NULL, NULL);
        if (!error) {
            if (boot_darwin) shared->processes.flags |= KERNEL_PID_TABLE_DARWIN_BOOT;
            if (external_darwin_root) shared->processes.flags |= KERNEL_PID_TABLE_DARWIN_EXTERNAL_ROOT;
            shared->processes.darwin_sandbox_schema = sandbox_schema;
            kernel_local_instance_destroy(format);
        }
        free(format);
    } else if (!error) error = -LINUX_ENOMEM;
    if (shared) host_memory_unmap(shared, sizeof(*shared));
    if (error) host_memory_close(handle);
    else *fd = (int)handle;
    return error;
}

static void camera_wake(void *context, int64_t host, _Atomic uint32_t *word) {
    (void)context;
    (void)host;
    if (__builtin_available(macOS 14.4, *))
        os_sync_wake_by_address_all(word, sizeof(*word), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}

static void shared_table_yield(void) { sched_yield(); }
static int member_host(InstanceJobs *jobs, int64_t host) {
    return host == getpid() || kernel_ptable_pid_of_host(&jobs->table, host) != 0;
}

static int shared_table_alive(void *context, int64_t host) {
    InstanceJobs *jobs = context;
    instance_jobs_reap(jobs);
    return member_host(jobs, host);
}

static void attach_shared_table(InstanceJobs *jobs, KernelInstanceShared *shared, KernelProcessTable *table) {
    static const KernelProcessTableHost host = {.yield = shared_table_yield, .alive = shared_table_alive};
    kernel_ptable_attach(table, &shared->processes, &host, jobs);
    table->lock_host = getpid();
}

int instance_jobs_camera(InstanceJobs *jobs, int present) {
    if (jobs->restoring) return EBUSY;
    KernelInstanceShared *shared = host_memory_map(jobs->shared_fd, sizeof(*shared));
    if (!shared) return ENOMEM;
    static const KernelWakeHost wake_host = {.wake = camera_wake};
    static const KernelProcessTableHost process_host = {.yield = shared_table_yield, .alive = shared_table_alive};
    // The supervisor's own view of the instance, for as long as the change takes.
    KernelLocalInstance *view = malloc(sizeof(*view));
    int error = view ? kernel_local_instance_init(view, shared, 0, &process_host, &wake_host, jobs) : -LINUX_ENOMEM;
    if (!error) {
        view->processes.lock_host = getpid();
        error = kernel_camera_set(&view->instance, present != 0);
        kernel_local_instance_destroy(view);
    }
    free(view);
    host_memory_unmap(shared, sizeof(*shared));
    if (error == -LINUX_EOVERFLOW) return EOVERFLOW;
    return error == -LINUX_EBUSY ? EBUSY : error ? EIO : 0;
}

static void start_dials(InstanceJobs *jobs, const char *egress);

int instance_jobs_configure_darwin(InstanceJobs *instance, int boot_darwin, int external_darwin_root,
                                   unsigned sandbox_schema) {
    if (instance->shared_fd < 0) return EINVAL;
    KernelInstanceShared *shared = host_memory_map(instance->shared_fd, sizeof(*shared));
    if (!shared) return ENOMEM;
    if (boot_darwin) shared->processes.flags |= KERNEL_PID_TABLE_DARWIN_BOOT;
    if (external_darwin_root) shared->processes.flags |= KERNEL_PID_TABLE_DARWIN_EXTERNAL_ROOT;
    shared->processes.darwin_sandbox_schema = sandbox_schema;
    host_memory_unmap(shared, sizeof(*shared));
    return 0;
}

int instance_jobs_init(InstanceJobs *instance, const char *egress) {
    *instance = (InstanceJobs){.events = kqueue(), .next_terminal = 1, .shared_fd = -1};
    if (instance->events < 0) return errno;
    if (fcntl(instance->events, F_SETFD, FD_CLOEXEC)) return errno;
    instance->records = calloc(1, sizeof(*instance->records));
    instance->holds = calloc(1, sizeof(*instance->holds));
    if (!instance->records || !instance->holds) return ENOMEM;
    int error = create_shared(&instance->shared_fd, 0, 0, 0);
    if (error) {
        return error == -LINUX_ENOMEM ? ENOMEM : EIO;
    }
    kernel_ptable_format(instance->records);
    kernel_ptable_attach(&instance->table, instance->records, NULL, NULL);
    start_dials(instance, egress);
    return 0;
}

static void close_pty(InstancePty **entry) {
    InstancePty *terminal = *entry;
    *entry = terminal->next;
    close(terminal->lifetime);
    free(terminal);
}

static int64_t remove_guarded_hold(InstanceGuardedHold **entry) {
    InstanceGuardedHold *hold = *entry;
    int64_t id = hold->id;
    *entry = hold->next;
    close(hold->watch);
    free(hold);
    return id;
}

void instance_jobs_destroy(InstanceJobs *instance) {
    while (instance->terminals) close_pty(&instance->terminals);
    while (instance->guarded_holds) remove_guarded_hold(&instance->guarded_holds);
    while (instance->exit_watches) {
        InstanceExitWatch *watch = instance->exit_watches;
        instance->exit_watches = watch->next;
        free(watch);
    }
    free(instance->records);
    instance->records = NULL;
    if (instance->holds) {
        for (unsigned i = 0; i < KERNEL_BROKER_HOLDS; ++i)
            if (instance->holds->slots[i].id) close((int)instance->holds->slots[i].own);
        free(instance->holds);
        instance->holds = NULL;
    }
    if (instance->shared_fd >= 0) close(instance->shared_fd);
    instance->shared_fd = -1;
    free(instance->dials);
    instance->dials = NULL;
    if (instance->events >= 0) close(instance->events);
    instance->events = -1;
}

static int broker_member(void *context, int64_t pid) {
    InstanceJobs *jobs = context;
    return kernel_ptable_pid_of_host(&jobs->table, pid) ? 0 : -LINUX_ESRCH;
}

static int broker_take(void *context, int64_t requester, int64_t handle, int64_t received, int64_t *own) {
    (void)context;
    (void)requester;
    (void)handle;
    if (received < 0) return -LINUX_EBADF;
    int copy = fcntl((int)received, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return -linux_errno_from_posix(errno);
    *own = copy;
    return 0;
}

static int broker_give(void *context, int64_t requester, int64_t own, int64_t *out) {
    return broker_take(context, requester, -1, own, out);
}

static void broker_drop(void *context, int64_t own) {
    (void)context;
    close((int)own);
}

static const KernelBrokerHost broker_host = {
    .member = broker_member, .take = broker_take, .give = broker_give, .drop = broker_drop,
};

void instance_jobs_pointer(InstanceJobs *jobs, uint32_t x, uint32_t y, uint32_t buttons) {
    if (x > DARWIN_HID_POINTER_AXIS_MAX || y > DARWIN_HID_POINTER_AXIS_MAX ||
        ((buttons & 0xffu) & ~DARWIN_HID_POINTER_BUTTONS)) return;
    KernelInstanceShared *shared = host_memory_map(jobs->shared_fd, sizeof(*shared));
    if (!shared) return;
    atomic_store(&shared->darwin_pointer, x | ((uint64_t)y << 16) | ((uint64_t)(buttons & 0xffffffu) << 32));
    host_memory_unmap(shared, sizeof(*shared));
}

void instance_jobs_keyboard(InstanceJobs *jobs, uint64_t report) {
    KernelInstanceShared *shared = host_memory_map(jobs->shared_fd, sizeof(*shared));
    if (!shared) return;
    atomic_store(&shared->darwin_keyboard, report);
    host_memory_unmap(shared, sizeof(*shared));
}

void instance_jobs_clipboard_set(InstanceJobs *jobs, const char *utf8, uint32_t length) {
    if (length > KERNEL_DARWIN_CLIPBOARD_MAX) length = KERNEL_DARWIN_CLIPBOARD_MAX;
    KernelInstanceShared *shared = host_memory_map(jobs->shared_fd, sizeof(*shared));
    if (!shared) return;
    KernelProcessTable table;
    attach_shared_table(jobs, shared, &table);
    KernelDarwinClipboard *cb = &shared->darwin_clipboard;
    kernel_ptable_lock_word(&table, &cb->lock);
    if (length && utf8) memcpy(cb->text, utf8, length);
    cb->length = length;
    cb->origin = 1; // host
    atomic_store(&cb->serial, atomic_load(&cb->serial) + 1);
    kernel_ptable_unlock_word(&cb->lock);
    host_memory_unmap(shared, sizeof(*shared));
}

int instance_jobs_clipboard_get(InstanceJobs *jobs, uint64_t previous, DarwinInstanceClipboardReply *reply,
                                char *buf, size_t cap) {
    *reply = (DarwinInstanceClipboardReply){0};
    KernelInstanceShared *shared = host_memory_map(jobs->shared_fd, sizeof(*shared));
    if (!shared) { reply->error = ENOMEM; return ENOMEM; }
    KernelProcessTable table;
    attach_shared_table(jobs, shared, &table);
    KernelDarwinClipboard *cb = &shared->darwin_clipboard;
    kernel_ptable_lock_word(&table, &cb->lock);
    uint64_t serial = atomic_load(&cb->serial);
    if (!serial || serial == previous) {
        reply->error = EAGAIN;
    } else {
        uint32_t len = cb->length;
        if (len > KERNEL_DARWIN_CLIPBOARD_MAX) len = KERNEL_DARWIN_CLIPBOARD_MAX;
        if (len > cap) len = (uint32_t)cap;
        if (len && buf) memcpy(buf, cb->text, len);
        reply->serial = serial;
        reply->length = len;
        reply->origin = cb->origin;
    }
    kernel_ptable_unlock_word(&cb->lock);
    host_memory_unmap(shared, sizeof(*shared));
    return reply->error;
}

void instance_jobs_display_resize(InstanceJobs *jobs, uint32_t width, uint32_t height, uint32_t scale) {
    if (width < 320 || width > 7680 || height < 240 || height > 4320) return;
    if (scale < 1 || scale > 4) scale = 1;
    KernelInstanceShared *shared = host_memory_map(jobs->shared_fd, sizeof(*shared));
    if (!shared) return;
    atomic_store(&shared->darwin_display_mode, (uint64_t)width | ((uint64_t)height << 16) | ((uint64_t)scale << 32));
    host_memory_unmap(shared, sizeof(*shared));
}

int instance_jobs_display_frame(InstanceJobs *jobs, uint64_t previous, DarwinInstanceFrame *frame, int *file) {
    *file = -1;
    KernelInstanceShared *shared = host_memory_map(jobs->shared_fd, sizeof(*shared));
    if (!shared) return ENOMEM;
    KernelProcessTable table;
    KernelObjects objects;
    attach_shared_table(jobs, shared, &table);
    kernel_objects_attach(&objects, &shared->objects, &table);

    // Replacement retires the previous backing. Duplicate the descriptor while the
    // scanout still owns it so the viewer can map it after we unlock.
    KernelDarwinScanout *scanout = &shared->darwin_scanout;
    kernel_ptable_lock_word(&table, &scanout->lock);
    KernelObjectId surface = scanout->surface;
    uint64_t serial = ((uint64_t)surface.generation << 32) | surface.index;
    int error = EAGAIN;
    if (kernel_object_valid(surface) && serial != previous) {
        KernelObjectKey key;
        int64_t handle;
        if (kernel_object_key(&objects, surface, &key) || key.kind != KERNEL_OBJECT_DARWIN_SURFACE ||
            kernel_broker_hold_fetch(jobs->holds, &broker_host, jobs, getpid(), (int64_t)key.key[0], 0, &handle)) {
            error = EIO;
        } else {
            *frame = (DarwinInstanceFrame){.serial = serial, .pixel_offset = scanout->pixel_offset,
                                           .width = scanout->width, .height = scanout->height, .stride = scanout->stride};
            *file = (int)handle;
            error = 0;
        }
    }
    kernel_ptable_unlock_word(&scanout->lock);
    host_memory_unmap(shared, sizeof(*shared));
    return error;
}

// ---- Dials ----------------------------------------------------------------------------------------

struct InstanceDials {
    KernelEgressConfig egress;
    KernelDialerHost host;
    KernelDialer dialer;
};

// A dial ended: the connection becomes a hold, and the result goes to the description's state.
static void dial_done(void *context, const KernelDialEnd *end) {
    InstanceJobs *jobs = context;
    KernelDialEnd ended = *end;
    if (!ended.error && (ended.error = kernel_broker_hold_add(jobs->holds, (int64_t)end->socket, &ended.hold)))
        close((int)end->socket);
    KernelInstanceShared *shared = host_memory_map(jobs->shared_fd, sizeof(*shared));
    int published = 0;
    if (shared) {
        static const KernelWakeHost wake_host = {.wake = camera_wake};
        static const KernelProcessTableHost process_host = {.yield = shared_table_yield, .alive = shared_table_alive};
        KernelProcessTable table;
        KernelWake wake;
        kernel_ptable_attach(&table, &shared->processes, &process_host, jobs);
        table.lock_host = getpid();
        kernel_wake_init(&wake, &shared->wake, &table, &wake_host, NULL);
        Instance view = {.processes = &table, .inet_sockets = &shared->inet_sockets, .wake = &wake};
        published = kernel_socket_dial_publish(&view, &ended);
        kernel_wake_destroy(&wake);
        host_memory_unmap(shared, sizeof(*shared));
    }
    // Nobody will fetch a connection whose attempt is over.
    if (!published && ended.hold) kernel_broker_hold_release(jobs->holds, &broker_host, jobs, ended.hold);
}

// The proxy of the service's own setting (`setting`, core/net/egress.h); no dials without one.
static void start_dials(InstanceJobs *jobs, const char *setting) {
    InstanceDials *dials = calloc(1, sizeof(*dials));
    if (!dials) return;
    if (kernel_egress_parse(setting, &dials->egress) || dials->egress.action != KERNEL_EGRESS_PROXY) {
        free(dials);
        return;
    }
    dials->host = posix_dialer_host(dial_done);
    kernel_dialer_init(&dials->dialer, &dials->host, jobs, &dials->egress.proxy);
    jobs->dials = dials;
}

void instance_jobs_dial(InstanceJobs *jobs, const void *message, size_t size, int reply) {
    KernelBrokerReply response = {.error = -LINUX_ENOSYS, .handle = -1};
    pid_t sender;
    socklen_t length = sizeof(sender);
    KernelObjectId description;
    KernelDialRequest dial;
    int parsed;
    if (getsockopt(reply, SOL_LOCAL, LOCAL_PEERPID, &sender, &length)) response.error = -LINUX_EPERM;
    else if ((parsed = kernel_dial_request_parse(message, size, sender, &description, &dial)) <= 0)
        response.error = parsed ? parsed : -LINUX_EINVAL;
    else if (broker_member(jobs, sender)) response.error = -LINUX_EPERM;
    else if (jobs->dials)
        response.error = kernel_dialer_start(&jobs->dials->dialer, description, dial.serial, dial.command, dial.family,
                                             &dial.destination);
    ipc_send(reply, &response, sizeof(response), NULL, 0, MSG_DONTWAIT);
}

size_t instance_jobs_dial_waits(InstanceJobs *jobs, KernelDialerWait *out, size_t capacity) {
    return jobs->dials ? kernel_dialer_waits(&jobs->dials->dialer, out, capacity) : 0;
}

void instance_jobs_dial_step(InstanceJobs *jobs, uintptr_t socket) {
    if (jobs->dials) kernel_dialer_step(&jobs->dials->dialer, socket);
}

static InstanceGuardedHold **guarded_hold(InstanceJobs *jobs, int64_t id) {
    InstanceGuardedHold **entry = &jobs->guarded_holds;
    while (*entry && (*entry)->id != id) entry = &(*entry)->next;
    return entry;
}

static int guard_hold(InstanceJobs *jobs, int64_t id, int64_t *lifetime) {
    InstanceGuardedHold *hold = malloc(sizeof(*hold));
    if (!hold) return -LINUX_ENOMEM;
    int pipe_fds[2] = {-1, -1};
    struct kevent change;
    int error = 0;
    if (pipe(pipe_fds) || fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC) ||
        fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC)) error = errno;
    if (!error) {
        EV_SET(&change, (uintptr_t)pipe_fds[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
        if (kevent(jobs->events, &change, 1, NULL, 0, NULL)) error = errno;
    }
    if (error) {
        if (pipe_fds[0] >= 0) close(pipe_fds[0]);
        if (pipe_fds[1] >= 0) close(pipe_fds[1]);
        free(hold);
        return -linux_errno_from_posix(error);
    }
    *hold = (InstanceGuardedHold){.next = jobs->guarded_holds, .id = id, .watch = pipe_fds[0]};
    jobs->guarded_holds = hold;
    *lifetime = pipe_fds[1];
    return 0;
}

static int replace_guarded_hold(InstanceJobs *jobs, const KernelBrokerRequest *request, pid_t sender, int argument) {
    if (request->version != KERNEL_BROKER_VERSION || request->reserved) return -LINUX_EINVAL;
    if (request->process != sender || broker_member(jobs, sender)) return -LINUX_EPERM;
    if (!*guarded_hold(jobs, request->handle)) return -LINUX_EBADF;
    int64_t replacement;
    int error = broker_take(jobs, sender, -1, argument, &replacement);
    if (error) return error;
    error = kernel_broker_hold_replace(jobs->holds, &broker_host, jobs, request->handle, replacement);
    if (error) broker_drop(jobs, replacement);
    return error;
}

void instance_jobs_broker(InstanceJobs *jobs, const KernelBrokerRequest *request, int reply, int argument) {
    KernelBrokerReply response = {.error = -LINUX_ENOSYS, .handle = -1};
    int64_t handle = -1;
    pid_t sender;
    socklen_t size = sizeof(sender);
    if (getsockopt(reply, SOL_LOCAL, LOCAL_PEERPID, &sender, &size)) response.error = -LINUX_EPERM;
    else if (request->operation == KERNEL_BROKER_REPLACE_GUARDED)
        response.error = replace_guarded_hold(jobs, request, sender, argument);
    else if (request->operation != KERNEL_BROKER_IMPORT) {
        KernelBrokerRequest shared = *request;
        if (shared.operation == KERNEL_BROKER_HOLD_GUARDED) shared.operation = KERNEL_BROKER_HOLD;
        kernel_broker_serve(&broker_host, jobs, jobs->holds, sender, &shared, sizeof(shared), argument, &response, &handle);
        if (!response.error && request->operation == KERNEL_BROKER_HOLD_GUARDED) {
            response.error = guard_hold(jobs, response.handle, &handle);
            if (response.error) kernel_broker_hold_release(jobs->holds, &broker_host, jobs, response.handle);
        }
        if (!response.error && (shared.operation == KERNEL_BROKER_RELEASE ||
            (shared.operation == KERNEL_BROKER_FETCH && shared.reserved == KERNEL_BROKER_FETCH_RELEASE))) {
            InstanceGuardedHold **entry = guarded_hold(jobs, shared.handle);
            if (*entry) remove_guarded_hold(entry);
        }
    }
    int fd = (int)handle;
    int sent = ipc_send(reply, &response, sizeof(response), &fd, fd >= 0 ? 1 : 0, MSG_DONTWAIT);
    if (fd >= 0) close(fd);
    if (sent && !response.error && request->operation == KERNEL_BROKER_HOLD)
        kernel_broker_hold_release(jobs->holds, &broker_host, jobs, response.handle);
}

static int native_child(pid_t parent, pid_t child, struct timeval *started);

static int same_start(struct timeval left, struct timeval right) {
    return left.tv_sec == right.tv_sec && left.tv_usec == right.tv_usec;
}

static void record_exit(InstanceExitWatch *watch, const struct kevent *event) {
    watch->status = (int)event->data;
    watch->exited = 1;
    struct timeval before, after;
    DarwinChildCpuTimes times;
    if (!native_child(0, watch->host, &before) && same_start(before, watch->started) &&
        !child_cpu_times(watch->host, 0, &times) && !native_child(0, watch->host, &after) &&
        same_start(before, after)) watch->times = times;
}

void instance_jobs_reap(InstanceJobs *instance) {
    struct timespec now = {0};
    struct kevent ready[32];
    int count;
    while ((count = kevent(instance->events, NULL, 0, ready, 32, &now)) > 0) {
        for (int i = 0; i < count; ++i) {
            if (ready[i].filter == EVFILT_PROC) {
                InstanceExitWatch *watch = ready[i].udata;
                if (watch && (ready[i].fflags & NOTE_EXITSTATUS)) record_exit(watch, &ready[i]);
                int32_t guest = kernel_ptable_pid_of_host(&instance->table, (int64_t)ready[i].ident);
                if (guest) jobs_exit(instance, guest);
            } else if (ready[i].flags & EV_EOF) {
                InstancePty **entry = &instance->terminals;
                while (*entry && (*entry)->lifetime != (int)ready[i].ident) entry = &(*entry)->next;
                if (*entry) {
                    close_pty(entry);
                } else {
                    InstanceGuardedHold **hold = &instance->guarded_holds;
                    while (*hold && (*hold)->watch != (int)ready[i].ident) hold = &(*hold)->next;
                    if (*hold) kernel_broker_hold_release(instance->holds, &broker_host, instance,
                                                         remove_guarded_hold(hold));
                }
            }
        }
    }
}

static int register_process(InstanceJobs *instance, pid_t host, int32_t guest, int32_t creator,
                             unsigned options, uint64_t identity, struct timeval started) {
    if (host <= 1 || guest <= 1) return EEXIST;
    if (identity && instance->exit_watch_count == KERNEL_PID_SLOTS) return EAGAIN;
    int32_t added = kernel_ptable_add_child(&instance->table, guest, creator, LINUX_SIGCHLD, host, options);
    if (added < 0) return darwin_error(added);
    InstanceExitWatch *watch = identity ? calloc(1, sizeof(*watch)) : NULL;
    if (identity && !watch) {
        kernel_ptable_discard(&instance->table, guest);
        return ENOMEM;
    }
    struct kevent change;
    EV_SET(&change, (uintptr_t)host, EVFILT_PROC, EV_ADD | EV_ONESHOT,
           NOTE_EXIT | (watch ? NOTE_EXITSTATUS : 0), 0, watch);
    if (!kevent(instance->events, &change, 1, NULL, 0, NULL)) {
        if (watch) {
            *watch = (InstanceExitWatch){.next = instance->exit_watches, .pid = guest, .host = host,
                                         .identity = identity, .started = started};
            instance->exit_watches = watch;
            ++instance->exit_watch_count;
        }
        return 0;
    }
    int error = errno;
    free(watch);
    kernel_ptable_discard(&instance->table, guest);
    return error;
}

int instance_jobs_start(InstanceJobs *instance, pid_t host, int32_t guest) {
    if (instance->restoring) return EBUSY;
    if (guest) {
        int32_t member;
        if (kernel_ptable_list(&instance->table, 0, 0, &member, 1)) return EBUSY;
    }
    int error = register_process(instance, host, guest ? guest : host, 0, 0, 0, (struct timeval){0});
    if (!error && guest) instance->restoring = guest;
    return error;
}

static int open_master(InstanceJobs *instance, int lifetime, int32_t *value, int *file) {
    if (lifetime < 0) return EINVAL;
    if (instance->next_terminal > INT32_MAX) return ENOSPC;
    int fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (fd < 0) return errno;
    InstancePty *terminal = NULL;
    int watch = -1, error;
    if (grantpt(fd) || unlockpt(fd)) { error = errno; goto failed; }
    const char *path = ptsname(fd);
    if (!path) { error = errno; goto failed; }
    terminal = calloc(1, sizeof(*terminal));
    if (!terminal) { error = ENOMEM; goto failed; }
    if (strlen(path) >= sizeof(terminal->path)) { error = ENAMETOOLONG; goto failed; }
    strcpy(terminal->path, path);
    watch = fcntl(lifetime, F_DUPFD_CLOEXEC, 0);
    if (watch < 0) { error = errno; goto failed; }
    struct kevent change;
    EV_SET(&change, (uintptr_t)watch, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(instance->events, &change, 1, NULL, 0, NULL)) { error = errno; goto failed; }
    terminal->next = instance->terminals;
    terminal->id = instance->next_terminal++;
    terminal->lifetime = watch;
    terminal->locked = 1;
    instance->terminals = terminal;
    *value = (int32_t)terminal->id;
    *file = fd;
    return 0;

failed:
    if (watch >= 0) close(watch);
    free(terminal);
    close(fd);
    return error;
}

static InstancePty *find_terminal(InstanceJobs *instance, uint32_t id) {
    for (InstancePty *term = instance->terminals; term; term = term->next)
        if (term->id == id) return term;
    return NULL;
}

static int matches_terminal(const InstancePty *terminal, int fd, int master) {
    if (fd < 0) return 0;
    if (master) {
        const char *path = ptsname(fd);
        return path && !strcmp(path, terminal->path);
    }
    struct stat supplied, replica;
    return !fstat(fd, &supplied) && S_ISCHR(supplied.st_mode) &&
           !stat(terminal->path, &replica) && supplied.st_rdev == replica.st_rdev &&
           supplied.st_dev == replica.st_dev && supplied.st_ino == replica.st_ino;
}

static int native_child(pid_t parent, pid_t child, struct timeval *started) {
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, child};
    struct kinfo_proc info;
    size_t size = sizeof(info);
    if (child <= 1 || sysctl(mib, 4, &info, &size, NULL, 0) || size != sizeof(info) ||
        (parent && info.kp_eproc.e_ppid != parent))
        return ESRCH;
    *started = info.kp_proc.p_starttime;
    return 0;
}

static int sample_native_child(pid_t parent, pid_t child, DarwinChildCpuTimes *times) {
    struct timeval before, after;
    int error = native_child(parent, child, &before);
    if (error) return error;
    error = child_cpu_times(child, 1, times);
    if (error) return error;
    // The parent can reap the child in parallel. Check that the sample is still for the same child.
    error = native_child(parent, child, &after);
    if (error || !same_start(before, after)) return ESRCH;
    return 0;
}

static int operate(InstanceJobs *instance, pid_t host, const JobRequest *request, int argument,
                   JobReply *reply, int *file) {
    enum DarwinJobOperation operation = request->operation;
    int32_t sender = kernel_ptable_pid_of_host(&instance->table, host);
    if (!sender) return ESRCH;
    if (operation == JOB_FORK) {
        if (request->fork_options & ~(unsigned)JOB_FORK_INHERIT_PARENT) return EINVAL;
        // The ends already seen go first: a guest pid the instance gave out again is free here too.
        instance_jobs_reap(instance);
        struct timeval started;
        int error = native_child(host, request->target, &started);
        if (error) return error;
        int32_t guest = request->argument ? request->argument : request->target;
        unsigned options = request->fork_options & JOB_FORK_INHERIT_PARENT ? KERNEL_CHILD_INHERIT_PARENT : 0;
        return register_process(instance, request->target, guest, sender, options, request->exit_identity, started);
    }
    if (request->operation == JOB_INSTANCE_EXIT || request->operation == JOB_INSTANCE_EXIT_ACK) {
        InstanceExitWatch **link = &instance->exit_watches;
        while (*link && ((*link)->pid != request->target || (*link)->host != request->argument ||
                          (*link)->identity != request->exit_identity)) link = &(*link)->next;
        InstanceExitWatch *watch = *link;
        if (!watch) return ESRCH;
        if (!watch->exited) return EAGAIN;
        if (request->operation == JOB_INSTANCE_EXIT) {
            reply->value = watch->status;
            reply->child_times = watch->times;
        } else {
            *link = watch->next;
            free(watch);
            --instance->exit_watch_count;
        }
        return 0;
    }
    // The sandboxed worker may wait for its own children but cannot query their CPU accounting.
    if (request->operation == JOB_WAIT_USAGE)
        return sample_native_child(host, request->target, &reply->child_times);
    if (request->operation == JOB_INSTANCE_SHARE) {
        reply->value = sender;
        *file = fcntl(instance->shared_fd, F_DUPFD_CLOEXEC, 0);
        return *file < 0 ? errno : 0;
    }
    if (request->operation == JOB_INSTANCE_MEMBER) {
        KernelPidRecord record;
        return darwin_error(kernel_ptable_get(&instance->table, request->target, &record));
    }
    if (request->operation == JOB_INSTANCE_HOST_MEMBER) {
        reply->value = member_host(instance, request->target);
        return 0;
    }
    if (request->operation == JOB_INSTANCE_DEATH_EPOCH) {
        instance_jobs_reap(instance);
        reply->value = (int32_t)instance->death_epoch;
        return 0;
    }
    if (request->operation == JOB_CHECKPOINT_RESTORED) {
        if (instance->restoring != sender) return EINVAL;
        instance->restoring = 0;
        instance->restored = 1;
        return 0;
    }
    if (request->operation == JOB_CHECKPOINT_REJECTED) {
        instance->capture_rejected = 1;
        return 0;
    }
    switch (request->operation) {
    case JOB_SERIAL_LIST:
        reply->serial_ports = instance->serial ? instance->serial->ports : 0;
        return 0;
    case JOB_SERIAL_OPEN:
        return darwin_serial_open(instance->serial, request->serial_port, (unsigned)request->argument, file);
    case JOB_SERIAL_IDENTIFY:
        reply->value = (int32_t)darwin_serial_identify(instance->serial, argument);
        return 0;
    case JOB_SERIAL_CONTROL: {
        unsigned port = darwin_serial_identify(instance->serial, argument);
        if (!port || port != request->serial_port) return ENOTTY;
        if ((uint32_t)request->argument == KERNEL_TCGETS) return darwin_tty_get_mode(argument, &reply->mode);
        return darwin_serial_control(argument, (uint32_t)request->argument, request->target, &reply->value);
    }
    }
    if (operation == JOB_TTY_OPEN) return open_master(instance, argument, &reply->value, file);
    if (operation == JOB_TTY_IDENTIFY) {
        for (InstancePty *term = instance->terminals; term; term = term->next) {
            if (!matches_terminal(term, argument, 0)) continue;
            reply->value = (int32_t)term->id;
            return 0;
        }
        return ENOTTY;
    }
    InstancePty *terminal = find_terminal(instance, request->terminal);
    switch (operation) {
    case JOB_TTY_PEER: {
        if (!terminal) return ENOENT;
        if (terminal->locked) return EIO;
        if (request->argument < 0 || request->argument > 2) return EINVAL;
        const int modes[] = {O_RDONLY, O_WRONLY, O_RDWR};
        *file = open(terminal->path, modes[request->argument] | O_NOCTTY | O_CLOEXEC);
        return *file < 0 ? errno : 0;
    }
    case JOB_TTY_LOCK:
        if (!terminal || !matches_terminal(terminal, argument, 1)) return ENOTTY;
        terminal->locked = request->argument != 0;
        return 0;
    case JOB_TTY_SET_SIZE: case JOB_TTY_GET_MODE: case JOB_TTY_SET_MODE: case JOB_TTY_BYTES:
        if (!terminal || !matches_terminal(terminal, argument, request->target)) return ENOTTY;
        if (operation == JOB_TTY_GET_MODE) return darwin_tty_get_mode(argument, &reply->mode);
        if (operation == JOB_TTY_SET_MODE) return darwin_tty_set_mode(argument, &request->mode, TCSANOW);
        if (operation == JOB_TTY_BYTES) return ioctl(argument, FIONREAD, &reply->value) ? errno : 0;
        _Static_assert(sizeof(struct winsize) == sizeof(request->window), "PTY window layout");
        return ioctl(argument, TIOCSWINSZ, request->window) ? errno : 0;
    default: return EINVAL;
    }
}

void instance_jobs_serve(InstanceJobs *instance, const JobRequest *request, int reply, int argument) {
    JobReply response = {.error = EINVAL};
    int file = -1;
    if (request->operation == JOB_TTY_SET_STREAM_MODE) {
        static const int actions[] = {TCSANOW, TCSADRAIN, TCSAFLUSH};
        if (argument >= 0 && request->argument >= 0 && request->argument < 3)
            response.error = darwin_tty_set_mode(argument, &request->mode, actions[request->argument]);
    } else if (instance) {
        pid_t sender;
        socklen_t size = sizeof(sender);
        if (getsockopt(reply, SOL_LOCAL, LOCAL_PEERPID, &sender, &size)) response.error = errno;
        else response.error = operate(instance, sender, request, argument, &response, &file);
    }
    ipc_send(reply, &response, sizeof(response), &file, file >= 0, MSG_DONTWAIT);
    if (file >= 0) close(file);
}
