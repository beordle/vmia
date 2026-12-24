// /dev/vmia-isa (core/fs/isa_dev.h, refactor/60-native-bridge.md): what the device takes and
// refuses of its three requests, the state's way to the host and back into the caller's structure,
// and how an interrupted system call of the other instruction set's code is left (to start again,
// or with EINTR once a handler that does not restart it is entered). The code itself runs in a
// worker: tests/linux/isa_call.c.

#include "check.h"
#include "linux_errno.h"
#include "core/fs/isa_dev.h"
#include "core/instance/instance.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// In this order, whatever the compiler does with objects of its own: what crosses the end of
// `writable` leaves the guest's memory.
static struct {
    _Alignas(16) unsigned char readable[4096], writable[4096];
} guest;
static GuestRegion regions[2];
static GuestMemory memory;

static GuestRestart restart_kind(uint64_t number) {
    return number == 63 ? GUEST_RESTART_SA_RESTART : number == 101 ? GUEST_RESTART_NO_HANDLER : GUEST_RESTART_NEVER;
}

static const KernelIsa isa = {.isas = VMIA_ISA_AARCH64, .machine = GUEST_X86_64, .hwcap = 0x1234, .hwcap2 = 0x5678,
                              .min_signal_stack = 4720, .restart_kind = restart_kind};

static uint64_t at(const void *host) { return (uint64_t)(uintptr_t)host; }

static int64_t request(const KernelOpened *opened, uint32_t number, uint64_t argument) {
    return opened->resource.ops->ioctl_guest(opened->resource.metadata, &memory, number, argument);
}

static struct vmia_isa_run good_run(void) {
    struct vmia_isa_run run = {.size = sizeof(run), .pc = 0x1000, .sp = 0x2000, .pstate = 0xa0000000u,
                               .tpidr_el0 = 77, .fpcr = 0x00c00000u};
    for (unsigned i = 0; i < 31; ++i) run.x[i] = 100 + i;
    memset(run.v, 0x3c, sizeof(run.v));
    return run;
}

static void check_open(void) {
    Instance without = {0}, with = {.isa = &isa};
    KernelOpened opened = {0};
    CHECK_EQ(kernel_isa_open(&without, 0, &opened), -LINUX_ENOENT);
    CHECK_EQ(kernel_isa_open(&with, KOPEN_DIRECTORY, &opened), -LINUX_ENOTDIR);
    CHECK_EQ(kernel_isa_open(&with, 0, &opened), 0);
    CHECK(kernel_isa_file(&opened.resource));
    GuestFdResource other = {0};
    CHECK(!kernel_isa_file(&other));
    KernelStat stat;
    CHECK_EQ(opened.resource.ops->stat(opened.resource.metadata, &stat), 0);
    CHECK_EQ(stat.mode, 0020666);
    CHECK_EQ(stat.rdev_major, KERNEL_ISA_MAJOR);
    CHECK_EQ(stat.rdev_minor, KERNEL_ISA_MINOR);
    char byte = 0;
    CHECK_EQ(opened.resource.ops->read(opened.resource.metadata, &byte, 1, 0), -LINUX_EINVAL);
    CHECK_EQ(opened.resource.ops->write(opened.resource.metadata, &byte, 1, 0), -LINUX_EINVAL);
    opened.resource.ops->close(opened.resource.metadata);
}

static void check_requests(void) {
    Instance instance = {.isa = &isa};
    KernelProcess process = {.pid = 9, .instance = &instance, .memory = &memory, .machine = GUEST_X86_64};
    KernelTask task = {.process = &process};
    kernel_current = &task;
    KernelOpened opened = {0};
    CHECK_EQ(kernel_isa_open(&instance, 0, &opened), 0);

    // VMIA_ISA_INFO.
    struct vmia_isa_info info;
    memset(guest.writable, 0xee, sizeof(guest.writable));
    CHECK_EQ(request(&opened, VMIA_ISA_INFO, at(guest.writable)), 0);
    memcpy(&info, guest.writable, sizeof(info));
    CHECK_EQ(info.version, VMIA_ISA_VERSION);
    CHECK_EQ(info.isas, VMIA_ISA_AARCH64);
    CHECK_EQ(info.hwcap, 0x1234);
    CHECK_EQ(info.hwcap2, 0x5678);
    CHECK_EQ(info.page_size, 4096);
    CHECK_EQ(info.min_signal_stack, 4720);
    for (unsigned i = 0; i < 4; ++i) CHECK_EQ(info.reserved[i], 0);
    CHECK_EQ(guest.writable[sizeof(info)], 0xee);
    CHECK_EQ(request(&opened, VMIA_ISA_INFO, at(guest.readable)), -LINUX_EFAULT);
    CHECK_EQ(request(&opened, VMIA_ISA_INFO, 64), -LINUX_EFAULT);
    CHECK_EQ(request(&opened, VMIA_ISA_INFO, at(guest.writable) + sizeof(guest.writable) - 8), -LINUX_EFAULT);
    CHECK_EQ(request(&opened, 0xB7FF, at(guest.writable)), -LINUX_ENOTTY);

    // VMIA_ISA_SETUP.
    struct vmia_isa_setup setup = {.size = sizeof(setup)};
    setup.forward[2] = 1ull << 46; // 174
    memcpy(guest.writable, &setup, sizeof(setup));
    CHECK_EQ(request(&opened, VMIA_ISA_SETUP, at(guest.writable)), 0);
    setup.size = sizeof(setup) - 8;
    memcpy(guest.writable, &setup, sizeof(setup));
    CHECK_EQ(request(&opened, VMIA_ISA_SETUP, at(guest.writable)), -LINUX_EINVAL);
    setup.size = sizeof(setup);
    setup.flags = 1;
    memcpy(guest.writable, &setup, sizeof(setup));
    CHECK_EQ(request(&opened, VMIA_ISA_SETUP, at(guest.writable)), -LINUX_EINVAL);
    CHECK_EQ(request(&opened, VMIA_ISA_SETUP, 0), -LINUX_EFAULT);

    // VMIA_ISA_RUN: every refusal leaves nothing for the host to run.
    struct vmia_isa_run run = good_run();
    run.size = sizeof(run) + 16;
    memcpy(guest.writable, &run, sizeof(run));
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), -LINUX_EINVAL);
    run = good_run();
    run.flags = 4;
    memcpy(guest.writable, &run, sizeof(run));
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), -LINUX_EINVAL);
    run = good_run();
    run.reserved = 1;
    memcpy(guest.writable, &run, sizeof(run));
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), -LINUX_EINVAL);
    static const uint64_t bad_pstate[] = {1, 0x3c5, 1u << 27, 1ull << 32, 0x80000000u | 1u << 21};
    for (unsigned i = 0; i < sizeof(bad_pstate) / sizeof(bad_pstate[0]); ++i) {
        run = good_run();
        run.pstate = bad_pstate[i];
        memcpy(guest.writable, &run, sizeof(run));
        CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), -LINUX_EINVAL);
    }
    run = good_run();
    memcpy(guest.readable, &run, sizeof(run));
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.readable)), -LINUX_EFAULT); // read, and could not be written
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, 4096), -LINUX_EFAULT);
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable) + sizeof(guest.writable) - 100), -LINUX_EFAULT);
    CHECK(!kernel_isa_pending(&task));
    // A process of another machine has no second instruction set.
    process.machine = GUEST_AARCH64;
    memcpy(guest.writable, &run, sizeof(run));
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), -LINUX_ENOTTY);
    CHECK_EQ(request(&opened, VMIA_ISA_INFO, at(guest.writable) + 2048), 0);
    memcpy(&info, guest.writable + 2048, sizeof(info));
    CHECK_EQ(info.isas, 0);
    process.machine = GUEST_X86_64;

    // Taken: the state is the host's to run, as given (FPCR any value), the outputs cleared.
    run.exit_reason = 9;
    run.exit_info = 9;
    run.exit_addr = 9;
    memcpy(guest.writable, &run, sizeof(run));
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), 0);
    CHECK(kernel_isa_pending(&task));
    CHECK(task.isa != NULL);
    if (!task.isa) return;
    CHECK_EQ(task.isa->run.pc, 0x1000);
    CHECK_EQ(task.isa->run.x[30], 130);
    CHECK_EQ(task.isa->run.fpcr, 0x00c00000u);
    CHECK_EQ(task.isa->run.exit_reason, 0);
    CHECK_EQ(task.isa->run.exit_addr, 0);
    CHECK_EQ(task.isa->forward[2], 1ull << 46);
    kernel_isa_begin(&task);
    CHECK(!kernel_isa_pending(&task));
    // In the other instruction set, the thread cannot ask again.
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), -LINUX_EBUSY);
    // A forwarded call is the caller's; one that goes on from the caller's registers is not there.
    int64_t value = 1;
    uint64_t args[6] = {1, 2, 3, 4, 5, 6};
    CHECK_EQ(kernel_isa_syscall(NULL, &task, 174, args, &value), KERNEL_ISA_FORWARDED);
    static const uint64_t refused[] = {220, 435, 221, 281, 139};
    for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        value = 1;
        CHECK_EQ(kernel_isa_syscall(NULL, &task, refused[i], args, &value), KERNEL_ISA_RETURNED);
        CHECK_EQ(value, -LINUX_ENOSYS);
    }
    // The run's end: the state where the code left, into the caller's structure.
    task.isa->run.x[0] = 4242;
    task.isa->run.pc = 0x1040;
    memset(guest.writable, 0, sizeof(guest.writable));
    kernel_isa_exit(&task, VMIA_ISA_EXIT_HVC, 7, 0);
    CHECK_EQ(kernel_isa_end(&task, 0), 0);
    kernel_isa_settled(&task);
    memcpy(&run, guest.writable, sizeof(run));
    CHECK_EQ(run.exit_reason, VMIA_ISA_EXIT_HVC);
    CHECK_EQ(run.exit_info, 7);
    CHECK_EQ(run.x[0], 4242);
    CHECK_EQ(run.pc, 0x1040);
    CHECK_EQ(run.size, sizeof(run));
    CHECK_EQ(run.v[31][15], 0x3c);
    // The thread may ask again; a host that cannot run it ends the request with its error, and
    // nothing is written.
    CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), 0);
    kernel_isa_begin(&task);
    memset(guest.writable, 0x11, sizeof(guest.writable));
    CHECK_EQ(kernel_isa_end(&task, -LINUX_ENOMEM), -LINUX_ENOMEM);
    CHECK_EQ(guest.writable[0], 0x11);
    CHECK_EQ(guest.writable[offsetof(struct vmia_isa_run, pc)], 0x11);

    // A call that a signal interrupted (as kernel_isa_syscall leaves the thread): it starts again,
    // pc at its svc and x0 its first argument...
    for (int handler = 0; handler < 4; ++handler) {
        run = good_run();
        memcpy(guest.writable, &run, sizeof(run));
        CHECK_EQ(request(&opened, VMIA_ISA_RUN, at(guest.writable)), 0);
        kernel_isa_begin(&task);
        task.isa->run.pc = 0x1044; // after the svc
        task.isa->run.x[0] = (uint64_t)(int64_t)-LINUX_EINTR;
        task.isa->interrupted = 1;
        task.isa->restart = handler == 3 ? GUEST_RESTART_ALWAYS : handler == 2 ? GUEST_RESTART_NO_HANDLER
                                                                               : GUEST_RESTART_SA_RESTART;
        task.isa->restart_x0 = 55;
        kernel_isa_exit(&task, VMIA_ISA_EXIT_SIGNAL, 0, 0);
        CHECK_EQ(kernel_isa_end(&task, 0), 0);
        memcpy(&run, guest.writable, sizeof(run));
        CHECK_EQ(run.exit_reason, VMIA_ISA_EXIT_SIGNAL);
        CHECK_EQ(run.pc, 0x1040);
        CHECK_EQ(run.x[0], 55);
        // ... unless the handler that is entered does not restart it: then it has returned EINTR.
        // handler 0: one without SA_RESTART; 1: with; 2: any handler ends a call of that kind; 3: a
        // call that always starts again.
        int restarts = handler == 1 || handler == 3;
        if (handler < 4) kernel_isa_handler(&task, handler == 0 ? 0 : 0x10000000u);
        memcpy(&run, guest.writable, sizeof(run));
        CHECK_EQ(run.pc, restarts ? 0x1040 : 0x1044);
        CHECK_EQ(run.x[0], restarts ? 55 : (uint64_t)(int64_t)-LINUX_EINTR);
        CHECK_EQ(run.x[1], 101);
        // A second handler entered in the same delivery changes nothing more.
        kernel_isa_handler(&task, 0);
        memcpy(&run, guest.writable, sizeof(run));
        CHECK_EQ(run.pc, restarts ? 0x1040 : 0x1044);
        kernel_isa_settled(&task);
    }
    // No handler entered at all (the signal was ignored, or its action the default's that stops and
    // continues): the call starts again, as the structure says already.
    opened.resource.ops->close(opened.resource.metadata);
    kernel_isa_release(&task);
    CHECK(task.isa == NULL);
    kernel_current = NULL;
}

int main(void) {
    regions[0] = (GuestRegion){.start = {at(guest.readable)}, .size = sizeof(guest.readable),
                               .permissions = GUEST_READ};
    regions[1] = (GuestRegion){.start = {at(guest.writable)}, .size = sizeof(guest.writable),
                               .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = regions, .region_count = 2, .page_size = 4096};
    check_open();
    check_requests();
    return check_result();
}
