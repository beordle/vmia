#ifndef ELF_RUNTIME_WAYLAND_H
#define ELF_RUNTIME_WAYLAND_H

// The Wayland compositor (refactor/40-display.md). Guests speak Wayland, on every host; what a host
// adds is where the pixels go (HostDisplayHal: Cocoa windows on macOS, a canvas in a browser) and
// where the connections come from (WaylandIo: the host's own AF_UNIX sockets for a guest whose
// sockets are the host's, wayland_posix.c; the instance's sockets otherwise, display/wayland_kernel.c).
// The compositor is single-threaded: wayland_compositor_dispatch and everything but the callbacks of
// wayland_compositor_callbacks run on one thread, the runner's.

#include "display_hal.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WaylandCompositor WaylandCompositor;

// What a WaylandIo call returns when it would have to wait.
enum { WAYLAND_IO_AGAIN = -2 };

// Files are the runner's: a connection, a file a client sent, one the compositor made. Each call
// returns what is said or a negative number: WAYLAND_IO_AGAIN, or any other for a failure. None waits.
typedef struct {
    void *ctx;
    // Bytes from connection `conn` into `buffer`, and the files that came with them (at most
    // `capacity`, *count of them, the compositor's to close). 0 at the end of the connection.
    int64_t (*receive)(void *ctx, int64_t conn, void *buffer, size_t length, int64_t *files, size_t capacity,
                       size_t *count);
    // Bytes to `conn`, with `count` files (still the compositor's): how many it took.
    int64_t (*send)(void *ctx, int64_t conn, const void *buffer, size_t length, const int64_t *files, size_t count);
    void (*close)(void *ctx, int64_t file);
    // A view of `file`'s first `size` bytes for reading (a wl_shm pool), NULL when it has none.
    const void *(*map)(void *ctx, int64_t file, size_t size);
    void (*unmap)(void *ctx, const void *view, size_t size);
    // Optional (NULL: a view always shows what the client wrote): before the compositor reads
    // [offset, offset + length) through a view of `file`.
    void (*fetch)(void *ctx, int64_t file, size_t offset, size_t length);
    // Optional: returns the virtio-gpu resource id if `file` is a PRIME-exported dma-buf, else 0.
    uint32_t (*dmabuf_resource)(void *ctx, int64_t file);
    // A file that holds `size` bytes (the keyboard's keymap), for clients to map.
    int64_t (*memory_file)(void *ctx, const void *bytes, size_t size);
    // A pipe (the clipboard's): ends[0] reads, ends[1] writes and goes to a client, for whom it waits as
    // any pipe does. 0 or a negative number.
    int (*pipe)(void *ctx, int64_t ends[2]);
    int64_t (*read)(void *ctx, int64_t file, void *buffer, size_t length);
    int64_t (*write)(void *ctx, int64_t file, const void *buffer, size_t length);
    // Optional: the queue of host events (wayland_compositor_callbacks) is filled from another thread
    // than the runner's: lock and unlock around it, and wake a runner that would wait for more when it has something.
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    void (*wake)(void *ctx);
} WaylandIo;

typedef struct {
    int debug;              // a trace of requests on stderr
    int legacy_wine_popups; // place Wine's unparented popups as older Wine expected
} WaylandOptions;

// A compositor with no clients that draws through `hal` and talks through `io` (both copied).
WaylandCompositor *wayland_compositor_new(const HostDisplayHal *hal, const WaylandIo *io,
                                          const WaylandOptions *options);
// A client on connection `conn`, which the compositor takes (and closes, when it cannot): 0 or -1.
int wayland_compositor_add_client(WaylandCompositor *comp, int64_t conn);
// Does what is ready: the host's events, every client's requests and what it can be sent, frame
// callbacks that are due, the clipboard. Returns in how many milliseconds a frame callback is due,
// or -1 when none is pending.
int wayland_compositor_dispatch(WaylandCompositor *comp);
// The files whose readiness should bring the runner to dispatch: readable, or (`writing`) writable.
typedef struct {
    int64_t file;
    int writing;
} WaylandWatch;
size_t wayland_compositor_watched(const WaylandCompositor *comp, WaylandWatch *out, size_t capacity);
// Fill `out` with callbacks that queue input and window events for the compositor: the HAL calls them,
// from any thread when the WaylandIo has lock.
void wayland_compositor_callbacks(WaylandCompositor *comp, HostDisplayCallbacks *out);
// Closes every client and what the compositor holds.
void wayland_compositor_free(WaylandCompositor *comp);

struct SnapshotWriter;
struct SnapshotReader;
typedef struct {
    void *ctx;
    int (*save_conn)(void *ctx, int64_t conn, struct SnapshotWriter *out);
    int (*save_file)(void *ctx, int64_t file, struct SnapshotWriter *out);
    int (*restore_conn)(void *ctx, struct SnapshotReader *in, int64_t *out_conn);
    int (*restore_file)(void *ctx, struct SnapshotReader *in, int64_t *out_file);
} WaylandSnapshotOps;

int wayland_compositor_snapshot_save(const WaylandCompositor *comp, struct SnapshotWriter *out,
                                     const WaylandSnapshotOps *ops);
int wayland_compositor_snapshot_restore(WaylandCompositor *comp, struct SnapshotReader *in,
                                        const WaylandSnapshotOps *ops);

// A headless HostDisplayHal: win_create succeeds as a no-op so surface window state survives
// migration through a headless host and can be re-created on a GUI host later.
HostDisplayHal wayland_null_display_hal(void);

#ifdef __cplusplus
}
#endif

#endif
