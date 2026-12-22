#ifndef ELF_RUNTIME_WORKER_NOMMU_AARCH64_H
#define ELF_RUNTIME_WORKER_NOMMU_AARCH64_H

// Shared AArch64 IR interpreter helpers and ELF program loader for no-MMU workers
// (worker/wasm_aarch64.c).

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "arch/ir/ir_interp.h"
#include "core/guest.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/image.h"
#include "core/task/program.h"
#include "core/task/vdso.h"
#include "host/nommu/paged_space.h"
#include "worker/nommu_program.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { NOMMU_AARCH64_SVC0 = 0xd4000001u };

static inline size_t nommu_aarch64_read_code(const GuestMemory *memory, uint64_t pc, unsigned char *out, size_t max) {
    size_t n = guest_memory_prefix(memory, (GuestAddress){pc}, max, GUEST_EXEC);
    if (n) guest_memory_read(memory, pc, out, n);
    return n;
}

static inline int nommu_aarch64_code_writable(const GuestMemory *memory, uint64_t pc, size_t len) {
    for (uint64_t at = pc & ~(uint64_t)(AARCH64_LIFT_PAGE - 1); at < pc + len; at += AARCH64_LIFT_PAGE) {
        size_t index;
        if (!mm_find_region(memory, at < pc ? pc : at, &index) ||
            (guest_region_at(memory, index)->permissions & (GUEST_WRITE | GUEST_SHARED)))
            return 1;
    }
    return 0;
}

static inline int nommu_aarch64_access_fault(const GuestMemory *memory, uint64_t addr, size_t size, unsigned need) {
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

static inline int nommu_aarch64_memory_read(const GuestMemory *memory, uint64_t addr, void *out, size_t size) {
    int fault = nommu_aarch64_access_fault(memory, addr, size, GUEST_READ);
    if (!fault) guest_memory_read(memory, addr, out, size);
    return fault;
}

static inline int nommu_aarch64_memory_write(const GuestMemory *memory, uint64_t addr, const void *in, size_t size) {
    int fault = nommu_aarch64_access_fault(memory, addr, size, GUEST_WRITE);
    if (!fault) guest_memory_write(memory, addr, in, size);
    return fault;
}

static inline void nommu_aarch64_save_regs(const AArch64CpuState *s, unsigned char vbuf[32][16], GuestContext *regs) {
    memset(regs, 0, sizeof *regs);
    regs->v = vbuf;
    aarch64_cpu_state_save(s, regs);
}

static inline void nommu_aarch64_load_regs(AArch64CpuState *s, const GuestContext *regs) {
    uint64_t tpidr = s->tpidr_el0;
    aarch64_cpu_state_load(s, regs);
    s->tpidr_el0 = tpidr;
}

static inline void nommu_aarch64_call_from_regs(const AArch64CpuState *s, GuestContext *regs, GuestSyscall *call) {
    regs->orig_x0 = s->x[0];
    *call = (GuestSyscall){
        .number = s->x[8],
        .args = {s->x[0], s->x[1], s->x[2], s->x[3], s->x[4], s->x[5]},
        .regs = regs,
    };
}

static inline int nommu_aarch64_install_program(NommuSpace *space, struct Instance *instance, KernelProgram *program,
                                                size_t stack_bytes, const GuestCpuAux *cpu_aux,
                                                const AArch64CpuEnv *env, AArch64CpuState *cpu_state) {
    NommuProgramStart start;
    int error = nommu_program_install(space, instance, program, stack_bytes, cpu_aux, NOMMU_AARCH64_SVC0, &start);
    if (error) return error;
    aarch64_cpu_state_init(cpu_state, env);
    cpu_state->pc = start.entry;
    cpu_state->sp = start.sp;
    return 0;
}

#endif
