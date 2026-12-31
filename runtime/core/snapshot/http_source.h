#ifndef ELF_RUNTIME_CORE_SNAPSHOT_HTTP_SOURCE_H
#define ELF_RUNTIME_CORE_SNAPSHOT_HTTP_SOURCE_H

// HTTP/HTTPS Range SnapshotSource (refactor/11-snapshot.md, "惰性恢复").
//
// Backed by core/fetch/fetch.h (Mbed TLS + host cert trust + proxy support), so S3, Tencent COS,
// MinIO, or any static HTTP server supporting RFC 9110 Range requests and ETag works identically
// on Linux, macOS and Windows.

#include "core/fetch/fetch.h"
#include "core/fs/imagefs.h"
#include "core/host_sync.h"
#include "core/snapshot/lazy.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    FetchSettings settings;
    FetchRangeSession *session; // HTTP/1.1 Keep-Alive connection reused across Range reads
    KernelMutex lock;
    char *url;
    char etag[256];
    uint64_t size;
    int allow_http;
    char last_error[256];
} SnapshotHttpSource;

// Probes the remote object at `url` (via a 1-byte Range request) to learn its exact total size
// and ETag, then initializes `source`. Subsequent reads automatically send `If-Match: <etag>` so
// an object overwritten mid-restore fails cleanly instead of mixing snapshots.
// Returns 0 or a negative Linux errno (with details in `backing->last_error`).
int snapshot_source_http_init(SnapshotSource *source, SnapshotHttpSource *backing,
                              const FetchSettings *settings, const char *url, int allow_http);
void snapshot_source_http_destroy(SnapshotHttpSource *backing);
// In a process forked while nothing was read: its reads are on a connection of its own.
void snapshot_source_http_forked(SnapshotHttpSource *backing);

// KernelSnapshotRestore.open_base_source callback backed by SnapshotHttpSource (supports http/https).
int snapshot_http_open_base_source(void *host, const char *url, const char *etag,
                                   SnapshotSource *out_source, void **out_handle,
                                   void (**out_close)(void *handle));

// HTTP/COS-backed ELFROOT3 rootfs pack (43-lazy-snapshot-cos.md, Section 4):
// Fetches only the ELFROOT3 index + touched 1 MiB blocks via HTTP 206 Range + ETag.
typedef struct {
    SnapshotHttpSource http;
    SnapshotSource source;
    KernelImageBlockCache cache;
    KernelImageFs image;
    int open;
} SnapshotHttpImageFs;

int snapshot_http_imagefs_open(SnapshotHttpImageFs *out, const char *url, char *err, size_t err_cap);
void snapshot_http_imagefs_destroy(SnapshotHttpImageFs *out);

#endif
