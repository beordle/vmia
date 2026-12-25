#ifndef VMIA_HOST_DARWIN_GUEST_PRIMITIVES_H
#define VMIA_HOST_DARWIN_GUEST_PRIMITIVES_H

#include "personality/darwin/syscall.h"
#include "core/util/debug_options.h"

extern const DarwinHost darwin_guest_primitives;
// Its debugging switches (core/util/debug_options.h), which the macOS AArch64 worker lists.
extern const DebugOptionInfo guest_primitives_debug_options[];

#endif
