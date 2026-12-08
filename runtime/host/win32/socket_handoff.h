#ifndef ELF_RUNTIME_WINDOWS_SOCKET_HANDOFF_H
#define ELF_RUNTIME_WINDOWS_SOCKET_HANDOFF_H

#include "host/win32/fork.h"

// Winsock generates a process-specific packet for each source socket while the child is suspended.
int windows_socket_handoff_add(WindowsSnapshot *snapshot, uint32_t tag, const uintptr_t *sockets, size_t count);
int windows_socket_handoff_open(const void *packets, size_t size, uint32_t index, uintptr_t *out);
// Closes a host socket as the guest's close does (host_net.c: KernelHostNet.close).
void host_socket_close(uintptr_t native);

#endif
