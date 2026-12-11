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

#ifdef ESP_PLATFORM
#include "esp_tls.h"
#if defined(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE)
#include "esp_crt_bundle.h"
#endif
#endif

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
    if (!url) return -LINUX_EINVAL;
    const char *p = NULL;
    if (strncmp(url, "http://", 7) == 0) {
        src->use_tls = 0;
        p = url + 7;
    } else if (strncmp(url, "https://", 8) == 0) {
        src->use_tls = 1;
        p = url + 8;
    } else {
        return -LINUX_EINVAL;
    }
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
        strcpy(src->port, src->use_tls ? "443" : "80");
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
    if (fd >= 0) {
        struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(res);
    return fd;
}

static void drop_sock(Esp32HttpSource *src) {
#ifdef ESP_PLATFORM
    if (src->tls) {
        esp_tls_conn_destroy((esp_tls_t *)src->tls);
        src->tls = NULL;
    }
#endif
    if (src->sock >= 0) {
        close(src->sock);
        src->sock = -1;
    }
}

static int transport_connect(Esp32HttpSource *src) {
    if (src->use_tls) {
#ifdef ESP_PLATFORM
        if (src->tls) return 0;
        esp_tls_cfg_t cfg = {0};
        cfg.timeout_ms = 10000;
#if defined(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE)
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
        int port_num = atoi(src->port);
        if (port_num <= 0) port_num = 443;
        esp_tls_t *tls = esp_tls_init();
        if (!tls) return -1;
        if (esp_tls_conn_new_sync(src->host, (int)strlen(src->host), port_num, &cfg, tls) != 1) {
            esp_tls_conn_destroy(tls);
            return -1;
        }
        src->tls = tls;
        return 0;
#else
        return -1;
#endif
    }
    if (src->sock >= 0) return 0;
    src->sock = connect_host(src);
    return src->sock >= 0 ? 0 : -1;
}

static int transport_send_all(Esp32HttpSource *src, const void *buf, size_t len) {
    const unsigned char *p = buf;
    for (size_t done = 0; done < len;) {
        ssize_t n;
        if (src->use_tls) {
#ifdef ESP_PLATFORM
            n = esp_tls_conn_write((esp_tls_t *)src->tls, p + done, len - done);
            if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) continue;
#else
            return -1;
#endif
        } else {
            n = send(src->sock, p + done, len - done, 0);
        }
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static ssize_t transport_recv(Esp32HttpSource *src, void *buf, size_t cap) {
    if (src->use_tls) {
#ifdef ESP_PLATFORM
        for (;;) {
            ssize_t n = esp_tls_conn_read((esp_tls_t *)src->tls, buf, cap);
            if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) continue;
            return n;
        }
#else
        return -1;
#endif
    }
    return recv(src->sock, buf, cap, 0);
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

static int http_range_once(Esp32HttpSource *src, uint64_t offset, size_t length, void *out, int *out_status) {
    *out_status = 0;
    if (transport_connect(src) < 0) {
        snprintf(src->last_error, sizeof(src->last_error), "connect %s:%s failed", src->host, src->port);
        return -LINUX_EIO;
    }
    char req[768];
    uint64_t end = offset + (uint64_t)length - 1;
    int rlen = src->etag[0]
        ? snprintf(req, sizeof(req),
                   "GET %s HTTP/1.1\r\nHost: %s:%s\r\nRange: bytes=%llu-%llu\r\nIf-Match: %s\r\nConnection: keep-alive\r\n\r\n",
                   src->path, src->host, src->port, (unsigned long long)offset, (unsigned long long)end, src->etag)
        : snprintf(req, sizeof(req),
                   "GET %s HTTP/1.1\r\nHost: %s:%s\r\nRange: bytes=%llu-%llu\r\nConnection: keep-alive\r\n\r\n",
                   src->path, src->host, src->port, (unsigned long long)offset, (unsigned long long)end);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req) || transport_send_all(src, req, (size_t)rlen) < 0) {
        drop_sock(src);
        snprintf(src->last_error, sizeof(src->last_error), "send failed");
        return -LINUX_EIO;
    }

    char hdr[1536];
    size_t hused = 0;
    char *body_start = NULL;
    while (hused + 1 < sizeof(hdr)) {
        ssize_t n = transport_recv(src, hdr + hused, sizeof(hdr) - 1 - hused);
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
        ssize_t n = transport_recv(src, (unsigned char *)out + done, length - done);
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

static int http_put_finish(Esp32HttpSource *dst, char *err_buf, size_t err_cap) {
    char hdr[1024];
    size_t hused = 0;
    char *body_start = NULL;
    while (hused + 1 < sizeof(hdr)) {
        ssize_t n = transport_recv(dst, hdr + hused, sizeof(hdr) - 1 - hused);
        if (n <= 0) break;
        hused += (size_t)n;
        hdr[hused] = '\0';
        body_start = strstr(hdr, "\r\n\r\n");
        if (body_start) break;
    }
    drop_sock(dst);
    if (!body_start) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "incomplete PUT response");
        return -LINUX_EIO;
    }
    int status = 0;
    const char *sp = strchr(hdr, ' ');
    if (sp) status = atoi(sp + 1);
    if (status < 200 || status >= 300) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "PUT HTTP status %d", status);
        return -LINUX_EIO;
    }
    return 0;
}

int esp32_http_put(const char *url, const void *data, size_t size, char *err_buf, size_t err_cap) {
    Esp32HttpSource dst;
    memset(&dst, 0, sizeof(dst));
    dst.sock = -1;
    int err = parse_http_url(url, &dst);
    if (err < 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "invalid URL");
        return err;
    }
    if (transport_connect(&dst) < 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "connect %s:%s failed", dst.host, dst.port);
        return -LINUX_EIO;
    }
    char req[768];
    int rlen = snprintf(req, sizeof(req),
                        "PUT %s HTTP/1.1\r\nHost: %s:%s\r\nContent-Length: %zu\r\nContent-Type: application/octet-stream\r\nConnection: close\r\n\r\n",
                        dst.path, dst.host, dst.port, size);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req) ||
        transport_send_all(&dst, req, (size_t)rlen) < 0 ||
        (size > 0 && transport_send_all(&dst, data, size) < 0)) {
        drop_sock(&dst);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "PUT send failed");
        return -LINUX_EIO;
    }
    return http_put_finish(&dst, err_buf, err_cap);
}

int esp32_http_put_slabs(const char *url, const Esp32HttpSlab *head, size_t total_size,
                         char *err_buf, size_t err_cap) {
    Esp32HttpSource dst;
    memset(&dst, 0, sizeof(dst));
    dst.sock = -1;
    int err = parse_http_url(url, &dst);
    if (err < 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "invalid URL");
        return err;
    }
    if (transport_connect(&dst) < 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "connect %s:%s failed", dst.host, dst.port);
        return -LINUX_EIO;
    }
    char req[768];
    int rlen = snprintf(req, sizeof(req),
                        "PUT %s HTTP/1.1\r\nHost: %s:%s\r\nContent-Length: %zu\r\nContent-Type: application/octet-stream\r\nConnection: close\r\n\r\n",
                        dst.path, dst.host, dst.port, total_size);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req) || transport_send_all(&dst, req, (size_t)rlen) < 0) {
        drop_sock(&dst);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "PUT header send failed");
        return -LINUX_EIO;
    }
    for (const Esp32HttpSlab *s = head; s; s = s->next) {
        if (s->len && transport_send_all(&dst, s->data, s->len) < 0) {
            drop_sock(&dst);
            if (err_buf && err_cap) snprintf(err_buf, err_cap, "PUT body send failed");
            return -LINUX_EIO;
        }
    }
    return http_put_finish(&dst, err_buf, err_cap);
}
