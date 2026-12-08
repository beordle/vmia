#ifndef ELF_RUNTIME_CORE_NET_DNS_H
#define ELF_RUNTIME_CORE_NET_DNS_H

// The instance's DNS strategies (refactor/10-network.md, "DNS strategies"): what becomes of each
// query the guest sends a name server. There is no resolver of the guest's own and no network
// stack: the egress handler's DNS hook (core/net/egress.h, KernelEgress.dns_query) sees each query
// on its way out, over UDP and over TCP, and asks the rule chain here.
//
// A strategy takes a parsed query (its name, type, class and id) and decides one of four things
// (KernelDnsVerdict): an answer (records, or none), forward it as it is, rewrite it (ask for
// another name, or ask another name server), or refuse it (NXDOMAIN or REFUSED). Strategies are
// interchangeable: fake addresses (fake-ip), a proxy's resolver (remote), the host's resolver
// (direct) and fixed answers (answer, nxdomain, ...) all decide through the same interface
// (KernelDnsStrategy), and a new one is a new entry of kernel_dns_strategies.
//
// Rules compose them as an ordered chain: each rule matches names (exactly, by suffix, or by a
// glob) and query types, and names a strategy with its argument; the first rule that matches a
// query decides it. A query that no rule matches goes on as it is, as without any rule.
//
// The rules are configuration: an immutable value, parsed from text (kernel_dns_rules_parse),
// that every process of the instance reads alike. What strategies remember (the names fake-ip
// gave addresses) is the instance's state, in its table (core/net/dns_map.h), which the rules do
// not hold. Replacing the rules (from the instance's control channel, later) therefore keeps every
// mapping a guest may still use.
//
// Pure: no host calls.

#include "dns_cache.h"
#include "dns_map.h"
#include "dns_wire.h"
#include "egress.h"

#include <stddef.h>
#include <stdint.h>

// How a forwarded query leaves.
typedef enum {
    KERNEL_DNS_VIA_ROUTE,  // as the egress handler routes any datagram to that server
    KERNEL_DNS_VIA_PROXY,  // through the egress handler's SOCKS5 server, always
    KERNEL_DNS_VIA_DIRECT, // from the host directly, never through the proxy
} KernelDnsVia;

typedef enum {
    KERNEL_DNS_ANSWER,  // the records in `addresses` (none: no data of that type), rcode NOERROR
    KERNEL_DNS_FORWARD, // to the name server the guest asked, `via`, over `transport`
    KERNEL_DNS_REWRITE, // ask for `name` instead (answered with a CNAME to it), or, with `server`
                        // set, ask that name server instead, `via`, over `transport`
    KERNEL_DNS_REFUSE,  // rcode NXDOMAIN or REFUSED; or SERVFAIL, when a strategy cannot answer
} KernelDnsVerdict;

enum { KERNEL_DNS_ADDRESSES = 16 }; // the most addresses an answer has

typedef struct {
    KernelDnsVerdict verdict;
    uint8_t rcode;     // REFUSE
    uint8_t via;       // FORWARD, REWRITE to a server: KernelDnsVia
    uint8_t transport; // FORWARD, REWRITE to a server: KERNEL_EGRESS_DATAGRAM (UDP) or _STREAM (TCP)
    uint32_t ttl;      // ANSWER
    KernelNetAddress addresses[KERNEL_DNS_ADDRESSES]; // ANSWER: each of the query's type
    size_t address_count;
    KernelNetEndpoint server;           // REWRITE: the name server to ask; family 0: none
    char name[KERNEL_DNS_TEXT_MAX + 1]; // REWRITE: the name to ask for; "": none
} KernelDnsDecision;

// What a rule's argument says, as its strategy's parse reads it. Owned by the rule.
typedef struct {
    KernelNetAddress *addresses; // answer
    size_t address_count;
    KernelNetEndpoint server;    // remote, direct: family 0 for none
    uint8_t transport;           // remote, direct: KernelEgressTransport
    char *name;                  // alias
} KernelDnsParams;

typedef struct KernelDnsRules KernelDnsRules;

// What a strategy may use besides its rule: the instance's table, NULL where there is none.
typedef struct {
    const KernelDnsMapAccess *map;
} KernelDnsContext;

typedef struct {
    const char *keyword; // how rules name it: "fake-ip", "answer", ...
    // Reads the rule's argument (the text after "KEYWORD:", length 0 for none) into *params,
    // recording in *rules what the chain as a whole needs (fake-ip's pools, a proxy). Returns NULL,
    // or what is wrong with it.
    const char *(*parse)(const char *argument, size_t length, KernelDnsParams *params, KernelDnsRules *rules);
    // Decides `query` (whose name the rule matched).
    void (*decide)(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                   KernelDnsDecision *decision);
} KernelDnsStrategy;

// The built-in strategies, NULL-terminated.
extern const KernelDnsStrategy *const kernel_dns_strategies[];

enum { KERNEL_DNS_RULE_TYPES = 8 };

typedef struct {
    // Lower case. "": every name. ".example.com": the name and every name below it. With '*'
    // (any run of characters) or '?' (one character): a glob over the whole name. Else exactly
    // this name.
    char *pattern;
    uint16_t types[KERNEL_DNS_RULE_TYPES]; // the query types it matches; none: every type
    uint8_t type_count;
    uint8_t hosts; // made from a hosts-file line, which later lines for the name add addresses to
    const KernelDnsStrategy *strategy;
    KernelDnsParams params;
} KernelDnsRule;

enum { KERNEL_DNS_PROXY_STREAM = 1, KERNEL_DNS_PROXY_DATAGRAM = 2 }; // KernelDnsRules.needs_proxy: over TCP, UDP

struct KernelDnsRules {
    KernelDnsRule *rules;
    size_t count, capacity;
    KernelDnsPool pools[2]; // fake-ip's IPv4 and IPv6 pools: what the instance's table is set to
    uint8_t needs_proxy;    // a rule sends queries through the egress handler's proxy: KERNEL_DNS_PROXY_*
    uint8_t needs_map;      // a rule uses the instance's table (fake-ip)
    // The most entries of the instance's answer cache this handler keeps (core/net/dns_cache.h):
    // KERNEL_DNS_CACHE_ENTRIES unless a "cache:" statement says otherwise; 0: no cache.
    uint32_t cache_entries;
};

// Reads rules from `text`. Statements are separated by newlines or ';', and '#' starts a comment
// that runs to the end of the line. A statement is
//
//     [PATTERN] [type=TYPE[,TYPE]...] ACTION[:ARGUMENT]
//
// with a strategy's keyword as ACTION (without a pattern it matches every name), or a line of a
// hosts file, "ADDRESS NAME...", which answers each NAME with ADDRESS. The strategies:
//
//     fake-ip[:POOL[,POOL6]]     an address of POOL for each name (default 198.18.0.0/15), and of
//                                POOL6 for AAAA queries when given (no AAAA data otherwise)
//     answer:ADDRESS[,ADDRESS]   these addresses (A for IPv4, AAAA for IPv6)
//     nodata                     no records of the type asked
//     nxdomain                   no such name
//     refuse                     REFUSED
//     forward                    as it is, where the egress handler routes it
//     remote[:SERVER]            through the egress handler's proxy, to SERVER or the guest's server
//     direct[:SERVER]            from the host, to SERVER or the guest's server
//     alias:NAME                 NAME's answer, behind a CNAME
//
// SERVER is IPV4[:PORT] or [IPV6][:PORT] (port 53 by default), then /udp (the default: UDP
// ASSOCIATE through a proxy) or /tcp (a TCP connection, through a proxy by CONNECT).
//
// One statement is a setting rather than a rule: "cache:N" keeps at most N (0..1024) replies of
// name servers in the instance's answer cache, "cache:off" none (core/net/dns_cache.h); without
// it, 1024. It takes no pattern or type. Returns NULL
// with *rules filled (free it with kernel_dns_rules_free), or what is wrong with *line, the
// statement's line (1 on).
const char *kernel_dns_rules_parse(const char *text, KernelDnsRules *rules, unsigned *line);
void kernel_dns_rules_free(KernelDnsRules *rules);

// The path of a setting that names a rules file ("rules:FILE"), which the launcher reads and
// hands kernel_dns_rules_parse; NULL for a setting that is the rules themselves.
const char *kernel_dns_rules_file(const char *setting);
// What a rules file may be: the launcher reads at most one byte more than KERNEL_DNS_RULES_FILE_MAX
// of it and asks what is wrong with the `size` bytes it read. NULL for a file of rules.
enum { KERNEL_DNS_RULES_FILE_MAX = 1 << 20 };
const char *kernel_dns_rules_file_wrong(const char *text, size_t size);

// The first rule that matches `query` (its name in any case, its type), or NULL.
const KernelDnsRule *kernel_dns_match(const KernelDnsRules *rules, const KernelDnsQuery *query);

// ---- The chain applied to a query message -----------------------------------------------------------

typedef enum {
    KERNEL_DNS_REPLY,   // reply[0..size) is the response to give the guest
    KERNEL_DNS_SEND,    // the query goes to `server`, `via`, over `transport`
    KERNEL_DNS_PASS,    // the query goes on as it is, as any datagram the egress handler routes
    KERNEL_DNS_DROP,    // not a query: nothing is sent and nothing comes back
} KernelDnsAction;

enum { KERNEL_DNS_CHAIN_MAX = 8 }; // the most rewrites to another name a query goes through

typedef struct {
    KernelDnsAction action;
    size_t size;               // REPLY
    KernelNetEndpoint server;  // SEND
    uint8_t via, transport;    // SEND
    // What was decided, for the egress handler's audit: the query, the last rule that matched
    // (NULL: none), and its decision.
    KernelDnsQuery query;
    const KernelDnsRule *rule;
    KernelDnsDecision decision;
} KernelDnsOutcome;

// Applies `rules` to the query message[0..size) sent to `server` over `transport` (a UDP
// datagram, or one framed message of a TCP connection). A REPLY to a UDP query fits the client's
// UDP size (truncated otherwise, so that it asks again over TCP).
void kernel_dns_resolve(const KernelDnsRules *rules, const KernelDnsContext *context, const uint8_t *message,
                        size_t size, const KernelNetEndpoint *server, KernelEgressTransport transport,
                        uint8_t *reply, size_t capacity, KernelDnsOutcome *outcome);

#endif
