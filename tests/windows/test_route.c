// Exercise the address families independently of the test host's routes.
#include "../core/check.h"
#include "host/win32/route.h"

int main(void) {
    struct sockaddr_storage local = {.ss_family = AF_INET6};
    struct sockaddr_in6 *source = (struct sockaddr_in6 *)&local;
    struct in6_addr remote = {0};
    remote.s6_addr[0] = 0x2a;
    source->sin6_addr.s6_addr[0] = 0xfe;
    source->sin6_addr.s6_addr[1] = 0x80;
    CHECK(windows_route_scope_mismatch(&remote, &local, sizeof(*source)));
    CHECK(!windows_route_scope_mismatch(&remote, &local, sizeof(*source) - 1));
    local.ss_family = AF_INET;
    CHECK(!windows_route_scope_mismatch(&remote, &local, sizeof(*source)));
    local.ss_family = AF_INET6;
    remote = source->sin6_addr;
    CHECK(!windows_route_scope_mismatch(&remote, &local, sizeof(*source)));
    remote.s6_addr[0] = 0xfd;
    CHECK(!windows_route_scope_mismatch(&remote, &local, sizeof(*source)));
    remote.s6_addr[0] = 0x20;
    source->sin6_addr.s6_addr[0] = 0x20;
    CHECK(!windows_route_scope_mismatch(&remote, &local, sizeof(*source)));
    return check_result();
}
