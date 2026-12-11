#ifndef ELF_RUNTIME_HOST_WIN32_POSTCOPY_TCP_H
#define ELF_RUNTIME_HOST_WIN32_POSTCOPY_TCP_H

// Windows forwarding wrapper over host/common/postcopy_tcp.h.
#include "host/common/postcopy_tcp.h"

static inline int win32_postcopy_serve_file_tcp(const char *bind_addr, const char *path,
                                                char *err, size_t err_cap) {
    return host_postcopy_serve_file_tcp(bind_addr, path, err, err_cap);
}

static inline int win32_postcopy_connect_tcp(const char *url, SnapshotSource *out_source,
                                             SnapshotPostCopySource *backing, char *err, size_t err_cap) {
    return host_postcopy_connect_tcp(url, out_source, backing, err, err_cap);
}

#endif
