#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_WINDOWSERVER_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_WINDOWSERVER_H

#include "core/task/darwin_syscall.h"

#include <stdint.h>

struct KernelTask;

// Built-in virtual WindowServer (com.apple.windowserver.active) and CARenderServer
// (com.apple.CARenderServer) for hosts without a macOS host graphics bridge
// (Linux, Windows, Wasm, and macOS --debug darwin-portable).
uint32_t darwin_windowserver_port(DarwinAbiState *state);
uint32_t darwin_carenderserver_port(DarwinAbiState *state);

int darwin_windowserver_rpc(struct KernelTask *task, uint64_t send_address,
                            uint64_t receive_address, uint32_t local, uint32_t id,
                            uint32_t sent, uint32_t capacity);

int darwin_carenderserver_rpc(struct KernelTask *task, uint64_t send_address,
                              uint64_t receive_address, uint32_t local, uint32_t id,
                              uint32_t sent, uint32_t capacity);
int darwin_carenderserver_notify(struct KernelTask *task, uint64_t send_address,
                                 uint32_t bits, uint32_t id, uint32_t sent);

// Virtual display frame sink: receives unlocked/committed IOSurface pixel buffers
// (e.g. routed to runtime/display/ or headless frame capture) without host OS headers.
typedef void (*DarwinVirtualFrameSink)(void *ctx, uint32_t surface_id,
                                       uint32_t width, uint32_t height,
                                       uint32_t bytes_per_row, uint32_t pixel_format,
                                       const void *pixels, size_t size);
void kernel_darwin_windowserver_set_sink(DarwinVirtualFrameSink sink, void *ctx);
void kernel_darwin_windowserver_set_dump_path(const char *path);
void kernel_darwin_windowserver_present(const GuestMemory *memory, uint32_t surface_id,
                                        uint32_t width, uint32_t height,
                                        uint32_t bytes_per_row, uint32_t pixel_format,
                                        uint64_t guest_pixels_va, size_t size);

#endif
