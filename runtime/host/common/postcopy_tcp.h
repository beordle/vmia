#pragma once

// Shared POSIX / WinSock2 TCP transport for Post-copy Live Migration (core/snapshot/postcopy.h).

#include "core/snapshot/postcopy.h"

#include <stddef.h>
#include <stdint.h>

int host_postcopy_serve_tcp(const char *bind_addr, const unsigned char *snapshot, size_t size,
                            size_t head_bytes, char *err, size_t err_cap);

int host_postcopy_serve_file_tcp(const char *bind_addr, const char *path,
                                 char *err, size_t err_cap);

int host_postcopy_connect_tcp(const char *url, SnapshotSource *out_source,
                              SnapshotPostCopySource *backing, char *err, size_t err_cap);
