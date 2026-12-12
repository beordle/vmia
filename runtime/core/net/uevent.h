#ifndef VMIA_CORE_NET_UEVENT_H
#define VMIA_CORE_NET_UEVENT_H

#include "core/event/wake.h"
#include "core/net/routing.h"
#include "core/instance/slot_pool.h"
#include "core/instance/instance_limits.h"
#include "core/types.h"

#include <stdatomic.h>
#include <stdint.h>

// Instance-local datagrams published by the guest device manager. Live queued
// messages, like kernel hotplug notifications, are not checkpoint state.
#include "core/instance/instance_limits.h"

#ifndef HOST_UDEV_PACKETS
#define HOST_UDEV_PACKETS 16
#endif
#ifndef HOST_NETLINK_PACKETS
#define HOST_NETLINK_PACKETS 256
#endif
enum { KERNEL_UDEV_PACKETS = HOST_UDEV_PACKETS, KERNEL_UDEV_MESSAGE_MAX = 8192 };
typedef struct {
    uint32_t port, pid, destination, length;
    unsigned char bytes[KERNEL_UDEV_MESSAGE_MAX];
} KernelUdevPacket;

typedef struct {
    _Atomic uint32_t lock;
    KernelWakePoint changed;
    uint64_t head;
    uint32_t next_port;
    KernelUdevPacket packets[KERNEL_UDEV_PACKETS];
} KernelUevents;

// ---- Netlink sockets (core/net/netlink.c) --------------------------------------------------------
//
// Every netlink socket of the instance: what Linux keeps in the socket, which every holder of its
// open description shares (fork, SCM_RIGHTS, exec), by the index of its object
// (KERNEL_OBJECT_NETLINK, core/instance/object.h); and the ports, unique per protocol across the
// instance as Linux's port ids are. A socket's replies (to its route requests) are packets of a
// pool. Pointer-free; zeroed is empty.
enum { KERNEL_NETLINK_PACKETS = HOST_NETLINK_PACKETS, KERNEL_NETLINK_PACKET = 4096 };

enum { KERNEL_NFLOG_GROUPS_PER_SOCKET = 16 };
typedef struct {
    uint32_t number; // group + 1, zero when unbound
    uint32_t copy_range;
    uint8_t copy_mode;
} KernelNflogGroup;

typedef struct {
    KernelObjectId id;   // its object; {0, 0} for a free record
    uint32_t protocol;   // LINUX_NETLINK_ROUTE ...
    uint32_t port;       // its port id (nl_pid)
    uint32_t groups;     // the multicast groups it listens to
    uint32_t flags;      // its open file description's status flags
    uint32_t passcred;   // SO_PASSCRED
    uint32_t head, tail; // its replies (packet index + 1)
    uint32_t next_used;  // the next record in use (index + 1)
    uint32_t reserved;
    uint64_t udev_cursor, camera_cursor; // how far it read the instance's queues (KernelUevents, the camera's)
    KernelWakePoint readable;            // a reply arrived
    KernelNflogGroup nflog[KERNEL_NFLOG_GROUPS_PER_SOCKET];
} KernelNetlinkRecord;

typedef struct {
    uint32_t next; // in a list: the socket's replies, or the free ones (index + 1)
    uint32_t length, groups;
    unsigned char bytes[KERNEL_NETLINK_PACKET];
} KernelNetlinkPacket;

typedef struct {
    _Atomic uint32_t lock;
    uint32_t used;        // the records in use (index + 1)
    uint32_t free_packet; // index + 1
    uint32_t packets_used; // never used beyond
    uint32_t next_port;   // the last port autobind handed out
    uint32_t nflog_families;
    // Per-family eth0 neighbour parameters. No host ARP or ND table is exposed.
    struct { _Atomic int32_t retrans_ms, ucast_solicit; } uplink_neigh[2];
    _Atomic uint32_t uplink_disable_ipv6;
    _Atomic int32_t uplink_use_tempaddr;
    _Atomic uint32_t uplink_unassigned; // zero at instance creation: the configured IPv4 address is present
    KernelRouting routing;
    KERNEL_SLOT_POOL_STORAGE(record_pool, KERNEL_NETLINK_SOCKETS);
    KernelNetlinkRecord records[KERNEL_NETLINK_SOCKETS];
    KernelNetlinkPacket packets[KERNEL_NETLINK_PACKETS];
} KernelNetlinkShared;

#endif
