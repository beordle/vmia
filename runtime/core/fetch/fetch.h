#ifndef ELF_RUNTIME_CORE_FETCH_FETCH_H
#define ELF_RUNTIME_CORE_FETCH_FETCH_H

// Fetching a file over HTTPS, the same on every host (refactor/34-fetch.md): what `vmia shell`
// gets its first image with. HTTP/1.1 (core/fetch/http.h) over TLS (core/fetch/tls.h, Mbed TLS)
// over a host's TCP connection (core/fetch/fetch_host.h), through a proxy when one is set.
//
//   - https only, every hop: a redirection to http is refused. At most FETCH_REDIRECTS_MAX
//     redirections (301, 302, 303, 307, 308 with a Location).
//   - One request a connection ("Connection: close"), no compression asked for
//     ("Accept-Encoding: identity"), no cookies, no credentials sent to the server.
//   - The proxy: FetchSettings.https_proxy unless NO_PROXY's list names the host; when the
//     environment names none, the host's own setting (fetch_system_proxy). An http:// proxy,
//     reached with CONNECT, with Basic credentials when its URL has some.
//   - The body is written to a ByteSink as it comes; on failure what was written is the
//     caller's to throw away. A body that ends early is a failure, and so is one that ends
//     without TLS's close_notify when nothing else said where it ends.

#include "core/util/byte_stream.h"

#include <stddef.h>
#include <stdint.h>

enum { FETCH_REDIRECTS_MAX = 10 };

typedef struct {
    const char *https_proxy;       // HTTPS_PROXY (or https_proxy), or NULL
    const char *no_proxy;          // NO_PROXY (or no_proxy), or NULL
    const char *roots_file;        // SSL_CERT_FILE, or NULL: the host's trust
    const char *roots_directory;   // SSL_CERT_DIR, or NULL
    uint64_t max_bytes;            // the body's limit; 0: none
} FetchSettings;

// Fetches `url` into `sink`. 0, or -1 with why in `message`.
int fetch_url(const FetchSettings *settings, const char *url, const ByteSink *sink, char *message, size_t capacity);

// Optional request headers and response metadata for API / OCI Registry v2 fetches.
typedef struct {
    const char *accept;         // optional Accept header (NULL -> "*/*")
    const char *authorization;  // optional Authorization header (sent only to initial origin)
    int allow_http;             // nonzero: allow plain http:// (e.g., localhost registry)
    // After a successful body write, with the sink's context. Total is -1 if unknown.
    void (*progress)(void *context, uint64_t received, int64_t total);
} FetchHeaders;

typedef struct {
    int status;                 // HTTP status code (200, 401, etc.)
    char www_authenticate[512]; // WWW-Authenticate header on 401, or ""
    int retryable;             // transient failure, safe to restart this GET with a fresh sink
} FetchResponse;

// Like fetch_url, with optional request headers and response metadata.
// Returns 0 on 2xx, 1 on 401 (with resp->www_authenticate populated when resp != NULL), or -1 on error.
int fetch_url_ex(const FetchSettings *settings, const char *url, const FetchHeaders *headers,
                 const ByteSink *sink, FetchResponse *resp, char *message, size_t capacity);

// Options and response metadata for HTTP/HTTPS Range requests (RFC 9110, section 14).
typedef struct {
    uint64_t offset;       // inclusive start byte offset
    size_t length;         // exact number of bytes to read (> 0)
    const char *if_match;  // optional ETag for conditional If-Match (fails on 412)
    int allow_http;        // nonzero: allow plain http:// (e.g. local MinIO / loopback)
} FetchRangeRequest;

typedef struct {
    uint64_t total_size;   // total object size parsed from Content-Range, or 0 if unknown
    size_t bytes_read;     // bytes written into `out`
    int status;            // HTTP status code (206 on success, 412 on ETag mismatch, etc.)
    char etag[256];        // ETag header returned by server, or ""
} FetchRangeResult;

// Fetches exact byte range [req->offset, req->offset + req->length) from `url` into `out`.
// Returns 0 on 206 Partial Content with exact length, or -1 with why in `message`.
int fetch_range(const FetchSettings *settings, const char *url, const FetchRangeRequest *req,
                void *out, FetchRangeResult *res, char *message, size_t capacity);

// Reusable HTTP/1.1 Keep-Alive Range session: keeps the TCP + TLS connection open across
// consecutive Range requests (eliminating 2 RTTs of TCP+TLS handshake per cold page fault),
// automatically reconnecting once if the server closes an idle connection and caching 3xx redirects.
// Not internally synchronized; callers sharing one session across threads serialize access.
typedef struct FetchRangeSession FetchRangeSession;

FetchRangeSession *fetch_range_session_new(const FetchSettings *settings, const char *url, int allow_http,
                                           char *message, size_t capacity);
int fetch_range_session_read(FetchRangeSession *session, const FetchRangeRequest *req, void *out,
                             FetchRangeResult *res, char *message, size_t capacity);
void fetch_range_session_free(FetchRangeSession *session);

// Whether NO_PROXY's `list` names `host` (a name in lower case, or an address): "*" names every
// host; an entry names a host that is it or ends in "." and it (a leading "." or "*." of the
// entry ignored); an address with a prefix length ("10.0.0.0/8", "fd00::/8") names the addresses
// in it. Case is ignored; entries are separated by commas or spaces.
int fetch_no_proxy_matches(const char *list, const char *host);

// The 4 or 16 bytes of the IPv4 or IPv6 address `text` (no brackets): 4 or 16, or 0 when it is
// not one.
int fetch_parse_address(const char *text, size_t length, unsigned char out[16]);

#endif
