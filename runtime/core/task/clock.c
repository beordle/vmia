// The guest's clocks (core/task/clock.h).

#include "core/task/clock.h"

#include <stdatomic.h>

static _Atomic int64_t offset;

int64_t kernel_clock_monotonic_ns(void) {
    return host_clock_monotonic_ns() + atomic_load_explicit(&offset, memory_order_relaxed);
}

int64_t kernel_clock_realtime_ns(void) { return host_clock_realtime_ns(); }

int64_t kernel_clock_offset_ns(void) { return atomic_load_explicit(&offset, memory_order_relaxed); }

void kernel_clock_set_offset_ns(int64_t value) { atomic_store_explicit(&offset, value, memory_order_relaxed); }

int kernel_clock_is_monotonic(uint32_t clock) {
    return clock == KERNEL_CLOCK_MONOTONIC || clock == KERNEL_CLOCK_MONOTONIC_RAW ||
           clock == KERNEL_CLOCK_MONOTONIC_COARSE || clock == KERNEL_CLOCK_BOOTTIME;
}
