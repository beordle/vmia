#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <mach/mach.h>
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

int main(int argc, char **argv) {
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
