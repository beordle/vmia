// perf_event_open as perf and its libraries use it: software counters and their read formats,
// syscall tracepoints with their tracefs formats, filters, mmap rings (records, wake-ups, LOST and
// the reuse of their space), inheritance across threads and fork, a forked child reading an
// inherited descriptor, events on another process and on CPU 0, and the errors of what is not
// supported. It runs the same on Linux, as root.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition, ...)                                                    \
    do {                                                                         \
        if (!(condition)) {                                                      \
            fprintf(stderr, "perf-events: line %d: ", __LINE__);                 \
            fprintf(stderr, __VA_ARGS__);                                        \
            fprintf(stderr, " (errno %d)\n", errno);                             \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

static long page;

static int perf_open(struct perf_event_attr *attr, pid_t pid, int cpu) {
    attr->size = sizeof(*attr);
    return (int)syscall(SYS_perf_event_open, attr, pid, cpu, -1, PERF_FLAG_FD_CLOEXEC);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t cpu_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

// Uses `ms` of this thread's CPU time, however busy the machine is.
static void spin_ms(unsigned ms) {
    uint64_t end = cpu_ns() + ms * 1000000ull;
    volatile unsigned sink = 0;
    while (cpu_ns() < end) ++sink;
}

static void getppid_times(unsigned count) {
    for (unsigned i = 0; i < count; ++i) syscall(SYS_getppid);
}

static char *read_text(const char *path) {
    static char text[8192];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n < 0) return NULL;
    text[n] = 0;
    return text;
}

static const char *tracing = "/sys/kernel/tracing";

// A tracepoint's id, from its format.
static unsigned tracepoint(const char *name) {
    char path[256];
    snprintf(path, sizeof(path), "%s/events/%s/format", tracing, name);
    const char *format = read_text(path);
    CHECK(format, "no format for %s", name);
    const char *id = strstr(format, "\nID: ");
    CHECK(id, "no ID in the format of %s", name);
    return (unsigned)strtoul(id + 5, NULL, 10);
}

// ---- Software counters ----------------------------------------------------------------------

static uint64_t read_one(int fd, uint64_t *enabled, uint64_t *running) {
    uint64_t values[3] = {0};
    ssize_t size = read(fd, values, sizeof(values));
    CHECK(size == sizeof(values), "read a counter: %zd", size);
    if (enabled) *enabled = values[1];
    if (running) *running = values[2];
    return values[0];
}

static int software(uint64_t config, int inherit) {
    struct perf_event_attr attr = {.type = PERF_TYPE_SOFTWARE, .config = config, .disabled = 1,
                                   .inherit = (unsigned)inherit,
                                   .read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING};
    int fd = perf_open(&attr, 0, -1);
    CHECK(fd >= 0, "open software counter %llu", (unsigned long long)config);
    return fd;
}

static void software_counters(void) {
    int clock = software(PERF_COUNT_SW_TASK_CLOCK, 0);
    int faults = software(PERF_COUNT_SW_PAGE_FAULTS, 0);
    int minor = software(PERF_COUNT_SW_PAGE_FAULTS_MIN, 0);
    int switches = software(PERF_COUNT_SW_CONTEXT_SWITCHES, 0);
    int migrations = software(PERF_COUNT_SW_CPU_MIGRATIONS, 0);
    int fds[] = {clock, faults, minor, switches, migrations};
    for (unsigned i = 0; i < 5; ++i) CHECK(!ioctl(fds[i], PERF_EVENT_IOC_ENABLE, 0), "enable");

    spin_ms(30);
    size_t length = 256 * (size_t)page;
    char *memory = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(memory != MAP_FAILED, "mmap");
    for (size_t at = 0; at < length; at += (size_t)page) memory[at] = 1;
    for (int i = 0; i < 3; ++i) usleep(5000);

    uint64_t enabled, running;
    uint64_t time = read_one(clock, &enabled, &running);
    CHECK(time >= 20000000 && time <= enabled + 5000000, "task-clock %llu ns of %llu enabled",
          (unsigned long long)time, (unsigned long long)enabled);
    CHECK(running == enabled && enabled >= 30000000, "task-clock enabled %llu running %llu",
          (unsigned long long)enabled, (unsigned long long)running);
    CHECK(read_one(faults, NULL, NULL) >= 200, "page-faults");
    CHECK(read_one(minor, NULL, NULL) >= 200, "minor-faults");
    CHECK(read_one(switches, NULL, NULL) >= 3, "context-switches");
    CHECK(read_one(migrations, &enabled, NULL) <= 3 && enabled > 0, "cpu-migrations are counted");

    // Disabled, a counter stands still; reset, it starts again from zero.
    CHECK(!ioctl(clock, PERF_EVENT_IOC_DISABLE, 0), "disable");
    uint64_t stopped = read_one(clock, &enabled, NULL);
    spin_ms(10);
    uint64_t later_enabled;
    CHECK(read_one(clock, &later_enabled, NULL) == stopped && later_enabled == enabled, "a disabled clock moved");
    CHECK(!ioctl(clock, PERF_EVENT_IOC_RESET, 0) && read_one(clock, NULL, NULL) == 0, "reset");

    // A group of one, with the id that PERF_EVENT_IOC_ID gives.
    struct perf_event_attr attr = {.type = PERF_TYPE_SOFTWARE, .config = PERF_COUNT_SW_TASK_CLOCK,
                                   .read_format = PERF_FORMAT_GROUP | PERF_FORMAT_ID |
                                                  PERF_FORMAT_TOTAL_TIME_ENABLED};
    int group = perf_open(&attr, 0, -1);
    CHECK(group >= 0, "open a group leader");
    uint64_t id = 0, values[4];
    CHECK(!ioctl(group, PERF_EVENT_IOC_ID, &id) && id, "PERF_EVENT_IOC_ID");
    spin_ms(2);
    CHECK(read(group, values, sizeof(values)) == sizeof(values), "read a group");
    CHECK(values[0] == 1 && values[2] > 0 && values[3] == id, "group format %llu %llu %llu",
          (unsigned long long)values[0], (unsigned long long)values[2], (unsigned long long)values[3]);
    CHECK(read(group, values, 8) < 0 && errno == ENOSPC, "a short read is ENOSPC");

    // A software counter cannot sample, and its time of CPU cannot be sampled into a ring here
    // either: perf falls back to counting.
    attr = (struct perf_event_attr){.type = PERF_TYPE_SOFTWARE, .config = 0xffff};
    CHECK(perf_open(&attr, 0, -1) < 0 && errno == ENOENT, "an unknown software counter is ENOENT");
    attr = (struct perf_event_attr){.type = PERF_TYPE_SOFTWARE, .config = PERF_COUNT_SW_DUMMY};
    int dummy = perf_open(&attr, 0, -1);
    CHECK(dummy >= 0 && read(dummy, values, 8) == 8 && values[0] == 0, "the dummy counter");
    attr = (struct perf_event_attr){.type = PERF_TYPE_SOFTWARE, .config = 0};
    CHECK(perf_open(&attr, 999999, -1) < 0 && errno == ESRCH, "a missing process is ESRCH");
    CHECK(perf_open(&attr, -1, -1) < 0 && errno == EINVAL, "no process and no CPU is EINVAL");

    for (unsigned i = 0; i < 5; ++i) close(fds[i]);
    close(group);
    close(dummy);
    munmap(memory, length);
}

// ---- Rings ----------------------------------------------------------------------------------

typedef struct {
    int fd;
    struct perf_event_mmap_page *meta;
    char *data;
    uint64_t size;
    size_t length;
} Ring;

typedef struct {
    uint32_t pid, tid;
    uint64_t time;
    int64_t syscall;
} Sample;

static Ring ring_map(int fd, unsigned pages) {
    Ring ring = {.fd = fd, .length = (size_t)(1 + pages) * (size_t)page};
    void *base = mmap(NULL, ring.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(base != MAP_FAILED, "mmap a ring of %u pages", pages);
    ring.meta = base;
    uint64_t offset = ring.meta->data_offset ? ring.meta->data_offset : (uint64_t)page;
    ring.size = ring.meta->data_size ? ring.meta->data_size : (uint64_t)pages * (uint64_t)page;
    CHECK(offset == (uint64_t)page && ring.size == (uint64_t)pages * (uint64_t)page, "ring layout");
    ring.data = (char *)base + offset;
    return ring;
}

static void ring_unmap(Ring *ring) {
    munmap(ring->meta, ring->length);
    close(ring->fd);
}

static void copy_out(const Ring *ring, uint64_t at, void *out, size_t size) {
    for (size_t i = 0; i < size; ++i) ((char *)out)[i] = ring->data[(at + i) % ring->size];
}

// Each record the ring holds, as perf reads them; then the ring's space is the writer's again.
// Samples of SYS_getppid from `pid` (0: any) go to `sample`; the count of lost records is added.
static unsigned ring_drain(Ring *ring, uint32_t pid, void (*sample)(const Sample *, void *), void *context,
                           uint64_t *lost) {
    uint64_t head = __atomic_load_n(&ring->meta->data_head, __ATOMIC_ACQUIRE);
    uint64_t tail = ring->meta->data_tail;
    unsigned samples = 0;
    CHECK(head - tail <= ring->size, "head %llu ahead of tail %llu by more than the ring",
          (unsigned long long)head, (unsigned long long)tail);
    while (tail < head) {
        struct perf_event_header header;
        copy_out(ring, tail, &header, sizeof(header));
        CHECK(header.size >= sizeof(header) && header.size % 8 == 0 && tail + header.size <= head,
              "record of type %u size %u", header.type, header.size);
        uint64_t body[64] = {0};
        size_t size = header.size - sizeof(header) < sizeof(body) ? header.size - sizeof(header) : sizeof(body);
        copy_out(ring, tail + sizeof(header), body, size);
        if (header.type == PERF_RECORD_LOST) {
            *lost += body[1];
        } else if (header.type == PERF_RECORD_SAMPLE) {
            // IDENTIFIER, TID, TIME, RAW: {u32 size; common fields; long id; ...}.
            Sample record = {.pid = (uint32_t)body[1], .tid = (uint32_t)(body[1] >> 32), .time = body[2]};
            const char *raw = (const char *)&body[3];
            uint32_t raw_size;
            memcpy(&raw_size, raw, 4);
            CHECK(raw_size >= 16, "raw size %u", raw_size);
            memcpy(&record.syscall, raw + 4 + 8, 8);
            if (record.syscall == SYS_getppid && (!pid || record.pid == pid)) {
                ++samples;
                if (sample) sample(&record, context);
            }
        }
        tail += header.size;
    }
    __atomic_store_n(&ring->meta->data_tail, tail, __ATOMIC_RELEASE);
    return samples;
}

static int sys_enter(pid_t pid, int cpu, unsigned wakeup, int disabled) {
    struct perf_event_attr attr = {
        .type = PERF_TYPE_TRACEPOINT, .config = tracepoint("raw_syscalls/sys_enter"), .sample_period = 1,
        .sample_type = PERF_SAMPLE_IDENTIFIER | PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_RAW,
        .wakeup_events = wakeup, .disabled = (unsigned)disabled};
    int fd = perf_open(&attr, pid, cpu);
    CHECK(fd >= 0, "open raw_syscalls:sys_enter for %d on CPU %d", pid, cpu);
    return fd;
}

typedef struct {
    uint32_t tid;
    uint64_t last;
    unsigned wrong;
} Order;

static void in_order(const Sample *sample, void *context) {
    Order *order = context;
    if (sample->tid != order->tid || sample->time < order->last) ++order->wrong;
    order->last = sample->time;
}

static void formats(void) {
    const char *format = read_text("/sys/kernel/tracing/events/raw_syscalls/sys_enter/format");
    CHECK(format && strstr(format, "field:long id;\toffset:8;\tsize:8;") && strstr(format, "args[6]"),
          "raw_syscalls:sys_enter format");
    format = read_text("/sys/kernel/tracing/events/raw_syscalls/sys_exit/format");
    CHECK(format && strstr(format, "field:long ret;\toffset:16;"), "raw_syscalls:sys_exit format");
    format = read_text("/sys/kernel/tracing/events/syscalls/sys_enter_getppid/format");
    CHECK(format && strstr(format, "__syscall_nr"), "syscalls:sys_enter_getppid format");
    const char *type = read_text("/sys/bus/event_source/devices/tracepoint/type");
    CHECK(type && atoi(type) == PERF_TYPE_TRACEPOINT, "the tracepoint event source");
    type = read_text("/sys/bus/event_source/devices/software/type");
    CHECK(type && atoi(type) == PERF_TYPE_SOFTWARE, "the software event source");
}

static void records(void) {
    int fd = sys_enter(0, -1, 1, 1);
    Ring ring = ring_map(fd, 8);
    CHECK(ring.meta->data_head == 0, "a new ring is empty");
    CHECK(!ioctl(fd, PERF_EVENT_IOC_ENABLE, 0), "enable");
    getppid_times(100);
    CHECK(!ioctl(fd, PERF_EVENT_IOC_DISABLE, 0), "disable");
    Order order = {.tid = (uint32_t)syscall(SYS_gettid)};
    uint64_t lost = 0;
    unsigned samples = ring_drain(&ring, (uint32_t)getpid(), in_order, &order, &lost);
    CHECK(samples == 100 && !lost && !order.wrong, "%u samples, %llu lost, %u out of order", samples,
          (unsigned long long)lost, order.wrong);

    // Only what the filter lets through.
    const char *filter = "id == 110 || id == 39"; // getppid and getpid
    CHECK(!ioctl(fd, PERF_EVENT_IOC_SET_FILTER, filter), "set filter");
    CHECK(!ioctl(fd, PERF_EVENT_IOC_ENABLE, 0), "enable");
    for (int i = 0; i < 20; ++i) {
        syscall(SYS_getppid);
        syscall(SYS_getpid);
        syscall(SYS_gettid);
    }
    CHECK(!ioctl(fd, PERF_EVENT_IOC_DISABLE, 0), "disable");
    uint64_t head = __atomic_load_n(&ring.meta->data_head, __ATOMIC_ACQUIRE);
    uint64_t record = 8 + 8 + 8 + 8 + 8 + 64; // header, identifier, tid, time, raw (4 + 8 + 8 + 48, padded)
    CHECK(head - ring.meta->data_tail == 40 * record, "the filter let %llu bytes through",
          (unsigned long long)(head - ring.meta->data_tail));
    CHECK(ring_drain(&ring, 0, NULL, NULL, &lost) == 20, "filtered samples");
    CHECK(ioctl(fd, PERF_EVENT_IOC_SET_FILTER, "id = 1") < 0, "a bad filter was taken");
    ring_unmap(&ring);
}

// A full ring loses records, says how many, and takes them again once read.
static void lost(void) {
    int fd = sys_enter(0, -1, 0, 1);
    Ring ring = ring_map(fd, 1);
    CHECK(!ioctl(fd, PERF_EVENT_IOC_ENABLE, 0), "enable");
    getppid_times(200);
    uint64_t lost = 0;
    unsigned first = ring_drain(&ring, (uint32_t)getpid(), NULL, NULL, &lost);
    CHECK(first > 0 && first < 200, "%u samples in a one-page ring", first);
    getppid_times(10);
    CHECK(!ioctl(fd, PERF_EVENT_IOC_DISABLE, 0), "disable");
    unsigned second = ring_drain(&ring, (uint32_t)getpid(), NULL, NULL, &lost);
    CHECK(second >= 10 && lost >= 200 - first, "after reading: %u samples, %llu lost", second,
          (unsigned long long)lost);
    ring_unmap(&ring);

    // The space of rings that are gone is used again.
    for (int i = 0; i < 400; ++i) {
        fd = sys_enter(0, -1, 0, 1);
        ring = ring_map(fd, 256);
        ring_unmap(&ring);
    }
}

// ---- Wake-ups -------------------------------------------------------------------------------

typedef struct {
    int fd;
    short revents;
    uint64_t waited;
} Poller;

static void *poller(void *argument) {
    Poller *poll_state = argument;
    struct pollfd pfd = {.fd = poll_state->fd, .events = POLLIN};
    uint64_t start = now_ns();
    int ready = poll(&pfd, 1, 5000);
    poll_state->waited = now_ns() - start;
    poll_state->revents = ready > 0 ? pfd.revents : 0;
    return NULL;
}

static void wakeups(void) {
    // wakeup_events: the reader wakes once the ring holds that many samples, not before.
    int fd = sys_enter((pid_t)syscall(SYS_gettid), -1, 16, 1);
    Ring ring = ring_map(fd, 8);
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    CHECK(poll(&pfd, 1, 0) == 0, "an empty ring polls readable");
    Poller state = {.fd = fd};
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, poller, &state), "thread");
    usleep(50000);
    CHECK(!ioctl(fd, PERF_EVENT_IOC_ENABLE, 0), "enable");
    getppid_times(8);
    usleep(50000);
    CHECK(!state.revents, "woke at fewer samples than wakeup_events");
    getppid_times(16);
    CHECK(!pthread_join(thread, NULL), "join");
    CHECK(state.revents & POLLIN, "no POLLIN");
    CHECK(state.waited < 1000000000ull, "woke after %llu ns", (unsigned long long)state.waited);
    CHECK(!ioctl(fd, PERF_EVENT_IOC_DISABLE, 0), "disable");
    ring_unmap(&ring);

    // An event on a process that exits hangs up.
    int ready[2], go[2];
    CHECK(!pipe(ready) && !pipe(go), "pipe");
    pid_t child = fork();
    CHECK(child >= 0, "fork");
    if (!child) {
        char byte;
        close(ready[0]);
        if (write(ready[1], "r", 1) != 1 || read(go[0], &byte, 1) != 1) _exit(2);
        getppid_times(50);
        _exit(0);
    }
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1, "child ready");
    fd = sys_enter(child, -1, 1, 0);
    ring = ring_map(fd, 8);
    CHECK(write(go[1], "g", 1) == 1, "go");
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "child");
    pfd = (struct pollfd){.fd = fd, .events = POLLIN};
    CHECK(poll(&pfd, 1, 2000) == 1 && (pfd.revents & POLLHUP), "no POLLHUP after the target exited: %x",
          pfd.revents);
    uint64_t lost = 0;
    unsigned samples = ring_drain(&ring, (uint32_t)child, NULL, NULL, &lost);
    CHECK(samples == 50 && !lost, "%u samples of the child", samples);
    ring_unmap(&ring);
}

// ---- Inheritance ----------------------------------------------------------------------------

static void *thread_getppid(void *argument) {
    (void)argument;
    getppid_times(100);
    return NULL;
}

static void inheritance(void) {
    // Counting: the tracepoint's hits by this process, its new threads and its new children.
    struct perf_event_attr attr = {.type = PERF_TYPE_TRACEPOINT, .config = tracepoint("syscalls/sys_enter_getppid"),
                                   .inherit = 1, .disabled = 1};
    int fd = perf_open(&attr, 0, -1);
    CHECK(fd >= 0, "open syscalls:sys_enter_getppid");
    CHECK(!ioctl(fd, PERF_EVENT_IOC_ENABLE, 0), "enable");
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, thread_getppid, NULL) && !pthread_join(thread, NULL), "thread");
    int clock = software(PERF_COUNT_SW_TASK_CLOCK, 1);
    CHECK(!ioctl(clock, PERF_EVENT_IOC_ENABLE, 0), "enable");
    pid_t child = fork();
    CHECK(child >= 0, "fork");
    if (!child) {
        getppid_times(100);
        spin_ms(20);
        // The descriptors the child inherited read the parent's events.
        uint64_t count = 0;
        if (read(fd, &count, sizeof(count)) != sizeof(count) || count < 200) _exit(3);
        uint64_t values[3];
        if (read(clock, values, sizeof(values)) != sizeof(values)) _exit(4);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status), "child");
    CHECK(!WEXITSTATUS(status), "the child read its inherited events: %d", WEXITSTATUS(status));
    getppid_times(100);
    uint64_t count = 0;
    CHECK(read(fd, &count, sizeof(count)) == sizeof(count) && count == 300, "inherited count %llu",
          (unsigned long long)count);
    CHECK(read_one(clock, NULL, NULL) >= 15000000, "the child's time counts");
    // An event that inherits has no ring of its own when it follows a task on every CPU.
    CHECK(mmap(NULL, (size_t)(2 * page), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED &&
              errno == EINVAL, "an inheriting event mmapped");
    close(fd);
    close(clock);
}

// ---- One ring, many writers -----------------------------------------------------------------

static pthread_barrier_t start;

static void *writer(void *argument) {
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    CPU_SET(0, &cpus);
    sched_setaffinity(0, sizeof(cpus), &cpus);
    *(uint32_t *)argument = (uint32_t)syscall(SYS_gettid);
    pthread_barrier_wait(&start);
    getppid_times(3000);
    return NULL;
}

typedef struct {
    uint32_t tids[4];
    unsigned per[4], others;
} Writers;

static void by_writer(const Sample *sample, void *context) {
    Writers *writers = context;
    for (int i = 0; i < 4; ++i)
        if (writers->tids[i] == sample->tid) {
            ++writers->per[i];
            return;
        }
    ++writers->others;
}

static void many_writers(void) {
    struct perf_event_attr attr = {
        .type = PERF_TYPE_TRACEPOINT, .config = tracepoint("raw_syscalls/sys_enter"), .sample_period = 1,
        .sample_type = PERF_SAMPLE_IDENTIFIER | PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_RAW,
        .read_format = PERF_FORMAT_LOST, .disabled = 1};
    int fd = perf_open(&attr, -1, 0);
    CHECK(fd >= 0, "open raw_syscalls:sys_enter on CPU 0");
    CHECK(!ioctl(fd, PERF_EVENT_IOC_SET_FILTER, "id == 110"), "filter");
    Ring ring = ring_map(fd, 512);
    Writers writers = {0};
    pthread_t threads[4];
    pthread_barrier_init(&start, NULL, 5);
    CHECK(!ioctl(fd, PERF_EVENT_IOC_ENABLE, 0), "enable");
    for (int i = 0; i < 4; ++i) CHECK(!pthread_create(&threads[i], NULL, writer, &writers.tids[i]), "thread");
    pthread_barrier_wait(&start);
    for (int i = 0; i < 4; ++i) pthread_join(threads[i], NULL);
    CHECK(!ioctl(fd, PERF_EVENT_IOC_DISABLE, 0), "disable");
    uint64_t lost = 0;
    ring_drain(&ring, (uint32_t)getpid(), by_writer, &writers, &lost);
    uint64_t values[2];
    CHECK(read(fd, values, sizeof(values)) == sizeof(values) && values[1] == lost, "PERF_FORMAT_LOST %llu of %llu",
          (unsigned long long)values[1], (unsigned long long)lost);
    for (int i = 0; i < 4; ++i)
        CHECK(writers.per[i] + lost >= 3000, "writer %d: %u samples, %llu lost", i, writers.per[i],
              (unsigned long long)lost);
    ring_unmap(&ring);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    page = sysconf(_SC_PAGESIZE);
    struct perf_event_attr attr = {.type = PERF_TYPE_HARDWARE, .config = PERF_COUNT_HW_CPU_CYCLES};
    int cycles = perf_open(&attr, 0, -1);
    CHECK(cycles >= 0 || errno == ENOENT || errno == EOPNOTSUPP, "hardware counters");
    if (cycles >= 0) close(cycles);
    software_counters();
    formats();
    records();
    lost();
    wakeups();
    inheritance();
    many_writers();
    printf("perf events: counters, tracepoints, filters, rings, wake-ups and inheritance OK\n");
    return 0;
}
