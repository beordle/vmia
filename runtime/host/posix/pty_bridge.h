#ifndef ELF_RUNTIME_POSIX_PTY_BRIDGE_H
#define ELF_RUNTIME_POSIX_PTY_BRIDGE_H

// Bridges a host byte stream (stdin/stdout fds + optional CONTROL_RESIZE fd) to a core/tty
// pseudo-terminal (kernel_pty_console), replacing host openpty() so all POSIX hosts share one
// Linux line discipline and support lossless cross-OS PTY snapshots.

#include "core/fd/fd_table.h"
#include "core/task/task.h"

// Allocates a core/tty pseudo-terminal (cols x rows, 0 -> 80x24) on guest fds 0, 1, 2 of `table`
// and starts a background thread pumping `host_in` -> PTY master -> `host_out` (and optional
// CONTROL_RESIZE frames from `resize_fd`, or -1 for none). Takes ownership of `host_in`, `host_out`,
// and `resize_fd` (dup'd or caller-provided). Returns 0 or a negative Linux errno.
int posix_pty_bridge_start(KernelTask *task, GuestFdTable *table, int host_in, int host_out, int resize_fd,
                           unsigned cols, unsigned rows);

// Attaches the background bridge thread to an already-created core/tty master end (e.g., from
// kernel_pty_attach_console after snapshot restore). Takes ownership of `master` and the fds.
int posix_pty_bridge_attach(GuestFileDescription *master, int host_in, int host_out, int resize_fd);

// Flushes any remaining bytes buffered in the core/tty output ring to `host_out` and stops the
// bridge thread. Call right before the worker exits so short-lived commands never lose output.
void posix_pty_bridge_flush(void);

#endif
