#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_PORTABLE_HOST_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_PORTABLE_HOST_H

#include "core/task/darwin_syscall.h"

// A host-independent DarwinHost for non-macOS workers (Linux, Windows, Wasm)
// running Darwin Mach-O guests without macOS host APIs.
extern const DarwinHost darwin_portable_host;

#endif
