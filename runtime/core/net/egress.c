// The egress handler's shared parts and the configured handler (egress.h).

#include "egress.h"
#include "dns.h"
#include "../linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

KernelNetAddress kernel_net_endpoint_address(const KernelNetEndpoint *endpoint) {
    KernelNetAddress address = {{0}};
    if (endpoint->family == KERNEL_NET_INET) address = kernel_net_ipv4(endpoint->address);
    else if (endpoint->family == KERNEL_NET_INET6) memcpy(address.bytes, endpoint->address, 16);
    return address;
}

KernelNetEndpoint kernel_net_endpoint_at(const KernelNetAddress *address, uint16_t port) {
    KernelNetEndpoint endpoint = {.family = KERNEL_NET_INET6, .port = port};
    if (kernel_net_is_ipv4(address)) {
        endpoint.family = KERNEL_NET_INET;
        memcpy(endpoint.address, address->bytes + 12, 4);
    } else {
        memcpy(endpoint.address, address->bytes, 16);
    }
    return endpoint;
}

int kernel_net_is_local(const KernelNetEndpoint *endpoint) {
    if (endpoint->family != KERNEL_NET_INET && endpoint->family != KERNEL_NET_INET6) return 0;
    KernelNetAddress address = kernel_net_endpoint_address(endpoint);
    return kernel_net_classify(&address) != KERNEL_NET_OUTSIDE;
}

size_t kernel_net_format(const KernelNetEndpoint *endpoint, char *out, size_t capacity) {
    const uint8_t *a = endpoint->address;
    int length;
    if (endpoint->family == KERNEL_NET_INET) {
        length = snprintf(out, capacity, "%u.%u.%u.%u:%u", a[0], a[1], a[2], a[3], endpoint->port);
    } else if (endpoint->family == KERNEL_NET_INET6) {
        char text[48];
        size_t at = 0;
        for (int group = 0; group < 8; ++group)
            at += (size_t)snprintf(text + at, sizeof(text) - at, group ? ":%x" : "%x",
                                   (unsigned)(a[2 * group] << 8 | a[2 * group + 1]));
        length = snprintf(out, capacity, "[%s]:%u", text, endpoint->port);
    } else {
        length = snprintf(out, capacity, "%s:%u", endpoint->name, endpoint->port);
    }
    return length < 0 ? 0 : (size_t)length;
}

// ---- Addresses in text ----------------------------------------------------------------------------

static int hex_digit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int parse_ipv4(const char *text, size_t length, uint8_t out[4]) {
    unsigned part = 0, value = 0, digits = 0;
    for (size_t i = 0; i <= length; ++i) {
        if (i == length || text[i] == '.') {
            if (!digits || part > 3) return -1;
            out[part++] = (uint8_t)value;
            value = digits = 0;
        } else if (text[i] >= '0' && text[i] <= '9' && digits < 3) {
            value = value * 10 + (unsigned)(text[i] - '0');
            if (value > 255) return -1;
            ++digits;
        } else {
            return -1;
        }
    }
    return part == 4 ? 0 : -1;
}

// An IPv6 address in RFC 4291 text form, with at most one "::" and no embedded IPv4 part.
static int parse_ipv6(const char *text, size_t length, uint8_t out[16]) {
    uint16_t groups[8];
    int count = 0, gap = -1;
    size_t i = 0;
    if (length >= 2 && text[0] == ':' && text[1] == ':') {
        gap = 0;
        i = 2;
    }
    while (i < length) {
        unsigned value = 0, digits = 0;
        while (i < length && hex_digit(text[i]) >= 0 && digits < 4) {
            value = value << 4 | (unsigned)hex_digit(text[i++]);
            ++digits;
        }
        if (!digits || count == 8) return -1;
        groups[count++] = (uint16_t)value;
        if (i == length) break;
        if (text[i++] != ':') return -1;
        if (i < length && text[i] == ':') {
            if (gap >= 0) return -1;
            gap = count;
            ++i;
        } else if (i == length) {
            return -1;
        }
    }
    if (gap < 0 ? count != 8 : count > 7) return -1;
    memset(out, 0, 16);
    int tail = gap < 0 ? 0 : count - gap;
    for (int g = 0; g < count; ++g) {
        int slot = gap < 0 || g < gap ? g : 8 - tail + (g - gap);
        out[2 * slot] = (uint8_t)(groups[g] >> 8);
        out[2 * slot + 1] = (uint8_t)groups[g];
    }
    return 0;
}

int kernel_net_parse_address(const char *text, size_t length, KernelNetAddress *address) {
    uint8_t ipv4[4];
    if (!parse_ipv4(text, length, ipv4)) {
        *address = kernel_net_ipv4(ipv4);
        return 0;
    }
    return parse_ipv6(text, length, address->bytes) || kernel_net_is_ipv4(address) ? -1 : 0;
}

static int parse_port(const char *text, size_t length, uint16_t *port) {
    unsigned long value = 0;
    if (!length) return -1;
    for (size_t i = 0; i < length; ++i) {
        if (text[i] < '0' || text[i] > '9') return -1;
        value = value * 10 + (unsigned long)(text[i] - '0');
        if (value > 65535) return -1;
    }
    *port = (uint16_t)value;
    return value ? 0 : -1;
}

int kernel_net_parse_endpoint(const char *text, size_t length, uint16_t default_port, KernelNetEndpoint *endpoint) {
    *endpoint = (KernelNetEndpoint){.port = default_port};
    const char *host = text, *port = NULL, *end = text + length;
    size_t host_length;
    if (length && text[0] == '[') {
        const char *close = memchr(text, ']', length);
        if (!close || (close + 1 < end && close[1] != ':')) return -1;
        ++host;
        host_length = (size_t)(close - host);
        if (close + 1 < end) port = close + 2;
        if (parse_ipv6(host, host_length, endpoint->address)) return -1;
        endpoint->family = KERNEL_NET_INET6;
    } else {
        const char *colon = memchr(text, ':', length);
        host_length = colon ? (size_t)(colon - text) : length;
        if (colon) port = colon + 1;
        if (parse_ipv4(host, host_length, endpoint->address)) return -1;
        endpoint->family = KERNEL_NET_INET;
    }
    if (port) return parse_port(port, (size_t)(end - port), &endpoint->port);
    return default_port ? 0 : -1;
}

// ---- The configured handler -----------------------------------------------------------------------

static const char *const action_names[] = {"direct", "proxy", "refuse"};

static void audit(const KernelEgressConfig *config, const KernelEgressAuditEvent *event) {
    if (config->audit.record) config->audit.record(config->audit.context, event);
}

// Where the configured action sends `destination`, which may stand for a name; audited when `audited`.
static void route_of(const KernelEgressConfig *config, KernelEgressTransport transport, KernelNetEndpoint *destination,
                     KernelEgressRoute *route, int audited) {
    const KernelNetEndpoint asked = *destination;
    *route = (KernelEgressRoute){.action = config->action, .error = config->error, .proxy = &config->proxy};
    // An HTTP proxy carries TCP connections only: UDP has no route outside through it. Nor through
    // a Wisp relay, whose UDP streams the host does not open (refactor/40-wisp.md).
    if (route->action == KERNEL_EGRESS_PROXY && config->proxy.kind != KERNEL_PROXY_SOCKS5 &&
        transport == KERNEL_EGRESS_DATAGRAM)
        *route = (KernelEgressRoute){.action = KERNEL_EGRESS_REFUSE, .error = LINUX_ENETUNREACH};
    KernelDnsMapping mapping = {.address = kernel_net_endpoint_address(destination)};
    int64_t found = config->dns_map && destination->family != KERNEL_NET_NAME
                        ? config->dns_map->apply(config->dns_map, KERNEL_DNS_MAP_FIND, &mapping)
                        : -LINUX_EADDRNOTAVAIL;
    if (!found) {
        // A fake address: the proxy is asked for the name it stands for, and resolves it.
        *destination = (KernelNetEndpoint){.family = KERNEL_NET_NAME, .port = asked.port};
        memcpy(destination->name, mapping.name, sizeof(mapping.name));
    } else if (found == -LINUX_ENOENT) {
        // An address of the pool that stands for no name (any more): it leads nowhere.
        *route = (KernelEgressRoute){.action = KERNEL_EGRESS_REFUSE, .error = LINUX_EHOSTUNREACH};
    }
    if (audited)
        audit(config, &(KernelEgressAuditEvent){
                      .kind = KERNEL_EGRESS_AUDIT_ROUTE, .transport = transport, .name = found ? NULL : mapping.name,
                      .decision = action_names[route->action], .destination = &asked, .mapped = destination});
}

static void configured_route(const KernelEgress *egress, KernelEgressTransport transport,
                             KernelNetEndpoint *destination, KernelEgressRoute *route) {
    route_of((const KernelEgressConfig *)egress, transport, destination, route, 1);
}

static uint32_t cache_limit(const KernelEgressConfig *config) {
    return config->dns && config->dns_cache ? config->dns->cache_entries : 0;
}

// The answer cache's part in a query that goes to `upstream` along a route of `path` (a
// KernelEgressAction), over TCP when `stream`: a hit becomes the answer (cut to a UDP client's
// size when the guest asked over UDP). Returns the cache's KERNEL_DNS_CACHE_* result.
static int64_t cache_lookup(const KernelEgressConfig *config, const uint8_t *query, size_t size,
                            const KernelNetEndpoint *upstream, unsigned path, int stream,
                            KernelEgressTransport asked, const KernelDnsQuery *parsed, KernelEgressDns *dns) {
    KernelDnsCacheKey key;
    if (!cache_limit(config) || (path != KERNEL_EGRESS_DIRECT && path != KERNEL_EGRESS_PROXY) ||
        kernel_dns_cache_key(query, size, upstream, (uint8_t)path, &key))
        return KERNEL_DNS_CACHE_MISS;
    KernelDnsCacheRequest request = {.key = &key, .now = dns->now, .limit = cache_limit(config), .id = parsed->id,
                                     .waitable = (uint8_t)stream, .claim = !dns->alone, .query = query,
                                     .query_size = size, .reply = dns->answer, .capacity = dns->capacity};
    int64_t found = config->dns_cache->apply(config->dns_cache, KERNEL_DNS_CACHE_LOOKUP, &request);
    if (found == KERNEL_DNS_CACHE_BUSY && dns->alone) return KERNEL_DNS_CACHE_MISS;
    if (found == KERNEL_DNS_CACHE_HIT) {
        dns->size = asked == KERNEL_EGRESS_DATAGRAM ? kernel_dns_truncate(dns->answer, request.size, parsed->udp_size)
                                                    : request.size;
        if (!dns->size) return KERNEL_DNS_CACHE_MISS;
    }
    return found;
}

// The DNS hook: the rules decide, and what they decide becomes where the query goes.
static int configured_dns(const KernelEgress *egress, const uint8_t *query, size_t size, KernelEgressDns *dns) {
    const KernelEgressConfig *config = (const KernelEgressConfig *)egress;
    if (!config->dns) return KERNEL_EGRESS_DNS_PASS;
    const KernelNetEndpoint asked = dns->server;
    const KernelEgressTransport asked_transport = dns->transport;
    const KernelDnsContext context = {.map = config->dns_map};
    KernelDnsOutcome outcome;
    kernel_dns_resolve(config->dns, &context, query, size, &dns->server, dns->transport, dns->answer, dns->capacity,
                       &outcome);
    int verdict = KERNEL_EGRESS_DNS_PASS;
    switch (outcome.action) {
    case KERNEL_DNS_REPLY:
        dns->size = outcome.size;
        verdict = KERNEL_EGRESS_DNS_ANSWER;
        break;
    case KERNEL_DNS_DROP: verdict = KERNEL_EGRESS_DNS_DROP; break;
    case KERNEL_DNS_PASS: break;
    case KERNEL_DNS_SEND:
        dns->server = outcome.server;
        dns->transport = outcome.transport;
        if (outcome.via == KERNEL_DNS_VIA_PROXY)
            dns->route = (KernelEgressRoute){.action = KERNEL_EGRESS_PROXY, .proxy = &config->proxy};
        else if (outcome.via == KERNEL_DNS_VIA_DIRECT)
            dns->route = (KernelEgressRoute){.action = KERNEL_EGRESS_DIRECT};
        else
            configured_route(egress, dns->transport, &dns->server, &dns->route);
        verdict = KERNEL_EGRESS_DNS_FORWARD;
        break;
    }
    // The answer cache: for what goes to a name server outside, along a route.
    dns->cache = KERNEL_EGRESS_DNS_UNCACHED;
    int64_t cached = KERNEL_DNS_CACHE_MISS;
    if (verdict == KERNEL_EGRESS_DNS_FORWARD) {
        cached = cache_lookup(config, query, size, &dns->server, dns->route.action,
                              dns->transport == KERNEL_EGRESS_STREAM, asked_transport, &outcome.query, dns);
    } else if (verdict == KERNEL_EGRESS_DNS_PASS && cache_limit(config) && outcome.query.has_question &&
               !kernel_net_is_local(&asked)) {
        KernelNetEndpoint upstream = asked;
        KernelEgressRoute route;
        route_of(config, asked_transport, &upstream, &route, 0);
        cached = cache_lookup(config, query, size, &upstream, route.action, asked_transport == KERNEL_EGRESS_STREAM,
                              asked_transport, &outcome.query, dns);
    }
    switch (cached) {
    case KERNEL_DNS_CACHE_HIT:
        dns->cache = KERNEL_EGRESS_DNS_CACHE_HIT;
        dns->server = asked;
        dns->transport = asked_transport;
        verdict = KERNEL_EGRESS_DNS_ANSWER;
        break;
    case KERNEL_DNS_CACHE_CLAIMED: dns->cache = KERNEL_EGRESS_DNS_CACHE_CLAIMED; break;
    case KERNEL_DNS_CACHE_BUSY:
        if (dns->transport == KERNEL_EGRESS_STREAM || asked_transport == KERNEL_EGRESS_STREAM)
            dns->cache = KERNEL_EGRESS_DNS_CACHE_BUSY;
        break;
    }
    if (outcome.query.has_question && !dns->retry) {
        const KernelEgressAuditEvent event = {
            .kind = KERNEL_EGRESS_AUDIT_DNS, .transport = dns->transport, .name = outcome.query.name,
            .type = outcome.query.type, .decision = outcome.rule ? outcome.rule->strategy->keyword : "",
            .destination = &asked,
            .mapped = verdict == KERNEL_EGRESS_DNS_FORWARD ? &dns->server : NULL,
            .addresses = outcome.action == KERNEL_DNS_REPLY ? outcome.decision.addresses : NULL,
            .address_count = outcome.action == KERNEL_DNS_REPLY ? outcome.decision.address_count : 0,
            .cached = cached == KERNEL_DNS_CACHE_HIT};
        audit(config, &event);
    }
    return verdict;
}

// A reply for the answer cache (KernelEgress.dns_reply).
static int configured_dns_reply(const KernelEgress *egress, const uint8_t *query, size_t query_size,
                                const KernelEgressDns *dns, const uint8_t *reply, size_t size) {
    const KernelEgressConfig *config = (const KernelEgressConfig *)egress;
    KernelDnsCacheKey key;
    KernelDnsCacheRequest request = {.key = &key, .now = dns->now, .limit = cache_limit(config),
                                     .reply = (uint8_t *)reply, .size = size};
    if (!request.limit) return 0;
    if (query) { // an exchange of the kernel's own
        if (query_size < 2 || kernel_dns_cache_key(query, query_size, &dns->server, (uint8_t)dns->route.action, &key))
            return 0;
        request.id = (uint16_t)(query[0] << 8 | query[1]);
        request.trusted = 1;
        if (!size) return (int)config->dns_cache->apply(config->dns_cache, KERNEL_DNS_CACHE_ABANDON, &request);
    } else if (size < 2 || kernel_dns_cache_reply_key(reply, size, &dns->server, &key)) {
        return 0;
    } else {
        request.id = (uint16_t)(reply[0] << 8 | reply[1]);
    }
    return (int)config->dns_cache->apply(config->dns_cache, KERNEL_DNS_CACHE_STORE, &request);
}

const KernelEgress *kernel_egress_of(const KernelEgressConfig *config) {
    return config->action == KERNEL_EGRESS_DIRECT && !config->dns && !config->audit.record ? NULL : &config->egress;
}

void kernel_egress_release(KernelEgressConfig *config) {
    if (config->dns) kernel_dns_rules_free(config->dns);
    free(config->dns);
    config->dns = NULL;
}

// Through a proxy the guest's names are the proxy's to resolve: UDP may have no way through it
// (HTTP's CONNECT), and a name server the guest reaches through it would see the instance's
// queries from the proxy's network anyway. So unless the launcher says otherwise, the guest's
// queries are answered with fake-ip addresses, which the proxy is asked for by name, and
// localhost stays the guest's own.
static const char proxied_default_rules[] = "localhost answer:127.0.0.1,::1; fake-ip";
// Through a Wisp relay (the WebAssembly host's way out) the guest sees real addresses: its queries
// go to a public name server over a TCP stream of the relay (refactor/40-wisp.md, section 4). AAAA
// queries have no records: Wisp v1 cannot say whether the relay reaches IPv6 addresses, and the
// Cloudflare relay reaches none, so the guest resolves and connects as on a host without an IPv6
// route; a relay with IPv6 is told so with --dns.
static const char relayed_default_rules[] =
    "localhost answer:127.0.0.1,::1; type=AAAA nodata; remote:8.8.8.8/tcp";

int kernel_egress_reaches_outside(const KernelEgressConfig *config) {
    return config->action != KERNEL_EGRESS_REFUSE;
}

const char *kernel_egress_set_dns(KernelEgressConfig *config, const char *text, unsigned *line) {
    kernel_egress_release(config);
    *line = 0;
    if (!text && config->action == KERNEL_EGRESS_PROXY)
        text = config->proxy.kind == KERNEL_PROXY_WISP ? relayed_default_rules : proxied_default_rules;
    if (!text || !*text) return NULL;
    KernelDnsRules *rules = malloc(sizeof(*rules));
    if (!rules) return "out of memory";
    const char *message = kernel_dns_rules_parse(text, rules, line);
    int proxied = config->action == KERNEL_EGRESS_PROXY;
    // remote's queries go through the proxy: a SOCKS5 server's UDP ASSOCIATE or CONNECT, or a Wisp
    // relay's TCP stream (its UDP streams are not used: refactor/40-wisp.md, section 5).
    int carried = proxied && (config->proxy.kind == KERNEL_PROXY_SOCKS5 ||
                              (config->proxy.kind == KERNEL_PROXY_WISP && !(rules->needs_proxy & KERNEL_DNS_PROXY_DATAGRAM)));
    if (!message && ((rules->needs_map && !proxied) || (rules->needs_proxy && !carried))) {
        message = rules->needs_map && !proxied ? "fake-ip needs egress through a proxy, which resolves the names"
                  : proxied && config->proxy.kind == KERNEL_PROXY_WISP ? "remote through a Wisp relay needs /tcp (remote:SERVER/tcp)"
                                                                         : "remote needs egress through a SOCKS5 server or a Wisp relay";
        *line = 0;
        kernel_dns_rules_free(rules);
    }
    if (message) {
        free(rules);
        return message;
    }
    config->dns = rules;
    return NULL;
}

const char *kernel_egress_attach(KernelEgressConfig *config, const KernelDnsMapAccess *map,
                                 const KernelDnsCacheAccess *cache) {
    config->dns_map = map;
    config->dns_cache = cache;
    if (!config->audit.record) config->audit = kernel_egress_trace_audit();
    if (!config->dns || !config->dns->needs_map) return NULL;
    if (!map) return "fake-ip needs the instance's name table, which this worker does not have";
    KernelDnsMapping mapping = {0};
    memcpy(mapping.pools, config->dns->pools, sizeof(mapping.pools));
    return map->apply(map, KERNEL_DNS_MAP_CONFIGURE, &mapping) ? "the instance's fake-ip table has other pools" : NULL;
}

// Copies text[0..length) to out (capacity 256) with its %XX escapes decoded: 1..255 bytes, no NUL.
static const char *decode_credential(const char *text, size_t length, char out[256]) {
    size_t size = 0;
    for (size_t i = 0; i < length; ++i) {
        int c = (unsigned char)text[i];
        if (c == '%') {
            int h = i + 2 < length ? hex_digit(text[i + 1]) : -1, l = i + 2 < length ? hex_digit(text[i + 2]) : -1;
            if (h < 0 || l < 0) return "a % escape needs two hex digits";
            c = h << 4 | l;
            i += 2;
        }
        if (!c) return "credentials cannot contain NUL";
        if (size == 255) return "a proxy username or password is at most 255 bytes";
        out[size++] = (char)c;
    }
    out[size] = 0;
    return size ? NULL : "a proxy username or password cannot be empty";
}

// A Wisp relay's URL (refactor/40-wisp.md): ws:// or wss://, a host, and what follows as it is,
// which only the host reads. Credentials before the host are refused: a WebSocket has no place for
// them (a page's cannot send them), so a relay's token goes in the URL's query.
static const char *parse_relay(const char *spec, KernelEgressProxy *proxy) {
    size_t length = strlen(spec);
    const char *host = spec + (spec[2] == 's' ? 6 : 5);
    if (length >= sizeof(proxy->relay)) return "a relay's URL is at most 1023 bytes";
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)spec[i] <= ' ' || spec[i] == 0x7f) return "a relay's URL has no spaces or control characters";
    size_t authority = strcspn(host, "/?#");
    if (!authority || host[0] == ':') return "a relay's URL names its host: ws://HOST[:PORT]/PATH or wss://...";
    if (memchr(host, '@', authority)) return "a relay's URL has no USER@: put a token in its query";
    memcpy(proxy->relay, spec, length + 1);
    proxy->kind = KERNEL_PROXY_WISP;
    return NULL;
}

const char *kernel_egress_parse(const char *spec, KernelEgressConfig *config) {
    *config = (KernelEgressConfig){.egress = {.route = configured_route, .dns_query = configured_dns,
                                              .dns_reply = configured_dns_reply},
                                   .action = KERNEL_EGRESS_DIRECT};
    if (!spec || !*spec || !strcmp(spec, "direct")) return NULL;
    if (!strcmp(spec, "deny")) {
        config->action = KERNEL_EGRESS_REFUSE;
        config->error = LINUX_ENETUNREACH;
        return NULL;
    }
    if (!strncmp(spec, "ws://", 5) || !strncmp(spec, "wss://", 6)) {
        const char *message = parse_relay(spec, &config->proxy);
        if (!message) config->action = KERNEL_EGRESS_PROXY;
        return message;
    }
    static const struct {
        const char *scheme;
        uint8_t kind;
    } schemes[] = {{"socks5://", KERNEL_PROXY_SOCKS5}, {"http://", KERNEL_PROXY_HTTP}};
    const char *authority = NULL;
    for (size_t i = 0; i < sizeof(schemes) / sizeof(schemes[0]) && !authority; ++i) {
        size_t length = strlen(schemes[i].scheme);
        if (!strncmp(spec, schemes[i].scheme, length)) {
            authority = spec + length;
            config->proxy.kind = schemes[i].kind;
        }
    }
    if (!authority)
        return "egress must be direct, deny, socks5://[USER[:PASSWORD]@]HOST:PORT, http://[USER[:PASSWORD]@]HOST:PORT, "
               "or a Wisp relay's ws://HOST[:PORT]/PATH or wss://HOST[:PORT]/PATH";
    const char *at = strrchr(authority, '@');
    KernelEgressProxy *proxy = &config->proxy;
    if (at) {
        const char *colon = memchr(authority, ':', (size_t)(at - authority));
        const char *user_end = colon ? colon : at;
        const char *message = decode_credential(authority, (size_t)(user_end - authority), proxy->username);
        if (!message && colon) message = decode_credential(colon + 1, (size_t)(at - colon - 1), proxy->password);
        if (message) return message;
        authority = at + 1;
    }
    size_t length = strlen(authority);
    if (length && authority[length - 1] == '/') --length; // a URL's root, as proxy settings often end
    if (kernel_net_parse_endpoint(authority, length, 0, &proxy->server))
        return "the proxy must be IPV4:PORT or [IPV6]:PORT, with a port of 1..65535";
    config->action = KERNEL_EGRESS_PROXY;
    return NULL;
}

void kernel_egress_forget_credentials(KernelEgressConfig *config) {
    volatile char *bytes[] = {config->proxy.username, config->proxy.password};
    for (size_t i = 0; i < 2; ++i)
        for (size_t j = 0; j < sizeof(config->proxy.username); ++j) bytes[i][j] = 0;
}

void kernel_egress_strip_credentials(char *spec) {
    char *authority = spec ? strstr(spec, "://") : NULL;
    if (!authority) return;
    authority += 3;
    char *at = strrchr(authority, '@');
    if (!at) return;
    size_t removed = (size_t)(at + 1 - authority), rest = strlen(at + 1);
    memmove(authority, at + 1, rest + 1);
    for (volatile char *tail = authority + rest + 1; removed; --removed) *tail++ = 0;
}
