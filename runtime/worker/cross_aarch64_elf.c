#include "worker/cross_aarch64_elf.h"

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "core/event/kernel_lock.h"
#include "core/linux_errno.h"
#include "core/task/sys_signal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap) snprintf(buf, cap, "%s", msg);
}

static uint64_t host_cntvct(void *ctx) {
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int guest_ir_read(void *ctx, uint64_t addr, void *out, size_t size) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    return guest_copy_in(mem, addr, out, size) == 0 ? 0 : IR_FAULT_MAPERR;
}

static int guest_ir_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    return guest_copy_out(mem, addr, in, size) == 0 ? 0 : IR_FAULT_ACCERR;
}

static void *guest_page_host(void *ctx, uint64_t page_addr, int write, int *cow_split) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    unsigned req = write ? (GUEST_READ | GUEST_WRITE) : GUEST_READ;
    if (write && mem->paged && cow_split) *cow_split = 1;
    if (guest_memory_ready(mem, page_addr, 4096u) != 0) return NULL;
    if (guest_memory_piece_prefix(mem, (GuestAddress){page_addr}, 4096u, req) < 4096u) return NULL;
    return guest_memory_data(mem, page_addr);
}

static size_t guest_read_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    size_t avail = guest_memory_prefix(mem, (GuestAddress){pc}, max, GUEST_READ | GUEST_EXEC);
    if (avail == 0) return 0;
    guest_memory_read(mem, pc, out, avail);
    return avail;
}

static int guest_code_writable(void *ctx, uint64_t pc, size_t len) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    if (len > UINT64_MAX - pc) return 1;
    size_t page = mem->page_size ? mem->page_size : 4096u;
    size_t off = 0;
    while (off < len) {
        uint64_t cur = pc + off;
        size_t step = page - (size_t)(cur & (page - 1u));
        if (step > len - off) step = len - off;
        if (guest_memory_prefix(mem, (GuestAddress){cur}, step, GUEST_WRITE) > 0) return 1;
        off += step;
    }
    return 0;
}

static int guest_lift_a64(void *ctx, IrBlock *b, uint64_t pc) {
    AArch64LiftSource src = {.ctx = ctx, .fetch = guest_read_code};
    AArch64LiftOptions opt = {.max_insns = 64, .no_optimize = 0, .superblock = 1};
    return aarch64_lift_block(b, pc, &src, &opt);
}

static int is_mm_syscall(uint64_t nr) {
    // AArch64 asm-generic: shmat(196), shmdt(197), brk(214), munmap(215), mremap(216),
    // mmap(222), mprotect(226), madvise(233).
    return nr == 196 || nr == 197 || nr == 214 || nr == 215 || nr == 216 || nr == 222 || nr == 226 || nr == 233;
}

int cross_aarch64_elf_run_task(KernelTask *task, GuestMemory *memory, uint64_t entry, uint64_t sp,
                               const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                               void *jit_arena, size_t jit_arena_cap,
                               char *err_buf, size_t err_cap) {
    if (!task || !task->process || !memory || !emit_fn || !jit_arena || jit_arena_cap < 4096u) {
        set_err(err_buf, err_cap, "cross-aarch64: invalid runner arguments");
        return 125;
    }

    GuestCpuModel cpu;
    int baseline = (int)guest_cpu_default_baseline(GUEST_AARCH64);
    const char *cpu_err = guest_cpu_model_init(&cpu, GUEST_AARCH64, baseline, NULL, NULL);
    if (cpu_err) {
        set_err(err_buf, err_cap, cpu_err);
        return 125;
    }

    AArch64CpuEnv env = {
        .cpu = &cpu,
        .cntvct = host_cntvct,
        .cntfrq = UINT64_C(1000000000),
        .ctx = NULL,
    };
    AArch64CpuState st;
    aarch64_cpu_state_init(&st, &env);
    st.pc = entry;
    st.sp = sp;

    IrJit jit;
    if (ir_jit_init(&jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 12) != 0) {
        set_err(err_buf, err_cap, "cross-aarch64: cannot initialize IR JIT");
        return 125;
    }
    ir_jit_enable_fast(&jit, memory, guest_page_host);

    _Atomic uint64_t map_gen = 1;
    IrMemory ir_mem = {
        .ctx = memory,
        .delta = 0,
        .limit = 0, // always validate through GuestMemory callbacks (safe across mmap/mprotect/guard pages)
        .read = guest_ir_read,
        .write = guest_ir_write,
        .paged = NULL,
    };
    IrCacheHost host = {
        .ctx = memory,
        .guest = &aarch64_ir_guest,
        .read_code = guest_read_code,
        .same_code = NULL,
        .lift = guest_lift_a64,
        .generation = &map_gen,
        .writable = guest_code_writable,
        .owner = 1,
    };

    GuestMachine saved_machine = task->process->machine;
    KernelTask *saved_current = kernel_current;
    task->process->machine = GUEST_AARCH64;
    kernel_current = task;

    int exit_code = 125;
    for (;;) {
        IrExit ex;
        uint64_t ran = 0;
        if (ir_jit_run(&jit, &host, &st, &ir_mem, 4096, &ran, &ex) != 0) {
            set_err(err_buf, err_cap, "cross-aarch64: IR JIT execution failed");
            exit_code = 125;
            break;
        }
        if (ex.kind == IR_EXIT_JUMP) continue;

        if (ex.kind == IR_EXIT_SYSCALL) {
            uint64_t nr = st.x[8];
            // Single-process B2 runner does not yet support OS-level clone/clone3/execve/ptrace.
            if (nr == 220 || nr == 435 || nr == 221 || nr == 281 || nr == 117) {
                st.x[0] = (uint64_t)(int64_t)(-LINUX_ENOSYS);
                continue;
            }

            task->regs = NULL;
            GuestSyscall call = {
                .number = nr,
                .args = {st.x[0], st.x[1], st.x[2], st.x[3], st.x[4], st.x[5]},
                .regs = NULL,
            };
            GuestSyscallResult result = linux_aarch64_syscall(task, &call);
            task->regs = NULL;

            if (result.exited) {
                kernel_lock_release(task);
                exit_code = (nr == 93 || nr == 94) ? (int)(st.x[0] & 0xffu) : (int)(result.value & 0xffu);
                break;
            }
            (void)kernel_syscall_exit(task, nr, result.value);
            kernel_lock_release(task);

            st.x[0] = (uint64_t)result.value;
            if (is_mm_syscall(nr)) {
                atomic_fetch_add_explicit(&map_gen, 1, memory_order_release);
            }
            continue;
        }

        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "cross-aarch64: guest stopped (kind=%u trap=%u fault=%u pc=0x%llx addr=0x%llx)",
                     ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc, (unsigned long long)ex.info);
        }
        exit_code = 125;
        break;
    }

    kernel_current = saved_current;
    task->process->machine = saved_machine;
    ir_jit_destroy(&jit);
    return exit_code;
}
