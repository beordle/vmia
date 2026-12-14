// URLs as fetching takes them (core/fetch/url.h, refactor/34-fetch.md).

#include "core/fetch/url.h"

#include <stdarg.h>
#include <stdio.h>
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

static int is_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int is_digit(int c) { return c >= '0' && c <= '9'; }
static int is_hex(int c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
static int hex_value(int c) { return is_digit(c) ? c - '0' : lower(c) - 'a' + 10; }

static unsigned default_port(const char *scheme) { return strcmp(scheme, "https") ? 80 : 443; }

// The length of the scheme that starts `text` ("http" of "http://..."), or 0 when it has none
// (RFC 3986: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":", before any '/', '?' or '#').
static size_t scheme_length(const char *text) {
    if (!is_alpha((unsigned char)text[0])) return 0;
    size_t n = 1;
    while (is_alpha((unsigned char)text[n]) || is_digit((unsigned char)text[n]) || text[n] == '+' || text[n] == '-' ||
           text[n] == '.')
        ++n;
    return text[n] == ':' ? n : 0;
}

// Percent-decodes `length` bytes of `text` into `out` (NUL-terminated). -1 for a bad escape, a
// NUL, or no room.
static int decode(const char *text, size_t length, char *out, size_t capacity) {
    size_t n = 0;
    for (size_t i = 0; i < length; ++i) {
        int c = (unsigned char)text[i];
        if (c == '%') {
            if (i + 2 >= length || !is_hex((unsigned char)text[i + 1]) || !is_hex((unsigned char)text[i + 2])) return -1;
            c = hex_value((unsigned char)text[i + 1]) * 16 + hex_value((unsigned char)text[i + 2]);
            i += 2;
            if (!c) return -1;
        }
        if (n + 1 >= capacity) return -1;
        out[n++] = (char)c;
    }
    out[n] = 0;
    return 0;
}

// Copies the path and query `text` (`length` bytes, the fragment already cut off) into `out`:
// a space and bytes past 0x7e percent-encoded, a control character refused. -1 when refused or
// too long.
static int encode(const char *text, size_t length, char *out, size_t capacity) {
    static const char digits[] = "0123456789ABCDEF";
    size_t n = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned c = (unsigned char)text[i];
        if (c < 0x20 || c == 0x7f) return -1;
        if (c == ' ' || c > 0x7e) {
            if (n + 3 >= capacity) return -1;
            out[n++] = '%';
            out[n++] = digits[c >> 4];
            out[n++] = digits[c & 15];
        } else {
            if (n + 1 >= capacity) return -1;
            out[n++] = (char)c;
        }
    }
    out[n] = 0;
    return 0;
}

// Removes the last segment of the output `out` (`*n` bytes) and the '/' before it.
static void drop_last_segment(const char *out, size_t *n) {
    while (*n && out[*n - 1] != '/') --*n;
    if (*n) --*n;
}

// Removes the dot segments of the path `path` in place (RFC 3986, section 5.2.4: steps A to E).
// The output is never longer than the input.
static void remove_dot_segments(char *path) {
    char out[URL_TARGET_MAX];
    size_t n = 0;
    const char *in = path;
    while (*in) {
        if (!strncmp(in, "../", 3)) in += 3;
        else if (!strncmp(in, "./", 2)) in += 2;
        else if (!strncmp(in, "/./", 3)) in += 2;
        else if (!strcmp(in, "/.")) in += 2, out[n++] = '/';
        else if (!strncmp(in, "/../", 4)) in += 3, drop_last_segment(out, &n);
        else if (!strcmp(in, "/..")) in += 3, drop_last_segment(out, &n), out[n++] = '/';
        else if (!strcmp(in, ".") || !strcmp(in, "..")) in += strlen(in);
        else {
            if (*in == '/') out[n++] = *in++;
            while (*in && *in != '/') out[n++] = *in++;
        }
    }
    memcpy(path, out, n);
    path[n] = 0;
}

// The request target of the path and query `text` (`length` bytes, no fragment): encoded, the
// path's dot segments removed, "/" for an empty path.
static int make_target(const char *text, size_t length, char *out, size_t capacity) {
    // Zeros past the end: the analyzer does not see that strncmp in remove_dot_segments stops there.
    char raw[URL_TARGET_MAX] = "";
    if (encode(text, length, raw, sizeof(raw))) return -1;
    char *query = strchr(raw, '?');
    char saved[URL_TARGET_MAX] = "";
    if (query) {
        snprintf(saved, sizeof(saved), "%s", query);
        *query = 0;
    }
    remove_dot_segments(raw);
    int written = snprintf(out, capacity, "%s%s%s", *raw == '/' ? "" : "/", raw, saved);
    return written < 0 || (size_t)written >= capacity ? -1 : 0;
}

// The authority `text` (`length` bytes: [user[:password]@]host[:port]) into `out`.
static int parse_authority(const char *text, size_t length, Url *out, char *message, size_t capacity) {
    const char *end = text + length;
    const char *at = NULL;
    for (const char *p = text; p < end; ++p)
        if (*p == '@') at = p;
    if (at) {
        const char *colon = memchr(text, ':', (size_t)(at - text));
        size_t user_length = (size_t)((colon ? colon : at) - text);
        if (decode(text, user_length, out->user, sizeof(out->user)) ||
            (colon && decode(colon + 1, (size_t)(at - colon - 1), out->password, sizeof(out->password))))
            return fail(message, capacity, "the user information is not valid");
        out->has_user = 1;
        length -= (size_t)(at + 1 - text);
        text = at + 1;
    }
    const char *host_end;
    size_t host_length;
    if (text < end && *text == '[') {
        const char *close = memchr(text, ']', length);
        if (!close) return fail(message, capacity, "an IPv6 address has no ']'");
        host_length = (size_t)(close - text - 1);
        int colons = 0;
        for (const char *p = text + 1; p < close; ++p) {
            if (*p == ':') ++colons;
            else if (!is_hex((unsigned char)*p) && *p != '.') return fail(message, capacity, "the IPv6 address is not valid");
        }
        if (colons < 2 || host_length >= sizeof(out->host)) return fail(message, capacity, "the IPv6 address is not valid");
        memcpy(out->host, text + 1, host_length);
        out->ipv6 = 1;
        host_end = close + 1;
        if (host_end < end && *host_end != ':') return fail(message, capacity, "the IPv6 address is not valid");
    } else {
        const char *colon = memchr(text, ':', length);
        host_end = colon ? colon : end;
        host_length = (size_t)(host_end - text);
        if (!host_length) return fail(message, capacity, "the URL has no host");
        if (host_length >= sizeof(out->host)) return fail(message, capacity, "the host's name is too long");
        for (size_t i = 0; i < host_length; ++i) {
            int c = (unsigned char)text[i];
            if (!is_alpha(c) && !is_digit(c) && c != '-' && c != '.' && c != '_')
                return fail(message, capacity, "the host's name is not valid");
        }
        memcpy(out->host, text, host_length);
    }
    out->host[host_length] = 0;
    for (char *p = out->host; *p; ++p) *p = (char)lower((unsigned char)*p);
    out->port = default_port(out->scheme);
    if (host_end < end) {
        // ":port", one to five digits, 1 to 65535.
        const char *digits = host_end + 1;
        size_t count = (size_t)(end - digits);
        if (!count || count > 5) return fail(message, capacity, "the port is not valid");
        unsigned port = 0;
        for (size_t i = 0; i < count; ++i) {
            if (!is_digit((unsigned char)digits[i])) return fail(message, capacity, "the port is not valid");
            port = port * 10 + (unsigned)(digits[i] - '0');
        }
        if (!port || port > 65535) return fail(message, capacity, "the port is not valid");
        out->port = port;
    }
    return 0;
}

int url_parse(const char *text, Url *out, char *message, size_t capacity) {
    memset(out, 0, sizeof(*out));
    size_t scheme = scheme_length(text);
    if (!scheme || scheme >= sizeof(out->scheme)) return fail(message, capacity, "not an http or https URL");
    for (size_t i = 0; i < scheme; ++i) out->scheme[i] = (char)lower((unsigned char)text[i]);
    if (strcmp(out->scheme, "http") && strcmp(out->scheme, "https"))
        return fail(message, capacity, "not an http or https URL");
    if (strncmp(text + scheme, "://", 3)) return fail(message, capacity, "the URL has no host");
    const char *authority = text + scheme + 3;
    size_t authority_length = strcspn(authority, "/?#");
    if (parse_authority(authority, authority_length, out, message, capacity)) return -1;
    const char *rest = authority + authority_length;
    if (make_target(rest, strcspn(rest, "#"), out->target, sizeof(out->target)))
        return fail(message, capacity, "the URL's path has a control character, or is too long");
    return 0;
}

int url_resolve(const Url *base, const char *reference, Url *out, char *message, size_t capacity) {
    // Absolute ("https://...") or network-path ("//host/...") references are whole URLs.
    if (scheme_length(reference) || !strncmp(reference, "//", 2)) {
        char whole[URL_TARGET_MAX + URL_HOST_MAX + 32];
        int written = scheme_length(reference) ? snprintf(whole, sizeof(whole), "%s", reference)
                                               : snprintf(whole, sizeof(whole), "%s:%s", base->scheme, reference);
        if (written < 0 || (size_t)written >= sizeof(whole)) return fail(message, capacity, "the location is too long");
        if (url_parse(whole, out, message, capacity)) return -1;
        if (out->has_user) return fail(message, capacity, "the location has user information");
        return 0;
    }
    memset(out, 0, sizeof(*out));
    memcpy(out->scheme, base->scheme, sizeof(out->scheme));
    memcpy(out->host, base->host, sizeof(out->host));
    out->port = base->port;
    out->ipv6 = base->ipv6;
    size_t length = strcspn(reference, "#");
    size_t path_length = strcspn(reference, "?#");
    const char *base_query = strchr(base->target, '?');
    size_t base_path_length = base_query ? (size_t)(base_query - base->target) : strlen(base->target);
    char merged[2 * URL_TARGET_MAX];
    int written;
    if (!path_length) {
        // The base's path; the reference's query if it has one, else the base's.
        if (length) written = snprintf(merged, sizeof(merged), "%.*s%.*s", (int)base_path_length, base->target,
                                       (int)length, reference);
        else written = snprintf(merged, sizeof(merged), "%s", base->target);
    } else if (reference[0] == '/') {
        written = snprintf(merged, sizeof(merged), "%.*s", (int)length, reference);
    } else {
        // The base's path up to its last '/', then the reference.
        size_t directory = base_path_length;
        while (directory && base->target[directory - 1] != '/') --directory;
        written = snprintf(merged, sizeof(merged), "%.*s%.*s", (int)directory, base->target, (int)length, reference);
    }
    if (written < 0 || (size_t)written >= sizeof(merged)) return fail(message, capacity, "the location is too long");
    if (make_target(merged, (size_t)written, out->target, sizeof(out->target)))
        return fail(message, capacity, "the location has a control character, or is too long");
    return 0;
}

int url_authority(const Url *url, int with_port, char *out, size_t capacity) {
    const char *open = url->ipv6 ? "[" : "", *close = url->ipv6 ? "]" : "";
    int written = with_port || url->port != default_port(url->scheme)
                      ? snprintf(out, capacity, "%s%s%s:%u", open, url->host, close, url->port)
                      : snprintf(out, capacity, "%s%s%s", open, url->host, close);
    return written < 0 || (size_t)written >= capacity ? -1 : 0;
}

int url_format(const Url *url, char *out, size_t capacity) {
    char authority[URL_HOST_MAX + 16];
    if (url_authority(url, 0, authority, sizeof(authority))) return -1;
    int written = snprintf(out, capacity, "%s://%s%s", url->scheme, authority, url->target);
    return written < 0 || (size_t)written >= capacity ? -1 : 0;
}
