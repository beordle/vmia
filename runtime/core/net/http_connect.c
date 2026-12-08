// The HTTP CONNECT client state machine (http_connect.h).

#include "http_connect.h"
#include "../linux_errno.h"

#include <stdio.h>
#include <string.h>

static size_t base64(const unsigned char *in, size_t size, char *out) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t at = 0;
    for (size_t i = 0; i < size; i += 3) {
        unsigned value = (unsigned)in[i] << 16 | (i + 1 < size ? (unsigned)in[i + 1] << 8 : 0) |
                         (i + 2 < size ? in[i + 2] : 0);
        out[at++] = digits[value >> 18 & 63];
        out[at++] = digits[value >> 12 & 63];
        out[at++] = i + 1 < size ? digits[value >> 6 & 63] : '=';
        out[at++] = i + 2 < size ? digits[value & 63] : '=';
    }
    out[at] = 0;
    return at;
}

// The request target: authority-form, "host:port", an IPv6 address in brackets.
static void authority(const KernelNetEndpoint *destination, char *out, size_t capacity) {
    if (destination->family == KERNEL_NET_NAME) {
        snprintf(out, capacity, "%s:%u", destination->name, destination->port);
        return;
    }
    char address[64];
    KernelNetEndpoint host = *destination;
    host.port = 0;
    size_t length = kernel_net_format(&host, address, sizeof(address));
    // kernel_net_format writes "1.2.3.4:0" or "[::1]:0": the address without its port.
    char *colon = length ? strrchr(address, ':') : NULL;
    if (colon) *colon = 0;
    snprintf(out, capacity, "%s:%u", address, destination->port);
}

void kernel_http_connect_start(KernelHttpConnect *http, const KernelEgressProxy *proxy,
                               const KernelNetEndpoint *destination) {
    *http = (KernelHttpConnect){.want = KERNEL_HTTP_CONNECT_WRITE};
    char target[300];
    authority(destination, target, sizeof(target));
    // Basic credentials: base64 of "username:password", at most 511 bytes, so 684 digits.
    char encoded[4 * ((sizeof(proxy->username) + sizeof(proxy->password)) / 3 + 1)] = "";
    if (proxy->username[0]) {
        char pair[sizeof(proxy->username) + sizeof(proxy->password)];
        int size = snprintf(pair, sizeof(pair), "%s:%s", proxy->username, proxy->password);
        base64((const unsigned char *)pair, (size_t)size, encoded);
    }
    int length = snprintf(http->request, sizeof(http->request), "CONNECT %s HTTP/1.1\r\nHost: %s\r\n%s%s%s\r\n",
                          target, target, encoded[0] ? "Proxy-Authorization: Basic " : "", encoded,
                          encoded[0] ? "\r\n" : "");
    if (length <= 0 || (size_t)length >= sizeof(http->request)) {
        kernel_http_connect_fail(http, LINUX_ENAMETOOLONG);
        return;
    }
    http->length = (uint16_t)length;
}

const uint8_t *kernel_http_connect_output(const KernelHttpConnect *http, size_t *size) {
    *size = http->want == KERNEL_HTTP_CONNECT_WRITE ? (size_t)(http->length - http->sent) : 0;
    return (const uint8_t *)http->request + http->sent;
}

void kernel_http_connect_sent(KernelHttpConnect *http, size_t count) {
    if (http->want != KERNEL_HTTP_CONNECT_WRITE) return;
    http->sent = (uint16_t)(http->sent + count);
    if (http->sent >= http->length) http->want = KERNEL_HTTP_CONNECT_READ;
}

uint8_t *kernel_http_connect_input(KernelHttpConnect *http, size_t *size) {
    *size = http->want == KERNEL_HTTP_CONNECT_READ ? 1 : 0;
    return (uint8_t *)http->reply + http->received;
}

int kernel_http_connect_status_errno(int status) {
    // As kernel_socks5_reply_errno has them: the proxy's policy or credentials, a destination that
    // did not answer in time, and otherwise one that did not take the connection (502 and 503 are
    // what proxies answer for a refused connection).
    switch (status) {
    case 403: // forbidden by the proxy's rules
    case 407: return LINUX_EACCES; // the proxy wants other credentials
    case 504: return LINUX_ETIMEDOUT;
    default: return LINUX_ECONNREFUSED;
    }
}

// The whole header is in: its status line says how it went ("HTTP/1.x NNN ...").
static void finish(KernelHttpConnect *http) {
    int major, minor, status;
    if (sscanf(http->reply, "HTTP/%d.%d %3d", &major, &minor, &status) != 3 || major != 1 || status < 100 ||
        status > 599) {
        kernel_http_connect_fail(http, LINUX_EPROTO);
        return;
    }
    http->status = status;
    if (status / 100 == 2) http->want = KERNEL_HTTP_CONNECT_DONE;
    else kernel_http_connect_fail(http, kernel_http_connect_status_errno(status));
}

void kernel_http_connect_received(KernelHttpConnect *http, size_t count) {
    if (http->want != KERNEL_HTTP_CONNECT_READ) return;
    if (!count) {
        kernel_http_connect_fail(http, LINUX_ECONNRESET); // the proxy ended the connection
        return;
    }
    ++http->received;
    size_t size = http->received;
    if (size >= 4 && !memcmp(http->reply + size - 4, "\r\n\r\n", 4)) {
        http->reply[size] = 0;
        finish(http);
    } else if (size + 1 >= sizeof(http->reply)) {
        kernel_http_connect_fail(http, LINUX_EPROTO); // a header no proxy sends
    }
}

void kernel_http_connect_fail(KernelHttpConnect *http, int error) {
    http->want = KERNEL_HTTP_CONNECT_FAILED;
    http->error = error;
}
