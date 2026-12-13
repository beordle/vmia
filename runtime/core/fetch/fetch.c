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
    int retryable;
} Exchange;

static int transient_response(const HttpReader *reader) {
    int status = http_reader_status(reader);
    // Do not retry earlier than a server's requested delay.
    return (status == 408 || status == 500 || status == 502 || status == 503 || status == 504) &&
           !http_reader_field(reader, "Retry-After");
}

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
    if (sent) {
        exchange->retryable = 1;
        return fail(message, capacity, "the proxy %s: %s", proxy->host, why);
    }
    exchange->reader = http_reader_new(HTTP_FOR_CONNECT, NULL);
    if (!exchange->reader) return fail(message, capacity, "out of memory");
    while (!http_reader_complete(exchange->reader)) {
        long got = fetch_socket_receive(exchange->socket, exchange->buffer, RECEIVE_BYTES, why, sizeof(why));
        if (got <= 0) exchange->retryable = 1;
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
    exchange->retryable = transient_response(exchange->reader);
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

static int send_all_plain(FetchSocket *sock, const void *data, size_t size, char *why, size_t why_cap);

// Requests `url` once. 0: 2xx body written; 1: redirected to `location`; 2: 401 challenge in `resp`; -1: failed.
static int request_once(TlsClient *client, const FetchSettings *settings, const Url *url,
                        const FetchHeaders *headers, const char *authorization, LimitedSink *body,
                        FetchResponse *resp, char *location, size_t location_capacity,
                        char *message, size_t capacity) {
    Exchange exchange = {0};
    Url *proxy = malloc(sizeof(*proxy));
    exchange.buffer = malloc(RECEIVE_BYTES);
    int result = -1;
    char why[512];
    int is_https = strcmp(url->scheme, "https") == 0;
    if (!proxy || !exchange.buffer) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    int proxied = is_https ? choose_proxy(settings, url, proxy, message, capacity) : 0;
    if (proxied < 0) goto done;
    exchange.socket = fetch_socket_connect(proxied ? proxy->host : url->host, proxied ? proxy->port : url->port, why,
                                           sizeof(why));
    if (!exchange.socket) {
        exchange.retryable = 1;
        fail(message, capacity, "%s%s: %s", proxied ? "the proxy " : "", proxied ? proxy->host : url->host, why);
        goto done;
    }
    if (proxied && open_tunnel(&exchange, proxy, url, message, capacity)) goto done;
    if (is_https) {
        exchange.tls = tls_connect(client, exchange.socket, exchange.pending, exchange.pending_size, url->host,
                                   &exchange.retryable, why, sizeof(why));
        if (!exchange.tls) {
            fail(message, capacity, "%s: %s", url->host, why);
            goto done;
        }
    }
    char authority[URL_HOST_MAX + 16];
    url_authority(url, 0, authority, sizeof(authority));
    const char *accept = headers ? headers->accept : NULL;
    const char *acc = (accept && *accept) ? accept : "*/*";
    size_t extra = strlen(acc) + (authorization ? strlen(authorization) + 32 : 0);
    size_t req_cap = URL_TARGET_MAX + sizeof(authority) + extra + 256;
    char *request = malloc(req_cap);
    if (!request) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    int length;
    if (authorization && *authorization) {
        length = snprintf(request, req_cap,
                          "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: vmia\r\nAccept: %s\r\n"
                          "Authorization: %s\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n",
                          url->target, authority, acc, authorization);
    } else {
        length = snprintf(request, req_cap,
                          "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: vmia\r\nAccept: %s\r\n"
                          "Accept-Encoding: identity\r\nConnection: close\r\n\r\n",
                          url->target, authority, acc);
    }
    int sent = is_https ? tls_send(exchange.tls, request, (size_t)length, why, sizeof(why))
                        : send_all_plain(exchange.socket, request, (size_t)length, why, sizeof(why));
    free(request);
    if (sent) {
        exchange.retryable = 1;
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
        long got = is_https ? tls_receive(exchange.tls, exchange.buffer, RECEIVE_BYTES, why, sizeof(why))
                            : fetch_socket_receive(exchange.socket, exchange.buffer, RECEIVE_BYTES, why, sizeof(why));
        if (got < 0) {
            exchange.retryable = 1;
            fail(message, capacity, "%s: %s", url->host, why);
            goto done;
        }
        if (!got) {
            if (http_reader_close(exchange.reader)) {
                exchange.retryable = 1;
                fail(message, capacity, "%s: %s", url->host, http_reader_error(exchange.reader));
                goto done;
            }
            // The body ran to the connection's end: only TLS's close_notify says it was the end.
            if (is_https && !tls_closed_cleanly(exchange.tls)) {
                exchange.retryable = 1;
                fail(message, capacity, "%s: the connection ended without TLS's close_notify: the body may be cut short",
                     url->host);
                goto done;
            }
            break;
        }
        uint64_t previous = body->written;
        if (http_reader_feed(exchange.reader, exchange.buffer, (size_t)got) < 0) {
            if (body->over)
                fail(message, capacity, "%s: the body is larger than %llu bytes", url->host, (unsigned long long)body->limit);
            else fail(message, capacity, "%s: %s", url->host, http_reader_error(exchange.reader));
            goto done;
        }
        if (body->written != previous && headers && headers->progress)
            headers->progress(body->sink->context, body->written, http_reader_length(exchange.reader));
        int status = http_reader_status(exchange.reader);
        if (http_reader_headers_complete(exchange.reader) && (status < 200 || status >= 300)) break;
    }
    int status = http_reader_status(exchange.reader);
    if (resp) {
        resp->status = status;
        resp->www_authenticate[0] = 0;
    }
    if (status >= 200 && status < 300) {
        result = 0;
    } else if (status == 401 && resp) {
        const char *www = http_reader_field(exchange.reader, "WWW-Authenticate");
        if (www) snprintf(resp->www_authenticate, sizeof(resp->www_authenticate), "%s", www);
        result = 2;
    } else if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        const char *where = http_reader_field(exchange.reader, "Location");
        if (!where || !*where) fail(message, capacity, "%s answered %d with no Location", url->host, status);
        else if ((size_t)snprintf(location, location_capacity, "%s", where) >= location_capacity)
            fail(message, capacity, "%s: the Location is too long", url->host);
        else result = 1;
    } else {
        exchange.retryable = transient_response(exchange.reader);
        fail(message, capacity, "%s answered %d", url->host, status);
    }
done:
    if (resp) resp->retryable = exchange.retryable;
    exchange_end(&exchange);
    free(proxy);
    return result;
}

int fetch_url_ex(const FetchSettings *settings, const char *url_text, const FetchHeaders *headers,
                 const ByteSink *sink, FetchResponse *resp, char *message, size_t capacity) {
    Url *url = malloc(sizeof(*url)), *next = malloc(sizeof(*next));
    char *location = malloc(HTTP_LINE_MAX);
    TlsClient *client = NULL;
    int result = -1;
    char why[512];
    if (resp) *resp = (FetchResponse){0};
    int allow_http = headers && headers->allow_http;
    if (!url || !next || !location) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    if (url_parse(url_text, url, why, sizeof(why))) {
        fail(message, capacity, "%s: %s", url_text, why);
        goto done;
    }
    if ((strcmp(url->scheme, "https") && (!allow_http || strcmp(url->scheme, "http"))) || url->has_user) {
        fail(message, capacity, "%s: only https URLs without user information are fetched", url_text);
        goto done;
    }
    char initial_host[URL_HOST_MAX];
    snprintf(initial_host, sizeof(initial_host), "%s", url->host);
    if (!strcmp(url->scheme, "https")) {
        client = tls_client_new(settings->roots_file, settings->roots_directory, message, capacity);
        if (!client) goto done;
    }
    LimitedSink body = {sink, settings->max_bytes, 0, 0};
    for (int hops = 0;; ++hops) {
        const char *auth = (headers && headers->authorization && !strcmp(url->host, initial_host))
                               ? headers->authorization
                               : NULL;
        int status = request_once(client, settings, url, headers, auth,
                                  &body, resp, location, HTTP_LINE_MAX, message, capacity);
        if (status <= 0) {
            result = status;
            break;
        }
        if (status == 2) {
            result = 1;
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
        if (strcmp(next->scheme, "https") && (!allow_http || strcmp(next->scheme, "http"))) {
            fail(message, capacity, "%s redirected to an http URL, which is not fetched", url->host);
            break;
        }
        if (!strcmp(next->scheme, "https") && !client) {
            client = tls_client_new(settings->roots_file, settings->roots_directory, message, capacity);
            if (!client) break;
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

int fetch_url(const FetchSettings *settings, const char *url_text, const ByteSink *sink, char *message, size_t capacity) {
    return fetch_url_ex(settings, url_text, NULL, sink, NULL, message, capacity) == 0 ? 0 : -1;
}

// ---- HTTP/HTTPS Range fetch (RFC 9110, section 14) ----------------------------------------------

typedef struct {
    unsigned char *out;
    size_t capacity;
    size_t written;
    int over;
} RangeBufferSink;

static int range_sink_write(void *context, const void *data, size_t size) {
    RangeBufferSink *b = context;
    if (size > b->capacity - b->written) {
        b->over = 1;
        return -1;
    }
    if (size) memcpy(b->out + b->written, data, size);
    b->written += size;
    return 0;
}

// Parses "bytes START-END/TOTAL" from Content-Range. Returns 1 on match.
static int parse_content_range(const char *value, uint64_t *start_out, uint64_t *end_out, uint64_t *total_out) {
    if (!value) return 0;
    const char *p = value;
    while (*p == ' ' || *p == '\t') ++p;
    if (strncmp(p, "bytes ", 6) != 0) return 0;
    p += 6;
    while (*p == ' ' || *p == '\t') ++p;
    char *after = NULL;
    unsigned long long s = strtoull(p, &after, 10);
    if (!after || after == p || *after != '-') return 0;
    p = after + 1;
    unsigned long long e = strtoull(p, &after, 10);
    if (!after || after == p || *after != '/') return 0;
    p = after + 1;
    unsigned long long t = 0;
    if (*p != '*') {
        t = strtoull(p, &after, 10);
        if (!after || after == p) return 0;
    }
    *start_out = (uint64_t)s;
    *end_out = (uint64_t)e;
    *total_out = (uint64_t)t;
    return 1;
}

static int send_all_plain(FetchSocket *sock, const void *data, size_t size, char *why, size_t why_cap) {
    const unsigned char *p = (const unsigned char *)data;
    size_t sent = 0;
    while (sent < size) {
        long n = fetch_socket_send(sock, p + sent, size - sent, why, why_cap);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int range_once(TlsClient *client, const FetchSettings *settings, const Url *url,
                      const FetchRangeRequest *req, RangeBufferSink *body, FetchRangeResult *res,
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
    int is_https = strcmp(url->scheme, "https") == 0;
    int proxied = is_https ? choose_proxy(settings, url, proxy, message, capacity) : 0;
    if (proxied < 0) goto done;
    exchange.socket = fetch_socket_connect(proxied ? proxy->host : url->host, proxied ? proxy->port : url->port,
                                           why, sizeof(why));
    if (!exchange.socket) {
        fail(message, capacity, "%s%s: %s", proxied ? "the proxy " : "", proxied ? proxy->host : url->host, why);
        goto done;
    }
    if (proxied && open_tunnel(&exchange, proxy, url, message, capacity)) goto done;
    if (is_https) {
        exchange.tls = tls_connect(client, exchange.socket, exchange.pending, exchange.pending_size,
                                   url->host, NULL, why, sizeof(why));
        if (!exchange.tls) {
            fail(message, capacity, "%s: %s", url->host, why);
            goto done;
        }
    }

    char authority[URL_HOST_MAX + 16];
    url_authority(url, 0, authority, sizeof(authority));
    size_t req_cap = URL_TARGET_MAX + sizeof(authority) + 512;
    char *request = malloc(req_cap);
    if (!request) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    uint64_t end_byte = req->offset + (uint64_t)req->length - 1;
    int len;
    if (req->if_match && *req->if_match) {
        len = snprintf(request, req_cap,
                       "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: vmia\r\nAccept: */*\r\n"
                       "Accept-Encoding: identity\r\nRange: bytes=%llu-%llu\r\nIf-Match: %s\r\n"
                       "Connection: close\r\n\r\n",
                       url->target, authority, (unsigned long long)req->offset,
                       (unsigned long long)end_byte, req->if_match);
    } else {
        len = snprintf(request, req_cap,
                       "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: vmia\r\nAccept: */*\r\n"
                       "Accept-Encoding: identity\r\nRange: bytes=%llu-%llu\r\n"
                       "Connection: close\r\n\r\n",
                       url->target, authority, (unsigned long long)req->offset,
                       (unsigned long long)end_byte);
    }
    int sent = is_https ? tls_send(exchange.tls, request, (size_t)len, why, sizeof(why))
                        : send_all_plain(exchange.socket, request, (size_t)len, why, sizeof(why));
    free(request);
    if (sent) {
        fail(message, capacity, "%s: %s", url->host, why);
        goto done;
    }

    body->written = 0;
    body->over = 0;
    ByteSink sink = {range_sink_write, body};
    exchange.reader = http_reader_new(HTTP_FOR_GET, &sink);
    if (!exchange.reader) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    while (!http_reader_complete(exchange.reader)) {
        long got = is_https ? tls_receive(exchange.tls, exchange.buffer, RECEIVE_BYTES, why, sizeof(why))
                            : fetch_socket_receive(exchange.socket, exchange.buffer, RECEIVE_BYTES, why, sizeof(why));
        if (got < 0) {
            fail(message, capacity, "%s: %s", url->host, why);
            goto done;
        }
        if (!got) {
            if (http_reader_close(exchange.reader)) {
                fail(message, capacity, "%s: %s", url->host, http_reader_error(exchange.reader));
                goto done;
            }
            if (is_https && !tls_closed_cleanly(exchange.tls)) {
                fail(message, capacity, "%s: connection ended without TLS close_notify", url->host);
                goto done;
            }
            break;
        }
        if (http_reader_feed(exchange.reader, exchange.buffer, (size_t)got) < 0) {
            if (body->over) fail(message, capacity, "%s: range response exceeded %zu bytes", url->host, req->length);
            else fail(message, capacity, "%s: %s", url->host, http_reader_error(exchange.reader));
            goto done;
        }
        int st = http_reader_status(exchange.reader);
        if (http_reader_headers_complete(exchange.reader) && st != 206) break;
    }

    int status = http_reader_status(exchange.reader);
    if (res) res->status = status;
    if (status == 206) {
        const char *cr = http_reader_field(exchange.reader, "Content-Range");
        uint64_t r_start = 0, r_end = 0, r_total = 0;
        if (!parse_content_range(cr, &r_start, &r_end, &r_total) ||
            r_start != req->offset || r_end != end_byte || body->written != req->length) {
            fail(message, capacity, "%s: unexpected Content-Range (%s) or body length (%zu)",
                 url->host, cr ? cr : "missing", body->written);
            goto done;
        }
        if (res) {
            res->total_size = r_total;
            res->bytes_read = body->written;
            const char *etag = http_reader_field(exchange.reader, "ETag");
            if (etag) snprintf(res->etag, sizeof(res->etag), "%s", etag);
            else res->etag[0] = 0;
        }
        result = 0;
    } else if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        const char *where = http_reader_field(exchange.reader, "Location");
        if (!where || !*where) fail(message, capacity, "%s answered %d with no Location", url->host, status);
        else if ((size_t)snprintf(location, location_capacity, "%s", where) >= location_capacity)
            fail(message, capacity, "%s: Location is too long", url->host);
        else result = 1;
    } else {
        fail(message, capacity, "%s answered %d (expected 206)", url->host, status);
    }
done:
    exchange_end(&exchange);
    free(proxy);
    return result;
}

int fetch_range(const FetchSettings *settings, const char *url_text, const FetchRangeRequest *req,
                void *out, FetchRangeResult *res, char *message, size_t capacity) {
    if (!req || !req->length || !out) return fail(message, capacity, "invalid range request");
    if (res) memset(res, 0, sizeof(*res));
    FetchSettings defaults = {0};
    if (!settings) settings = &defaults;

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
    int is_https = strcmp(url->scheme, "https") == 0;
    int is_http = strcmp(url->scheme, "http") == 0;
    if ((!is_https && !(is_http && req->allow_http)) || url->has_user) {
        fail(message, capacity, "%s: unsupported URL scheme or user info", url_text);
        goto done;
    }
    if (is_https) {
        client = tls_client_new(settings->roots_file, settings->roots_directory, message, capacity);
        if (!client) goto done;
    }
    RangeBufferSink body = {(unsigned char *)out, req->length, 0, 0};
    for (int hops = 0;; ++hops) {
        int status = range_once(client, settings, url, req, &body, res, location, HTTP_LINE_MAX, message, capacity);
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
        int next_https = strcmp(next->scheme, "https") == 0;
        int next_http = strcmp(next->scheme, "http") == 0;
        if (!next_https && !(next_http && req->allow_http)) {
            fail(message, capacity, "%s redirected to unsupported scheme", url->host);
            break;
        }
        if (next_https && !client) {
            client = tls_client_new(settings->roots_file, settings->roots_directory, message, capacity);
            if (!client) break;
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

// ---- Reusable HTTP/1.1 Keep-Alive Range session -------------------------------------------------

struct FetchRangeSession {
    FetchSettings settings;
    Url url;
    int allow_http;
    TlsClient *client;
    FetchSocket *socket;
    TlsConnection *tls;
    unsigned char *buffer;
    uint64_t reuses;
    uint64_t connects;
};

static void session_close_conn(FetchRangeSession *s) {
    if (!s) return;
    tls_close(s->tls);
    s->tls = NULL;
    fetch_socket_close(s->socket);
    s->socket = NULL;
}

static int session_connect(FetchRangeSession *s, char *message, size_t capacity) {
    session_close_conn(s);
    int is_https = strcmp(s->url.scheme, "https") == 0;
    Url *proxy = malloc(sizeof(*proxy));
    if (!proxy) return fail(message, capacity, "out of memory");
    int proxied = is_https ? choose_proxy(&s->settings, &s->url, proxy, message, capacity) : 0;
    if (proxied < 0) {
        free(proxy);
        return -1;
    }
    char why[512];
    Exchange ex = {0};
    ex.buffer = s->buffer;
    ex.socket = fetch_socket_connect(proxied ? proxy->host : s->url.host,
                                     proxied ? proxy->port : s->url.port, why, sizeof(why));
    if (!ex.socket) {
        fail(message, capacity, "%s%s: %s", proxied ? "the proxy " : "",
             proxied ? proxy->host : s->url.host, why);
        free(proxy);
        return -1;
    }
    if (proxied && open_tunnel(&ex, proxy, &s->url, message, capacity)) {
        fetch_socket_close(ex.socket);
        free(ex.pending);
        free(proxy);
        return -1;
    }
    free(proxy);
    if (is_https) {
        if (!s->client) {
            s->client = tls_client_new(s->settings.roots_file, s->settings.roots_directory, message, capacity);
            if (!s->client) {
                fetch_socket_close(ex.socket);
                free(ex.pending);
                return -1;
            }
        }
        ex.tls = tls_connect(s->client, ex.socket, ex.pending, ex.pending_size, s->url.host, NULL, why, sizeof(why));
        free(ex.pending);
        if (!ex.tls) {
            fetch_socket_close(ex.socket);
            fail(message, capacity, "%s: %s", s->url.host, why);
            return -1;
        }
    } else {
        free(ex.pending);
    }
    s->socket = ex.socket;
    s->tls = ex.tls;
    s->connects++;
    return 0;
}

static int header_requests_close(const HttpReader *reader) {
    const char *conn = http_reader_field(reader, "Connection");
    if (!conn) return 0;
    for (const char *p = conn; *p; ++p) {
        if ((p[0] == 'c' || p[0] == 'C') && (p[1] == 'l' || p[1] == 'L') &&
            (p[2] == 'o' || p[2] == 'O') && (p[3] == 's' || p[3] == 'S') &&
            (p[4] == 'e' || p[4] == 'E'))
            return 1;
    }
    return 0;
}

FetchRangeSession *fetch_range_session_new(const FetchSettings *settings, const char *url_text, int allow_http,
                                           char *message, size_t capacity) {
    if (!url_text || !*url_text) {
        fail(message, capacity, "invalid URL");
        return NULL;
    }
    FetchRangeSession *s = calloc(1, sizeof(*s));
    if (!s) {
        fail(message, capacity, "out of memory");
        return NULL;
    }
    if (settings) s->settings = *settings;
    s->allow_http = allow_http ? 1 : 0;
    s->buffer = malloc(RECEIVE_BYTES);
    char why[512];
    if (!s->buffer) {
        fail(message, capacity, "out of memory");
        fetch_range_session_free(s);
        return NULL;
    }
    if (url_parse(url_text, &s->url, why, sizeof(why))) {
        fail(message, capacity, "%s: %s", url_text, why);
        fetch_range_session_free(s);
        return NULL;
    }
    int is_https = strcmp(s->url.scheme, "https") == 0;
    int is_http = strcmp(s->url.scheme, "http") == 0;
    if ((!is_https && !(is_http && s->allow_http)) || s->url.has_user) {
        fail(message, capacity, "%s: unsupported URL scheme or user info", url_text);
        fetch_range_session_free(s);
        return NULL;
    }
    return s;
}

void fetch_range_session_free(FetchRangeSession *s) {
    if (!s) return;
    session_close_conn(s);
    tls_client_free(s->client);
    free(s->buffer);
    free(s);
}

int fetch_range_session_read(FetchRangeSession *s, const FetchRangeRequest *req, void *out,
                             FetchRangeResult *res, char *message, size_t capacity) {
    if (!s || !req || !req->length || !out) return fail(message, capacity, "invalid range request");
    if (res) memset(res, 0, sizeof(*res));

    char *location = malloc(HTTP_LINE_MAX);
    Url *next = malloc(sizeof(*next));
    if (!location || !next) {
        free(location);
        free(next);
        return fail(message, capacity, "out of memory");
    }

    int final_result = -1;
    for (int hops = 0; hops <= FETCH_REDIRECTS_MAX; ++hops) {
        int is_https = strcmp(s->url.scheme, "https") == 0;
        char authority[URL_HOST_MAX + 16];
        url_authority(&s->url, 0, authority, sizeof(authority));
        size_t req_cap = URL_TARGET_MAX + sizeof(authority) + 512;
        char *request = malloc(req_cap);
        if (!request) {
            fail(message, capacity, "out of memory");
            break;
        }
        uint64_t end_byte = req->offset + (uint64_t)req->length - 1;
        int len = (req->if_match && *req->if_match)
                      ? snprintf(request, req_cap,
                                 "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: vmia\r\nAccept: */*\r\n"
                                 "Accept-Encoding: identity\r\nRange: bytes=%llu-%llu\r\nIf-Match: %s\r\n"
                                 "Connection: keep-alive\r\n\r\n",
                                 s->url.target, authority, (unsigned long long)req->offset,
                                 (unsigned long long)end_byte, req->if_match)
                      : snprintf(request, req_cap,
                                 "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: vmia\r\nAccept: */*\r\n"
                                 "Accept-Encoding: identity\r\nRange: bytes=%llu-%llu\r\n"
                                 "Connection: keep-alive\r\n\r\n",
                                 s->url.target, authority, (unsigned long long)req->offset,
                                 (unsigned long long)end_byte);

        int hop_outcome = -1; // 0 = done ok, 1 = redirect, -1 = error
        for (int attempt = 0; attempt < 2; ++attempt) {
            int reused = (s->socket != NULL);
            if (!reused && session_connect(s, message, capacity) != 0) break;
            char why[512];
            int sent = is_https ? tls_send(s->tls, request, (size_t)len, why, sizeof(why))
                                : send_all_plain(s->socket, request, (size_t)len, why, sizeof(why));
            if (sent) {
                session_close_conn(s);
                if (reused && attempt == 0) continue; // stale keep-alive socket: reconnect once
                fail(message, capacity, "%s: %s", s->url.host, why);
                break;
            }
            RangeBufferSink body = {(unsigned char *)out, req->length, 0, 0};
            ByteSink sink = {range_sink_write, &body};
            HttpReader *reader = http_reader_new(HTTP_FOR_GET, &sink);
            if (!reader) {
                session_close_conn(s);
                fail(message, capacity, "out of memory");
                break;
            }
            int saw_bytes = 0, closed_eof = 0, read_err = 0;
            while (!http_reader_complete(reader)) {
                long got = is_https ? tls_receive(s->tls, s->buffer, RECEIVE_BYTES, why, sizeof(why))
                                    : fetch_socket_receive(s->socket, s->buffer, RECEIVE_BYTES, why, sizeof(why));
                if (got < 0) {
                    read_err = 1;
                    fail(message, capacity, "%s: %s", s->url.host, why);
                    break;
                }
                if (!got) {
                    closed_eof = 1;
                    if (!saw_bytes) break; // idle keep-alive closed before response
                    if (http_reader_close(reader)) {
                        read_err = 1;
                        fail(message, capacity, "%s: %s", s->url.host, http_reader_error(reader));
                    }
                    break;
                }
                saw_bytes = 1;
                if (http_reader_feed(reader, s->buffer, (size_t)got) < 0) {
                    read_err = 1;
                    if (body.over) fail(message, capacity, "%s: range response exceeded %zu bytes", s->url.host, req->length);
                    else fail(message, capacity, "%s: %s", s->url.host, http_reader_error(reader));
                    break;
                }
                int st = http_reader_status(reader);
                if (http_reader_headers_complete(reader) && st != 206) break;
            }
            if (!saw_bytes && (closed_eof || read_err) && reused && attempt == 0) {
                http_reader_free(reader);
                session_close_conn(s);
                continue; // server closed idle keep-alive socket: reconnect transparently once
            }
            if (read_err || !saw_bytes) {
                http_reader_free(reader);
                session_close_conn(s);
                break;
            }
            int status = http_reader_status(reader);
            if (res) res->status = status;
            if (status == 206) {
                const char *cr = http_reader_field(reader, "Content-Range");
                uint64_t r_start = 0, r_end = 0, r_total = 0;
                if (!parse_content_range(cr, &r_start, &r_end, &r_total) ||
                    r_start != req->offset || r_end != end_byte || body.written != req->length) {
                    fail(message, capacity, "%s: unexpected Content-Range (%s) or body length (%zu)",
                         s->url.host, cr ? cr : "missing", body.written);
                    http_reader_free(reader);
                    session_close_conn(s);
                    break;
                }
                if (res) {
                    res->total_size = r_total;
                    res->bytes_read = body.written;
                    const char *etag = http_reader_field(reader, "ETag");
                    if (etag) snprintf(res->etag, sizeof(res->etag), "%s", etag);
                    else res->etag[0] = 0;
                }
                if (closed_eof || header_requests_close(reader) || !http_reader_complete(reader))
                    session_close_conn(s);
                else if (reused)
                    s->reuses++;
                http_reader_free(reader);
                hop_outcome = 0;
                break;
            } else if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                const char *where = http_reader_field(reader, "Location");
                if (!where || !*where) fail(message, capacity, "%s answered %d with no Location", s->url.host, status);
                else if ((size_t)snprintf(location, HTTP_LINE_MAX, "%s", where) >= HTTP_LINE_MAX)
                    fail(message, capacity, "%s: Location is too long", s->url.host);
                else hop_outcome = 1;
                http_reader_free(reader);
                session_close_conn(s);
                break;
            } else {
                fail(message, capacity, "%s answered %d (expected 206)", s->url.host, status);
                http_reader_free(reader);
                session_close_conn(s);
                break;
            }
        }
        free(request);
        if (hop_outcome <= 0) {
            final_result = hop_outcome;
            break;
        }
        if (hops == FETCH_REDIRECTS_MAX) {
            fail(message, capacity, "more than %d redirections", FETCH_REDIRECTS_MAX);
            break;
        }
        char why[512];
        if (url_resolve(&s->url, location, next, why, sizeof(why))) {
            fail(message, capacity, "%s redirected to %.200s: %s", s->url.host, location, why);
            break;
        }
        int next_https = strcmp(next->scheme, "https") == 0;
        int next_http = strcmp(next->scheme, "http") == 0;
        if (!next_https && !(next_http && s->allow_http)) {
            fail(message, capacity, "%s redirected to unsupported scheme", s->url.host);
            break;
        }
        s->url = *next;
    }

    free(location);
    free(next);
    return final_result;
}
