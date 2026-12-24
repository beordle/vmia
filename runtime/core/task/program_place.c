#include "core/task/program_place.h"

#include "core/linux_errno.h"
#include "core/task/image.h"
#include "core/task/vdso.h"

// A 32-bit program's stack goes at the top of its 4 GiB, in the gap above the arena, as Linux's
// STACK_TOP; others' at the top of the arena.
static int64_t place_stack(const MmSpace *view, GuestMachine machine) {
    const uint64_t size = MM_STACK_BYTES;
    const unsigned permissions = GUEST_READ | GUEST_WRITE;
    int narrow = guest_machine_is_32bit(machine) && view->arena_end && view->high - view->arena_end >= size;
    int64_t address = mm_place(view, narrow ? view->high - size : 0, size, permissions, narrow);
    if (address < 0) return address;
    // GuestMemory keeps the stack apart from the region list.
    int error = mm_record_unmap(view->memory, (uint64_t)address, size);
    if (error) return error;
    view->memory->stack = (GuestRegion){.start = {(uint64_t)address}, .size = size, .permissions = permissions};
    return address;
}

// The vDSO, a one-page image built for the program's machine: its address, or 0 for ARM, which has the
// vectors page.
static int64_t place_vdso(const MmSpace *view, GuestMachine machine) {
    if (machine == GUEST_AARCH32) return kernel_image_map_vectors(*view);
    size_t page = view->memory->page_size;
    int64_t address = mm_place(view, 0, page, GUEST_READ | GUEST_WRITE, 0);
    if (address < 0) return address;
    void *vdso = guest_memory_data(view->memory, (uint64_t)address);
    int error;
    if (machine == GUEST_I386) error = guest_vdso_build_ia32(vdso, page);
    else if (machine == GUEST_AARCH64) error = guest_vdso_build(vdso, page, GUEST_AARCH64, 0xd4000001u);
    else error = guest_vdso_build(vdso, page, GUEST_X86_64, GUEST_VDSO_X86_SYSCALL);
    if (error) return -LINUX_ENOMEM;
    error = mm_protect(view, (uint64_t)address, page, 1 | 4); // PROT_READ | PROT_EXEC
    return error ? error : address;
}

int kernel_program_place_images(const MmSpace *view, struct Instance *instance, KernelProgram *program,
                                KernelProgramPlaced *out) {
    ElfImage *image = &program->image;
    const uint64_t mask = view->memory->page_size - 1;
    *out = (KernelProgramPlaced){.machine = image->machine};
    int64_t stack = place_stack(view, image->machine);
    if (stack < 0) return (int)stack;
    out->stack.value = (uint64_t)stack;

    // A position-independent program goes where the layout puts one, with the heap growing above it.
    KernelImageFile file = kernel_program_image(program);
    int64_t bias = kernel_image_load(view, instance, &file, image, mm_program_hint(view), 0);
    if (bias < 0) return (int)bias;
    GuestRegion last = image->regions[image->region_count - 1];
    out->base = (image->regions[0].start.value & ~mask) + (uint64_t)bias;
    out->brk = (last.start.value + last.size + (uint64_t)bias + mask) & ~mask;
    out->entry = image->entry;

    // A dynamically linked program starts in its interpreter, which loads the rest.
    if (image->interpreter) {
        KernelImageFile interpreter = kernel_program_interpreter_image(program);
        bias = kernel_image_load(view, instance, &interpreter, &program->interpreter, 0, 0);
        if (bias < 0) return (int)bias;
        out->interpreter_base.value = (program->interpreter.regions[0].start.value & ~mask) + (uint64_t)bias;
        out->entry = program->interpreter.entry;
    }
    return 0;
}

int kernel_program_place(const MmSpace *view, struct Instance *instance, KernelProgram *program, const GuestCpuAux *cpu,
                         const unsigned char random[16], KernelProgramPlaced *out) {
    const KernelExec *exec = &program->exec;
    const ElfImage *image = &program->image;
    int placed = kernel_program_place_images(view, instance, program, out);
    if (placed) return placed;
    int64_t vdso = place_vdso(view, image->machine);
    if (vdso < 0) return (int)vdso;
    out->vdso.value = (uint64_t)vdso;
    if (guest_initial_stack(image, view->memory, guest_memory_data(view->memory, out->stack.value), out->interpreter_base,
                            out->vdso, cpu, random, exec->path, exec->argc, exec->argv, exec->envc, exec->envp,
                            &out->sp))
        return -LINUX_E2BIG;
    kernel_program_loaded(program);
    return 0;
}
