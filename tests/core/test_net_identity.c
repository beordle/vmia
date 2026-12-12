// The guest's network identity (core/net/identity.h; refactor/10-network.md, "Guest network
// identity"): the same addresses through each of the ways the kernel tells them.

#include "check.h"
#include "linux_errno.h"
#include "net/identity.h"

#include <stdlib.h>
#include <string.h>

static int rendered(KernelNetFile file, const char *expected) {
    size_t length;
    char *text = kernel_net_render(file, &length);
    int same = text && length == strlen(expected) && !memcmp(text, expected, length);
    if (!same) fprintf(stderr, "rendered %d: \"%.*s\"\n", (int)file, text ? (int)length : 0, text ? text : "");
    free(text);
    return same;
}

static int has_line(KernelNetFile file, const char *line) {
    size_t length;
    char *text = kernel_net_render(file, &length);
    int found = text && strstr(text, line) != NULL;
    free(text);
    return found;
}

static int sys(const char *device, const char *attribute, const char *expected) {
    size_t length;
    char *text = kernel_net_render_sys(device, attribute, &length, 0);
    int same = text && length == strlen(expected) && !memcmp(text, expected, length);
    free(text);
    return same;
}

static void check_classify(void) {
    const uint8_t any[4] = {0}, loop[4] = {127, 1, 2, 3}, own[4] = {10, 0, 2, 15}, gateway[4] = {10, 0, 2, 2},
                  outside[4] = {93, 184, 216, 34};
    KernelNetAddress address = kernel_net_ipv4(any);
    CHECK_EQ(kernel_net_classify(&address), KERNEL_NET_ANY);
    address = (KernelNetAddress){{0}};
    CHECK_EQ(kernel_net_classify(&address), KERNEL_NET_ANY);
    address.bytes[15] = 1;
    CHECK_EQ(kernel_net_classify(&address), KERNEL_NET_LOOPBACK);
    address = kernel_net_ipv4(loop);
    CHECK_EQ(kernel_net_classify(&address), KERNEL_NET_LOOPBACK);
    address = kernel_net_ipv4(own);
    CHECK_EQ(kernel_net_classify(&address), KERNEL_NET_GUEST);
    // The gateway is the host, which the guest reaches directly, not through egress.
    address = kernel_net_ipv4(gateway);
    CHECK_EQ(kernel_net_classify(&address), KERNEL_NET_HOST);
    address = kernel_net_ipv4(outside);
    CHECK_EQ(kernel_net_classify(&address), KERNEL_NET_OUTSIDE);
    KernelNetAddress guest_address = kernel_net_guest_address(), own_address = kernel_net_ipv4(own),
                     gateway_address = kernel_net_gateway_address(), expected_gateway = kernel_net_ipv4(gateway);
    CHECK(kernel_net_address_equal(&guest_address, &own_address));
    CHECK(kernel_net_address_equal(&gateway_address, &expected_gateway));
}

static void check_sockaddr(void) {
    // struct sockaddr_in for 127.0.0.1:8080, and back as IPv4 and as v4-mapped IPv6.
    const uint8_t in[16] = {2, 0, 0x1f, 0x90, 127, 0, 0, 1};
    KernelNetSockaddr endpoint;
    int family;
    CHECK_EQ(kernel_net_sockaddr_from_linux(in, sizeof(in), &endpoint, &family), 0);
    CHECK_EQ(family, 2);
    CHECK_EQ(endpoint.port, 8080);
    CHECK(kernel_net_is_ipv4(&endpoint.address));
    uint8_t out[28];
    CHECK_EQ(kernel_net_sockaddr_to_linux(&endpoint, 2, out), 16);
    CHECK(!memcmp(out, in, 8));
    CHECK_EQ(kernel_net_sockaddr_to_linux(&endpoint, 10, out), 28);
    CHECK_EQ(out[0], 10);
    CHECK_EQ(out[18], 0xff);
    CHECK_EQ(out[19], 0xff);
    CHECK_EQ(out[20], 127);
    CHECK_EQ(kernel_net_sockaddr_from_linux(in, 8, &endpoint, &family), -LINUX_EINVAL);
    const uint8_t unix_family[16] = {1, 0};
    CHECK_EQ(kernel_net_sockaddr_from_linux(unix_family, sizeof(unix_family), &endpoint, &family), -LINUX_EAFNOSUPPORT);
}

static void check_files(void) {
    CHECK(rendered(KERNEL_NET_ETC_HOSTNAME, "vmia\n"));
    CHECK(rendered(KERNEL_NET_PROC_HOSTNAME, "vmia\n"));
    CHECK(rendered(KERNEL_NET_PROC_DOMAINNAME, "(none)\n"));
    CHECK(rendered(KERNEL_NET_ETC_HOSTS,
                   "127.0.0.1\tlocalhost\n::1\tlocalhost ip6-localhost ip6-loopback\n10.0.2.15\tvmia\n"));
    CHECK(rendered(KERNEL_NET_ETC_RESOLV_CONF, "nameserver 8.8.8.8\nnameserver 1.1.1.1\n"));
    // The default route through the gateway, and eth0's subnet, in /proc/net/route's byte order.
    CHECK(has_line(KERNEL_NET_PROC_ROUTE, "\neth0\t00000000\t0202000A\t0003\t0\t0\t0\t00000000\t"));
    CHECK(has_line(KERNEL_NET_PROC_ROUTE, "\neth0\t0002000A\t00000000\t0001\t0\t0\t0\t00FFFFFF\t"));
    CHECK(has_line(KERNEL_NET_PROC_IF_INET6, "00000000000000000000000000000001 01 80 10 80       lo\n"));
    CHECK(has_line(KERNEL_NET_PROC_DEV, "    lo:"));
    CHECK(has_line(KERNEL_NET_PROC_DEV, "  eth0:"));
}

static void check_sys(void) {
    CHECK(sys("eth0", "address", "02:00:00:00:00:01\n"));
    CHECK(sys("eth0", "mtu", "1500\n"));
    CHECK(sys("eth0", "ifindex", "2\n"));
    CHECK(sys("eth0", "operstate", "up\n"));
    CHECK(sys("eth0", "type", "1\n"));
    CHECK(sys("lo", "type", "772\n"));
    CHECK(sys("lo", "mtu", "65536\n"));
    size_t length = 7;
    CHECK(!kernel_net_render_sys("eth1", "mtu", &length, 0) && length == 0);
    CHECK(!kernel_net_render_sys("eth0", "speed", &length, 0) && length == 0);
    char *hidden = kernel_net_render_sys("eth0", "address", &length, 1);
    CHECK(hidden && !strcmp(hidden, "02:00:00:00:00:00\n"));
    free(hidden);
    const KernelNetInterface *eth0 = kernel_net_interface("eth0", 0);
    CHECK(eth0 && eth0 == kernel_net_interface(NULL, 2) && eth0 == kernel_net_identity.uplink);
    CHECK(!kernel_net_interface(NULL, 3));
}

// The interface ioctls, on a struct ifreq (40 bytes) and ifconf (16) in guest memory.
static struct {
    _Alignas(16) uint8_t request[40];
    uint8_t conf[16];
    uint8_t list[4 * 40];
} guest;

static void check_ioctl(void) {
    GuestRegion region = {.start = {(uintptr_t)&guest}, .size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096};
    uint64_t request = (uintptr_t)guest.request;
    CHECK(kernel_net_ioctl_request(0x8915));  // SIOCGIFADDR
    CHECK(!kernel_net_ioctl_request(0x5421)); // FIONBIO

    memset(guest.request, 0, sizeof(guest.request));
    memcpy(guest.request, "eth0", 5);
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8915, request, 0), 0);
    CHECK_EQ(guest.request[16], 2); // AF_INET
    CHECK(!memcmp(guest.request + 20, (const uint8_t[]){10, 0, 2, 15}, 4));
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x891b, request, 0), 0); // SIOCGIFNETMASK
    CHECK(!memcmp(guest.request + 20, (const uint8_t[]){255, 255, 255, 0}, 4));
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8919, request, 0), 0); // SIOCGIFBRDADDR
    CHECK(!memcmp(guest.request + 20, (const uint8_t[]){10, 0, 2, 255}, 4));
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8927, request, 0), 0); // SIOCGIFHWADDR
    CHECK_EQ(guest.request[16] | guest.request[17] << 8, 1); // ARPHRD_ETHER
    CHECK(!memcmp(guest.request + 18, (const uint8_t[]){2, 0, 0, 0, 0, 1}, 6));
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8927, request, 1), 0);
    CHECK(!memcmp(guest.request + 18, (const uint8_t[]){2, 0, 0, 0, 0, 0}, 6));
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8921, request, 0), 0); // SIOCGIFMTU
    CHECK_EQ(guest.request[16] | guest.request[17] << 8, 1500);
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8933, request, 0), 0); // SIOCGIFINDEX
    CHECK_EQ(guest.request[16], 2);
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8913, request, 0), 0); // SIOCGIFFLAGS: up and running
    CHECK_EQ((guest.request[16] | guest.request[17] << 8) & 0x41, 0x41);
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8914, request, 0), -LINUX_EPERM); // SIOCSIFFLAGS
    // Each set consumes a read-only ifreq. Reapplying the current identity is permitted,
    // while a change must fail without altering what the next reader observes.
    const uint32_t getters[] = {0x8913, 0x8915, 0x891b, 0x8921};
    for (unsigned n = 0; n < 4; n++) {
        uint32_t get = getters[n], set = get + 1;
        CHECK(kernel_net_ioctl_request(set));
        CHECK_EQ(kernel_net_ioctl(NULL, &memory, get, request, 0), 0);
        unsigned byte = n == 1 || n == 2 ? 23 : 16;
        uint8_t original = guest.request[byte];
        region.permissions = GUEST_READ;
        CHECK_EQ(kernel_net_ioctl(NULL, &memory, set, request, 0), -LINUX_EPERM);
        CHECK_EQ(kernel_net_ioctl(NULL, &memory, set, request, KERNEL_NET_ADMIN), 0);
        guest.request[byte] ^= 1;
        CHECK_EQ(kernel_net_ioctl(NULL, &memory, set, request, KERNEL_NET_ADMIN), -LINUX_EOPNOTSUPP);
        region.permissions = GUEST_READ | GUEST_WRITE;
        CHECK_EQ(kernel_net_ioctl(NULL, &memory, get, request, 0), 0);
        CHECK_EQ(guest.request[byte], original);
    }

    memset(guest.request, 0, sizeof(guest.request));
    guest.request[16] = 1;
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8910, request, 0), 0); // SIOCGIFNAME of index 1
    CHECK(!strcmp((const char *)guest.request, "lo"));
    memcpy(guest.request, "eth9", 5);
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8915, request, 0), -LINUX_ENODEV);
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8915, 16, 0), -LINUX_EFAULT);

    // SIOCGIFCONF: the interfaces with an IPv4 address, then only the size with a NULL buffer.
    uint64_t list = (uintptr_t)guest.list;
    int32_t size = (int32_t)sizeof(guest.list);
    memcpy(guest.conf, &size, 4);
    memcpy(guest.conf + 8, &list, 8);
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8912, (uintptr_t)guest.conf, 0), 0);
    memcpy(&size, guest.conf, 4);
    CHECK_EQ(size, 80);
    CHECK(!strcmp((const char *)guest.list, "lo") && !strcmp((const char *)guest.list + 40, "eth0"));
    CHECK(!memcmp(guest.list + 40 + 20, (const uint8_t[]){10, 0, 2, 15}, 4));
    memset(guest.conf + 8, 0, 8);
    CHECK_EQ(kernel_net_ioctl(NULL, &memory, 0x8912, (uintptr_t)guest.conf, 0), 0);
    memcpy(&size, guest.conf, 4);
    CHECK_EQ(size, 80);
}

int main(void) {
    check_classify();
    check_sockaddr();
    check_files();
    check_sys();
    check_ioctl();
    return check_result();
}
