// The instance's answer cache (core/net/dns_cache.h): keys, hits (id, question case, TTLs),
// lifetimes (TTL 0, the cap, negative answers), what is not kept, LRU by count and by arena,
// keying by server and path, coalescing, UDP replies kept only for a query that asked; and the
// configured egress handler's use of it (core/net/egress.h): hits, the size setting, PASS.

#include "check.h"

#include "core/net/dns.h"
#include "core/net/dns_cache.h"
#include "core/net/dns_wire.h"
#include "core/net/egress.h"

#include <stdlib.h>
#include <string.h>

#define SECOND 1000000000LL
enum { T0 = 1000 };

static void put16(uint8_t *at, uint16_t value) {
    at[0] = (uint8_t)(value >> 8);
    at[1] = (uint8_t)value;
}
static void put32(uint8_t *at, uint32_t value) {
    put16(at, (uint16_t)(value >> 16));
    put16(at + 2, (uint16_t)value);
}
static uint16_t get16(const uint8_t *at) { return (uint16_t)(at[0] << 8 | at[1]); }
static uint32_t get32(const uint8_t *at) { return (uint32_t)get16(at) << 16 | get16(at + 2); }

static KernelNetEndpoint server(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return (KernelNetEndpoint){.family = KERNEL_NET_INET, .port = 53, .address = {a, b, c, d}};
}

// A query for `name` of `type` with `id`, RD; `edns`: an OPT record (with DO when 2, with a
// cookie option when 3). Returns its size.
static size_t make_query(const char *name, uint16_t type, uint16_t id, int edns, uint8_t *out) {
    const uint8_t header[12] = {(uint8_t)(id >> 8), (uint8_t)id, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, edns ? 1 : 0};
    memcpy(out, header, sizeof(header));
    size_t at = 12 + kernel_dns_write_name(name, out + 12, 256);
    put16(out + at, type);
    put16(out + at + 2, KERNEL_DNS_IN);
    at += 4;
    if (edns) {
        out[at++] = 0; // the root
        put16(out + at, KERNEL_DNS_OPT);
        put16(out + at + 2, 1232);
        put32(out + at + 4, edns == 2 ? 0x8000 : 0);
        put16(out + at + 8, edns == 3 ? 12 : 0);
        at += 10;
        if (edns == 3) {
            put16(out + at, 10); // COOKIE
            put16(out + at + 2, 8);
            memset(out + at + 4, 0x5a, 8);
            at += 12;
        }
    }
    return at;
}

typedef struct {
    uint8_t rcode;
    unsigned answers;      // A records, each with `ttl`
    uint32_t ttl;
    int soa;               // an SOA in the authority section
    uint32_t soa_ttl, soa_minimum;
    size_t padding;        // a TXT answer of this many bytes, to make the reply large
    int truncated;
} Reply;

// The reply to the query message[0..size) (its header, question and OPT record kept).
static size_t make_reply(const uint8_t *query, size_t size, const Reply *spec, uint8_t *out) {
    memcpy(out, query, size);
    put16(out + 2, (uint16_t)(0x8180 | (spec->truncated ? 0x0200 : 0) | spec->rcode));
    size_t at = 12;
    char name[KERNEL_DNS_TEXT_MAX + 1];
    kernel_dns_read_name(out, size, &at, name);
    at += 4;
    const uint8_t *opt = get16(query + 10) ? query + at : NULL;
    size_t opt_size = opt ? size - at : 0;
    unsigned count = 0;
    for (unsigned i = 0; i < spec->answers; ++i, ++count) {
        put16(out + at, 0xc00c);
        put16(out + at + 2, KERNEL_DNS_A);
        put16(out + at + 4, KERNEL_DNS_IN);
        put32(out + at + 6, spec->ttl);
        put16(out + at + 10, 4);
        const uint8_t address[4] = {192, 0, 2, (uint8_t)(i + 1)};
        memcpy(out + at + 12, address, 4);
        at += 16;
    }
    if (spec->padding) {
        put16(out + at, 0xc00c);
        put16(out + at + 2, 16);
        put16(out + at + 4, KERNEL_DNS_IN);
        put32(out + at + 6, spec->ttl);
        put16(out + at + 10, (uint16_t)(spec->padding + 1));
        out[at + 12] = (uint8_t)(spec->padding < 255 ? spec->padding : 255);
        memset(out + at + 13, 'x', spec->padding);
        at += 13 + spec->padding;
        ++count;
    }
    put16(out + 6, (uint16_t)count);
    put16(out + 8, spec->soa ? 1 : 0);
    if (spec->soa) {
        put16(out + at, 0xc00c);
        put16(out + at + 2, 6);
        put16(out + at + 4, KERNEL_DNS_IN);
        put32(out + at + 6, spec->soa_ttl);
        put16(out + at + 10, 4 + 4 + 20);
        at += 12;
        out[at++] = 1, out[at++] = 'a', out[at++] = 0xc0, out[at++] = 12; // MNAME: a.<name>
        out[at++] = 1, out[at++] = 'b', out[at++] = 0xc0, out[at++] = 12; // RNAME
        for (int i = 0; i < 4; ++i, at += 4) put32(out + at, 100);
        put32(out + at, spec->soa_minimum);
        at += 4;
    }
    if (opt) {
        memcpy(out + at, opt, opt_size);
        at += opt_size;
    }
    return at;
}

typedef struct {
    KernelDnsCache *cache;
    uint8_t query[600], reply[4096], hit[4096];
    size_t query_size, reply_size;
    KernelDnsCacheKey key;
} Fixture;

// Asks for name/type to `upstream` along `path`, with `id`, at `now`: claiming a pending entry on a
// miss (one others wait for when `waitable` is 1; none when it is -1). A KERNEL_DNS_CACHE_* result.
static int64_t lookup(Fixture *f, const char *name, uint16_t id, KernelNetEndpoint upstream, uint8_t path, int64_t now,
                      int waitable, uint32_t limit) {
    f->query_size = make_query(name, KERNEL_DNS_A, id, 0, f->query);
    CHECK_EQ(kernel_dns_cache_key(f->query, f->query_size, &upstream, path, &f->key), 0);
    KernelDnsCacheRequest request = {.key = &f->key, .now = now, .limit = limit, .id = id, .waitable = waitable > 0,
                                     .claim = waitable >= 0, .query = f->query, .query_size = f->query_size, .reply = f->hit,
                                     .capacity = sizeof(f->hit)};
    int64_t result = kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_LOOKUP, &request);
    if (result == KERNEL_DNS_CACHE_HIT) f->reply_size = request.size;
    return result;
}

// Stores the reply of `spec` to the last query, as an exchange of the kernel's own.
static int64_t store(Fixture *f, const Reply *spec, int64_t now, uint32_t limit) {
    size_t size = make_reply(f->query, f->query_size, spec, f->reply);
    KernelDnsCacheRequest request = {.key = &f->key, .now = now, .limit = limit, .id = get16(f->query), .trusted = 1,
                                     .reply = f->reply, .size = size};
    return kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_STORE, &request);
}

static const Reply positive = {.answers = 2, .ttl = 300};

static void test_keys(void) {
    uint8_t query[600];
    KernelDnsCacheKey key, other;
    KernelNetEndpoint upstream = server(192, 0, 2, 53);
    size_t size = make_query("WWW.Example.test", KERNEL_DNS_A, 1, 0, query);
    CHECK_EQ(kernel_dns_cache_key(query, size, &upstream, KERNEL_EGRESS_PROXY, &key), 0);
    CHECK(!strcmp(key.name, "www.example.test") && key.type == KERNEL_DNS_A && key.qclass == KERNEL_DNS_IN);
    CHECK_EQ(key.flags, KERNEL_DNS_CACHE_RD);
    size = make_query("www.example.test", KERNEL_DNS_A, 1, 2, query);
    CHECK_EQ(kernel_dns_cache_key(query, size, &upstream, KERNEL_EGRESS_PROXY, &other), 0);
    CHECK_EQ(other.flags, KERNEL_DNS_CACHE_RD | KERNEL_DNS_CACHE_EDNS | KERNEL_DNS_CACHE_DO);
    size = make_query("www.example.test", KERNEL_DNS_A, 1, 3, query); // a cookie: not cached
    CHECK_EQ(kernel_dns_cache_key(query, size, &upstream, KERNEL_EGRESS_PROXY, &other), -1);
    size = make_query("www.example.test", KERNEL_DNS_A, 1, 0, query);
    KernelNetEndpoint named = {.family = KERNEL_NET_NAME, .port = 53, .name = "ns.test"};
    CHECK_EQ(kernel_dns_cache_key(query, size, &named, KERNEL_EGRESS_PROXY, &other), -1);
    query[2] |= 0x80; // a response is no query
    CHECK_EQ(kernel_dns_cache_key(query, size, &upstream, KERNEL_EGRESS_PROXY, &other), -1);
}

static void test_hits(Fixture *f) {
    KernelNetEndpoint a = server(192, 0, 2, 53);
    int64_t now = (int64_t)T0 * SECOND;
    CHECK_EQ(lookup(f, "www.example.test", 0x1111, a, KERNEL_EGRESS_PROXY, now, 1, 1024), KERNEL_DNS_CACHE_CLAIMED);
    CHECK_EQ(store(f, &positive, now, 1024), 1);
    // Another id, another case, 10.5 s later: the guest's id and question, the TTLs less 10.
    CHECK_EQ(lookup(f, "WwW.eXample.TEST", 0x2222, a, KERNEL_EGRESS_PROXY, now + 10 * SECOND + SECOND / 2, 1, 1024),
             KERNEL_DNS_CACHE_HIT);
    CHECK_EQ(get16(f->hit), 0x2222);
    CHECK(!memcmp(f->hit + 12, f->query + 12, f->query_size - 12)); // the question as the guest sent it
    CHECK_EQ(get16(f->hit + 6), 2);
    size_t first = f->query_size; // the first answer record
    CHECK_EQ(get32(f->hit + first + 6), 290);
    CHECK_EQ(get32(f->hit + first + 16 + 6), 290);
    CHECK(!memcmp(f->hit + first + 12, "\xc0\x00\x02\x01", 4));
    // Keyed by the upstream and the path: another server or another path is a miss.
    CHECK_EQ(lookup(f, "www.example.test", 3, server(192, 0, 2, 54), KERNEL_EGRESS_PROXY, now, 0, 1024),
             KERNEL_DNS_CACHE_CLAIMED);
    CHECK_EQ(lookup(f, "www.example.test", 3, a, KERNEL_EGRESS_DIRECT, now, 0, 1024), KERNEL_DNS_CACHE_CLAIMED);
    // Expired once the TTL has gone by.
    CHECK_EQ(lookup(f, "www.example.test", 4, a, KERNEL_EGRESS_PROXY, now + 299 * SECOND, 1, 1024),
             KERNEL_DNS_CACHE_HIT);
    CHECK_EQ(get32(f->hit + first + 6), 1);
    CHECK_EQ(lookup(f, "www.example.test", 4, a, KERNEL_EGRESS_PROXY, now + 300 * SECOND, 1, 1024),
             KERNEL_DNS_CACHE_CLAIMED);
    kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});
}

// How long the reply of `spec` is kept: the seconds until a lookup misses, 0 when it is not kept.
static uint32_t lifetime(Fixture *f, const Reply *spec) {
    KernelNetEndpoint a = server(192, 0, 2, 53);
    int64_t now = (int64_t)T0 * SECOND;
    kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});
    lookup(f, "life.test", 1, a, KERNEL_EGRESS_DIRECT, now, 1, 1024);
    store(f, spec, now, 1024);
    uint32_t low = 0, high = 100000;
    if (lookup(f, "life.test", 1, a, KERNEL_EGRESS_DIRECT, now, 0, 1024) != KERNEL_DNS_CACHE_HIT) return 0;
    while (low + 1 < high) { // hit at low, miss at high
        uint32_t middle = (low + high) / 2;
        int hit = lookup(f, "life.test", 1, a, KERNEL_EGRESS_DIRECT, now + (int64_t)middle * SECOND, 0, 1024) ==
                  KERNEL_DNS_CACHE_HIT;
        if (hit) low = middle;
        else {
            // The miss let the entry go: store it again for the next probe.
            lookup(f, "life.test", 1, a, KERNEL_EGRESS_DIRECT, now, 1, 1024);
            store(f, spec, now, 1024);
            high = middle;
        }
    }
    return high;
}

static void test_lifetimes(Fixture *f) {
    CHECK_EQ(lifetime(f, &positive), 300);
    CHECK_EQ(lifetime(f, &(Reply){.answers = 1, .ttl = 0}), 0);           // TTL 0: not kept
    CHECK_EQ(lifetime(f, &(Reply){.answers = 1, .ttl = 1000000}), KERNEL_DNS_CACHE_TTL_MAX);
    CHECK_EQ(lifetime(f, &(Reply){.answers = 1, .ttl = 600, .soa = 1, .soa_ttl = 900, .soa_minimum = 30}), 30);
    // Negative (RFC 2308): min(SOA TTL, MINIMUM), capped; none without an SOA.
    CHECK_EQ(lifetime(f, &(Reply){.rcode = KERNEL_DNS_NXDOMAIN, .soa = 1, .soa_ttl = 600, .soa_minimum = 60}), 60);
    CHECK_EQ(lifetime(f, &(Reply){.rcode = KERNEL_DNS_NXDOMAIN, .soa = 1, .soa_ttl = 45, .soa_minimum = 60}), 45);
    CHECK_EQ(lifetime(f, &(Reply){.soa = 1, .soa_ttl = 3600, .soa_minimum = 3600}), KERNEL_DNS_CACHE_NEGATIVE_MAX);
    CHECK_EQ(lifetime(f, &(Reply){.rcode = KERNEL_DNS_NXDOMAIN}), 0);
    CHECK_EQ(lifetime(f, &(Reply){.answers = 0}), 0);                     // NODATA without an SOA
    // Failures and truncated replies are not kept.
    CHECK_EQ(lifetime(f, &(Reply){.rcode = KERNEL_DNS_SERVFAIL, .soa = 1, .soa_ttl = 60, .soa_minimum = 60}), 0);
    CHECK_EQ(lifetime(f, &(Reply){.rcode = KERNEL_DNS_REFUSED, .soa = 1, .soa_ttl = 60, .soa_minimum = 60}), 0);
    CHECK_EQ(lifetime(f, &(Reply){.answers = 1, .ttl = 60, .truncated = 1}), 0);
    // At most 1232 bytes.
    CHECK_EQ(lifetime(f, &(Reply){.ttl = 60, .padding = 1100}), 60);
    CHECK_EQ(lifetime(f, &(Reply){.ttl = 60, .padding = 1200}), 0);
    // A negative hit: its SOA's TTL decreases too.
    KernelNetEndpoint a = server(192, 0, 2, 53);
    kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});
    int64_t now = (int64_t)T0 * SECOND;
    lookup(f, "nx.test", 1, a, KERNEL_EGRESS_DIRECT, now, 1, 1024);
    CHECK_EQ(store(f, &(Reply){.rcode = KERNEL_DNS_NXDOMAIN, .soa = 1, .soa_ttl = 600, .soa_minimum = 60}, now, 1024), 1);
    CHECK_EQ(lookup(f, "nx.test", 9, a, KERNEL_EGRESS_DIRECT, now + 20 * SECOND, 1, 1024), KERNEL_DNS_CACHE_HIT);
    CHECK_EQ(f->hit[3] & 0xf, KERNEL_DNS_NXDOMAIN);
    CHECK_EQ(get32(f->hit + f->query_size + 6), 580);
    kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});
}

static void test_bounds(Fixture *f) {
    KernelNetEndpoint a = server(192, 0, 2, 53);
    int64_t now = (int64_t)T0 * SECOND;
    char name[32];
    // By count: a limit of 4; using name0 keeps it, so name1 is the one used longest ago.
    for (int i = 0; i < 4; ++i) {
        snprintf(name, sizeof(name), "name%d.test", i);
        CHECK_EQ(lookup(f, name, 1, a, KERNEL_EGRESS_DIRECT, now + i, 1, 4), KERNEL_DNS_CACHE_CLAIMED);
        CHECK_EQ(store(f, &positive, now + i, 4), 1);
    }
    CHECK_EQ(lookup(f, "name0.test", 1, a, KERNEL_EGRESS_DIRECT, now + 10, 0, 4), KERNEL_DNS_CACHE_HIT);
    CHECK_EQ(lookup(f, "name4.test", 1, a, KERNEL_EGRESS_DIRECT, now + 11, 1, 4), KERNEL_DNS_CACHE_CLAIMED);
    CHECK_EQ(store(f, &positive, now + 11, 4), 1);
    CHECK_EQ(lookup(f, "name1.test", 1, a, KERNEL_EGRESS_DIRECT, now + 12, -1, 4), KERNEL_DNS_CACHE_MISS);
    CHECK_EQ(lookup(f, "name0.test", 1, a, KERNEL_EGRESS_DIRECT, now + 12, -1, 4), KERNEL_DNS_CACHE_HIT);
    CHECK_EQ(lookup(f, "name4.test", 1, a, KERNEL_EGRESS_DIRECT, now + 12, -1, 4), KERNEL_DNS_CACHE_HIT);
    CHECK_EQ(lookup(f, "name0.test", 1, a, KERNEL_EGRESS_DIRECT, now + 12, 0, 0), KERNEL_DNS_CACHE_MISS); // off
    kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});

    // By arena: replies of 1232 bytes take 10 blocks; 1000 of them do not fit in 8192 blocks.
    const Reply large = {.ttl = 600, .padding = 1232 - 12 - 18 - 13};
    int kept = 0;
    for (int i = 0; i < 1000; ++i) {
        snprintf(name, sizeof(name), "big%04d.test", i);
        lookup(f, name, 1, a, KERNEL_EGRESS_DIRECT, now + i, 1, 1024);
        CHECK_EQ(store(f, &large, now + i, 1024), 1);
        CHECK(f->cache->used_blocks <= KERNEL_DNS_CACHE_BLOCKS);
    }
    CHECK_EQ(make_reply(f->query, f->query_size, &large, f->reply), 1232);
    for (int i = 0; i < 1000; ++i) {
        snprintf(name, sizeof(name), "big%04d.test", i);
        int hit = lookup(f, name, 1, a, KERNEL_EGRESS_DIRECT, now + 2000, -1, 1024) == KERNEL_DNS_CACHE_HIT;
        kept += hit;
        if (i == 0) CHECK(!hit);   // the oldest went
        if (i == 999) CHECK(hit);  // the newest stayed
        if (hit) CHECK_EQ(f->reply_size, 1232);
    }
    CHECK_EQ(kept, KERNEL_DNS_CACHE_BLOCKS / 10);
    kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});
}

static void test_coalescing(Fixture *f) {
    KernelNetEndpoint a = server(192, 0, 2, 53);
    int64_t now = (int64_t)T0 * SECOND;
    // One exchange in flight: the others are told to wait; its reply settles them.
    CHECK_EQ(lookup(f, "c.test", 7, a, KERNEL_EGRESS_PROXY, now, 1, 1024), KERNEL_DNS_CACHE_CLAIMED);
    CHECK_EQ(lookup(f, "c.test", 8, a, KERNEL_EGRESS_PROXY, now, 1, 1024), KERNEL_DNS_CACHE_BUSY);
    CHECK_EQ(lookup(f, "C.TEST", 9, a, KERNEL_EGRESS_PROXY, now, 1, 1024), KERNEL_DNS_CACHE_BUSY);
    // The claimant's own query again (its call parked and runs again): still its claim.
    CHECK_EQ(lookup(f, "c.test", 7, a, KERNEL_EGRESS_PROXY, now, 1, 1024), KERNEL_DNS_CACHE_CLAIMED);
    lookup(f, "c.test", 7, a, KERNEL_EGRESS_PROXY, now, 0, 1024); // the claimant's query again (BUSY)
    CHECK_EQ(store(f, &positive, now + SECOND, 1024), 1);
    CHECK_EQ(lookup(f, "c.test", 8, a, KERNEL_EGRESS_PROXY, now + SECOND, 1, 1024), KERNEL_DNS_CACHE_HIT);
    // An exchange that failed: its pending entry goes, and the next asker claims.
    CHECK_EQ(lookup(f, "d.test", 7, a, KERNEL_EGRESS_PROXY, now, 1, 1024), KERNEL_DNS_CACHE_CLAIMED);
    KernelDnsCacheRequest abandon = {.key = &f->key, .now = now, .limit = 1024, .id = 7};
    CHECK_EQ(kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_ABANDON, &abandon), 1);
    CHECK_EQ(kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_ABANDON, &abandon), 0);
    CHECK_EQ(lookup(f, "d.test", 8, a, KERNEL_EGRESS_PROXY, now, 1, 1024), KERNEL_DNS_CACHE_CLAIMED);
    // A reply not to be kept (SERVFAIL) settles the pending entry too.
    CHECK_EQ(store(f, &(Reply){.rcode = KERNEL_DNS_SERVFAIL}, now, 1024), 1);
    CHECK_EQ(lookup(f, "d.test", 9, a, KERNEL_EGRESS_PROXY, now, 1, 1024), KERNEL_DNS_CACHE_CLAIMED);
    // A claimant that never comes back is forgotten after 10 s.
    CHECK_EQ(lookup(f, "d.test", 10, a, KERNEL_EGRESS_PROXY, now + KERNEL_DNS_CACHE_PENDING_NS - 1, 1, 1024),
             KERNEL_DNS_CACHE_BUSY);
    CHECK_EQ(lookup(f, "d.test", 10, a, KERNEL_EGRESS_PROXY, now + KERNEL_DNS_CACHE_PENDING_NS, 1, 1024),
             KERNEL_DNS_CACHE_CLAIMED);
    kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});
}

// A reply that came over UDP is kept only for a pending query of the instance with its id.
static void test_udp_replies(Fixture *f) {
    KernelNetEndpoint a = server(192, 0, 2, 53);
    int64_t now = (int64_t)T0 * SECOND;
    KernelDnsCacheKey key;
    // Unasked: not kept.
    f->query_size = make_query("u.test", KERNEL_DNS_A, 5, 0, f->query);
    size_t size = make_reply(f->query, f->query_size, &positive, f->reply);
    CHECK_EQ(kernel_dns_cache_reply_key(f->reply, size, &a, &key), 0);
    KernelDnsCacheRequest heard = {.key = &key, .now = now, .limit = 1024, .id = 5, .reply = f->reply, .size = size};
    CHECK_EQ(kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_STORE, &heard), 0);
    CHECK_EQ(lookup(f, "u.test", 5, a, KERNEL_EGRESS_DIRECT, now, -1, 1024), KERNEL_DNS_CACHE_MISS);
    // Asked with id 5 (a UDP query: others are not told to wait for it); a reply with id 6 is not
    // its reply, one with id 5 is, and is kept under the path the query went.
    CHECK_EQ(lookup(f, "u.test", 5, a, KERNEL_EGRESS_PROXY, now, 0, 1024), KERNEL_DNS_CACHE_CLAIMED);
    CHECK_EQ(lookup(f, "u.test", 6, a, KERNEL_EGRESS_PROXY, now, 0, 1024), KERNEL_DNS_CACHE_MISS);
    put16(f->reply, 6);
    heard.id = 6;
    CHECK_EQ(kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_STORE, &heard), 0);
    put16(f->reply, 5);
    heard.id = 5;
    CHECK_EQ(kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_STORE, &heard), 1);
    CHECK_EQ(lookup(f, "u.test", 77, a, KERNEL_EGRESS_PROXY, now, -1, 1024), KERNEL_DNS_CACHE_HIT);
    CHECK_EQ(get16(f->hit), 77);
    CHECK_EQ(lookup(f, "u.test", 77, a, KERNEL_EGRESS_DIRECT, now, -1, 1024), KERNEL_DNS_CACHE_MISS);
    // From another server: not the query's reply.
    CHECK_EQ(lookup(f, "v.test", 5, a, KERNEL_EGRESS_PROXY, now, 0, 1024), KERNEL_DNS_CACHE_CLAIMED);
    size = make_reply(f->query, f->query_size, &positive, f->reply);
    KernelNetEndpoint b = server(192, 0, 2, 99);
    CHECK_EQ(kernel_dns_cache_reply_key(f->reply, size, &b, &key), 0);
    heard.size = size;
    CHECK_EQ(kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_STORE, &heard), 0);
    kernel_dns_cache_apply(f->cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});
}

// ---- The configured handler -----------------------------------------------------------------------

static int cached_audits;
static void record(void *context, const KernelEgressAuditEvent *event) {
    (void)context;
    cached_audits += event->cached;
}

static void test_handler(KernelDnsCache *cache) {
    KernelDnsPrivateCache holder;
    const KernelDnsCacheAccess *access = kernel_dns_cache_private(&holder, cache);
    KernelEgressConfig config;
    unsigned line;
    CHECK(!kernel_egress_parse("direct", &config));
    CHECK(kernel_egress_set_dns(&config, "cache:1025", &line) != NULL);
    CHECK(kernel_egress_set_dns(&config, "cache:x", &line) != NULL);
    CHECK(kernel_egress_set_dns(&config, "a.test cache:10", &line) != NULL);
    CHECK(!kernel_egress_set_dns(&config, "cache:off", &line) && config.dns->cache_entries == 0);
    CHECK(!kernel_egress_set_dns(&config, "cache:16", &line) && config.dns->cache_entries == 16);
    CHECK(!kernel_egress_set_dns(&config, ".tcp direct:192.0.2.53/tcp; blocked.test nxdomain", &line));
    CHECK_EQ(config.dns->cache_entries, KERNEL_DNS_CACHE_ENTRIES);
    config.audit = (KernelEgressAudit){.record = record};
    CHECK(!kernel_egress_attach(&config, NULL, access));
    const KernelEgress *egress = kernel_egress_of(&config);
    CHECK(egress && egress->dns_reply);
    uint8_t query[600], reply[4096], upstream[4096];
    int64_t now = (int64_t)T0 * SECOND;

    // direct:/tcp: the first query claims, its reply is kept, the next one (another process,
    // another id, over UDP) is answered from the cache, cut to its UDP size.
    size_t size = make_query("www.tcp", KERNEL_DNS_A, 0x0101, 0, query);
    KernelEgressDns dns = {.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                           .capacity = sizeof(reply), .now = now};
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_FORWARD);
    CHECK(dns.transport == KERNEL_EGRESS_STREAM && dns.cache == KERNEL_EGRESS_DNS_CACHE_CLAIMED);
    // Another process's identical query (another id) is told to wait, or goes alone; the
    // claimant's own query again (its call parked) is still the claim.
    uint8_t other[600];
    size_t other_size = make_query("www.tcp", KERNEL_DNS_A, 0x0909, 0, other);
    KernelEgressDns busy = {.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                            .capacity = sizeof(reply), .now = now};
    CHECK_EQ(egress->dns_query(egress, other, other_size, &busy), KERNEL_EGRESS_DNS_FORWARD);
    CHECK_EQ(busy.cache, KERNEL_EGRESS_DNS_CACHE_BUSY);
    busy.alone = 1;
    busy.transport = KERNEL_EGRESS_DATAGRAM;
    busy.server = server(8, 8, 8, 8);
    CHECK_EQ(egress->dns_query(egress, other, other_size, &busy), KERNEL_EGRESS_DNS_FORWARD);
    CHECK_EQ(busy.cache, KERNEL_EGRESS_DNS_UNCACHED);
    KernelEgressDns again = {.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                             .capacity = sizeof(reply), .now = now, .retry = 1};
    CHECK_EQ(egress->dns_query(egress, query, size, &again), KERNEL_EGRESS_DNS_FORWARD);
    CHECK_EQ(again.cache, KERNEL_EGRESS_DNS_CACHE_CLAIMED);
    size_t length = make_reply(query, size, &(Reply){.ttl = 60, .padding = 600}, upstream);
    CHECK_EQ(egress->dns_reply(egress, query, size, &dns, upstream, length), 1);
    size = make_query("WWW.tcp", KERNEL_DNS_A, 0x0202, 0, query);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                            .capacity = sizeof(reply), .now = now + 5 * SECOND};
    cached_audits = 0;
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_ANSWER);
    CHECK_EQ(dns.cache, KERNEL_EGRESS_DNS_CACHE_HIT);
    CHECK_EQ(cached_audits, 1);
    CHECK_EQ(get16(reply), 0x0202);
    CHECK(dns.size <= KERNEL_DNS_UDP_SIZE && (reply[2] & 0x02)); // TC: ask again over TCP
    CHECK(!memcmp(reply + 12, query + 12, size - 12));
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_STREAM, .server = server(8, 8, 8, 8), .answer = reply,
                            .capacity = sizeof(reply), .now = now + 5 * SECOND};
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_ANSWER);
    CHECK_EQ(dns.size, length);
    CHECK(!(reply[2] & 0x02));
    CHECK_EQ(get32(reply + size + 6), 55);
    // A failed exchange: abandoned.
    size = make_query("fail.tcp", KERNEL_DNS_A, 3, 0, query);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                            .capacity = sizeof(reply), .now = now};
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_FORWARD);
    CHECK_EQ(egress->dns_reply(egress, query, size, &dns, NULL, 0), 1);

    // PASS over UDP: the reply that comes from the guest's server is kept; another server's
    // query for the name is not answered with it.
    size = make_query("www.example.test", KERNEL_DNS_AAAA, 0x0303, 0, query);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                            .capacity = sizeof(reply), .now = now};
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_PASS);
    CHECK_EQ(dns.cache, KERNEL_EGRESS_DNS_CACHE_CLAIMED);
    length = make_reply(query, size, &positive, upstream);
    KernelEgressDns heard = {.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .now = now};
    CHECK_EQ(egress->dns_reply(egress, NULL, 0, &heard, upstream, length), 1);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(1, 1, 1, 1), .answer = reply,
                            .capacity = sizeof(reply), .now = now};
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_PASS);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                            .capacity = sizeof(reply), .now = now};
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_ANSWER);
    CHECK_EQ(dns.size, length);
    // A loopback name server is the guest's own: not cached.
    size = make_query("local.example.test", KERNEL_DNS_A, 4, 0, query);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(127, 0, 0, 53), .answer = reply,
                            .capacity = sizeof(reply), .now = now};
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_PASS);
    CHECK_EQ(dns.cache, KERNEL_EGRESS_DNS_UNCACHED);
    // Synthetic answers never come here.
    size = make_query("blocked.test", KERNEL_DNS_A, 5, 0, query);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                            .capacity = sizeof(reply), .now = now};
    CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_ANSWER);
    CHECK_EQ(dns.cache, KERNEL_EGRESS_DNS_UNCACHED);
    kernel_egress_release(&config);

    // cache:off: nothing claimed, nothing kept.
    kernel_dns_cache_apply(cache, KERNEL_DNS_CACHE_FLUSH, &(KernelDnsCacheRequest){0});
    CHECK(!kernel_egress_parse("direct", &config));
    CHECK(!kernel_egress_set_dns(&config, "cache:off; .tcp direct:192.0.2.53/tcp", &line));
    CHECK(!kernel_egress_attach(&config, NULL, access));
    egress = kernel_egress_of(&config);
    size = make_query("www.tcp", KERNEL_DNS_A, 6, 0, query);
    for (int i = 0; i < 2; ++i) {
        dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8), .answer = reply,
                                .capacity = sizeof(reply), .now = now};
        CHECK_EQ(egress->dns_query(egress, query, size, &dns), KERNEL_EGRESS_DNS_FORWARD);
        CHECK_EQ(dns.cache, KERNEL_EGRESS_DNS_UNCACHED);
        length = make_reply(query, size, &positive, upstream);
        CHECK_EQ(egress->dns_reply(egress, query, size, &dns, upstream, length), 0);
    }
    kernel_egress_release(&config);
}

int main(void) {
    Fixture *f = calloc(1, sizeof(*f));
    KernelDnsCache *cache = calloc(1, sizeof(*cache));
    f->cache = cache;
    test_keys();
    test_hits(f);
    test_lifetimes(f);
    test_bounds(f);
    test_coalescing(f);
    test_udp_replies(f);
    test_handler(cache);
    free(cache);
    free(f);
    return check_result();
}
