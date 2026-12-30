#ifndef ELF_RUNTIME_HOST_WASM_NET_LOOK_H
#define ELF_RUNTIME_HOST_WASM_NET_LOOK_H

// The WebAssembly host's look at the sockets parked calls wait on (host/wasm/host_net.c): the
// worker's KernelSchedHost.idle, which never sleeps (the embedder's event loop does that, and
// steps the module again when a relay's stream moved, refactor/40-wisp.md).

#include "core/fd/fd_table.h"
#include "core/sched/sched.h"

#include <stddef.h>

// Signals the blocker of each entry of `natives` that has a socket ready for what it waits for.
// Returns how many it signalled.
size_t wasm_net_look(const KernelSchedNative *natives, size_t count);

// The relay's streams are the first worker's (host/wasm/home.h): opening one, and moving its bytes,
// are done there. Another worker polls what the first saw last, and leaves it the closing.
// Whether a call on `resource` needs the first worker: a stream of the relay or, where the call may
// make it one (`sends`: connect, and a datagram's first send), any socket of the host's.
int wasm_net_needs_home(const GuestFdResource *resource, int sends);
// The first worker's turn: closes what others left it, and sees where each stream is.
void wasm_net_settle(void);
// Nonzero while there is a stream, or one to close.
int wasm_net_has_relayed(void);

#endif
