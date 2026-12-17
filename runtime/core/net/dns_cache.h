#ifndef ELF_RUNTIME_CORE_NET_DNS_CACHE_H
#define ELF_RUNTIME_CORE_NET_DNS_CACHE_H

// The instance's cache of DNS replies (refactor/10-network.md, "The answer cache"): replies that
// came back from a name server the DNS hook sent a query to (a FORWARD of remote: or direct:, or a
// PASS the handler routes), given again to the next identical query of any process of the instance
// without a round trip. Synthetic answers (fake-ip, answer, nodata, ...) are local already and never
// come here.
//
// An entry is keyed by the question in lower case (name, type, class), the query's flags that
// change the answer (RD, CD, whether it has EDNS, DO), and the upstream: the name server's
// address and port and the path to it (direct or through the proxy). Two rules that send the same
// name to different servers, or to one server by different paths, never share an entry.
//
// DNS semantics:
//  - only NOERROR and NXDOMAIN replies whose question is the query's, not truncated, at most
//    KERNEL_DNS_CACHE_REPLY_MAX bytes, are kept; SERVFAIL, REFUSED and the rest are not;
//  - a positive reply lives as long as the least TTL of its answer records (and of an SOA in its
//    authority section, min(TTL, MINIMUM)), at most KERNEL_DNS_CACHE_TTL_MAX seconds; a negative
//    one (NXDOMAIN, or NOERROR without answer records: RFC 2308) as long as its SOA says,
//    min(TTL, MINIMUM), at most KERNEL_DNS_CACHE_NEGATIVE_MAX; without an SOA it is not kept; a
//    lifetime of 0 is not kept;
//  - a hit is the stored reply with the guest's id, the guest's question as it sent it (its letter
//    case: 0x20), and every record's TTL less the whole seconds it spent here (the monotonic
//    clock); the caller still cuts it to a UDP client's size;
//  - a query with EDNS options (a cookie, a client subnet), or with records other than one OPT
//    (TSIG), is not cached: its answer depends on more than the key.
//
// Coalescing: a miss claims a pending entry for the caller's exchange. One that waits for its own
// reply (a TCP exchange) makes identical queries of others BUSY until it stores or abandons; they
// may wait for the instance's wake point and ask again. The claimant's own query again (the same
// id: its call parked and runs again) is still CLAIMED. A pending entry of a UDP query only says
// which reply to expect (its id): a reply that came over UDP is kept only when a query of the
// instance asked for it. A pending entry is forgotten after KERNEL_DNS_CACHE_PENDING_NS.
//
// Storage: KERNEL_DNS_CACHE_ENTRIES entries and an arena of KERNEL_DNS_CACHE_BLOCKS blocks of
// KERNEL_DNS_CACHE_BLOCK bytes (1 MiB), a reply in a chain of blocks. When either runs out the entry
// used longest ago goes (expired ones first).
//
// The cache is plain memory without pointers, zeroed is empty, like the name table
// (core/net/dns_map.h): an instance keeps it in its shared memory (KernelInstanceShared) under a
// lock word of its own (KernelDnsCacheAccess). A snapshot does not save it: lifetimes are of the
// monotonic clock, and a restored instance asks again.
//
// Pure: no host calls; the caller gives the time.

#include "dns_wire.h"
#include "egress.h"

#include <stddef.h>
#include <stdint.h>

#include "core/instance/instance_limits.h"

#ifndef HOST_DNS_CACHE_ENTRIES
#define HOST_DNS_CACHE_ENTRIES 1024
#endif
#ifndef HOST_DNS_CACHE_BLOCKS
#define HOST_DNS_CACHE_BLOCKS 8192
#endif

enum {
    KERNEL_DNS_CACHE_ENTRIES = HOST_DNS_CACHE_ENTRIES,
    KERNEL_DNS_CACHE_BUCKETS = HOST_DNS_CACHE_ENTRIES,
    KERNEL_DNS_CACHE_BLOCK = 128,
    KERNEL_DNS_CACHE_BLOCKS = HOST_DNS_CACHE_BLOCKS, // 1 MiB of replies
    KERNEL_DNS_CACHE_REPLY_MAX = 1232, // the EDNS size that needs no fragments (DNS flag day 2020)
    KERNEL_DNS_CACHE_TTL_MAX = 3600,
    KERNEL_DNS_CACHE_NEGATIVE_MAX = 300,
};
#define KERNEL_DNS_CACHE_PENDING_NS (10 * 1000000000LL)

// Flags of the key: those of the query that change the answer.
enum {
    KERNEL_DNS_CACHE_RD = 1,
    KERNEL_DNS_CACHE_CD = 2,
    KERNEL_DNS_CACHE_EDNS = 4,
    KERNEL_DNS_CACHE_DO = 8,
};

typedef struct {
    uint16_t family; // the upstream: KERNEL_NET_INET or _INET6
    uint16_t port;
    uint8_t address[16];
    uint16_t type, qclass;
    uint8_t flags; // KERNEL_DNS_CACHE_*
    uint8_t path;  // KernelEgressAction: direct or proxy
    char name[KERNEL_DNS_TEXT_MAX + 1]; // lower case
} KernelDnsCacheKey;

enum { KERNEL_DNS_CACHE_FREE, KERNEL_DNS_CACHE_PENDING, KERNEL_DNS_CACHE_READY };

typedef struct {
    uint8_t state;
    uint8_t waitable;   // PENDING: a TCP exchange that others may wait for
    uint16_t size;      // READY: the reply's bytes
    uint16_t id;        // PENDING: the id of the query sent
    uint16_t hash_next; // 1-based next in bucket chain (or free_entries chain when FREE)
    uint16_t lru_prev;  // 1-based older live entry
    uint16_t lru_next;  // 1-based newer live entry
    uint32_t hash;
    uint32_t ttl;   // READY: seconds from `stamp`
    uint32_t first; // READY: its first block, 1-based
    int64_t stamp;  // monotonic ns: when stored (READY) or claimed (PENDING)
    KernelDnsCacheKey key;
} KernelDnsCacheEntry;

typedef struct {
    uint32_t fresh; // blocks never used start here
    uint32_t free;  // the free blocks' chain, 1-based; 0: none
    uint32_t used_blocks;
    uint32_t live_entries;  // count of PENDING + READY entries
    uint16_t fresh_entries; // never-used entries start here (0..KERNEL_DNS_CACHE_ENTRIES)
    uint16_t free_entries;  // 1-based free entry list
    uint16_t lru_head;      // 1-based oldest live entry
    uint16_t lru_tail;      // 1-based newest live entry
    uint16_t buckets[KERNEL_DNS_CACHE_BUCKETS]; // 1-based entry index
    uint32_t next[KERNEL_DNS_CACHE_BLOCKS];     // a block's successor in its chain, 1-based
    KernelDnsCacheEntry entries[KERNEL_DNS_CACHE_ENTRIES];
    uint8_t blocks[KERNEL_DNS_CACHE_BLOCKS][KERNEL_DNS_CACHE_BLOCK];
} KernelDnsCache;

// The key of the query message[0..size) sent to `server` along `path`: 0, or -1 for a query the
// cache does not keep (malformed, a server that is a name, EDNS options, other records).
int kernel_dns_cache_key(const uint8_t *message, size_t size, const KernelNetEndpoint *server, uint8_t path,
                         KernelDnsCacheKey *key);

// The key of the reply message[0..size) that came from `server` over UDP, as far as a reply says
// it: its question, the flags it echoes (RD, CD, its OPT record and DO), no path (a UDP reply is
// kept only for a pending query of the instance's, whose path it takes). 0 or -1.
int kernel_dns_cache_reply_key(const uint8_t *message, size_t size, const KernelNetEndpoint *server,
                               KernelDnsCacheKey *key);

typedef struct {
    const KernelDnsCacheKey *key;
    int64_t now;    // monotonic ns
    uint32_t limit; // entries at most (the configured count); 0: off
    uint16_t id;    // LOOKUP: the id of the query sent upstream when it claims; STORE, ABANDON: the reply's
    uint8_t waitable; // LOOKUP: the caller waits for its own reply (a TCP exchange)
    uint8_t claim;    // LOOKUP: claim a pending entry on a miss
    uint8_t trusted;  // STORE: the reply of the kernel's own exchange, kept without a claim
    const uint8_t *query; // LOOKUP: the guest's query (its id and question go in the hit)
    size_t query_size;
    uint8_t *reply; // LOOKUP: room for the hit; STORE: the reply to keep
    size_t capacity;
    size_t size; // LOOKUP: the hit's length; STORE: the reply's
} KernelDnsCacheRequest;

typedef enum {
    // A hit: reply[0..size). Else a miss: HIT, CLAIMED, BUSY or MISS.
    KERNEL_DNS_CACHE_LOOKUP,
    // Keeps reply[0..size) for the key, when the reply is one to keep, in the place of the pending
    // entry with the id (or, trusted, of none); the pending entry goes either way. 1 when an entry
    // changed (waiters should look again), 0 when none did.
    KERNEL_DNS_CACHE_STORE,
    // The pending entry of the key with the id goes (the exchange failed). 1 or 0, as STORE.
    KERNEL_DNS_CACHE_ABANDON,
    // Forgets everything (rules replaced, tests).
    KERNEL_DNS_CACHE_FLUSH,
} KernelDnsCacheOperation;

enum {
    KERNEL_DNS_CACHE_HIT = 0,
    KERNEL_DNS_CACHE_CLAIMED = 1, // a miss; the caller's exchange is pending under its id
    KERNEL_DNS_CACHE_BUSY = 2,    // a miss; another's exchange for the key is pending
    KERNEL_DNS_CACHE_MISS = 3,    // a miss, nothing claimed (off, full, or not asked to)
};

// One operation; the caller serializes them. LOOKUP: a KERNEL_DNS_CACHE_* result; STORE and
// ABANDON: 1 or 0; FLUSH: 0.
int64_t kernel_dns_cache_apply(KernelDnsCache *cache, KernelDnsCacheOperation operation,
                               KernelDnsCacheRequest *request);

// The instance's cache as its holder offers it: one operation at a time under the instance's lock
// (core/instance/instance_local.c), or a cache of one process's own (kernel_dns_cache_private).
typedef struct KernelDnsCacheAccess KernelDnsCacheAccess;
struct KernelDnsCacheAccess {
    int64_t (*apply)(const KernelDnsCacheAccess *access, KernelDnsCacheOperation operation,
                     KernelDnsCacheRequest *request);
};

// A cache only this process uses: no lock. `cache` is zeroed memory the caller keeps.
typedef struct {
    KernelDnsCacheAccess access;
    KernelDnsCache *cache;
} KernelDnsPrivateCache;
const KernelDnsCacheAccess *kernel_dns_cache_private(KernelDnsPrivateCache *holder, KernelDnsCache *cache);

#endif
