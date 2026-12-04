#include "record.h"
#include "perf.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libproc.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/socket.h>
#include <unistd.h>

enum { THREAD_LIMIT = 256, PROCESS_LIMIT = 64, SAMPLE_NS = 10000000, HEARTBEAT_NS = 40000000 };

typedef struct {
    uint64_t thread, recorded_ns, user_ns, system_ns;
    uint32_t pid, guest_tid;
    int state, priority;
} Thread;

typedef struct {
    Thread threads[THREAD_LIMIT];
    size_t count;
    PerfRecording *recording;
    char output[32768];
    size_t output_size;
} Collector;

static void flush_output(Collector *collector) {
    PerfRecording *recording = collector->recording;
    for (size_t written = 0; !recording->error && written < collector->output_size;) {
        ssize_t result = write(recording->output, collector->output + written, collector->output_size - written);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) recording->error = result < 0 ? errno : EIO;
        else written += (size_t)result;
    }
    collector->output_size = 0;
}

static void write_record(Collector *collector, const PerfRecord *record) {
    static const char *const names[] = {
        [PERF_THREAD] = "thread", [PERF_LOCK_WAIT] = "lock_wait",
        [PERF_SYSCALL] = "syscall", [PERF_COUNTERS] = "counters",
        [PERF_THREAD_STATE] = "thread_state", [PERF_PROCESS_VM] = "process_vm",
        [PERF_CLOCK] = "clock", [PERF_LOST] = "lost",
        [PERF_RESIZE] = "resize", [PERF_LOCK_HOLD] = "lock_hold",
    };
    static const char *const fields[][5] = {
        [PERF_THREAD] = {"cpu_clock_overhead_ns"},
        [PERF_LOCK_WAIT] = {"elapsed_ns", "owner_host_tid"},
        [PERF_SYSCALL] = {"elapsed_ns", "number", "flags"},
        [PERF_COUNTERS] = {"metric", "count", "wall_ns", "cpu_ns", "cpu_samples"},
        [PERF_THREAD_STATE] = {"state", "user_ns", "system_ns", "priority"},
        [PERF_PROCESS_VM] = {"faults", "pageins", "cow_faults", "context_switches"},
        [PERF_CLOCK] = {"continuous_ns"},
        [PERF_LOST] = {"count"},
        [PERF_RESIZE] = {"stage", "window", "serial", "started_ns", "detail"},
        [PERF_LOCK_HOLD] = {"elapsed_ns"},
    };
    static const char *const metrics[] = {
        [PERF_PROCESS_LOCK] = "process_lock", [PERF_DIRECT_BRANCH] = "direct_branch",
        [PERF_INDIRECT_BRANCH] = "indirect_branch", [PERF_TRANSLATE_PAGE] = "translate_page",
        [PERF_REUSE_PAGE] = "reuse_page", [PERF_GUEST_SYSCALL] = "guest_syscall",
    };
    static const char *const resize_stages[] = {
        [HOST_RESIZE_CONFIGURE] = "configure", [HOST_RESIZE_ACK] = "ack",
        [HOST_RESIZE_COMMIT] = "commit", [HOST_RESIZE_COPY] = "copy",
        [HOST_RESIZE_SUBMIT] = "layer_submit",
        [HOST_RESIZE_ENQUEUE] = "host_enqueue", [HOST_RESIZE_DEQUEUE] = "host_dequeue",
        [HOST_RESIZE_FLUSH] = "host_flush", [HOST_RESIZE_WAYLAND_REQUEST] = "wayland_request",
        [HOST_RESIZE_FRAME_DROP] = "frame_drop",
    };

    unsigned event = record->event;
    if (event >= PERF_EVENT_COUNT || (event == PERF_COUNTERS && record->value[0] >= PERF_METRIC_COUNT)) return;
    if (event == PERF_RESIZE && record->value[0] >= sizeof(resize_stages) / sizeof(*resize_stages)) return;
    if (collector->recording->error) return;
    char line[512];
    size_t length = (size_t)snprintf(line, sizeof(line),
                   "{\"event\":\"%s\",\"time_ns\":%" PRIu64 ",\"pid\":%u,\"guest_tid\":%u,\"host_tid\":%" PRIu64,
                   names[event], record->time_ns, record->pid, record->guest_tid, record->thread);
    for (unsigned i = 0; i < 5 && fields[event][i]; ++i) {
        if (event == PERF_COUNTERS && i == 0)
            length += (size_t)snprintf(line + length, sizeof(line) - length, ",\"metric\":\"%s\"", metrics[record->value[i]]);
        else if (event == PERF_RESIZE && i == 0)
            length += (size_t)snprintf(line + length, sizeof(line) - length, ",\"stage\":\"%s\"", resize_stages[record->value[i]]);
        else
            length += (size_t)snprintf(line + length, sizeof(line) - length, ",\"%s\":%" PRIu64, fields[event][i], record->value[i]);
    }
    line[length++] = '}';
    line[length++] = '\n';
    if (length > sizeof(collector->output) - collector->output_size) flush_output(collector);
    memcpy(collector->output + collector->output_size, line, length);
    collector->output_size += length;
}

static void remember_thread(Collector *collector, const PerfRecord *event) {
    if (!event->thread || !event->pid) return;
    for (size_t i = 0; i < collector->count; ++i)
        if (collector->threads[i].thread == event->thread) return;
    if (collector->count == THREAD_LIMIT) return;
    collector->threads[collector->count++] = (Thread){.thread = event->thread,
        .pid = event->pid, .guest_tid = event->guest_tid};
}

static void drain(Collector *collector) {
    for (unsigned i = 0; i < 4096; ++i) {
        PerfRecord record;
        ssize_t n = recv(collector->recording->channel, &record, sizeof(record), MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n != sizeof(record)) break;
        remember_thread(collector, &record);
        write_record(collector, &record);
    }
}

static void sample(Collector *collector, uint64_t stamp) {
    uint32_t pids[PROCESS_LIMIT];
    size_t pid_count = 0;
    for (size_t i = 0; i < collector->count;) {
        Thread t = collector->threads[i];
        struct proc_threadinfo info;
        if (proc_pidinfo((int)t.pid, PROC_PIDTHREADID64INFO, t.thread, &info, sizeof(info)) != sizeof(info)) {
            collector->threads[i] = collector->threads[--collector->count];
            continue;
        }
        if (stamp - t.recorded_ns >= HEARTBEAT_NS || t.user_ns != info.pth_user_time ||
            t.system_ns != info.pth_system_time || t.state != info.pth_run_state || t.priority != info.pth_curpri) {
            t.recorded_ns = stamp;
            t.user_ns = info.pth_user_time;
            t.system_ns = info.pth_system_time;
            t.state = info.pth_run_state;
            t.priority = info.pth_curpri;
            collector->threads[i] = t;
            write_record(collector, &(PerfRecord){.event = PERF_THREAD_STATE, .time_ns = stamp, .pid = t.pid,
                .guest_tid = t.guest_tid, .thread = t.thread,
                .value = {(uint64_t)t.state, t.user_ns, t.system_ns, (uint64_t)t.priority}});
        }
        ++i;
        if (pid_count == PROCESS_LIMIT) continue;
        size_t p = 0;
        while (p < pid_count && pids[p] != t.pid) ++p;
        if (p < pid_count) continue;
        pids[pid_count++] = t.pid;
        struct proc_taskinfo process;
        if (proc_pidinfo((int)t.pid, PROC_PIDTASKINFO, 0, &process, sizeof(process)) == sizeof(process))
            write_record(collector, &(PerfRecord){.event = PERF_PROCESS_VM, .time_ns = stamp, .pid = t.pid,
                .value = {(uint32_t)process.pti_faults, (uint32_t)process.pti_pageins,
                          (uint32_t)process.pti_cow_faults, (uint32_t)process.pti_csw}});
    }
}

static void *collect(void *argument) {
    Collector collector = {.recording = argument};
    PerfRecording *recording = collector.recording;
    uint64_t stamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t continuous = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    uint64_t after = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    write_record(&collector, &(PerfRecord){.event = PERF_CLOCK, .time_ns = stamp + (after - stamp) / 2,
                 .value = {continuous}});
    uint64_t previous = 0;
    while (!atomic_load_explicit(&recording->stop, memory_order_relaxed)) {
        struct pollfd poller = {.fd = recording->channel, .events = POLLIN};
        poll(&poller, 1, SAMPLE_NS / 1000000);
        drain(&collector);
        stamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (stamp - previous >= SAMPLE_NS) {
            sample(&collector, stamp);
            flush_output(&collector);
            previous = stamp;
        }
    }
    drain(&collector);
    uint64_t lost = atomic_load_explicit(&recording->lost, memory_order_relaxed);
    if (lost)
        write_record(&collector, &(PerfRecord){.event = PERF_LOST, .time_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
                     .value = {lost}});
    flush_output(&collector);
    return NULL;
}

int perf_recording_start(PerfRecording *recording, const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return errno;
    int channel[2];
    int error = 0;
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, channel) != 0) {
        error = errno;
        close(fd);
        unlink(path);
        return error;
    }
    int receive_buffer = 256 * 1024;
    (void)setsockopt(channel[0], SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    if (fcntl(channel[0], F_SETFD, FD_CLOEXEC) || fcntl(channel[1], F_SETFD, FD_CLOEXEC))
        error = errno;
    atomic_init(&recording->stop, false);
    atomic_init(&recording->lost, 0);
    recording->channel = channel[0];
    recording->worker_channel = channel[1];
    recording->output = fd;
    if (!error) error = pthread_create(&recording->thread, NULL, collect, recording);
    if (error) {
        close(channel[0]);
        close(channel[1]);
        close(fd);
        unlink(path);
    }
    return error;
}

int perf_recording_stop(PerfRecording *recording) {
    atomic_store_explicit(&recording->stop, true, memory_order_relaxed);
    pthread_join(recording->thread, NULL);
    close(recording->channel);
    close(recording->worker_channel);
    int error = close(recording->output) ? errno : 0;
    return recording->error ? recording->error : error;
}

void perf_recording_resize(void *context, HostResizeEvent event) {
    PerfRecording *recording = context;
    uint64_t uptime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t monotonic = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    uint64_t offset = monotonic - uptime;
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    PerfRecord record = {.event = PERF_RESIZE, .pid = (uint32_t)getpid(), .thread = tid,
        .time_ns = event.stamp_us * 1000 - offset,
        .value = {event.stage, event.window, event.serial, event.started_us ? event.started_us * 1000 - offset : 0,
                  event.detail}};
    if (send(recording->worker_channel, &record, sizeof(record), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(record))
        atomic_fetch_add_explicit(&recording->lost, 1, memory_order_relaxed);
}
