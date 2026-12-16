#ifndef ELF_RUNTIME_CORE_FETCH_HTTP_H
#define ELF_RUNTIME_CORE_FETCH_HTTP_H

// An HTTP/1.1 response, read as its bytes arrive (RFC 9112; refactor/34-fetch.md). The reader is
// fed what the connection gives, in pieces of any size, and says when the headers are complete
// and when the response is; the body's bytes go to a ByteSink. It never reads past the response's
// end: what a feed gives beyond it is left, and the feed says how much it took (a CONNECT's
// response is followed by the tunnel's bytes).
//
// What it takes, and what it refuses (a refused response is an error, never guessed at):
//   - A status line "HTTP/1.1" or "HTTP/1.0", a three-digit status, a reason (which may be
//     empty). Interim responses (1xx but 101) are read and skipped, at most HTTP_INTERIM_MAX
//     of them; 101 is refused.
//   - Header fields "name: value": a name of token characters directly followed by ':'; folded
//     lines (obs-fold), a NUL, a bare CR or another control character but HTAB are refused.
//     A line is at most HTTP_LINE_MAX bytes, the headers at most HTTP_HEADERS_MAX together and
//     HTTP_FIELDS_MAX fields. Lines may end in CRLF or LF.
//   - The body's length (RFC 9112, section 6.3), in this order: none for 204 and 304 (and for a
//     CONNECT's 2xx, whose connection is a tunnel from then on); "Transfer-Encoding: chunked"
//     (only chunked: any other coding is refused, chunked in an HTTP/1.0 response too); a
//     Content-Length (each occurrence, and each element of a list, the same number, or it is
//     refused); else the body is what comes until the connection is closed.
//   - Chunks: a size in hexadecimal (at most 15 digits), extensions after ';' ignored, the data,
//     CRLF; the last chunk's trailer fields are read and dropped.
//   - A connection closed before the length was reached is a truncated response.

#include "core/util/byte_stream.h"

#include <stddef.h>
#include <stdint.h>

enum {
    HTTP_LINE_MAX = 8192,
    HTTP_HEADERS_MAX = 65536,
    HTTP_FIELDS_MAX = 128,
    HTTP_INTERIM_MAX = 16, // 1xx responses before the final one
};

// Errors (negative, below every ByteSink's own).
enum {
    HTTP_MALFORMED = -1201,  // not a response this reader takes (http_reader_error says what)
    HTTP_TOO_LARGE = -1202,  // a line or the headers past their limit
    HTTP_TRUNCATED = -1203,  // the connection ended inside the response
    HTTP_UNSUPPORTED = -1204,// a transfer coding but chunked, or 101
    HTTP_NO_MEMORY = -1205,
    HTTP_SINK = -1206,       // the body's sink refused its bytes
};

typedef enum {
    HTTP_FOR_GET,      // the response to a GET
    HTTP_FOR_CONNECT,  // the response to a CONNECT: a 2xx has no body
} HttpRequestKind;

typedef struct HttpReader HttpReader;

// A reader of one response; the body of a final response goes to `body` (which may be NULL: it is
// then dropped). NULL when out of memory.
HttpReader *http_reader_new(HttpRequestKind kind, const ByteSink *body);
void http_reader_free(HttpReader *reader);

// Gives the reader the next `size` bytes of the connection. Returns how many it took (fewer only
// once the response is complete), or an error. Once the headers are complete the caller may stop
// feeding (a redirection's body is not wanted).
long http_reader_feed(HttpReader *reader, const void *data, size_t size);

// The connection ended. 0 when that completes the response (a body read until the end), else
// HTTP_TRUNCATED (or the error the reader had already).
int http_reader_close(HttpReader *reader);

int http_reader_headers_complete(const HttpReader *reader);
int http_reader_complete(const HttpReader *reader);

// The final response's status, once its headers are complete.
int http_reader_status(const HttpReader *reader);

// The value of the first field named `name` (case ignored), whitespace around it removed, or NULL.
const char *http_reader_field(const HttpReader *reader, const char *name);

// The body's length when the response says it (Content-Length), else -1.
int64_t http_reader_length(const HttpReader *reader);

// What went wrong, for a message: the error's meaning, and what the reader saw.
const char *http_reader_error(const HttpReader *reader);

// A 206's Content-Range field (RFC 9110, section 14.4), "bytes FIRST-LAST/COMPLETE" or
// "bytes FIRST-LAST/*": 1 with the numbers (COMPLETE 0 for "*"), else 0. Decimal digits only, no
// sign, at most 19 of them; FIRST <= LAST < COMPLETE. Whitespace may surround the value.
int http_parse_content_range(const char *value, uint64_t *first, uint64_t *last, uint64_t *complete);

#endif
