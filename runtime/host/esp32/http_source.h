#ifndef ELF_RUNTIME_HOST_ESP32_HTTP_SOURCE_H
#define ELF_RUNTIME_HOST_ESP32_HTTP_SOURCE_H

// HTTP/1.1 206 Range + If-Match ETag SnapshotSource over lwIP BSD sockets for ESP32-S3.
// Keeps memory footprint tiny (< 8 KiB stack/struct) and supports 503 retries.

#include "core/snapshot/lazy.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int sock;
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

// Probes `url` (http://host[:port]/path) via a 1-byte Range request to learn total_size & ETag,
// and populates `out` as a SnapshotSource. Returns 0 on success or negative Linux errno.
int esp32_http_source_init(SnapshotSource *out, Esp32HttpSource *src, const char *url);
void esp32_http_source_close(Esp32HttpSource *src);

#endif
