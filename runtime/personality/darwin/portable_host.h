#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_PORTABLE_HOST_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_PORTABLE_HOST_H

#include "personality/darwin/syscall.h"

// A host-independent DarwinHost for non-macOS workers (Linux, Windows, Wasm)
// running Darwin Mach-O guests without macOS host APIs.
extern const DarwinHost darwin_portable_host;

// Merges `darwin_portable_host` as the baseline with any non-NULL overrides from `overrides`.
// Hosts supply only their optional acceleration or host-service bridge callbacks.
void kernel_darwin_host_with_defaults(const DarwinHost *overrides, DarwinHost *out);

#endif
