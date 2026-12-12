#include <mach/mach.h>
#include <notify.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
    char name[96];
    snprintf(name, sizeof(name), "com.vmia.darwin.relay-smoke.%ld", (long)getpid());
    mach_port_t port = MACH_PORT_NULL;
    int token;
    if (notify_register_mach_port(name, &port, 0, &token) != NOTIFY_STATUS_OK) return 1;
    if (notify_post(name) != NOTIFY_STATUS_OK) return 2;
    struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } message = {0};
    if (mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), port,
                 1500, MACH_PORT_NULL) != KERN_SUCCESS || message.header.msgh_id != token ||
        message.header.msgh_local_port != port) return 3;
    if (notify_cancel(token) != NOTIFY_STATUS_OK) return 4;

    static const char result[] = "Darwin child wrote this\n";
    return write(9, result, sizeof(result) - 1) != sizeof(result) - 1;
}
