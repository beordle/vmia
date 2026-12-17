#ifndef VMIA_WORKER_WASM32_GUEST_H
#define VMIA_WORKER_WASM32_GUEST_H

#include "core/task/task.h"
#include "engine/wasm32/wasm32_vm.h"

#include <stddef.h>
#include <stdint.h>

// Run a native wasm32-vmia-musl executable inside an already-initialized VMIA KernelTask
// (works identically on macOS, Linux, and Windows native workers).
// Routes all Linux syscalls directly to core/'s linux_aarch64_syscall() with zero-copy
// GuestMemory over the Wasm32 linear memory, and reads .so files directly from task->process->files.
int wasm32_guest_run(KernelTask *task, const uint8_t *raw_wasm, size_t raw_size,
                     const char *prog_path, size_t argc, char *const argv[],
                     size_t envc, char *const envp[],
                     int enable_asyncify, const char *snap_out_path,
                     uint64_t snap_after_writes, char *err_buf, size_t err_cap);

// Restore and run a portable VMIAWASM v1/v2/v3/v4 snapshot (from browser/Node vmia.wasm or native vmia).
int wasm32_guest_restore(KernelTask *task, const uint8_t *snap_bytes, size_t snap_size,
                         char *err_buf, size_t err_cap);

// Live control-channel snapshot hooks (`vmia snapshot [--exit] NAME FILE`) for a running
// native Wasm32 guest in this worker process.
int wasm32_guest_is_active(void);
int wasm32_guest_take_snapshot(int (*emit)(void *context, const void *data, size_t size),
                               void *context, char *message, size_t capacity);
void wasm32_guest_resume_snapshot(int end);

#endif
