#ifndef ELF_RUNTIME_WORKER_NOMMU_PROGRAM_H
#define ELF_RUNTIME_WORKER_NOMMU_PROGRAM_H

// A program of any guest loaded into a NommuSpace, for the workers of the hosts without an MMU
// (nommu_x86_64.h, nommu_aarch64.h, wasm_cross.c).

#include "core/guest.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/image.h"
#include "core/task/program.h"
#include "core/task/vdso.h"
#include "host/nommu/paged_space.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t entry, sp;
} NommuProgramStart;

static inline void nommu_program_watch(const NommuSpace *space, const KernelImageFile *file,
                                         const ElfImage *plan, int64_t bias) {
    if (!space->watch || !file->bytes) return;
    uint64_t page = space->memory.page_size, mask = page - 1;
    for (size_t i = 0; i < plan->region_count; ++i) {
        unsigned permissions = plan->regions[i].permissions;
        if (!(permissions & GUEST_EXEC) || (permissions & GUEST_WRITE)) continue;
        KernelImageSegment segment;
        kernel_image_segment(plan, i, page, &segment);
        if (!segment.bytes) continue;
        space->watch->mapped(space->watch_context, (uint64_t)bias + segment.address, (segment.bytes + mask) & ~mask,
                             file->bytes->data, file->bytes->size, segment.offset);
    }
}

// The vDSO of `machine`, whose functions enter the kernel with `syscall`: its address, or 0 for ARM,
// which has the vectors page instead.
static inline int64_t nommu_program_vdso(NommuSpace *space, GuestMachine machine, uint32_t syscall) {
    if (machine == GUEST_AARCH32) return kernel_image_map_vectors(nommu_space_view(space));
    size_t page = space->memory.page_size;
    int64_t address = nommu_space_reserve(space, page);
    if (address < 0) return address;
    void *vdso = guest_memory_data(&space->memory, (uint64_t)address);
    if (guest_vdso_build(vdso, page, machine, syscall)) return -LINUX_ENOMEM;
    MmSpace view = nommu_space_view(space);
    int error = mm_protect(&view, (uint64_t)address, page, 1 | 4); // PROT_READ | PROT_EXEC
    return error ? error : address;
}

static inline int nommu_program_install(NommuSpace *space, struct Instance *instance, KernelProgram *program,
                                            size_t stack_bytes, const GuestCpuAux *cpu_aux, uint32_t vdso_syscall,
                                        NommuProgramStart *start) {
    KernelExec *exec = &program->exec;
    const GuestMachine machine = program->image.machine;
    nommu_space_set_compat32(space, guest_machine_is_32bit(machine) ? machine : GUEST_ANY);
    int64_t stack = nommu_space_map_stack(space, stack_bytes);
    if (stack < 0) return (int)stack;
    KernelImageFile file = kernel_program_image(program);
    MmSpace layout = nommu_space_view(space);
    int64_t bias = kernel_image_load(&layout, instance, &file, &program->image, mm_program_hint(&layout), 0);
    if (bias < 0) return (int)bias;
    nommu_program_watch(space, &file, &program->image, bias);
    uint64_t entry = program->image.entry.value;
    uint64_t mask = space->memory.page_size - 1;
    GuestRegion last = program->image.regions[program->image.region_count - 1];
    space->brk_start = space->brk = (last.start.value + last.size + (uint64_t)bias + mask) & ~mask;
    GuestAddress interpreter_base = {0};
    if (program->image.interpreter) {
        KernelImageFile interpreter = kernel_program_interpreter_image(program);
        int64_t interp_bias = kernel_image_load(&layout, instance, &interpreter, &program->interpreter, 0, 0);
        if (interp_bias < 0) return (int)interp_bias;
        nommu_program_watch(space, &interpreter, &program->interpreter, interp_bias);
        entry = program->interpreter.entry.value;
        interpreter_base.value = (program->interpreter.regions[0].start.value & ~mask) + (uint64_t)interp_bias;
    }
    int64_t vdso = nommu_program_vdso(space, machine, vdso_syscall);
    if (vdso < 0) return (int)vdso;
    unsigned char random[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    (void)host_random_bytes(random, sizeof random);
    GuestAddress sp;
    if (guest_initial_stack_in(&space->memory, &program->image,
                               interpreter_base, (GuestAddress){(uint64_t)vdso}, cpu_aux, random, exec->path,
                               exec->argc, exec->argv, exec->envc, exec->envp, &sp))
        return -LINUX_E2BIG;
    kernel_program_loaded(program);
    *start = (NommuProgramStart){.entry = entry, .sp = sp.value};
    return 0;
}

#endif
