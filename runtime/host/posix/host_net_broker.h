#ifndef ELF_RUNTIME_HOST_POSIX_HOST_NET_BROKER_H
#define ELF_RUNTIME_HOST_POSIX_HOST_NET_BROKER_H

// Optional socket() broker hook for a seccomp-caged POSIX worker (refactor/45-sandbox.md, Phase 2).
// When set, host/posix/host_net.c obtains new internet sockets from the broker instead of calling
// socket(2) directly.
void posix_host_net_set_socket_broker(int (*fn)(int domain, int type, int protocol));

#endif
