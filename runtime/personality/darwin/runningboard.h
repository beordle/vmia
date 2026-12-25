#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_RUNNINGBOARD_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_RUNNINGBOARD_H

// Built-in minimal com.apple.runningboard XPC service.
// Answers RunningBoardServices (RBSConnection) handshake, process handle, and assertion
// RPCs directly in core/ using the caller's real pid and audit token, allowing
// UIKitSystem.app (FrontBoard) and Catalyst apps to initialize without launchd PID 1.

#include "personality/darwin/syscall.h"

#include <stddef.h>
#include <stdint.h>

struct KernelTask;

size_t darwin_runningboard_handle_xpc(struct KernelTask *task,
                                      const DarwinHost *darwin,
                                      const void *xpc_in, size_t xpc_len,
                                      void *out_buf, size_t out_cap);

size_t darwin_secinitd_handle_xpc(struct KernelTask *task,
                                  const DarwinHost *darwin,
                                  const char *home,
                                  const void *xpc_in, size_t xpc_len,
                                  void *out_buf, size_t out_cap);

size_t darwin_containermanagerd_handle_xpc(struct KernelTask *task,
                                           const DarwinHost *darwin,
                                           const char *home,
                                           const void *xpc_in, size_t xpc_len,
                                           void *out_buf, size_t out_cap);

#endif
