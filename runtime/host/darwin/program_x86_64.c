#include "program_x86_64.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "core/task/image.h"
#include "core/task/vdso.h"

// The first address after an image loaded with `bias`: where its heap starts.
static uint64_t image_end(const GuestMemory *memory, const ElfImage *image, uint64_t bias) {
    GuestRegion last = image->regions[image->region_count - 1];
    uint64_t mask = memory->page_size - 1;
    return (last.start.value + last.size + bias + mask) & ~mask;
}

static const char *load_vdso(const MmSpace *space, GuestAddress *vdso) {
    size_t page = space->memory->page_size;
    int64_t address = mm_place(space, 0, page, GUEST_READ | GUEST_WRITE, 0);
    if (address < 0) return "cannot map the Linux x86-64 vDSO";
    void *mapping = (void *)(uintptr_t)address;
    // Leave vvar disabled. The shared vDSO dispatches its clock calls through the guest syscall ABI.
    if (guest_vdso_build(mapping, page, GUEST_X86_64, GUEST_VDSO_X86_SYSCALL) ||
        mprotect(mapping, page, PROT_READ) || mm_record_protect(space->memory, address, page, GUEST_READ | GUEST_EXEC)) {
        mm_unmap(space, address, page);
        return "cannot initialize the Linux x86-64 vDSO";
    }
    *vdso = (GuestAddress){(uint64_t)address};
    return NULL;
}

static const char *build_stack(DarwinX86Memory *address_space, const KernelProgram *program,
                               GuestAddress interpreter_base, GuestAddress vdso,
                               const GuestCpuModel *model, GuestAddress *sp) {
    GuestMemory *memory = address_space->space.memory;
    GuestCpuAux cpu;
    guest_cpu_auxv(model, &cpu);
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    const KernelExec *exec = &program->exec;
    if (guest_initial_stack(&program->image, memory->stack, (void *)(uintptr_t)memory->stack.start.value,
                            memory->page_size, interpreter_base, vdso, &cpu, random, exec->path, exec->argc,
                            exec->argv, exec->envc, exec->envp, sp))
        return "cannot construct the Linux initial stack";
    return NULL;
}

// The layout every worker uses (core/mm/mm.h), in its order: the stack at the top of the arena, a
// position-independent program where the layout puts one (mm_program_hint) with the heap (brk)
// growing above it, the interpreter and the vDSO top-down below the stack. Each image through
// kernel_image_load: a fixed-address one at its own addresses. The instance keeps no images
// (core/task/image.h) on macOS yet: each is copied in.
const char *darwin_x86_program_load(DarwinX86Memory *address_space, KernelProgram *program,
                                    const GuestCpuModel *model,
                                    GuestAddress *entry, GuestAddress *sp) {
    if (darwin_x86_memory_map_stack(address_space, MM_STACK_BYTES) < 0) return "cannot map the Linux guest stack";
    const MmSpace *space = &address_space->space;
    KernelImageFile file = kernel_program_image(program);
    int64_t bias = kernel_image_load(space, NULL, &file, &program->image, mm_program_hint(space), 0);
    if (bias < 0) return "cannot map the program where the layout puts it";
    address_space->brk_start = address_space->brk = image_end(space->memory, &program->image, (uint64_t)bias);
    *entry = program->image.entry;
    GuestAddress interpreter_base = {0}, vdso;
    if (program->image.interpreter) {
        KernelImageFile interpreter = kernel_program_interpreter_image(program);
        int64_t interpreter_bias = kernel_image_load(space, NULL, &interpreter, &program->interpreter, 0, 0);
        if (interpreter_bias < 0) return "cannot map the program's interpreter";
        uint64_t mask = space->memory->page_size - 1;
        interpreter_base.value = (program->interpreter.regions[0].start.value & ~mask) + (uint64_t)interpreter_bias;
        *entry = program->interpreter.entry;
    }
    const char *error = load_vdso(space, &vdso);
    return error ? error : build_stack(address_space, program, interpreter_base, vdso, model, sp);
}
