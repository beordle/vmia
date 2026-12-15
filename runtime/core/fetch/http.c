// An HTTP/1.1 response, read as its bytes arrive (core/fetch/http.h, refactor/34-fetch.md).

#include "core/fetch/http.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    READ_STATUS,      // a status line
    READ_FIELD,       // a header field line, or the empty line that ends them
    READ_BODY_LENGTH, // `remaining` bytes of body
    READ_BODY_CLOSE,  // body until the connection ends
    READ_CHUNK_SIZE,  // a chunk's size line
    READ_CHUNK_DATA,  // `remaining` bytes of a chunk
    READ_CHUNK_END,   // the CRLF after a chunk's data
    READ_TRAILER,     // a trailer field line, or the empty line that ends them
    READ_DONE,
    READ_FAILED,
} ReadState;

struct HttpReader {
    HttpRequestKind kind;
    ByteSink body;
    int has_body_sink;
    ReadState state;
    int error;
    char why[192];

    // The line being read, CR and LF not kept.
    char line[HTTP_LINE_MAX + 1];
    size_t line_length;

    // This response's fields, "name\0value\0" each; the bytes of its head so far.
    char *fields;
    size_t fields_length;
    size_t field_count;
    size_t head_bytes;
    unsigned interim;

    int minor_version;
    int status;
    int headers_complete;
    int64_t content_length; // -1: none given
    int chunked;
    uint64_t remaining;
};

static int fail(HttpReader *reader, int error, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(reader->why, sizeof(reader->why), format, arguments);
    va_end(arguments);
    reader->error = error;
    reader->state = READ_FAILED;
    return error;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
static int is_digit(int c) { return c >= '0' && c <= '9'; }

static int same_name(const char *a, const char *b) {
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) ++a, ++b;
    return !*a && !*b;
}

// Whether the `length` bytes at `word` are `name`, case ignored.
static int same_word(const char *word, size_t length, const char *name) {
    size_t i = 0;
    while (i < length && name[i] && lower((unsigned char)word[i]) == lower((unsigned char)name[i])) ++i;
    return i == length && !name[i];
}

// A token character (RFC 9110, section 5.6.2).
static int is_token(int c) {
    if (c >= 'a' && c <= 'z') return 1;
    if (c >= 'A' && c <= 'Z') return 1;
    if (is_digit(c)) return 1;
    return c && strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

// A byte a field's value, a reason or a chunk's extension may hold: visible characters, SP, HTAB
// and obs-text, not a control character.
static int is_field_byte(int c) { return c == '\t' || (c >= 0x20 && c != 0x7f); }

HttpReader *http_reader_new(HttpRequestKind kind, const ByteSink *body) {
    HttpReader *reader = calloc(1, sizeof(*reader));
    if (!reader) return NULL;
    reader->fields = malloc(HTTP_HEADERS_MAX);
    if (!reader->fields) {
        free(reader);
        return NULL;
    }
    reader->kind = kind;
    if (body) reader->body = *body, reader->has_body_sink = 1;
    reader->state = READ_STATUS;
    reader->content_length = -1;
    return reader;
}

void http_reader_free(HttpReader *reader) {
    if (!reader) return;
    free(reader->fields);
    free(reader);
}

// Starts a response's head (a final one, or an interim one before it).
static void begin_head(HttpReader *reader) {
    reader->fields_length = 0;
    reader->field_count = 0;
    reader->head_bytes = 0;
    reader->content_length = -1;
    reader->chunked = 0;
    reader->state = READ_STATUS;
}

// "HTTP/1.1 200 OK": the version, the status, and a reason that may be empty or missing.
static int read_status_line(HttpReader *reader) {
    const char *line = reader->line;
    if (strncmp(line, "HTTP/1.", 7) || (line[7] != '0' && line[7] != '1') || line[8] != ' ')
        return fail(reader, HTTP_MALFORMED, "the response does not start with an HTTP/1.x status line");
    if (!is_digit((unsigned char)line[9]) || !is_digit((unsigned char)line[10]) || !is_digit((unsigned char)line[11]) ||
        line[9] < '1' || line[9] > '5' || (line[12] && line[12] != ' '))
        return fail(reader, HTTP_MALFORMED, "the status line has no valid status");
    for (const char *p = line + 12; *p; ++p)
        if (!is_field_byte((unsigned char)*p)) return fail(reader, HTTP_MALFORMED, "the status line has a control character");
    reader->minor_version = line[7] - '0';
    reader->status = (line[9] - '0') * 100 + (line[10] - '0') * 10 + (line[11] - '0');
    reader->state = READ_FIELD;
    return 0;
}

// Content-Length's value: a list of decimal numbers that must all be the same.
static int read_content_length(HttpReader *reader, const char *value) {
    const char *p = value;
    for (;;) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!is_digit((unsigned char)*p)) return fail(reader, HTTP_MALFORMED, "Content-Length is not a number");
        uint64_t number = 0;
        while (is_digit((unsigned char)*p)) {
            if (number > (UINT64_C(1) << 62) / 10) return fail(reader, HTTP_MALFORMED, "Content-Length is too large");
            number = number * 10 + (uint64_t)(*p++ - '0');
        }
        if (reader->content_length >= 0 && (uint64_t)reader->content_length != number)
            return fail(reader, HTTP_MALFORMED, "Content-Length is given twice, differently");
        reader->content_length = (int64_t)number;
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) return 0;
        if (*p++ != ',') return fail(reader, HTTP_MALFORMED, "Content-Length is not a number");
    }
}

// Transfer-Encoding's value: chunked, once, and nothing else (empty elements of the list aside).
static int read_transfer_encoding(HttpReader *reader, const char *value) {
    const char *p = value;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t' && *p != ';') ++p;
        size_t length = (size_t)(p - start);
        if (!same_word(start, length, "chunked"))
            return fail(reader, HTTP_UNSUPPORTED, "the transfer coding %.*s is not supported", (int)(length > 32 ? 32 : length),
                        start);
        if (reader->chunked) return fail(reader, HTTP_MALFORMED, "chunked is applied twice");
        reader->chunked = 1;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p && *p != ',') return fail(reader, HTTP_UNSUPPORTED, "the transfer coding has parameters");
    }
    if (!reader->chunked) return fail(reader, HTTP_MALFORMED, "Transfer-Encoding is empty");
    return 0;
}

// "name: value", kept; Content-Length and Transfer-Encoding read.
static int read_field_line(HttpReader *reader, int trailer) {
    const char *line = reader->line;
    if (line[0] == ' ' || line[0] == '\t') return fail(reader, HTTP_MALFORMED, "a header field is folded (obs-fold)");
    size_t name_length = 0;
    while (is_token((unsigned char)line[name_length])) ++name_length;
    if (!name_length || line[name_length] != ':')
        return fail(reader, HTTP_MALFORMED, "a header field has no valid name");
    const char *value = line + name_length + 1;
    while (*value == ' ' || *value == '\t') ++value;
    size_t value_length = strlen(value);
    while (value_length && (value[value_length - 1] == ' ' || value[value_length - 1] == '\t')) --value_length;
    for (size_t i = 0; i < value_length; ++i)
        if (!is_field_byte((unsigned char)value[i]))
            return fail(reader, HTTP_MALFORMED, "the field %.*s has a control character", (int)name_length, line);
    if (trailer) return 0; // trailer fields are dropped
    if (++reader->field_count > HTTP_FIELDS_MAX) return fail(reader, HTTP_TOO_LARGE, "the response has too many fields");
    // Fits: the head's bytes, which these are part of, are at most HTTP_HEADERS_MAX.
    char *out = reader->fields + reader->fields_length;
    memcpy(out, line, name_length);
    out[name_length] = 0;
    memcpy(out + name_length + 1, value, value_length);
    out[name_length + 1 + value_length] = 0;
    reader->fields_length += name_length + value_length + 2;
    const char *name = out, *kept = out + name_length + 1;
    if (same_name(name, "content-length")) return read_content_length(reader, kept);
    if (same_name(name, "transfer-encoding")) return read_transfer_encoding(reader, kept);
    return 0;
}

// The empty line after the fields: what follows (RFC 9112, section 6.3).
static int end_head(HttpReader *reader) {
    if (reader->status < 200) {
        if (reader->status == 101) return fail(reader, HTTP_UNSUPPORTED, "the server switches protocols (101)");
        if (++reader->interim > HTTP_INTERIM_MAX) return fail(reader, HTTP_TOO_LARGE, "too many interim responses");
        begin_head(reader); // an interim response: the final one follows
        return 0;
    }
    reader->headers_complete = 1;
    if (reader->kind == HTTP_FOR_CONNECT && reader->status < 300) {
        reader->state = READ_DONE; // a tunnel from here on
        return 0;
    }
    if (reader->status == 204 || reader->status == 304) {
        reader->state = READ_DONE;
        return 0;
    }
    if (reader->chunked) {
        if (!reader->minor_version) return fail(reader, HTTP_MALFORMED, "an HTTP/1.0 response is chunked");
        reader->content_length = -1; // Transfer-Encoding overrides it
        reader->state = READ_CHUNK_SIZE;
        return 0;
    }
    if (reader->content_length >= 0) {
        reader->remaining = (uint64_t)reader->content_length;
        reader->state = reader->remaining ? READ_BODY_LENGTH : READ_DONE;
        return 0;
    }
    reader->state = READ_BODY_CLOSE;
    return 0;
}

// A chunk's size line: hexadecimal digits, then nothing or extensions after ';'.
static int read_chunk_size(HttpReader *reader) {
    const char *p = reader->line;
    uint64_t size = 0;
    int digits = 0;
    for (;; ++p, ++digits) {
        int c = lower((unsigned char)*p);
        int value = is_digit(c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (value < 0) break;
        if (digits == 15) return fail(reader, HTTP_MALFORMED, "a chunk's size is too large");
        size = size * 16 + (uint64_t)value;
    }
    if (!digits) return fail(reader, HTTP_MALFORMED, "a chunk has no size");
    while (*p == ' ' || *p == '\t') ++p;
    if (*p && *p != ';') return fail(reader, HTTP_MALFORMED, "a chunk's size line is not valid");
    for (; *p; ++p)
        if (!is_field_byte((unsigned char)*p)) return fail(reader, HTTP_MALFORMED, "a chunk's extension has a control character");
    reader->remaining = size;
    reader->state = size ? READ_CHUNK_DATA : READ_TRAILER;
    if (!size) reader->head_bytes = 0; // the trailer's own limit
    return 0;
}

// A complete line, in the state that wanted it.
static int read_line(HttpReader *reader) {
    switch (reader->state) {
    case READ_STATUS: return read_status_line(reader);
    case READ_FIELD: return reader->line_length ? read_field_line(reader, 0) : end_head(reader);
    case READ_CHUNK_SIZE: return read_chunk_size(reader);
    case READ_CHUNK_END:
        if (reader->line_length) return fail(reader, HTTP_MALFORMED, "a chunk's data is longer than its size");
        reader->state = READ_CHUNK_SIZE;
        return 0;
    case READ_TRAILER:
        if (!reader->line_length) {
            reader->state = READ_DONE;
            return 0;
        }
        return read_field_line(reader, 1);
    default: return fail(reader, HTTP_MALFORMED, "internal: a line in a state that reads none");
    }
}

static int is_line_state(ReadState state) {
    return state == READ_STATUS || state == READ_FIELD || state == READ_CHUNK_SIZE || state == READ_CHUNK_END ||
           state == READ_TRAILER;
}

// Bytes of the body, to the sink when the response is a success.
static int deliver(HttpReader *reader, const unsigned char *data, size_t size) {
    if (!reader->has_body_sink || reader->status < 200 || reader->status >= 300) return 0;
    if (reader->body.write(reader->body.context, data, size))
        return fail(reader, HTTP_SINK, "the body could not be written");
    return 0;
}

long http_reader_feed(HttpReader *reader, const void *data, size_t size) {
    const unsigned char *bytes = data;
    if (size > LONG_MAX) size = LONG_MAX; // what it takes is a long
    size_t used = 0;
    while (used < size && reader->state != READ_DONE && reader->state != READ_FAILED) {
        if (is_line_state(reader->state)) {
            // Up to the end of the line, or of what was given.
            const unsigned char *newline = memchr(bytes + used, '\n', size - used);
            size_t take = newline ? (size_t)(newline - (bytes + used)) : size - used;
            int head = reader->state == READ_STATUS || reader->state == READ_FIELD || reader->state == READ_TRAILER;
            if (head && (reader->head_bytes += take + (newline != NULL)) > HTTP_HEADERS_MAX)
                return fail(reader, HTTP_TOO_LARGE, "the response's header fields are too large");
            if (reader->line_length + take > HTTP_LINE_MAX)
                return fail(reader, HTTP_TOO_LARGE, "a line of the response is too long");
            for (size_t i = 0; i < take; ++i)
                if (!bytes[used + i]) return fail(reader, HTTP_MALFORMED, "the response has a NUL byte");
            memcpy(reader->line + reader->line_length, bytes + used, take);
            reader->line_length += take;
            used += take;
            if (!newline) break;
            ++used; // the LF
            if (reader->line_length && reader->line[reader->line_length - 1] == '\r') --reader->line_length;
            reader->line[reader->line_length] = 0;
            if (memchr(reader->line, '\r', reader->line_length))
                return fail(reader, HTTP_MALFORMED, "the response has a bare CR");
            int status = read_line(reader);
            reader->line_length = 0;
            if (status) return status;
            continue;
        }
        size_t take = size - used;
        if (reader->state != READ_BODY_CLOSE && take > reader->remaining) take = (size_t)reader->remaining;
        if (deliver(reader, bytes + used, take)) return reader->error;
        used += take;
        if (reader->state == READ_BODY_CLOSE) continue;
        reader->remaining -= take;
        if (!reader->remaining) reader->state = reader->state == READ_CHUNK_DATA ? READ_CHUNK_END : READ_DONE;
    }
    if (reader->state == READ_FAILED) return reader->error;
    return (long)used;
}

int http_reader_close(HttpReader *reader) {
    switch (reader->state) {
    case READ_DONE: return 0;
    case READ_FAILED: return reader->error;
    case READ_BODY_CLOSE: reader->state = READ_DONE; return 0;
    case READ_STATUS:
        if (!reader->line_length && !reader->status) return fail(reader, HTTP_TRUNCATED, "the connection ended with no response");
        return fail(reader, HTTP_TRUNCATED, "the connection ended inside the response's head");
    case READ_FIELD: return fail(reader, HTTP_TRUNCATED, "the connection ended inside the response's head");
    default: return fail(reader, HTTP_TRUNCATED, "the connection ended inside the response's body");
    }
}

int http_reader_headers_complete(const HttpReader *reader) { return reader->headers_complete; }
int http_reader_complete(const HttpReader *reader) { return reader->state == READ_DONE; }
int http_reader_status(const HttpReader *reader) { return reader->headers_complete ? reader->status : 0; }
int64_t http_reader_length(const HttpReader *reader) { return reader->chunked ? -1 : reader->content_length; }

const char *http_reader_field(const HttpReader *reader, const char *name) {
    for (size_t at = 0; at < reader->fields_length;) {
        const char *field = reader->fields + at;
        const char *value = field + strlen(field) + 1;
        if (same_name(field, name)) return value;
        at = (size_t)(value - reader->fields) + strlen(value) + 1;
    }
    return NULL;
}

const char *http_reader_error(const HttpReader *reader) { return reader->error ? reader->why : "no error"; }

// Decimal digits at *text, at most 19 (below 10^19, which fits): advances past them.
static int range_number(const char **text, uint64_t *out) {
    const char *at = *text;
    uint64_t value = 0;
    size_t digits = 0;
    while (is_digit((unsigned char)*at)) {
        if (++digits > 19) return 0;
        value = value * 10 + (uint64_t)(*at++ - '0');
    }
    if (!digits) return 0;
    *text = at;
    *out = value;
    return 1;
}

int http_parse_content_range(const char *value, uint64_t *first, uint64_t *last, uint64_t *complete) {
    if (!value) return 0;
    const char *at = value;
    while (*at == ' ' || *at == '\t') ++at;
    if (!same_word(at, 5, "bytes") || at[5] != ' ') return 0;
    at += 6;
    while (*at == ' ' || *at == '\t') ++at;
    uint64_t start, end, total = 0;
    if (!range_number(&at, &start) || *at++ != '-' || !range_number(&at, &end) || *at++ != '/') return 0;
    if (*at == '*') ++at;
    else if (!range_number(&at, &total) || total <= end) return 0;
    while (*at == ' ' || *at == '\t') ++at;
    if (*at || start > end) return 0;
    *first = start;
    *last = end;
    *complete = total;
    return 1;
}
