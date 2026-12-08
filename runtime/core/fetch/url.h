#ifndef ELF_RUNTIME_CORE_FETCH_URL_H
#define ELF_RUNTIME_CORE_FETCH_URL_H

// URLs as fetching takes them (refactor/34-fetch.md): absolute http and https URLs (RFC 3986),
// and the references a redirection's Location gives, resolved against the URL that was asked for.
//
// What a URL becomes is what a request needs: the scheme, the host (a name in lower case, an IPv4
// address, or an IPv6 address without its brackets), the port (the scheme's own when none is
// given), the request target (path and query, never empty: "/" at least), and the user
// information, percent-decoded, which only a proxy's URL may carry. A fragment is dropped.
//
// Strict where a mistake could reach another host, lenient where servers are known to be
// sloppy: a host must be a DNS name (letters, digits, '-', '.', '_'), an IPv4 address or a
// bracketed IPv6 address; no percent-encoding, no zone, no empty port. In the path and query,
// a space and bytes past 0x7e are percent-encoded (some servers put them in a Location), a
// control character is refused, and the dot segments are removed (RFC 3986, section 5.2.4).

#include <stddef.h>

enum {
    URL_HOST_MAX = 256,     // a DNS name is at most 253 bytes
    URL_TARGET_MAX = 8192,  // the path and query of a request
    URL_USER_MAX = 256,     // user and password of a proxy, decoded
};

typedef struct {
    char scheme[8];         // "http" or "https"
    char host[URL_HOST_MAX];
    unsigned port;
    int ipv6;               // host is an IPv6 address: written "[host]" in a Host header
    char target[URL_TARGET_MAX];
    char user[URL_USER_MAX];
    char password[URL_USER_MAX];
    int has_user;
} Url;

// Parses the absolute URL `text`. 0, or -1 with why in `message`.
int url_parse(const char *text, Url *out, char *message, size_t capacity);

// Resolves `reference` (a Location's value: absolute, or relative to `base`) into `out`, with
// RFC 3986's algorithm (section 5.2). User information in it is refused: a redirection does not
// carry credentials. 0, or -1 with why in `message`.
int url_resolve(const Url *base, const char *reference, Url *out, char *message, size_t capacity);

// "host" or "host:port" (the port only when not the scheme's own), as a Host header and a
// CONNECT's target have it; an IPv6 host in brackets. `with_port` nonzero: the port always.
// 0, or -1 when it does not fit.
int url_authority(const Url *url, int with_port, char *out, size_t capacity);

// The URL as text, for messages: scheme, authority and target, never the user information.
int url_format(const Url *url, char *out, size_t capacity);

#endif
