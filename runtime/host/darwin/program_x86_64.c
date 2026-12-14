#include "program_x86_64.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "host/posix/errno_map.h"
#include "core/task/image.h"
#include "core/task/vdso.h"

// Why fixed-address `image` did not load: where it is linked, and the host's memory that is there
// (memory_x86_64.c: what the host had before the guest's low addresses were reserved).
static const char *fixed_failure(DarwinX86Memory *address_space, const ElfImage *image, const MmSpace *space) {
    uint64_t low, high, holder_start, holder_end;
    unsigned tag;
    char *failure = address_space->failure;
    size_t room = sizeof(address_space->failure);
    if (kernel_image_span(image, space->memory->page_size, &low, &high)) {
        snprintf(failure, room, "Darwin cannot map this ELF at its linked address");
    } else if (!darwin_x86_low_holder(low, high - low, &holder_start, &holder_end, &tag)) {
        snprintf(failure, room,
                 "Darwin cannot map this ELF at its linked address [0x%llx, 0x%llx): the host has memory at "
                 "[0x%llx, 0x%llx), tag %u",
                 (unsigned long long)low, (unsigned long long)high, (unsigned long long)holder_start,
                 (unsigned long long)holder_end, tag);
    } else {
        snprintf(failure, room, "Darwin cannot map this ELF at its linked address [0x%llx, 0x%llx)",
                 (unsigned long long)low, (unsigned long long)high);
    }
    return failure;
}

static const char *load_image(DarwinX86Memory *address_space, struct Instance *instance,
                              const KernelImageFile *file, ElfImage *image, GuestAddress *interpreter_base) {
    MmSpace space = image->fixed ? darwin_x86_memory_view(address_space) : address_space->space;
    uint64_t preferred = interpreter_base ? 0 : mm_program_hint(&space);
    address_space->loading_image = 1;
    int64_t bias = kernel_image_load(&space, instance, file, image, preferred, 0);
    address_space->loading_image = 0;
    if (bias < 0 && image->fixed) return fixed_failure(address_space, image, &space);
    if (bias < 0) return "Darwin cannot allocate the PIE ELF image";
    uint64_t mask = space.memory->page_size - 1;
    if (interpreter_base) {
        interpreter_base->value = (image->regions[0].start.value & ~mask) + (uint64_t)bias;
    } else {
        GuestRegion last = image->regions[image->region_count - 1];
        address_space->heap_start = address_space->brk =
            (last.start.value + last.size + (uint64_t)bias + mask) & ~mask;
    }
    return NULL;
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

// MmTake: reserve the stack and its guard page at `start` without overwriting any live host
// mapping (e.g. the old stack during execve before commit).
static int take_stack(void *context, uint64_t start, uint64_t size) {
    (void)context;
    mach_vm_address_t address = start;
    if (mach_vm_allocate(mach_task_self(), &address, size, VM_FLAGS_FIXED)) return -LINUX_EEXIST;
    if (mprotect((void *)(uintptr_t)start, size, PROT_NONE)) {
        mach_vm_deallocate(mach_task_self(), address, size);
        return -LINUX_ENOMEM;
    }
    return 0;
}

// The stack (and its guard page below) of a process that can be snapshotted goes in the guest's
// arena, where the layout puts it (core/mm/mm.h), so that a restore finds it free; the guard page is
// then a region core/mm knows of, which nothing is placed over and a snapshot has. Any other
// process's stack is where the host puts it, as before the arena one was verified on a Mac
// (refactor/90-known-defects.md).
static const char *build_stack(DarwinX86Memory *address_space, const KernelProgram *program,
                               GuestAddress interpreter_base, GuestAddress vdso,
                               const GuestCpuModel *model, GuestAddress *sp) {
    GuestMemory *memory = address_space->space.memory;
    size_t size = MM_STACK_BYTES;
    size_t page = memory->page_size;
    unsigned char *stack;
    if (address_space->snapshots) {
        int64_t guard = mm_place_in(&address_space->space, 0, size + page, take_stack, NULL);
        if (guard < 0) return "cannot reserve the Linux guest stack";
        stack = (unsigned char *)(uintptr_t)guard + page;
        if (mprotect(stack, size, PROT_READ | PROT_WRITE) ||
            mm_record_map(memory, (uint64_t)guard, page, GUEST_ANONYMOUS)) {
            munmap((void *)(uintptr_t)guard, size + page);
            return "cannot map the Linux guest stack";
        }
    } else {
        unsigned char *mapping = mmap(NULL, size + page, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mapping == MAP_FAILED) return "cannot reserve the Linux guest stack";
        stack = mapping + page;
        if (mprotect(stack, size, PROT_READ | PROT_WRITE)) {
            munmap(mapping, size + page);
            return "cannot map the Linux guest stack";
        }
    }
    memory->stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = size, .permissions = GUEST_READ | GUEST_WRITE};
    GuestCpuAux cpu;
    guest_cpu_auxv(model, &cpu);
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    const KernelExec *exec = &program->exec;
    if (guest_initial_stack(&program->image, memory, stack, interpreter_base, vdso,
                            &cpu, random, exec->path, exec->argc, exec->argv, exec->envc, exec->envp, sp))
        return "cannot construct the Linux initial stack";
    return NULL;
}

const char *darwin_x86_program_load(DarwinX86Memory *address_space, struct Instance *instance, KernelProgram *program,
                                    const GuestCpuModel *model,
                                    GuestAddress *entry, GuestAddress *sp) {
    KernelImageFile file = kernel_program_image(program);
    const char *error = load_image(address_space, instance, &file, &program->image, NULL);
    if (error) return error;
    *entry = program->image.entry;
    GuestAddress interpreter_base = {0}, vdso;
    if (program->image.interpreter) {
        KernelImageFile interpreter = kernel_program_interpreter_image(program);
        error = load_image(address_space, instance, &interpreter, &program->interpreter, &interpreter_base);
        if (error) return error;
        *entry = program->interpreter.entry;
    }
    error = load_vdso(&address_space->space, &vdso);
    if (error) return error;
    error = build_stack(address_space, program, interpreter_base, vdso, model, sp);
    if (!error) kernel_program_loaded(program);
    return error;
}
