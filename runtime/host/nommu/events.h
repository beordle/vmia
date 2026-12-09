#ifndef ELF_RUNTIME_HOST_WASM_EVENTS_H
#define ELF_RUNTIME_HOST_WASM_EVENTS_H

#include "core/fd/fd_events.h"

// Host.events of every guest process of the WebAssembly host (host_system.c).
extern const GuestFdEventOps wasm_fd_events;

#endif
