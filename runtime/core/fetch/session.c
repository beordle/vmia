// Requests over a kept connection (core/fetch/session.h, refactor/34-fetch.md, section 9).

#include "core/fetch/session.h"

#include "core/fetch/fetch_host.h"
#include "core/fetch/http.h"
#include "core/fetch/tls.h"
#include "core/fetch/url.h"

#include "third_party/mbedtls/include/mbedtls/base64.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RECEIVE_BYTES = 16384, SEND_BYTES = 65536 };

struct FetchClient {
    FetchSettings settings;
    TlsClient *tls;
};

struct FetchSession {
    FetchClient *client;
    int allow_http;
    Url url;
    FetchSocket *socket; // NULL: no connection
    TlsConnection *tls;  // NULL for http
    HttpReader *reader;  // of the last answer
    const FetchRequest *request; // under way
    unsigned char buffer[RECEIVE_BYTES];
};

static int fail(char *message, size_t capacity, const char *format, ...) {
    if (capacity) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(message, capacity, format, arguments);
        va_end(arguments);
    }
    return -1;
}

FetchClient *fetch_client_new(const FetchSettings *settings) {
    FetchClient *client = calloc(1, sizeof(*client));
    if (client && settings) client->settings = *settings;
    return client;
}

void fetch_client_rest(FetchClient *client) {
    tls_client_free(client->tls);
    client->tls = NULL;
}

void fetch_client_free(FetchClient *client) {
    if (client) fetch_client_rest(client);
    free(client);
}

// ---- The connection

static int send_all(FetchSocket *socket, const void *data, size_t size, char *message, size_t capacity) {
    const unsigned char *text = data;
    while (size) {
        long sent = fetch_socket_send(socket, text, size, message, capacity);
        if (sent <= 0) return -1;
        text += sent;
        size -= (size_t)sent;
    }
    return 0;
}

// A connection on its way to a server through a proxy.
typedef struct {
    FetchSocket *socket;
    HttpReader *reader; // of the proxy's answer
    unsigned char *buffer; // RECEIVE_BYTES
    unsigned char *pending;
    size_t pending_size;
} Opening;

// Asks the proxy `proxy`, connected on the opening's socket, for a tunnel to `url`'s host. What
// the proxy sent after its answer is the server's: kept as the opening's pending bytes.
static int open_tunnel(Opening *opening, const Url *proxy, const Url *url, char *message, size_t capacity) {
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
    int sent = send_all(opening->socket, request, (size_t)length, why, sizeof(why));
    memset(request, 0, sizeof(request));
    if (sent) return fail(message, capacity, "the proxy %s: %s", proxy->host, why);
    opening->reader = http_reader_new(HTTP_FOR_CONNECT, NULL);
    if (!opening->reader) return fail(message, capacity, "out of memory");
    while (!http_reader_complete(opening->reader)) {
        long got = fetch_socket_receive(opening->socket, opening->buffer, RECEIVE_BYTES, why, sizeof(why));
        if (got < 0) return fail(message, capacity, "the proxy %s: %s", proxy->host, why);
        if (!got) {
            int status = http_reader_close(opening->reader);
            if (status) return fail(message, capacity, "the proxy %s: %s", proxy->host, http_reader_error(opening->reader));
            break;
        }
        long took = http_reader_feed(opening->reader, opening->buffer, (size_t)got);
        if (took < 0) return fail(message, capacity, "the proxy %s: %s", proxy->host, http_reader_error(opening->reader));
        int status = http_reader_status(opening->reader);
        if (http_reader_headers_complete(opening->reader) && (status < 200 || status >= 300)) break;
        if (took < got) {
            opening->pending_size = (size_t)(got - took);
            opening->pending = malloc(opening->pending_size);
            if (!opening->pending) return fail(message, capacity, "out of memory");
            memcpy(opening->pending, opening->buffer + took, opening->pending_size);
            break; // the reader stops at the response's end: what follows is the tunnel's
        }
    }
    int status = http_reader_status(opening->reader);
    if (status == 407) return fail(message, capacity, "the proxy %s asks for credentials (407): put them in its URL", proxy->host);
    if (status < 200 || status >= 300)
        return fail(message, capacity, "the proxy %s refused a tunnel to %s (%d)", proxy->host, authority, status);
    http_reader_free(opening->reader);
    opening->reader = NULL;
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

void fetch_session_rest(FetchSession *session) {
    tls_close(session->tls);
    fetch_socket_close(session->socket);
    session->tls = NULL;
    session->socket = NULL;
}

static int is_https(const Url *url) { return !strcmp(url->scheme, "https"); }

static int connect_session(FetchSession *session, char *message, size_t capacity) {
    FetchClient *client = session->client;
    const Url *url = &session->url;
    const int https = is_https(url);
    if (https && !client->tls) {
        client->tls = tls_client_new(client->settings.roots_file, client->settings.roots_directory, message, capacity);
        if (!client->tls) return -1;
    }
    Url *proxy = calloc(1, sizeof(*proxy)); // zero: fail() is variadic, which the analyzer does not follow
    if (!proxy) return fail(message, capacity, "out of memory");
    char why[512];
    Opening opening = {.buffer = session->buffer};
    int result = -1, proxied = https ? choose_proxy(&client->settings, url, proxy, message, capacity) : 0;
    if (proxied < 0) goto done;
    opening.socket = fetch_socket_connect(proxied ? proxy->host : url->host, proxied ? proxy->port : url->port, why, sizeof(why));
    if (!opening.socket) {
        fail(message, capacity, "%s%s: %s", proxied ? "the proxy " : "", proxied ? proxy->host : url->host, why);
        goto done;
    }
    if (proxied && open_tunnel(&opening, proxy, url, message, capacity)) goto done;
    if (https) {
        session->tls = tls_connect(client->tls, opening.socket, opening.pending, opening.pending_size, url->host, why, sizeof(why));
        if (!session->tls) {
            fail(message, capacity, "%s: %s", url->host, why);
            goto done;
        }
    }
    session->socket = opening.socket;
    opening.socket = NULL;
    result = 0;
done:
    http_reader_free(opening.reader);
    fetch_socket_close(opening.socket);
    free(opening.pending);
    free(proxy);
    return result;
}

static int session_send(FetchSession *session, const void *data, size_t size, char *why, size_t capacity) {
    return session->tls ? tls_send(session->tls, data, size, why, capacity) : send_all(session->socket, data, size, why, capacity);
}

static long session_receive(FetchSession *session, char *why, size_t capacity) {
    return session->tls ? tls_receive(session->tls, session->buffer, sizeof(session->buffer), why, capacity)
                        : fetch_socket_receive(session->socket, session->buffer, sizeof(session->buffer), why, capacity);
}

// ---- Sessions

// Whether `url` is one a session may be with.
static int may_ask(const FetchSession *session, const Url *url) {
    return !url->has_user && (is_https(url) || (session->allow_http && !strcmp(url->scheme, "http")));
}

FetchSession *fetch_session_new(FetchClient *client, const char *url, int allow_http, char *message, size_t capacity) {
    FetchSession *session = client ? calloc(1, sizeof(*session)) : NULL;
    if (!session) {
        fail(message, capacity, "out of memory");
        return NULL;
    }
    session->client = client;
    session->allow_http = allow_http;
    char why[512];
    if (url_parse(url, &session->url, why, sizeof(why))) fail(message, capacity, "%s: %s", url, why);
    else if (may_ask(session, &session->url)) return session;
    // Not the URL: it may hold a password.
    else fail(message, capacity, "%s: only %s URLs without user information are taken", session->url.host,
              allow_http ? "http and https" : "https");
    free(session);
    return NULL;
}

void fetch_session_free(FetchSession *session) {
    if (!session) return;
    fetch_session_rest(session);
    http_reader_free(session->reader);
    free(session);
}

const char *fetch_session_field(const FetchSession *session, const char *name) {
    return session->reader ? http_reader_field(session->reader, name) : NULL;
}

const char *fetch_session_host(const FetchSession *session) { return session->url.host; }
const char *fetch_session_target(const FetchSession *session) { return session->url.target; }

int fetch_session_authority(const FetchSession *session, char *out, size_t capacity) {
    return url_authority(&session->url, 0, out, capacity);
}

int fetch_session_follow(FetchSession *session, char *message, size_t capacity) {
    const char *host = session->url.host, *where = fetch_session_field(session, "Location");
    if (!where || !*where) return fail(message, capacity, "%s redirected with no Location", host);
    Url *next = malloc(sizeof(*next));
    if (!next) return fail(message, capacity, "out of memory");
    char why[512];
    int result = -1;
    if (url_resolve(&session->url, where, next, why, sizeof(why)))
        fail(message, capacity, "%s redirected to %.200s: %s", host, where, why);
    else if (!may_ask(session, next)) fail(message, capacity, "%s redirected to an http URL, which is not fetched", host);
    else result = 0;
    if (!result) {
        fetch_session_rest(session);
        session->url = *next;
    }
    free(next);
    return result;
}

// ---- A request

static int is_success(int status) { return status >= 200 && status < 300; }

static const ByteSink *sink_of(const FetchSession *session) {
    return is_success(http_reader_status(session->reader)) ? session->request->answer : session->request->refusal;
}

static int answer_write(void *context, const void *data, size_t size) {
    const ByteSink *sink = sink_of(context);
    return sink ? sink->write(sink->context, data, size) : 0;
}

// Whether the Connection field has `close` among its options.
static int asks_close(const HttpReader *reader) {
    const char *at = http_reader_field(reader, "Connection");
    while (at && *at) {
        while (*at == ',' || *at == ' ' || *at == '\t') ++at;
        size_t length = strcspn(at, ", \t");
        static const char close[] = "close";
        size_t same = 0;
        while (same < length && same < 5 && (at[same] | 0x20) == close[same]) ++same;
        if (length == 5 && same == 5) return 1;
        at += length;
    }
    return 0;
}

static int send_body(FetchSession *session, const FetchBody *body, char *why, size_t capacity) {
    unsigned char *part = malloc(SEND_BYTES);
    if (!part) return fail(why, capacity, "out of memory");
    int result = 0;
    for (uint64_t at = 0; !result && at < body->size;) {
        size_t size = body->size - at < SEND_BYTES ? (size_t)(body->size - at) : SEND_BYTES;
        if (body->read(body->context, at, part, size)) result = fail(why, capacity, "cannot read what is to be sent");
        else result = session_send(session, part, size, why, capacity);
        at += size;
    }
    free(part);
    return result;
}

// Sends the request, whose head is `head`, and reads its answer over the connection there is. 0, or -1;
// *heard says whether the server sent anything.
static int exchange(FetchSession *session, const char *head, size_t head_size, int *heard, char *message, size_t capacity) {
    const char *host = session->url.host;
    const FetchRequest *request = session->request;
    char why[512];
    *heard = 0;
    if (session_send(session, head, head_size, why, sizeof(why)) ||
        (request->body && send_body(session, request->body, why, sizeof(why))))
        return fail(message, capacity, "%s: %s", host, why);
    ByteSink sink = {answer_write, session};
    http_reader_free(session->reader);
    session->reader = http_reader_new(HTTP_FOR_GET, &sink);
    if (!session->reader) return fail(message, capacity, "out of memory");
    int keep = !request->last;
    while (!http_reader_complete(session->reader)) {
        long got = session_receive(session, why, sizeof(why));
        if (got < 0) return fail(message, capacity, "%s: %s", host, why);
        if (!got) {
            if (http_reader_close(session->reader))
                return fail(message, capacity, "%s: %s", host, http_reader_error(session->reader));
            // The body ran to the connection's end: only TLS's close_notify says it was the end.
            if (session->tls && !tls_closed_cleanly(session->tls))
                return fail(message, capacity, "%s: the connection ended without TLS's close_notify: the body may be cut short", host);
            keep = 0;
            break;
        }
        *heard = 1;
        long took = http_reader_feed(session->reader, session->buffer, (size_t)got);
        if (took < 0) return fail(message, capacity, "%s: %s", host, http_reader_error(session->reader));
        if (took < got) keep = 0; // more than an answer: nothing of it was asked for
        // What nobody wants is not read, and what is left of it would be before the next answer.
        if (http_reader_headers_complete(session->reader) && !http_reader_complete(session->reader) && !sink_of(session)) {
            keep = 0;
            break;
        }
    }
    if (!keep || asks_close(session->reader)) fetch_session_rest(session);
    return 0;
}

int fetch_session_request(FetchSession *session, const FetchRequest *request, char *message, size_t capacity) {
    const char *target = request->target ? request->target : session->url.target;
    const char *headers = request->headers ? request->headers : "";
    char authority[URL_HOST_MAX + 16], length[48] = "";
    if (url_authority(&session->url, 0, authority, sizeof(authority))) return fail(message, capacity, "the host's name is too long");
    if (request->body) snprintf(length, sizeof(length), "Content-Length: %llu\r\n", (unsigned long long)request->body->size);
    size_t room = strlen(request->method) + strlen(target) + strlen(headers) + sizeof(authority) + sizeof(length) + 128;
    char *head = malloc(room);
    if (!head) return fail(message, capacity, "out of memory");
    int size = snprintf(head, room,
                        "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: vmia\r\nAccept-Encoding: identity\r\n%s%sConnection: %s\r\n\r\n",
                        request->method, target, authority, headers, length, request->last ? "close" : "keep-alive");
    session->request = request;
    int result = -1;
    for (int again = 1; again; ) {
        const int kept = session->socket != NULL;
        int heard = 0;
        result = kept ? 0 : connect_session(session, message, capacity);
        if (result) break;
        result = exchange(session, head, (size_t)size, &heard, message, capacity);
        if (result) fetch_session_rest(session);
        again = result && kept && !heard;
    }
    session->request = NULL;
    memset(head, 0, room); // it may hold credentials
    free(head);
    return result ? -1 : http_reader_status(session->reader);
}
