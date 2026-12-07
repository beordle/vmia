#ifndef VMIA_DARWIN_BOOTSTRAP_H
#define VMIA_DARWIN_BOOTSTRAP_H

#include "wire.h"

#include <stddef.h>

enum {
    DARWIN_BOOTSTRAP_LOOKUP = 0x400000cf,
    DARWIN_BOOTSTRAP_MESSAGE_MAX = 512,
    DARWIN_BOOTSTRAP_NOT_PRIVILEGED = 1100,
    DARWIN_BOOTSTRAP_UNKNOWN_SERVICE = 1102,
    DARWIN_WINDOWSERVER_CONNECT = 0x7152,
};

enum DarwinDisplayService {
    DARWIN_DISPLAY_NONE,
    DARWIN_DISPLAY_WINDOWSERVER_ACTIVE,
    DARWIN_DISPLAY_WINDOWSERVER,
    DARWIN_DISPLAY_CA_RENDER_SERVER,
    DARWIN_DISPLAY_NOTIFICATION,
    DARWIN_DISPLAY_WINDOWSERVER_CONNECTION,
};

const char *darwin_display_service_name(enum DarwinDisplayService service);
int darwin_bootstrap_lookup_request(const void *message, size_t size,
                                    uint32_t bootstrap, const char **name, enum DarwinDisplayService *service);
size_t darwin_bootstrap_lookup_reply(void *message, uint32_t local, uint32_t sequence,
                                     uint32_t pid, uint32_t version, uint32_t service, int status);

#endif
