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

static KernelDnsMapSlot *by_name(KernelDnsMap *map, const char *name) {
    for (size_t i = 0; i < KERNEL_DNS_MAP_SLOTS; ++i)
        if (map->slots[i].index && !strcmp(map->slots[i].name, name)) return &map->slots[i];
    return NULL;
}

static KernelDnsMapSlot *by_index(KernelDnsMap *map, uint32_t index) {
    for (size_t i = 0; index && i < KERNEL_DNS_MAP_SLOTS; ++i)
        if (map->slots[i].index == index) return &map->slots[i];
    return NULL;
}

static void touch(KernelDnsMap *map, KernelDnsMapSlot *slot) {
    slot->used = ++map->clock;
    if (!map->clock) { // the clock went round: start the ages over, keeping their order roughly
        for (size_t i = 0; i < KERNEL_DNS_MAP_SLOTS; ++i) map->slots[i].used >>= 16;
        map->clock = 1u << 16;
        slot->used = map->clock;
    }
}

// A slot for a new name: a free one, else the one used longest ago, which gives its index up.
static KernelDnsMapSlot *take_slot(KernelDnsMap *map, size_t held) {
    KernelDnsMapSlot *oldest = NULL;
    for (size_t i = 0; i < KERNEL_DNS_MAP_SLOTS; ++i) {
        KernelDnsMapSlot *slot = &map->slots[i];
        if (!slot->index && held < capacity(map)) return slot;
        if (slot->index && (!oldest || slot->used < oldest->used)) oldest = slot;
    }
    return oldest;
}

static int64_t allocate(KernelDnsMap *map, KernelDnsMapping *mapping) {
    if (!map->pools[0].configured) return -LINUX_ENOENT;
    char name[KERNEL_DNS_TEXT_MAX + 1];
    size_t length = strnlen(mapping->name, KERNEL_DNS_TEXT_MAX);
    for (size_t i = 0; i < length; ++i) name[i] = (char)tolower((unsigned char)mapping->name[i]);
    name[length] = 0;
    KernelDnsMapSlot *slot = by_name(map, name);
    if (!slot) {
        size_t held = 0;
        for (size_t i = 0; i < KERNEL_DNS_MAP_SLOTS; ++i) held += map->slots[i].index != 0;
        if (!(slot = take_slot(map, held))) return -LINUX_ENOSPC; // a pool with no address to give
        if (!slot->index) {
            // The next index no name holds: there is one, as fewer names are held than the pools have.
            uint32_t limit = capacity(map), index = map->next;
            for (;; ++index) {
                if (index < 1 || index > limit) index = 1;
                if (!by_index(map, index)) break;
            }
            slot->index = index;
            map->next = index + 1;
        }
        memcpy(slot->name, name, length + 1);
    }
    touch(map, slot);
    fill(map, slot, mapping);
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
        KernelDnsMapSlot *slot = by_index(map, index);
        if (!slot) return -LINUX_ENOENT;
        touch(map, slot);
        fill(map, slot, mapping);
        return 0;
    }
    case KERNEL_DNS_MAP_NEXT:
        for (uint32_t i = mapping->cursor; i < KERNEL_DNS_MAP_SLOTS; ++i) {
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
        for (size_t i = 0; i < KERNEL_DNS_MAP_SLOTS; ++i) {
            KernelDnsMapSlot *slot = &map->slots[i];
            if (slot->index) continue;
            slot->index = mapping->index;
            memcpy(slot->name, mapping->name, sizeof(slot->name));
            touch(map, slot);
            return 0;
        }
        return -LINUX_ENOSPC;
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
