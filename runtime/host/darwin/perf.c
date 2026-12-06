// A per-VMIA-run perf event source for the shadow workers. The control table and ring backing
// are inherited by the native fork. Guest mappings expose only the selected event's ring.
#include "perf.h"
#include "signal_mailbox_internal.h"
#include "abi/x86_64/context.h"
#include "core/event/perf_abi.h"
#include "core/errno_map.h"
#include "core/task/sys_cred.h"
#include "core/fs/kernfs.h"
#include "core/task/task.h"
#include "core/task/clock.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum {
    PERF_CPU_CLOCK = 0,
    BACKING_SIZE = 256 * 1024 * 1024,
    MAX_RING = 64 * 1024 * 1024,
    SYSCALL_LIMIT = 1024,
    PERF_SLOTS = DARWIN_PERF_EVENTS + 3 * 64,
    PERF_DATA_HEAD = 1024,
    PERF_DATA_TAIL = 1032,
    PERF_DATA_OFFSET = 1040,
    PERF_DATA_SIZE = 1048,
    READ_FORMAT_ID = 1u << 2, READ_FORMAT_LOST = 1u << 4,
    PERF_CLOEXEC = LINUX_PERF_FLAG_FD_CLOEXEC,
};

typedef struct {
    uint64_t id;
    uint32_t index;
} EventKey;

typedef struct {
    uint64_t id, head, lost, total_lost, count, enabled_at;
    int32_t owner, target, target_pid, cpu;
    int enabled, filtered, ended;
    LinuxPerfAttrPrefix attr;
    uint64_t syscalls[SYSCALL_LIMIT / 64];
    EventKey output;
    size_t map_size, offset, data_offset, data_size;
} PerfEvent;

typedef struct {
    _Atomic uint32_t active;
    _Atomic int32_t targets[DARWIN_PERF_EVENTS];
    _Atomic uint64_t serial;
    size_t used;
    PerfEvent events[PERF_SLOTS];
} PerfSession;

typedef struct {
    EventKey key;
    int32_t owner;
    unsigned flags;
    GuestFdTable *files;
} PerfFile;

static PerfSession *session;
static unsigned char *backing;
static int backing_fd = -1;
static pthread_mutex_t local_lock = PTHREAD_MUTEX_INITIALIZER;
static const KernelFileOps file_ops;

static void lock_table(short type) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_len = 1};
    while (fcntl(backing_fd, F_SETLKW, &lock) < 0) {
        if (errno != EINTR) abort();
    }
}

static void lock(void) {
    pthread_mutex_lock(&local_lock);
    lock_table(F_WRLCK);
}

static void unlock(void) {
    lock_table(F_UNLCK);
    pthread_mutex_unlock(&local_lock);
}

int darwin_perf_init(void) {
    char path[] = "/private/tmp/elfrun-perf.XXXXXX";
    backing_fd = mkstemp(path);
    if (backing_fd < 0) return -linux_errno_from_posix(errno);
    if (unlink(path) || fcntl(backing_fd, F_SETFD, FD_CLOEXEC) || ftruncate(backing_fd, BACKING_SIZE))
        goto fail;
    backing = mmap(NULL, BACKING_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, backing_fd, 0);
    if (backing == MAP_FAILED) goto fail;
    session = mmap(NULL, sizeof(*session), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (session == MAP_FAILED) {
        int error = errno;
        munmap(backing, BACKING_SIZE);
        errno = error;
        goto fail;
    }
    return 0;

fail: {
        int error = errno;
        close(backing_fd);
        return -linux_errno_from_posix(error);
    }
}

void darwin_perf_after_fork(void) {
    local_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
}

static PerfEvent *event_at(EventKey key) {
    if (!key.id || key.index >= PERF_SLOTS) return NULL;
    PerfEvent *event = &session->events[key.index];
    return event->id == key.id ? event : NULL;
}

static int cpu_clock(const PerfEvent *event) {
    return event->attr.type == LINUX_PERF_TYPE_SOFTWARE && event->attr.config == PERF_CPU_CLOCK;
}

static uint64_t elapsed_clock(const PerfEvent *event) {
    return event->enabled && cpu_clock(event) ? (uint64_t)kernel_clock_monotonic_ns() - event->enabled_at : 0;
}

static void set_enabled(PerfEvent *event, unsigned index, int enabled) {
    if (cpu_clock(event) && event->enabled != enabled) {
        if (enabled) event->enabled_at = (uint64_t)kernel_clock_monotonic_ns();
        else event->count += elapsed_clock(event);
    }
    event->enabled = enabled;
    if (index >= DARWIN_PERF_EVENTS || event->attr.type != LINUX_PERF_TYPE_TRACEPOINT) return;
    uint32_t bit = UINT32_C(1) << index;
    if (enabled) atomic_fetch_or_explicit(&session->active, bit, memory_order_release);
    else atomic_fetch_and_explicit(&session->active, ~bit, memory_order_release);
}

static _Atomic uint64_t *metadata(const PerfEvent *event, size_t field) {
    return (_Atomic uint64_t *)(backing + event->offset + field);
}

void darwin_perf_inherit(DarwinPerfTask *child, const DarwinPerfTask *parent, int32_t tid) {
    DarwinPerfTask inherited = {0};
    if (!atomic_load_explicit(&session->serial, memory_order_relaxed)) return;
    lock();
    for (unsigned i = 0; i < DARWIN_PERF_EVENTS; ++i) {
        PerfEvent *event = &session->events[i];
        if (event->id && (event->attr.flags & LINUX_PERF_ATTR_INHERIT) &&
            (event->target == tid || event->id == parent->inherited[i]))
            inherited.inherited[i] = event->id;
    }
    unlock();
    *child = inherited;
}

void darwin_perf_exec(int32_t tid) {
    if (!atomic_load_explicit(&session->serial, memory_order_relaxed)) return;
    lock();
    for (unsigned i = 0; i < DARWIN_PERF_EVENTS; ++i) {
        PerfEvent *event = &session->events[i];
        if (event->id && event->target == tid && (event->attr.flags & LINUX_PERF_ATTR_ENABLE_ON_EXEC)) {
            event->attr.flags &= ~(uint64_t)LINUX_PERF_ATTR_ENABLE_ON_EXEC;
            set_enabled(event, i, 1);
        }
    }
    unlock();
}

void darwin_perf_exit(int32_t pid, int32_t tid) {
    if (!atomic_load_explicit(&session->serial, memory_order_relaxed)) return;
    lock();
    for (unsigned i = 0; i < PERF_SLOTS; ++i) {
        PerfEvent *event = &session->events[i];
        if (!event->id) continue;
        if (!tid && event->owner == pid) {
            set_enabled(event, i, 0);
            *event = (PerfEvent){0};
        } else if (event->target_pid == pid && (!tid || event->target == tid)) {
            event->ended = 1;
            event->target = 0;
            if (i < DARWIN_PERF_EVENTS) atomic_store_explicit(&session->targets[i], 0, memory_order_relaxed);
        }
    }
    unlock();
}

static void append_ring(const PerfEvent *event, uint64_t head, const void *data, size_t size) {
    unsigned char *ring = backing + event->offset + event->data_offset;
    size_t start = head & (event->data_size - 1);
    size_t first = event->data_size - start;
    if (first > size) first = size;
    memcpy(ring + start, data, first);
    if (first < size) memcpy(ring, (const char *)data + first, size - first);
}

static void append_lost(PerfEvent *ring, const PerfEvent *event, size_t remaining,
                        uint64_t pid_tid, uint64_t timestamp) {
    union {
        uint64_t words[9];
        LinuxPerfRecordHeader header;
    } record = {.header = {.type = LINUX_PERF_RECORD_LOST}};
    record.words[1] = event->id;
    record.words[2] = ring->lost;
    size_t next = 3;
    if (event->attr.flags & LINUX_PERF_ATTR_SAMPLE_ID_ALL) {
        uint64_t type = event->attr.sample_type;
        if (type & LINUX_PERF_SAMPLE_TID) record.words[next++] = pid_tid;
        if (type & LINUX_PERF_SAMPLE_TIME) record.words[next++] = timestamp;
        if (type & LINUX_PERF_SAMPLE_ID) record.words[next++] = event->id;
        if (type & LINUX_PERF_SAMPLE_STREAM_ID) record.words[next++] = event->id;
        if (type & LINUX_PERF_SAMPLE_CPU) record.words[next++] = 0;
        if (type & LINUX_PERF_SAMPLE_IDENTIFIER) record.words[next++] = event->id;
    }
    record.header.size = (uint16_t)(next * sizeof(uint64_t));
    if (record.header.size > remaining) return;
    append_ring(ring, ring->head, &record, record.header.size);
    ring->head += record.header.size;
    ring->lost = 0;
}

static void emit(PerfEvent *ring, PerfEvent *event, const void *data, size_t size,
                 uint64_t pid_tid, uint64_t timestamp) {
    uint64_t tail = atomic_load_explicit(metadata(ring, PERF_DATA_TAIL), memory_order_acquire);
    if (tail > ring->head || ring->head - tail > ring->data_size) tail = ring->head;
    size_t remaining = ring->data_size - (size_t)(ring->head - tail);
    if (size > remaining) {
        ++ring->lost;
        ++event->total_lost;
        return;
    }
    if (ring->lost) append_lost(ring, event, remaining - size, pid_tid, timestamp);
    append_ring(ring, ring->head, data, size);
    ring->head += size;
    atomic_store_explicit(metadata(ring, PERF_DATA_HEAD), ring->head, memory_order_release);
}

static void sample(PerfEvent *event, const KernelTask *task, const GuestSyscall *call, int entering,
                   int64_t result, uint64_t timestamp) {
    if (event->attr.type != LINUX_PERF_TYPE_TRACEPOINT ||
        event->attr.config != (entering ? LINUX_TRACE_SYS_ENTER : LINUX_TRACE_SYS_EXIT))
        return;
    uint64_t nr = call->number;
    if (event->filtered &&
        (nr >= SYSCALL_LIMIT || !(event->syscalls[nr / 64] & (UINT64_C(1) << (nr % 64))))) return;
    ++event->count;
    PerfEvent *ring = event->output.id ? event_at(event->output) : event;
    if (!ring || !ring->data_size) return;
    union {
        uint64_t words[24];
        LinuxPerfRecordHeader header;
    } record = {.header = {.type = LINUX_PERF_RECORD_SAMPLE, .misc = LINUX_PERF_MISC_USER}};
    uint64_t type = event->attr.sample_type;
    size_t next = 1;
    if (type & LINUX_PERF_SAMPLE_IDENTIFIER) record.words[next++] = event->id;
    if (type & LINUX_PERF_SAMPLE_IP) record.words[next++] = call->regs->rip;
    uint64_t pid_tid = (uint32_t)task->process->pid | ((uint64_t)(uint32_t)task->tid << 32);
    if (type & LINUX_PERF_SAMPLE_TID) record.words[next++] = pid_tid;
    if (type & LINUX_PERF_SAMPLE_TIME) record.words[next++] = timestamp;
    if (type & LINUX_PERF_SAMPLE_ADDR) record.words[next++] = 0;
    if (type & LINUX_PERF_SAMPLE_ID) record.words[next++] = event->id;
    if (type & LINUX_PERF_SAMPLE_STREAM_ID) record.words[next++] = event->id;
    if (type & LINUX_PERF_SAMPLE_CPU) record.words[next++] = 0;
    if (type & LINUX_PERF_SAMPLE_PERIOD) record.words[next++] = 1;
    if (type & LINUX_PERF_SAMPLE_RAW) {
        LinuxRawSyscall raw = {.type = (uint16_t)event->attr.config, .pid = task->tid, .syscall = (int64_t)nr};
        if (entering) memcpy(raw.args, call->args, sizeof(raw.args));
        else raw.args[0] = (uint64_t)result;
        uint32_t len = entering ? sizeof(raw) : offsetof(LinuxRawSyscall, args) + sizeof(raw.args[0]);
        unsigned char *dest = (unsigned char *)&record.words[next];
        memcpy(dest, &len, sizeof(len));
        memcpy(dest + sizeof(len), &raw, len);
        next += (sizeof(len) + len + 7) / 8;
    }
    record.header.size = (uint16_t)(next * sizeof(uint64_t));
    emit(ring, event, &record, record.header.size, pid_tid, timestamp);
}

void darwin_perf_syscall(const DarwinPerfTask *perf, const KernelTask *task, const GuestSyscall *call,
                         int entering, int64_t result) {
    int32_t tid = task->tid;
    uint32_t active = atomic_load_explicit(&session->active, memory_order_acquire);
    uint32_t interested = 0;
    for (uint32_t scan = active; scan; scan &= scan - 1) {
        unsigned i = (unsigned)__builtin_ctz(scan);
        if (perf->inherited[i] || atomic_load_explicit(&session->targets[i], memory_order_relaxed) == tid)
            interested |= UINT32_C(1) << i;
    }
    if (!interested) return;
    uint64_t stamp = (uint64_t)kernel_clock_monotonic_ns();
    lock();
    for (; interested; interested &= interested - 1) {
        unsigned i = (unsigned)__builtin_ctz(interested);
        PerfEvent *event = &session->events[i];
        if (event->enabled && (event->target == tid || perf->inherited[i] == event->id))
            sample(event, task, call, entering, result, stamp);
    }
    unlock();
}

static uint32_t poll_mask(void *object) {
    const PerfFile *file = object;
    if (file->owner != getpid()) return 0;
    lock();
    const PerfEvent *event = event_at(file->key);
    uint32_t ready = event && event->ended ? 0x10 : 0; // POLLHUP
    if (event && event->data_size &&
        event->head != atomic_load_explicit(metadata(event, PERF_DATA_TAIL), memory_order_acquire))
        ready |= 1; // POLLIN
    unlock();
    return ready;
}

static int64_t next_check(void *object, uint32_t interest) {
    const PerfFile *file = object;
    // Guest poll can sleep without a host descriptor. A short rescan also covers rings produced
    // by workers that were forked before the event fd was installed.
    return file->owner == getpid() && (interest & 1) ? kernel_clock_monotonic_ns() + 5000000 : -1;
}

static int get_flags(void *object) { return (int)((PerfFile *)object)->flags; }

static int set_flags(void *object, unsigned flags) {
    ((PerfFile *)object)->flags = flags;
    return 0;
}

static int64_t read_count(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    const PerfFile *file = object;
    if (file->owner != getpid()) return -LINUX_EOPNOTSUPP;
    lock();
    const PerfEvent *event = event_at(file->key);
    if (!event) {
        unlock();
        return -LINUX_EBADF;
    }
    uint64_t values[3] = {event->count + elapsed_clock(event)};
    size_t words = 1;
    if (event->attr.read_format & READ_FORMAT_ID) values[words++] = event->id;
    if (event->attr.read_format & READ_FORMAT_LOST) values[words++] = event->total_lost;
    size_t size = words * sizeof(values[0]);
    unlock();
    if (length < size) return -LINUX_ENOSPC;
    memcpy(buffer, values, size);
    return (int64_t)size;
}

// perf trace emits a disjunction of numeric syscall IDs for an inclusion list.
static int syscall_filter(const char *text, uint64_t bits[SYSCALL_LIMIT / 64]) {
    for (;;) {
        while (isspace((unsigned char)*text) || *text == '(') ++text;
        if (strncmp(text, "id", 2)) return -LINUX_EINVAL;
        text += 2;
        while (isspace((unsigned char)*text)) ++text;
        if (strncmp(text, "==", 2)) return -LINUX_EINVAL;
        text += 2;
        char *end;
        errno = 0;
        unsigned long id = strtoul(text, &end, 10);
        if (end == text || errno || id >= SYSCALL_LIMIT) return -LINUX_EINVAL;
        bits[id / 64] |= UINT64_C(1) << (id % 64);
        text = end;
        while (isspace((unsigned char)*text) || *text == ')') ++text;
        if (!*text) return 0;
        if (strncmp(text, "||", 2)) return -LINUX_EINVAL;
        text += 2;
    }
}

static int64_t event_ioctl(void *object, uint32_t request, void *arg) {
    const PerfFile *file = object;
    if (file->owner != getpid()) return -LINUX_EOPNOTSUPP;
    uint64_t filter[SYSCALL_LIMIT / 64] = {0};
    int set_filter = request == LINUX_PERF_IOC_SET_FILTER;
    if (set_filter) {
        char text[4096];
        int error = guest_copy_string(kernel_current->process->memory, *(uint64_t *)arg, text, sizeof(text));
        if (!error) error = syscall_filter(text, filter);
        if (error) return error;
    }
    lock();
    PerfEvent *event = event_at(file->key);
    int error = 0;
    if (!event) error = -LINUX_EBADF;
    else switch (request) {
    case LINUX_PERF_IOC_ENABLE: set_enabled(event, file->key.index, 1); break;
    case LINUX_PERF_IOC_DISABLE: set_enabled(event, file->key.index, 0); break;
    case LINUX_PERF_IOC_RESET:
        event->count = 0;
        if (cpu_clock(event) && event->enabled) event->enabled_at = (uint64_t)kernel_clock_monotonic_ns();
        break;
    case LINUX_PERF_IOC_ID: memcpy(arg, &event->id, sizeof(event->id)); break;
    case LINUX_PERF_IOC_SET_FILTER:
        memcpy(event->syscalls, filter, sizeof(filter));
        event->filtered = 1;
        break;
    case LINUX_PERF_IOC_SET_OUTPUT: {
        int fd = (int)(uint32_t)*(uint64_t *)arg;
        if (fd == -1) {
            event->output = (EventKey){0};
            break;
        }
        const GuestFdResource *resource = guest_fd_get(file->files, fd);
        const PerfFile *output = resource && resource->ops == &file_ops ? resource->metadata : NULL;
        const PerfEvent *target = output && output->owner == file->owner ? event_at(output->key) : NULL;
        if (!target || target == event || (target->target != event->target || target->cpu != event->cpu)) error = -LINUX_EINVAL;
        else event->output = output->key;
        break;
    }
    default: error = -LINUX_ENOTTY; break;
    }
    unlock();
    return error;
}

static void event_close(void *object) {
    PerfFile *file = object;
    if (file->owner == getpid()) {
        lock();
        PerfEvent *event = event_at(file->key);
        if (event) {
            set_enabled(event, file->key.index, 0);
            *event = (PerfEvent){0};
        }
        unlock();
    }
    free(file);
}

static const KernelFileOps file_ops = {
    .read = read_count, .ioctl = event_ioctl, .poll_mask = poll_mask, .next_deadline_ns = next_check,
    .get_flags = get_flags, .set_flags = set_flags, .close = event_close,
};

static int validate_attr(const LinuxPerfAttrPrefix *attr) {
    if (attr->type == LINUX_PERF_TYPE_SOFTWARE) {
        if (attr->config != LINUX_PERF_SW_DUMMY && attr->config != PERF_CPU_CLOCK) return -LINUX_ENOENT;
        if (attr->config == PERF_CPU_CLOCK && (attr->period || attr->sample_type)) return -LINUX_EOPNOTSUPP;
    } else if (attr->type != LINUX_PERF_TYPE_TRACEPOINT ||
               (attr->config != LINUX_TRACE_SYS_ENTER && attr->config != LINUX_TRACE_SYS_EXIT)) {
        return -LINUX_ENOENT;
    }
    uint64_t samples = LINUX_PERF_SAMPLE_IP | LINUX_PERF_SAMPLE_TID | LINUX_PERF_SAMPLE_TIME |
        LINUX_PERF_SAMPLE_ADDR | LINUX_PERF_SAMPLE_ID | LINUX_PERF_SAMPLE_CPU | LINUX_PERF_SAMPLE_PERIOD |
        LINUX_PERF_SAMPLE_STREAM_ID | LINUX_PERF_SAMPLE_RAW | LINUX_PERF_SAMPLE_IDENTIFIER;
    if ((attr->sample_type & ~samples) || (attr->read_format & ~(uint64_t)(READ_FORMAT_ID | READ_FORMAT_LOST)) ||
        (attr->flags & (LINUX_PERF_ATTR_FREQ | LINUX_PERF_ATTR_WRITE_BACKWARD)) || attr->period > 1)
        return -LINUX_EOPNOTSUPP;
    return 0;
}

static int allowed_target(KernelTask *task, int32_t tid, int32_t *pid) {
    if (tid == task->tid) {
        *pid = task->process->pid;
        return 0;
    }
    darwin_mailbox_lock();
    const DarwinMailboxMember *target = darwin_mailbox_member(tid);
    int error = target ? kernel_ptrace_may_attach(kernel_task_cred(task), &target->credentials, target->dumpable)
                       : -LINUX_ESRCH;
    if (!error) *pid = target->pid;
    darwin_mailbox_unlock();
    return error;
}

int64_t darwin_perf_open(KernelTask *task, GuestFdTable *files, const uint64_t args[6]) {
    int32_t tid = (int32_t)args[1], cpu = (int32_t)args[2], group = (int32_t)args[3];
    if (tid < -1 || cpu < -1 || (cpu >= 0 && cpu >= kernel_online_cpus())) return -LINUX_EINVAL;
    if (group != -1 || (args[4] & ~(uint64_t)PERF_CLOEXEC)) return -LINUX_EOPNOTSUPP;
    if (!tid) tid = task->tid;
    LinuxPerfAttrPrefix attr;
    if (guest_copy_in(task->process->memory, args[0], &attr, sizeof(attr))) return -LINUX_EFAULT;
    if (attr.size && attr.size < sizeof(attr)) return -LINUX_E2BIG;
    int error = validate_attr(&attr);
    int32_t pid = 0;
    if (!error && tid == -1 && (attr.type != LINUX_PERF_TYPE_SOFTWARE ||
                                attr.config != PERF_CPU_CLOCK || cpu < 0)) error = -LINUX_EACCES;
    if (!error && tid > 0) error = allowed_target(task, tid, &pid);
    if (error) return error;

    PerfFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->owner = task->process->pid;
    file->files = files;
    file->flags = KOPEN_RDWR;
    lock();
    // getcpu() exposes CPU 0 for the shadow executor. Other online CPUs can have
    // perf fds and buffers, with no shadow syscall samples assigned to them.
    unsigned first = cpu > 0 ? DARWIN_PERF_EVENTS : 0;
    unsigned limit = cpu > 0 ? PERF_SLOTS : DARWIN_PERF_EVENTS;
    for (unsigned i = first; i < limit; ++i) {
        PerfEvent *event = &session->events[i];
        if (event->id) continue;
        uint64_t id = atomic_fetch_add_explicit(&session->serial, 1, memory_order_relaxed) + 1;
        *event = (PerfEvent){.id = id, .owner = file->owner, .target = tid, .target_pid = pid,
                             .cpu = cpu, .attr = attr};
        file->key = (EventKey){event->id, i};
        if (i < DARWIN_PERF_EVENTS) atomic_store_explicit(&session->targets[i], tid, memory_order_relaxed);
        if (!(attr.flags & LINUX_PERF_ATTR_DISABLED)) set_enabled(event, i, 1);
        break;
    }
    unlock();
    if (!file->key.id) {
        free(file);
        return -LINUX_ENOSPC;
    }
    GuestFdResource resource = {.metadata = file, .ops = &file_ops, .kind = GUEST_FILE_KERNEL};
    return guest_fd_add(files, resource, args[4] & PERF_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

int darwin_perf_mmap(const GuestFdResource *resource, uint64_t args[6], int *fd) {
    if (resource->ops != &file_ops) return 0;
    const PerfFile *file = resource->metadata;
    if (file->owner != getpid()) return -LINUX_EOPNOTSUPP;
    size_t page = kernel_current->process->memory->page_size;
    size_t alignment = (size_t)getpagesize();
    size_t length = args[1];
    if (args[5] || (args[3] & 0x0f) != 1 || (args[2] & ~UINT64_C(3)) ||
        length < page || length > MAX_RING || length % page) return -LINUX_EINVAL;
    size_t data = length - page;
    if (data & (data - 1)) return -LINUX_EINVAL;
    // Retired mappings can remain open after close. Never reuse a slice in this session.
    size_t reserved = (length + alignment - 1) & ~(alignment - 1);
    lock();
    PerfEvent *event = event_at(file->key);
    int error = 0;
    if (!event) error = -LINUX_EBADF;
    else if (event->map_size && length != event->map_size) error = -LINUX_EINVAL;
    else if (!event->map_size && reserved > BACKING_SIZE - session->used) error = -LINUX_ENOSPC;
    else {
        if (!event->map_size) {
            event->offset = session->used;
            session->used += reserved;
            event->map_size = length;
            event->data_offset = page;
            event->data_size = data;
            atomic_store_explicit(metadata(event, PERF_DATA_OFFSET), page, memory_order_relaxed);
            atomic_store_explicit(metadata(event, PERF_DATA_SIZE), data, memory_order_relaxed);
        }
        args[5] = event->offset;
        *fd = backing_fd;
    }
    unlock();
    return error ? error : 1;
}
