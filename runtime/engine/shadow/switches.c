// The shadow engines' debugging switches as tables alone (switches.h).

#include "engine/shadow/switches.h"

#include <stddef.h>

const DebugOptionInfo gdb_rsp_debug_options[] = {
    {"gdb", "PORT", "serve GDB/LLDB on 127.0.0.1:PORT; the guest waits for it before its first instruction"},
    {NULL, NULL, NULL},
};

const DebugOptionInfo x86_shadow_debug_options[] = {
    {"shadow-banks", "COUNT[:BYTES]", "at most COUNT banks of translated code per process, of BYTES each"},
    {"shadow-faults", NULL, "report each fault the engine takes for the guest"},
    {"shadow-unchecked", NULL, "check no page of translated code against the guest's writes"},
    {NULL, NULL, NULL},
};
