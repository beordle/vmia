#ifndef ELF_RUNTIME_ENGINE_SHADOW_SWITCHES_H
#define ELF_RUNTIME_ENGINE_SHADOW_SWITCHES_H

// The debugging switches (core/util/debug_options.h) of the shadow engines and their debugger, as
// tables alone: a program lists them that does not link the engine, the macOS launcher, which
// checks a worker's switches and prints them for `vmia run --debug help` (refactor/31-cli.md,
// section 4). The engines read them where they use them.

#include "core/util/debug_options.h"

// The GDB server's (gdb_rsp.h): gdb=PORT. A worker whose engine starts the server lists it.
extern const DebugOptionInfo gdb_rsp_debug_options[];
// The x86-64 engine's (x86_64.h).
extern const DebugOptionInfo x86_shadow_debug_options[];

#endif
