#ifndef ELF_RUNTIME_HOST_WASM_NET_LOOK_H
#define ELF_RUNTIME_HOST_WASM_NET_LOOK_H

// The WebAssembly host's look at the sockets parked calls wait on (host/wasm/host_net.c): the
// worker's KernelSchedHost.idle, which never sleeps (the embedder's event loop does that, and
// steps the module again when a relay's stream moved, refactor/40-wisp.md).

#include "core/sched/sched.h"

#include <stddef.h>

// Signals the blocker of each entry of `natives` that has a socket ready for what it waits for.
// Returns how many it signalled.
size_t wasm_net_look(const KernelSchedNative *natives, size_t count);

// Nonzero while at least one Wisp-relayed socket is open (Worker 0 owns the JS WispNetwork).
int wasm_net_has_relayed(void);

#endif
