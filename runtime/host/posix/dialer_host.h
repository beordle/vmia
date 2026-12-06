#ifndef ELF_RUNTIME_HOST_POSIX_DIALER_HOST_H
#define ELF_RUNTIME_HOST_POSIX_DIALER_HOST_H

// The socket calls of the broker's dials (core/net/dialer.h) on a POSIX host: nonblocking host
// stream sockets of the guest socket's family, an IPv4 proxy reached from an IPv6 socket by its
// IPv4-mapped address. The broker brings what becomes of a dial that ended (`done`).

#include "core/net/dialer.h"

KernelDialerHost posix_dialer_host(void (*done)(void *context, KernelObjectId description, uint32_t serial,
                                                uintptr_t socket, int error));

#endif
