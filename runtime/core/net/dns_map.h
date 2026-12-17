#ifndef ELF_RUNTIME_CORE_NET_DNS_MAP_H
#define ELF_RUNTIME_CORE_NET_DNS_MAP_H

// The instance's table of names and the addresses it gave them (refactor/10-network.md, "DNS
// strategies", fake-ip): the fake-ip strategy (core/net/dns.h) answers a name with an address of
// a reserved pool and records the pair here, and the egress handler maps a connection to such an
// address back to the name, which the proxy then resolves. Both directions are one table, so the
// answer a process got and the connection it makes later agree, in whatever process of the
// instance each happens.
//
// A name has one index; its IPv4 address is the IPv4 pool's base plus the index, and its IPv6
// address, when there is an IPv6 pool, that pool's base plus the same index. The table holds
// KERNEL_DNS_MAP_SLOTS names: when it is full, the name used longest ago gives its slot up.
//
// The table is plain memory without pointers, like the loopback table (core/net/loopback.h): an
// instance whose processes are host processes keeps it beside its process table, in the memory
// they all share (core/instance/instance.h, KernelInstanceShared). Its operations are not locked here; the
// instance serializes them (KernelDnsMapAccess).
//
// Pure: no host calls.

#include "dns_wire.h"

#include <stddef.h>
#include <stdint.h>

#include "core/instance/instance_limits.h"

#ifndef HOST_DNS_MAP_SLOTS
#define HOST_DNS_MAP_SLOTS 4096
#endif

enum {
    KERNEL_DNS_MAP_SLOTS = HOST_DNS_MAP_SLOTS,
    KERNEL_DNS_MAP_BUCKETS = HOST_DNS_MAP_SLOTS,
};

// An address pool: base/prefix, the base's host bits zero. bits == 0: none.
typedef struct {
    KernelNetAddress base;
    uint8_t prefix; // of the address's own family: 0..32 for IPv4, 0..128 for IPv6
    uint8_t ipv6;
    uint8_t configured;
    uint8_t reserved;
} KernelDnsPool;

typedef struct {
    uint32_t index;     // 0: a free slot
    uint16_t name_next; // 1-based next slot in name_buckets chain
    uint16_t idx_next;  // 1-based next slot in idx_buckets chain
    uint16_t lru_prev;  // 1-based older slot in LRU list
    uint16_t lru_next;  // 1-based newer slot in LRU list
    char name[KERNEL_DNS_TEXT_MAX + 1]; // lower case
    uint8_t reserved[2];
} KernelDnsMapSlot;

typedef struct {
    uint32_t next; // the index a new name tries first
    uint32_t held; // count of live slots (also high-water mark: slots[0..held-1] are live)
    uint16_t lru_head; // 1-based oldest live slot
    uint16_t lru_tail; // 1-based newest live slot
    KernelDnsPool pools[2]; // [0] IPv4, [1] IPv6
    uint16_t name_buckets[KERNEL_DNS_MAP_BUCKETS]; // 1-based slot index
    uint16_t idx_buckets[KERNEL_DNS_MAP_BUCKETS];  // 1-based slot index
    KernelDnsMapSlot slots[KERNEL_DNS_MAP_SLOTS];
} KernelDnsMap;

// What an operation takes and gives.
typedef struct {
    KernelDnsPool pools[2];   // CONFIGURE
    uint32_t cursor;          // NEXT: 0 to start
    uint32_t index;
    KernelNetAddress address;  // the IPv4 one (or FIND's: either)
    KernelNetAddress address6; // zero without an IPv6 pool
    char name[KERNEL_DNS_TEXT_MAX + 1];
} KernelDnsMapping;

typedef enum {
    // pools: the table's pools, set when it has none, otherwise checked. 0, or -EINVAL when the
    // table has others (another setting made it).
    KERNEL_DNS_MAP_CONFIGURE,
    // pools: the table's. 0, or -ENOENT when it has none (no setting made it).
    KERNEL_DNS_MAP_POOLS,
    // name: its index and addresses, given now if it has none. 0, or -ENOENT without pools.
    KERNEL_DNS_MAP_ALLOCATE,
    // address (IPv4 or IPv6): the name and index it stands for. 0; -ENOENT for an address of a pool
    // that no name has (one given out once, then taken back); -EADDRNOTAVAIL for one of no pool.
    KERNEL_DNS_MAP_FIND,
    // cursor: the next name after it (in slot order), with its index, addresses and an advanced
    // cursor. 0, or -ENOENT at the end.
    KERNEL_DNS_MAP_NEXT,
    // index and name, as NEXT gave them: puts the name back at the index (a snapshot's restore).
    // 0, -EINVAL for an index the pools do not have, -EEXIST for a name or index already there.
    KERNEL_DNS_MAP_INSERT,
} KernelDnsMapOperation;

// Makes zeroed memory an empty table: writes its counter only (core/instance/instance.h, "Zeroed is empty").
void kernel_dns_map_init(KernelDnsMap *map);
// One operation; the caller serializes them. 0 or a negative Linux errno.
int64_t kernel_dns_map_apply(KernelDnsMap *map, KernelDnsMapOperation operation, KernelDnsMapping *mapping);

// The instance's table as its holder offers it: one operation at a time under the instance's
// lock (core/instance/instance_local.c), or on a table of one process's own (kernel_dns_map_private).
typedef struct KernelDnsMapAccess KernelDnsMapAccess;
struct KernelDnsMapAccess {
    int64_t (*apply)(const KernelDnsMapAccess *access, KernelDnsMapOperation operation, KernelDnsMapping *mapping);
};

// A table that only this process uses: no lock.
typedef struct {
    KernelDnsMapAccess access;
    KernelDnsMap map;
} KernelDnsPrivateMap;
const KernelDnsMapAccess *kernel_dns_map_private(KernelDnsPrivateMap *map);

// The address of index `index` in `pool`, and whether `address` is in it (0 or -1); its index
// then, which may be one no name has.
KernelNetAddress kernel_dns_pool_address(const KernelDnsPool *pool, uint32_t index);
int kernel_dns_pool_index(const KernelDnsPool *pool, const KernelNetAddress *address, uint32_t *index);

#endif
