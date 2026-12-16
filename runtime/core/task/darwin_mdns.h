#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_MDNS_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_MDNS_H

// Built-in portable mini mDNSResponder service for standalone Darwin guests (`vmia run`).
// Speaks Apple's /var/run/mDNSResponder IPC protocol (dnssd_ipc) in pure core/ C and
// resolves hostnames via core/net/ (guest_socket_dns_exchange + dns_wire), so it works
// identically on macOS, Linux, Windows, and WebAssembly while honoring --egress and --dns.

#include <stddef.h>
#include <stdint.h>

struct KernelProcess;
struct KernelTask;

typedef struct {
    uint16_t type;
    uint16_t rdlen;
    uint32_t ttl;
    uint8_t rdata[16];
} DarwinDnsRecord;

// Resolve `name` for DNS record type `qtype` (1=A, 28=AAAA) using localhost/IP-literal
// fast paths and core/net/'s portable UDP DNS exchange (honoring --egress and --dns).
// Returns the number of records written to `records` (at most `max_records`).
size_t darwin_mdns_resolve(struct KernelProcess *process, const char *name, uint16_t qtype,
                           DarwinDnsRecord *records, size_t max_records);

// Replace guest descriptor `fd` with a connected virtual mDNSResponder stream socket.
// Returns 0 on success or a negative Linux errno.
int darwin_mdns_connect(struct KernelTask *task, int fd);

#endif
