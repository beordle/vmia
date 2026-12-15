#include "worker/cross_x86_64_elf.h"

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"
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

static uint64_t host_tsc(void *ctx) {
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

static int guest_lift_x64(void *ctx, IrBlock *b, uint64_t pc) {
    X86LiftSource src = {.ctx = ctx, .fetch = guest_read_code};
    X86LiftOptions opt = {.max_insns = 64, .no_optimize = 0, .superblock = 1, .inline_float = 1};
    return x86_lift_block(b, pc, &src, &opt);
}

static int is_mm_syscall(uint64_t nr) {
    // Linux x86-64: mmap(9), mprotect(10), munmap(11), brk(12), mremap(25), madvise(28), shmat(30), shmdt(67).
    return nr == 9 || nr == 10 || nr == 11 || nr == 12 || nr == 25 || nr == 28 || nr == 30 || nr == 67;
}

enum {
    X86_ARCH_SET_GS = 0x1001,
    X86_ARCH_SET_FS = 0x1002,
    X86_ARCH_GET_FS = 0x1003,
    X86_ARCH_GET_GS = 0x1004,
};

int cross_x86_64_elf_run_task(KernelTask *task, GuestMemory *memory, uint64_t entry, uint64_t sp,
                              const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                              void *jit_arena, size_t jit_arena_cap,
                              char *err_buf, size_t err_cap) {
    if (!task || !task->process || !memory || !emit_fn || !jit_arena || jit_arena_cap < 4096u) {
        set_err(err_buf, err_cap, "cross-x86_64: invalid runner arguments");
        return 125;
    }

    GuestCpuModel cpu;
    int baseline = (int)guest_cpu_default_baseline(GUEST_X86_64);
    const char *cpu_err = guest_cpu_model_init(&cpu, GUEST_X86_64, baseline, NULL, NULL);
    if (cpu_err) {
        set_err(err_buf, err_cap, cpu_err);
        return 125;
    }

    X86CpuEnv env = {
        .cpu = &cpu,
        .host_cpuid = NULL,
        .tsc = host_tsc,
        .ctx = NULL,
    };
    X86CpuState st;
    x86_cpu_state_init(&st, &env);
    st.rip = entry;
    st.gpr[X86_RSP] = sp;

    IrJit jit;
    if (ir_jit_init(&jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 12) != 0) {
        set_err(err_buf, err_cap, "cross-x86_64: cannot initialize IR JIT");
        return 125;
    }
    ir_jit_enable_fast(&jit, memory, guest_page_host);

    _Atomic uint64_t map_gen = 1;
    IrMemory ir_mem = {
        .ctx = memory,
        .delta = 0,
        .limit = 0,
        .read = guest_ir_read,
        .write = guest_ir_write,
        .paged = NULL,
    };
    IrCacheHost host = {
        .ctx = memory,
        .guest = &x86_ir_guest,
        .read_code = guest_read_code,
        .same_code = NULL,
        .lift = guest_lift_x64,
        .generation = &map_gen,
        .writable = guest_code_writable,
        .owner = 1,
    };

    GuestMachine saved_machine = task->process->machine;
    KernelTask *saved_current = kernel_current;
    task->process->machine = GUEST_X86_64;
    kernel_current = task;

    int exit_code = 125;
    for (;;) {
        IrExit ex;
        uint64_t ran = 0;
        if (ir_jit_run(&jit, &host, &st, &ir_mem, 4096, &ran, &ex) != 0) {
            set_err(err_buf, err_cap, "cross-x86_64: IR JIT execution failed");
            exit_code = 125;
            break;
        }
        if (ex.kind == IR_EXIT_JUMP) continue;

        if (ex.kind == IR_EXIT_SYSCALL) {
            uint64_t nr = st.gpr[X86_RAX];
            uint64_t a0 = st.gpr[X86_RDI];
            uint64_t a1 = st.gpr[X86_RSI];
            uint64_t a2 = st.gpr[X86_RDX];
            uint64_t a3 = st.gpr[10];
            uint64_t a4 = st.gpr[8];
            uint64_t a5 = st.gpr[9];

            // Handle arch_prctl(158) directly against X86CpuState TLS base registers.
            if (nr == 158) {
                if (a0 == X86_ARCH_SET_FS) {
                    st.fs_base = a1;
                    st.gpr[X86_RAX] = 0;
                } else if (a0 == X86_ARCH_GET_FS) {
                    st.gpr[X86_RAX] = guest_copy_out(memory, a1, &st.fs_base, 8) == 0 ? 0 : (uint64_t)(int64_t)(-LINUX_EFAULT);
                } else if (a0 == X86_ARCH_SET_GS) {
                    st.gs_base = a1;
                    st.gpr[X86_RAX] = 0;
                } else if (a0 == X86_ARCH_GET_GS) {
                    st.gpr[X86_RAX] = guest_copy_out(memory, a1, &st.gs_base, 8) == 0 ? 0 : (uint64_t)(int64_t)(-LINUX_EFAULT);
                } else {
                    st.gpr[X86_RAX] = (uint64_t)(int64_t)(-LINUX_EINVAL);
                }
                continue;
            }

            // Single-process B4 runner does not yet support OS-level clone/fork/vfork/execve/ptrace.
            if (nr == 56 || nr == 57 || nr == 58 || nr == 59 || nr == 101 || nr == 322 || nr == 435) {
                st.gpr[X86_RAX] = (uint64_t)(int64_t)(-LINUX_ENOSYS);
                continue;
            }

            task->regs = NULL;
            GuestSyscall call = {
                .number = nr,
                .args = {a0, a1, a2, a3, a4, a5},
                .regs = NULL,
            };
            GuestSyscallResult result = linux_x86_64_syscall(task, &call);
            task->regs = NULL;

            if (result.exited) {
                kernel_lock_release(task);
                exit_code = (nr == 60 || nr == 231) ? (int)(a0 & 0xffu) : (int)(result.value & 0xffu);
                break;
            }
            (void)kernel_syscall_exit(task, nr, result.value);
            kernel_lock_release(task);

            st.gpr[X86_RAX] = (uint64_t)result.value;
            if (is_mm_syscall(nr)) {
                atomic_fetch_add_explicit(&map_gen, 1, memory_order_release);
            }
            continue;
        }

        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "cross-x86_64: guest stopped (kind=%u trap=%u fault=%u rip=0x%llx addr=0x%llx)",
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
