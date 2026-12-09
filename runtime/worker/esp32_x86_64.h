#ifndef ELF_RUNTIME_WORKER_ESP32_X86_64_H
#define ELF_RUNTIME_WORKER_ESP32_X86_64_H

#include <stddef.h>

// Runs an unmodified Linux x86-64 ELF program inside an ELFROOT3 rootfs pack
// (e.g. Flash XIP esp_partition_mmap pointer) on ESP32-S3 (8 MiB PSRAM).
// Returns the guest's exit status (or 125 on VMIA startup failure).
int vmia_esp32_run(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv);

// Restores a 64-bit (47-bit core layout) snapshot from an HTTP COS URL via 206 Range + ETag
// lazily on ESP32-S3 (8 MiB PSRAM) and runs it to completion.
int vmia_esp32_restore_url(const void *rootfs_pack, size_t rootfs_size, const char *snapshot_url, int lazy);

#endif
