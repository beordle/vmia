#include "perf.h"

#include <errno.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

int perf_worker_fd = -1;
static _Atomic uint64_t lock_owner;

typedef struct {
    uint64_t count, wall_ns, cpu_ns, cpu_samples;
} PerfTotals;

static _Thread_local struct {
    uint64_t host_tid, sent_ns, page_cpu_ns, acquired_ns, cpu_clock_ns, lost;
    uint32_t pid, guest_tid, random;
    PerfTotals totals[PERF_METRIC_COUNT];
    uint64_t recorded_counts[PERF_METRIC_COUNT];
    PerfRecord wait;
} thread;

static uint64_t now(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static uint64_t cpu_time(void) {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

static uint64_t cpu_clock_overhead(void) {
    uint64_t shortest = UINT64_MAX;
    for (unsigned i = 0; i < 32; ++i) {
        uint64_t start = cpu_time();
        uint64_t elapsed = cpu_time() - start;
        if (elapsed < shortest) shortest = elapsed;
    }
    return shortest;
}

static int send_record(PerfRecord record) {
    int saved_errno = errno;
    record.pid = thread.pid;
    record.guest_tid = thread.guest_tid;
    record.thread = thread.host_tid;
    int sent = send(perf_worker_fd, &record, sizeof(record), MSG_DONTWAIT | MSG_NOSIGNAL) == sizeof(record);
    if (!sent) ++thread.lost;
    errno = saved_errno;
    return sent;
}

void perf_worker_thread(uint32_t tid) {
    if (perf_worker_fd < 0) return;
    if (thread.guest_tid == tid) return;
    thread = (__typeof__(thread)){.pid = (uint32_t)getpid(), .guest_tid = tid, .sent_ns = now()};
    pthread_threadid_np(NULL, &thread.host_tid);
    thread.random = (uint32_t)thread.host_tid | 1u;
    thread.cpu_clock_ns = cpu_clock_overhead();
    send_record((PerfRecord){.event = PERF_THREAD, .time_ns = thread.sent_ns, .value = {thread.cpu_clock_ns}});
}

void perf_worker_start(int fd, uint32_t tid) {
    perf_worker_fd = fd;
    perf_worker_thread(tid);
}

void perf_worker_fork(uint32_t tid) {
    if (perf_worker_fd < 0) return;
    atomic_store_explicit(&lock_owner, 0, memory_order_relaxed);
    thread.guest_tid = 0;
    perf_worker_thread(tid);
}

void perf_worker_flush(void) {
    if (perf_worker_fd < 0 || !thread.host_tid) return;
    uint64_t stamp = now();
    for (unsigned metric = 0; metric < PERF_METRIC_COUNT; ++metric) {
        const PerfTotals *total = &thread.totals[metric];
        if (thread.recorded_counts[metric] == total->count) continue;
        if (send_record((PerfRecord){.event = PERF_COUNTERS, .time_ns = stamp,
                        .value = {metric, total->count, total->wall_ns, total->cpu_ns, total->cpu_samples}}))
            thread.recorded_counts[metric] = total->count;
    }
    if (thread.lost) {
        uint64_t lost = thread.lost;
        if (send_record((PerfRecord){.event = PERF_LOST, .time_ns = stamp, .value = {lost}}))
            thread.lost = 0;
    }
    thread.sent_ns = stamp;
}

static void flush_periodically(uint64_t stamp) {
    if (stamp - thread.sent_ns >= 25000000) perf_worker_flush();
}

void perf_lock_acquire(pthread_mutex_t *lock) {
    uint64_t start = now();
    uint64_t owner = atomic_load_explicit(&lock_owner, memory_order_relaxed);
    pthread_mutex_lock(lock);
    uint64_t end = now();
    thread.acquired_ns = end;
    atomic_store_explicit(&lock_owner, thread.host_tid, memory_order_relaxed);
    PerfTotals *total = &thread.totals[PERF_PROCESS_LOCK];
    ++total->count;
    total->wall_ns += end - start;
    if (end - start >= 500000)
        thread.wait = (PerfRecord){.event = PERF_LOCK_WAIT, .time_ns = start, .value = {end - start, owner}};
}

static void report_lock(uint64_t end, uint64_t acquired) {
    if (thread.wait.event) {
        send_record(thread.wait);
        thread.wait = (PerfRecord){0};
    }
    if (acquired && end - acquired >= 500000)
        send_record((PerfRecord){.event = PERF_LOCK_HOLD, .time_ns = acquired, .value = {end - acquired}});
    flush_periodically(end);
}

void perf_lock_release(pthread_mutex_t *lock) {
    uint64_t end = now();
    uint64_t acquired = thread.acquired_ns;
    thread.acquired_ns = 0;
    atomic_store_explicit(&lock_owner, 0, memory_order_relaxed);
    pthread_mutex_unlock(lock);
    report_lock(end, acquired);
}

int perf_lock_cond_wait(pthread_cond_t *cond, pthread_mutex_t *lock) {
    // pthread_cond_wait owns the release/reacquire sequence. Its sleep is
    // accounted by the enclosing syscall or by the host sampler.
    uint64_t acquired = thread.acquired_ns;
    uint64_t end = now();
    atomic_store_explicit(&lock_owner, 0, memory_order_relaxed);
    int result = pthread_cond_wait(cond, lock);
    atomic_store_explicit(&lock_owner, thread.host_tid, memory_order_relaxed);
    thread.acquired_ns = now();
    report_lock(end, acquired);
    return result;
}

PerfSpan perf_span_begin(PerfMetric metric) {
    PerfSpan span = {.start_ns = now()};
    if (metric == PERF_DIRECT_BRANCH || metric == PERF_INDIRECT_BRANCH) {
        // Sampling avoids a per-dispatch kernel CPU-clock read and avoids
        // synchronizing sampling with periodic branch patterns.
        uint32_t random = thread.random;
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        thread.random = random;
        if ((random & 63) == 0) {
            span.page_cpu_ns = thread.page_cpu_ns;
            span.cpu_ns = cpu_time();
        }
    } else if (metric == PERF_TRANSLATE_PAGE) {
        span.cpu_ns = cpu_time();
    }
    return span;
}

void perf_span_end(PerfMetric metric, PerfSpan span, uint64_t detail, uint64_t flags) {
    uint64_t cpu_ns = span.cpu_ns ? cpu_time() - span.cpu_ns : 0;
    uint64_t stamp = now();
    uint64_t elapsed = stamp - span.start_ns;
    cpu_ns = cpu_ns > thread.cpu_clock_ns ? cpu_ns - thread.cpu_clock_ns : 0;
    if (cpu_ns > elapsed) cpu_ns = elapsed;
    if (metric == PERF_DIRECT_BRANCH || metric == PERF_INDIRECT_BRANCH) {
        uint64_t page_cpu = thread.page_cpu_ns - span.page_cpu_ns;
        if (span.cpu_ns) cpu_ns = cpu_ns > page_cpu ? cpu_ns - page_cpu : 0;
    } else if (metric == PERF_TRANSLATE_PAGE || metric == PERF_REUSE_PAGE) {
        thread.page_cpu_ns += cpu_ns;
    }
    PerfTotals *total = &thread.totals[metric];
    ++total->count;
    total->wall_ns += elapsed;
    total->cpu_ns += cpu_ns;
    total->cpu_samples += span.cpu_ns != 0;
    if (metric == PERF_GUEST_SYSCALL && elapsed >= 1000000)
        send_record((PerfRecord){.event = PERF_SYSCALL, .time_ns = span.start_ns,
                    .value = {elapsed, detail, flags}});
}
