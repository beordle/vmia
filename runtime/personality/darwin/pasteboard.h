#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_PASTEBOARD_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_PASTEBOARD_H

// Built-in portable com.apple.pasteboard.1 XPC service for Darwin guests.
// Backed by KernelDarwinShared.clipboard (KernelDarwinClipboard) for cross-process and
// host<->guest clipboard sync without depending on macOS's host pboard daemon.

#include <stddef.h>

struct KernelTask;
typedef struct DarwinPasteboardState DarwinPasteboardState;

DarwinPasteboardState *darwin_pasteboard_create(void);
void darwin_pasteboard_destroy(DarwinPasteboardState *state);

// Handle one @XPC v5 message targeted at com.apple.pasteboard.1.
// Writes the @XPC v5 reply payload into `out_buf` (up to `out_cap`) and returns its byte length,
// or 0 on malformed/empty input.
size_t darwin_pasteboard_handle_xpc(DarwinPasteboardState *state, struct KernelTask *task,
                                    const void *xpc_in, size_t xpc_len,
                                    void *out_buf, size_t out_cap);

#endif
