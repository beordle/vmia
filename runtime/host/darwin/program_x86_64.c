#include "program_x86_64.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "core/task/vdso.h"

static const char *load_image(DarwinX86Memory *address_space, ElfImage *image, const unsigned char *bytes) {
    const MmSpace *space = &address_space->space;
    const GuestMemory *memory = space->memory;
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
            return "Darwin cannot map this ELF at its linked address. Build it as a static PIE";
        base = start;
        if (mprotect((void *)base, size, PROT_NONE)) return "cannot protect the fixed ELF reservation";
    } else {
        uint64_t alignment = image->load_alignment > memory->page_size ? image->load_alignment : memory->page_size;
        uint64_t skip = (low - space->low) & (alignment - 1);
        if (skip > space->high - space->low || size > space->high - space->low - skip)
            return "ELF image does not fit in the Darwin guest address space";
        base = space->low + skip;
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
        region->start.value = start;
        region->size = end - start;
    }
    image->entry.value += bias;
    image->phdr.value += bias;
    address_space->heap_start = address_space->brk = base + size;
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

static const char *build_stack(GuestMemory *memory, const ElfImage *image, GuestAddress vdso,
                               const GuestCpuModel *model,
                               int argc, char **argv, char **envp, GuestAddress *sp) {
    size_t size = 8 << 20;
    size_t page = memory->page_size;
    unsigned char *mapping = mmap(NULL, size + page, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapping == MAP_FAILED) return "cannot reserve the Linux guest stack";
    unsigned char *stack = mapping + page;
    if (mprotect(stack, size, PROT_READ | PROT_WRITE)) return "cannot map the Linux guest stack";
    memory->stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = size, .permissions = GUEST_READ | GUEST_WRITE};
    GuestCpuAux cpu;
    guest_cpu_auxv(model, &cpu);
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    size_t envc = 0;
    while (envp[envc]) ++envc;
    if (guest_initial_stack(image, memory->stack, stack, page, (GuestAddress){0}, vdso,
                            &cpu, random, argv[0], (size_t)argc, argv, envc, envp, sp))
        return "cannot construct the Linux initial stack";
    return NULL;
}

const char *darwin_x86_program_load(DarwinX86Memory *address_space, const unsigned char *bytes, size_t size,
                                    const GuestCpuModel *model, int argc, char **argv, char **envp,
                                    GuestAddress *entry, GuestAddress *sp) {
    GuestMemory *memory = address_space->space.memory;
    ElfImage image;
    const char *error = elf_plan_executable(bytes, size, GUEST_X86_64, &image);
    if (error) return error;
    if (image.interpreter) error = "this worker supports static Linux x86_64 ELF only";
    else if (!(error = load_image(address_space, &image, bytes))) {
        memory->regions = image.regions;
        memory->region_count = image.region_count;
        image.regions = NULL; // The process's GuestMemory owns the mapped regions.
        GuestAddress vdso;
        error = load_vdso(&address_space->space, &vdso);
        if (!error) error = build_stack(memory, &image, vdso, model, argc, argv, envp, sp);
        if (!error) *entry = image.entry;
    }
    elf_plan_destroy(&image);
    return error;
}
