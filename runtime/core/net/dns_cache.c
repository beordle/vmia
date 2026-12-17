// The instance's cache of DNS replies (dns_cache.h).

#include "dns_cache.h"

#include <assert.h>
#include <ctype.h>
#include <string.h>

enum {
    FLAG_QR = 0x8000,
    FLAG_TC = 0x0200,
    FLAG_RD = 0x0100,
    FLAG_CD = 0x0010,
    EDNS_DO = 0x8000, // in the OPT record's TTL field
    TYPE_SOA = 6,
};

static uint16_t get16(const uint8_t *at) { return (uint16_t)(at[0] << 8 | at[1]); }
static uint32_t get32(const uint8_t *at) { return (uint32_t)get16(at) << 16 | get16(at + 2); }

static void put16(uint8_t *at, uint16_t value) {
    at[0] = (uint8_t)(value >> 8);
    at[1] = (uint8_t)value;
}

static void put32(uint8_t *at, uint32_t value) {
    put16(at, (uint16_t)(value >> 16));
    put16(at + 2, (uint16_t)value);
}

// The question of message[0..size) and where it ends; -1 for a message without one standard question.
static int read_question(const uint8_t *message, size_t size, KernelDnsCacheKey *key, size_t *end) {
    if (size < KERNEL_DNS_HEADER || (get16(message + 2) >> 11 & 0xf) || get16(message + 4) != 1) return -1;
    size_t at = KERNEL_DNS_HEADER;
    if (kernel_dns_read_name(message, size, &at, key->name) || size - at < 4) return -1;
    for (char *c = key->name; *c; ++c) *c = (char)tolower((unsigned char)*c);
    key->type = get16(message + at);
    key->qclass = get16(message + at + 2);
    *end = at + 4;
    return 0;
}

static int set_server(const KernelNetEndpoint *server, KernelDnsCacheKey *key) {
    if (!server || (server->family != KERNEL_NET_INET && server->family != KERNEL_NET_INET6)) return -1;
    key->family = server->family;
    key->port = server->port;
    memcpy(key->address, server->address, sizeof(key->address));
    return 0;
}

int kernel_dns_cache_key(const uint8_t *message, size_t size, const KernelNetEndpoint *server, uint8_t path,
                         KernelDnsCacheKey *key) {
    memset(key, 0, sizeof(*key));
    size_t at;
    if (set_server(server, key) || read_question(message, size, key, &at)) return -1;
    uint16_t flags = get16(message + 2);
    if (flags & FLAG_QR) return -1;
    // No answer or authority records; in the additional section an OPT without options, or nothing.
    if (get16(message + 6) || get16(message + 8) || get16(message + 10) > 1) return -1;
    key->flags = (flags & FLAG_RD ? KERNEL_DNS_CACHE_RD : 0) | (flags & FLAG_CD ? KERNEL_DNS_CACHE_CD : 0);
    if (get16(message + 10)) {
        KernelDnsRecord record;
        if (kernel_dns_read_record(message, size, &at, &record) || record.type != KERNEL_DNS_OPT || record.name[0] ||
            record.length)
            return -1;
        key->flags |= KERNEL_DNS_CACHE_EDNS | (record.ttl & EDNS_DO ? KERNEL_DNS_CACHE_DO : 0);
    }
    key->path = path;
    return 0;
}

int kernel_dns_cache_reply_key(const uint8_t *message, size_t size, const KernelNetEndpoint *server,
                               KernelDnsCacheKey *key) {
    memset(key, 0, sizeof(*key));
    size_t at;
    if (set_server(server, key) || read_question(message, size, key, &at)) return -1;
    uint16_t flags = get16(message + 2);
    if (!(flags & FLAG_QR)) return -1;
    key->flags = (flags & FLAG_RD ? KERNEL_DNS_CACHE_RD : 0) | (flags & FLAG_CD ? KERNEL_DNS_CACHE_CD : 0);
    unsigned records = (unsigned)get16(message + 6) + get16(message + 8) + get16(message + 10);
    for (unsigned i = 0; i < records; ++i) {
        KernelDnsRecord record;
        if (kernel_dns_read_record(message, size, &at, &record)) return -1;
        if (record.type == KERNEL_DNS_OPT)
            key->flags |= KERNEL_DNS_CACHE_EDNS | (record.ttl & EDNS_DO ? KERNEL_DNS_CACHE_DO : 0);
    }
    return 0;
}

// ---- What a reply says ------------------------------------------------------------------------------

typedef struct {
    uint32_t ttl;
    uint8_t negative;
} Lifetime;

// Whether reply[0..size) is one to keep for `key` (its question, ignoring case), and for how long.
// 0 or -1.
static int examine(const uint8_t *reply, size_t size, const KernelDnsCacheKey *key, Lifetime *life) {
    KernelDnsCacheKey asked;
    size_t at;
    if (size > KERNEL_DNS_CACHE_REPLY_MAX || read_question(reply, size, &asked, &at)) return -1;
    uint16_t flags = get16(reply + 2);
    unsigned rcode = flags & 0xf;
    if (!(flags & FLAG_QR) || (flags & FLAG_TC) || (rcode != KERNEL_DNS_NOERROR && rcode != KERNEL_DNS_NXDOMAIN))
        return -1;
    if (strcmp(asked.name, key->name) || asked.type != key->type || asked.qclass != key->qclass) return -1;
    unsigned answers = get16(reply + 6), authority = get16(reply + 8), additional = get16(reply + 10);
    uint32_t least = UINT32_MAX, soa = UINT32_MAX;
    for (unsigned i = 0; i < answers + authority + additional; ++i) {
        KernelDnsRecord record;
        if (kernel_dns_read_record(reply, size, &at, &record)) return -1;
        if (i < answers && record.ttl < least) least = record.ttl;
        if (i >= answers && i < answers + authority && record.type == TYPE_SOA && record.length >= 22) {
            uint32_t minimum = get32(reply + record.data + record.length - 4);
            uint32_t ttl = record.ttl < minimum ? record.ttl : minimum;
            if (ttl < soa) soa = ttl;
        }
    }
    life->negative = rcode == KERNEL_DNS_NXDOMAIN || !answers;
    if (life->negative && soa == UINT32_MAX) return -1; // RFC 2308 section 5: no SOA, not cached
    uint32_t ttl = soa < least ? soa : least;
    uint32_t cap = life->negative ? KERNEL_DNS_CACHE_NEGATIVE_MAX : KERNEL_DNS_CACHE_TTL_MAX;
    life->ttl = ttl < cap ? ttl : cap;
    return life->ttl ? 0 : -1;
}

// ---- Entries ----------------------------------------------------------------------------------------

// Of everything but the path, which a reply that came over UDP does not say.
static uint32_t hash_of(const KernelDnsCacheKey *key) {
    uint32_t hash = 2166136261u;
    const uint8_t fixed[] = {(uint8_t)key->family, (uint8_t)(key->port >> 8), (uint8_t)key->port,
                             (uint8_t)(key->type >> 8), (uint8_t)key->type, (uint8_t)(key->qclass >> 8),
                             (uint8_t)key->qclass, key->flags};
    for (size_t i = 0; i < sizeof(fixed); ++i) hash = (hash ^ fixed[i]) * 16777619u;
    for (size_t i = 0; i < sizeof(key->address); ++i) hash = (hash ^ key->address[i]) * 16777619u;
    for (const char *c = key->name; *c; ++c) hash = (hash ^ (uint8_t)*c) * 16777619u;
    return hash;
}

static int same_key(const KernelDnsCacheKey *a, const KernelDnsCacheKey *b, int path) {
    return a->family == b->family && a->port == b->port && !memcmp(a->address, b->address, sizeof(a->address)) &&
           a->type == b->type && a->qclass == b->qclass && a->flags == b->flags && (!path || a->path == b->path) &&
           !strcmp(a->name, b->name);
}

static int expired(const KernelDnsCacheEntry *entry, int64_t now) {
    int64_t age = now - entry->stamp;
    if (entry->state == KERNEL_DNS_CACHE_PENDING) return age >= KERNEL_DNS_CACHE_PENDING_NS || age < 0;
    return entry->state == KERNEL_DNS_CACHE_READY && (age < 0 || age / 1000000000 >= (int64_t)entry->ttl);
}

_Static_assert((KERNEL_DNS_CACHE_BUCKETS & (KERNEL_DNS_CACHE_BUCKETS - 1)) == 0,
               "KERNEL_DNS_CACHE_BUCKETS must be a power of two");
_Static_assert(KERNEL_DNS_CACHE_ENTRIES < 65535, "1-based uint16_t entry indices");

static uint16_t entry_id(const KernelDnsCache *cache, const KernelDnsCacheEntry *entry) {
    return (uint16_t)((size_t)(entry - cache->entries) + 1u);
}

static void lru_unlink(KernelDnsCache *cache, uint16_t id) {
    KernelDnsCacheEntry *entry = &cache->entries[id - 1u];
    uint16_t prev = entry->lru_prev, next = entry->lru_next;
    if (prev || next || cache->lru_head == id) {
        if (prev) cache->entries[prev - 1u].lru_next = next;
        else cache->lru_head = next;
        if (next) cache->entries[next - 1u].lru_prev = prev;
        else cache->lru_tail = prev;
        entry->lru_prev = 0;
        entry->lru_next = 0;
    }
}

static void lru_touch(KernelDnsCache *cache, uint16_t id) {
    if (cache->lru_tail == id) return;
    lru_unlink(cache, id);
    KernelDnsCacheEntry *entry = &cache->entries[id - 1u];
    entry->lru_prev = cache->lru_tail;
    entry->lru_next = 0;
    if (cache->lru_tail) cache->entries[cache->lru_tail - 1u].lru_next = id;
    else cache->lru_head = id;
    cache->lru_tail = id;
}

static void bucket_link(KernelDnsCache *cache, uint16_t id) {
    uint32_t b = cache->entries[id - 1u].hash & (KERNEL_DNS_CACHE_BUCKETS - 1u);
    cache->entries[id - 1u].hash_next = cache->buckets[b];
    cache->buckets[b] = id;
}

static void bucket_unlink(KernelDnsCache *cache, uint16_t id) {
    uint32_t b = cache->entries[id - 1u].hash & (KERNEL_DNS_CACHE_BUCKETS - 1u);
    uint16_t *link = &cache->buckets[b];
    while (*link) {
        if (*link == id) {
            *link = cache->entries[id - 1u].hash_next;
            cache->entries[id - 1u].hash_next = 0;
            return;
        }
        link = &cache->entries[*link - 1u].hash_next;
    }
}

static void release(KernelDnsCache *cache, KernelDnsCacheEntry *entry) {
    uint16_t id = entry_id(cache, entry);
    if (entry->state == KERNEL_DNS_CACHE_READY) {
        for (uint32_t block = entry->first; block;) {
            uint32_t next = cache->next[block - 1];
            cache->next[block - 1] = cache->free;
            cache->free = block;
            --cache->used_blocks;
            block = next;
        }
    }
    bucket_unlink(cache, id);
    lru_unlink(cache, id);
    if (cache->live_entries) --cache->live_entries;
    entry->state = KERNEL_DNS_CACHE_FREE;
    entry->first = 0;
    entry->hash_next = cache->free_entries;
    cache->free_entries = id;
}

// The live entry of `key` in `state` (0: either), the expired ones met on the way let go.
static KernelDnsCacheEntry *find(KernelDnsCache *cache, const KernelDnsCacheKey *key, int path, int state,
                                 int64_t now) {
    uint32_t hash = hash_of(key);
    uint16_t id = cache->buckets[hash & (KERNEL_DNS_CACHE_BUCKETS - 1u)];
    while (id) {
        KernelDnsCacheEntry *entry = &cache->entries[id - 1u];
        uint16_t next = entry->hash_next;
        if (entry->hash == hash && same_key(&entry->key, key, path)) {
            if (expired(entry, now)) {
                release(cache, entry);
            } else if (!state || entry->state == state) {
                return entry;
            }
        }
        id = next;
    }
    return NULL;
}

// The ready entry to let go of for room: an expired one, else the one used longest ago; never `keep`.
static KernelDnsCacheEntry *victim(KernelDnsCache *cache, int64_t now, const KernelDnsCacheEntry *keep) {
    for (uint16_t id = cache->lru_head; id;) {
        KernelDnsCacheEntry *entry = &cache->entries[id - 1u];
        uint16_t next = entry->lru_next;
        if (entry != keep && (expired(entry, now) || entry->state == KERNEL_DNS_CACHE_READY)) return entry;
        id = next;
    }
    return NULL;
}

// A free entry, when fewer than `limit` are live; else the room of a victim.
static KernelDnsCacheEntry *take_entry(KernelDnsCache *cache, int64_t now, uint32_t limit) {
    if (cache->live_entries >= limit || (!cache->free_entries && cache->fresh_entries >= KERNEL_DNS_CACHE_ENTRIES)) {
        KernelDnsCacheEntry *evict = victim(cache, now, NULL);
        if (!evict) return NULL;
        release(cache, evict);
    }
    uint16_t id;
    if (cache->free_entries) {
        id = cache->free_entries;
        cache->free_entries = cache->entries[id - 1u].hash_next;
        cache->entries[id - 1u].hash_next = 0;
    } else if (cache->fresh_entries < KERNEL_DNS_CACHE_ENTRIES) {
        id = ++cache->fresh_entries;
    } else {
        return NULL;
    }
    return &cache->entries[id - 1u];
}

static uint32_t take_block(KernelDnsCache *cache) {
    uint32_t block;
    if (cache->free) {
        block = cache->free;
        cache->free = cache->next[block - 1];
    } else if (cache->fresh < KERNEL_DNS_CACHE_BLOCKS) {
        block = ++cache->fresh;
    } else {
        return 0;
    }
    cache->next[block - 1] = 0;
    ++cache->used_blocks;
    return block;
}

// Copies reply[0..size) into a chain of blocks for `entry`, others let go of while the arena is
// short. 0 or -1.
static int keep_reply(KernelDnsCache *cache, KernelDnsCacheEntry *entry, const uint8_t *reply, size_t size,
                      int64_t now) {
    uint32_t needed = (uint32_t)((size + KERNEL_DNS_CACHE_BLOCK - 1) / KERNEL_DNS_CACHE_BLOCK);
    while (KERNEL_DNS_CACHE_BLOCKS - cache->used_blocks < needed) {
        KernelDnsCacheEntry *other = victim(cache, now, entry);
        if (!other) return -1;
        release(cache, other);
    }
    uint32_t *link = &entry->first;
    for (size_t done = 0; done < size; done += KERNEL_DNS_CACHE_BLOCK) {
        uint32_t block = take_block(cache);
        assert(block); // `needed` blocks were made free above
        size_t part = size - done < KERNEL_DNS_CACHE_BLOCK ? size - done : KERNEL_DNS_CACHE_BLOCK;
        memcpy(cache->blocks[block - 1], reply + done, part);
        *link = block;
        link = &cache->next[block - 1];
    }
    entry->size = (uint16_t)size;
    return 0;
}

// The hit for the guest's query in `request` from `entry`: its id, its question as it sent it, the
// TTLs less the time spent here. 0, or -1 when it does not fit or the questions differ in length.
static int give(KernelDnsCache *cache, const KernelDnsCacheEntry *entry, KernelDnsCacheRequest *request) {
    size_t size = entry->size;
    if (size > request->capacity) return -1;
    uint8_t *out = request->reply;
    size_t done = 0;
    for (uint32_t block = entry->first; block && done < size; block = cache->next[block - 1]) {
        size_t part = size - done < KERNEL_DNS_CACHE_BLOCK ? size - done : KERNEL_DNS_CACHE_BLOCK;
        memcpy(out + done, cache->blocks[block - 1], part);
        done += part;
    }
    KernelDnsCacheKey asked, stored;
    size_t asked_end, at;
    if (read_question(request->query, request->query_size, &asked, &asked_end) ||
        read_question(out, size, &stored, &at) || asked_end != at)
        return -1;
    memcpy(out, request->query, 2);
    memcpy(out + KERNEL_DNS_HEADER, request->query + KERNEL_DNS_HEADER, at - KERNEL_DNS_HEADER);
    uint32_t elapsed = (uint32_t)((request->now - entry->stamp) / 1000000000);
    unsigned records = (unsigned)get16(out + 6) + get16(out + 8) + get16(out + 10);
    for (unsigned i = 0; i < records; ++i) {
        KernelDnsRecord record;
        if (kernel_dns_read_record(out, size, &at, &record)) return -1;
        if (record.type != KERNEL_DNS_OPT)
            put32(out + record.data - 6, record.ttl > elapsed ? record.ttl - elapsed : 0);
    }
    request->size = size;
    return 0;
}

static int64_t lookup(KernelDnsCache *cache, KernelDnsCacheRequest *request) {
    if (!request->limit) return KERNEL_DNS_CACHE_MISS;
    KernelDnsCacheEntry *entry = find(cache, request->key, 1, 0, request->now);
    if (entry && entry->state == KERNEL_DNS_CACHE_READY) {
        if (give(cache, entry, request)) return KERNEL_DNS_CACHE_MISS;
        lru_touch(cache, entry_id(cache, entry));
        return KERNEL_DNS_CACHE_HIT;
    }
    if (entry) { // pending
        // The claimant's own query again (its call parked and runs again): still its claim.
        if (entry->waitable && request->claim && request->waitable && entry->id == request->id)
            return KERNEL_DNS_CACHE_CLAIMED;
        if (entry->waitable) return KERNEL_DNS_CACHE_BUSY;
        if (!request->claim || !request->waitable) return KERNEL_DNS_CACHE_MISS;
        // A UDP query's expectation, which an exchange of the kernel's own takes over.
        entry->waitable = 1;
        entry->id = request->id;
        entry->stamp = request->now;
        return KERNEL_DNS_CACHE_CLAIMED;
    }
    if (!request->claim || !(entry = take_entry(cache, request->now, request->limit))) return KERNEL_DNS_CACHE_MISS;
    *entry = (KernelDnsCacheEntry){.state = KERNEL_DNS_CACHE_PENDING, .waitable = request->waitable,
                                   .id = request->id, .hash = hash_of(request->key), .stamp = request->now,
                                   .key = *request->key};
    uint16_t id = entry_id(cache, entry);
    ++cache->live_entries;
    bucket_link(cache, id);
    lru_touch(cache, id);
    return KERNEL_DNS_CACHE_CLAIMED;
}

static int64_t store(KernelDnsCache *cache, KernelDnsCacheRequest *request) {
    const KernelDnsCacheKey *key = request->key;
    KernelDnsCacheEntry *pending = find(cache, key, request->trusted, KERNEL_DNS_CACHE_PENDING, request->now);
    if (pending && !request->trusted && pending->id != request->id) pending = NULL;
    if (!pending && !request->trusted) return 0; // no query of the instance's asked for it
    Lifetime life;
    if (!request->limit || examine(request->reply, request->size, key, &life)) {
        if (!pending) return 0;
        release(cache, pending);
        return 1;
    }
    KernelDnsCacheEntry *entry = pending;
    KernelDnsCacheKey kept = pending ? pending->key : *key;
    KernelDnsCacheEntry *ready = find(cache, &kept, 1, KERNEL_DNS_CACHE_READY, request->now);
    if (ready) release(cache, ready); // another exchange stored it first: this reply is the newer
    if (entry) {
        entry->state = KERNEL_DNS_CACHE_READY;
        entry->waitable = 0;
        entry->size = 0;
        entry->id = 0;
        entry->ttl = life.ttl;
        entry->first = 0;
        entry->stamp = request->now;
    } else {
        entry = take_entry(cache, request->now, request->limit);
        if (!entry) return 0;
        *entry = (KernelDnsCacheEntry){.state = KERNEL_DNS_CACHE_READY, .hash = hash_of(&kept), .stamp = request->now,
                                       .ttl = life.ttl, .key = kept};
        uint16_t id = entry_id(cache, entry);
        ++cache->live_entries;
        bucket_link(cache, id);
    }
    if (keep_reply(cache, entry, request->reply, request->size, request->now)) {
        entry->state = KERNEL_DNS_CACHE_PENDING; // nothing kept: let the entry go whole
        release(cache, entry);
        return pending != NULL;
    }
    lru_touch(cache, entry_id(cache, entry));
    return 1;
}

int64_t kernel_dns_cache_apply(KernelDnsCache *cache, KernelDnsCacheOperation operation,
                               KernelDnsCacheRequest *request) {
    switch (operation) {
    case KERNEL_DNS_CACHE_LOOKUP: return lookup(cache, request);
    case KERNEL_DNS_CACHE_STORE: return store(cache, request);
    case KERNEL_DNS_CACHE_ABANDON: {
        KernelDnsCacheEntry *pending = find(cache, request->key, 1, KERNEL_DNS_CACHE_PENDING, request->now);
        if (!pending || pending->id != request->id) return 0;
        release(cache, pending);
        return 1;
    }
    case KERNEL_DNS_CACHE_FLUSH:
        memset(cache, 0, sizeof(*cache));
        return 0;
    }
    return 0;
}

static int64_t private_apply(const KernelDnsCacheAccess *access, KernelDnsCacheOperation operation,
                             KernelDnsCacheRequest *request) {
    const KernelDnsPrivateCache *holder = (const KernelDnsPrivateCache *)access;
    return kernel_dns_cache_apply(holder->cache, operation, request);
}

const KernelDnsCacheAccess *kernel_dns_cache_private(KernelDnsPrivateCache *holder, KernelDnsCache *cache) {
    holder->access.apply = private_apply;
    holder->cache = cache;
    return &holder->access;
}
