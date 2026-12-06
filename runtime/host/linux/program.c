#include "program.h"
#include "../../core/errno_map.h"
#include "core/mm/mm.h"
#include "core/fd/sys_file.h"
#include "core/task/vdso.h"

#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>

void linux_program_release(LinuxPreparedProgram *prepared) {
    kernel_program_release(&prepared->program);
    *prepared = (LinuxPreparedProgram){0};
}

static unsigned host_protection(unsigned permissions) {
    return (permissions & GUEST_READ ? PROT_READ : 0) | (permissions & GUEST_WRITE ? PROT_WRITE : 0) |
           (permissions & GUEST_EXEC ? PROT_EXEC : 0);
}

// Maps an ELF image planned by elf_plan: one reservation for its whole span, filled with its
// segments (core/mm/image.h: the instance's copy of the image where there is one), the gaps between
// them unmapped, then each segment given its permissions. A position-independent image goes at
// `preferred` when that is free. Returns the load bias, or a negative Linux errno.
static int64_t load_elf(LinuxAddressSpace *space, Instance *instance, const KernelImageFile *file, ElfImage *image,
                        uint64_t preferred) {
    uint64_t mask = space->memory.page_size - 1, low, high;
    int error = kernel_image_span(image, space->memory.page_size, &low, &high);
    if (error) return error;
    int64_t base = linux_memory_reserve(space, image->fixed ? low : preferred, high - low, image->fixed);
    if (base < 0) return base;
    MmSpace view = linux_memory_view(space);
    if ((error = kernel_image_fill(&view, instance, file, image, (uint64_t)base))) return error;
    uint64_t bias = (uint64_t)base - low, previous_end = (uint64_t)base;
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        uint64_t start = (region.start.value & ~mask) + bias;
        uint64_t end = ((region.start.value + region.size + mask) & ~mask) + bias;
        if (start > previous_end && linux_memory_unmap(space, previous_end, start - previous_end))
            return -LINUX_ENOMEM;
        previous_end = end;
    }
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        uint64_t start = (region.start.value & ~mask) + bias;
        uint64_t end = ((region.start.value + region.size + mask) & ~mask) + bias;
        if ((error = linux_memory_protect(space, start, end - start, host_protection(region.permissions))))
            return error;
    }
    image->entry.value += bias;
    image->phdr.value += bias;
    return (int64_t)bias;
}

// The first address after an image loaded with `bias`: where its heap starts.
static uint64_t image_end(const LinuxAddressSpace *space, const ElfImage *image, uint64_t bias) {
    GuestRegion last = image->regions[image->region_count - 1];
    uint64_t mask = space->memory.page_size - 1;
    return (last.start.value + last.size + bias + mask) & ~mask;
}

// The vDSO, a one-page image.
static int64_t install_vdso(LinuxAddressSpace *space) {
    size_t page = space->memory.page_size;
    int64_t address = linux_memory_reserve(space, 0, page, 0);
    if (address < 0) return address;
    void *vdso = (void *)(uintptr_t)address;
    if (guest_vdso_build(vdso, page, GUEST_X86_64, GUEST_VDSO_X86_SYSCALL)) return -LINUX_ENOMEM;
    int error = linux_memory_protect(space, (uint64_t)address, page, PROT_READ | PROT_EXEC);
    if (error) return error;
    MmSpace view = linux_memory_view(space);
    guest_vdso_clock_attach(&view, space->lock, (GuestAddress){(uint64_t)address}, VDSO_VERSION);
    return address;
}

int linux_program_install(LinuxAddressSpace *space, Instance *instance, LinuxPreparedProgram *prepared,
                          const GuestCpuAux *cpu, LinuxProgram *out) {
    KernelProgram *program = &prepared->program;
    KernelExec *exec = &program->exec;
    // The layout every worker uses (core/mm/mm.h), in its order: the stack at the top of the arena, a
    // position-independent program at MM_ARENA_PROGRAMS with the heap (brk) growing above it, the
    // interpreter and the vDSO top-down below the stack.
    int64_t stack = linux_memory_map_stack(space, MM_STACK_BYTES);
    if (stack < 0) return (int)stack;
    KernelImageFile file = kernel_program_image(program);
    int64_t bias = load_elf(space, instance, &file, &program->image, MM_ARENA_PROGRAMS);
    if (bias < 0) return (int)bias;
    *out = (LinuxProgram){.entry = program->image.entry.value};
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

    int64_t vdso = install_vdso(space);
    if (vdso < 0) return (int)vdso;
    unsigned char random[16];
    if (getrandom(random, sizeof(random), 0) != sizeof(random)) return -LINUX_EIO;
    GuestAddress sp;
    if (guest_initial_stack(&program->image, space->memory.stack, (unsigned char *)(uintptr_t)stack,
                            space->memory.page_size, interpreter_base, (GuestAddress){(uint64_t)vdso},
                            cpu, random, exec->path, exec->argc, exec->argv, exec->envc, exec->envp,
                            &sp))
        return -LINUX_E2BIG;
    out->sp = sp.value;
    kernel_program_loaded(program);
    return 0;
}
