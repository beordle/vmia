#include <mach/mach.h>
#include <notify.h>
#include <stdio.h>
#include <unistd.h>

// A check token must remain usable even when the guest cannot map
// the notification service's host-wide shared memory table.
static int check_token(void) {
    char name[96];
    snprintf(name, sizeof(name), "com.vmia.darwin.check-smoke.%ld", (long)getpid());
    int token, changed;
    if (notify_register_check(name, &token) != NOTIFY_STATUS_OK) return 6;
    if (notify_check(token, &changed) || !changed) return 7;
    if (notify_check(token, &changed) || changed) return 8;
    if (notify_post(name) != NOTIFY_STATUS_OK) return 9;
    for (int i = 0; i < 150; ++i) {
        if (notify_check(token, &changed)) return 10;
        if (changed) break;
        usleep(10000);
    }
    if (!changed || notify_check(token, &changed) || changed) return 11;
    return notify_cancel(token) == NOTIFY_STATUS_OK ? 0 : 12;
}

int main(void) {
    int error = check_token();
    if (error) return error;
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
