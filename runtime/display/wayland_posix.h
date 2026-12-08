#ifndef ELF_RUNTIME_WAYLAND_POSIX_H
#define ELF_RUNTIME_WAYLAND_POSIX_H

// The compositor (wayland.h) on a host's AF_UNIX socket, for guests whose sockets are the host's
// (the macOS launcher): a listening socket at a path, a thread that runs the compositor, the host's
// file descriptors as its files.

#include "wayland.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WaylandSocket WaylandSocket;

// Listens at `socket_path` (replacing what is there) and draws through `hal`. Reads VMIA_WL_DEBUG and
// VMIA_WINE_LEGACY_POPUPS ("1") for WaylandOptions.
WaylandSocket *wayland_socket_create(const char *socket_path, const HostDisplayHal *hal);
WaylandCompositor *wayland_socket_compositor(WaylandSocket *socket);
// Runs the compositor until wayland_socket_stop (from any thread).
void wayland_socket_run(WaylandSocket *socket);
void wayland_socket_stop(WaylandSocket *socket);
// The compositor goes, the socket closes and its path is unlinked.
void wayland_socket_destroy(WaylandSocket *socket);

#ifdef __cplusplus
}
#endif

#endif
