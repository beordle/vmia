// The shadow engines' debugging switches as tables alone (switches.h).

#include "engine/shadow/switches.h"

#include <stddef.h>

const DebugOptionInfo gdb_rsp_debug_options[] = {
    {"gdb", "PORT", "serve GDB/LLDB on 127.0.0.1:PORT; the guest waits for it before its first instruction"},
    {"gdb-follow-fork", NULL,
     "with gdb=PORT: a fork's child serves its own session on a fresh 127.0.0.1 port it prints,\n"
     "    and waits for a debugger there before the child's first instruction"},
    {NULL, NULL, NULL},
};

const DebugOptionInfo x86_shadow_debug_options[] = {
    {"shadow-banks", "COUNT[:BYTES]", "at most COUNT banks of translated code per process, of BYTES each"},
    {"shadow-faults", NULL, "report each fault the engine takes for the guest"},
    {"shadow-unchecked", NULL, "check no page of translated code against the guest's writes"},
    {"shadow-emulate-xsave", NULL,
     "save the guest's vectors with FXSAVE and emulate its XSAVE family, as on a host without XSAVE (Rosetta 2)"},
    {"shadow-host-xsave", NULL, "save the guest's vectors with the host's XSAVE even where it is emulated (measurements)"},
    {"shadow-trap-sites", "SECONDS",
     "count the engine's traps, kicks, write-watch and guest faults per guest RIP; print them when a\n"
     "    process ends, and every SECONDS (0: only then)"},
    {"tsc-hz", "HZ", "tick the guest's TSC at HZ ticks/second (default 1e9); a low constant keeps cycle-timing checks believable"},
    {NULL, NULL, NULL},
};
