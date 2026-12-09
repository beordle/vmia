#ifndef ELF_RUNTIME_HOST_POSIX_POSTCOPY_TCP_H
#define ELF_RUNTIME_HOST_POSIX_POSTCOPY_TCP_H

// POSIX forwarding wrapper over host/common/postcopy_tcp.h.
#include "host/common/postcopy_tcp.h"

static inline int posix_postcopy_parse_tcp(const char *url, char *host, size_t host_cap, uint16_t *port) {
    return snapshot_postcopy_parse_tcp(url, host, host_cap, port);
}

static inline int posix_postcopy_serve_tcp(const char *bind_addr, const unsigned char *snapshot, size_t size,
                                           size_t head_bytes, char *err, size_t err_cap) {
    return host_postcopy_serve_tcp(bind_addr, snapshot, size, head_bytes, err, err_cap);
}

static inline int posix_postcopy_serve_file_tcp(const char *bind_addr, const char *path,
                                                char *err, size_t err_cap) {
    return host_postcopy_serve_file_tcp(bind_addr, path, err, err_cap);
}

static inline int posix_postcopy_connect_tcp(const char *url, SnapshotSource *out_source,
                                             SnapshotPostCopySource *backing, char *err, size_t err_cap) {
    return host_postcopy_connect_tcp(url, out_source, backing, err, err_cap);
}

#endif
