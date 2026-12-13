#ifndef ELF_RUNTIME_HOST_COMMON_HOST_SOCKET_H
#define ELF_RUNTIME_HOST_COMMON_HOST_SOCKET_H

// A host socket made as this worker may make one. A POSIX host makes it (host/posix/host_socket.c):
// by the broker when one is set (a caged worker, whose seccomp filter kills socket(2),
// host/posix/host_net_broker.h), else by socket(2). Every host socket of a POSIX worker comes from
// here: the guest's (host/posix/host_net.c), the worker's own fetches (host/posix/fetch.c, a lazy
// restore's Range requests among them), its debugger's server (gdb_rsp_host.c) and post-copy
// migration's transport (postcopy_tcp.c). On Windows those transports call WinSock's socket().
int host_socket(int domain, int type, int protocol);

#endif
