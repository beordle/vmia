// The macOS workers' own debugging switches as tables alone (switches.h).

#include "switches.h"

#include <stddef.h>

const DebugOptionInfo fixed_native_debug_options[] = {
    {"shadow-trace", NULL, "report what the engine translates, and each system call"},
    {"shadow-stats", NULL, "print the engine's counters when a process ends"},
    {"shadow-share", NULL, "with a guest window: the instance's processes share translations"},
    {"seccomp-trace", NULL, "report each system call a seccomp filter decides"},
    {"no-code-write-watch", NULL, "do not watch the pages of translated code for the guest's writes"},
    {NULL, NULL, NULL},
};

const DebugOptionInfo darwin_x86_debug_options[] = {
    {"shadow-trace", NULL, "report what the engine translates"},
    {"compat-trace", NULL, "with the 32-bit engine (WoW64): report what it runs"},
    {NULL, NULL, NULL},
};
