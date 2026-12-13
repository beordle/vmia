#ifndef ELF_RUNTIME_HOST_POSIX_HOST_NET_BROKER_H
#define ELF_RUNTIME_HOST_POSIX_HOST_NET_BROKER_H

#include "host/common/host_socket.h"

// Optional socket() broker hook for a seccomp-caged POSIX worker (refactor/45-sandbox.md, Phase 2).
// When set, host_socket() (host/common/host_socket.h) asks it for every new host socket instead of
// calling socket(2).
void posix_host_net_set_socket_broker(int (*fn)(int domain, int type, int protocol));

#endif
