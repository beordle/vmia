#include "instance_jobs.h"
#include "instance_record.h"
#include "host_abilities.h"
#include "../posix/ipc.h"
#include "abi/darwin/iokit.h"
#include "../posix/dialer_host.h"
#include "core/net/egress.h"
#include "core/net/socket_state.h"
#include "host/posix/errno_map.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "personality/darwin/state.h"
#include "personality/darwin/syscall.h"
#include "personality/darwin/shared.h"

#include <errno.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <mach/host_notify.h>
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
#include <uuid/uuid.h>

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
    if (instance->death_epoch_shared)
        atomic_store_explicit(instance->death_epoch_shared, instance->death_epoch, memory_order_release);
    if (instance->restoring == pid || instance->restoring == -1) instance->restoring = 0;
}

int instance_job_call(int broker, JobRequest request, int argument, JobReply *reply, int *file) {
    request.magic = INSTANCE_JOB_MAGIC;
    if (ipc_call(broker, &request, sizeof(request), argument, reply, sizeof(*reply), file)) return errno;
    if (reply->error && *file >= 0) { close(*file); *file = -1; }
    return reply->error;
}

static int child_cpu_times(pid_t child, int include_children, DarwinChildCpuTimes *times) {
    return darwin_host_child_cpu_times(child, include_children, &times->user_ns, &times->system_ns);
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

// A separate supervisor only maps a view for the duration of each operation.
// An embedded service owns one zero-filled mapping until all users have joined.
static KernelInstanceShared *shared_view(InstanceJobs *jobs) {
    if (jobs->local_shared) return jobs->local_shared;
    return host_memory_map(jobs->shared_fd, KERNEL_DARWIN_INSTANCE_BYTES);
}

static const KernelInstanceShared *shared_ro_view(InstanceJobs *jobs) {
    if (jobs->local_shared) return jobs->local_shared;
    if (!jobs->shared_ro && jobs->shared_fd >= 0) {
        void *ro = mmap(NULL, KERNEL_DARWIN_INSTANCE_BYTES, PROT_READ, MAP_SHARED, jobs->shared_fd, 0);
        if (ro != MAP_FAILED) jobs->shared_ro = ro;
    }
    return jobs->shared_ro;
}

static void release_view(InstanceJobs *jobs, KernelInstanceShared *shared) {
    if (!jobs->local_shared) host_memory_unmap(shared, KERNEL_DARWIN_INSTANCE_BYTES);
}

static int create_shared(InstanceJobs *jobs) {
    if (!darwin_host_abilities()->create_processes && !darwin_host_abilities()->owns_process) {
        void *area = mmap(NULL, KERNEL_DARWIN_INSTANCE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
        if (area != MAP_FAILED) jobs->local_shared = area;
    }
    if (!jobs->local_shared) {
        int64_t handle;
        int error = host_memory_create(KERNEL_DARWIN_INSTANCE_BYTES, &handle);
        if (error) return error;
        jobs->shared_fd = (int)handle;
        error = host_memory_grow(handle, NULL, 0, KERNEL_DARWIN_INSTANCE_BYTES);
        if (error) return error;
    }
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) return -LINUX_ENOMEM;
    KernelLocalInstance *format = kernel_local_instance_alloc();
    int error = format ? kernel_local_instance_init(format, shared, 1, NULL, NULL, NULL) : -LINUX_ENOMEM;
    if (!error) {
        kernel_darwin_instance_add(format);
        KernelDarwinIdentity *id = &kernel_darwin_shared_of(shared)->devices.identity;
        uuid_t session;
        uuid_generate_random(id->platform);
        uuid_unparse_upper(id->platform, id->platform_string);
        uuid_generate_random(session);
        uuid_unparse_upper(session, id->boot_session);
        kernel_local_instance_destroy(format);
    }
    kernel_local_instance_free(format);
    release_view(jobs, shared);
    if (!error) {
        if (jobs->local_shared) {
            jobs->death_epoch_shared = &jobs->local_shared->death_epoch;
        } else if (jobs->shared_fd >= 0) {
            _Static_assert(offsetof(KernelInstanceShared, death_epoch) +
                               sizeof(((KernelInstanceShared *)0)->death_epoch) <= 4096,
                           "death_epoch must fit on the first shared page");
            long page_size = sysconf(_SC_PAGESIZE);
            size_t map_size = page_size > 0 ? (size_t)page_size : 16384;
            void *hdr = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, jobs->shared_fd, 0);
            if (hdr != MAP_FAILED) {
                jobs->death_epoch_shared = &((KernelInstanceShared *)hdr)->death_epoch;
                jobs->death_epoch_map_size = map_size;
            }
        }
    }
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
    kernel_ptable_darwin_attach(table);
    table->lock_host = getpid();
}

typedef struct {
    InstanceJobs *jobs;
    KernelLocalInstance *view;
} InstanceChangeContext;

static int change_alive(void *context, int64_t host) {
    return shared_table_alive(((InstanceChangeContext *)context)->jobs, host);
}

static void change_notify(void *context, const KernelPidNotice *notice) {
    KernelWake *wake = &((InstanceChangeContext *)context)->view->wake;
    if (notice->channel && notice->pid > 0 && kernel_wake_channel_notify(wake, notice->pid, notice->channel)) return;
    camera_wake(NULL, notice->host, notice->events);
    kernel_wake_ring_host(wake, notice->host);
    if (notice->pid > 0) kernel_wake_ring_pid(wake, notice->pid);
}

enum InstanceChange { CAMERA_REMOVE, CAMERA_ADD, WATCH_CALENDAR, CALENDAR_CHANGE, CALENDAR_SET };
static int instance_change(InstanceJobs *jobs, enum InstanceChange change) {
    if (jobs->restoring) return EBUSY;
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) return ENOMEM;
    static const KernelWakeHost wake_host = {.wake = camera_wake};
    static const KernelProcessTableHost process_host = {
        .yield = shared_table_yield, .alive = change_alive, .notify = change_notify,
    };
    // The supervisor's own view of the instance, for as long as the change takes.
    KernelLocalInstance *view = kernel_local_instance_alloc();
    InstanceChangeContext context = {jobs, view};
    int error = view ? kernel_local_instance_init(view, shared, 0, &process_host, &wake_host, &context) : -LINUX_ENOMEM;
    if (!error) {
        view->processes.lock_host = getpid();
        if (change == CAMERA_ADD || change == CAMERA_REMOVE) {
            error = kernel_camera_set(&view->instance, change == CAMERA_ADD);
        } else {
            unsigned mask = (jobs->calendar_port[0] ? 1u : 0u) | (jobs->calendar_port[1] ? 2u : 0u);
            atomic_store(&kernel_darwin_shared_of(shared)->host_ports.calendar_mask, mask);
            if (change == WATCH_CALENDAR && jobs->calendar_port[1]) kernel_timerfd_monitor_realtime(&view->instance);
            if (!jobs->calendar_port[1]) atomic_store(&shared->events.realtime_monitored, 0);
            if (change == CALENDAR_SET) kernel_timerfd_realtime_changed(&view->instance);
            if (change != WATCH_CALENDAR) kernel_darwin_calendar_changed(&view->instance, change == CALENDAR_SET);
        }
        kernel_local_instance_destroy(view);
    }
    kernel_local_instance_free(view);
    release_view(jobs, shared);
    if (error == -LINUX_EOVERFLOW) return EOVERFLOW;
    return error == -LINUX_EBUSY ? EBUSY : error ? EIO : 0;
}

static void start_dials(InstanceJobs *jobs, const char *egress);

int instance_jobs_configure_darwin(InstanceJobs *instance, int boot_darwin, int external_darwin_root,
                                   unsigned sandbox_schema, int upper_fd, const uint8_t *vp_key) {
    if (!instance->local_shared && instance->shared_fd < 0) return EINVAL;
    KernelInstanceShared *shared = shared_view(instance);
    if (!shared) return ENOMEM;
    if (boot_darwin && upper_fd >= 0) {
        KernelDarwinIdentity *id = &kernel_darwin_shared_of(shared)->devices.identity;
        int error = darwin_vp_store_open(&instance->vp_store, upper_fd, id->platform, vp_key);
        if (error) {
            release_view(instance, shared);
            return error;
        }
        uuid_copy(id->platform, instance->vp_store.platform);
        uuid_unparse_upper(id->platform, id->platform_string);
    }
    if (boot_darwin) {
        shared->processes.flags |= KERNEL_PID_TABLE_DARWIN_BOOT;
        shared->processes.instance_personality = KERNEL_PERSONALITY_DARWIN; // before launchd is there
    }
    if (external_darwin_root) shared->processes.flags |= KERNEL_PID_TABLE_DARWIN_EXTERNAL_ROOT;
    if (getenv("ELFRUN_UNSANDBOXED")) shared->processes.flags |= KERNEL_PID_TABLE_DARWIN_UNSANDBOXED;
    kernel_darwin_shared_of(shared)->processes.sandbox_schema = sandbox_schema;
    release_view(instance, shared);
    return 0;
}

int instance_jobs_camera(InstanceJobs *jobs, int present) {
    return instance_change(jobs, present ? CAMERA_ADD : CAMERA_REMOVE);
}

// A host receive right accepts only one outstanding calendar subscription.
// Re-arm before waking readers. Only discontinuous SET events cancel timerfds.
static int watch_calendar(mach_port_t port, int type) {
    mach_port_t host = mach_host_self();
    kern_return_t result = host_request_notification(host, type, port);
    mach_port_deallocate(mach_task_self(), host);
    return result == KERN_SUCCESS;
}

static void close_calendar(InstanceJobs *jobs, int type) {
    mach_port_t port = jobs->calendar_port[type];
    if (port) mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    jobs->calendar_port[type] = MACH_PORT_NULL;
}

static void read_calendar(InstanceJobs *jobs) {
    if (jobs->restoring) return;
    for (int type = HOST_NOTIFY_CALENDAR_CHANGE; type <= HOST_NOTIFY_CALENDAR_SET; ++type) {
        mach_port_t port = jobs->calendar_port[type];
        if (!port) continue;
        struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } msg;
        mach_msg_return_t result = mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                                           0, sizeof(msg), port, 0, MACH_PORT_NULL);
        int set = type == HOST_NOTIFY_CALENDAR_SET;
        if (result != MACH_MSG_SUCCESS ||
            msg.header.msgh_id != (set ? HOST_CALENDAR_SET_REPLYID : HOST_CALENDAR_CHANGED_REPLYID)) continue;
        if (!watch_calendar(port, type)) close_calendar(jobs, type);
        instance_change(jobs, set ? CALENDAR_SET : CALENDAR_CHANGE);
    }
}

int instance_jobs_init(InstanceJobs *instance, const char *egress) {
    *instance = (InstanceJobs){.events = kqueue(), .shared_fd = -1, .record_fd = -1};
    if (instance->events < 0) return errno;
    if (fcntl(instance->events, F_SETFD, FD_CLOEXEC)) return errno;
    instance->records = calloc(1, sizeof(*instance->records));
    instance->holds = calloc(1, sizeof(*instance->holds));
    if (!instance->records || !instance->holds) return ENOMEM;
    int error = create_shared(instance);
    if (error) {
        return error == -LINUX_ENOMEM ? ENOMEM : EIO;
    }
    kernel_ptable_format(instance->records);
    kernel_ptable_attach(&instance->table, instance->records, NULL, NULL);
    for (int type = HOST_NOTIFY_CALENDAR_CHANGE; type <= HOST_NOTIFY_CALENDAR_SET; ++type) {
        mach_port_t *port = &instance->calendar_port[type];
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, port) == KERN_SUCCESS &&
            !watch_calendar(*port, type)) close_calendar(instance, type);
    }
    if (instance_change(instance, WATCH_CALENDAR)) {
        close_calendar(instance, HOST_NOTIFY_CALENDAR_CHANGE);
        close_calendar(instance, HOST_NOTIFY_CALENDAR_SET);
    }
    start_dials(instance, egress);
    return 0;
}

void instance_jobs_destroy(InstanceJobs *instance) {
    darwin_vp_store_close(&instance->vp_store);
    close_calendar(instance, HOST_NOTIFY_CALENDAR_CHANGE);
    close_calendar(instance, HOST_NOTIFY_CALENDAR_SET);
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
    if (instance->record_fd >= 0) close(instance->record_fd);
    instance->record_fd = -1;
    if (instance->death_epoch_map_size && instance->death_epoch_shared) {
        void *hdr = (char *)instance->death_epoch_shared - offsetof(KernelInstanceShared, death_epoch);
        munmap(hdr, instance->death_epoch_map_size);
    }
    instance->death_epoch_shared = NULL;
    instance->death_epoch_map_size = 0;
    if (instance->shared_ro) munmap((void *)instance->shared_ro, sizeof(*instance->shared_ro));
    instance->shared_ro = NULL;
    if (instance->local_shared) munmap(instance->local_shared, sizeof(*instance->local_shared));
    instance->local_shared = NULL;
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

static void instance_jobs_wake_host_requests(InstanceJobs *jobs, KernelInstanceShared *shared) {
    static const KernelWakeHost wake_host = {.wake = camera_wake};
    static const KernelProcessTableHost process_host = {.yield = shared_table_yield, .alive = shared_table_alive};
    KernelProcessTable table;
    KernelWake wake;
    kernel_ptable_attach(&table, &shared->processes, &process_host, jobs);
        kernel_ptable_darwin_attach(&table);
    table.lock_host = getpid();
    kernel_wake_init(&wake, &shared->wake, &table, &wake_host, NULL);
    kernel_wake_notify(&wake, &shared->events.host_requests, GUEST_EVENT_IN);
    kernel_wake_destroy(&wake);
}

void instance_jobs_pointer(InstanceJobs *jobs, uint32_t x, uint32_t y, uint32_t buttons) {
    if (x > DARWIN_HID_POINTER_AXIS_MAX || y > DARWIN_HID_POINTER_AXIS_MAX ||
        ((buttons & 0xffu) & ~DARWIN_HID_POINTER_BUTTONS)) return;
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) return;
    uint64_t report = x | ((uint64_t)y << 16) | ((uint64_t)(buttons & 0xffffffu) << 32);
    atomic_store(&kernel_darwin_shared_of(shared)->pointer, report);
    KernelDarwinDevices *devices = &kernel_darwin_shared_of(shared)->devices;
    uint64_t next = atomic_load(&devices->pointer_sequence) + 1;
    atomic_store(&devices->pointer_reports[next % KERNEL_DARWIN_POINTER_HISTORY], report);
    atomic_store(&devices->pointer_sequence, next);
    atomic_fetch_add_explicit(&shared->channels.activity_seq, 1, memory_order_release);
    instance_jobs_wake_host_requests(jobs, shared);
    release_view(jobs, shared);
}

void instance_jobs_keyboard(InstanceJobs *jobs, uint64_t report) {
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) return;
    atomic_store(&kernel_darwin_shared_of(shared)->keyboard, report);
    atomic_fetch_add_explicit(&shared->channels.activity_seq, 1, memory_order_release);
    instance_jobs_wake_host_requests(jobs, shared);
    release_view(jobs, shared);
}

void instance_jobs_hid_event(InstanceJobs *jobs, uint32_t kind, uint32_t flags, int32_t x, int32_t y, int32_t z) {
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) return;
    KernelDarwinDevices *devices = &kernel_darwin_shared_of(shared)->devices;
    uint64_t next = atomic_load_explicit(&devices->hid_event_seq, memory_order_relaxed) + 1;
    devices->hid_events[next % KERNEL_DARWIN_HID_RING_SIZE] = (KernelDarwinHidEvent){
        .kind = kind, .flags = flags, .x = x, .y = y, .z = z, .reserved = 0,
    };
    atomic_store_explicit(&devices->hid_event_seq, next, memory_order_release);
    atomic_fetch_add_explicit(&shared->channels.activity_seq, 1, memory_order_release);
    instance_jobs_wake_host_requests(jobs, shared);
    release_view(jobs, shared);
}

void instance_jobs_clipboard_set(InstanceJobs *jobs, const char *utf8, uint32_t length) {
    if (length > KERNEL_DARWIN_CLIPBOARD_MAX) length = KERNEL_DARWIN_CLIPBOARD_MAX;
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) return;
    KernelProcessTable table;
    attach_shared_table(jobs, shared, &table);
    KernelDarwinClipboard *cb = &kernel_darwin_shared_of(shared)->clipboard;
    kernel_ptable_lock_word(&table, &cb->lock);
    if (length && utf8) memcpy(cb->text, utf8, length);
    cb->length = length;
    cb->origin = 1; // host
    atomic_store(&cb->serial, atomic_load(&cb->serial) + 1);
    kernel_ptable_unlock_word(&cb->lock);
    release_view(jobs, shared);
}

int instance_jobs_clipboard_get(InstanceJobs *jobs, uint64_t previous, DarwinInstanceClipboardReply *reply,
                                char *buf, size_t cap) {
    *reply = (DarwinInstanceClipboardReply){0};
    const KernelInstanceShared *ro = shared_ro_view(jobs);
    if (ro) {
        uint64_t s = atomic_load(&kernel_darwin_shared_of(ro)->clipboard.serial);
        if (!s || s == previous) {
            reply->error = EAGAIN;
            return EAGAIN;
        }
    }
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) { reply->error = ENOMEM; return ENOMEM; }
    KernelProcessTable table;
    attach_shared_table(jobs, shared, &table);
    KernelDarwinClipboard *cb = &kernel_darwin_shared_of(shared)->clipboard;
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
    release_view(jobs, shared);
    return reply->error;
}

int instance_jobs_open_url_get(InstanceJobs *jobs, uint64_t previous, DarwinInstanceOpenUrlReply *reply,
                               char *buf, size_t cap) {
    *reply = (DarwinInstanceOpenUrlReply){0};
    const KernelInstanceShared *ro = shared_ro_view(jobs);
    if (ro) {
        uint64_t s = atomic_load(&kernel_darwin_shared_of(ro)->lsd.serial);
        if (!s || s == previous) {
            reply->error = EAGAIN;
            return EAGAIN;
        }
    }
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) { reply->error = ENOMEM; return ENOMEM; }
    KernelProcessTable table;
    attach_shared_table(jobs, shared, &table);
    KernelDarwinLaunchServices *lsd = &kernel_darwin_shared_of(shared)->lsd;
    kernel_ptable_lock_word(&table, &lsd->lock);
    uint64_t serial = atomic_load(&lsd->serial);
    if (!serial || serial == previous) {
        reply->error = EAGAIN;
    } else {
        uint32_t len = lsd->length;
        if (len >= KERNEL_DARWIN_OPEN_URL_MAX) len = KERNEL_DARWIN_OPEN_URL_MAX - 1;
        if (len > cap) len = (uint32_t)cap;
        if (len && buf) memcpy(buf, lsd->url, len);
        reply->serial = serial;
        reply->length = len;
    }
    kernel_ptable_unlock_word(&lsd->lock);
    release_view(jobs, shared);
    return reply->error;
}

void instance_jobs_display_resize(InstanceJobs *jobs, uint32_t width, uint32_t height, uint32_t scale) {
    if (width < 320 || width > 7680 || height < 240 || height > 4320) return;
    if (scale < 1 || scale > 4) scale = 1;
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) return;
    atomic_store(&kernel_darwin_shared_of(shared)->display_mode, (uint64_t)width | ((uint64_t)height << 16) | ((uint64_t)scale << 32));
    release_view(jobs, shared);
}

int instance_jobs_display_frame(InstanceJobs *jobs, uint64_t previous, DarwinInstanceFrame *frame, int *file) {
    *file = -1;
    KernelInstanceShared *shared = shared_view(jobs);
    if (!shared) return ENOMEM;
    KernelProcessTable table;
    KernelObjects objects;
    attach_shared_table(jobs, shared, &table);
    kernel_objects_attach(&objects, &shared->objects, &table);

    // Replacement retires the previous backing. Duplicate the descriptor while the
    // scanout still owns it so the viewer can map it after we unlock.
    KernelDarwinScanout *scanout = &kernel_darwin_shared_of(shared)->scanout;
    kernel_ptable_lock_word(&table, &scanout->lock);
    KernelObjectId surface = scanout->surface;
    uint64_t serial = ((uint64_t)surface.generation << 32) | surface.index;
    int error = EAGAIN;
    if (kernel_object_valid(surface) && serial != previous) {
        KernelObjectKey key;
        int64_t handle;
        if (kernel_object_key(&objects, surface, &key) || key.kind != KERNEL_OBJECT_BACKED_SURFACE ||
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
    release_view(jobs, shared);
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
    KernelInstanceShared *shared = shared_view(jobs);
    int published = 0;
    if (shared) {
        static const KernelWakeHost wake_host = {.wake = camera_wake};
        static const KernelProcessTableHost process_host = {.yield = shared_table_yield, .alive = shared_table_alive};
        KernelProcessTable table;
        KernelWake wake;
        kernel_ptable_attach(&table, &shared->processes, &process_host, jobs);
        kernel_ptable_darwin_attach(&table);
        table.lock_host = getpid();
        kernel_wake_init(&wake, &shared->wake, &table, &wake_host, NULL);
        Instance view = {.processes = &table, .inet_sockets = &shared->inet_sockets, .wake = &wake};
        published = kernel_socket_dial_publish(&view, &ended);
        kernel_wake_destroy(&wake);
        release_view(jobs, shared);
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

void instance_jobs_broker(InstanceJobs *jobs, const KernelBrokerRequest *request, int reply, int argument) {
    KernelBrokerReply response = {.error = -LINUX_ENOSYS, .handle = -1};
    int64_t handle = -1;
    pid_t sender;
    socklen_t size = sizeof(sender);
    if (getsockopt(reply, SOL_LOCAL, LOCAL_PEERPID, &sender, &size)) response.error = -LINUX_EPERM;
    else if (request->operation != KERNEL_BROKER_IMPORT)
        kernel_broker_serve(&broker_host, jobs, jobs->holds, sender, request, sizeof(*request), argument, &response, &handle);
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
    read_calendar(instance);
    struct timespec now = {0};
    struct kevent ready[32];
    int count;
    while ((count = kevent(instance->events, NULL, 0, ready, 32, &now)) > 0) {
        for (int i = 0; i < count; ++i) {
            if (ready[i].filter == EVFILT_SIGNAL && !instance->stop_signal)
                instance->stop_signal = (int)ready[i].ident;
            if (ready[i].filter == EVFILT_PROC) {
                InstanceExitWatch *watch = ready[i].udata;
                if (watch && (ready[i].fflags & NOTE_EXITSTATUS)) record_exit(watch, &ready[i]);
                // Only the supervisor's direct children request detail. Keep
                // these optional hints separate from the authoritative wait.
                if (!watch && instance->history && (ready[i].fflags & NOTE_EXIT_DETAIL)) {
                    unsigned bits = (unsigned)ready[i].data & NOTE_EXIT_DETAIL_MASK;
                    unsigned cause = bits & NOTE_EXIT_MEMORY ? REC_HOST_MEMORY :
                                     bits & NOTE_EXIT_CSERROR ? REC_HOST_CODE_SIGNATURE :
                                     bits & NOTE_EXIT_DECRYPTFAIL ? REC_HOST_DECRYPT : REC_HOST_UNSPECIFIED;
                    instance_record(instance->history, REC_EXIT_DETAIL, cause, getpid(),
                                    (pid_t)ready[i].ident, 0, 0, 0);
                }
                int32_t guest = kernel_ptable_pid_of_host(&instance->table, (int64_t)ready[i].ident);
                if (guest) jobs_exit(instance, guest);
            }
        }
    }
}

static int register_process(InstanceJobs *instance, pid_t host, int32_t guest, int32_t creator,
                             unsigned options, uint64_t identity, struct timeval started) {
    if (host <= 1 || guest < 1) return EEXIST;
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
    int detail = !watch && instance->history && !instance->history->filter_tid;
    if (detail) change.fflags |= NOTE_EXIT_DETAIL | NOTE_EXITSTATUS;
    int result = kevent(instance->events, &change, 1, NULL, 0, NULL);
    if (result && detail) {
        change.fflags = NOTE_EXIT;
        result = kevent(instance->events, &change, 1, NULL, 0, NULL);
    }
    if (!result) {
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
    if (!guest && instance->restoring) return EBUSY;
    if (guest && !instance->restoring) {
        int32_t member;
        if (kernel_ptable_list(&instance->table, 0, 0, &member, 1)) return EBUSY;
    }
    // The supervisor does not see M:N guest threads. Keep fresh exec workers out of
    // their allocator's range, even after Darwin wraps its native PIDs.
    if (!guest && instance->started && host > INT32_MAX - KERNEL_PID_MAX) return EOVERFLOW;
    int32_t visible = guest > 0 ? guest : guest < 0 ? host : instance->started ? KERNEL_PID_MAX + host : 1;
    int error = register_process(instance, host, visible, 0, 0, 0, (struct timeval){0});
    if (error == EEXIST && guest > 0 && instance->restoring) {
        // Multi-process session restore: leader already restored SNAPSHOT_PROCESS_TABLE with this
        // peer's PID; bind the peer's host PID directly.
        error = darwin_error(kernel_ptable_set_host(&instance->table, guest, host, 0));
    }
    if (!error) {
        instance->started = 1;
        if (guest && !instance->restoring) instance->restoring = guest;
    }
    return error;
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
    if (request->operation == JOB_RECORDING) {
        if (instance->record_fd < 0) return ENOENT;
        *file = fcntl(instance->record_fd, F_DUPFD_CLOEXEC, 0);
        return *file < 0 ? errno : 0;
    }
    if (request->operation == JOB_INSTANCE_SHARE) {
        reply->recording = instance->record_fd >= 0;
        reply->restoring = instance->restoring != 0;
        reply->value = sender;
        if (instance->local_shared) return 0; // metadata only, no address on the wire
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
        instance->restoring = 0;
        return 0;
    }
    if (request->operation == JOB_CHECKPOINT_REJECTED) return 0;
    switch (request->operation) {
    case JOB_SERIAL_LIST:
        reply->serial_ports = instance->serial ? instance->serial->ports : 0;
        return 0;
    case JOB_SERIAL_OPEN:
        return host_serial_open(instance->serial, request->serial_port, (unsigned)request->argument, file);
    case JOB_SERIAL_IDENTIFY:
        reply->value = (int32_t)host_serial_identify(instance->serial, argument);
        return 0;
    case JOB_SERIAL_CONTROL: {
        unsigned port = host_serial_identify(instance->serial, argument);
        if (!port || port != request->serial_port) return ENOTTY;
        if ((uint32_t)request->argument == KERNEL_TCGETS) return darwin_tty_get_mode(argument, &reply->mode);
        return darwin_serial_control(argument, (uint32_t)request->argument, request->target, &reply->value);
    }
    case JOB_GPU_CONNECT: {
        // The request owns argument until the broker returns. Give the service
        // its own reference to the worker's connected Unix stream.
        pid_t peer;
        int type;
        socklen_t size = sizeof(peer);
        if (argument < 0 || getsockopt(argument, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) || peer != host)
            return EINVAL;
        size = sizeof(type);
        if (getsockopt(argument, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_STREAM) return EINVAL;
        if (instance->gpu_channel > 0) {
            // Only the launcher can reach the Metal compiler after the supervisor fork.
            unsigned char start = 1, accepted = 0;
            if (ipc_send(instance->gpu_channel, &start, 1, &argument, 1, 0)) return errno;
            ssize_t n;
            do { n = read(instance->gpu_channel, &accepted, 1); } while (n < 0 && errno == EINTR);
            return n == 1 && accepted ? 0 : EIO;
        }
        if (!instance->start_gpu_server) return ENOTSUP;
        int server = fcntl(argument, F_DUPFD_CLOEXEC, 0);
        if (server < 0) return errno;
        if (instance->start_gpu_server(server)) {
            close(server);
            return EIO;
        }
        return 0;
    }
    default:
        return EINVAL;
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
