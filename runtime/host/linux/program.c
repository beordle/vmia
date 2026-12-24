#include "program.h"
#include "core/mm/mm.h"
#include "core/linux_errno.h"
#include "core/task/program_place.h"
#include "core/task/vdso.h"
#if defined(__aarch64__)
#include "abi/darwin/macho.h"
#include <sys/mman.h>
#endif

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

#if defined(__aarch64__)
// XNU's user-readable commpages, of 16 KiB each, from portable constants alone: no macOS host needed.
static int install_darwin_commpage(LinuxAddressSpace *space, const MmSpace *view) {
    enum { COMMPAGE_SIZE = 16384 };
    static const uint64_t bases[] = {UINT64_C(0xfffff4000), UINT64_C(0xfffff8000), UINT64_C(0xfffffc000)};
    for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
        const uint64_t map[6] = {bases[i], COMMPAGE_SIZE, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, UINT64_MAX, 0};
        int64_t mapped = mm_map(view, map, NULL);
        if (mapped < 0) return (int)mapped;
        kernel_darwin_commpage_fill(guest_memory_data(&space->memory, bases[i]), COMMPAGE_SIZE, space->memory.page_size);
        int error = mm_protect(view, bases[i], COMMPAGE_SIZE, PROT_READ);
        if (error) return error;
    }
    return 0;
}

// A Mach-O program: its commpages in place of a vDSO, and Darwin's initial stack.
static int install_darwin(LinuxAddressSpace *space, Instance *instance, KernelProgram *program, LinuxProgram *out) {
    const KernelExec *exec = &program->exec;
    MmSpace view = linux_memory_view(space);
    KernelProgramPlaced placed;
    // First: in a guest window of 64 GiB the stack would otherwise be placed over the pages.
    int error = install_darwin_commpage(space, &view);
    if (error) return error;
    if ((error = kernel_program_place_images(&view, instance, program, &placed))) return error;
    uint64_t random[4];
    if (getrandom(random, sizeof(random), 0) != sizeof(random)) return -LINUX_EIO;
    uint64_t header = program->image.phdr.value ? program->image.phdr.value : program->image.regions[0].start.value;
    const uint64_t boot_salt[2] = {0, 0};
    if (darwin_macho_stack(space->memory.stack, guest_memory_data(&space->memory, placed.stack.value), header,
                           program->image.interpreter != NULL, exec->path, exec->argc, exec->argv, exec->envc,
                           exec->envp, space->memory.page_size, random, &program->darwin_executable, boot_salt,
                           &placed.sp))
        return -LINUX_E2BIG;
    kernel_program_loaded(program);
    space->brk_start = space->brk = placed.brk;
    *out = (LinuxProgram){.entry = placed.entry.value, .sp = placed.sp.value, .darwin_macho = 1, .machine = placed.machine};
    return 0;
}
#endif

int linux_program_install(LinuxAddressSpace *space, Instance *instance, LinuxPreparedProgram *prepared,
                          const GuestCpuAux *cpu, LinuxProgram *out) {
    // A 32-bit program is all in its 4 GiB (refactor/57-ia32.md, 58-aarch32.md).
    GuestMachine machine = prepared->program.image.machine;
    linux_memory_set_compat32(space, guest_machine_is_32bit(machine) ? machine : GUEST_ANY);
#if defined(__aarch64__)
    if (prepared->program.darwin_macho) return install_darwin(space, instance, &prepared->program, out);
#endif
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
