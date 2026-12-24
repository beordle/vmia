#include "program.h"
#include "core/mm/mm.h"
#include "core/linux_errno.h"
#include "core/task/program_place.h"
#include "core/task/vdso.h"

#include <sys/random.h>

void linux_program_release(LinuxPreparedProgram *prepared) {
    kernel_program_release(&prepared->program);
    *prepared = (LinuxPreparedProgram){0};
}

// The clock of a vDSO whose code reads the host's own counter.
static void attach_clock(LinuxAddressSpace *space, const KernelProgramPlaced *placed) {
#if defined(__aarch64__)
    const GuestMachine native = GUEST_AARCH64;
#else
    const GuestMachine native = GUEST_X86_64;
#endif
    if (placed->machine != native) return;
    MmSpace view = linux_memory_view(space);
    guest_vdso_clock_attach(&view, space->lock, placed->vdso, VDSO_VERSION);
}

int linux_program_install(LinuxAddressSpace *space, Instance *instance, LinuxPreparedProgram *prepared,
                          const GuestCpuAux *cpu, LinuxProgram *out) {
    // A 32-bit program is all in its 4 GiB (refactor/57-ia32.md, 58-aarch32.md).
    GuestMachine machine = prepared->program.image.machine;
    linux_memory_set_compat32(space, guest_machine_is_32bit(machine) ? machine : GUEST_ANY);
    unsigned char random[16];
    if (getrandom(random, sizeof(random), 0) != sizeof(random)) return -LINUX_EIO;
    MmSpace view = linux_memory_view(space);
    KernelProgramPlaced placed;
    int error = kernel_program_place(&view, instance, &prepared->program, cpu, random, &placed);
    if (error) return error;
    attach_clock(space, &placed);
    space->brk_start = space->brk = placed.brk;
    *out = (LinuxProgram){.entry = placed.entry.value, .sp = placed.sp.value, .vdso = placed.vdso.value,
                          .machine = machine};
    return 0;
}
