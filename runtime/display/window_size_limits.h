#ifndef VMIA_WINDOW_SIZE_LIMITS_H
#define VMIA_WINDOW_SIZE_LIMITS_H

#include <stdint.h>

// Logical window geometry. Each zero dimension is unspecified.
typedef struct {
    int32_t min_width, min_height, max_width, max_height;
} HostWindowSizeLimits;

static inline int host_window_size_limits_valid(HostWindowSizeLimits limits) {
    return limits.min_width >= 0 && limits.min_height >= 0 &&
           limits.max_width >= 0 && limits.max_height >= 0 &&
           (!limits.max_width || limits.min_width <= limits.max_width) &&
           (!limits.max_height || limits.min_height <= limits.max_height);
}

static inline double host_constrain_window_dimension(double size, int32_t minimum, int32_t maximum) {
    if (size < minimum) return minimum;
    if (maximum && size > maximum) return maximum;
    return size;
}

#endif
