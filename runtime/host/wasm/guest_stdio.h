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

#include <stddef.h>
#include <stdint.h>

typedef struct {
    GuestFileDescription *input;     // the write end of standard input's pipe, NULL once closed
    GuestFileDescription *output[2]; // the read ends of standard output's and error's
} WasmStdio;

// Makes the pipes and installs their guest ends as descriptors 0, 1 and 2 of `table`. 0 or a
// negative Linux errno.
int wasm_stdio_open(WasmStdio *stdio, GuestFdTable *table);
// Writes out what the guest wrote. Returns whether there was any.
int wasm_stdio_flush(WasmStdio *stdio);
// Puts up to `size` bytes into standard input: how many it took (0 when its pipe is full), or a
// negative Linux errno (-EPIPE: nobody can read it any more, or it was closed).
int64_t wasm_stdio_push(WasmStdio *stdio, const void *data, size_t size);
// The end of standard input: a read of it returns 0 once it is empty.
void wasm_stdio_close_input(WasmStdio *stdio);
// Lets go of the host's ends, after a last flush.
void wasm_stdio_close(WasmStdio *stdio);

#endif
