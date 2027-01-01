#include "worker/wasm_cross.h"
#include "worker/nommu_program.h"
#include "worker/wasm_aot_rt.h"
#include "worker/wasm_burst.h"
#include "worker/wasm_fast_path.h"

#include "core/event/park.h"
#include "core/fd/fd_table.h"
#include "core/linux_errno.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

struct WasmCross {
    const CrossGuest *guest; // NULL before its first program
    void *cpu;
    _Alignas(16) uint64_t regs[CROSS_CONTEXT_WORDS]; // the guest's struct GuestContext
};

static struct {
    GuestCpuModel model;
    GuestCpuAux aux;
    uint64_t (*counter)(void *);
} cross;

void wasm_cross_init(uint64_t (*counter)(void *)) {
    (void)guest_cpu_model_init(&cross.model, GUEST_AARCH64, GUEST_CPU_ARMV8, NULL, NULL);
    guest_cpu_auxv(&cross.model, &cross.aux);
    cross.counter = counter;
}

const GuestCpuModel *wasm_cross_cpu_model(void) { return &cross.model; }

WasmCross *wasm_cross_new(void) { return calloc(1, sizeof(WasmCross)); }

void wasm_cross_free(WasmCross *a) {
    if (!a) return;
    free(a->cpu);
    free(a);
}

// The CPU of `guest`, reset.
static int take_guest(WasmCross *a, const CrossGuest *guest) {
    if (a->guest != guest) {
        void *cpu = aligned_alloc(64, (guest->cpu_bytes + 63u) & ~(size_t)63u);
        if (!cpu) return -LINUX_ENOMEM;
        free(a->cpu);
        a->cpu = cpu;
        a->guest = guest;
    }
    memset(a->cpu, 0, guest->cpu_bytes);
    guest->init(a->cpu, &cross.model, cross.counter);
    return 0;
}

void *wasm_cross_cpu_state(WasmCross *a) { return a->cpu; }
struct GuestContext *wasm_cross_regs(WasmCross *a) { return (struct GuestContext *)(void *)a->regs; }
uint64_t wasm_cross_pc(const WasmCross *a) { return a->guest->pc(a->cpu); }
uint64_t wasm_cross_get_tls(const WasmCross *a) { return a->guest->get_tls(a->cpu); }
void wasm_cross_set_tls(WasmCross *a, uint64_t tls) { a->guest->set_tls(a->cpu, tls); }

int wasm_cross_install_program(WasmCross *a, NommuSpace *space, struct Instance *instance, KernelProgram *program,
                               size_t stack_bytes) {
    enum { SVC0 = 0xd4000001u };
    NommuProgramStart start;
    int error = nommu_program_install(space, instance, program, stack_bytes, &cross.aux, SVC0, &start);
    if (!error) error = take_guest(a, cross_guest(program->machine));
    if (!error) a->guest->start(a->cpu, start.entry, start.sp);
    return error;
}

void wasm_cross_save_regs(WasmCross *a) { a->guest->save(a->cpu, a->regs, 0); }

// The registers but the thread pointer, which is not among them.
void wasm_cross_load_regs(WasmCross *a) {
    uint64_t tls = a->guest->get_tls(a->cpu);
    a->guest->load(a->cpu, a->regs);
    a->guest->set_tls(a->cpu, tls);
}

void wasm_cross_call_from_regs(WasmCross *a, GuestSyscall *call) {
    a->guest->save(a->cpu, a->regs, 1);
    *call = (GuestSyscall){.regs = wasm_cross_regs(a),
                           .abi = a->guest->abi->machine == GUEST_AARCH32 ? GUEST_AARCH32 : 0};
    call->number = a->guest->call(a->cpu, call->args);
}

GuestSyscallResult wasm_cross_syscall(struct KernelTask *task, const GuestSyscall *call) {
    return task->process->abi->machine == GUEST_AARCH32 ? linux_aarch32_syscall(task, call) : linux_aarch64_syscall(task, call);
}

int wasm_cross_fork_state(WasmCross *dst, const WasmCross *src, uint64_t stack, int set_tls, uint64_t tls) {
    int error = take_guest(dst, src->guest);
    if (error) return error;
    memcpy(dst->cpu, src->cpu, src->guest->cpu_bytes);
    src->guest->copied(dst->cpu);
    src->guest->clear_exclusive(dst->cpu);
    src->guest->clone_returns(dst->cpu, stack);
    if (set_tls) src->guest->set_tls(dst->cpu, tls);
    return 0;
}

int wasm_cross_exit(WasmCross *a, const IrExit *exit, int fault_out[2], uint64_t *fault_addr_out) {
    if (exit->kind == IR_EXIT_JUMP) return WASM_CROSS_MISS;
    if (exit->kind == IR_EXIT_SYSCALL) return WASM_CROSS_SYSCALL;
    KernelGuestFault fault = {0};
    a->guest->exit(a->cpu, exit, &fault);
    if (fault_out) {
        fault_out[0] = fault.signal;
        fault_out[1] = fault.code;
    }
    if (fault_addr_out) *fault_addr_out = fault.address;
    return WASM_CROSS_TRAP;
}

// AArch64's only: AArch32's calls go through the compat layer, which needs their registers.
uint64_t wasm_cross_fast_syscall(WasmCross *a, struct KernelTask *task, struct GuestFdTable *files,
                                 uint64_t next_pc, const int *lazy_pending, _Atomic int *kicked) {
    if (a->guest != &cross_guest_aarch64) return 0;
    GuestSyscall call = {0};
    uint64_t nr = call.number = a->guest->call(a->cpu, call.args);
    int rootfs_fd = 0;
#ifndef __wasm_atomics__
    if (nr == 63 || nr == 64 || nr == 67 || nr == 68) {
        const GuestFdResource *res = guest_fd_get(files, (int)(int32_t)call.args[0]);
        rootfs_fd = (res && res->kind == GUEST_FILE_ROOTFS);
    }
#else
    (void)files;
#endif
    if (!wasm_aot_fast_syscall_ok_aarch64(nr, call.args[1], call.args[3], rootfs_fd)) return 0;
    if (!wasm_burst_syscall_ok(task, GUEST_AARCH64, nr)) return 0;
    GuestSyscallResult result = linux_aarch64_syscall(task, &call);
    if ((lazy_pending && *lazy_pending) || result.exited || result.value == KERNEL_PARK) {
        // Made again once its page has come (`lazy_pending`).
        if (!result.exited && result.value != KERNEL_PARK) (void)wasm_burst_syscall_end(task, nr, result.value);
        return 0;
    }
    if (wasm_burst_syscall_end(task, nr, result.value)) atomic_store(kicked, 1);
    a->guest->call_returned(a->cpu, (uint64_t)result.value, next_pc);
    return 1;
}
