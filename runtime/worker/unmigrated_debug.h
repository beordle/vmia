#ifndef ELF_RUNTIME_WORKER_UNMIGRATED_DEBUG_H
#define ELF_RUNTIME_WORKER_UNMIGRATED_DEBUG_H

// For the workers that do not take a RunSpec yet (refactor/31-cli.md, steps 3 and 4: Windows and
// macOS): the x86-64 engine's debugging switches (core/util/debug_options.h), from the
// environment variables these workers' tests still set. It goes when its last user starts from a
// RunSpec, whose --debug settings are the switches.

#include "core/util/debug_options.h"
#include "engine/shadow/x86_64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline void unmigrated_debug_options(void) {
    static char banks[64];
    static const char *settings[3];
    static const DebugOptionInfo *const tables[] = {x86_shadow_debug_options, NULL};
    size_t count = 0;
    const char *value = getenv("ELFRUN_SHADOW_BANKS");
    if (value && *value && snprintf(banks, sizeof(banks), "shadow-banks=%s", value) < (int)sizeof(banks))
        settings[count++] = banks;
    if (getenv("ELFRUN_SHADOW_FAULTS")) settings[count++] = "shadow-faults";
    value = getenv("ELFRUN_SHADOW_CHECKED");
    if (value && !strcmp(value, "0")) settings[count++] = "shadow-unchecked";
    debug_options_set(settings, count, tables);
}

#endif
