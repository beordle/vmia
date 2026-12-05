#ifndef ELF_RUNTIME_CORE_NET_SOCKET_OPTIONS_H
#define ELF_RUNTIME_CORE_NET_SOCKET_OPTIONS_H

#include <stdint.h>

// Linux's struct linger uses two signed 32-bit integers on both guest ABIs.
typedef struct {
    int32_t enabled;
    int32_t seconds;
} KernelSocketLinger;
_Static_assert(sizeof(KernelSocketLinger) == 8, "Linux linger ABI");

static inline KernelSocketLinger kernel_socket_linger_set(KernelSocketLinger current,
                                                          KernelSocketLinger requested) {
    return (KernelSocketLinger){.enabled = requested.enabled != 0,
        .seconds = !requested.enabled ? current.seconds :
                   requested.seconds < 0 ? INT32_MAX : requested.seconds};
}

#endif
