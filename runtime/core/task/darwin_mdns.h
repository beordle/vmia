#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_MDNS_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_MDNS_H

// Built-in portable mini mDNSResponder service for standalone Darwin guests (`vmia run`).
// Speaks Apple's /var/run/mDNSResponder IPC protocol (dnssd_ipc) in pure core/ C and
// resolves hostnames via core/net/ (guest_socket_dns_exchange + dns_wire), so it works
// identically on macOS, Linux, Windows, and WebAssembly while honoring --egress and --dns.

struct KernelTask;

// Replace guest descriptor `fd` with a connected virtual mDNSResponder stream socket.
// Returns 0 on success or a negative Linux errno.
int darwin_mdns_connect(struct KernelTask *task, int fd);

#endif
