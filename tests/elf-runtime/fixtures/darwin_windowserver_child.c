#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <servers/bootstrap.h>
#include <unistd.h>

int main(void) {
    // WindowServer connection-port request on the macOS 26.0.1 system image.
    enum { WINDOWSERVER_CONNECT = 0x7152, WINDOWSERVER_SESSION = 0x7148, WINDOWSERVER_DISPLAY_LIST = 0x84d3 };
    mach_port_t server = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, "com.apple.windowserver.active", &server) != KERN_SUCCESS)
        return 1;
    mach_port_t reply_port = MACH_PORT_NULL;
    mach_port_options_t options = {.flags = MPO_REPLY_PORT};
    if (mach_port_construct(mach_task_self(), &options, 0, &reply_port) != KERN_SUCCESS) return 2;
    struct {
        mach_msg_header_t header;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t connection;
        mach_msg_trailer_t trailer;
    } reply = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                   .msgh_size = sizeof(mach_msg_header_t), .msgh_remote_port = server,
                   .msgh_local_port = reply_port, .msgh_id = WINDOWSERVER_CONNECT},
    };
    if (mach_msg(&reply.header, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                 sizeof(reply.header), sizeof(reply), reply_port, 1000, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
        return 3;
    if (reply.header.msgh_id != WINDOWSERVER_CONNECT + 100 ||
        !(reply.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) || reply.body.msgh_descriptor_count != 1 ||
        reply.connection.type != MACH_MSG_PORT_DESCRIPTOR || !MACH_PORT_VALID(reply.connection.name))
        return 4;
    union {
        mach_msg_header_t request;
        struct {
            mach_msg_header_t header;
            mach_msg_body_t body;
            mach_msg_port_descriptor_t session;
        } result;
        unsigned char buffer[256];
    } session = {.request = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size = sizeof(mach_msg_header_t), .msgh_remote_port = reply.connection.name,
        .msgh_local_port = reply_port, .msgh_id = WINDOWSERVER_SESSION,
    }};
    if (mach_msg(&session.request, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                 sizeof(session.request), sizeof(session), reply_port, 1000, MACH_PORT_NULL) != MACH_MSG_SUCCESS ||
        session.result.header.msgh_id != WINDOWSERVER_SESSION + 100 ||
        session.result.body.msgh_descriptor_count != 1 || session.result.session.type != MACH_MSG_PORT_DESCRIPTOR ||
        !MACH_PORT_VALID(session.result.session.name)) return 7;
    union {
        struct { mach_msg_header_t header; uint32_t data[4]; } request;
        struct {
            mach_msg_header_t header;
            mach_msg_body_t body;
            mach_msg_ool_descriptor_t displays;
        } result;
        unsigned char buffer[256];
    } displays = {.request = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                   .msgh_size = sizeof(displays.request), .msgh_remote_port = session.result.session.name,
                   .msgh_local_port = reply_port, .msgh_id = WINDOWSERVER_DISPLAY_LIST},
        .data = {0, 1, 0, 0},
    }};
    if (mach_msg(&displays.request.header, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                 sizeof(displays.request), sizeof(displays), reply_port, 1000, MACH_PORT_NULL) != MACH_MSG_SUCCESS ||
        displays.result.header.msgh_id != WINDOWSERVER_DISPLAY_LIST + 100 ||
        displays.result.body.msgh_descriptor_count != 1 || displays.result.displays.type != MACH_MSG_OOL_DESCRIPTOR ||
        displays.result.displays.size < sizeof(uint32_t) || !displays.result.displays.address)
        return 8;
    if (mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)displays.result.displays.address,
                           displays.result.displays.size) != KERN_SUCCESS) return 9;
    if (mach_port_deallocate(mach_task_self(), session.result.session.name) ||
        mach_port_deallocate(mach_task_self(), reply.connection.name) ||
        mach_port_deallocate(mach_task_self(), server) ||
        mach_port_mod_refs(mach_task_self(), reply_port, MACH_PORT_RIGHT_RECEIVE, -1))
        return 5;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 6;
}
