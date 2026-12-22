#ifndef ELF_RUNTIME_HOST_WASM_HOSTFS_H
#define ELF_RUNTIME_HOST_WASM_HOSTFS_H

// Host-backed filesystem for WebAssembly workers (VmiaSandboxKit /workspace & native /tmp offload).
// Routes open/pread/pwrite/fstat/ftruncate/unlink/mkdir/readdir through synchronous host imports
// (backed by native sandbox files via VmiaLocalServer /fs/*) with a 256 KiB write buffer so large
// inputs (.3mf/.stl) and outputs (.gcode) never occupy WebKit's 2 GB Gigacage.

#include "core/fs/fs.h"

typedef struct WasmHostFs {
    uint64_t dev;
    char prefix[128];
    size_t prefix_len;
} WasmHostFs;

int wasm_hostfs_is_available(void);
void wasm_hostfs_init(WasmHostFs *fs);
void wasm_hostfs_init_prefix(WasmHostFs *fs, const char *prefix);
extern const KernelFsOps wasm_hostfs_ops;

#endif
