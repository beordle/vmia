#ifndef ELF_RUNTIME_CORE_NET_IDENTITY_H
#define ELF_RUNTIME_CORE_NET_IDENTITY_H

// The guest's network identity (refactor/10-network.md, "Guest network identity"): its host name,
// its interfaces and addresses, its default route and its name servers. The guest sees these and
// nothing of the host's: the same identity on every host and in every instance, so a program, or a
// snapshot of one, finds the network it was set up with wherever it runs.
//
// Everything that shows the guest an address of its own answers from here: netlink
// (core/net/netlink.c), the interface ioctls (kernel_net_ioctl), /proc/net, /sys/class/net, the
// identity files below /etc, uname's node name, and the names core/net/socket.c reports for sockets.
//
// It also says which addresses are the guest's own (kernel_net_classify): those are the instance's
// loopback network (core/net/loopback.h); every other address is outside, where egress goes.

#include "../guest.h"
#include "core/net/accounting.h"

#include <stddef.h>
#include <stdint.h>

// ---- Addresses ----------------------------------------------------------------------------------

// An IPv6 address, or an IPv4 one as ::ffff:a.b.c.d. The IPv4 wildcard is ::ffff:0.0.0.0, which
// covers IPv4 only; the IPv6 wildcard (all zero) covers both unless the socket is IPv6-only.
typedef struct {
    uint8_t bytes[16];
} KernelNetAddress;

// An internet socket address: what Linux's sockaddr_in and sockaddr_in6 carry, in one form, with
// the port in host byte order. (A destination that may also be a domain name, as egress takes it,
// is a KernelNetEndpoint, core/net/egress.h.)
typedef struct {
    KernelNetAddress address;
    uint16_t port;
} KernelNetSockaddr;

// A guest peer, or a datagram's source, as the guest sees it: reached through egress, it can
// differ from the native socket's peer.
typedef struct {
    KernelNetSockaddr address;
    uint32_t flow, scope;
    uint8_t family; // guest AF_INET or AF_INET6, 0 while disconnected
    uint8_t direct; // a datagram's native socket is connected to this peer
} KernelSocketPeer;

KernelNetAddress kernel_net_ipv4(const uint8_t ip[4]);
int kernel_net_is_ipv4(const KernelNetAddress *address);
int kernel_net_address_equal(const KernelNetAddress *a, const KernelNetAddress *b);
int kernel_net_sockaddr_equal(const KernelNetSockaddr *a, const KernelNetSockaddr *b);

// Linux's struct sockaddr_in and sockaddr_in6 in guest memory, as bytes (LINUX_AF_INET 2,
// LINUX_AF_INET6 10). The flow information and scope of an IPv6 address are not kept.
// From: 0, or -EAFNOSUPPORT for another family, -EINVAL when `size` is short.
int kernel_net_sockaddr_from_linux(const void *bytes, size_t size, KernelNetSockaddr *out, int *family);
// To: the sockaddr of `family` (an IPv4 endpoint in an IPv6 one is v4-mapped). Returns its size,
// or 0 when an IPv6 address cannot be an IPv4 sockaddr.
size_t kernel_net_sockaddr_to_linux(const KernelNetSockaddr *endpoint, int family, void *out);

// Where an address is, seen from the guest.
typedef enum {
    KERNEL_NET_ANY,      // 0.0.0.0 or ::
    KERNEL_NET_LOOPBACK, // 127.0.0.0/8 or ::1
    KERNEL_NET_GUEST,    // the address of one of the guest's own interfaces (eth0)
    KERNEL_NET_HOST,     // the gateway (10.0.2.2): the host itself, at its
                         // loopback
    KERNEL_NET_OUTSIDE,  // anything else: reached through egress (core/net/egress.h)
} KernelNetClass;

// The one place that says where a destination is: ANY, LOOPBACK and GUEST name the instance's own
// sockets (core/net/loopback.h); HOST is the host's loopback, reached directly; only OUTSIDE goes
// out through the host's network, where the instance's egress handler sees it (core/net/egress.h,
// kernel_net_is_local).
KernelNetClass kernel_net_classify(const KernelNetAddress *address);

// ---- The identity -------------------------------------------------------------------------------

typedef struct {
    const char *name;
    int32_t index;
    uint16_t type;       // ARPHRD_*: 772 loopback, 1 Ethernet
    uint32_t flags;      // IFF_*
    uint32_t mtu;
    uint8_t mac[6];
    uint8_t ipv4[4], ipv4_prefix;
    uint8_t ipv6[16], ipv6_prefix; // ipv6_prefix 0: no IPv6 address
    uint8_t ipv6_scope;  // RT_SCOPE_*: 254 host, 253 link, 0 universe
} KernelNetInterface;

typedef struct {
    const char *hostname;
    const char *domainname;
    const KernelNetInterface *interfaces;
    size_t interface_count;
    const KernelNetInterface *uplink; // the interface of the default route
    uint8_t gateway[4];
    const char *const *nameservers;
    size_t nameserver_count;
} KernelNetIdentity;

// lo (127.0.0.1/8, ::1) and eth0 (10.0.2.15/24, gateway 10.0.2.2, MAC 02:00:00:00:00:01).
extern const KernelNetIdentity kernel_net_identity;

// The interface named `name`, or the one with index `index` when name is NULL; NULL for none.
const KernelNetInterface *kernel_net_interface(const char *name, int32_t index);
// The guest's own address toward the outside (eth0's): what getsockname reports for a socket
// connected to the outside, whatever host address carries it.
KernelNetAddress kernel_net_guest_address(void);
KernelNetAddress kernel_net_gateway_address(void);

// ---- Files ------------------------------------------------------------------------------------

typedef enum {
    KERNEL_NET_ETC_HOSTNAME,    // /etc/hostname
    KERNEL_NET_ETC_HOSTS,       // /etc/hosts
    KERNEL_NET_ETC_RESOLV_CONF, // /etc/resolv.conf
    KERNEL_NET_PROC_DEV,        // /proc/net/dev
    KERNEL_NET_PROC_ROUTE,      // /proc/net/route
    KERNEL_NET_PROC_IF_INET6,   // /proc/net/if_inet6
    KERNEL_NET_PROC_HOSTNAME,   // /proc/sys/kernel/hostname
    KERNEL_NET_PROC_DOMAINNAME, // /proc/sys/kernel/domainname
} KernelNetFile;

// The contents of `file` (malloc'd), or NULL without memory.
struct Instance;
char *kernel_net_render_instance(const struct Instance *instance, KernelNetFile file, size_t *length);
char *kernel_net_render_dev(const KernelNetTraffic *totals, size_t *length);
char *kernel_net_render(KernelNetFile file, size_t *length);
// /sys/class/net/<interface>/<attribute> (address, mtu, ifindex, flags, type, operstate, carrier),
// or NULL with *length 0 when there is no such file; NULL with *length 1 without memory.
char *kernel_net_render_sys(const char *device, const char *attribute, size_t *length, int hide_link_address);
const uint8_t *kernel_net_link_address(const KernelNetInterface *device, int hidden);
// The names of the attribute files kernel_net_render_sys knows, NULL-terminated.
extern const char *const kernel_net_sys_attributes[];

// ---- Interface ioctls ---------------------------------------------------------------------------

enum { KERNEL_NET_HIDE_LINK = 1, KERNEL_NET_ADMIN = 2 };
// Whether `request` is an interface ioctl, which any socket answers.
int kernel_net_ioctl_request(uint32_t request);
// Answers it: the struct ifreq or ifconf at `argument` in `memory`. 0 or a negative Linux errno.
int64_t kernel_net_ioctl(struct Instance *instance, const GuestMemory *memory, uint32_t request, uint64_t argument,
                         unsigned access);

#endif
