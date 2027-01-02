#ifndef VMIA_CORE_TASK_DARWIN_NECP_H
#define VMIA_CORE_TASK_DARWIN_NECP_H

#include "core/fd/files.h"

#include <stddef.h>
#include <stdint.h>

// Minimal cross-platform in-kernel Darwin NECP (Network Extension Control
// Protocol) responder for syscalls necp_open (501) and necp_client_action (502).
// Lets Network.framework (NWPathMonitor, NWConnection), CFNetwork, and
// NSURLSession evaluate a satisfied IPv4 + DNS network path on any host OS.
enum {
    DARWIN_NECP_ACTION_ADD = 1,
    DARWIN_NECP_ACTION_REMOVE = 2,
    DARWIN_NECP_ACTION_COPY_PARAMETERS = 3,
    DARWIN_NECP_ACTION_COPY_RESULT = 4,
    DARWIN_NECP_ACTION_COPY_LIST = 5,
    DARWIN_NECP_ACTION_COPY_AGENT = 8,
    DARWIN_NECP_ACTION_COPY_INTERFACE = 9,
    DARWIN_NECP_ACTION_AGENT_USE = 11,
    DARWIN_NECP_ACTION_COPY_CLIENT_UPDATE = 12,
    DARWIN_NECP_ACTION_ADD_FLOW = 14,
    DARWIN_NECP_ACTION_REMOVE_FLOW = 15,
    DARWIN_NECP_ACTION_COPY_UPDATED_RESULT = 16,
    DARWIN_NECP_ACTION_ADD_FLOW_V2 = 17,
    DARWIN_NECP_ACTION_CLAIM = 18,
    DARWIN_NECP_ACTION_SIGN = 19,
    DARWIN_NECP_ACTION_UPDATE_CACHE = 20,
    DARWIN_NECP_ACTION_COPY_CLIENT_UPDATE_V2 = 21,
    DARWIN_NECP_ACTION_COPY_TRAFFIC_CLASS = 22,
};

// Open a new NECP client file descriptor in `files`. Returns fd >= 0 or -errno.
int darwin_necp_open(KernelFiles *files, int cloexec);

// Verify that `fd` in `files` is a valid NECP descriptor. Returns 0 or -EBADF.
int darwin_necp_check_fd(KernelFiles *files, int fd);

// Allocate and record a new non-zero 16-byte client UUID for NECP_CLIENT_ACTION_ADD.
void darwin_necp_add_client(KernelFiles *files, int fd, uint8_t out_id[16]);

// Consume one pending update for COPY_UPDATED_RESULT. Returns 1 and copies the
// client UUID into `out_id` if an update was pending, or 0 when drained.
int darwin_necp_pop_update(KernelFiles *files, int fd, uint8_t out_id[16]);

// Build the TLV result stream for NECP_CLIENT_ACTION_COPY_RESULT /
// COPY_UPDATED_RESULT. Returns bytes written (91 when satisfied, 66 otherwise)
// or 0 if `cap` is too small.
size_t darwin_necp_build_result(const uint8_t client_id[16], int satisfied, void *out, size_t cap);

// Build the 116-byte necp_interface_details struct for
// NECP_CLIENT_ACTION_COPY_INTERFACE. Returns 116 or 0 if `cap` is too small.
size_t darwin_necp_build_interface(uint32_t if_index, void *out, size_t cap);

// Build the netagent struct (216-byte header + 93-byte bplist00 DNSAgent config)
// for NECP_CLIENT_ACTION_COPY_AGENT (action 8). Returns 309 or 0 if the UUID
// does not match the built-in DNS netagent or `cap` is too small.
size_t darwin_necp_build_dns_agent(const uint8_t agent_uuid[16], void *out, size_t cap);

// Open a new Darwin PF_ROUTE (AF_ROUTE=17) routing socket in `files` that
// answers RTM_GET lookups with the virtual en0 (10.0.2.15 via 10.0.2.2) and
// lo0 (127.0.0.1) routes so SCNetworkReachability and Network.framework see a
// valid IPv4 default route on non-Darwin hosts.
int darwin_pf_route_open(KernelFiles *files, int cloexec, uint32_t pid);

#endif
