#ifndef VMIA_WINDOWS_ROUTE_H
#define VMIA_WINDOWS_ROUTE_H

#include <winsock2.h>
#include <ws2tcpip.h>

// On an IPv4-only uplink Winsock can choose fe80::/10 for a destination
// in 2000::/3. A router cannot forward packets from this source off-link.
static inline int windows_route_scope_mismatch(const struct in6_addr *destination,
                                                const struct sockaddr_storage *local, DWORD bytes) {
    if (bytes < sizeof(struct sockaddr_in6) || local->ss_family != AF_INET6) return 0;
    const struct sockaddr_in6 *source = (const struct sockaddr_in6 *)local;
    return (destination->s6_addr[0] & 0xe0) == 0x20 && IN6_IS_ADDR_LINKLOCAL(&source->sin6_addr);
}

#endif
