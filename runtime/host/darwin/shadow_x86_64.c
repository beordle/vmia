// The x86-64 shadow engine's host on macOS (shadow_x86_64.h): its code banks, which Rosetta runs,
// its thread slots and stacks, and the faults of translated code.

#include "shadow_x86_64.h"
#include "darwin_guest.h"
#include "guest_services.h"
#include "memory_x86_64.h"

#include <cpuid.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "abi/guest_abi.h"
#include "arch/x86_64/shadow_abi.h"
#include "host/posix/errno_map.h"
#include "core/util/debug_options.h"
#include "core/event/kernel_lock.h"
#include "core/host_sync.h"
#include "core/host.h"
#include "core/snapshot/lazy.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "engine/shadow/x86_64_internal.h"

#ifdef VMIA_X86_COMPAT_UNICORN
void darwin_x86_run_compat(X86ThreadState *state);
#endif

typedef struct {
    unsigned char *execution;
    unsigned char *writable;
    size_t size;
} CodeBank;

static CodeBank banks[X86_MAX_BANKS];
static pthread_key_t state_key;
static X86ShadowSpace *shadow; // the engine of the process's memory (darwin_x86_shadow_init)
static _Thread_local uint64_t private_retry_address, private_retry_pc;
static const DarwinX86ShadowHost *worker; // darwin_x86_shadow_init
static sigjmp_buf xsave_probe_return;
static GuestHostCpu darwin_cpu;

static void xsave_probe_fault(int signal) {
    (void)signal;
    siglongjmp(xsave_probe_return, 1);
}

static uint32_t probe_xsave(void) {
    struct sigaction action = {.sa_handler = xsave_probe_fault}, previous;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGILL, &action, &previous)) return 0;
    volatile uint32_t enabled = 0;
    if (!sigsetjmp(xsave_probe_return, 1)) {
        uint32_t low, high;
        _Alignas(64) unsigned char area[X86_XSAVE_BYTES] = {0};
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        uint32_t mask = low & 7u; // x87, SSE, AVX
        if ((mask & 3u) == 3u) {
            __asm__ volatile("xsave64 %0" : "+m"(area) : "a"(mask), "d"(0) : "memory");
            __asm__ volatile("xrstor64 %0" :: "m"(area), "a"(mask), "d"(0) : "memory");
            enabled = mask;
        }
    }
    sigaction(SIGILL, &previous, NULL);
    return enabled;
}

static int check_rosetta_xstate(void) {
    guest_host_cpu_probe(&darwin_cpu);
    if (darwin_cpu.xstate.features) return 0;
    int translated = 0;
    size_t size = sizeof(translated);
    if (sysctlbyname("sysctl.proc_translated", &translated, &size, NULL, 0) || translated != 1) return 0;

    // Darwin Rosetta can implement XGETBV and XSAVE while hiding OSXSAVE in leaf 1.
    // This describes the engine's save area, independently of the advertised guest CPU.
    unsigned a, b, c, d;
    unsigned mask = probe_xsave();
    if (!mask) return 0;
    GuestX86Xstate *area = &darwin_cpu.xstate;
    area->features = mask;
    area->size = GUEST_X86_XSTATE_LEGACY + GUEST_X86_XSTATE_HEADER;
    if (mask & 4u) {
        __cpuid_count(0xd, 2, a, b, c, d);
        if (!a || b < area->size || b > X86_XSAVE_BYTES || a > X86_XSAVE_BYTES - b) return 0;
        area->offset[2] = b;
        area->bytes[2] = a;
        area->size = b + a;
    }
    guest_host_cpu_adopt(&darwin_cpu);
    return 1;
}

static CodeBank *bank_for(void *address) {
    for (size_t i = 0; i < X86_MAX_BANKS; ++i) {
        CodeBank *bank = &banks[i];
        if (bank->execution && (uintptr_t)address - (uintptr_t)bank->execution < bank->size)
            return bank;
    }
    abort();
}

static void *allocate_code(uintptr_t address, size_t size) {
    CodeBank *bank = banks;
    while (bank < banks + X86_MAX_BANKS && bank->execution) ++bank;
    if (bank == banks + X86_MAX_BANKS) return NULL;

    // Reserve without overwriting an existing mapping, then install the alias over our reservation.
    mach_port_t task = mach_task_self();
    mach_vm_address_t execution = address;
    if (mach_vm_allocate(task, &execution, size, address ? VM_FLAGS_FIXED : VM_FLAGS_ANYWHERE))
        return NULL;
    void *writable = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (writable == MAP_FAILED) {
        mach_vm_deallocate(task, execution, size);
        return NULL;
    }
    vm_prot_t current, maximum;
    if (mach_vm_remap(task, &execution, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, task,
                      (uintptr_t)writable, FALSE, &current, &maximum, VM_INHERIT_NONE) ||
        mprotect((void *)(uintptr_t)execution, size, PROT_NONE)) {
        mach_vm_deallocate(task, execution, size);
        munmap(writable, size);
        return NULL;
    }
    *bank = (CodeBank){(unsigned char *)(uintptr_t)execution, writable, size};
    return bank->execution;
}

static int commit_code(void *address, size_t size, int cells) {
    return mprotect(address, size, PROT_READ | (cells ? PROT_WRITE : PROT_EXEC));
}

static unsigned char *writable_code(void *address, size_t size) {
    (void)size;
    CodeBank *bank = bank_for(address);
    return bank->writable + ((unsigned char *)address - bank->execution);
}

static void release_code(void *address, size_t size) {
    CodeBank *bank = bank_for(address);
    munmap(bank->writable, size);
    munmap(address, size);
    *bank = (CodeBank){0};
}

static void refresh_code(void *address, size_t size) {
    // Rosetta keeps its translation of an executable view across writes through an alias.
    if (mprotect(address, size, PROT_READ) || mprotect(address, size, PROT_READ | PROT_EXEC))
        abort();
}

static void *allocate_tables(size_t size) {
    void *tables = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return tables == MAP_FAILED ? NULL : tables;
}

static void clear_tables(void *address, size_t size) {
    if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
        abort();
}

static int protect_page(void *context, uint64_t page, int writable) {
    (void)context;
    return darwin_x86_watch_protect(page, guest_abi_x86_64.page_size, writable);
}

static _Noreturn void fault(void *context, uint64_t rip, X86ShadowFault kind) {
    (void)context;
    int signal = kind == X86_SHADOW_FAULT_ILLEGAL ? SIGILL : SIGSEGV;
    fprintf(stderr, "vmia: x86_64 guest fault (%s) at 0x%llx\n",
            kind == X86_SHADOW_FAULT_INTERNAL ? "translation failed" : kind == X86_SHADOW_FAULT_ILLEGAL
                ? "illegal instruction" : "invalid execution address", (unsigned long long)rip);
    _exit(kind == X86_SHADOW_FAULT_INTERNAL ? 126 : 128 + signal);
}

static _Noreturn void unsupported_compat_mode(uint64_t rip) {
    fprintf(stderr, "vmia: 32-bit x86 compatibility mode is unavailable (guest RIP %#llx)\n",
            (unsigned long long)rip);
    _exit(126);
}

// The general registers of a thread a host signal interrupted, as the engine names them, and back.
static void host_registers(GuestContext *regs, const _STRUCT_X86_THREAD_STATE64 *ts) {
    *regs = (GuestContext){.r8 = ts->__r8, .r9 = ts->__r9, .r10 = ts->__r10, .r11 = ts->__r11,
        .r12 = ts->__r12, .r13 = ts->__r13, .r14 = ts->__r14, .r15 = ts->__r15,
        .rdi = ts->__rdi, .rsi = ts->__rsi, .rbp = ts->__rbp, .rbx = ts->__rbx, .rdx = ts->__rdx,
        .rax = ts->__rax, .rcx = ts->__rcx, .rsp = ts->__rsp, .rip = ts->__rip, .rflags = ts->__rflags};
}

static void set_host_registers(_STRUCT_X86_THREAD_STATE64 *ts, const GuestContext *regs) {
    ts->__r8 = regs->r8; ts->__r9 = regs->r9; ts->__r10 = regs->r10; ts->__r11 = regs->r11;
    ts->__r12 = regs->r12; ts->__r13 = regs->r13; ts->__r14 = regs->r14; ts->__r15 = regs->r15;
    ts->__rdi = regs->rdi; ts->__rsi = regs->rsi; ts->__rbp = regs->rbp; ts->__rbx = regs->rbx;
    ts->__rdx = regs->rdx; ts->__rax = regs->rax; ts->__rcx = regs->rcx; ts->__rsp = regs->rsp;
    ts->__rip = regs->rip; ts->__rflags = regs->rflags;
}

void darwin_x86_shadow_interrupted(void *context) {
    X86ThreadState *current = pthread_getspecific(state_key);
    if (!current) return;
    x86_shadow_request_safe_point(current);
    _STRUCT_X86_THREAD_STATE64 *ts = &((ucontext_t *)context)->uc_mcontext->__ss;
    GuestContext regs;
    host_registers(&regs, ts);
    if (x86_shadow_steer(current, &regs)) set_host_registers(ts, &regs);
}

static void on_fault(int signal_number, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    _STRUCT_X86_THREAD_STATE64 *ts = &uc->uc_mcontext->__ss;
    X86ThreadState *current = pthread_getspecific(state_key);
    if (!current) goto fatal;
    if ((signal_number == SIGSEGV || signal_number == SIGBUS) && current->engine &&
        current->engine->host.memory && snapshot_lazy_active(current->engine->host.memory->lazy)) {
        if (snapshot_lazy_fault(current->engine->host.memory->lazy, (uintptr_t)info->si_addr) == 1)
            return;
    }
    if (signal_number == SIGTRAP && (info->si_code == TRAP_TRACE || (ts->__rflags & 0x100))) {
        // A step toward a safe point (darwin_x86_shadow_interrupted). On Rosetta 2, a TF
        // single-step trap can arrive with si_code != TRAP_TRACE while RFLAGS.TF is set.
        // The guest itself cannot single-step here: a trap flag it set is dropped, as on Linux.
        GuestContext regs;
        host_registers(&regs, ts);
        if (!x86_shadow_steer(current, &regs)) regs.rflags &= ~(uint64_t)0x100; // RFLAGS.TF
        set_host_registers(ts, &regs);
        return;
    }
    int write_bus = signal_number == SIGBUS && uc->uc_mcontext->__es.__trapno == 14 &&
                    (uc->uc_mcontext->__es.__err & 2);
    if ((signal_number == SIGSEGV && info->si_code == SEGV_ACCERR) || write_bus) {
        uint64_t address = (uintptr_t)info->si_addr;
        int watched = x86_shadow_write_fault(current->engine, NULL, address, NULL, NULL);
        worker->lock_memory(NULL);
        DarwinPrivateFault fault = darwin_x86_private_write_fault(kernel_current, address);
        worker->unlock_memory(NULL);
        if (fault == DARWIN_PRIVATE_COPIED) {
            private_retry_pc = 0;
            return;
        }
        // A stale write fault may arrive after another thread copied the page. Retry once;
        // a real backing-file fault, such as touching past EOF, still reaches the guest.
        if (fault == DARWIN_PRIVATE_ALREADY_WRITABLE &&
            (address != private_retry_address || ts->__rip != private_retry_pc)) {
            private_retry_address = address;
            private_retry_pc = ts->__rip;
            return;
        }
        if (watched) return;
    }
    private_retry_pc = 0;
    GuestContext regs;
    host_registers(&regs, ts);
    X86ShadowSignal event = {.signal = darwin_darwin_to_linux_sig(signal_number), .code = info->si_code,
        .address = (uintptr_t)info->si_addr, .after = signal_number == SIGTRAP};
    // The x86 exception record, where Rosetta gives one that fits the signal (it may omit it).
    unsigned trap = uc->uc_mcontext->__es.__trapno;
    int fits = event.signal == 11 || event.signal == 7 ? trap == 14 && event.code != 0x80
             : event.signal == 5 ? trap == 1 || trap == 3
             : event.signal == 8 ? trap == 0 || trap == 16 || trap == 19 : 0;
    if (fits) {
        event.has_trap = 1;
        event.trapno = trap;
        event.error = uc->uc_mcontext->__es.__err;
    }
    if (x86_shadow_catch_fault(current, &regs, &event)) {
        set_host_registers(ts, &regs);
        return;
    }
fatal:;
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal_number, &action, NULL);
    raise(signal_number);
}

const char *darwin_x86_shadow_init(GuestMemory *memory, const X86InsnPolicy *policy, const DarwinX86ShadowHost *host_of,
                                   X86ShadowSpace **engine) {
    worker = host_of;
    int plain_xsave = check_rosetta_xstate();
    static X86ThreadState probe;
    if (pthread_key_create(&state_key, NULL) || state_key > INT32_MAX / sizeof(void *) ||
        pthread_setspecific(state_key, &probe))
        return "cannot allocate a Darwin thread state slot";

    // Verify that the pthread slot is also visible to generated x86 instructions before entering.
    X86ThreadState *slot;
    __asm__ volatile("movq %%gs:(,%1,8),%0" : "=r"(slot) : "r"(state_key));
    pthread_setspecific(state_key, NULL);
    if (slot != &probe) return "Darwin pthread slot is unavailable through x86 GS";
    x86_darwin_state_offset = (uint32_t)(state_key * sizeof(void *));
    X86ShadowHost host = {
        .memory = memory,
        .allocate_code = allocate_code,
        .commit_code = commit_code,
        .writable_code = writable_code,
        .release_code = release_code,
        .refresh_code = refresh_code,
        .allocate_tables = allocate_tables,
        .clear_tables = clear_tables,
        .protect_page = protect_page,
        .fault = fault,
        .unsupported_compat_mode = unsupported_compat_mode,
#ifdef VMIA_X86_COMPAT_UNICORN
        .run_compat = darwin_x86_run_compat,
#endif
        .safe_point = host_of->safe_point,
        .lock_memory = host_of->lock_memory,
        .unlock_memory = host_of->unlock_memory,
        .try_lock_memory = host_of->try_lock_memory,
        .plain_xsave = plain_xsave,
        .policy = *policy,
        .insn = {.random = host_random_bytes},
        .trace = debug_option("shadow-trace") != NULL,
    };
    if (!(shadow = x86_shadow_init(&host))) return "cannot start the x86_64 shadow engine";
    *engine = shadow;
    const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
        if (sigaction(signals[i], &action, NULL)) return "cannot install the x86-64 fault handler";
    return NULL;
}

enum { DISPATCH_BYTES = 1 << 20, SIGNAL_BYTES = 64 << 10 };

void darwin_x86_shadow_release_stacks(DarwinX86ThreadStacks *stacks) {
    if (stacks->signals) {
        stack_t disabled = {.ss_flags = SS_DISABLE};
        sigaltstack(&disabled, NULL);
        munmap(stacks->signals, SIGNAL_BYTES);
    }
    if (stacks->dispatch) munmap(stacks->dispatch, DISPATCH_BYTES);
}

int darwin_x86_shadow_thread_stacks(X86ThreadState *current, DarwinX86ThreadStacks *stacks) {
    *stacks = (DarwinX86ThreadStacks){.dispatch = allocate_tables(DISPATCH_BYTES),
                                      .signals = allocate_tables(SIGNAL_BYTES)};
    stack_t altstack = {.ss_sp = stacks->signals, .ss_size = SIGNAL_BYTES};
    if (!stacks->dispatch || !stacks->signals ||
        mprotect(stacks->dispatch, guest_abi_x86_64.page_size, PROT_NONE) ||
        sigaltstack(&altstack, NULL) || pthread_setspecific(state_key, current)) {
        darwin_x86_shadow_release_stacks(stacks);
        return -LINUX_ENOMEM;
    }
    current->dispatch_sp = (unsigned char *)stacks->dispatch + DISPATCH_BYTES;
    return 0;
}

_Noreturn void darwin_x86_shadow_run_thread(X86ThreadState *current) {
    x86_64_shadow_enter_asm(current, x86_shadow_continue(current));
}

void darwin_x86_shadow_start(X86ThreadState *state, uint64_t rip, uint64_t rsp) {
    x86_shadow_thread_init(shadow, state, NULL, rip, rsp);
}

X86ThreadState *darwin_x86_shadow_current(void) { return pthread_getspecific(state_key); }
