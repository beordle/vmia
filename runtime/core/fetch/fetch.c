// Fetching a file, or ranges of one, over HTTPS (core/fetch/fetch.h, refactor/34-fetch.md).

#include "core/fetch/fetch.h"

#include "core/fetch/http.h"
#include "core/fetch/session.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

// ---- Files

static int is_redirection(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// Asks for the session's URL, redirections followed: the last answer's status, or -1. A header line
// `authorization`, or NULL, goes to the host the session began with alone.
static int ask(FetchSession *session, const char *headers, const char *authorization, int last, const ByteSink *answer,
               char *message, size_t capacity) {
    char first[256];
    snprintf(first, sizeof(first), "%s", fetch_session_host(session));
    size_t room = strlen(headers) + (authorization ? strlen(authorization) : 0) + 1;
    char *with = malloc(room);
    if (!with) return fail(message, capacity, "out of memory");
    snprintf(with, room, "%s%s", headers, authorization ? authorization : "");
    int status;
    for (int hops = 0;; ++hops) {
        FetchRequest request = {.method = "GET", .last = last, .answer = answer};
        request.headers = strcmp(fetch_session_host(session), first) ? headers : with;
        status = fetch_session_request(session, &request, message, capacity);
        if (!is_redirection(status)) break;
        status = hops == FETCH_REDIRECTS_MAX ? fail(message, capacity, "more than %d redirections", FETCH_REDIRECTS_MAX)
                                             : fetch_session_follow(session, message, capacity);
        if (status) break;
    }
    memset(with, 0, room);
    free(with);
    return status;
}

// The body's sink, with its limit.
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

int fetch_url_ex(const FetchSettings *settings, const char *url, const FetchHeaders *headers, const ByteSink *sink,
                 FetchResponse *resp, char *message, size_t capacity) {
    const char *accept = headers && headers->accept && *headers->accept ? headers->accept : "*/*";
    const char *credentials = headers && headers->authorization && *headers->authorization ? headers->authorization : NULL;
    size_t accept_room = strlen(accept) + 16, room = credentials ? strlen(credentials) + 32 : 1;
    char *accept_line = malloc(accept_room), *authorization = malloc(room);
    FetchClient *client = fetch_client_new(settings);
    FetchSession *session = NULL;
    LimitedSink body = {sink, settings->max_bytes, 0, 0};
    int status = -1;
    if (!accept_line || !authorization || !client) {
        fail(message, capacity, "out of memory");
        goto done;
    }
    snprintf(accept_line, accept_room, "Accept: %s\r\n", accept);
    snprintf(authorization, room, credentials ? "Authorization: %s\r\n" : "%s", credentials ? credentials : "");
    session = fetch_session_new(client, url, headers && headers->allow_http, message, capacity);
    if (!session) goto done;
    status = ask(session, accept_line, authorization, 1, &(ByteSink){limited_write, &body}, message, capacity);
    if (body.over)
        fail(message, capacity, "%s: the body is larger than %llu bytes", fetch_session_host(session),
             (unsigned long long)body.limit);
    if (status < 0) goto done;
    if (resp) {
        const char *challenge = status == 401 ? fetch_session_field(session, "WWW-Authenticate") : NULL;
        resp->status = status;
        snprintf(resp->www_authenticate, sizeof(resp->www_authenticate), "%s", challenge ? challenge : "");
    }
    if (status / 100 != 2 && !(status == 401 && resp)) fail(message, capacity, "%s answered %d", fetch_session_host(session), status);
done:
    fetch_session_free(session);
    fetch_client_free(client);
    free(accept_line);
    free(authorization);
    return status < 0 ? -1 : status / 100 == 2 ? 0 : status == 401 && resp ? 1 : -1;
}

int fetch_url(const FetchSettings *settings, const char *url_text, const ByteSink *sink, char *message, size_t capacity) {
    return fetch_url_ex(settings, url_text, NULL, sink, NULL, message, capacity) == 0 ? 0 : -1;
}

// ---- Ranges (RFC 9110, section 14)

struct FetchRangeSession {
    FetchClient *client;
    FetchSession *session;
};

FetchRangeSession *fetch_range_session_new(const FetchSettings *settings, const char *url, int allow_http, char *message,
                                           size_t capacity) {
    FetchRangeSession *range = calloc(1, sizeof(*range));
    if (range) range->client = fetch_client_new(settings);
    if (!range || !range->client) fail(message, capacity, "out of memory");
    else range->session = fetch_session_new(range->client, url, allow_http, message, capacity);
    if (range && range->session) return range;
    fetch_range_session_free(range);
    return NULL;
}

void fetch_range_session_free(FetchRangeSession *range) {
    if (!range) return;
    fetch_session_free(range->session);
    fetch_client_free(range->client);
    free(range);
}

typedef struct {
    unsigned char *out;
    size_t capacity, written;
    int over;
} RangeSink;

static int range_write(void *context, const void *data, size_t size) {
    RangeSink *sink = context;
    if (size > sink->capacity - sink->written) {
        sink->over = 1;
        return -1;
    }
    if (size) memcpy(sink->out + sink->written, data, size);
    sink->written += size;
    return 0;
}

int fetch_range_session_read(FetchRangeSession *range, const FetchRangeRequest *req, void *out, FetchRangeResult *res,
                             char *message, size_t capacity) {
    if (!range || !req || !req->length || !out) return fail(message, capacity, "invalid range request");
    if (res) memset(res, 0, sizeof(*res));
    const uint64_t last = req->offset + (uint64_t)req->length - 1;
    const char *match = req->if_match && *req->if_match ? req->if_match : NULL;
    size_t room = 128 + (match ? strlen(match) : 0);
    char *headers = malloc(room);
    if (!headers) return fail(message, capacity, "out of memory");
    snprintf(headers, room, "Accept: */*\r\nRange: bytes=%llu-%llu\r\n%s%s%s", (unsigned long long)req->offset,
             (unsigned long long)last, match ? "If-Match: " : "", match ? match : "", match ? "\r\n" : "");
    RangeSink body = {out, req->length, 0, 0};
    FetchSession *session = range->session;
    int status = ask(session, headers, NULL, 0, &(ByteSink){range_write, &body}, message, capacity);
    free(headers);
    const char *host = fetch_session_host(session);
    // A server that ignores the range sends the whole file, which does not fit.
    if (body.over) return fail(message, capacity, "%s: the answer is longer than the %zu bytes asked for", host, req->length);
    if (status < 0) return -1;
    if (res) res->status = status;
    if (status != 206) return fail(message, capacity, "%s answered %d (expected 206)", host, status);
    const char *said = fetch_session_field(session, "Content-Range"), *etag = fetch_session_field(session, "ETag");
    uint64_t begin = 0, end = 0, total = 0;
    if (!http_parse_content_range(said, &begin, &end, &total) || begin != req->offset || end != last || body.written != req->length)
        return fail(message, capacity, "%s: unexpected Content-Range (%s) or body length (%zu)", host, said ? said : "missing",
                    body.written);
    if (res) {
        res->total_size = total;
        res->bytes_read = body.written;
        snprintf(res->etag, sizeof(res->etag), "%s", etag ? etag : "");
    }
    return 0;
}
