#include "host/esp32/http_source.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"

#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

// Parses RFC 7231 IMF-fixdate ("Wed, 09 Dec 2026 03:18:40 GMT") and seeds the ESP32 RTC
// if wall-clock time is still unset (< 2024-01-01). Zero extra RTT fallback when UDP 123 is blocked.
static void maybe_sync_rtc_from_http_date(const char *v, size_t len) {
    if (time(NULL) >= 1704067200LL || len < 25) return;
    static const char *const months[12] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    const char *comma = memchr(v, ',', len);
    if (!comma || (size_t)(comma - v) + 22 > len) return;
    const char *p = comma + 1;
    while (*p == ' ') ++p;
    int day = atoi(p);
    p = strchr(p, ' ');
    if (!p) return;
    while (*p == ' ') ++p;
    int mon = -1;
    for (int i = 0; i < 12; ++i)
        if (memcmp(p, months[i], 3) == 0) { mon = i; break; }
    if (mon < 0) return;
    int year = 0, hh = 0, mm = 0, ss = 0;
    if (sscanf(p + 3, " %d %d:%d:%d", &year, &hh, &mm, &ss) != 4 || year < 2024) return;
    // Civil date to Unix epoch (Howard Hinnant algorithm, UTC).
    int y = year - (mon < 2 ? 1 : 0);
    int era = y / 400;
    int yoe = y - era * 400;
    int doy = (153 * (mon + (mon >= 2 ? -2 : 10)) + 2) / 5 + day - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + doe - 719468;
    int64_t sec = days * 86400 + hh * 3600 + mm * 60 + ss;
    struct timeval tv = {.tv_sec = (time_t)sec, .tv_usec = 0};
    settimeofday(&tv, NULL);
}

static int parse_http_url(const char *url, Esp32HttpSource *src) {
    if (!url || strncmp(url, "http://", 7) != 0) return -LINUX_EINVAL;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : p + strlen(p);
    const char *colon = NULL;
    for (const char *c = p; c < host_end; ++c) {
        if (*c == ':') { colon = c; break; }
    }
    size_t hlen = colon ? (size_t)(colon - p) : (size_t)(host_end - p);
    if (!hlen || hlen >= sizeof(src->host)) return -LINUX_EINVAL;
    memcpy(src->host, p, hlen);
    src->host[hlen] = '\0';
    if (colon) {
        size_t plen = (size_t)(host_end - colon - 1);
        if (!plen || plen >= sizeof(src->port)) return -LINUX_EINVAL;
        memcpy(src->port, colon + 1, plen);
        src->port[plen] = '\0';
    } else {
        strcpy(src->port, "80");
    }
    if (slash) {
        size_t pathlen = strlen(slash);
        if (pathlen >= sizeof(src->path)) return -LINUX_EINVAL;
        memcpy(src->path, slash, pathlen + 1);
    } else {
        strcpy(src->path, "/");
    }
    return 0;
}

static int connect_host(const Esp32HttpSource *src) {
    struct addrinfo hints = {0};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(src->host, src->port, &hints, &res) != 0 || !res) return -1;
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int send_all(int fd, const char *buf, size_t len) {
    for (size_t done = 0; done < len;) {
        ssize_t n = send(fd, buf + done, len - done, 0);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int ci_starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        unsigned char a = (unsigned char)*s++;
        unsigned char b = (unsigned char)*prefix++;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static void drop_sock(Esp32HttpSource *src) {
    if (src->sock >= 0) {
        close(src->sock);
        src->sock = -1;
    }
}

static int http_range_once(Esp32HttpSource *src, uint64_t offset, size_t length, void *out, int *out_status) {
    *out_status = 0;
    if (src->sock < 0) src->sock = connect_host(src);
    if (src->sock < 0) {
        snprintf(src->last_error, sizeof(src->last_error), "connect %s:%s failed", src->host, src->port);
        return -LINUX_EIO;
    }
    int fd = src->sock;
    char req[768];
    uint64_t end = offset + (uint64_t)length - 1;
    int rlen = src->etag[0]
        ? snprintf(req, sizeof(req),
                   "GET %s HTTP/1.1\r\nHost: %s:%s\r\nRange: bytes=%llu-%llu\r\nIf-Match: %s\r\nConnection: keep-alive\r\n\r\n",
                   src->path, src->host, src->port, (unsigned long long)offset, (unsigned long long)end, src->etag)
        : snprintf(req, sizeof(req),
                   "GET %s HTTP/1.1\r\nHost: %s:%s\r\nRange: bytes=%llu-%llu\r\nConnection: keep-alive\r\n\r\n",
                   src->path, src->host, src->port, (unsigned long long)offset, (unsigned long long)end);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req) || send_all(fd, req, (size_t)rlen) < 0) {
        drop_sock(src);
        snprintf(src->last_error, sizeof(src->last_error), "send failed");
        return -LINUX_EIO;
    }

    char hdr[1536];
    size_t hused = 0;
    char *body_start = NULL;
    while (hused + 1 < sizeof(hdr)) {
        ssize_t n = recv(fd, hdr + hused, sizeof(hdr) - 1 - hused, 0);
        if (n <= 0) break;
        hused += (size_t)n;
        hdr[hused] = '\0';
        body_start = strstr(hdr, "\r\n\r\n");
        if (body_start) break;
    }
    if (!body_start) {
        drop_sock(src);
        snprintf(src->last_error, sizeof(src->last_error), "incomplete HTTP headers");
        return -LINUX_EIO;
    }

    // Parse status line: HTTP/1.x NNN ...
    int status = 0;
    const char *sp = strchr(hdr, ' ');
    if (sp) status = atoi(sp + 1);
    *out_status = status;

    // Parse ETag, Date, Content-Range, Connection headers.
    int server_close = 0;
    char *line = strstr(hdr, "\r\n");
    while (line && line < body_start) {
        line += 2;
        char *eol = strstr(line, "\r\n");
        if (!eol || line >= body_start) break;
        if (ci_starts_with(line, "etag:")) {
            const char *v = line + 5;
            while (v < eol && (*v == ' ' || *v == '\t')) ++v;
            size_t vl = (size_t)(eol - v);
            if (vl > 0 && vl < sizeof(src->etag) && !src->etag[0]) {
                memcpy(src->etag, v, vl);
                src->etag[vl] = '\0';
            }
        } else if (ci_starts_with(line, "date:")) {
            const char *v = line + 5;
            while (v < eol && (*v == ' ' || *v == '\t')) ++v;
            maybe_sync_rtc_from_http_date(v, (size_t)(eol - v));
        } else if (ci_starts_with(line, "content-range:")) {
            const char *slash = memchr(line, '/', (size_t)(eol - line));
            if (slash && slash + 1 < eol) {
                uint64_t total = strtoull(slash + 1, NULL, 10);
                if (total > 0) src->total_size = total;
            }
        } else if (ci_starts_with(line, "connection:")) {
            const char *v = line + 11;
            while (v < eol && (*v == ' ' || *v == '\t')) ++v;
            if (ci_starts_with(v, "close")) server_close = 1;
        }
        line = eol;
    }

    if (status != 206) {
        drop_sock(src);
        snprintf(src->last_error, sizeof(src->last_error), "HTTP status %d", status);
        return status == 412 ? -LINUX_ESTALE : -LINUX_EIO;
    }

    body_start += 4;
    size_t already = hused - (size_t)(body_start - hdr);
    if (already > length) already = length;
    if (already) memcpy(out, body_start, already);

    size_t done = already;
    while (done < length) {
        ssize_t n = recv(fd, (unsigned char *)out + done, length - done, 0);
        if (n <= 0) break;
        done += (size_t)n;
    }
    if (server_close || done != length) drop_sock(src);
    if (done != length) {
        snprintf(src->last_error, sizeof(src->last_error), "short body (%zu/%zu)", done, length);
        return -LINUX_EIO;
    }
    src->range_requests++;
    src->bytes_read += done;
    return 0;
}

static int esp32_http_read(void *ctx, uint64_t offset, size_t length, void *out) {
    Esp32HttpSource *src = ctx;
    if (!src || !length) return 0;
    int64_t t0 = host_clock_monotonic_ns();
    for (int attempt = 0; attempt < 4; ++attempt) {
        int status = 0;
        int err = http_range_once(src, offset, length, out, &status);
        if (err == 0) {
            src->read_ns += (uint64_t)(host_clock_monotonic_ns() - t0);
            return 0;
        }
        if (status == 412) {
            src->read_ns += (uint64_t)(host_clock_monotonic_ns() - t0);
            return -LINUX_ESTALE;
        }
        if (status != 503 && status != 0) {
            src->read_ns += (uint64_t)(host_clock_monotonic_ns() - t0);
            return err;
        }
    }
    src->read_ns += (uint64_t)(host_clock_monotonic_ns() - t0);
    return -LINUX_EIO;
}

int esp32_http_source_init(SnapshotSource *out, Esp32HttpSource *src, const char *url) {
    memset(src, 0, sizeof(*src));
    src->sock = -1;
    int err = parse_http_url(url, src);
    if (err < 0) return err;
    unsigned char probe = 0;
    err = esp32_http_read(src, 0, 1, &probe);
    if (err < 0 || src->total_size == 0) {
        drop_sock(src);
        return err < 0 ? err : -LINUX_EIO;
    }
    out->size = src->total_size;
    out->read = esp32_http_read;
    out->context = src;
    return 0;
}

void esp32_http_source_close(Esp32HttpSource *src) {
    if (src) drop_sock(src);
}
