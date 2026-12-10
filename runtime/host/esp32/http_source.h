#ifndef ELF_RUNTIME_HOST_ESP32_HTTP_SOURCE_H
#define ELF_RUNTIME_HOST_ESP32_HTTP_SOURCE_H

// HTTP/HTTPS (TLS) 1.1 206 Range + If-Match ETag SnapshotSource and PUT uploader for ESP32-S3.
// Keeps memory footprint tiny (< 8 KiB stack/struct) and supports 503 retries.

#include "core/snapshot/lazy.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int sock;
    int use_tls;
    void *tls; // esp_tls_t * when use_tls != 0 on ESP_PLATFORM
    char host[128];
    char port[16];
    char path[256];
    char etag[128];
    uint64_t total_size;
    uint32_t range_requests;
    uint64_t bytes_read;
    uint64_t read_ns;
    char last_error[128];
} Esp32HttpSource;

// Probes `url` (http:// or https://) via a 1-byte Range request to learn total_size & ETag,
// and populates `out` as a SnapshotSource. Returns 0 on success or negative Linux errno.
int esp32_http_source_init(SnapshotSource *out, Esp32HttpSource *src, const char *url);
void esp32_http_source_close(Esp32HttpSource *src);

// Linked slab list for fragmentation-free HTTP/HTTPS PUT uploads on 8 MiB PSRAM.
typedef struct Esp32HttpSlab {
    struct Esp32HttpSlab *next;
    size_t len;
    unsigned char data[];
} Esp32HttpSlab;

// Uploads `size` bytes via HTTP/HTTPS PUT to `url` (for bidirectional live migration out of ESP32).
// Returns 0 on 2xx success or negative Linux errno.
int esp32_http_put(const char *url, const void *data, size_t size, char *err_buf, size_t err_cap);
int esp32_http_put_slabs(const char *url, const Esp32HttpSlab *head, size_t total_size,
                         char *err_buf, size_t err_cap);

#endif
