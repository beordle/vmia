// Fetching a file over HTTPS (core/fetch/fetch.h, refactor/34-fetch.md).

#include "core/fetch/fetch.h"

#include "core/fetch/fetch_host.h"
#include "core/fetch/http.h"
#include "core/fetch/tls.h"
#include "core/fetch/url.h"

#include "third_party/mbedtls/include/mbedtls/base64.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RECEIVE_BYTES = 16384 };

static int fail(char *message, size_t capacity, const char *format, ...) {
    if (capacity) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(message, capacity, format, arguments);
        va_end(arguments);
    }
    return -1;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

// ---- Addresses and NO_PROXY

// A dotted quad of four decimal numbers to 255, without leading zeros (which some read as octal).
static int parse_ipv4(const char *text, size_t length, unsigned char out[4]) {
    size_t at = 0;
    for (int part = 0; part < 4; ++part) {
        if (part && (at >= length || text[at++] != '.')) return 0;
        size_t start = at;
        unsigned value = 0;
        while (at < length && text[at] >= '0' && text[at] <= '9' && at - start < 3) value = value * 10 + (unsigned)(text[at++] - '0');
        size_t digits = at - start;
        if (!digits || value > 255 || (digits > 1 && text[start] == '0')) return 0;
        out[part] = (unsigned char)value;
    }
    return at == length;
}

static int hex_digit(int c) {
    c = lower(c);
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// Eight groups of hexadecimal, "::" once for a run of zero groups, the last two groups possibly
// written as an IPv4 address (RFC 4291, section 2.2).
static int parse_ipv6(const char *text, size_t length, unsigned char out[16]) {
    unsigned words[8] = {0};
    int count = 0, gap = -1;
    size_t at = 0;
    if (length >= 2 && text[0] == ':' && text[1] == ':') {
        gap = 0;
        at = 2;
    }
    while (at < length) {
        if (count == 8) return 0;
        // The rest is an IPv4 address when a '.' comes before the next ':'.
        size_t end = at;
        while (end < length && text[end] != ':') ++end;
        if (memchr(text + at, '.', end - at)) {
            unsigned char v4[4];
            if (end != length || count > 6 || !parse_ipv4(text + at, length - at, v4)) return 0;
            words[count++] = (unsigned)v4[0] << 8 | v4[1];
            words[count++] = (unsigned)v4[2] << 8 | v4[3];
            at = length;
            break;
        }
        size_t digits = end - at;
        if (!digits || digits > 4) return 0;
        unsigned word = 0;
        for (size_t i = 0; i < digits; ++i) {
            int value = hex_digit((unsigned char)text[at + i]);
            if (value < 0) return 0;
            word = word << 4 | (unsigned)value;
        }
        words[count++] = word;
        at = end;
        if (at == length) break;
        ++at; // ':'
        if (at < length && text[at] == ':') {
            if (gap >= 0) return 0;
            gap = count;
            ++at;
        } else if (at == length) {
            return 0; // a ':' at the end
        }
    }
    if (gap >= 0) {
        if (count == 8) return 0;
        int tail = count - gap;
        memmove(words + 8 - tail, words + gap, (size_t)tail * sizeof(words[0]));
        for (int i = gap; i < 8 - tail; ++i) words[i] = 0;
    } else if (count != 8) {
        return 0;
    }
    for (int i = 0; i < 8; ++i) out[2 * i] = (unsigned char)(words[i] >> 8), out[2 * i + 1] = (unsigned char)words[i];
    return 1;
}

int fetch_parse_address(const char *text, size_t length, unsigned char out[16]) {
    if (parse_ipv4(text, length, out)) return 4;
    if (parse_ipv6(text, length, out)) return 16;
    return 0;
}

// Whether the address `host` lies in the network `entry` ("address/bits").
static int in_network(const char *entry, size_t length, const char *host) {
    const char *slash = memchr(entry, '/', length);
    unsigned char network[16], address[16];
    int size = fetch_parse_address(entry, (size_t)(slash - entry), network);
    if (!size || fetch_parse_address(host, strlen(host), address) != size) return 0;
    unsigned bits = 0;
    size_t digits = length - (size_t)(slash - entry) - 1;
    if (!digits || digits > 3) return 0;
    for (size_t i = 0; i < digits; ++i) {
        char c = slash[1 + i];
        if (c < '0' || c > '9') return 0;
        bits = bits * 10 + (unsigned)(c - '0');
    }
    if (bits > (unsigned)size * 8) return 0;
    for (unsigned i = 0; i < bits; ++i)
        if ((network[i / 8] ^ address[i / 8]) & (0x80 >> (i % 8))) return 0;
    return 1;
}

int fetch_no_proxy_matches(const char *list, const char *host) {
    if (!list) return 0;
    size_t host_length = strlen(host);
    for (const char *p = list; *p;) {
        while (*p == ',' || *p == ' ' || *p == '\t') ++p;
        const char *entry = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t') ++p;
        size_t length = (size_t)(p - entry);
        if (!length) continue;
        if (length == 1 && *entry == '*') return 1;
        if (memchr(entry, '/', length)) {
            if (in_network(entry, length, host)) return 1;
            continue;
        }
        if (length >= 2 && entry[0] == '[' && entry[length - 1] == ']') ++entry, length -= 2;
        else if (length >= 2 && entry[0] == '*' && entry[1] == '.') entry += 2, length -= 2;
        else if (entry[0] == '.') ++entry, --length;
        // "name:port": the port is not looked at (an IPv6 address has more than one ':').
        const char *colon = memchr(entry, ':', length);
        if (colon && !memchr(colon + 1, ':', length - (size_t)(colon - entry) - 1)) length = (size_t)(colon - entry);
        if (!length || length > host_length) continue;
        const char *tail = host + host_length - length;
        int same = 1;
        for (size_t i = 0; i < length && same; ++i) same = lower((unsigned char)tail[i]) == lower((unsigned char)entry[i]);
        if (same && (length == host_length || tail[-1] == '.')) return 1;
    }
    return 0;
}

// ---- The body's sink, with its limit

typedef struct {
    const ByteSink *sink;
    uint64_t limit, written;
    int over;
} LimitedSink;

static int limited_write(void *context, const void *data, size_t size) {
    LimitedSink *limited = context;
    if (limited->limit && size > limited->limit - limited->written) {
        limited->over = 1;
        return 1;
    }
    limited->written += size;
    return limited->sink->write(limited->sink->context, data, size);
}

// ---- One request

// A connection's state, for cleaning up whatever was reached.
typedef struct {
    FetchSocket *socket;
    TlsConnection *tls;
    HttpReader *reader;
    unsigned char *buffer;
    unsigned char *pending;
    size_t pending_size;
} Exchange;

static void exchange_end(Exchange *exchange) {
    http_reader_free(exchange->reader);
    tls_close(exchange->tls);
    if (exchange->socket) fetch_socket_close(exchange->socket);
    free(exchange->buffer);
    free(exchange->pending);
}

static int send_all(FetchSocket *socket, const char *text, size_t size, char *message, size_t capacity) {
    while (size) {
        long sent = fetch_socket_send(socket, text, size, message, capacity);
        if (sent <= 0) return -1;
        text += sent;
        size -= (size_t)sent;
    }
    return 0;
}

// Asks the proxy `proxy`, connected on the exchange's socket, for a tunnel to `url`'s host. What
// the proxy sent after its answer is the server's: kept as the exchange's pending bytes.
static int open_tunnel(Exchange *exchange, const Url *proxy, const Url *url, char *message, size_t capacity) {
    char authority[URL_HOST_MAX + 16];
    if (url_authority(url, 1, authority, sizeof(authority))) return fail(message, capacity, "the host's name is too long");
    char credentials[2 * URL_USER_MAX + 2], encoded[4 * sizeof(credentials) / 3 + 8], header[sizeof(encoded) + 64] = "";
    if (proxy->has_user) {
        int length = snprintf(credentials, sizeof(credentials), "%s:%s", proxy->user, proxy->password);
        size_t written = 0;
        if (length < 0 || mbedtls_base64_encode((unsigned char *)encoded, sizeof(encoded), &written,
                                                (const unsigned char *)credentials, (size_t)length))
            return fail(message, capacity, "the proxy's credentials are too long");
        snprintf(header, sizeof(header), "Proxy-Authorization: Basic %s\r\n", encoded);
        memset(credentials, 0, sizeof(credentials));
    }
    char request[sizeof(header) + 3 * sizeof(authority) + 128];
    int length = snprintf(request, sizeof(request), "CONNECT %s HTTP/1.1\r\nHost: %s\r\n%sUser-Agent: vmia\r\n\r\n",
                          authority, authority, header);
    memset(header, 0, sizeof(header));
    memset(encoded, 0, sizeof(encoded));
    char why[256];
    int sent = send_all(exchange->socket, request, (size_t)length, why, sizeof(why));
    memset(request, 0, sizeof(request));
    if (sent) return fail(message, capacity, "the proxy %s: %s", proxy->host, why);
    exchange->reader = http_reader_new(HTTP_FOR_CONNECT, NULL);
    if (!exchange->reader) return fail(message, capacity, "out of memory");
    while (!http_reader_complete(exchange->reader)) {
        long got = fetch_socket_receive(exchange->socket, exchange->buffer, RECEIVE_BYTES, why, sizeof(why));
        if (got < 0) return fail(message, capacity, "the proxy %s: %s", proxy->host, why);
        if (!got) {
            int status = http_reader_close(exchange->reader);
            if (status) return fail(message, capacity, "the proxy %s: %s", proxy->host, http_reader_error(exchange->reader));
            break;
        }
        long took = http_reader_feed(exchange->reader, exchange->buffer, (size_t)got);
        if (took < 0) return fail(message, capacity, "the proxy %s: %s", proxy->host, http_reader_error(exchange->reader));
        int status = http_reader_status(exchange->reader);
        if (http_reader_headers_complete(exchange->reader) && (status < 200 || status >= 300)) break;
        if (took < got) {
            exchange->pending_size = (size_t)(got - took);
            exchange->pending = malloc(exchange->pending_size);
            if (!exchange->pending) return fail(message, capacity, "out of memory");
            memcpy(exchange->pending, exchange->buffer + took, exchange->pending_size);
        }
    }
    int status = http_reader_status(exchange->reader);
    if (status == 407) return fail(message, capacity, "the proxy %s asks for credentials (407): put them in its URL", proxy->host);
    if (status < 200 || status >= 300)
        return fail(message, capacity, "the proxy %s refused a tunnel to %s (%d)", proxy->host, authority, status);
    http_reader_free(exchange->reader);
    exchange->reader = NULL;
    return 0;
}

// The proxy for `url`, if any, into `proxy`: 1 when there is one, 0 when not, -1 when its URL is
// not one this takes.
static int choose_proxy(const FetchSettings *settings, const Url *url, Url *proxy, char *message, size_t capacity) {
    char system[1024];
    const char *text = settings->https_proxy;
    if (!text || !*text) {
        if (fetch_system_proxy(url->host, system, sizeof(system)) || !*system) return 0;
        text = system;
    }
    if (fetch_no_proxy_matches(settings->no_proxy, url->host)) return 0;
    // "host:port" alone is an http proxy's.
    char whole[1100];
    int written = strstr(text, "://") ? snprintf(whole, sizeof(whole), "%s", text)
                                      : snprintf(whole, sizeof(whole), "http://%s", text);
    if (written < 0 || (size_t)written >= sizeof(whole)) return fail(message, capacity, "the proxy's URL is too long");
    char why[160];
    if (url_parse(whole, proxy, why, sizeof(why))) return fail(message, capacity, "the proxy's URL: %s", why);
    if (strcmp(proxy->scheme, "http"))
        return fail(message, capacity, "the proxy's URL: only an http:// proxy is supported (reached with CONNECT)");
    return 1;
}

// Requests `url` once. 0: the body was written; 1: redirected, to `location`; -1: failed.
static int request_once(TlsClient *client, const FetchSettings *settings, const Url *url, LimitedSink *body,
                        char *location, size_t location_capacity, char *message, size_t capacity) {
    Exchange exchange = {0};
    Url *proxy = malloc(sizeof(*proxy));
    exchange.buffer = malloc(RECEIVE_BYTES);
    int result = -1;
    char why[512];
    if (!proxy || !exchange.buffer) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    int proxied = choose_proxy(settings, url, proxy, message, capacity);
    if (proxied < 0) goto done;
    exchange.socket = fetch_socket_connect(proxied ? proxy->host : url->host, proxied ? proxy->port : url->port, why,
                                           sizeof(why));
    if (!exchange.socket) {
        fail(message, capacity, "%s%s: %s", proxied ? "the proxy " : "", proxied ? proxy->host : url->host, why);
        goto done;
    }
    if (proxied && open_tunnel(&exchange, proxy, url, message, capacity)) goto done;
    exchange.tls = tls_connect(client, exchange.socket, exchange.pending, exchange.pending_size, url->host, why, sizeof(why));
    if (!exchange.tls) {
        fail(message, capacity, "%s: %s", url->host, why);
        goto done;
    }
    char authority[URL_HOST_MAX + 16];
    url_authority(url, 0, authority, sizeof(authority));
    char *request = malloc(URL_TARGET_MAX + sizeof(authority) + 256);
    if (!request) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    int length = snprintf(request, URL_TARGET_MAX + sizeof(authority) + 256,
                          "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: vmia\r\nAccept: */*\r\n"
                          "Accept-Encoding: identity\r\nConnection: close\r\n\r\n",
                          url->target, authority);
    int sent = tls_send(exchange.tls, request, (size_t)length, why, sizeof(why));
    free(request);
    if (sent) {
        fail(message, capacity, "%s: %s", url->host, why);
        goto done;
    }
    ByteSink sink = {limited_write, body};
    exchange.reader = http_reader_new(HTTP_FOR_GET, &sink);
    if (!exchange.reader) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    while (!http_reader_complete(exchange.reader)) {
        long got = tls_receive(exchange.tls, exchange.buffer, RECEIVE_BYTES, why, sizeof(why));
        if (got < 0) {
            fail(message, capacity, "%s: %s", url->host, why);
            goto done;
        }
        if (!got) {
            if (http_reader_close(exchange.reader)) {
                fail(message, capacity, "%s: %s", url->host, http_reader_error(exchange.reader));
                goto done;
            }
            // The body ran to the connection's end: only TLS's close_notify says it was the end.
            if (!tls_closed_cleanly(exchange.tls)) {
                fail(message, capacity, "%s: the connection ended without TLS's close_notify: the body may be cut short",
                     url->host);
                goto done;
            }
            break;
        }
        if (http_reader_feed(exchange.reader, exchange.buffer, (size_t)got) < 0) {
            if (body->over)
                fail(message, capacity, "%s: the body is larger than %llu bytes", url->host, (unsigned long long)body->limit);
            else fail(message, capacity, "%s: %s", url->host, http_reader_error(exchange.reader));
            goto done;
        }
        int status = http_reader_status(exchange.reader);
        if (http_reader_headers_complete(exchange.reader) && (status < 200 || status >= 300)) break;
    }
    int status = http_reader_status(exchange.reader);
    if (status >= 200 && status < 300) {
        result = 0;
    } else if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        const char *where = http_reader_field(exchange.reader, "Location");
        if (!where || !*where) fail(message, capacity, "%s answered %d with no Location", url->host, status);
        else if ((size_t)snprintf(location, location_capacity, "%s", where) >= location_capacity)
            fail(message, capacity, "%s: the Location is too long", url->host);
        else result = 1;
    } else {
        fail(message, capacity, "%s answered %d", url->host, status);
    }
done:
    exchange_end(&exchange);
    free(proxy);
    return result;
}

int fetch_url(const FetchSettings *settings, const char *url_text, const ByteSink *sink, char *message, size_t capacity) {
    Url *url = malloc(sizeof(*url)), *next = malloc(sizeof(*next));
    char *location = malloc(HTTP_LINE_MAX);
    TlsClient *client = NULL;
    int result = -1;
    char why[512];
    if (!url || !next || !location) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    if (url_parse(url_text, url, why, sizeof(why))) {
        fail(message, capacity, "%s: %s", url_text, why);
        goto done;
    }
    if (strcmp(url->scheme, "https") || url->has_user) {
        fail(message, capacity, "%s: only https URLs without user information are fetched", url_text);
        goto done;
    }
    client = tls_client_new(settings->roots_file, settings->roots_directory, message, capacity);
    if (!client) goto done;
    LimitedSink body = {sink, settings->max_bytes, 0, 0};
    for (int hops = 0;; ++hops) {
        int status = request_once(client, settings, url, &body, location, HTTP_LINE_MAX, message, capacity);
        if (status <= 0) {
            result = status;
            break;
        }
        if (hops == FETCH_REDIRECTS_MAX) {
            fail(message, capacity, "more than %d redirections", FETCH_REDIRECTS_MAX);
            break;
        }
        if (url_resolve(url, location, next, why, sizeof(why))) {
            fail(message, capacity, "%s redirected to %.200s: %s", url->host, location, why);
            break;
        }
        if (strcmp(next->scheme, "https")) {
            fail(message, capacity, "%s redirected to an http URL, which is not fetched", url->host);
            break;
        }
        Url *swap = url;
        url = next;
        next = swap;
    }
done:
    tls_client_free(client);
    free(location);
    free(url);
    free(next);
    return result;
}
