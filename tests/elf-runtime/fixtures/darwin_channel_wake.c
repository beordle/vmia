// Shadow's shared Mach channel. A fork inherits a registered send right. While the
// receiver is stopped, fill the channel until the sender has to wait for space.
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "Mach wake failed on line %d\n", __LINE__); return 1; } } while (0)

static int receive(mach_port_t port, mach_msg_id_t expected) {
    union { mach_msg_header_t header; unsigned char bytes[512]; } msg;
    mach_msg_return_t result = mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                                        sizeof(msg), port, 5000, MACH_PORT_NULL);
    if (result || msg.header.msgh_id != expected) {
        fprintf(stderr, "expected %d, result %#x, id %d\n", expected, result, result ? 0 : msg.header.msgh_id);
        return 0;
    }
    return 1;
}

static int sender(int ready) {
    mach_port_t task = mach_task_self(), notify, previous;
    mach_port_array_t ports;
    mach_msg_type_number_t count;
    CHECK(!mach_ports_lookup(task, &ports, &count) && count && MACH_PORT_VALID(ports[0]));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &notify));
    CHECK(!mach_port_request_notification(task, ports[0], MACH_NOTIFY_SEND_POSSIBLE, 0, notify,
                                          MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) && !previous);
    int sent = 0;
    for (;;) {
        mach_msg_header_t msg = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                                 .msgh_size = sizeof(msg), .msgh_remote_port = ports[0], .msgh_id = 1000 + sent};
        mach_msg_return_t result = mach_msg(&msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT | MACH_SEND_NOTIFY,
                                             sizeof(msg), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
        if (result == MACH_SEND_TIMED_OUT) break;
        CHECK(!result && ++sent < 8192);
    }
    CHECK(sent && write(ready, &sent, sizeof(sent)) == sizeof(sent));
    CHECK(receive(notify, MACH_NOTIFY_SEND_POSSIBLE));
    CHECK(!mach_port_request_notification(task, ports[0], MACH_NOTIFY_DEAD_NAME, 0, notify,
                                          MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) && !previous);
    CHECK(write(ready, "x", 1) == 1);
    CHECK(receive(notify, MACH_NOTIFY_DEAD_NAME));
    return 0;
}

int main(void) {
    mach_port_t task = mach_task_self(), port;
    int ready[2];
    CHECK(!pipe(ready));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_ports_register(task, &port, 1));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ready[0]);
        _exit(sender(ready[1]));
    }
    close(ready[1]);
    int sent, status;
    char byte;
    CHECK(read(ready[0], &sent, sizeof(sent)) == sizeof(sent));
    // One freed slot suffices. Draining the entire channel here would hide a
    // writable test that uses a smaller limit than the actual send path.
    CHECK(sent > 1 && receive(port, 1000));
    CHECK(read(ready[0], &byte, 1) == 1);
    for (int i = 1; i < sent; ++i) CHECK(receive(port, 1000 + i));
    CHECK(!mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1));
    CHECK(waitpid(child, &status, 0) == child && !status);
    return 0;
}
