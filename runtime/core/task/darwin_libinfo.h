#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_LIBINFO_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_LIBINFO_H

// Portable built-in responder for Darwin's com.apple.system.opendirectoryd.libinfo
// XPC service. Resolves user and group lookups against guest VFS /etc/{passwd,group}
// and the active guest credentials without forwarding to host OpenDirectory.

#include <stddef.h>

struct KernelTask;

// Handle one @XPC v5 request sent to com.apple.system.opendirectoryd.libinfo.
// Writes the @XPC v5 reply payload into `out_buf` (up to `out_cap`) and returns
// its byte length, or 0 if the message is malformed or cannot be encoded.
size_t darwin_libinfo_handle_xpc(struct KernelTask *task, const char *home,
                                 const void *xpc_in, size_t xpc_len,
                                 void *out_buf, size_t out_cap);

#endif
