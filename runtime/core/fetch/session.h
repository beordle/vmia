#ifndef ELF_RUNTIME_CORE_FETCH_SESSION_H
#define ELF_RUNTIME_CORE_FETCH_SESSION_H

// Requests to one server over a connection that is kept between them (refactor/34-fetch.md, section 9):
// HTTP/1.1 (core/fetch/http.h), over TLS (core/fetch/tls.h) for an https URL, through the settings'
// proxy. Everything vmia asks of an HTTP server is asked here: core/fetch/fetch.h's downloads and
// ranges, and cloudfs's stores.
//
// One request at a time, each answered before the next. A server closes a connection it has not heard
// from for a while; when that is how a request fails, before a byte of its answer, it is sent again once
// over a new connection. So a request must be one that may arrive twice.

#include "core/fetch/fetch.h"
#include "core/util/byte_stream.h"

#include <stddef.h>
#include <stdint.h>

// What sessions share: the settings, whose strings are the caller's to keep, and from the first https
// connection on the trusted roots and the random generator. Sessions of one client are used one at a
// time, and so are two clients of a process that both have https connections (core/fetch/tls.h).
typedef struct FetchClient FetchClient;

FetchClient *fetch_client_new(const FetchSettings *settings); // NULL: out of memory
void fetch_client_free(FetchClient *client);                  // after its sessions
// Forgets the roots and the random generator until the next https connection, once its sessions rest.
void fetch_client_rest(FetchClient *client);

typedef struct FetchSession FetchSession;

typedef struct {
    uint64_t size;
    void *context;
    int (*read)(void *context, uint64_t offset, void *buffer, size_t size); // all of them: 0
} FetchBody;

typedef struct {
    const char *method;
    const char *target;      // path and query, percent-encoded; NULL: the session's URL's
    const char *headers;     // whole lines, each with its CRLF, besides those of every request; or NULL
    const FetchBody *body;   // or NULL
    int last;                // the connection is not kept after it
    const ByteSink *answer;  // the body of a 2xx, or NULL
    const ByteSink *refusal; // the body of any other status, or NULL: it is not read
} FetchRequest;

// A session with the server of `url`. NULL, with why in `message`: not an https URL (nor an http one with
// `allow_http`), or one with user information.
FetchSession *fetch_session_new(FetchClient *client, const char *url, int allow_http, char *message, size_t capacity);
void fetch_session_free(FetchSession *session);

// Lets go of the connection, if there is one; the next request makes another.
void fetch_session_rest(FetchSession *session);

// The answer's status once all of it was read, or -1 with why in `message`: then what the sinks were
// given is of no use, and whether the server carried the request out is not known.
int fetch_session_request(FetchSession *session, const FetchRequest *request, char *message, size_t capacity);

// Of the last answer, until the next request: a header field's value or NULL.
const char *fetch_session_field(const FetchSession *session, const char *name);

// Makes the last answer's Location the session's URL: 0, or -1 with why in `message`.
int fetch_session_follow(FetchSession *session, char *message, size_t capacity);

const char *fetch_session_host(const FetchSession *session);
const char *fetch_session_target(const FetchSession *session);
// The Host field's value.
int fetch_session_authority(const FetchSession *session, char *out, size_t capacity);

#endif
