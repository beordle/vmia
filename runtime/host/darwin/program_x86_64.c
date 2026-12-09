#include "program_x86_64.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "host/posix/errno_map.h"
#include "core/task/vdso.h"

static const char *load_image(DarwinX86Memory *address_space, ElfImage *image, const unsigned char *bytes,
                              GuestAddress *interpreter_base) {
    const MmSpace *space = &address_space->space;
    GuestMemory *memory = space->memory;
    const size_t mask = memory->page_size - 1;
    uint64_t low = image->regions[0].start.value & ~mask;
    uint64_t high = low;
    for (size_t i = 0; i < image->region_count; ++i) {
        const GuestRegion *region = &image->regions[i];
        uint64_t end = region->start.value + region->size;
        if ((region->start.value & ~mask) < high || end > UINT64_MAX - mask)
            return "overlapping, unordered, or oversized ELF load pages";
        high = (end + mask) & ~mask;
    }
    size_t size = (size_t)(high - low);
    uintptr_t base;
    if (image->fixed) {
        mach_vm_address_t start = low;
        if (mach_vm_allocate(mach_task_self(), &start, size, VM_FLAGS_FIXED))
            return "Darwin cannot map this ELF at its linked address";
        address_space->fixed_start = start;
        address_space->fixed_size = size;
        base = start;
        if (mprotect((void *)base, size, PROT_NONE)) return "cannot protect the fixed ELF reservation";
    } else {
        uint64_t alignment = image->load_alignment > memory->page_size ? image->load_alignment : memory->page_size;
        if (size > space->high - space->low)
            return "ELF image does not fit in the Darwin guest address space";
        uint64_t step = (size + alignment - 1) & ~(alignment - 1);
        if (!step) return "ELF image does not fit in the Darwin guest address space";
        int allocated = 0;
        if (interpreter_base) {
            uint64_t top = space->high - size;
            base = top - ((top - low) & (alignment - 1));
            for (size_t tries = 0; tries < 64 && base >= space->low; ++tries) {
                if (mm_range_free(memory, base, size)) {
                    mach_vm_address_t start = base;
                    if (!mach_vm_allocate(mach_task_self(), &start, size, VM_FLAGS_FIXED)) {
                        allocated = 1;
                        break;
                    }
                }
                if (base < space->low + step) break;
                base -= step;
            }
        } else {
            uint64_t stride = step > (UINT64_C(1) << 28) ? step : (UINT64_C(1) << 28);
            for (size_t tries = 0; tries < 64; ++tries) {
                uint64_t hint = MM_ARENA_PROGRAMS + tries * stride;
                base = hint + ((low - hint) & (alignment - 1));
                if (base < space->low || base > space->high - size) break;
                if (mm_range_free(memory, base, size)) {
                    mach_vm_address_t start = base;
                    if (!mach_vm_allocate(mach_task_self(), &start, size, VM_FLAGS_FIXED)) {
                        allocated = 1;
                        break;
                    }
                }
            }
        }
        if (!allocated) return "Darwin cannot allocate the PIE ELF image";
        if (mprotect((void *)base, size, PROT_NONE)) {
            mach_vm_deallocate(mach_task_self(), base, size);
            return "cannot protect the PIE ELF reservation";
        }
    }

    uint64_t bias = base - low;
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion *region = &image->regions[i];
        region->start.value += bias;
        uintptr_t start = region->start.value & ~mask;
        uintptr_t end = (region->start.value + region->size + mask) & ~mask;
        if (mprotect((void *)start, end - start, PROT_READ | PROT_WRITE))
            return "cannot populate an ELF load segment";
        memcpy((void *)(uintptr_t)region->start.value, bytes + image->file_segments[i].offset,
               (size_t)image->file_segments[i].size);
        // Guest instructions only run from the engine's translated code banks.
        int protection = (region->permissions & GUEST_READ ? PROT_READ : 0) |
                         (region->permissions & GUEST_WRITE ? PROT_WRITE : 0);
        if (mprotect((void *)start, end - start, protection)) return "cannot protect an ELF load segment";
        if (mm_record_map(memory, start, end - start, region->permissions))
            return "cannot record an ELF load segment";
    }
    image->entry.value += bias;
    image->phdr.value += bias;
    if (interpreter_base) interpreter_base->value = bias;
    else address_space->heap_start = address_space->brk = base + size;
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
    if (guest_initial_stack(&program->image, memory->stack, stack, page, interpreter_base, vdso,
                            &cpu, random, exec->path, exec->argc, exec->argv, exec->envc, exec->envp, sp))
        return "cannot construct the Linux initial stack";
    return NULL;
}

const char *darwin_x86_program_load(DarwinX86Memory *address_space, KernelProgram *program,
                                    const GuestCpuModel *model,
                                    GuestAddress *entry, GuestAddress *sp) {
    const char *error = load_image(address_space, &program->image, program->exec.contents.data, NULL);
    if (error) return error;
    *entry = program->image.entry;
    GuestAddress interpreter_base = {0}, vdso;
    if (program->image.interpreter) {
        error = load_image(address_space, &program->interpreter, program->interpreter_contents.data,
                           &interpreter_base);
        if (error) return error;
        *entry = program->interpreter.entry;
    }
    error = load_vdso(&address_space->space, &vdso);
    return error ? error : build_stack(address_space, program, interpreter_base, vdso, model, sp);
}
