#ifndef VMIA_TESTS_ARCH_AARCH64_ENGINE_TIER_H
#define VMIA_TESTS_ARCH_AARCH64_ENGINE_TIER_H

// The tier an engine test runs its guests in. run.sh builds each engine_*.c twice: as it is, the
// engine translating; and with ENGINE_THREADED=1, where the test, before its first engine, sets the
// switch a worker sets for `vmia run --debug engine=threaded` (engine/shadow/aarch64.h,
// aarch64_shadow_debug_options), so that the same guests run in the threaded tier
// (arch/aarch64/threaded.h) on a host that can generate code, as they would on one that cannot.

#include "engine/shadow/aarch64.h"
#include "core/util/debug_options.h"

#include <stdlib.h>

#ifndef ENGINE_THREADED
#define ENGINE_THREADED 0
#endif

static inline void engine_tier_start(void) {
    if (!ENGINE_THREADED) return;
    static const char *const settings[] = {"engine=threaded"};
    static const DebugOptionInfo *const tables[] = {aarch64_shadow_debug_options, NULL};
    if (debug_options_set(settings, 1, tables)) abort();
}

#endif
