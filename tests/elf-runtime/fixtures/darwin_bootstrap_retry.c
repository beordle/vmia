// Run only in the guest. Force libxpc's two-step receive on the instance bootstrap port.
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdio.h>
#include <stdlib.h>

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static int send_message(const char *name) {
    mach_port_t send = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, name, &send)) return 10;
    mach_msg_header_t msg = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                             .msgh_size = sizeof(msg), .msgh_remote_port = send, .msgh_id = 1234};
    return mach_msg(&msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(msg), 0, 0, 1000, 0) ? 11 : 0;
}

static int check_registration(char *path) {
    char name[128];
    snprintf(name, sizeof(name), "org.vmia.fixture.bootstrap.%d", getpid());
    mach_port_t receive = MACH_PORT_NULL, other = MACH_PORT_NULL;
    if (bootstrap_check_in(bootstrap_port, name, &receive)) return 12;
    if (bootstrap_check_in(bootstrap_port, name, &other) != BOOTSTRAP_SERVICE_ACTIVE) return 13;
    char *args[] = {path, name, NULL};
    pid_t pid;
    if (posix_spawn(&pid, path, NULL, NULL, args, environ)) return 14;
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) return 15;
    struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } msg;
    if (mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), receive, 2000, 0) ||
        msg.header.msgh_id != 1234) return 16;
    if (mach_port_mod_refs(mach_task_self(), receive, MACH_PORT_RIGHT_RECEIVE, -1)) return 17;
    if (bootstrap_look_up(bootstrap_port, name, &other) != BOOTSTRAP_UNKNOWN_SERVICE) return 18;
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2) return send_message(argv[1]);
    mach_port_t reply;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply)) return 7;
    union {
        mach_msg_header_t header;
        unsigned char bytes[512];
    } msg = {.header = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size = sizeof(mach_msg_header_t),
        .msgh_remote_port = bootstrap_port,
        .msgh_local_port = reply,
        .msgh_id = 0x400000cb,
    }};
    mach_msg_option_t receive = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE |
                                MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
    mach_msg_return_t result = mach_msg(&msg.header, MACH_SEND_MSG | receive, msg.header.msgh_size,
                                        sizeof(msg.header), reply, 500, MACH_PORT_NULL);
    if (result != MACH_RCV_TOO_LARGE || msg.header.msgh_size <= sizeof(msg.header)) return 1;
    mach_msg_size_t size = msg.header.msgh_size;
    result = mach_msg(&msg.header, receive, 0, sizeof(msg), reply, 500, MACH_PORT_NULL);
    if (result || msg.header.msgh_id != 0x20000000 || msg.header.msgh_size != size ||
        msg.header.msgh_local_port != reply) return 2;
    if (mach_msg(&msg.header, receive, 0, sizeof(msg), reply, 0, MACH_PORT_NULL) != MACH_RCV_TIMED_OUT) return 3;
    if (mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1)) return 4;
    if (getenv("WAYLAND_DISPLAY") || getenv("XDG_RUNTIME_DIR")) return 5;
    mach_port_t port = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, "com.apple.CoreServices.coreservicesd", &port) != BOOTSTRAP_UNKNOWN_SERVICE)
        return 6;
    int status = check_registration(argv[0]);
    if (status) return status;
    puts("Darwin bootstrap retry and instance registration OK");
    return 0;
}
