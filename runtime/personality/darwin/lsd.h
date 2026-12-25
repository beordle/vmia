#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_LSD_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_LSD_H

// Portable built-in responder for Darwin's LaunchServices XPC services
// (com.apple.lsd.modifydb and com.apple.lsd.open). Handles URL scheme
// registration and external URL opening without forwarding to host lsd.

#include <stddef.h>
#include <stdint.h>

struct KernelTask;

enum {
    DARWIN_LSD_MODIFYDB = 0,
    DARWIN_LSD_OPEN = 1,
    DARWIN_LSD_MAPDB = 2,
    DARWIN_LSD_QRES = 3,
    DARWIN_LSD_LAUNCHSERVICESD = 4,
};

typedef struct {
    char osversion[16];
    char osproductversion[32];
    char hw_model[32];
} DarwinLsdDbInfo;

// Handle one @XPC v5 request sent to com.apple.lsd.{modifydb,open,mapdb}.
// `trace_cb` (optional) receives diagnostic text when --debug darwin-service-trace is active.
size_t darwin_lsd_handle_xpc(struct KernelTask *task, uint8_t variant,
                             const void *xpc_in, size_t xpc_len,
                             void *out_buf, size_t out_cap,
                             void (*trace_cb)(const char *data, size_t size));

size_t darwin_lsd_handle_xpc_ex(struct KernelTask *task, uint8_t variant,
                                const void *xpc_in, size_t xpc_len,
                                void *out_buf, size_t out_cap,
                                const DarwinLsdDbInfo *db_info,
                                void (*trace_cb)(const char *data, size_t size));

#endif
