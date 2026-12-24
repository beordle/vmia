#include "program.h"
#include "host/posix/errno_map.h"
#include "core/mm/mm.h"
#include "core/fd/sys_file.h"
#include "core/task/vdso.h"
#if defined(__aarch64__)
#include "abi/darwin/macho.h"
#endif

#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>

void linux_program_release(LinuxPreparedProgram *prepared) {
    kernel_program_release(&prepared->program);
    *prepared = (LinuxPreparedProgram){0};
}

// An ELF image where core/mm/mm.h's layout puts it, from the instance's copy where there is one
// (core/task/image.h). Returns the load bias, or a negative Linux errno.
static int64_t load_elf(LinuxAddressSpace *space, Instance *instance, const KernelImageFile *file, ElfImage *image,
                        uint64_t preferred) {
    MmSpace view = linux_memory_view(space);
    return kernel_image_load(&view, instance, file, image, preferred, 0);
}

// The first address after an image loaded with `bias`: where its heap starts.
static uint64_t image_end(const LinuxAddressSpace *space, const ElfImage *image, uint64_t bias) {
    GuestRegion last = image->regions[image->region_count - 1];
    uint64_t mask = space->memory.page_size - 1;
    return (last.start.value + last.size + bias + mask) & ~mask;
}

// The vDSO, a one-page image built for the guest binary's architecture (`prog_machine`); an AArch32
// program's sigpage, which is all arm64 Linux maps for one (no AT_SYSINFO_EHDR then).
static int64_t install_vdso(LinuxAddressSpace *space, GuestMachine prog_machine) {
    size_t page = space->memory.page_size;
    int64_t address = linux_memory_reserve(space, 0, page, 0);
    if (address < 0) return address;
    void *vdso = guest_memory_data(&space->memory, (uint64_t)address);
    if (prog_machine == GUEST_ARM) {
        if (guest_sigpage_build_arm32(vdso, page)) return -LINUX_ENOMEM;
    } else if (prog_machine == GUEST_I386) {
        if (guest_vdso_build_ia32(vdso, page)) return -LINUX_ENOMEM;
    } else if (prog_machine == GUEST_AARCH64) {
        if (guest_vdso_build(vdso, page, GUEST_AARCH64, 0xd4000001u)) return -LINUX_ENOMEM;
    } else {
        if (guest_vdso_build(vdso, page, GUEST_X86_64, GUEST_VDSO_X86_SYSCALL)) return -LINUX_ENOMEM;
    }
    int error = linux_memory_protect(space, (uint64_t)address, page, PROT_READ | PROT_EXEC);
    if (error) return error;
#if defined(__aarch64__)
    if (prog_machine == GUEST_AARCH64) {
        MmSpace view = linux_memory_view(space);
        guest_vdso_clock_attach(&view, space->lock, (GuestAddress){(uint64_t)address}, VDSO_VERSION);
    }
#else
    if (prog_machine == GUEST_X86_64) {
        MmSpace view = linux_memory_view(space);
        guest_vdso_clock_attach(&view, space->lock, (GuestAddress){(uint64_t)address}, VDSO_VERSION);
    }
#endif
    return address;
}

#if defined(__aarch64__)
static void install_darwin_commpage(LinuxAddressSpace *space) {
    // XNU ARM64 user-readable commpages at 0x0000000fffff4000 (RO) and 0x0000000fffffc000 (16 KiB each).
    // Populated purely from portable constants — no macOS host required.
    enum { COMMPAGE_SIZE = 16384 };
    static const uint64_t bases[2] = {
        UINT64_C(0x0000000fffff4000),
        UINT64_C(0x0000000fffffc000),
    };
    for (size_t i = 0; i < 2; ++i) {
        void *mapped = mmap((void *)(uintptr_t)bases[i], COMMPAGE_SIZE, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (mapped == MAP_FAILED) continue;
        kernel_darwin_commpage_fill((uint8_t *)mapped, COMMPAGE_SIZE, space->memory.page_size);
        mprotect(mapped, COMMPAGE_SIZE, PROT_READ);
        (void)mm_record_map(&space->memory, bases[i], COMMPAGE_SIZE, GUEST_READ);
    }
}
#endif

// An AArch32 program's vectors page, above its stack: the kuser helpers (guest_kuser_page_build_arm32).
static int install_kuser_page(LinuxAddressSpace *space) {
    size_t page = space->memory.page_size;
    if (page != 4096) return 0; // the helpers' page is 4 KiB, as arm64 Linux maps it with 4 KiB pages alone
    int64_t address = linux_memory_reserve(space, GUEST_ARM32_VECTORS_BASE, page, 1);
    if (address < 0) return (int)address;
    if (guest_kuser_page_build_arm32(guest_memory_data(&space->memory, (uint64_t)address), page))
        return -LINUX_ENOMEM;
    return linux_memory_protect(space, (uint64_t)address, page, PROT_READ | PROT_EXEC);
}

int linux_program_install(LinuxAddressSpace *space, Instance *instance, LinuxPreparedProgram *prepared,
                          const GuestCpuAux *cpu, LinuxProgram *out) {
    KernelProgram *program = &prepared->program;
    KernelExec *exec = &program->exec;
    // The layout every worker uses (core/mm/mm.h), in its order: the stack at the top of the arena, a
    // position-independent program where the layout puts one (mm_program_hint) with the heap (brk)
    // growing above it, the interpreter and the vDSO top-down below the stack. An IA-32 program's
    // and an AArch32 program's is all in its 4 GiB (refactor/57-ia32.md, 58-aarch32.md).
    GuestMachine machine = program->image.machine;
    linux_memory_set_narrow(space,
                            machine == GUEST_I386  ? LINUX_IA32_TASK_SIZE
                            : machine == GUEST_ARM ? LINUX_ARM32_TASK_SIZE
                                                   : 0,
                            machine == GUEST_ARM ? GUEST_ARM32_VECTORS_BASE : 0);
    int64_t stack = linux_memory_map_stack(space, MM_STACK_BYTES);
    if (stack < 0) return (int)stack;
    if (machine == GUEST_ARM) {
        int error = install_kuser_page(space);
        if (error) return error;
    }
    KernelImageFile file = kernel_program_image(program);
    MmSpace layout = linux_memory_view(space);
    int64_t bias = load_elf(space, instance, &file, &program->image, mm_program_hint(&layout));
    if (bias < 0) return (int)bias;
    *out = (LinuxProgram){.entry = program->image.entry.value, .machine = machine};
    space->brk_start = space->brk = image_end(space, &program->image, (uint64_t)bias);

    // A dynamically linked program starts in its interpreter, which loads the rest.
    GuestAddress interpreter_base = {0};
    if (program->image.interpreter) {
        KernelImageFile interpreter = kernel_program_interpreter_image(program);
        int64_t interpreter_bias = load_elf(space, instance, &interpreter, &program->interpreter, 0);
        if (interpreter_bias < 0) return (int)interpreter_bias;
        out->entry = program->interpreter.entry.value;
        uint64_t mask = space->memory.page_size - 1;
        interpreter_base.value = (program->interpreter.regions[0].start.value & ~mask) + (uint64_t)interpreter_bias;
    }

#if defined(__aarch64__)
    if (program->darwin_macho) {
        out->darwin_macho = 1;
        out->vdso = 0;
        install_darwin_commpage(space);
        uint64_t darwin_random[4];
        if (getrandom(darwin_random, sizeof(darwin_random), 0) != sizeof(darwin_random))
            return -LINUX_EIO;
        uint64_t phdr = program->image.phdr.value
                            ? program->image.phdr.value
                            : program->image.regions[0].start.value;
        uint64_t boot_salt[2] = {0, 0};
        GuestAddress sp;
        if (darwin_macho_stack(space->memory.stack, guest_memory_data(&space->memory, (uint64_t)stack),
                               phdr, program->image.interpreter != NULL, exec->path,
                               exec->argc, exec->argv, exec->envc, exec->envp,
                               space->memory.page_size, darwin_random, &program->darwin_executable, boot_salt, &sp))
            return -LINUX_E2BIG;
        out->sp = sp.value;
        kernel_program_loaded(program);
        return 0;
    }
#endif
    int64_t vdso = install_vdso(space, program->image.machine);
    if (vdso < 0) return (int)vdso;
    out->vdso = (uint64_t)vdso;
    unsigned char random[16];
    if (getrandom(random, sizeof(random), 0) != sizeof(random)) return -LINUX_EIO;
    GuestAddress sp;
    if (guest_initial_stack(&program->image, &space->memory, guest_memory_data(&space->memory, (uint64_t)stack),
                            interpreter_base, (GuestAddress){machine == GUEST_ARM ? 0 : (uint64_t)vdso},
                            cpu, random, exec->path, exec->argc, exec->argv, exec->envc, exec->envp,
                            &sp))
        return -LINUX_E2BIG;
    out->sp = sp.value;
    kernel_program_loaded(program);
    return 0;
}
