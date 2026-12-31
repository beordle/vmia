#ifndef ELF_RUNTIME_CORE_SNAPSHOT_POSTCOPY_H
#define ELF_RUNTIME_CORE_SNAPSHOT_POSTCOPY_H

// Host-independent Post-copy Live Migration wire protocol (VMIAPC01) and SnapshotSource adapter
// (refactor/43-lazy-snapshot-cos.md, Section 6.2).
//
// Transport-agnostic: runs over TCP (host/posix/postcopy_tcp.h), Unix sockets, or WebSocket
// (embed/js/postcopy.mjs for Wasm as both source and destination).
//
// Wire format (little-endian):
//   Server -> Client handshake on connect:
//     [8B "VMIAPC01"][u64 total_size][u64 head_size][head_size bytes]
//   Client -> Server requests:
//     OP_FETCH (1): [u8 1][u64 offset][u64 length]
//       Server reply: [u8 status (0=OK)][u64 actual_len][actual_len bytes]
//     OP_DONE  (2): [u8 2]
//       Server reply: [u8 status (0=OK)], then server closes cleanly.

#include "core/host_sync.h"
#include "core/snapshot/lazy.h"

#include <stddef.h>
#include <stdint.h>

enum {
    SNAPSHOT_POSTCOPY_OP_FETCH = 1,
    SNAPSHOT_POSTCOPY_OP_DONE = 2,
    SNAPSHOT_POSTCOPY_DEFAULT_HEAD = 512u * 1024u, // 512 KiB eager head (what is not the memory of the pool)
};

typedef struct SnapshotPostCopyTransport {
    // Returns 0 on full transfer, or a negative Linux errno.
    int (*read_exact)(void *ctx, void *out, size_t len);
    int (*write_exact)(void *ctx, const void *data, size_t len);
    void (*close)(void *ctx);
    void *ctx;
} SnapshotPostCopyTransport;

typedef struct {
    SnapshotPostCopyTransport transport;
    KernelMutex lock;
    uint64_t total_size;
    unsigned char *head;
    size_t head_size;
    int finished;
    uint64_t fetch_ops;
    uint64_t fetch_bytes;
} SnapshotPostCopySource;

// Source side (Page Server): pushes handshake + `head_bytes` (0 = SNAPSHOT_POSTCOPY_DEFAULT_HEAD)
// eagerly so the target starts immediately, then serves OP_FETCH until OP_DONE or EOF.
// Returns 0 on clean completion, or a negative Linux errno.
int snapshot_postcopy_serve(const SnapshotPostCopyTransport *transport,
                            const unsigned char *snapshot, size_t size, size_t head_bytes);

// Target side (Client): reads handshake + eager head into RAM and initializes `out_source`.
// Reads inside `[0, head_size)` are served from RAM with 0 RTT; cold reads send OP_FETCH.
int snapshot_postcopy_client_init(SnapshotSource *out_source, SnapshotPostCopySource *backing,
                                  SnapshotPostCopyTransport transport);

// Sends OP_DONE and closes the transport (idempotent, thread-safe), leaving `backing->head`
// intact until snapshot_postcopy_client_destroy(). Safe to pass via snapshot_postcopy_on_drained.
void snapshot_postcopy_client_finish(SnapshotPostCopySource *backing);
void snapshot_postcopy_on_drained(void *context);

// Sends OP_DONE (idempotent), closes the transport, and frees the cached head buffer.
void snapshot_postcopy_client_destroy(SnapshotPostCopySource *backing);

// Parses `[tcp://]HOST:PORT` into `host` and `*port`. Returns 0 or -LINUX_EINVAL.
int snapshot_postcopy_parse_tcp(const char *url, char *host, size_t host_cap, uint16_t *port);

// Returns the expected concurrent member count for `snapshot` (1 for single-process, N for
// SNAPSHOT_SESSION) so TCP page servers know when all target workers have connected.
unsigned snapshot_postcopy_expected_members(const unsigned char *snapshot, size_t size);

// Returns nonzero when a multi-connection page server has finished its grace window after
// serving all expected members (`active == 0` and `idle_ms` exceeded the grace period).
int snapshot_postcopy_server_done(unsigned expected_members, int served, int active, int idle_ms);

#endif
