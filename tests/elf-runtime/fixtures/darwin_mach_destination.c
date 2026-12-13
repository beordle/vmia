#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/host_notify.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// A released name is no longer in the port table. A send-only XPC vector
// must fail as a send, even when it has no local reply port.
static int verify_send_destination(void) {
    typedef mach_msg_return_t (*Msg2)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    Msg2 msg2 = (Msg2)dlsym(RTLD_DEFAULT, "mach_msg2_internal");
    mach_port_t task = mach_task_self(), released, live;
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    if (!msg2 || mach_port_construct(task, &options, 0, &live) ||
        mach_port_construct(task, &options, 0, &released) ||
        mach_port_destruct(task, released, -1, 0)) return 1;
    const mach_port_t dest[] = {released, MACH_PORT_NULL, MACH_PORT_DEAD, live};
    for (size_t i = 0; i < sizeof(dest) / sizeof(dest[0]); ++i) {
        mach_msg_header_t header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                                    .msgh_size = sizeof(header), .msgh_remote_port = dest[i], .msgh_id = 0x30000000};
        struct { uint64_t data, receive; uint32_t sent, capacity; } vector = {
            (uintptr_t)&header, 0, sizeof(header), 0,
        };
        mach_msg_return_t scalar = mach_msg(&header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(header),
                                            0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
        mach_msg_return_t result = msg2(&vector, UINT64_C(0x500040011), (UINT64_C(1) << 32) | header.msgh_bits,
                                        dest[i], (uint64_t)header.msgh_id << 32, 0, 0, 0);
        mach_msg_return_t expected = dest[i] == live ? MACH_MSG_SUCCESS : MACH_SEND_INVALID_DEST;
        if (scalar != expected || result != expected) {
            fprintf(stderr, "destination %zu scalar=%#x vector=%#x\n", i, scalar, result);
            return 1;
        }
    }
    for (int i = 0; i < 2; ++i) {
        struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } received;
        if (mach_msg(&received.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(received), live, 0, 0) ||
            received.header.msgh_id != 0x30000000) return 1;
    }
    return mach_port_destruct(task, live, -1, 0) != KERN_SUCCESS;
}

static int verify_host_info(void) {
    const mach_port_t host = mach_host_self();
    const struct { host_flavor_t flavor; mach_msg_type_number_t words; } cases[] = {
        {HOST_SCHED_INFO, HOST_SCHED_INFO_COUNT},
        {HOST_PREFERRED_USER_ARCH, HOST_PREFERRED_USER_ARCH_COUNT},
    };
    int error = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        integer_t data[HOST_INFO_MAX] = {0};
        mach_msg_type_number_t n = cases[i].words - 1;
        if (host_info(host, cases[i].flavor, data, &n) != KERN_FAILURE || n != cases[i].words - 1) error = 1;
        n = HOST_INFO_MAX;
        if (host_info(host, cases[i].flavor, data, &n) || n != cases[i].words) error = 1;
        if (cases[i].flavor == HOST_PREFERRED_USER_ARCH && data[0] != CPU_TYPE_ARM64) error = 1;
        if (error) {
            fprintf(stderr, "unexpected host_info reply for flavor %d\n", cases[i].flavor);
            break;
        }
    }
    return mach_port_deallocate(mach_task_self(), host) || error;
}

// Exercise only this disposable process's special port. Preserve any inherited right.
static int verify_control_port(void) {
    mach_port_t task = mach_task_self(), saved = MACH_PORT_NULL, live, copy = MACH_PORT_NULL;
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    if (task_get_special_port(task, TASK_DEBUG_CONTROL_PORT, &saved) ||
        mach_port_construct(task, &options, 0, &live)) return 1;
    int error = task_set_special_port(task, TASK_DEBUG_CONTROL_PORT, MACH_PORT_NULL) ||
                task_get_special_port(task, TASK_DEBUG_CONTROL_PORT, &copy) || copy ||
                task_set_special_port(task, TASK_DEBUG_CONTROL_PORT, live) ||
                task_set_special_port(task, TASK_DEBUG_CONTROL_PORT, live) ||
                task_get_special_port(task, TASK_DEBUG_CONTROL_PORT, &copy) || copy != live;
    if (MACH_PORT_VALID(copy)) error |= mach_port_deallocate(task, copy);
    error |= task_set_special_port(task, TASK_DEBUG_CONTROL_PORT, saved);
    if (MACH_PORT_VALID(saved)) error |= mach_port_deallocate(task, saved);
    error |= mach_port_destruct(task, live, -1, 0);
    if (error) fputs("Unexpected special-port round trip\n", stderr);
    return error;
}

static int verify_host_statistics(void) {
    mach_port_t host = mach_host_self();
    const struct { int wide, flavor; unsigned count; } cases[] = {
        {0, HOST_LOAD_INFO, HOST_LOAD_INFO_COUNT}, {0, HOST_CPU_LOAD_INFO, HOST_CPU_LOAD_INFO_COUNT},
        {0, HOST_VM_INFO, HOST_VM_INFO_COUNT}, {1, HOST_VM_INFO64, HOST_VM_INFO64_COUNT},
        {1, HOST_CPU_LOAD_INFO, HOST_CPU_LOAD_INFO_COUNT}, {1, HOST_LOAD_INFO, HOST_LOAD_INFO_COUNT},
        {1, HOST_VM_INFO, HOST_VM_INFO_COUNT}, {1, HOST_EXTMOD_INFO64, HOST_EXTMOD_INFO64_COUNT},
        {0, HOST_VM_INFO64, 0}, {0, HOST_EXTMOD_INFO64, 0}, {0, 0, 0}, {1, 0, 0},
    };
    int error = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        integer_t data[HOST_INFO_MAX] = {0};
        for (unsigned small = 0; small < 2; ++small) {
            mach_msg_type_number_t n = small ? 1 : HOST_INFO_MAX, original = n;
            int flavor = cases[i].flavor;
            int kr = cases[i].wide ? host_statistics64(host, flavor, data, &n) : host_statistics(host, flavor, data, &n);
            int expected = !cases[i].count ? KERN_INVALID_ARGUMENT : small ? KERN_FAILURE : KERN_SUCCESS;
            if (kr != expected || n != (expected ? original : cases[i].count)) {
                fprintf(stderr, "host_statistics wide=%d flavor=%d status=%d count=%u\n", cases[i].wide, flavor, kr, n);
                error = 1;
            }
        }
    }
    return mach_port_deallocate(mach_task_self(), host) || error;
}

static int verify_calendar(void) {
    mach_port_t task = mach_task_self(), host = mach_host_self();
    for (int type = HOST_NOTIFY_CALENDAR_CHANGE; type <= HOST_NOTIFY_CALENDAR_SET; ++type) {
        mach_port_t port;
        if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port)) return 1;
        const int flavors[] = {type, type, 1 - type, HOST_NOTIFY_TYPE_MAX + 1};
        const int expected[] = {KERN_SUCCESS, KERN_INVALID_CAPABILITY, KERN_INVALID_CAPABILITY, KERN_INVALID_ARGUMENT};
        for (unsigned i = 0; i < 4; ++i) {
            int kr = host_request_notification(host, flavors[i], port);
            if (kr != expected[i]) {
                fprintf(stderr, "host_request_notification type=%d step=%u r=%d\n", type, i, kr);
                return 1;
            }
            mach_port_status_t status;
            mach_msg_type_number_t n = MACH_PORT_RECEIVE_STATUS_COUNT;
            if (mach_port_get_attributes(task, port, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&status, &n) ||
                status.mps_sorights != (i ? 2u : 1u) || status.mps_msgcount != (i ? 1u : 0u)) {
                fprintf(stderr, "calendar queue status differs at step %u\n", i);
                return 1;
            }
            if (i) {
                struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } msg;
                if (mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), port, 500, 0) ||
                    msg.header.msgh_id != MACH_NOTIFY_SEND_ONCE) return 1;
            }
        }
        if (mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1)) return 1;
    }
    if (host_request_notification(host, 0, MACH_PORT_NULL) != KERN_INVALID_CAPABILITY) return 1;
    return mach_port_deallocate(task, host);
}

int main(int argc, char **argv) {
    if (verify_control_port() || verify_host_statistics() || verify_calendar()) return 1;
    if (verify_send_destination() || verify_host_info()) return 1;
    if (argc == 2 && !strcmp(argv[1], "--report")) {
        // Exercise the guest crash report after the syscall ring has wrapped.
        for (int i = 0; i < 2; ++i)
            if (IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("VMIAAbsentService"))) return 1;
        for (int i = 0; i < 40; ++i) (void)mach_port_deallocate(mach_task_self(), MACH_PORT_NULL);
        __builtin_trap();
    }
    return 0;
}
