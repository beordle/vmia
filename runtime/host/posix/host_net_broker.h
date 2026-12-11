#ifndef ELF_RUNTIME_HOST_POSIX_HOST_NET_BROKER_H
#define ELF_RUNTIME_HOST_POSIX_HOST_NET_BROKER_H

// Optional socket() broker hook for a seccomp-caged POSIX worker (refactor/45-sandbox.md, Phase 2).
// When set, host/posix/host_net.c obtains new internet sockets from the broker instead of calling
// socket(2) directly.
void posix_host_net_set_socket_broker(int (*fn)(int domain, int type, int protocol));

// A host socket made as this worker may make one: by the broker when one is set (the caged worker,
// whose seccomp filter kills socket(2)), else by socket(2). Every host socket of the worker comes
// from here: the guest's (host_net.c) and the worker's own fetches (fetch.c, a lazy restore's
// Range requests among them).
int posix_host_socket(int domain, int type, int protocol);

#endif
