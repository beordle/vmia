// The instance's table of names and the addresses it gave them (dns_map.h).

#include "dns_map.h"
#include "../linux_errno.h"

#include <ctype.h>
#include <string.h>

void kernel_dns_map_init(KernelDnsMap *map) {
    map->next = 1;
}

// Host bits of the pool, at most 31: indices are 32-bit.
static unsigned host_bits(const KernelDnsPool *pool) {
    unsigned bits = (pool->ipv6 ? 128u : 32u) - pool->prefix;
    return bits > 31 ? 31 : bits;
}

// The highest index of the pool: its first address and its last are not given out.
static uint32_t pool_capacity(const KernelDnsPool *pool) {
    return pool->configured ? (uint32_t)((1u << host_bits(pool)) - 2) : 0;
}

static uint32_t low_word(const KernelNetAddress *address) {
    const uint8_t *b = address->bytes + 12;
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

KernelNetAddress kernel_dns_pool_address(const KernelDnsPool *pool, uint32_t index) {
    KernelNetAddress address = pool->base;
    uint32_t word = low_word(&address) + index;
    for (int i = 0; i < 4; ++i) address.bytes[15 - i] = (uint8_t)(word >> (8 * i));
    return address;
}

int kernel_dns_pool_index(const KernelDnsPool *pool, const KernelNetAddress *address, uint32_t *index) {
    if (!pool->configured || kernel_net_is_ipv4(address) == pool->ipv6) return -1;
    unsigned prefix = pool->prefix + (pool->ipv6 ? 0u : 96u);
    for (unsigned bit = 0; bit < prefix; ++bit)
        if ((address->bytes[bit / 8] ^ pool->base.bytes[bit / 8]) & (0x80u >> (bit % 8))) return -1;
    uint32_t candidate = low_word(address) - low_word(&pool->base);
    KernelNetAddress again = kernel_dns_pool_address(pool, candidate);
    *index = candidate && candidate <= pool_capacity(pool) && kernel_net_address_equal(&again, address) ? candidate : 0;
    return 0;
}

static int same_pool(const KernelDnsPool *a, const KernelDnsPool *b) {
    return a->configured == b->configured &&
           (!a->configured || (a->prefix == b->prefix && a->ipv6 == b->ipv6 && kernel_net_address_equal(&a->base, &b->base)));
}

// The indices every pool has.
static uint32_t capacity(const KernelDnsMap *map) {
    uint32_t count = pool_capacity(&map->pools[0]);
    if (map->pools[1].configured && pool_capacity(&map->pools[1]) < count) count = pool_capacity(&map->pools[1]);
    return count;
}

static void fill(const KernelDnsMap *map, const KernelDnsMapSlot *slot, KernelDnsMapping *mapping) {
    mapping->index = slot->index;
    memcpy(mapping->name, slot->name, sizeof(slot->name));
    mapping->address = kernel_dns_pool_address(&map->pools[0], slot->index);
    mapping->address6 = map->pools[1].configured ? kernel_dns_pool_address(&map->pools[1], slot->index)
                                                 : (KernelNetAddress){{0}};
}

_Static_assert((KERNEL_DNS_MAP_BUCKETS & (KERNEL_DNS_MAP_BUCKETS - 1)) == 0,
               "KERNEL_DNS_MAP_BUCKETS must be a power of two");
_Static_assert(KERNEL_DNS_MAP_SLOTS < 65535, "1-based uint16_t slot indices");

static uint32_t hash_name(const char *name) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
        h = (h ^ *p) * 16777619u;
    return h & (KERNEL_DNS_MAP_BUCKETS - 1u);
}

static uint32_t hash_index(uint32_t index) {
    return (index * 2654435761u) & (KERNEL_DNS_MAP_BUCKETS - 1u);
}

static uint16_t by_name(const KernelDnsMap *map, const char *name) {
    for (uint16_t id = map->name_buckets[hash_name(name)]; id; id = map->slots[id - 1u].name_next)
        if (!strcmp(map->slots[id - 1u].name, name)) return id;
    return 0;
}

static uint16_t by_index(const KernelDnsMap *map, uint32_t index) {
    if (!index) return 0;
    for (uint16_t id = map->idx_buckets[hash_index(index)]; id; id = map->slots[id - 1u].idx_next)
        if (map->slots[id - 1u].index == index) return id;
    return 0;
}

static void name_link(KernelDnsMap *map, uint16_t id) {
    uint32_t b = hash_name(map->slots[id - 1u].name);
    map->slots[id - 1u].name_next = map->name_buckets[b];
    map->name_buckets[b] = id;
}

static void name_unlink(KernelDnsMap *map, uint16_t id) {
    uint32_t b = hash_name(map->slots[id - 1u].name);
    uint16_t *link = &map->name_buckets[b];
    while (*link) {
        if (*link == id) {
            *link = map->slots[id - 1u].name_next;
            map->slots[id - 1u].name_next = 0;
            return;
        }
        link = &map->slots[*link - 1u].name_next;
    }
}

static void idx_link(KernelDnsMap *map, uint16_t id) {
    uint32_t b = hash_index(map->slots[id - 1u].index);
    map->slots[id - 1u].idx_next = map->idx_buckets[b];
    map->idx_buckets[b] = id;
}

static void lru_touch(KernelDnsMap *map, uint16_t id) {
    if (map->lru_tail == id) return;
    KernelDnsMapSlot *slot = &map->slots[id - 1u];
    uint16_t prev = slot->lru_prev, next = slot->lru_next;
    if (prev || next || map->lru_head == id) {
        if (prev) map->slots[prev - 1u].lru_next = next;
        else map->lru_head = next;
        if (next) map->slots[next - 1u].lru_prev = prev;
        else map->lru_tail = prev;
    }
    slot->lru_prev = map->lru_tail;
    slot->lru_next = 0;
    if (map->lru_tail) map->slots[map->lru_tail - 1u].lru_next = id;
    else map->lru_head = id;
    map->lru_tail = id;
}

static int64_t allocate(KernelDnsMap *map, KernelDnsMapping *mapping) {
    if (!map->pools[0].configured) return -LINUX_ENOENT;
    char name[KERNEL_DNS_TEXT_MAX + 1];
    size_t length = strnlen(mapping->name, KERNEL_DNS_TEXT_MAX);
    for (size_t i = 0; i < length; ++i) name[i] = (char)tolower((unsigned char)mapping->name[i]);
    name[length] = 0;
    uint16_t id = by_name(map, name);
    if (!id) {
        uint32_t limit = capacity(map);
        if (!limit) return -LINUX_ENOSPC;
        if (map->held < limit && map->held < KERNEL_DNS_MAP_SLOTS) {
            id = (uint16_t)(++map->held);
            KernelDnsMapSlot *slot = &map->slots[id - 1u];
            // The next index no name holds: there is one, as fewer names are held than the pools have.
            uint32_t index = map->next;
            for (;; ++index) {
                if (index < 1 || index > limit) index = 1;
                if (!by_index(map, index)) break;
            }
            slot->index = index;
            map->next = index + 1;
            idx_link(map, id);
            memcpy(slot->name, name, length + 1);
            name_link(map, id);
        } else {
            id = map->lru_head;
            if (!id) return -LINUX_ENOSPC;
            name_unlink(map, id);
            memcpy(map->slots[id - 1u].name, name, length + 1);
            name_link(map, id);
        }
    }
    lru_touch(map, id);
    fill(map, &map->slots[id - 1u], mapping);
    return 0;
}

int64_t kernel_dns_map_apply(KernelDnsMap *map, KernelDnsMapOperation operation, KernelDnsMapping *mapping) {
    switch (operation) {
    case KERNEL_DNS_MAP_CONFIGURE:
        if (!map->pools[0].configured) {
            if (!mapping->pools[0].configured) return -LINUX_EINVAL;
            memcpy(map->pools, mapping->pools, sizeof(map->pools));
            return 0;
        }
        return same_pool(&map->pools[0], &mapping->pools[0]) && same_pool(&map->pools[1], &mapping->pools[1])
                   ? 0 : -LINUX_EINVAL;
    case KERNEL_DNS_MAP_POOLS:
        if (!map->pools[0].configured) return -LINUX_ENOENT;
        memcpy(mapping->pools, map->pools, sizeof(map->pools));
        return 0;
    case KERNEL_DNS_MAP_ALLOCATE: return allocate(map, mapping);
    case KERNEL_DNS_MAP_FIND: {
        uint32_t index = 0;
        int found = 0;
        for (int i = 0; i < 2 && !found; ++i) found = !kernel_dns_pool_index(&map->pools[i], &mapping->address, &index);
        if (!found) return -LINUX_EADDRNOTAVAIL;
        uint16_t id = by_index(map, index);
        if (!id) return -LINUX_ENOENT;
        lru_touch(map, id);
        fill(map, &map->slots[id - 1u], mapping);
        return 0;
    }
    case KERNEL_DNS_MAP_NEXT:
        for (uint32_t i = mapping->cursor; i < map->held; ++i) {
            if (!map->slots[i].index) continue;
            fill(map, &map->slots[i], mapping);
            mapping->cursor = i + 1;
            return 0;
        }
        return -LINUX_ENOENT;
    case KERNEL_DNS_MAP_INSERT: {
        if (!mapping->index || mapping->index > capacity(map) || !mapping->name[0] ||
            strnlen(mapping->name, sizeof(mapping->name)) > KERNEL_DNS_TEXT_MAX)
            return -LINUX_EINVAL;
        if (by_index(map, mapping->index) || by_name(map, mapping->name)) return -LINUX_EEXIST;
        if (map->held >= KERNEL_DNS_MAP_SLOTS) return -LINUX_ENOSPC;
        uint16_t id = (uint16_t)(++map->held);
        KernelDnsMapSlot *slot = &map->slots[id - 1u];
        slot->index = mapping->index;
        memcpy(slot->name, mapping->name, sizeof(slot->name));
        idx_link(map, id);
        name_link(map, id);
        lru_touch(map, id);
        return 0;
    }
    }
    return -LINUX_EINVAL;
}

static int64_t private_apply(const KernelDnsMapAccess *access, KernelDnsMapOperation operation,
                             KernelDnsMapping *mapping) {
    KernelDnsPrivateMap *map = (KernelDnsPrivateMap *)access;
    return kernel_dns_map_apply(&map->map, operation, mapping);
}

const KernelDnsMapAccess *kernel_dns_map_private(KernelDnsPrivateMap *map) {
    map->access.apply = private_apply;
    memset(&map->map, 0, sizeof(map->map));
    kernel_dns_map_init(&map->map);
    return &map->access;
}
