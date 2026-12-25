#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_TRUSTD_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_TRUSTD_H

// Built-in minimal com.apple.trustd / com.apple.trustd.agent XPC service.
// Evaluates X.509 certificate chains in-process using vendored Mbed TLS against
// guest /etc/ssl/cert.pem and caller-supplied anchors, avoiding guest trustd
// daemon startup overhead and multi-process XPC/SQLite contention.

#include <stddef.h>
#include <stdint.h>

struct KernelTask;

typedef struct DarwinTrustdState DarwinTrustdState;

DarwinTrustdState *darwin_trustd_create(void);
void darwin_trustd_destroy(DarwinTrustdState *state);

// Add PEM-encoded trusted root certificates to the cached root store (also used by unit tests).
// Returns 0 on success, -1 on invalid input or allocation failure.
int darwin_trustd_add_roots_pem(DarwinTrustdState *state, const unsigned char *pem, size_t pem_len);

// Handle one @XPC v5 request to com.apple.trustd or com.apple.trustd.agent.
// Returns the serialized @XPC v5 reply length in out_buf, or 0 on parse/overflow error.
size_t darwin_trustd_handle_xpc(DarwinTrustdState *state, struct KernelTask *task,
                                const void *xpc_in, size_t xpc_len,
                                void *out_buf, size_t out_cap);

#endif
