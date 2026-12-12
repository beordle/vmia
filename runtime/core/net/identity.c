// The guest's network identity (identity.h).

#include "identity.h"
#include "core/net/netlink.h"
#include "core/net/routing.h"
#include "../linux_errno.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    LINUX_AF_INET = 2,
    LINUX_AF_INET6 = 10,
    IFF_UP = 0x1,
    IFF_BROADCAST = 0x2,
    IFF_LOOPBACK = 0x8,
    IFF_RUNNING = 0x40,
    IFF_MULTICAST = 0x1000,
    IFF_LOWER_UP = 0x10000,
};

static const char *const nameservers[] = {"8.8.8.8", "1.1.1.1"};

static const KernelNetInterface interfaces[] = {
    {.name = "lo", .index = 1, .type = 772, .flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING | IFF_LOWER_UP,
     .mtu = 65536, .ipv4 = {127, 0, 0, 1}, .ipv4_prefix = 8,
     .ipv6 = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, .ipv6_prefix = 128, .ipv6_scope = 254},
    {.name = "eth0", .index = 2, .type = 1,
     .flags = IFF_UP | IFF_BROADCAST | IFF_RUNNING | IFF_MULTICAST | IFF_LOWER_UP, .mtu = 1500,
     .mac = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01}, .ipv4 = {10, 0, 2, 15}, .ipv4_prefix = 24},
};

const KernelNetIdentity kernel_net_identity = {
    .hostname = "vmia",
    .domainname = "(none)",
    .interfaces = interfaces,
    .interface_count = sizeof(interfaces) / sizeof(interfaces[0]),
    .uplink = &interfaces[1],
    .gateway = {10, 0, 2, 2},
    .nameservers = nameservers,
    .nameserver_count = sizeof(nameservers) / sizeof(nameservers[0]),
};

// ---- Addresses ----------------------------------------------------------------------------------

static const uint8_t v4_mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};

KernelNetAddress kernel_net_ipv4(const uint8_t ip[4]) {
    KernelNetAddress address;
    memcpy(address.bytes, v4_mapped, 12);
    memcpy(address.bytes + 12, ip, 4);
    return address;
}

int kernel_net_is_ipv4(const KernelNetAddress *address) { return !memcmp(address->bytes, v4_mapped, 12); }

int kernel_net_address_equal(const KernelNetAddress *a, const KernelNetAddress *b) {
    return !memcmp(a->bytes, b->bytes, sizeof(a->bytes));
}

int kernel_net_sockaddr_equal(const KernelNetSockaddr *a, const KernelNetSockaddr *b) {
    return a->port == b->port && kernel_net_address_equal(&a->address, &b->address);
}

int kernel_net_sockaddr_from_linux(const void *bytes, size_t size, KernelNetSockaddr *out, int *family) {
    const uint8_t *in = bytes;
    if (size < 2) return -LINUX_EINVAL;
    uint16_t kind;
    memcpy(&kind, in, 2);
    if (kind == LINUX_AF_INET) {
        if (size < 16) return -LINUX_EINVAL;
        out->address = kernel_net_ipv4(in + 4);
    } else if (kind == LINUX_AF_INET6) {
        if (size < 24) return -LINUX_EINVAL;
        memcpy(out->address.bytes, in + 8, 16);
    } else {
        return -LINUX_EAFNOSUPPORT;
    }
    out->port = (uint16_t)(in[2] << 8 | in[3]);
    *family = kind;
    return 0;
}

size_t kernel_net_sockaddr_to_linux(const KernelNetSockaddr *endpoint, int family, void *out) {
    uint8_t *bytes = out;
    uint16_t kind = (uint16_t)family;
    if (family == LINUX_AF_INET) {
        if (!kernel_net_is_ipv4(&endpoint->address)) return 0;
        memset(bytes, 0, 16);
        memcpy(bytes + 4, endpoint->address.bytes + 12, 4);
    } else {
        memset(bytes, 0, 28);
        memcpy(bytes + 8, endpoint->address.bytes, 16);
    }
    memcpy(bytes, &kind, 2);
    bytes[2] = (uint8_t)(endpoint->port >> 8);
    bytes[3] = (uint8_t)endpoint->port;
    return family == LINUX_AF_INET ? 16 : 28;
}

static int interface_has(const KernelNetInterface *device, const KernelNetAddress *address) {
    KernelNetAddress v4 = kernel_net_ipv4(device->ipv4);
    return kernel_net_address_equal(address, &v4) ||
           (device->ipv6_prefix && !memcmp(address->bytes, device->ipv6, 16));
}

KernelNetClass kernel_net_classify(const KernelNetAddress *address) {
    static const KernelNetAddress any6, loopback6 = {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
    static const uint8_t zero4[4];
    KernelNetAddress any4 = kernel_net_ipv4(zero4);
    if (kernel_net_address_equal(address, &any6) || kernel_net_address_equal(address, &any4)) return KERNEL_NET_ANY;
    if (kernel_net_address_equal(address, &loopback6) || (kernel_net_is_ipv4(address) && address->bytes[12] == 127))
        return KERNEL_NET_LOOPBACK;
    for (size_t i = 0; i < kernel_net_identity.interface_count; ++i)
        if (!(interfaces[i].flags & IFF_LOOPBACK) && interface_has(&interfaces[i], address)) return KERNEL_NET_GUEST;
    KernelNetAddress gateway = kernel_net_gateway_address();
    return kernel_net_address_equal(address, &gateway) ? KERNEL_NET_HOST : KERNEL_NET_OUTSIDE;
}

const KernelNetInterface *kernel_net_interface(const char *name, int32_t index) {
    for (size_t i = 0; i < kernel_net_identity.interface_count; ++i)
        if (name ? !strcmp(interfaces[i].name, name) : interfaces[i].index == index) return &interfaces[i];
    return NULL;
}

KernelNetAddress kernel_net_guest_address(void) { return kernel_net_ipv4(kernel_net_identity.uplink->ipv4); }

KernelNetAddress kernel_net_gateway_address(void) { return kernel_net_ipv4(kernel_net_identity.gateway); }

// ---- Files ------------------------------------------------------------------------------------

typedef struct {
    char *data;
    size_t length, cap;
    int failed;
} Text;

__attribute__((format(printf, 2, 3))) static void add(Text *text, const char *format, ...) {
    while (!text->failed) {
        va_list args;
        va_start(args, format);
        int needed = text->data ? vsnprintf(text->data + text->length, text->cap - text->length, format, args) : -2;
        va_end(args);
        if (needed == -1) text->failed = 1;
        else if (needed >= 0 && (size_t)needed < text->cap - text->length) {
            text->length += (size_t)needed;
            return;
        } else {
            size_t cap = text->cap * 2 + 256 + (needed > 0 ? (size_t)needed : 0);
            char *grown = realloc(text->data, cap);
            if (!grown) text->failed = 1;
            else text->data = grown, text->cap = cap;
        }
    }
}

static char *finish(Text *text, size_t *length) {
    add(text, "%s", ""); // an empty file is an allocation too
    if (text->failed) {
        free(text->data);
        return NULL;
    }
    *length = text->length;
    return text->data;
}

static void add_ipv4(Text *text, const uint8_t ip[4]) { add(text, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]); }

// An IPv4 address as /proc/net/route writes it: the 32-bit value in host order, which Linux's
// little-endian machines print with the first byte last.
static uint32_t route_word(const uint8_t ip[4]) {
    return (uint32_t)ip[0] | (uint32_t)ip[1] << 8 | (uint32_t)ip[2] << 16 | (uint32_t)ip[3] << 24;
}

static void netmask(uint8_t prefix, uint8_t out[4]) {
    for (int i = 0; i < 4; ++i) {
        int bits = prefix > 8 * i ? (int)prefix - 8 * i : 0;
        out[i] = bits >= 8 ? 0xff : (uint8_t)(0xff00 >> bits);
    }
}

char *kernel_net_render_dev(const KernelNetTraffic *totals, size_t *length) {
    Text text = {0};
    _Static_assert(sizeof(interfaces) / sizeof(interfaces[0]) == KNET_INTERFACES, "interface accounting");
    add(&text, "Inter-|   Receive                                                |  Transmit\n"
               " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo "
               "colls carrier compressed\n");
    for (unsigned i = 0; i < KNET_INTERFACES; ++i) {
        KernelNetCount rx = kernel_net_total(&totals[i], KNET_RX), tx = kernel_net_total(&totals[i], KNET_TX);
        add(&text, "%6s: %7llu %7llu    0    0    0     0          0         0 %8llu %7llu    0    0    0     0       0          0\n",
            interfaces[i].name, (unsigned long long)rx.bytes, (unsigned long long)rx.units,
            (unsigned long long)tx.bytes, (unsigned long long)tx.units);
    }
    return finish(&text, length);
}

char *kernel_net_render(KernelNetFile file, size_t *length) {
    return kernel_net_render_instance(NULL, file, length);
}

char *kernel_net_render_instance(const struct Instance *instance, KernelNetFile file, size_t *length) {
    const KernelNetIdentity *identity = &kernel_net_identity;
    Text text = {0};
    switch (file) {
    case KERNEL_NET_ETC_HOSTNAME:
    case KERNEL_NET_PROC_HOSTNAME:
        add(&text, "%s\n", identity->hostname);
        break;
    case KERNEL_NET_PROC_DOMAINNAME:
        add(&text, "%s\n", identity->domainname);
        break;
    case KERNEL_NET_ETC_HOSTS:
        add(&text, "127.0.0.1\tlocalhost\n::1\tlocalhost ip6-localhost ip6-loopback\n");
        add_ipv4(&text, identity->uplink->ipv4);
        add(&text, "\t%s\n", identity->hostname);
        break;
    case KERNEL_NET_ETC_RESOLV_CONF:
        for (size_t i = 0; i < identity->nameserver_count; ++i) add(&text, "nameserver %s\n", identity->nameservers[i]);
        break;
    case KERNEL_NET_PROC_DEV:
        return kernel_net_render_dev((KernelNetTraffic[KNET_INTERFACES]){0}, length);
    case KERNEL_NET_PROC_ROUTE: {
        add(&text, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
        KernelRoute *routes = malloc(KRT_MAX_ROUTES * sizeof(*routes));
        if (!routes) { free(text.data); return NULL; }
        unsigned count = kernel_route_main(instance, routes);
        for (unsigned i = 0; i < count; i++) {
            const KernelRoute *r = routes + i;
            const KernelNetInterface *dev = kernel_net_interface(NULL, r->oif);
            uint8_t mask[4];
            netmask(r->prefix, mask);
            uint32_t gw = route_word(r->gateway);
            unsigned flags = 1 | (gw ? 2 : 0) | (r->prefix == 32 ? 4 : 0) | (r->type == KRT_UNREACHABLE ? 512 : 0);
            add(&text, "%s\t%08X\t%08X\t%04X\t0\t0\t%u\t%08X\t0\t0\t0\n", dev ? dev->name : "*",
                route_word(r->dst), gw, flags, r->metric, route_word(mask));
        }
        free(routes);
        break;
    }
    case KERNEL_NET_PROC_IF_INET6:
        for (size_t i = 0; i < identity->interface_count; ++i) {
            const KernelNetInterface *device = &identity->interfaces[i];
            if (!device->ipv6_prefix) continue;
            for (int b = 0; b < 16; ++b) add(&text, "%02x", device->ipv6[b]);
            // Scope as IPV6_ADDR_* (0x10 host, 0x20 link, 0 global); flags IFA_F_PERMANENT.
            unsigned scope = device->ipv6_scope == 254 ? 0x10 : device->ipv6_scope == 253 ? 0x20 : 0;
            add(&text, " %02x %02x %02x %02x %8s\n", (unsigned)device->index, device->ipv6_prefix, scope, 0x80u,
                device->name);
        }
        break;
    default:
        return NULL;
    }
    return finish(&text, length);
}

const char *const kernel_net_sys_attributes[] = {"address", "addr_len", "broadcast", "carrier", "flags", "ifindex",
                                                  "mtu", "operstate", "type", NULL};

const uint8_t *kernel_net_link_address(const KernelNetInterface *device, int hidden) {
    static const uint8_t unspecified[6] = {0x02};
    return hidden && device->type == 1 ? unspecified : device->mac; // Ethernet addresses use XNU's unspecified value.
}

char *kernel_net_render_sys(const char *name, const char *attribute, size_t *length, int hide_link_address) {
    *length = 0;
    const KernelNetInterface *device = kernel_net_interface(name, 0);
    if (!device) return NULL;
    int loopback = (device->flags & IFF_LOOPBACK) != 0;
    const uint8_t *mac = kernel_net_link_address(device, hide_link_address);
    static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    Text text = {0};
    if (!strcmp(attribute, "address") || !strcmp(attribute, "broadcast")) {
        if (!strcmp(attribute, "broadcast") && !loopback) mac = broadcast;
        add(&text, "%02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else if (!strcmp(attribute, "addr_len")) add(&text, "6\n");
    else if (!strcmp(attribute, "carrier")) add(&text, "1\n");
    // The flags the interface was set up with: without the operational RUNNING and LOWER_UP.
    else if (!strcmp(attribute, "flags")) add(&text, "0x%x\n", device->flags & ~(unsigned)(IFF_RUNNING | IFF_LOWER_UP));
    else if (!strcmp(attribute, "ifindex")) add(&text, "%d\n", device->index);
    else if (!strcmp(attribute, "mtu")) add(&text, "%u\n", device->mtu);
    else if (!strcmp(attribute, "operstate")) add(&text, "%s\n", loopback ? "unknown" : "up");
    else if (!strcmp(attribute, "type")) add(&text, "%u\n", device->type);
    else return NULL;
    char *data = finish(&text, length);
    if (!data) *length = 1;
    return data;
}

// ---- Interface ioctls ---------------------------------------------------------------------------

enum {
    SIOCGIFNAME = 0x8910,
    SIOCGIFCONF = 0x8912,
    SIOCGIFFLAGS = 0x8913,
    SIOCSIFFLAGS = 0x8914,
    SIOCGIFADDR = 0x8915,
    SIOCSIFADDR = 0x8916,
    SIOCGIFDSTADDR = 0x8917,
    SIOCGIFBRDADDR = 0x8919,
    SIOCGIFNETMASK = 0x891b,
    SIOCSIFNETMASK = 0x891c,
    SIOCGIFMETRIC = 0x891d,
    SIOCGIFMTU = 0x8921,
    SIOCSIFMTU = 0x8922,
    SIOCGIFHWADDR = 0x8927,
    SIOCGIFINDEX = 0x8933,
    SIOCGIFTXQLEN = 0x8942,
    SIOCGIFMAP = 0x8970,
    IFREQ_SIZE = 40, // char ifr_name[16], then a 24-byte union, on both 64-bit guests
    IFCONF_SIZE = 16, // int ifc_len, padding, then the buffer pointer
};

int kernel_net_ioctl_request(uint32_t request) {
    switch (request) {
    case SIOCSIFADDR: case SIOCSIFNETMASK: case SIOCSIFMTU:
    case SIOCGIFNAME: case SIOCGIFCONF: case SIOCGIFFLAGS: case SIOCSIFFLAGS: case SIOCGIFADDR:
    case SIOCGIFDSTADDR: case SIOCGIFBRDADDR: case SIOCGIFNETMASK: case SIOCGIFMETRIC: case SIOCGIFMTU:
    case SIOCGIFHWADDR: case SIOCGIFINDEX: case SIOCGIFTXQLEN: case SIOCGIFMAP:
        return 1;
    default:
        return 0;
    }
}

static void put_ipv4(uint8_t *field, const uint8_t ip[4]) {
    memset(field, 0, 16);
    field[0] = LINUX_AF_INET;
    memcpy(field + 4, ip, 4);
}

static int accessible(const GuestMemory *memory, uint64_t address, size_t size, unsigned access) {
    return guest_memory_prefix(memory, (GuestAddress){address}, size, access) == size;
}

static int64_t interface_list(const GuestMemory *memory, uint64_t argument, int uplink) {
    if (!accessible(memory, argument, IFCONF_SIZE, GUEST_READ | GUEST_WRITE)) return -LINUX_EFAULT;
    int32_t capacity;
    uint64_t buffer;
    guest_memory_read(memory, argument, &capacity, 4);
    guest_memory_read(memory, argument + 8, &buffer, 8);
    // The interfaces with an IPv4 address, one struct ifreq each; without a buffer, the size.
    int32_t used = 0;
    for (size_t i = 0; i < kernel_net_identity.interface_count; ++i) {
        if (!uplink && &interfaces[i] == kernel_net_identity.uplink) continue;
        if (buffer && used + IFREQ_SIZE > capacity) break;
        if (buffer) {
            uint8_t request[IFREQ_SIZE] = {0};
            snprintf((char *)request, 16, "%s", interfaces[i].name);
            put_ipv4(request + 16, interfaces[i].ipv4);
            if (!accessible(memory, buffer + (uint64_t)used, IFREQ_SIZE, GUEST_WRITE)) return -LINUX_EFAULT;
            guest_memory_write(memory, buffer + (uint64_t)used, request, IFREQ_SIZE);
        }
        used += IFREQ_SIZE;
    }
    guest_memory_write(memory, argument, &used, 4);
    return 0;
}

// A request about one interface, on its struct ifreq.
static int64_t interface_request(struct Instance *instance, uint32_t request, uint8_t *ifreq, int hide_link_address) {
    uint8_t *field = ifreq + 16;
    const KernelNetInterface *device;
    if (request == SIOCGIFNAME) {
        int32_t index;
        memcpy(&index, field, 4);
        if (!(device = kernel_net_interface(NULL, index))) return -LINUX_ENODEV;
        memset(ifreq, 0, 16);
        snprintf((char *)ifreq, 16, "%s", device->name);
        return 0;
    }
    char name[17] = {0};
    memcpy(name, ifreq, 16);
    if (!(device = kernel_net_interface(name, 0))) return -LINUX_ENODEV;
    if (device == kernel_net_identity.uplink && !kernel_net_uplink_assigned(instance)) {
        switch (request) {
        case SIOCGIFADDR: case SIOCGIFNETMASK: case SIOCGIFBRDADDR: case SIOCGIFDSTADDR: case SIOCSIFNETMASK:
            return -LINUX_EADDRNOTAVAIL;
        }
    }
    int32_t value;
    switch (request) {
    case SIOCGIFFLAGS: {
        uint16_t flags = (uint16_t)device->flags; // short ifr_flags: LOWER_UP does not fit
        memcpy(field, &flags, 2);
        return 0;
    }
    // The identity is fixed. A privileged client can reapply the configured values,
    // but cannot change an address or bring down a link still used by the transport.
    case SIOCSIFFLAGS: {
        uint16_t flags;
        memcpy(&flags, field, sizeof(flags));
        // Ignore read-only driver flags such as IFF_RUNNING and IFF_BROADCAST.
        unsigned writable = IFF_UP | 0x4 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | IFF_MULTICAST | 0x2000 | 0x4000;
        return ((device->flags ^ flags) & writable) ? -LINUX_EOPNOTSUPP : 0;
    }
    case SIOCSIFADDR: case SIOCSIFNETMASK: {
        if (field[0] != LINUX_AF_INET || field[1]) return -LINUX_EINVAL;
        if (device == kernel_net_identity.uplink && request == SIOCSIFADDR) {
            if (!memcmp(field + 4, (uint8_t[4]){0}, 4)) return kernel_net_uplink_set(instance, 0);
            if (!memcmp(field + 4, device->ipv4, 4)) return kernel_net_uplink_set(instance, 1);
            return -LINUX_EOPNOTSUPP;
        }
        uint8_t mask[4];
        netmask(device->ipv4_prefix, mask);
        const uint8_t *expected = request == SIOCSIFADDR ? device->ipv4 : mask;
        return memcmp(field + 4, expected, 4) ? -LINUX_EOPNOTSUPP : 0;
    }
    case SIOCSIFMTU:
        memcpy(&value, field, 4);
        return value == (int32_t)device->mtu ? 0 : -LINUX_EOPNOTSUPP;
    case SIOCGIFADDR: put_ipv4(field, device->ipv4); return 0;
    case SIOCGIFDSTADDR: put_ipv4(field, device->ipv4); return 0;
    case SIOCGIFNETMASK: {
        uint8_t mask[4];
        netmask(device->ipv4_prefix, mask);
        put_ipv4(field, mask);
        return 0;
    }
    case SIOCGIFBRDADDR: {
        uint8_t mask[4], broadcast[4];
        netmask(device->ipv4_prefix, mask);
        for (int i = 0; i < 4; ++i) broadcast[i] = (uint8_t)(device->ipv4[i] | ~mask[i]);
        put_ipv4(field, (device->flags & IFF_BROADCAST) ? broadcast : (const uint8_t[4]){0});
        return 0;
    }
    case SIOCGIFHWADDR:
        memset(field, 0, 16);
        memcpy(field, &device->type, 2);
        memcpy(field + 2, kernel_net_link_address(device, hide_link_address), 6);
        return 0;
    case SIOCGIFMAP: memset(field, 0, 24); return 0;
    case SIOCGIFMETRIC: value = 0; break;
    case SIOCGIFMTU: value = (int32_t)device->mtu; break;
    case SIOCGIFINDEX: value = device->index; break;
    case SIOCGIFTXQLEN: value = 1000; break;
    default: return -LINUX_ENOTTY;
    }
    memcpy(field, &value, 4);
    return 0;
}

int64_t kernel_net_ioctl(struct Instance *instance, const GuestMemory *memory, uint32_t request, uint64_t argument,
                         unsigned access) {
    if (request == SIOCGIFCONF) return interface_list(memory, argument, kernel_net_uplink_assigned(instance));
    int setting = request == SIOCSIFFLAGS || request == SIOCSIFADDR || request == SIOCSIFNETMASK || request == SIOCSIFMTU;
    if (!accessible(memory, argument, IFREQ_SIZE, setting ? GUEST_READ : GUEST_READ | GUEST_WRITE)) return -LINUX_EFAULT;
    if (setting && !(access & KERNEL_NET_ADMIN)) return -LINUX_EPERM;
    uint8_t ifreq[IFREQ_SIZE];
    guest_memory_read(memory, argument, ifreq, sizeof ifreq);
    int64_t result = interface_request(instance, request, ifreq, access & KERNEL_NET_HIDE_LINK);
    if (!setting && !result) guest_memory_write(memory, argument, ifreq, sizeof ifreq);
    return result;
}
