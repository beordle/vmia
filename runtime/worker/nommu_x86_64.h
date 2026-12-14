#ifndef ELF_RUNTIME_WORKER_NOMMU_X86_64_H
#define ELF_RUNTIME_WORKER_NOMMU_X86_64_H

// Shared zero-overhead x86-64 IR interpreter helpers and ELF program loader
// for no-MMU workers (worker/wasm_x86_64.c and worker/esp32_x86_64.c).

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/ir/ir_interp.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"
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
#include <string.h>

enum {
    NOMMU_X86_USER_CS = 0x33,
    NOMMU_X86_USER_SS = 0x2b,
};

static inline size_t nommu_x86_read_code(const GuestMemory *memory, uint64_t pc, unsigned char *out, size_t max) {
    size_t n = guest_memory_prefix(memory, (GuestAddress){pc}, max, GUEST_EXEC);
    if (n) guest_memory_read(memory, pc, out, n);
    return n;
}

static inline int nommu_x86_code_writable(const GuestMemory *memory, uint64_t pc, size_t len) {
    for (uint64_t at = pc & ~(uint64_t)(X86_LIFT_PAGE - 1); at < pc + len; at += X86_LIFT_PAGE) {
        size_t index;
        if (!mm_find_region(memory, at < pc ? pc : at, &index) ||
            (guest_region_at(memory, index)->permissions & (GUEST_WRITE | GUEST_SHARED)))
            return 1;
    }
    return 0;
}

static inline int nommu_x86_access_fault(const GuestMemory *memory, uint64_t addr, size_t size, unsigned need) {
    size_t allowed = guest_memory_prefix(memory, (GuestAddress){addr}, size, need);
    if (allowed == size) return 0;
    uint64_t at = addr + allowed;
    size_t index;
    const GuestRegion *region = at - memory->stack.start.value < memory->stack.size ? &memory->stack
                                : mm_find_region(memory, at, &index)                 ? guest_region_at(memory, index)
                                                                                     : NULL;
    if (!region) return IR_FAULT_MAPERR;
    return (region->permissions & need) == need ? IR_FAULT_BUS : IR_FAULT_ACCERR;
}

static inline int nommu_x86_memory_read(const GuestMemory *memory, uint64_t addr, void *out, size_t size) {
    int fault = nommu_x86_access_fault(memory, addr, size, GUEST_READ);
    if (!fault) guest_memory_read(memory, addr, out, size);
    return fault;
}

static inline int nommu_x86_memory_write(const GuestMemory *memory, uint64_t addr, const void *in, size_t size) {
    int fault = nommu_x86_access_fault(memory, addr, size, GUEST_WRITE);
    if (!fault) guest_memory_write(memory, addr, in, size);
    return fault;
}

// The thread's registers into `regs`, its vector registers into `xsave` (`size` bytes: 576 keeps x87
// and SSE, X86_CPU_XSAVE_BYTES AVX too where the guest's model has it).
static inline void nommu_x86_save_regs(const X86CpuState *s, unsigned char *xsave, size_t size, GuestContext *regs) {
    *regs = (GuestContext){.xsave = xsave, .xsave_size = size,
                           .xsave_features = x86_cpu_xsave_features(s->env ? s->env->cpu : NULL, size),
                           .cs = NOMMU_X86_USER_CS, .ss = NOMMU_X86_USER_SS};
    memset(xsave + 512, 0, 64);
    x86_cpu_state_save(s, regs);
}

static inline void nommu_x86_load_regs(X86CpuState *s, const GuestContext *regs) {
    uint64_t fs = s->fs_base, gs = s->gs_base;
    x86_cpu_state_load(s, regs);
    s->fs_base = fs;
    s->gs_base = gs;
}

static inline void nommu_x86_call_from_regs(const X86CpuState *s, GuestContext *regs, GuestSyscall *call) {
    const uint64_t *g = s->gpr;
    *call = (GuestSyscall){.number = g[X86_RAX], .args = {g[X86_RDI], g[X86_RSI], g[X86_RDX], g[10], g[8], g[9]},
                           .regs = regs};
}

static inline int64_t nommu_x86_arch_prctl(X86CpuState *s, const GuestMemory *memory, uint64_t code,
                                           uint64_t argument) {
    enum { ARCH_SET_GS = 0x1001, ARCH_SET_FS = 0x1002, ARCH_GET_FS = 0x1003, ARCH_GET_GS = 0x1004 };
    switch (code) {
    case ARCH_SET_FS: s->fs_base = argument; return 0;
    case ARCH_SET_GS: s->gs_base = argument; return 0;
    case ARCH_GET_FS: case ARCH_GET_GS: {
        uint64_t value = code == ARCH_GET_FS ? s->fs_base : s->gs_base;
        return guest_copy_out(memory, argument, &value, sizeof value) ? -LINUX_EFAULT : 0;
    }
    default: return -LINUX_EINVAL;
    }
}

static inline void nommu_x86_watch_image(const NommuSpace *space, const KernelImageFile *file,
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

static inline int64_t nommu_x86_install_vdso(NommuSpace *space) {
    size_t page = space->memory.page_size;
    int64_t address = nommu_space_reserve(space, page);
    if (address < 0) return address;
    void *vdso = guest_memory_data(&space->memory, (uint64_t)address);
    if (guest_vdso_build(vdso, page, GUEST_X86_64, GUEST_VDSO_X86_SYSCALL)) return -LINUX_ENOMEM;
    MmSpace view = nommu_space_view(space);
    int error = mm_protect(&view, (uint64_t)address, page, 1 | 4); // PROT_READ | PROT_EXEC
    return error ? error : address;
}

static inline int nommu_x86_install_program(NommuSpace *space, struct Instance *instance, KernelProgram *program,
                                            size_t stack_bytes, const GuestCpuAux *cpu_aux, const X86CpuEnv *env,
                                            X86CpuState *cpu_state) {
    KernelExec *exec = &program->exec;
    int64_t stack = nommu_space_map_stack(space, stack_bytes);
    if (stack < 0) return (int)stack;
    KernelImageFile file = kernel_program_image(program);
    MmSpace layout = nommu_space_view(space);
    int64_t bias = kernel_image_load(&layout, instance, &file, &program->image, mm_program_hint(&layout), 0);
    if (bias < 0) return (int)bias;
    nommu_x86_watch_image(space, &file, &program->image, bias);
    uint64_t entry = program->image.entry.value;
    uint64_t mask = space->memory.page_size - 1;
    GuestRegion last = program->image.regions[program->image.region_count - 1];
    space->brk_start = space->brk = (last.start.value + last.size + (uint64_t)bias + mask) & ~mask;
    GuestAddress interpreter_base = {0};
    if (program->image.interpreter) {
        KernelImageFile interpreter = kernel_program_interpreter_image(program);
        int64_t interp_bias = kernel_image_load(&layout, instance, &interpreter, &program->interpreter, 0, 0);
        if (interp_bias < 0) return (int)interp_bias;
        nommu_x86_watch_image(space, &interpreter, &program->interpreter, interp_bias);
        entry = program->interpreter.entry.value;
        interpreter_base.value = (program->interpreter.regions[0].start.value & ~mask) + (uint64_t)interp_bias;
    }
    int64_t vdso = nommu_x86_install_vdso(space);
    if (vdso < 0) return (int)vdso;
    unsigned char random[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    (void)host_random_bytes(random, sizeof random);
    GuestAddress sp;
    if (guest_initial_stack_in(&space->memory, &program->image,
                               interpreter_base, (GuestAddress){(uint64_t)vdso}, cpu_aux, random, exec->path,
                               exec->argc, exec->argv, exec->envc, exec->envp, &sp))
        return -LINUX_E2BIG;
    kernel_program_loaded(program);
    x86_cpu_state_init(cpu_state, env);
    cpu_state->rip = entry;
    cpu_state->gpr[X86_RSP] = sp.value;
    return 0;
}

#endif
