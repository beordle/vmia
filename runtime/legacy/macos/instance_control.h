#ifndef ELF_RUNTIME_DARWIN_INSTANCE_CONTROL_H
#define ELF_RUNTIME_DARWIN_INSTANCE_CONTROL_H

#include <stdint.h>

enum {
    INSTANCE_REQUEST_MAGIC = 0x31464c45,
    INSTANCE_START = 1,
    INSTANCE_STOP = 2,
    INSTANCE_OPEN_EXPORT = 3,
    INSTANCE_START_TTY = 4,
    INSTANCE_SESSION_SAVE = 5,
    INSTANCE_SESSION_RESTORE = 6,
};

typedef struct { uint32_t magic, operation, options; } InstanceRequest;
typedef struct { int error, status; } InstanceReply;

int instance_control_socket(const char *path, int server);
int instance_open_export_item(const char *control, const char *guest_path);

#endif
