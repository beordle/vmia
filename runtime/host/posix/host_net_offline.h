#ifndef ELF_RUNTIME_HOST_POSIX_HOST_NET_OFFLINE_H
#define ELF_RUNTIME_HOST_POSIX_HOST_NET_OFFLINE_H

// The POSIX host's sockets when the instance has no network (refactor/10-network.md, "No network
// on the host"). Under --egress deny the worker's sandbox forbids host sockets
// (refactor/45-sandbox.md), and core needs none: every destination outside is refused and the
// loopback is its own. Then host/posix/host_net.c makes the guest's sockets those of a host with no
// network (host/common/offline_net.h), numbered where no descriptor is; the rest of its primitives
// tell them apart by their number, so a socket made before stays a descriptor.

#include "core/net/host_net.h"

// Called by the worker once it has read the egress setting, before any guest socket: `offline`
// when the instance's traffic reaches nothing outside (!kernel_egress_reaches_outside). Once set it
// stays for the host process and its forks. 0, or -ENOMEM.
int posix_host_net_set_offline(int offline);

// Whether `socket` is one of those, which no host call takes.
int posix_host_net_is_offline(KernelHostSocket socket);

// The descriptor `socket` is, or -1 for one of those.
static inline int posix_host_socket_fd(KernelHostSocket socket) {
    return posix_host_net_is_offline(socket) ? -1 : (int)socket;
}

#endif
