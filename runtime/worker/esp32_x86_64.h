#ifndef ELF_RUNTIME_WORKER_ESP32_X86_64_H
#define ELF_RUNTIME_WORKER_ESP32_X86_64_H

#include <stddef.h>

// Nonblocking host byte-stream input callback (e.g. ESP32 UART RX).
// Returns the number of bytes read into `buf` (0 when no input is ready).
typedef size_t (*VmiaEsp32InputRead)(void *ctx, void *buf, size_t max_bytes);

// Registers the nonblocking UART/console input callback used by vmia_esp32_restore_url() when
// re-attaching a restored core/tty console PTY.
void vmia_esp32_set_input(VmiaEsp32InputRead read_cb, void *ctx);

// Runs an unmodified Linux x86-64 ELF program inside an ELFROOT3 rootfs pack
// (e.g. Flash XIP esp_partition_mmap pointer) on ESP32-S3 (8 MiB PSRAM).
// Returns the guest's exit status (or 125 on VMIA startup failure).
int vmia_esp32_run(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv);

// Same as vmia_esp32_run(), but attaches a core/tty pseudo-terminal (cols x rows, 0 -> 80x24)
// to guest fd 0/1/2 and pumps host bytes from `input_read` into its master end.
int vmia_esp32_run_console(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv,
                           unsigned cols, unsigned rows, VmiaEsp32InputRead input_read, void *input_ctx);

// Restores a 64-bit (47-bit core layout) snapshot from an HTTP/HTTPS COS URL via 206 Range + ETag
// lazily on ESP32-S3 (8 MiB PSRAM) and runs it to completion.
int vmia_esp32_restore_url(const void *rootfs_pack, size_t rootfs_size, const char *snapshot_url, int lazy);

// Configures automatic snapshot-and-upload (HTTP/HTTPS PUT) when guest stdout emits `trigger`.
// Once triggered, ESP32 pauses at the next safe point, saves a compressed VMIASNAP session snapshot,
// uploads it to `put_url`, and exits cleanly with status 0 (for bidirectional live migration).
void vmia_esp32_set_snapshot_out(const char *put_url, const char *trigger);

// Requests an immediate live snapshot & HTTP/HTTPS PUT upload at the next scheduler safe point.
void vmia_esp32_request_snapshot(const char *put_url);

#endif
