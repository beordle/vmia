#ifndef VMIA_CORE_TASK_DARWIN_DNSSD_H
#define VMIA_CORE_TASK_DARWIN_DNSSD_H

#include "personality/darwin/mdns.h"

#include <stddef.h>
#include <stdint.h>

// Cross-platform in-kernel XPC responder for macOS `com.apple.dnssd.service`
// (used by libdns_services.dylib / Network.framework nw_resolver / NSURLSession).
// Pure core/ C, backed by darwin_mdns_resolve (localhost / IP literal / core/net/ UDP DNS),
// so it works identically on macOS, Linux, and Windows while honoring --egress.

enum {
    DARWIN_DNSSD_CMD_UNKNOWN = 0,
    DARWIN_DNSSD_CMD_GETADDRINFO = 1,
    DARWIN_DNSSD_CMD_STOP = 2,
};

typedef struct {
    int command;
    uint64_t id;
    char hostname[256];
    uint64_t protocols;        // 0 = any (v4 + v6), 1 = IPv4 only, 2 = IPv6 only
    uint64_t flags;
    int has_service_scheme;    // non-zero when params.service_scheme (HTTPS/SVCB) was requested
} DarwinDnssdRequest;

// Parse an @XPC v5 binary dictionary payload sent to com.apple.dnssd.service.
// Returns 1 on valid XPC dictionary, 0 on malformed/truncated input.
int darwin_dnssd_parse_request(const void *xpc, size_t xpc_len, DarwinDnssdRequest *out);

// Build an @XPC v5 binary dictionary event payload for a getaddrinfo response.
// Returns bytes written to `out` (4-byte aligned), or 0 if `cap` is too small.
size_t darwin_dnssd_build_response(const DarwinDnssdRequest *req,
                                   const DarwinDnsRecord *records, size_t count,
                                   void *out, size_t cap);

#endif
