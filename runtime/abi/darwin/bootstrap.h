#ifndef VMIA_DARWIN_BOOTSTRAP_H
#define VMIA_DARWIN_BOOTSTRAP_H

#include "wire.h"

#include <stddef.h>

enum {
    DARWIN_BOOTSTRAP_REGISTER = 0x400000cc,
    DARWIN_BOOTSTRAP_REGISTER2 = 0x400000cd,
    DARWIN_BOOTSTRAP_CHECK_IN = 0x400000ce,
    DARWIN_BOOTSTRAP_LOOKUP = 0x400000cf,
    DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_SERVICES = 0x40000320,
    DARWIN_BOOTSTRAP_XPC_SERVICE_INFO = 0x400002ce,
    DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_INIT = 0x40000322,
    DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_ACTIVATE = 0x40000323,
    DARWIN_BOOTSTRAP_XPC_LOOKUP = 0x40000324,
    DARWIN_BOOTSTRAP_XPC_CHECK_IN = 0x40000325,
    DARWIN_BOOTSTRAP_MESSAGE_MAX = 512,
    DARWIN_BOOTSTRAP_NOT_PRIVILEGED = 1100,
    DARWIN_BOOTSTRAP_UNKNOWN_SERVICE = 1102,
    DARWIN_BOOTSTRAP_SERVICE_ACTIVE = 1103,
};

size_t darwin_bootstrap_check_in_reply(void *message, uint32_t local, uint32_t sequence, uint32_t port);
int darwin_bootstrap_request(const void *message, size_t size, uint32_t bootstrap,
                             const char **name, uint32_t *user);
int darwin_bootstrap_register_request(const void *message, size_t size, uint32_t bootstrap,
                                      const char **name, uint32_t *service_port);
size_t darwin_bootstrap_register_reply(void *message, uint32_t local, uint32_t sequence, int status);
size_t darwin_bootstrap_service_info_reply(void *message, uint32_t local, uint32_t sequence,
                                           const char *identifier);
size_t darwin_bootstrap_lookup_reply(void *message, uint32_t local, uint32_t sequence,
                                     uint32_t pid, uint32_t version, uint32_t service, int status);

#endif
