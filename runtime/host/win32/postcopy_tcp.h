#ifndef ELF_RUNTIME_HOST_WIN32_POSTCOPY_TCP_H
#define ELF_RUNTIME_HOST_WIN32_POSTCOPY_TCP_H

// Windows Winsock2 TCP transport for Post-copy Live Migration (core/snapshot/postcopy.h).

#include "core/snapshot/postcopy.h"

#include <stddef.h>
#include <stdint.h>

int win32_postcopy_serve_file_tcp(const char *bind_addr, const char *path,
                                  char *err, size_t err_cap);

int win32_postcopy_connect_tcp(const char *url, SnapshotSource *out_source,
                               SnapshotPostCopySource *backing, char *err, size_t err_cap);

#endif
