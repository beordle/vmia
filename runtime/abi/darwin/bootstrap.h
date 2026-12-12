#ifndef VMIA_DARWIN_BOOTSTRAP_H
#define VMIA_DARWIN_BOOTSTRAP_H

#include "wire.h"

#include <stddef.h>

enum {
    DARWIN_BOOTSTRAP_CHECK_IN = 0x400000ce,
    DARWIN_BOOTSTRAP_LOOKUP = 0x400000cf,
    DARWIN_BOOTSTRAP_XPC_LOOKUP = 0x40000324,
    DARWIN_BOOTSTRAP_MESSAGE_MAX = 512,
    DARWIN_BOOTSTRAP_NOT_PRIVILEGED = 1100,
    DARWIN_BOOTSTRAP_UNKNOWN_SERVICE = 1102,
    DARWIN_BOOTSTRAP_SERVICE_ACTIVE = 1103,
};

size_t darwin_bootstrap_check_in_reply(void *message, uint32_t local, uint32_t sequence, uint32_t port);
int darwin_bootstrap_request(const void *message, size_t size, uint32_t bootstrap,
                             const char **name, uint32_t *user);
size_t darwin_bootstrap_lookup_reply(void *message, uint32_t local, uint32_t sequence,
                                     uint32_t pid, uint32_t version, uint32_t service, int status);

#endif
