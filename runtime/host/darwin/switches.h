#ifndef ELF_RUNTIME_HOST_DARWIN_SWITCHES_H
#define ELF_RUNTIME_HOST_DARWIN_SWITCHES_H

// The debugging switches (core/util/debug_options.h) of the macOS workers' own layers, as tables
// alone: the launcher lists them too, which does not link the workers (engine/shadow/switches.h
// says why). Each is read where it is used.

#include "core/util/debug_options.h"

// The AArch64 worker's engine host (fixed_native.c).
extern const DebugOptionInfo fixed_native_debug_options[];
// The x86-64 worker's engine host (shadow_x86_64.c) and its 32-bit engine (compat_x86.c).
extern const DebugOptionInfo darwin_x86_debug_options[];

#endif
