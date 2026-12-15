// What a web server says to `vmia restore https://...`, `vmia shell`'s first fetch and a pack read
// by ranges (core/fetch/): an HTTP/1.1 response (core/fetch/http.h), read as the connection gives
// it, the Content-Range of a 206 (http_parse_content_range) and the Location of a redirection,
// resolved against the URL asked for (core/fetch/url.h).
//
// The input is the response's bytes, fed in pieces whose sizes its length chooses, once as the
// response to a GET and once to a CONNECT. Checked besides the sanitizers: a feed takes no more
// than it was given, the body comes to the Content-Length it said, and the fields it gives are
// strings. (Only a success's body
// reaches the sink.) The input is also parsed as a URL, and resolved as a reference against a base.

#include "fuzz.h"
#include "core/fetch/http.h"
#include "core/fetch/url.h"

#include <string.h>

typedef struct {
    uint64_t got;
} Body;

static int body_write(void *context, const void *data, size_t size) {
    Body *body = context;
    volatile unsigned char sum = 0;
    for (size_t i = 0; i < size; ++i) sum ^= ((const unsigned char *)data)[i];
    body->got += size;
    return 0;
}

static void check_url(const Url *url) {
    FUZZ_ASSERT(memchr(url->scheme, 0, sizeof(url->scheme)));
    FUZZ_ASSERT(memchr(url->host, 0, sizeof(url->host)));
    FUZZ_ASSERT(memchr(url->target, 0, sizeof(url->target)));
    FUZZ_ASSERT(url->target[0] == '/' || url->target[0] == '*');
    char text[URL_TARGET_MAX + URL_HOST_MAX + 64];
    (void)url_format(url, text, sizeof(text));
    (void)url_authority(url, 0, text, sizeof(text));
    (void)url_authority(url, 1, text, 8);
}

static void read_response(const uint8_t *data, size_t size, HttpRequestKind kind, uint32_t pieces) {
    Body body = {0};
    ByteSink sink = {body_write, &body};
    HttpReader *reader = http_reader_new(kind, &sink);
    if (!reader) return;
    FuzzStream stream = {data, size, 0, pieces};
    long fed = 0;
    while (stream.at < size) {
        size_t piece = fuzz_piece(&stream, size - stream.at);
        fed = http_reader_feed(reader, data + stream.at, piece);
        if (fed < 0) break;
        FUZZ_ASSERT((size_t)fed <= piece);
        stream.at += (size_t)fed;
        if ((size_t)fed < piece) {
            FUZZ_ASSERT(http_reader_complete(reader));
            break;
        }
    }
    int closed = fed < 0 ? (int)fed : http_reader_close(reader);
    if (http_reader_headers_complete(reader)) {
        int status = http_reader_status(reader);
        FUZZ_ASSERT(status >= 100 && status <= 999);
        static const char *const names[] = {"Content-Length", "Content-Range", "Location", "ETag", "Connection",
                                            "Transfer-Encoding", "content-type", ""};
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            const char *value = http_reader_field(reader, names[i]);
            if (value) (void)strlen(value);
        }
        uint64_t first, last, complete;
        if (http_parse_content_range(http_reader_field(reader, "Content-Range"), &first, &last, &complete))
            FUZZ_ASSERT(first <= last && (!complete || last < complete));
        const char *location = http_reader_field(reader, "Location");
        if (location) {
            Url base, resolved;
            char message[256];
            if (!url_parse("https://example.com:8443/a/b/c?d", &base, message, sizeof(message)) &&
                !url_resolve(&base, location, &resolved, message, sizeof(message)))
                check_url(&resolved);
        }
        int64_t length = http_reader_length(reader);
        if (!closed && length >= 0 && kind == HTTP_FOR_GET && status >= 200 && status < 300 && status != 204 &&
            http_reader_complete(reader))
            FUZZ_ASSERT(body.got == (uint64_t)length);
    }
    FUZZ_ASSERT(strlen(http_reader_error(reader)) < 4096);
    http_reader_free(reader);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint32_t pieces = (uint32_t)size * 2654435761u | 1u;
    read_response(data, size, HTTP_FOR_GET, pieces);
    read_response(data, size, HTTP_FOR_CONNECT, pieces ^ 0x9e3779b9u);

    // The input as text: an absolute URL, a reference against a base, a Content-Range value.
    if (size < 16384) {
        char *text = malloc(size + 1);
        if (!text) return 0;
        memcpy(text, data, size);
        text[size] = 0;
        Url url, base, resolved;
        char message[256];
        if (!url_parse(text, &url, message, sizeof(message))) check_url(&url);
        if (!url_parse("http://h/x/y/z", &base, message, sizeof(message)) &&
            !url_resolve(&base, text, &resolved, message, sizeof(message)))
            check_url(&resolved);
        uint64_t first, last, complete;
        if (http_parse_content_range(text, &first, &last, &complete))
            FUZZ_ASSERT(first <= last && (!complete || last < complete));
        free(text);
    }
    return 0;
}
