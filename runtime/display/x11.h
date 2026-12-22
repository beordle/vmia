#ifndef ELF_RUNTIME_DISPLAY_X11_H
#define ELF_RUNTIME_DISPLAY_X11_H

// In-host X11 display server on HostDisplayHal (no Xorg/Xwayland guest process).
// Mirrors display/wayland.h: pure C protocol engine decoupled from transport via X11Io.

#include "display_hal.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    X11_IO_AGAIN = -2,
    // Partition host win_id space so Wayland (1..0x7fffffff) and X11 (0x80000000..) never collide.
    X11_WIN_ID_FLAG = 0x80000000u,
};

typedef struct {
    void *ctx;
    int64_t (*receive)(void *ctx, int64_t conn, void *buffer, size_t length, int64_t *files, size_t capacity,
                       size_t *count);
    int64_t (*send)(void *ctx, int64_t conn, const void *buffer, size_t length);
    void (*close)(void *ctx, int64_t file);
    const void *(*map_fd)(void *ctx, int64_t fd, size_t size);
    void (*unmap_fd)(void *ctx, const void *view, size_t size);
    void (*fetch_fd)(void *ctx, int64_t fd, size_t offset, size_t length);
    int64_t (*open_sysv_shm)(void *ctx, int32_t shmid, size_t *out_size);
    uint32_t (*dmabuf_resource)(void *ctx, int64_t fd);
    uint64_t (*time_ms)(void *ctx);
} X11Io;

typedef struct {
    int debug;
} X11Options;

typedef struct X11Server X11Server;
struct SnapshotWriter;
struct SnapshotReader;

typedef struct {
    void *ctx;
    int (*save_conn)(void *ctx, int64_t conn, struct SnapshotWriter *out);
    int (*save_file)(void *ctx, int64_t file, struct SnapshotWriter *out);
    int (*restore_conn)(void *ctx, struct SnapshotReader *in, int64_t *out_conn);
    int (*restore_file)(void *ctx, struct SnapshotReader *in, int64_t *out_file);
} X11SnapshotOps;

X11Server *x11_server_create(const HostDisplayHal *hal, const X11Io *io, const X11Options *options);
void x11_server_destroy(X11Server *srv);
int x11_server_add_client(X11Server *srv, int64_t conn);
int x11_server_dispatch(X11Server *srv, int *moved);
void x11_server_callbacks(X11Server *srv, HostDisplayCallbacks *out);
int x11_server_snapshot_save(const X11Server *srv, struct SnapshotWriter *out, const X11SnapshotOps *ops);
int x11_server_snapshot_restore(X11Server *srv, struct SnapshotReader *in, const X11SnapshotOps *ops);
void x11_present_gpu_windows(X11Server *srv);

#ifdef __cplusplus
}
#endif

#endif
