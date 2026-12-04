#ifndef VMIA_DARWIN_PERF_H
#define VMIA_DARWIN_PERF_H

#include <pthread.h>
#include <stdint.h>
#include <time.h>

#define VMIA_PERF_CHANNEL_ENV "ELFRUN_PERF_CHANNEL"

typedef enum {
    PERF_THREAD, PERF_LOCK_WAIT, PERF_SYSCALL, PERF_COUNTERS,
    PERF_THREAD_STATE, PERF_PROCESS_VM, PERF_CLOCK, PERF_LOST,
    PERF_RESIZE, PERF_LOCK_HOLD, PERF_EVENT_COUNT
} PerfEvent;

typedef enum {
    PERF_PROCESS_LOCK, PERF_DIRECT_BRANCH, PERF_INDIRECT_BRANCH, PERF_TRANSLATE_PAGE,
    PERF_REUSE_PAGE, PERF_GUEST_SYSCALL, PERF_METRIC_COUNT
} PerfMetric;

typedef struct {
    uint64_t time_ns, thread;
    uint64_t value[5];
    uint32_t event, pid, guest_tid;
} PerfRecord;

typedef struct {
    uint64_t start_ns, cpu_ns, page_cpu_ns;
} PerfSpan;

extern int perf_worker_fd;

void perf_worker_start(int fd, uint32_t tid);
void perf_worker_thread(uint32_t tid);
void perf_worker_fork(uint32_t tid);
void perf_worker_flush(void);
void perf_lock_acquire(pthread_mutex_t *lock);
void perf_lock_release(pthread_mutex_t *lock);
int perf_lock_cond_wait(pthread_cond_t *cond, pthread_mutex_t *lock);
PerfSpan perf_span_begin(PerfMetric metric);
void perf_span_end(PerfMetric metric, PerfSpan span, uint64_t detail, uint64_t flags);

static inline PerfSpan perf_begin(PerfMetric metric) {
    return perf_worker_fd >= 0 ? perf_span_begin(metric) : (PerfSpan){0};
}

static inline void perf_end(PerfMetric metric, PerfSpan span, uint64_t detail, uint64_t flags) {
    if (span.start_ns) perf_span_end(metric, span, detail, flags);
}

static inline void perf_process_lock(pthread_mutex_t *lock) {
    if (perf_worker_fd >= 0) perf_lock_acquire(lock);
    else pthread_mutex_lock(lock);
}

static inline void perf_process_unlock(pthread_mutex_t *lock) {
    if (perf_worker_fd >= 0) perf_lock_release(lock);
    else pthread_mutex_unlock(lock);
}

static inline int perf_process_cond_wait(pthread_cond_t *cond, pthread_mutex_t *lock) {
    return perf_worker_fd >= 0 ? perf_lock_cond_wait(cond, lock) : pthread_cond_wait(cond, lock);
}

#endif
