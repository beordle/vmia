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

#endif
