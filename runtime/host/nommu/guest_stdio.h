#ifndef ELF_RUNTIME_HOST_WASM_GUEST_STDIO_H
#define ELF_RUNTIME_HOST_WASM_GUEST_STDIO_H

// The guest's standard streams on the WebAssembly host: three pipes of core's (core/event/pipe.h),
// whose other ends the host holds. The guest reads and writes them as any pipe, and waits on them
// as on any: a read of standard input with nothing in it parks (core/event/park.h), and so does a
// write when the embedder has not taken what came before. The host moves the bytes between two
// slices: what the guest wrote goes to the module's own standard output and error (WASI fd_write,
// which the embedder implements), and what the embedder hands over (wasm_stdio_push: a terminal's
// keys, a page's input box) goes into standard input, without the embedder ever blocking.

#include "core/fd/fd_table.h"
#include "core/snapshot/snapshot.h"

#include <stddef.h>
#include <stdint.h>

// With a terminal (RunSpec.tty) the three are instead the replica of a pseudo-terminal of core's
// (core/tty/pty.h, kernel_pty_console), the controlling terminal of the first process's session:
// what the embedder hands over is typed at it, its line discipline echoes and signals, and what the
// guest writes, through its output modes, goes to the module's standard output.

struct KernelTask;

typedef struct {
    GuestFileDescription *input;          // the write end of standard input's pipe, NULL once closed
    GuestFileDescription *output[2];      // the read ends of standard output's and error's
    GuestFileDescription *guest_inner[3]; // retained guest-side pipe ends so multi-process restore shares them
    GuestFileDescription *console;        // or the terminal's master
    void (*on_output)(void *ctx, int stream, const char *data, size_t size);
    void *on_output_ctx;
} WasmStdio;

// Makes the pipes and installs their guest ends as descriptors 0, 1 and 2 of `table`. 0 or a
// negative Linux errno.
int wasm_stdio_open(WasmStdio *stdio, GuestFdTable *table);
// The same with a terminal of `cols` x `rows` (0: 80 x 24), whose session `task` leads.
int wasm_stdio_open_console(WasmStdio *stdio, struct KernelTask *task, GuestFdTable *table, unsigned cols,
                            unsigned rows);
// The terminal's new size (SIGWINCH to its foreground group when it changed): 0, -ENOTTY without
// one, -EINVAL for a size of 0.
int wasm_stdio_resize(WasmStdio *stdio, unsigned cols, unsigned rows);
// The terminal attached to a restored console: its size (0: as saved) and SIGWINCH to its foreground
// group, changed or not (kernel_pty_console_attached): 0, or -ENOTTY without one.
int wasm_stdio_attached(WasmStdio *stdio, unsigned cols, unsigned rows);
// Writes out what the guest wrote. Returns whether there was any.
int wasm_stdio_flush(WasmStdio *stdio);
// Puts up to `size` bytes into standard input: how many it took (0 when its pipe is full), or a
// negative Linux errno (-EPIPE: nobody can read it any more, or it was closed).
int64_t wasm_stdio_push(WasmStdio *stdio, const void *data, size_t size);
// The end of standard input: a read of it returns 0 once it is empty. Nothing with a terminal,
// whose end of file is typed (VEOF).
void wasm_stdio_close_input(WasmStdio *stdio);
// Lets go of the host's ends, after a last flush.
void wasm_stdio_close(WasmStdio *stdio);

// Snapshot restore handler for KERNEL_SNAPSHOT_FILE_HOST_STREAM (stdin/stdout/stderr), binding
// restored streams to `stdio` (passed via restore->host or wasm_stdio_restore_bind).
int wasm_stdio_restore_stream(WasmStdio *stdio, uint32_t stream, uint32_t flags, GuestFdResource *out);

#endif
