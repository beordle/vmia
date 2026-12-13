#ifndef VMIA_MM_METRICS_H
#define VMIA_MM_METRICS_H

#include <stdint.h>

// Stable memory.vma operation IDs. Count region comparisons, not guest
// addresses. Lock acquisition includes uncontended overhead and preemption.
// For region_edit they carry materialized VMA bytes and copied index bytes.
// For gap_update, probes and collisions carry recomputed nodes and rebuilds.
enum {
    MM_LOOKUP, MM_ACCESS, MM_HINT, MM_SEARCH, MM_READ_LOCK, MM_WRITE_LOCK, MM_GAP_UPDATE, MM_REGION_EDIT,
    MM_FILE_REF, MM_OBJECT_REF, MM_OBJECT_KEY, MM_METRIC_COUNT
};

typedef struct {
    uint64_t calls, probes, collisions;
    uint32_t peak_regions;
} MmCounter;

typedef struct MmMetrics {
    MmCounter work[MM_METRIC_COUNT];
    const struct KernelTask *owner;
    int64_t (*clock_ns)(void);
} MmMetrics;

// A dispatch owns the accumulator. Idle workers and unrecorded runs have
// no sink. Nested dispatch restores its caller's sink even on task exit.
extern _Thread_local MmMetrics *mm_metrics;

static inline void mm_measure(unsigned op, uint64_t regions, uint64_t probes, uint64_t collisions) {
    if (!mm_metrics) return;
    MmCounter *c = &mm_metrics->work[op];
    c->calls++;
    c->probes += probes;
    c->collisions += collisions;
    if (regions > c->peak_regions)
        c->peak_regions = regions > UINT32_MAX ? UINT32_MAX : (uint32_t)regions;
}

#endif
