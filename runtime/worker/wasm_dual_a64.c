#include "worker/wasm_dual_a64.h"
#include "worker/nommu_aarch64.h"
#include "worker/wasm_aot_rt.h"
#include "worker/wasm_fast_path.h"

#include "core/event/park.h"
#include "core/fd/fd_table.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

struct WasmDualA64 {
    AArch64CpuState s;
    GuestContext regs;
    _Alignas(64) unsigned char vbuf[32][16];
};

static GuestCpuModel dual_a64_cpu;
static GuestCpuAux dual_a64_cpu_aux;
static AArch64CpuEnv dual_a64_env;
static int dual_a64_inited;

void wasm_dual_a64_env_init(uint64_t (*cntvct)(void *)) {
    if (dual_a64_inited) return;
    (void)guest_cpu_model_init(&dual_a64_cpu, GUEST_AARCH64, GUEST_CPU_ARMV8, NULL, NULL);
    dual_a64_env = (AArch64CpuEnv){.cpu = &dual_a64_cpu, .cntvct = cntvct, .cntfrq = UINT64_C(1000000000)};
    guest_cpu_auxv(&dual_a64_cpu, &dual_a64_cpu_aux);
    dual_a64_inited = 1;
}

WasmDualA64 *wasm_dual_a64_new(void) {
    WasmDualA64 *a = aligned_alloc(64, (sizeof(*a) + 63u) & ~(size_t)63u);
    if (a) memset(a, 0, sizeof(*a));
    return a;
}

void wasm_dual_a64_free(WasmDualA64 *a) { free(a); }

const struct GuestAbi *wasm_dual_a64_abi(void) { return &guest_abi_aarch64; }
const GuestCpuModel *wasm_dual_a64_cpu_model(void) { return &dual_a64_cpu; }
const IrGuest *wasm_dual_a64_ir_guest(void) { return &aarch64_ir_guest; }
void *wasm_dual_a64_cpu_state(WasmDualA64 *a) { return &a->s; }
struct GuestContext *wasm_dual_a64_regs(WasmDualA64 *a) { return &a->regs; }
uint64_t wasm_dual_a64_pc(const WasmDualA64 *a) { return a->s.pc; }
void wasm_dual_a64_clear_tls(WasmDualA64 *a) { a->s.tpidr_el0 = 0; }

int wasm_dual_a64_install_program(WasmDualA64 *a, NommuSpace *space, struct Instance *instance,
                                  KernelProgram *program, size_t stack_bytes) {
    return nommu_aarch64_install_program(space, instance, program, stack_bytes, &dual_a64_cpu_aux, &dual_a64_env,
                                         &a->s);
}

void wasm_dual_a64_save_regs(WasmDualA64 *a) { nommu_aarch64_save_regs(&a->s, a->vbuf, &a->regs); }
void wasm_dual_a64_load_regs(WasmDualA64 *a) { nommu_aarch64_load_regs(&a->s, &a->regs); }
void wasm_dual_a64_call_from_regs(WasmDualA64 *a, GuestSyscall *call) {
    nommu_aarch64_call_from_regs(&a->s, &a->regs, call);
}

void wasm_dual_a64_fork_state(WasmDualA64 *dst, const WasmDualA64 *src, uint64_t stack, int set_tls, uint64_t tls) {
    dst->s = src->s;
    dst->s.x[0] = 0;
    if (stack) dst->s.sp = stack;
    if (set_tls) dst->s.tpidr_el0 = tls;
}

int wasm_dual_a64_lift(void *ctx, size_t (*fetch)(void *, uint64_t, unsigned char *, size_t), IrBlock *b, uint64_t pc) {
    AArch64LiftSource source = {ctx, fetch};
    AArch64LiftOptions options = {.superblock = 1};
    return aarch64_lift_block(b, pc, &source, &options);
}

int wasm_dual_a64_exit(WasmDualA64 *a, const IrExit *exit, int fault_out[2], uint64_t *fault_addr_out) {
    if (exit->kind == IR_EXIT_JUMP) return WASM_DUAL_A64_MISS;
    int kind = aarch64_cpu_exit(&a->s, exit);
    if (kind == AARCH64_EXIT_SYSCALL) return WASM_DUAL_A64_SYSCALL;
    if (kind == AARCH64_EXIT_TRAP) {
        if (fault_out) {
            fault_out[0] = (int)a->s.exit_info[0];
            fault_out[1] = (int32_t)a->s.exit_info[1];
        }
        if (fault_addr_out) *fault_addr_out = a->s.exit_info[2];
        return WASM_DUAL_A64_TRAP;
    }
    return WASM_DUAL_A64_MISS;
}

uint64_t wasm_dual_a64_fast_syscall(WasmDualA64 *a, struct KernelTask *task, struct GuestFdTable *files,
                                    uint64_t next_pc, const int *lazy_pending, _Atomic int *kicked) {
    uint64_t nr = a->s.x[8];
    int rootfs_fd = 0;
#ifndef __wasm_atomics__
    if (nr == 63 || nr == 64 || nr == 67 || nr == 68) {
        const GuestFdResource *res = guest_fd_get(files, (int)(int32_t)a->s.x[0]);
        rootfs_fd = (res && res->kind == GUEST_FILE_ROOTFS);
    }
#else
    (void)files;
#endif
    if (!wasm_aot_fast_syscall_ok_aarch64(nr, a->s.x[1], a->s.x[3], rootfs_fd)) return 0;
    GuestSyscall call = {
        .number = nr,
        .args = {a->s.x[0], a->s.x[1], a->s.x[2], a->s.x[3], a->s.x[4], a->s.x[5]},
    };
    GuestSyscallResult result = linux_aarch64_syscall(task, &call);
    if ((lazy_pending && *lazy_pending) || result.exited || result.value == KERNEL_PARK) {
        if (!result.exited && result.value != KERNEL_PARK) kernel_lock_release(task);
        return 0;
    }
    if (kernel_syscall_exit(task, nr, result.value)) atomic_store(kicked, 1);
    kernel_lock_release(task);
    a->s.x[0] = (uint64_t)result.value;
    a->s.pc = next_pc;
    return 1;
}
