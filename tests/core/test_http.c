// An HTTP/1.1 response read as its bytes arrive (core/fetch/http.h). Every response is read three
// ways and more: whole, a byte at a time, and split in two at every offset; the outcome (status,
// error, body, bytes taken) must be the same each way, and the one expected. Then a generator of
// valid responses (random framing, chunks, extensions, trailers, line endings, interim
// responses) must be read back byte for byte, and mutations of them must never make the reader
// take more than it was given, deliver more than it was given, or read differently depending on
// how the bytes were split. Run under AddressSanitizer and UndefinedBehaviorSanitizer by
// tests/core/run.sh with CFLAGS=-fsanitize=...: no overflow, no leak.

#include "check.h"
#include "fetch/http.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- What a read came to

typedef struct {
    unsigned char *body;
    size_t body_size, body_capacity;
    int refuse_after;  // the sink fails once the body would pass this many bytes (-1: never)
} Body;

static int body_write(void *context, const void *data, size_t size) {
    Body *body = context;
    if (body->refuse_after >= 0 && body->body_size + size > (size_t)body->refuse_after) return 1;
    if (body->body_size + size > body->body_capacity) {
        size_t capacity = body->body_capacity ? body->body_capacity : 64;
        while (capacity < body->body_size + size) capacity *= 2;
        unsigned char *grown = realloc(body->body, capacity);
        if (!grown) return 1;
        body->body = grown;
        body->body_capacity = capacity;
    }
    memcpy(body->body + body->body_size, data, size);
    body->body_size += size;
    return 0;
}

typedef struct {
    int error;         // 0, or the reader's error
    int complete;
    int status;
    size_t taken;      // bytes the reader took in all
    Body body;
    char location[64]; // the Location field, if any
} Outcome;

static void outcome_free(Outcome *outcome) { free(outcome->body.body); }

// Reads `size` bytes of `data` in pieces: `split` 0 whole, SIZE_MAX a byte at a time, else two
// pieces split there. `close` nonzero: the connection ends after the bytes (if the reader still
// wants more). `refuse_after`: Body's.
static Outcome read_response(HttpRequestKind kind, const void *data, size_t size, size_t split, int close,
                             int refuse_after) {
    Outcome outcome;
    memset(&outcome, 0, sizeof(outcome));
    outcome.body.refuse_after = refuse_after;
    ByteSink sink = {body_write, &outcome.body};
    HttpReader *reader = http_reader_new(kind, &sink);
    CHECK(reader != NULL);
    if (!reader) return outcome;
    const unsigned char *bytes = data;
    size_t at = 0;
    while (at < size && !outcome.error && !http_reader_complete(reader)) {
        size_t piece = split == 0 ? size - at : split == SIZE_MAX ? 1 : at < split ? split - at : size - at;
        long took = http_reader_feed(reader, bytes + at, piece);
        if (took < 0) {
            outcome.error = (int)took;
            break;
        }
        CHECK((size_t)took <= piece);
        at += (size_t)took;
        if ((size_t)took < piece) break; // complete: the rest is not the response's
    }
    if (!outcome.error && !http_reader_complete(reader) && close) outcome.error = http_reader_close(reader);
    outcome.complete = http_reader_complete(reader);
    outcome.status = http_reader_status(reader);
    outcome.taken = at;
    const char *location = http_reader_field(reader, "Location");
    if (location) snprintf(outcome.location, sizeof(outcome.location), "%s", location);
    CHECK(outcome.body.body_size <= size);
    http_reader_free(reader);
    return outcome;
}

static int same_outcome(const Outcome *a, const Outcome *b) {
    // After an error, how much was taken depends on where the pieces ended: not compared.
    return a->error == b->error && a->complete == b->complete && a->status == b->status &&
           (a->error || a->taken == b->taken) &&
           a->body.body_size == b->body.body_size &&
           (!a->body.body_size || !memcmp(a->body.body, b->body.body, a->body.body_size)) &&
           !strcmp(a->location, b->location);
}

// Reads the response every way and checks that each agrees with the whole read; the whole read.
static Outcome read_every_way(HttpRequestKind kind, const char *data, size_t size, int close, int line) {
    Outcome whole = read_response(kind, data, size, 0, close, -1);
    Outcome bytewise = read_response(kind, data, size, SIZE_MAX, close, -1);
    if (!same_outcome(&whole, &bytewise)) {
        fprintf(stderr, "line %d: a byte at a time reads differently (error %d/%d, taken %zu/%zu)\n", line, whole.error,
                bytewise.error, whole.taken, bytewise.taken);
        ++check_failures;
    }
    outcome_free(&bytewise);
    for (size_t split = 1; split < size; ++split) {
        Outcome two = read_response(kind, data, size, split, close, -1);
        if (!same_outcome(&whole, &two)) {
            fprintf(stderr, "line %d: split at %zu reads differently (error %d/%d)\n", line, split, whole.error, two.error);
            ++check_failures;
            outcome_free(&two);
            break;
        }
        outcome_free(&two);
    }
    return whole;
}

// Expects `text` (closed after it when `close`) to read as `status` with `body`, complete, taking
// `taken` bytes (-1: all).
static void expect_ok(HttpRequestKind kind, const char *text, int close, int status, const char *body, long taken,
                      int line) {
    size_t size = strlen(text);
    Outcome outcome = read_every_way(kind, text, size, close, line);
    if (outcome.error || !outcome.complete || outcome.status != status || outcome.body.body_size != strlen(body) ||
        memcmp(outcome.body.body ? (const char *)outcome.body.body : "", body, strlen(body)) ||
        outcome.taken != (taken < 0 ? size : (size_t)taken)) {
        fprintf(stderr, "line %d: error %d complete %d status %d body %zu bytes taken %zu\n", line, outcome.error,
                outcome.complete, outcome.status, outcome.body.body_size, outcome.taken);
        ++check_failures;
    }
    outcome_free(&outcome);
}

static void expect_error(HttpRequestKind kind, const char *text, size_t size, int close, int error, int line) {
    Outcome outcome = read_every_way(kind, text, size, close, line);
    if (outcome.error != error) {
        fprintf(stderr, "line %d: error %d, expected %d\n", line, outcome.error, error);
        ++check_failures;
    }
    outcome_free(&outcome);
}

#define OK(text, status, body) expect_ok(HTTP_FOR_GET, text, 0, status, body, -1, __LINE__)
#define OK_CLOSED(text, status, body) expect_ok(HTTP_FOR_GET, text, 1, status, body, -1, __LINE__)
#define REFUSED(text, error) expect_error(HTTP_FOR_GET, text, strlen(text), 1, error, __LINE__)

// ---- Rules, one by one

static void test_framing(void) {
    OK("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", 200, "hello");
    OK("HTTP/1.1 200 OK\nContent-Length: 5\n\nhello", 200, "hello"); // LF alone
    OK("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n", 200, "");
    OK("HTTP/1.1 200 OK\r\nContent-Length: 5, 5\r\ncontent-length:5\r\n\r\nhello", 200, "hello");
    // Bytes after the body are not the response's.
    expect_ok(HTTP_FOR_GET, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokHTTP/1.1 200 OK\r\n", 0, 200, "ok", 40,
              __LINE__);
    OK("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5;name=value\r\nhello\r\n6\r\n world\r\n0\r\n\r\n", 200,
       "hello world");
    OK("HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\nA\r\n0123456789\r\n0\r\nX-Sum: 1\r\nX-More: 2\r\n\r\n", 200,
       "0123456789");
    OK("HTTP/1.1 200 OK\r\nTransfer-Encoding: , chunked\r\n\r\n2 ; x\r\nok\r\n000\r\n\r\n", 200, "ok");
    // Transfer-Encoding overrides Content-Length.
    OK("HTTP/1.1 200 OK\r\nContent-Length: 99\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n", 200, "ok");
    // Until the connection ends.
    OK_CLOSED("HTTP/1.1 200 OK\r\n\r\nall of it\r\n", 200, "all of it\r\n");
    OK_CLOSED("HTTP/1.0 200 OK\r\n\r\nold", 200, "old");
    // No body: 204, 304, whatever follows.
    expect_ok(HTTP_FOR_GET, "HTTP/1.1 204 No Content\r\nContent-Length: 3\r\n\r\nabc", 0, 204, "", 46, __LINE__);
    expect_ok(HTTP_FOR_GET, "HTTP/1.1 304 Not Modified\r\n\r\nabc", 0, 304, "", 29, __LINE__);
    // Interim responses come first.
    OK("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: </x>\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok",
       200, "ok");
    // A reason may be empty, or missing with its space.
    OK("HTTP/1.1 200 \r\nContent-Length: 1\r\n\r\nx", 200, "x");
    OK("HTTP/1.1 200\r\nContent-Length: 1\r\n\r\nx", 200, "x");
    OK("HTTP/1.1 200 Very \xc3\xa9 Good\r\nContent-Length: 1\r\n\r\nx", 200, "x"); // obs-text
    // Not a success: the body is delivered all the same, for who asked to say what it is of.
    const char *found = "HTTP/1.1 302 Found\r\nlocation:   /next  \r\nContent-Length: 4\r\n\r\nbody";
    Outcome moved = read_response(HTTP_FOR_GET, found, strlen(found), 0, 0, -1);
    CHECK_EQ(moved.status, 302);
    CHECK(!strcmp(moved.location, "/next"));
    CHECK_EQ(moved.body.body_size, 4);
    outcome_free(&moved);
}

static void test_connect(void) {
    // A tunnel follows a CONNECT's 2xx: its bytes are not taken, whatever the fields say.
    const char *tunnel = "HTTP/1.1 200 Connection Established\r\nContent-Length: 5\r\n\r\n\x16\x03\x01\x00\x05";
    expect_ok(HTTP_FOR_CONNECT, tunnel, 0, 200, "", (long)(strstr(tunnel, "\r\n\r\n") + 4 - tunnel), __LINE__);
    expect_ok(HTTP_FOR_CONNECT, "HTTP/1.0 200 OK\r\n\r\n", 0, 200, "", -1, __LINE__);
    const char *denied = "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0\r\n\r\n";
    Outcome refused = read_response(HTTP_FOR_CONNECT, denied, strlen(denied), 0, 0, -1);
    CHECK_EQ(refused.status, 407);
    CHECK(refused.complete);
    outcome_free(&refused);
}

static void test_refused(void) {
    // Status lines.
    REFUSED("HTTP/2 200 OK\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.2 200 OK\r\n\r\n", HTTP_MALFORMED);
    REFUSED("http/1.1 200 OK\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 20 OK\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 2000 OK\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 600 X\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 099 X\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1  200 OK\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 O\x01K\r\n\r\n", HTTP_MALFORMED);
    REFUSED("SSH-2.0-OpenSSH\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 101 Switching Protocols\r\n\r\n", HTTP_UNSUPPORTED);
    // Fields.
    REFUSED("HTTP/1.1 200 OK\r\nX: 1\r\n continued\r\n\r\n", HTTP_MALFORMED);       // obs-fold
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length : 1\r\n\r\nx", HTTP_MALFORMED);      // space before ':'
    REFUSED("HTTP/1.1 200 OK\r\n: 1\r\n\r\n", HTTP_MALFORMED);                      // no name
    REFUSED("HTTP/1.1 200 OK\r\nX\r\n\r\n", HTTP_MALFORMED);                        // no ':'
    REFUSED("HTTP/1.1 200 OK\r\nX(y): 1\r\n\r\n", HTTP_MALFORMED);                  // not a token
    REFUSED("HTTP/1.1 200 OK\r\nX: a\rb\r\n\r\n", HTTP_MALFORMED);                  // bare CR
    REFUSED("HTTP/1.1 200 OK\r\nX: a\x7f\r\n\r\n", HTTP_MALFORMED);                 // DEL
    REFUSED("HTTP/1.1 200 OK\r\nX: a\x1b[0m\r\n\r\n", HTTP_MALFORMED);              // escape
    expect_error(HTTP_FOR_GET, "HTTP/1.1 200 OK\r\nX: a\0b\r\n\r\n", 26, 1, HTTP_MALFORMED, __LINE__); // NUL
    // Content-Length.
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: 5, 6\r\n\r\nhello", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: +5\r\n\r\nhello", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: 5a\r\n\r\nhello", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: 0x5\r\n\r\nhello", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length:\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: 5,\r\n\r\nhello", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: 18446744073709551621\r\n\r\nhello", HTTP_MALFORMED); // 2^64 + 5
    // Transfer-Encoding.
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", HTTP_UNSUPPORTED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n", HTTP_UNSUPPORTED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, gzip\r\n\r\n", HTTP_UNSUPPORTED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunkedx\r\n\r\n", HTTP_UNSUPPORTED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked;q=1\r\n\r\n", HTTP_UNSUPPORTED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, chunked\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: \r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", HTTP_MALFORMED);
    // Chunks.
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0x5\r\nhello\r\n0\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n-1\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5 x\r\nhello\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nhello\r\n0\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcX\r\n0\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10000000000000000\r\n", HTTP_MALFORMED); // 2^64
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1000000000000000\r\n", HTTP_MALFORMED);  // 16 digits
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2;\x01\r\nok\r\n0\r\n\r\n", HTTP_MALFORMED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX: \x01\r\n\r\n", HTTP_MALFORMED);
    // 15 digits is a size, which this connection then does not hold.
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nfffffffffffffff\r\nabc", HTTP_TRUNCATED);
}

static void test_limits(void) {
    // A line of HTTP_LINE_MAX bytes, CR included, is read; one more is too long.
    static char text[HTTP_HEADERS_MAX * 2];
    for (int extra = 0; extra < 2; ++extra) {
        size_t value = HTTP_LINE_MAX - 4 + (size_t)extra; // "X: " and CR around it
        int n = snprintf(text, sizeof(text), "HTTP/1.1 200 OK\r\nX: ");
        memset(text + n, 'v', value);
        snprintf(text + n + value, sizeof(text) - (size_t)n - value, "\r\nContent-Length: 1\r\n\r\nx");
        Outcome outcome = read_response(HTTP_FOR_GET, text, strlen(text), 0, 1, -1);
        CHECK_EQ(outcome.error, extra ? HTTP_TOO_LARGE : 0);
        outcome_free(&outcome);
    }
    // At most HTTP_FIELDS_MAX fields.
    for (int extra = 0; extra < 2; ++extra) {
        size_t n = (size_t)snprintf(text, sizeof(text), "HTTP/1.1 200 OK\r\n");
        for (int i = 0; i < HTTP_FIELDS_MAX - 1 + extra; ++i) n += (size_t)snprintf(text + n, sizeof(text) - n, "F%d: v\r\n", i);
        snprintf(text + n, sizeof(text) - n, "Content-Length: 1\r\n\r\nx");
        Outcome outcome = read_response(HTTP_FOR_GET, text, strlen(text), 0, 1, -1);
        CHECK_EQ(outcome.error, extra ? HTTP_TOO_LARGE : 0);
        outcome_free(&outcome);
    }
    // The head at most HTTP_HEADERS_MAX bytes, in fields of any number.
    size_t n = (size_t)snprintf(text, sizeof(text), "HTTP/1.1 200 OK\r\n");
    for (int i = 0; i < 100; ++i) {
        n += (size_t)snprintf(text + n, sizeof(text) - n, "F%03d: ", i);
        memset(text + n, 'v', 700);
        n += 700;
        n += (size_t)snprintf(text + n, sizeof(text) - n, "\r\n");
    }
    snprintf(text + n, sizeof(text) - n, "\r\n");
    Outcome big = read_response(HTTP_FOR_GET, text, strlen(text), 0, 1, -1);
    CHECK_EQ(big.error, HTTP_TOO_LARGE);
    outcome_free(&big);
    // And the trailer too, though it is dropped.
    n = (size_t)snprintf(text, sizeof(text), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n");
    for (int i = 0; i < 100; ++i) {
        n += (size_t)snprintf(text + n, sizeof(text) - n, "T%03d: ", i);
        memset(text + n, 't', 700);
        n += 700;
        n += (size_t)snprintf(text + n, sizeof(text) - n, "\r\n");
    }
    snprintf(text + n, sizeof(text) - n, "\r\n");
    Outcome trailer = read_response(HTTP_FOR_GET, text, strlen(text), 0, 1, -1);
    CHECK_EQ(trailer.error, HTTP_TOO_LARGE);
    outcome_free(&trailer);
    // At most HTTP_INTERIM_MAX interim responses.
    for (int extra = 0; extra < 2; ++extra) {
        n = 0;
        for (int i = 0; i < HTTP_INTERIM_MAX + extra; ++i) n += (size_t)snprintf(text + n, sizeof(text) - n, "HTTP/1.1 100 Continue\r\n\r\n");
        snprintf(text + n, sizeof(text) - n, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        Outcome outcome = read_response(HTTP_FOR_GET, text, strlen(text), 0, 1, -1);
        CHECK_EQ(outcome.error, extra ? HTTP_TOO_LARGE : 0);
        outcome_free(&outcome);
    }
}

static void test_truncated(void) {
    REFUSED("", HTTP_TRUNCATED);
    REFUSED("HTTP/1.1 200", HTTP_TRUNCATED);
    REFUSED("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n", HTTP_TRUNCATED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel", HTTP_TRUNCATED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n", HTTP_TRUNCATED);
    REFUSED("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX: 1\r\n", HTTP_TRUNCATED);
    // What came of a truncated body was delivered, no more.
    const char *short_body = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhello";
    Outcome partial = read_response(HTTP_FOR_GET, short_body, strlen(short_body), 0, 1, -1);
    CHECK_EQ(partial.error, HTTP_TRUNCATED);
    CHECK_EQ(partial.body.body_size, 5);
    outcome_free(&partial);
    // A sink that refuses stops the read.
    const char *ten = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n0123456789";
    Outcome refused = read_response(HTTP_FOR_GET, ten, strlen(ten), SIZE_MAX, 1, 4);
    CHECK_EQ(refused.error, HTTP_SINK);
    CHECK_EQ(refused.body.body_size, 4);
    outcome_free(&refused);
}

// ---- Generated responses

static uint64_t random_state = 88172645463325252u;
static uint32_t random_next(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (uint32_t)(random_state >> 11);
}
static uint32_t random_below(uint32_t n) { return n ? random_next() % n : 0; }

typedef struct {
    char *data;
    size_t size, capacity;
} Text;

static void put(Text *text, const void *data, size_t size) {
    if (!size) return;
    if (text->size + size > text->capacity) {
        size_t capacity = text->capacity ? text->capacity : 256;
        while (capacity < text->size + size) capacity *= 2;
        char *grown = realloc(text->data, capacity);
        if (!grown) abort();
        text->data = grown;
        text->capacity = capacity;
    }
    memcpy(text->data + text->size, data, size);
    text->size += size;
}
static void puts_text(Text *text, const char *s) { put(text, s, strlen(s)); }

static void put_token(Text *text) {
    static const char tchars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_`|~";
    size_t length = 1 + random_below(12);
    for (size_t i = 0; i < length; ++i) put(text, &tchars[random_below(sizeof(tchars) - 1)], 1);
}

// A valid response with a random body: its text, and the body it must read as.
static void generate(Text *response, Text *body, int *close) {
    const char *eol = random_below(4) ? "\r\n" : "\n";
    for (uint32_t i = random_below(3); i; --i) {
        puts_text(response, "HTTP/1.1 100 Continue");
        puts_text(response, eol);
        puts_text(response, eol);
    }
    int minor = random_below(5) ? 1 : 0;
    puts_text(response, minor ? "HTTP/1.1 200 OK" : "HTTP/1.0 200 OK");
    puts_text(response, eol);
    size_t length = random_below(4) ? random_below(300) : random_below(20000);
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)random_next();
        put(body, &c, 1);
    }
    // Some fields, of random names and values (visible characters, spaces and tabs inside).
    for (uint32_t i = random_below(6); i; --i) {
        put_token(response);
        puts_text(response, random_below(2) ? ": " : ":");
        for (uint32_t j = random_below(40); j; --j) {
            char c = (char)(0x20 + random_below(0x5f));
            if (j > 1 && random_below(10) == 0) c = '\t';
            put(response, &c, 1);
        }
        puts_text(response, eol);
    }
    int framing = minor ? (int)random_below(3) : (int)random_below(2) * 2; // 0 length, 1 chunked, 2 until close
    char line[128];
    *close = framing == 2;
    if (framing == 0) {
        snprintf(line, sizeof(line), "Content-Length: %zu%s%s", length, eol, eol);
        puts_text(response, line);
        put(response, body->data, body->size);
    } else if (framing == 1) {
        snprintf(line, sizeof(line), "Transfer-Encoding: chunked%s%s", eol, eol);
        puts_text(response, line);
        for (size_t at = 0; at < length;) {
            size_t chunk = 1 + random_below(random_below(2) ? 7 : 4000);
            if (chunk > length - at) chunk = length - at;
            snprintf(line, sizeof(line), random_below(2) ? "%zx" : "%zX", chunk);
            puts_text(response, line);
            if (!random_below(4)) puts_text(response, ";ext=\"v\"");
            puts_text(response, eol);
            put(response, body->data + at, chunk);
            puts_text(response, eol);
            at += chunk;
        }
        puts_text(response, "0");
        puts_text(response, eol);
        if (random_below(3) == 0) {
            puts_text(response, "Trailer-Field: 1");
            puts_text(response, eol);
        }
        puts_text(response, eol);
    } else {
        puts_text(response, eol);
        put(response, body->data, body->size);
    }
}

static void test_generated(void) {
    for (int round = 0; round < 3000; ++round) {
        Text response = {0}, body = {0};
        int close;
        generate(&response, &body, &close);
        size_t size = response.size;
        // Bytes after the response, which a read must not take (but for one until the end).
        if (!close) puts_text(&response, "HTTP/1.1 200 OK\r\n");
        size_t splits[] = {0, SIZE_MAX, 1 + random_below((uint32_t)size), 1 + random_below((uint32_t)size)};
        for (size_t s = 0; s < sizeof(splits) / sizeof(splits[0]); ++s) {
            Outcome outcome = read_response(HTTP_FOR_GET, response.data, close ? size : response.size, splits[s], close, -1);
            int right = !outcome.error && outcome.complete && outcome.status == 200 && outcome.taken == size &&
                        outcome.body.body_size == body.size &&
                        (!body.size || !memcmp(outcome.body.body, body.data, body.size));
            if (!right) {
                fprintf(stderr, "generated round %d split %zu: error %d taken %zu of %zu body %zu of %zu\n", round,
                        splits[s], outcome.error, outcome.taken, size, outcome.body.body_size, body.size);
                ++check_failures;
            }
            outcome_free(&outcome);
        }
        free(response.data);
        free(body.data);
    }
}

// Mutations of generated responses: whatever they read as, a read never takes or delivers more
// than it was given, and reads the same whole, a byte at a time, and split at random.
static void test_mutated(void) {
    for (int round = 0; round < 4000; ++round) {
        Text response = {0}, body = {0};
        int close;
        generate(&response, &body, &close);
        if (response.size > 3000) response.size = 3000; // keeps the byte-at-a-time reads quick
        for (uint32_t m = 1 + random_below(4); m; --m) {
            size_t at = random_below((uint32_t)response.size);
            static const char interesting[] = "\r\n\0 \t:;,0123456789abcdefxX-+HTTP/1.";
            switch (random_below(5)) {
            case 0: response.data[at] = (char)random_next(); break;
            case 1: response.data[at] = interesting[random_below(sizeof(interesting) - 1)]; break;
            case 2: response.data[at] ^= (char)(1u << random_below(8)); break;
            case 3:
                if (response.size > 1) memmove(response.data + at, response.data + at + 1, response.size - at - 1), --response.size;
                break;
            default: {
                char c = interesting[random_below(sizeof(interesting) - 1)];
                put(&response, "", 0);
                put(&response, &c, 1);
                memmove(response.data + at + 1, response.data + at, response.size - at - 1);
                response.data[at] = c;
            }
            }
        }
        int closed = (int)random_below(2);
        Outcome whole = read_response(HTTP_FOR_GET, response.data, response.size, 0, closed, -1);
        Outcome bytewise = read_response(HTTP_FOR_GET, response.data, response.size, SIZE_MAX, closed, -1);
        Outcome split = read_response(HTTP_FOR_GET, response.data, response.size, 1 + random_below((uint32_t)response.size),
                                      closed, -1);
        CHECK(whole.taken <= response.size);
        CHECK(whole.body.body_size <= response.size);
        CHECK(whole.error || whole.complete || !closed);
        if (!same_outcome(&whole, &bytewise) || !same_outcome(&whole, &split)) {
            fprintf(stderr, "mutated round %d: the reads differ (errors %d %d %d)\n", round, whole.error, bytewise.error,
                    split.error);
            ++check_failures;
        }
        outcome_free(&whole);
        outcome_free(&bytewise);
        outcome_free(&split);
        free(response.data);
        free(body.data);
    }
}

// A 206's Content-Range (http_parse_content_range): what a range read of a shared snapshot checks.
static void test_content_range(void) {
    uint64_t first = 1, last = 1, complete = 1;
    CHECK(http_parse_content_range("bytes 0-99/1000", &first, &last, &complete));
    CHECK_EQ(first, 0);
    CHECK_EQ(last, 99);
    CHECK_EQ(complete, 1000);
    CHECK(http_parse_content_range(" Bytes 5-5/* ", &first, &last, &complete));
    CHECK_EQ(first, 5);
    CHECK_EQ(last, 5);
    CHECK_EQ(complete, 0);
    CHECK(http_parse_content_range("bytes 0-9223372036854775806/9223372036854775807", &first, &last, &complete));
    static const char *const refused[] = {
        NULL, "", "bytes", "bytes 1-0/10", "bytes 0-9/9", "bytes -1-5/10", "bytes 0--1/10", "bytes +0-1/10",
        "bytes 0-1/-5", "bytes 0-1/10x", "bytes 0-1", "bytes 0 -1/10", "items 0-1/10", "bytes 0-1/10 2",
        "bytes 0-1/99999999999999999999", "bytes 99999999999999999999-1/2",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        if (http_parse_content_range(refused[i], &first, &last, &complete))
            fprintf(stderr, "Content-Range taken: %s\n", refused[i] ? refused[i] : "(none)");
        CHECK(!http_parse_content_range(refused[i], &first, &last, &complete));
    }
}

int main(void) {
    test_content_range();
    test_framing();
    test_connect();
    test_refused();
    test_limits();
    test_truncated();
    test_generated();
    test_mutated();
    return check_result();
}
