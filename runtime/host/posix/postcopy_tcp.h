#ifndef ELF_RUNTIME_HOST_POSIX_POSTCOPY_TCP_H
#define ELF_RUNTIME_HOST_POSIX_POSTCOPY_TCP_H

// POSIX TCP transport for Post-copy Live Migration (core/snapshot/postcopy.h).
// Shared by Linux and macOS (Rosetta + AArch64) workers and CLI.

#include "core/snapshot/postcopy.h"

#include <stddef.h>
#include <stdint.h>

// Parses "tcp://HOST:PORT" or "HOST:PORT" into `host` and `*port`. Returns 0 or negative Linux errno.
int posix_postcopy_parse_tcp(const char *url, char *host, size_t host_cap, uint16_t *port);

// Serves `snapshot[0..size)` on TCP `bind_addr` ("tcp://HOST:PORT" or "HOST:PORT") using VMIAPC01.
// Supports concurrent connections (e.g. probe + multi-process session workers); exits cleanly once
// a client sends OP_DONE or after serving when all active clients finish.
int posix_postcopy_serve_tcp(const char *bind_addr, const unsigned char *snapshot, size_t size,
                             size_t head_bytes, char *err, size_t err_cap);

// Serves a local snapshot file on TCP `bind_addr` (mmap'd read-only, then served via VMIAPC01).
int posix_postcopy_serve_file_tcp(const char *bind_addr, const char *path,
                                  char *err, size_t err_cap);

// Connects to a VMIAPC01 TCP Page Server at `url` ("tcp://HOST:PORT") and initializes `out_source`.
int posix_postcopy_connect_tcp(const char *url, SnapshotSource *out_source,
                               SnapshotPostCopySource *backing, char *err, size_t err_cap);

#endif
