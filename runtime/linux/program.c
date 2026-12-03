#include "program.h"
#include "../core/errno_map.h"
#include "../core/mm.h"
#include "../core/sys_file.h"
#include "../core/vdso.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>

void linux_program_release(LinuxPreparedProgram *prepared) {
    kernel_program_release(&prepared->program);
    for (size_t i = 0; i < sizeof(prepared->images) / sizeof(prepared->images[0]); ++i)
        free((void *)prepared->images[i].entries);
    *prepared = (LinuxPreparedProgram){0};
}

static unsigned host_protection(unsigned permissions) {
    return (permissions & GUEST_READ ? PROT_READ : 0) | (permissions & GUEST_WRITE ? PROT_WRITE : 0) |
           (permissions & GUEST_EXEC ? PROT_EXEC : 0);
}

// Maps an ELF image planned by elf_plan: one reservation for its whole span, segments copied in,
// the gaps between them unmapped, then each segment given its permissions. A position-independent
// image goes at `preferred` when that is free. Returns the load bias, or a negative Linux errno.
static int64_t load_elf(LinuxAddressSpace *space, const unsigned char *data, ElfImage *image, uint64_t preferred) {
    uint64_t mask = space->memory.page_size - 1;
    uint64_t low = image->regions[0].start.value & ~mask, high = low;
    for (size_t i = 0; i < image->region_count; ++i) {
        uint64_t start = image->regions[i].start.value & ~mask;
        uint64_t end = image->regions[i].start.value + image->regions[i].size;
        if (start < high || end > UINT64_MAX - mask) return -LINUX_ENOEXEC;
        high = (end + mask) & ~mask;
    }
    int64_t base = linux_memory_reserve(space, image->fixed ? low : preferred, high - low, image->fixed);
    if (base < 0) return base;
    uint64_t bias = (uint64_t)base - low, previous_end = (uint64_t)base;
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        memcpy((void *)(uintptr_t)(region.start.value + bias), data + image->file_segments[i].offset,
               (size_t)image->file_segments[i].size);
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
        int error = linux_memory_protect(space, start, end - start, host_protection(region.permissions));
        if (error) return error;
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

// An image loaded with `bias`, as the engines see it: its code and its entry points, for engines
// that translate ahead of time.
static int code_image(const LinuxAddressSpace *space, const unsigned char *data, size_t size, const ElfImage *image,
                      uint64_t bias, GuestCodeImage *out) {
    size_t count = 0;
    uint64_t *entries = elf_function_addresses(data, size, bias, &count);
    uint64_t *grown = realloc(entries, (count + 1) * sizeof(*entries));
    if (!grown) {
        free(entries);
        return -LINUX_ENOMEM;
    }
    grown[count] = image->entry.value;
    *out = (GuestCodeImage){
        .start = (image->regions[0].start.value + bias) & ~(space->memory.page_size - 1),
        .end = image_end(space, image, bias),
        .entries = grown,
        .entry_count = count + 1,
    };
    return 0;
}

// The vDSO, a one-page image, which `image` describes for the engines.
static int64_t install_vdso(LinuxAddressSpace *space, GuestCodeImage *image) {
    size_t page = space->memory.page_size;
    int64_t address = linux_memory_reserve(space, 0, page, 0);
    if (address < 0) return address;
    void *vdso = (void *)(uintptr_t)address;
    if (guest_vdso_build(vdso, page, GUEST_X86_64, GUEST_VDSO_X86_SYSCALL)) return -LINUX_ENOMEM;
    int error = linux_memory_protect(space, (uint64_t)address, page, PROT_READ | PROT_EXEC);
    if (error) return error;
    size_t count = 0;
    uint64_t *entries = elf_function_addresses(vdso, page, (uint64_t)address, &count);
    *image = (GuestCodeImage){.start = (uint64_t)address, .end = (uint64_t)address + page, .entries = entries,
                              .entry_count = count};
    return address;
}

int linux_program_install(LinuxAddressSpace *space, LinuxPreparedProgram *prepared, const GuestCpuAux *cpu,
                          LinuxProgram *out) {
    KernelProgram *program = &prepared->program;
    KernelExec *exec = &program->exec;
    // The layout every worker uses (core/mm.h), in its order: the stack at the top of the arena, a
    // position-independent program at MM_ARENA_PROGRAMS with the heap (brk) growing above it, the
    // interpreter and the vDSO top-down below the stack.
    int64_t stack = linux_memory_map_stack(space, MM_STACK_BYTES);
    if (stack < 0) return (int)stack;
    int64_t bias = load_elf(space, exec->data, &program->image, MM_ARENA_PROGRAMS);
    if (bias < 0) return (int)bias;
    *out = (LinuxProgram){.entry = program->image.entry.value, .images = prepared->images, .image_count = 1};
    int error = code_image(space, exec->data, exec->size, &program->image, (uint64_t)bias, &prepared->images[0]);
    if (error) return error;
    space->brk_start = space->brk = image_end(space, &program->image, (uint64_t)bias);

    // A dynamically linked program starts in its interpreter, which loads the rest.
    GuestAddress interpreter_base = {0};
    if (program->image.interpreter) {
        int64_t interpreter_bias = load_elf(space, program->interpreter_data, &program->interpreter, 0);
        if (interpreter_bias < 0) return (int)interpreter_bias;
        if ((error = code_image(space, program->interpreter_data, program->interpreter_size, &program->interpreter,
                                (uint64_t)interpreter_bias, &prepared->images[1])))
            return error;
        interpreter_base.value = prepared->images[1].start;
        out->entry = program->interpreter.entry.value;
        out->image_count = 2;
    }

    int64_t vdso = install_vdso(space, &prepared->images[out->image_count]);
    if (vdso < 0) return (int)vdso;
    if (prepared->images[out->image_count].entry_count) ++out->image_count;
    unsigned char random[16];
    if (getrandom(random, sizeof(random), 0) != sizeof(random)) return -LINUX_EIO;
    GuestAddress sp;
    if (guest_initial_stack(&program->image, space->memory.stack, (unsigned char *)(uintptr_t)stack,
                            space->memory.page_size, interpreter_base, (GuestAddress){(uint64_t)vdso},
                            cpu, random, exec->path, exec->argc, exec->argv, exec->envc, exec->envp,
                            &sp))
        return -LINUX_E2BIG;
    out->sp = sp.value;
    return 0;
}
