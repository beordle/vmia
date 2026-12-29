#ifndef ELF_RUNTIME_WORKER_NOMMU_X86_64_H
#define ELF_RUNTIME_WORKER_NOMMU_X86_64_H

// Shared zero-overhead x86-64 IR interpreter helpers and ELF program loader
// for no-MMU workers (worker/wasm_x86_64.c and worker/esp32_x86_64.c).

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "abi/x86_64/user_desc.h"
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
#include "worker/nommu_program.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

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

// The address of a page fault that an access from `addr` on met: its first byte in a page that does
// not allow it. No access spans more than two pages, so where the first allows it, that is the second's.
static inline uint64_t nommu_x86_fault_address(const GuestMemory *memory, uint64_t addr, unsigned need) {
    uint64_t rest = 4096 - (addr & 4095);
    return guest_memory_prefix(memory, (GuestAddress){addr}, rest, need) == rest ? addr + rest : addr;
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
                           .xsave_features = x86_cpu_xsave_features(s->env ? s->env->cpu : NULL, size)};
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

// INT 0x80 of a 64-bit process, whose one system call here is i386's set_thread_area (Wine's, for
// the FS of its 32-bit code): what EAX becomes.
static inline int64_t nommu_x86_compat_syscall(X86CpuState *s, const GuestMemory *memory) {
    enum { SET_THREAD_AREA = 243 };
    if ((uint32_t)s->gpr[X86_RAX] != SET_THREAD_AREA) return -LINUX_ENOSYS;
    X86TlsDescriptor desc;
    uint32_t address = (uint32_t)s->gpr[X86_RBX];
    if (guest_copy_in(memory, address, &desc, sizeof desc)) return -LINUX_EFAULT;
    int allocate = desc.entry == -1;
    X86ThreadSegments thread = {s->compat_tls, (uint16_t)s->selectors[4], (uint16_t)s->selectors[5], &s->fs_base,
                                &s->gs_base};
    int64_t result = x86_user_desc_tls_area(&thread, 1, &desc);
    if (!result && allocate && guest_copy_out(memory, address, &desc.entry, sizeof desc.entry)) result = -LINUX_EFAULT;
    return result;
}

static inline int64_t nommu_x86_arch_prctl(X86CpuState *s, const GuestMemory *memory, uint64_t code,
                                           uint64_t argument) {
    enum { ARCH_SET_GS = 0x1001, ARCH_SET_FS = 0x1002, ARCH_GET_FS = 0x1003, ARCH_GET_GS = 0x1004 };
    switch (code) {
    case ARCH_SET_FS: x86_cpu_set_base(s, 4, argument); return 0;
    case ARCH_SET_GS: x86_cpu_set_base(s, 5, argument); return 0;
    case ARCH_GET_FS: case ARCH_GET_GS: {
        uint64_t value = code == ARCH_GET_FS ? s->fs_base : s->gs_base;
        return guest_copy_out(memory, argument, &value, sizeof value) ? -LINUX_EFAULT : 0;
    }
    default: return -LINUX_EINVAL;
    }
}

static inline int nommu_x86_install_program(NommuSpace *space, struct Instance *instance, KernelProgram *program,
                                            size_t stack_bytes, const GuestCpuAux *cpu_aux, const X86CpuEnv *env,
                                            X86CpuState *cpu_state) {
    NommuProgramStart start;
    int error = nommu_program_install(space, instance, program, stack_bytes, cpu_aux, GUEST_VDSO_X86_SYSCALL, &start);
    if (error) return error;
    x86_cpu_state_init(cpu_state, env);
    cpu_state->rip = start.entry;
    cpu_state->gpr[X86_RSP] = start.sp;
    return 0;
}

#endif
