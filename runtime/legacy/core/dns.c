#define _DARWIN_C_SOURCE
#ifdef __linux__
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "dns.h"
#include "egress.h"
#include "errno_map.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET DnsSocket;
typedef int DnsLength;
#define DNS_INVALID INVALID_SOCKET
#define dns_close closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
typedef int DnsSocket;
typedef socklen_t DnsLength;
#define DNS_INVALID (-1)
#define dns_close close
#endif

#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static uint16_t resolver_port;

uint16_t vmia_dns_port(void) { return resolver_port; }
void vmia_dns_set_port(uint16_t port) { resolver_port = port; }

int vmia_dns_use_port(const char *text) {
    if (!text) return 0;
    char *end;
    unsigned long port = strtoul(text, &end, 10);
    if (*end || port == 0 || port > UINT16_MAX) return EINVAL;
    vmia_dns_set_port((uint16_t)port);
    return 0;
}

static unsigned char *address_bytes(struct sockaddr *address, size_t size, uint16_t **port) {
    if (!address || size < offsetof(struct sockaddr, sa_data)) return NULL;
    if (address->sa_family == AF_INET && size >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in *in = (void *)address;
        *port = &in->sin_port;
        return (unsigned char *)&in->sin_addr;
    }
    if (address->sa_family == AF_INET6 && size >= sizeof(struct sockaddr_in6)) {
        struct sockaddr_in6 *in = (void *)address;
        *port = &in->sin6_port;
        if (IN6_IS_ADDR_V4MAPPED(&in->sin6_addr)) return in->sin6_addr.s6_addr + 12;
    }
    return NULL;
}

int vmia_dns_route(struct sockaddr *address, size_t size) {
    if (!resolver_port) return 0;
    uint16_t *port = NULL;
    unsigned char *bytes = address_bytes(address, size, &port);
    if (!port || (ntohs(*port) != 53 && ntohs(*port) != 853)) return 0;
    static const unsigned char stub[] = {127, 0, 0, 53};
    if (!bytes || memcmp(bytes, stub, sizeof(stub)) || ntohs(*port) != 53) return -LINUX_EACCES;
    bytes[3] = 1;
    *port = htons(resolver_port);
    return 0;
}

void vmia_dns_peer(struct sockaddr *address, size_t size) {
    if (!resolver_port) return;
    uint16_t *port = NULL;
    unsigned char *bytes = address_bytes(address, size, &port);
    static const unsigned char loopback[] = {127, 0, 0, 1};
    if (bytes && ntohs(*port) == resolver_port && !memcmp(bytes, loopback, sizeof(loopback))) {
        bytes[3] = 53;
        *port = htons(53);
    }
}

static int start_dns(VmiaDns **service, const char *proxy);

int vmia_network_start(VmiaDns **service) {
    int error = vmia_egress_configure(getenv(VMIA_PROXY_ENV));
    if (error) return error;
    const char *proxy = vmia_egress_proxy();
    return start_dns(service, proxy ? proxy : getenv(VMIA_DNS_PROXY_ENV));
}

#ifndef VMIA_DOH
static int start_dns(VmiaDns **service, const char *proxy) {
    *service = NULL;
    return proxy ? ENOTSUP : 0;
}
void vmia_dns_stop(VmiaDns *service) { (void)service; }
#else
#include <curl/curl.h>

enum {
    DNS_MAX = 65535, DNS_TIMEOUT_MS = 2200, DNS_HEADER = 12,
    DNS_CACHE_SLOTS = 256, DNS_CACHE_REPLY_MAX = 4096,
    DNS_QUESTION_MAX = DNS_HEADER + 255 + 4, DNS_OPT_SIZE = 11,
    DNS_CACHE_QUERY_MAX = DNS_QUESTION_MAX + DNS_OPT_SIZE,
    DNS_SOA = 6, DNS_SIG = 24, DNS_OPT = 41, DNS_TKEY = 249, DNS_TSIG = 250,
};

typedef struct {
    uint64_t stored_ms;
    uint32_t ttl;
    uint16_t query_size, reply_size;
    unsigned char packets[];
} DnsCacheEntry;

typedef struct {
    DnsCacheEntry *entries[DNS_CACHE_SLOTS];
} DnsCache;

struct VmiaDns {
    DnsSocket udp, tcp;
    uint16_t port;
    const char *proxy;
    const char *endpoint;
    const char *ca_file;
#ifdef _WIN32
    HANDLE thread;
    _Atomic int stopping;
#else
    pid_t pid;
    int lifetime;
#endif
};

static const char *numeric_authority(const char *host, int require_port) {
    int ipv6 = *host == '[';
    if (ipv6) ++host;
    const char *end = ipv6 ? strchr(host, ']') : host + strcspn(host, ":/");
    char name[INET6_ADDRSTRLEN];
    if (!end || end == host || (size_t)(end - host) >= sizeof(name)) return NULL;
    memcpy(name, host, (size_t)(end - host));
    name[end - host] = 0;
    unsigned char numeric[16];
    if (inet_pton(ipv6 ? AF_INET6 : AF_INET, name, numeric) != 1) return NULL;
    const char *port = end + ipv6;
    if (*port != ':') return require_port ? NULL : port;
    ++port;
    if (*port < '0' || *port > '9') return NULL;
    char *rest;
    unsigned long value = strtoul(port, &rest, 10);
    return value && value <= UINT16_MAX ? rest : NULL;
}

static int numeric_proxy(const char *proxy) {
    const char *host;
    if (!strncmp(proxy, "http://", 7)) host = proxy + 7;
    else if (!strncmp(proxy, "socks5h://", 10)) host = proxy + 10;
    else return 0;
    const char *rest = numeric_authority(host, 1);
    return rest && !*rest;
}

static int numeric_endpoint(const char *endpoint) {
    if (strncmp(endpoint, "https://", 8)) return 0;
    const char *path = numeric_authority(endpoint + 8, 0);
    return path && *path == '/' && !strpbrk(path, "?#\\\r\n\t ");
}

typedef struct {
    unsigned char *bytes;
    size_t size;
    uint32_t age, max_age;
} DnsBody;

static size_t dns_body(char *bytes, size_t unit, size_t count, void *context) {
    DnsBody *body = context;
    if (unit && count > (DNS_MAX - body->size) / unit) return 0;
    size_t length = unit * count;
    memcpy(body->bytes + body->size, bytes, length);
    body->size += length;
    return length;
}

static unsigned char ascii_lower(unsigned char byte) {
    return byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte;
}

static int header_prefix(const char *line, size_t length, const char *prefix) {
    for (; *prefix; ++prefix, ++line, --length)
        if (!length || ascii_lower((unsigned char)*line) != (unsigned char)*prefix) return 0;
    return 1;
}

static uint32_t header_seconds(const char *at, const char *end, uint32_t fallback) {
    while (at < end && (*at == ' ' || *at == '\t')) ++at;
    int quoted = at < end && *at == '"';
    at += quoted;
    if (at == end || *at < '0' || *at > '9') return fallback;
    uint64_t seconds = 0;
    while (at < end && *at >= '0' && *at <= '9') {
        seconds = seconds * 10 + (unsigned)(*at++ - '0');
        if (seconds > UINT32_MAX) return UINT32_MAX;
    }
    if (quoted && (at == end || *at++ != '"')) return fallback;
    while (at < end && (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n')) ++at;
    return at == end ? (uint32_t)seconds : fallback;
}

static size_t dns_headers(char *line, size_t unit, size_t count, void *context) {
    DnsBody *body = context;
    size_t length = unit * count;
    const char *end = line + length;
    if (header_prefix(line, length, "http/")) {
        body->age = 0;
        body->max_age = UINT32_MAX;
    } else if (header_prefix(line, length, "age:")) {
        uint32_t age = header_seconds(line + 4, end, UINT32_MAX);
        if (age > body->age) body->age = age;
    } else if (header_prefix(line, length, "cache-control:")) {
        const char *at = line + 14;
        while (at < end) {
            while (at < end && (*at == ' ' || *at == '\t')) ++at;
            const char *next = memchr(at, ',', (size_t)(end - at));
            if (!next) next = end;
            size_t size = (size_t)(next - at);
            if (header_prefix(at, size, "no-store") || header_prefix(at, size, "no-cache")) body->max_age = 0;
            if (header_prefix(at, size, "max-age=")) {
                uint32_t age = header_seconds(at + 8, next, 0);
                if (age < body->max_age) body->max_age = age;
            }
            at = next < end ? next + 1 : end;
        }
    }
    return length;
}

static size_t question_end(const unsigned char *query, size_t size) {
    if (size < 17 || (query[2] & 0xf8) || query[4] || query[5] != 1) return 0;
    size_t n = 12;
    while (n < size && query[n] && query[n] <= 63) {
        n += 1 + query[n];
        if (n > 267) return 0;
    }
    return n <= size - 5 && !query[n] ? n + 5 : 0;
}

static uint16_t dns_u16(const unsigned char *at) {
    return (uint16_t)(at[0] << 8 | at[1]);
}

static uint32_t dns_u32(const unsigned char *at) {
    return (uint32_t)dns_u16(at) << 16 | dns_u16(at + 2);
}

static void dns_put_u32(unsigned char *at, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) at[i] = (unsigned char)(value >> (24 - 8 * i));
}

static uint64_t dns_now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec now;
#ifdef CLOCK_BOOTTIME
    clock_gettime(CLOCK_BOOTTIME, &now);
#else
    clock_gettime(CLOCK_MONOTONIC, &now);
#endif
    return (uint64_t)now.tv_sec * 1000 + (unsigned long)now.tv_nsec / 1000000;
#endif
}

static DnsCacheEntry **cache_slot(DnsCache *cache, const unsigned char *query, size_t length, size_t question,
                                  unsigned char key[DNS_CACHE_QUERY_MAX]) {
    if (question > DNS_QUESTION_MAX || length > DNS_CACHE_QUERY_MAX || dns_u16(query + 6) || dns_u16(query + 8))
        return NULL;
    // Transaction-specific EDNS options and signed queries go straight upstream.
    unsigned additional = dns_u16(query + 10);
    if (additional ? additional != 1 || length != question + DNS_OPT_SIZE || query[question] ||
                     dns_u16(query + question + 1) != DNS_OPT || dns_u16(query + question + 9) : length != question)
        return NULL;
    memcpy(key, query, length);
    for (size_t at = DNS_HEADER; key[at];) {
        size_t label = key[at++];
        for (size_t end = at + label; at < end; ++at) key[at] = ascii_lower(key[at]);
    }
    uint32_t hash = 2166136261u;
    for (size_t i = 2; i < length; ++i) hash = (hash ^ key[i]) * 16777619u;
    return &cache->entries[hash % DNS_CACHE_SLOTS];
}

static int skip_name(const unsigned char *packet, size_t limit, size_t *offset) {
    while (*offset < limit) {
        size_t label = packet[(*offset)++];
        if (!label) return 1;
        if ((label & 0xc0) == 0xc0) {
            if (*offset == limit) break;
            size_t target = ((label & 0x3f) << 8) | packet[*offset];
            size_t pointer = *offset - 1;
            ++*offset;
            return target >= DNS_HEADER && target < pointer;
        }
        if (label > 63 || label > limit - *offset) break;
        *offset += label;
    }
    return 0;
}

static int reply_ttls(unsigned char *packet, size_t size, size_t question, uint64_t age,
                      int rewrite, uint32_t *lifetime) {
    unsigned code = packet[3] & 0xf;
    if ((packet[2] & 0x7a) || (code != 0 && code != 3)) return 0;
    unsigned wanted = dns_u16(packet + question - 4);
    unsigned answers = dns_u16(packet + 6);
    unsigned authority_end = answers + dns_u16(packet + 8);
    unsigned records = authority_end + dns_u16(packet + 10);
    int has_answer = 0, has_soa = 0, has_opt = 0, cacheable = 1;
    uint32_t shortest = UINT32_MAX;
    size_t at = question;
    for (unsigned i = 0; i < records; ++i) {
        size_t owner = at;
        if (!skip_name(packet, size, &at) || size - at < 10) return 0;
        unsigned type = dns_u16(packet + at);
        unsigned char *ttl_field = packet + at + 4;
        uint32_t ttl = dns_u32(ttl_field);
        size_t data = at + 10;
        at = data + dns_u16(packet + at + 8);
        if (at > size) return 0;
        if (type == DNS_OPT) {
            if (i < authority_end || packet[owner] || has_opt || ttl >> 16) return 0;
            has_opt = 1;
            if (at != data) cacheable = 0;
            continue;
        }
        if (type == DNS_TSIG || type == DNS_TKEY || (type == DNS_SIG && i >= authority_end)) return 0;
        if (i < answers && (wanted == type || wanted == 255) && code == 0) has_answer = 1;
        if (!has_answer && type == DNS_SOA && i >= answers && i < authority_end) {
            if (!skip_name(packet, at, &data) || !skip_name(packet, at, &data) || at - data != 20) return 0;
            uint32_t minimum = dns_u32(packet + at - 4);
            if (ttl > minimum) ttl = minimum;
            has_soa = 1;
        }
        ttl = ttl <= INT32_MAX && ttl > age ? ttl - (uint32_t)age : 0;
        if (rewrite) dns_put_u32(ttl_field, ttl);
        if (ttl < shortest) shortest = ttl;
    }
    if (at != size) return 0;
    *lifetime = cacheable && (has_answer || has_soa) && shortest != UINT32_MAX ? shortest : 0;
    return 1;
}

static uint32_t age_reply(unsigned char *packet, size_t size, size_t question, uint64_t age) {
    uint32_t ttl = 0;
    // Check the entire reply before altering any records, including SOA and authentication records.
    if (reply_ttls(packet, size, question, age, 0, &ttl)) reply_ttls(packet, size, question, age, 1, &ttl);
    return ttl;
}

static void cache_store(DnsCacheEntry **slot, const unsigned char *key, size_t length, const DnsBody *body,
                        uint32_t ttl) {
    if (!slot || !ttl || body->size > DNS_CACHE_REPLY_MAX || body->max_age <= body->age) return;
    DnsCacheEntry *entry = malloc(sizeof(*entry) + length + body->size);
    if (!entry) return;
    uint32_t http_ttl = body->max_age - body->age;
    *entry = (DnsCacheEntry){.stored_ms = dns_now_ms(), .ttl = ttl < http_ttl ? ttl : http_ttl,
                            .query_size = (uint16_t)length, .reply_size = (uint16_t)body->size};
    memcpy(entry->packets, key, length);
    memcpy(entry->packets + length, body->bytes, body->size);
    free(*slot);
    *slot = entry;
}

static size_t cache_read(DnsCacheEntry **slot, const unsigned char *key, size_t length, size_t question,
                         unsigned char *reply) {
    DnsCacheEntry *entry = slot ? *slot : NULL;
    if (!entry) return 0;
    uint64_t age = (dns_now_ms() - entry->stored_ms) / 1000;
    if (age >= entry->ttl) {
        free(entry);
        *slot = NULL;
        return 0;
    }
    if (length != entry->query_size || memcmp(entry->packets + 2, key + 2, length - 2)) return 0;
    memcpy(reply, entry->packets + length, entry->reply_size);
    return age_reply(reply, entry->reply_size, question, age) ? entry->reply_size : 0;
}

static size_t local_reply(const unsigned char *query, unsigned char *reply, size_t question,
                          unsigned char flags, unsigned char code) {
    memcpy(reply, query, question);
    reply[2] = 0x80 | (query[2] & 1) | flags;
    reply[3] = 0x80 | code;
    memset(reply + 6, 0, 6);
    return question;
}

static size_t client_reply(const unsigned char *query, unsigned char *reply, size_t question, size_t size, int udp) {
    if (udp && size > 512) return local_reply(query, reply, question, 2, 0);
    reply[0] = query[0];
    reply[1] = query[1];
    memcpy(reply + DNS_HEADER, query + DNS_HEADER, question - DNS_HEADER);
    return size;
}

static size_t resolve(CURL *curl, DnsCache *cache, const unsigned char *query, size_t length,
                      unsigned char *reply, int udp) {
    size_t question = question_end(query, length);
    if (!question) return 0;
    unsigned char key[DNS_CACHE_QUERY_MAX];
    DnsCacheEntry **slot = cache_slot(cache, query, length, question, key);
    size_t cached = cache_read(slot, key, length, question, reply);
    if (cached) return client_reply(query, reply, question, cached, udp);
    if (!curl) return local_reply(query, reply, question, 0, 2);
    unsigned char wire[DNS_MAX];
    memcpy(wire, query, length);
    wire[0] = wire[1] = 0;
    DnsBody body = {.bytes = reply, .max_age = UINT32_MAX};
    long status = 0;
    char *content = NULL;
    if (curl_easy_setopt(curl, CURLOPT_POSTFIELDS, wire) ||
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)length) ||
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body) ||
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &body) ||
        curl_easy_perform(curl) ||
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) ||
        curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content) ||
        status != 200 || !content || strcmp(content, "application/dns-message") ||
        body.size < question || reply[0] || reply[1] || !(reply[2] & 0x80) ||
        reply[4] || reply[5] != 1 || memcmp(reply + 12, query + 12, question - 12))
        return local_reply(query, reply, question, 0, 2);
    if (slot || body.age) {
        uint32_t ttl = age_reply(reply, body.size, question, body.age);
        cache_store(slot, key, length, &body, ttl);
    }
    return client_reply(query, reply, question, body.size, udp);
}

static int transfer(DnsSocket socket, unsigned char *bytes, size_t length, int writing) {
    size_t offset = 0;
    while (offset < length) {
        int n = writing ? send(socket, (const char *)bytes + offset, (int)(length - offset), 0) :
                          recv(socket, (char *)bytes + offset, (int)(length - offset), 0);
        if (n <= 0) return -1;
        offset += (size_t)n;
    }
    return 0;
}

static void serve_tcp(DnsSocket client, CURL *curl, DnsCache *cache, unsigned char *query, unsigned char *reply) {
#ifdef _WIN32
    DWORD timeout = DNS_TIMEOUT_MS;
#else
    struct timeval timeout = {DNS_TIMEOUT_MS / 1000, (DNS_TIMEOUT_MS % 1000) * 1000};
#endif
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
    unsigned char size[2];
    if (!transfer(client, size, sizeof(size), 0)) {
        unsigned length = ((unsigned)size[0] << 8) | size[1];
        if (!transfer(client, query, length, 0)) {
            size_t written = resolve(curl, cache, query, length, reply, 0);
            size[0] = (unsigned char)(written >> 8);
            size[1] = (unsigned char)written;
            if (written && !transfer(client, size, sizeof(size), 1)) transfer(client, reply, written, 1);
        }
    }
    dns_close(client);
}

static curl_socket_t dns_open_tunnel(void *data, curlsocktype purpose, struct curl_sockaddr *address) {
    (void)data;
    if (purpose != CURLSOCKTYPE_IPCXN) return CURL_SOCKET_BAD;
    uintptr_t handle = vmia_egress_open(&address->addr, address->addrlen, DNS_TIMEOUT_MS);
    return handle == UINTPTR_MAX ? CURL_SOCKET_BAD : (curl_socket_t)handle;
}

static int dns_tunnel_connected(void *data, curl_socket_t socket, curlsocktype purpose) {
    (void)data;
    (void)socket;
    (void)purpose;
    return CURL_SOCKOPT_ALREADY_CONNECTED;
}

static CURL *dns_transport(const VmiaDns *service, struct curl_slist **headers) {
    *headers = curl_slist_append(NULL, "Content-Type: application/dns-message");
    if (!*headers) return NULL;
    struct curl_slist *list = curl_slist_append(*headers, "Accept: application/dns-message");
    if (!list) return NULL;
    *headers = list;
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;
    int shared_egress = vmia_egress_proxy() != NULL;
    if (curl_easy_setopt(curl, CURLOPT_URL, service->endpoint) ||
        curl_easy_setopt(curl, CURLOPT_PROXY, shared_egress ? "" : service->proxy) ||
        (shared_egress && (curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, dns_open_tunnel) ||
                           curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, dns_tunnel_connected))) ||
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "") ||
        curl_easy_setopt(curl, CURLOPT_HTTPPROXYTUNNEL, 1L) ||
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L) ||
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L) ||
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L) ||
#ifdef _WIN32
        (!service->ca_file && curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, (long)CURLSSLOPT_NATIVE_CA)) ||
#endif
        (service->ca_file && curl_easy_setopt(curl, CURLOPT_CAINFO, service->ca_file)) ||
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) ||
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)DNS_TIMEOUT_MS) ||
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, *headers) ||
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, dns_body) ||
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, dns_headers)) {
        curl_easy_cleanup(curl);
        return NULL;
    }
    return curl;
}

static void serve(VmiaDns *service) {
    int initialized = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    struct curl_slist *headers = NULL;
    CURL *curl = initialized ? dns_transport(service, &headers) : NULL;
    DnsCache cache = {0};
    unsigned char query[DNS_MAX], reply[DNS_MAX];
    while (1) {
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(service->udp, &reads);
        FD_SET(service->tcp, &reads);
#ifdef _WIN32
        if (atomic_load(&service->stopping)) break;
        struct timeval interval = {0, 100000};
        int ready = select(0, &reads, NULL, NULL, &interval);
#else
        FD_SET(service->lifetime, &reads);
        int max = service->tcp > service->udp ? service->tcp : service->udp;
        if (service->lifetime > max) max = service->lifetime;
        int ready = select(max + 1, &reads, NULL, NULL, NULL);
        if (ready > 0 && FD_ISSET(service->lifetime, &reads)) break;
#endif
        if (ready < 0) break;
        if (!ready) continue;
        if (FD_ISSET(service->udp, &reads)) {
            struct sockaddr_in peer;
            DnsLength size = sizeof(peer);
            int length = recvfrom(service->udp, (char *)query, sizeof(query), 0, (struct sockaddr *)&peer, &size);
            if (length > 0) {
                size_t written = resolve(curl, &cache, query, (size_t)length, reply, 1);
                if (written) sendto(service->udp, (const char *)reply, (int)written, 0, (struct sockaddr *)&peer, size);
            }
        }
        if (FD_ISSET(service->tcp, &reads)) {
            DnsSocket client = accept(service->tcp, NULL, NULL);
            if (client != DNS_INVALID) serve_tcp(client, curl, &cache, query, reply);
        }
    }
    for (size_t i = 0; i < DNS_CACHE_SLOTS; ++i) free(cache.entries[i]);
    if (curl) curl_easy_cleanup(curl);
    if (headers) curl_slist_free_all(headers);
    if (initialized) curl_global_cleanup();
}

#ifdef _WIN32
static DWORD WINAPI dns_thread(void *data) {
    serve(data);
    return 0;
}
#endif

static int start_dns(VmiaDns **out, const char *proxy) {
    *out = NULL;
    if (!proxy) return 0;
    if (!vmia_egress_proxy() && !numeric_proxy(proxy)) return EINVAL;
    const char *endpoint = getenv("VMIA_DOH_URL");
    if (endpoint && !numeric_endpoint(endpoint)) return EINVAL;
    VmiaDns *service = calloc(1, sizeof(*service));
    if (!service) return ENOMEM;
#ifdef _WIN32
    WSADATA startup;
    if (WSAStartup(MAKEWORD(2, 2), &startup)) { free(service); return EIO; }
#endif
    service->proxy = proxy;
    service->endpoint = endpoint ? endpoint : "https://1.1.1.1/dns-query";
    service->ca_file = getenv("VMIA_DOH_CA_FILE");
    service->tcp = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    service->udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int error = EIO;
    if (service->tcp == DNS_INVALID || service->udp == DNS_INVALID) goto fail;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
#ifdef __APPLE__
    address.sin_len = sizeof(address);
#endif
    DnsLength size = sizeof(address);
    if (bind(service->tcp, (struct sockaddr *)&address, size) ||
        getsockname(service->tcp, (struct sockaddr *)&address, &size) ||
        bind(service->udp, (struct sockaddr *)&address, size) || listen(service->tcp, 8)) goto fail;
    service->port = ntohs(address.sin_port);
#ifdef _WIN32
    SetHandleInformation((HANDLE)service->tcp, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation((HANDLE)service->udp, HANDLE_FLAG_INHERIT, 0);
    service->thread = CreateThread(NULL, 0, dns_thread, service, 0, NULL);
    if (!service->thread) goto fail;
#else
    int lifetime[2];
    if (pipe(lifetime)) goto fail;
    if (service->udp >= FD_SETSIZE || service->tcp >= FD_SETSIZE || lifetime[0] >= FD_SETSIZE ||
        fcntl(lifetime[1], F_SETFD, FD_CLOEXEC) < 0) {
        close(lifetime[0]);
        close(lifetime[1]);
        goto fail;
    }
    service->pid = fork();
    if (!service->pid) {
        close(lifetime[1]);
        service->lifetime = lifetime[0];
        signal(SIGPIPE, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        serve(service);
        _exit(0);
    }
    close(lifetime[0]);
    if (service->pid < 0) {
        close(lifetime[1]);
        goto fail;
    }
    service->lifetime = lifetime[1];
    dns_close(service->udp);
    dns_close(service->tcp);
#endif
    resolver_port = service->port;
    *out = service;
    return 0;
fail:
    if (service->tcp != DNS_INVALID) dns_close(service->tcp);
    if (service->udp != DNS_INVALID) dns_close(service->udp);
#ifdef _WIN32
    WSACleanup();
#endif
    free(service);
    return error;
}

void vmia_dns_stop(VmiaDns *service) {
    if (!service) return;
    resolver_port = 0;
#ifdef _WIN32
    atomic_store(&service->stopping, 1);
    WaitForSingleObject(service->thread, INFINITE);
    CloseHandle(service->thread);
    dns_close(service->udp);
    dns_close(service->tcp);
    WSACleanup();
#else
    close(service->lifetime);
    while (waitpid(service->pid, NULL, 0) < 0 && errno == EINTR) {}
#endif
    free(service);
}
#endif
