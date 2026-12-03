// The egress handler's shared parts and the configured handler (egress.h).

#include "egress.h"
#include "../errno_map.h"

#include <stdio.h>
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

// ---- The configured handler -----------------------------------------------------------------------

static void configured_route(const KernelEgress *egress, KernelEgressTransport transport,
                             KernelNetEndpoint *destination, KernelEgressRoute *route) {
    (void)transport, (void)destination;
    const KernelEgressConfig *config = (const KernelEgressConfig *)egress;
    *route = (KernelEgressRoute){.action = config->action, .error = config->error, .proxy = &config->proxy};
}

const KernelEgress *kernel_egress_of(const KernelEgressConfig *config) {
    return config->action == KERNEL_EGRESS_DIRECT ? NULL : &config->egress;
}

static int hex_digit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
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
        if (size == 255) return "a SOCKS5 username or password is at most 255 bytes";
        out[size++] = (char)c;
    }
    out[size] = 0;
    return size ? NULL : "a SOCKS5 username or password cannot be empty";
}

static int parse_port(const char *text, uint16_t *port) {
    unsigned long value = 0;
    if (!*text) return -1;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return -1;
        value = value * 10 + (unsigned long)(*text - '0');
        if (value > 65535) return -1;
    }
    *port = (uint16_t)value;
    return value ? 0 : -1;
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

const char *kernel_egress_parse(const char *spec, KernelEgressConfig *config) {
    *config = (KernelEgressConfig){.egress = {.route = configured_route}, .action = KERNEL_EGRESS_DIRECT};
    if (!spec || !*spec || !strcmp(spec, "direct")) return NULL;
    if (!strcmp(spec, "deny")) {
        config->action = KERNEL_EGRESS_REFUSE;
        config->error = LINUX_ENETUNREACH;
        return NULL;
    }
    static const char scheme[] = "socks5://";
    if (strncmp(spec, scheme, sizeof(scheme) - 1)) return "egress must be direct, deny or socks5://[USER[:PASSWORD]@]HOST:PORT";
    const char *authority = spec + sizeof(scheme) - 1;
    const char *at = strrchr(authority, '@');
    KernelSocksProxy *proxy = &config->proxy;
    if (at) {
        const char *colon = memchr(authority, ':', (size_t)(at - authority));
        const char *user_end = colon ? colon : at;
        const char *message = decode_credential(authority, (size_t)(user_end - authority), proxy->username);
        if (!message && colon) message = decode_credential(colon + 1, (size_t)(at - colon - 1), proxy->password);
        if (message) return message;
        authority = at + 1;
    }
    const char *port;
    KernelNetEndpoint *server = &proxy->server;
    if (*authority == '[') {
        const char *close = strchr(authority, ']');
        if (!close || close[1] != ':' || parse_ipv6(authority + 1, (size_t)(close - authority - 1), server->address))
            return "the SOCKS5 server must be IPV4:PORT or [IPV6]:PORT";
        server->family = KERNEL_NET_INET6;
        port = close + 2;
    } else {
        const char *colon = strrchr(authority, ':');
        if (!colon || parse_ipv4(authority, (size_t)(colon - authority), server->address))
            return "the SOCKS5 server must be IPV4:PORT or [IPV6]:PORT";
        server->family = KERNEL_NET_INET;
        port = colon + 1;
    }
    if (parse_port(port, &server->port)) return "the SOCKS5 server's port must be 1..65535";
    config->action = KERNEL_EGRESS_PROXY;
    return NULL;
}
