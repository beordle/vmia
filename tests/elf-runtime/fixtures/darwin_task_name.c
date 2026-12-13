// A task sent twice over a Mach channel and looked up by PID must have one
// name in the receiver. Each import still contributes its own send reference.
#include <mach/mach.h>
#include <mach/task_policy.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "task name failed at %d\n", __LINE__); return 1; } } while (0)

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t rights[2];
} Message;

static int sender(int wait_fd) {
    mach_port_array_t ports;
    mach_msg_type_number_t count;
    CHECK(!mach_ports_lookup(mach_task_self(), &ports, &count) && count);
    Message msg = {.header = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                              .msgh_size = sizeof(msg), .msgh_remote_port = ports[0], .msgh_id = 1001},
                   .body = {.msgh_descriptor_count = 2}};
    for (int i = 0; i < 2; ++i) {
        msg.rights[i].name = mach_task_self();
        msg.rights[i].disposition = MACH_MSG_TYPE_COPY_SEND;
    }
    CHECK(!mach_msg(&msg.header, MACH_SEND_MSG, sizeof(msg), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL));
    char byte;
    CHECK(read(wait_fd, &byte, 1) == 0);
    // Read the shared state from the child, not the parent's local port.
    integer_t info[16] = {0};
    boolean_t defaults = FALSE;
    mach_msg_type_number_t size = 1;
    CHECK(!task_policy_get(mach_task_self(), TASK_CATEGORY_POLICY, info, &size, &defaults));
    CHECK(info[0] == TASK_BACKGROUND_APPLICATION);
    size = 16;
    CHECK(!task_policy_get(mach_task_self(), TASK_SUPPRESSION_POLICY, info, &size, &defaults));
    CHECK(info[0] == 1 && info[2] == LATENCY_QOS_TIER_2);
    return 0;
}

int main(void) {
    int done[2], status;
    mach_port_t task = mach_task_self(), port, name;
    CHECK(!pipe(done));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_ports_register(task, &port, 1));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(done[1]);
        _exit(sender(done[0]));
    }
    close(done[0]);
    union { Message msg; unsigned char bytes[512]; } reply;
    CHECK(!mach_msg(&reply.msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(reply), port, 5000, MACH_PORT_NULL));
    CHECK(reply.msg.body.msgh_descriptor_count == 2);
    CHECK(!task_name_for_pid(task, child, &name));
    CHECK(MACH_PORT_VALID(name) && name == reply.msg.rights[0].name && name == reply.msg.rights[1].name);
    CHECK(task_name_for_pid(task, child, NULL) == KERN_INVALID_ADDRESS);
    integer_t role = TASK_BACKGROUND_APPLICATION;
    CHECK(!task_policy_set(reply.msg.rights[0].name, TASK_CATEGORY_POLICY, &role, 1));
    integer_t suppression[16] = {1, 0, LATENCY_QOS_TIER_2};
    CHECK(!task_policy_set(reply.msg.rights[1].name, TASK_SUPPRESSION_POLICY, suppression, 16));
    boolean_t defaults = FALSE;
    mach_msg_type_number_t size = 1;
    integer_t value = 0;
    CHECK(!task_policy_get(name, TASK_CATEGORY_POLICY, &value, &size, &defaults) && value == role);
    CHECK(!task_policy_get(task, TASK_CATEGORY_POLICY, &value, &size, &defaults) && value == TASK_UNSPECIFIED);
    for (unsigned n = 3; n; --n) {
        mach_port_urefs_t refs = 0;
        CHECK(!mach_port_get_refs(task, name, MACH_PORT_RIGHT_SEND, &refs) && refs == n);
        CHECK(!mach_port_deallocate(task, name));
    }
    // Reacquiring a name by PID after the last release must not restore policy access.
    CHECK(!task_name_for_pid(task, child, &name));
    role = TASK_FOREGROUND_APPLICATION;
    CHECK(task_policy_set(name, TASK_CATEGORY_POLICY, &role, 1) == KERN_INVALID_ARGUMENT);
    CHECK(!mach_port_deallocate(task, name));
    close(done[1]);
    CHECK(waitpid(child, &status, 0) == child && !status);
    return 0;
}
