#ifndef VMIA_LINUX_NETWORK_H
#define VMIA_LINUX_NETWORK_H

#include "filesystem.h"
#include "../core/socket.h"

const GuestSockets *linux_guest_sockets(void);
void linux_sockets_init(const GuestMemory *memory);

extern const GuestFdEventOps linux_fd_events;
int64_t linux_socket_operation(LinuxFiles *fs, GuestOperation op, const uint64_t args[6]);

#endif
