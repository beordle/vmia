#include "ptrace.h"
#include "shadow_x86_64.h"
#include "guest_services.h"
#include "memory_x86_64.h"
#include "signal_mailbox.h"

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
#include "core/errno_map.h"
#include "core/event/kernel_lock.h"
#include "core/host.h"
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
static X86ThreadState state;
static _Thread_local uint16_t fault_trap;
static _Thread_local uint32_t fault_error;
static _Thread_local uint64_t private_retry_address, private_retry_pc;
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

static int protect_page(uint64_t page, int writable) {
    return darwin_x86_watch_protect(page, guest_abi_x86_64.page_size, writable);
}

static _Noreturn void fault(uint64_t rip, X86ShadowFault kind) {
    int signal = kind == X86_SHADOW_FAULT_ILLEGAL ? SIGILL : SIGSEGV;
    fprintf(stderr, "elfrun: x86_64 guest fault (%s) at 0x%llx\n",
            kind == X86_SHADOW_FAULT_INTERNAL ? "translation failed" : kind == X86_SHADOW_FAULT_ILLEGAL
                ? "illegal instruction" : "invalid execution address", (unsigned long long)rip);
    _exit(kind == X86_SHADOW_FAULT_INTERNAL ? 126 : 128 + signal);
}

static _Noreturn void unsupported_compat_mode(uint64_t rip) {
    fprintf(stderr, "elfrun: 32-bit x86 compatibility mode is unavailable (guest RIP %#llx)\n",
            (unsigned long long)rip);
    _exit(126);
}

static int random_bytes(void *buffer, size_t size) {
    arc4random_buf(buffer, size);
    return 0;
}

_Noreturn void darwin_x86_default_signal(int signal_number) {
    int native = darwin_linux_to_darwin_sig(signal_number);
    if (native) {
        signal(native, SIG_DFL);
        raise(native);
    }
    _exit(128 + signal_number);
}

enum { UL_COMPARE_AND_WAIT = 1, ULF_WAKE_ALL = 0x100 };

extern int __ulock_wait2(uint32_t operation, void *address, uint64_t value, uint64_t timeout_ns, uint64_t value2);
extern int __ulock_wake(uint32_t operation, void *address, uint64_t value);

static int wait_signal(KernelProcess *waiting, uint32_t seen, int64_t *timeout_ns) {
    if (timeout_ns && *timeout_ns <= 0) return -LINUX_ETIMEDOUT;
    int64_t start = timeout_ns ? kernel_clock_monotonic_ns() : 0;
    kernel_block_begin_current();
    int result = __ulock_wait2(UL_COMPARE_AND_WAIT, &waiting->signal_events, seen,
                               timeout_ns ? (uint64_t)*timeout_ns : 0, 0);
    int error = errno;
    kernel_block_end_current();
    if (timeout_ns) *timeout_ns -= kernel_clock_monotonic_ns() - start;
    return result < 0 && error == ETIMEDOUT ? -LINUX_ETIMEDOUT : 0;
}

static void signal_posted(KernelProcess *posted) {
    __ulock_wake(UL_COMPARE_AND_WAIT | ULF_WAKE_ALL, &posted->signal_events, 0);
    darwin_signal_mailbox_wake_waiters();
}

// The signal handler covers the instructions between the last interrupt check
// and the syscall. After entry, Darwin interrupts the syscall itself.
static _Thread_local volatile sig_atomic_t host_interrupted;
_Static_assert(sizeof(host_interrupted) == 4 && EINTR == 4, "Darwin x86-64 syscall guard ABI");
extern long darwin_x86_host_call(const volatile sig_atomic_t *interrupted, long number, const uint64_t args[6]);
extern const char darwin_x86_host_call_check[], darwin_x86_host_call_done[], darwin_x86_host_call_cancel[];

__asm__(".text\n"
        ".private_extern _darwin_x86_host_call, _darwin_x86_host_call_check, "
        "_darwin_x86_host_call_done, _darwin_x86_host_call_cancel\n"
        "_darwin_x86_host_call:\n"
        "    mov %esi, %eax\n"
        "    or $0x02000000, %eax\n" // Darwin's Unix syscall class
        "    mov %rdi, %rcx\n"
        "    mov %rdx, %r11\n"
        "    mov (%r11), %rdi\n"
        "    mov 8(%r11), %rsi\n"
        "    mov 16(%r11), %rdx\n"
        "    mov 24(%r11), %r10\n"
        "    mov 32(%r11), %r8\n"
        "    mov 40(%r11), %r9\n"
        "_darwin_x86_host_call_check:\n"
        "    cmpl $0, (%rcx)\n"
        "    jne _darwin_x86_host_call_cancel\n"
        "    syscall\n"
        "_darwin_x86_host_call_done:\n"
        "    jnc 1f\n"
        "    neg %rax\n"
        "1:  ret\n"
        "_darwin_x86_host_call_cancel:\n"
        "    mov $-4, %rax\n"
        "    ret\n");

static long host_call(KernelTask *task, long number, const uint64_t args[6]) {
    for (;;) {
        if (task->regs && atomic_load_explicit(&task->debug_stop_requested, memory_order_acquire))
            darwin_x86_debug_stop(task);
        host_interrupted = 0;
        if (kernel_signal_deliverable(task)) return -EINTR;
        if (task->regs && atomic_load_explicit(&task->debug_stop_requested, memory_order_acquire)) continue;
        long result = darwin_x86_host_call(&host_interrupted, number, args);
        if (result != -EINTR || !task->regs || !atomic_load_explicit(&task->debug_stop_requested, memory_order_acquire))
            return result;
    }
}

static void default_signal(int signal_number) {
    if (signal_number < 19 || signal_number > 22) darwin_x86_default_signal(signal_number);
    if (darwin_ptrace_active() && darwin_x86_ptrace_initial_signal(signal_number)) return;
    // The parent sees the native stop via wait4. SIGCONT resumes this worker
    // before its relay can deliver the guest's queued continue signal.
    kernel_block_begin_current();
    raise(darwin_linux_to_darwin_sig(signal_number));
    kernel_block_end_current();
}

static const HostProc process_signals = {
    .default_action = default_signal, .send_signal = darwin_x86_send_signal,
    .dumpable = darwin_ptrace_dumpable,
};
static const HostThread thread_signals = {
    .wait_signal = wait_signal, .signal_posted = signal_posted, .interrupt = darwin_x86_interrupt_thread,
    .debug_stop = darwin_x86_debug_stop,
    .host_call = host_call,
};
const Host darwin_x86_signal_host = {.proc = &process_signals, .thread = &thread_signals};

static void on_thread_interrupt(int signal_number, siginfo_t *info, void *context) {
    (void)signal_number;
    (void)info;
    int saved_errno = errno;
    X86ThreadState *current = pthread_getspecific(state_key);
    if (current) {
        host_interrupted = 1;
        _STRUCT_X86_THREAD_STATE64 *regs = &((ucontext_t *)context)->uc_mcontext->__ss;
        if (regs->__rip >= (uintptr_t)darwin_x86_host_call_check && regs->__rip < (uintptr_t)darwin_x86_host_call_done)
            regs->__rip = (uintptr_t)darwin_x86_host_call_cancel;
        x86_shadow_request_safe_point(current);
    }
    errno = saved_errno;
}

static void on_fault(int signal_number, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    _STRUCT_X86_THREAD_STATE64 *ts = &uc->uc_mcontext->__ss;
    X86ThreadState *current = pthread_getspecific(state_key);
    if (!current) goto fatal;
    int write_bus = signal_number == SIGBUS && uc->uc_mcontext->__es.__trapno == 14 &&
                    (uc->uc_mcontext->__es.__err & 2);
    if ((signal_number == SIGSEGV && info->si_code == SEGV_ACCERR) || write_bus) {
        uint64_t address = (uintptr_t)info->si_addr;
        int watched = x86_shadow_write_fault(address, NULL, NULL);
        DarwinPrivateFault fault = darwin_x86_private_write_fault(kernel_current, address);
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
    GuestContext regs = {.r8 = ts->__r8, .r9 = ts->__r9, .r10 = ts->__r10, .r11 = ts->__r11,
        .r12 = ts->__r12, .r13 = ts->__r13, .r14 = ts->__r14, .r15 = ts->__r15,
        .rdi = ts->__rdi, .rsi = ts->__rsi, .rbp = ts->__rbp, .rbx = ts->__rbx, .rdx = ts->__rdx,
        .rax = ts->__rax, .rcx = ts->__rcx, .rsp = ts->__rsp, .rip = ts->__rip, .rflags = ts->__rflags};
    X86ShadowSignal event = {.signal = darwin_darwin_to_linux_sig(signal_number), .code = info->si_code,
        .address = (uintptr_t)info->si_addr, .after = signal_number == SIGTRAP};
    if (x86_shadow_catch_fault(current, &regs, &event)) {
        fault_trap = uc->uc_mcontext->__es.__trapno;
        fault_error = uc->uc_mcontext->__es.__err;
        ts->__r8 = regs.r8; ts->__r9 = regs.r9; ts->__r10 = regs.r10; ts->__r11 = regs.r11;
        ts->__r12 = regs.r12; ts->__r13 = regs.r13; ts->__r14 = regs.r14; ts->__r15 = regs.r15;
        ts->__rdi = regs.rdi; ts->__rsi = regs.rsi; ts->__rbp = regs.rbp; ts->__rbx = regs.rbx;
        ts->__rdx = regs.rdx; ts->__rax = regs.rax; ts->__rcx = regs.rcx; ts->__rsp = regs.rsp;
        ts->__rip = regs.rip; ts->__rflags = regs.rflags;
        return;
    }
fatal:;
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal_number, &action, NULL);
    raise(signal_number);
}

void darwin_x86_fault_context(GuestContext *regs, const X86ShadowSignal *event) {
    if (event->signal == 11 && event->code == 0x80) {
        regs->trapno = 13; // #GP, including privileged instructions emulated by the engine
    } else if (event->signal == 11 || event->signal == 7) {
        regs->trapno = 14; // #PF; Rosetta may omit the x86 exception record
        int protection = event->signal == 11 && event->code == 2;
        regs->error = fault_trap == 14 ? fault_error : (4u | (unsigned)protection);
        regs->cr2 = event->address;
    } else if (event->signal == 4) regs->trapno = 6;
    else if (event->signal == 5) regs->trapno = fault_trap == 1 ? 1 : 3;
    else if (event->signal == 8) regs->trapno = fault_trap == 16 || fault_trap == 19 ? fault_trap : 0;
    fault_trap = 0;
    fault_error = 0;
}

const char *darwin_x86_shadow_init(const GuestMemory *memory, const X86InsnPolicy *policy) {
    int plain_xsave = check_rosetta_xstate();
    host_interrupted = 0;
    if (pthread_key_create(&state_key, NULL) || state_key > INT32_MAX / sizeof(void *) ||
        pthread_setspecific(state_key, &state))
        return "cannot allocate a Darwin thread state slot";

    // Verify that the pthread slot is also visible to generated x86 instructions before entering.
    X86ThreadState *slot;
    __asm__ volatile("movq %%gs:(,%1,8),%0" : "=r"(slot) : "r"(state_key));
    if (slot != &state) return "Darwin pthread slot is unavailable through x86 GS";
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
        .safe_point = darwin_x86_deliver_signal,
        .lock_memory = darwin_x86_lock_memory,
        .unlock_memory = darwin_x86_unlock_memory,
        .plain_xsave = plain_xsave,
        .policy = *policy,
        .insn = {.random = random_bytes},
        .trace = getenv("ELFRUN_SHADOW_TRACE") != NULL,
    };
    if (x86_shadow_init(&host)) return "cannot start the x86_64 shadow engine";
    const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
        if (sigaction(signals[i], &action, NULL)) return "cannot install the x86-64 fault handler";
    // The host signal wakes a pthread, while the Linux signal and its siginfo stay in the guest queue.
    struct sigaction kick = {.sa_sigaction = on_thread_interrupt, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigset_t unblock;
    sigemptyset(&kick.sa_mask);
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGURG);
    if (sigaction(SIGURG, &kick, NULL) || pthread_sigmask(SIG_UNBLOCK, &unblock, NULL))
        return "cannot install the x86-64 thread interrupt";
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
    // Materialize the thread-local guard before the signal handler can see
    // this thread's published state.
    host_interrupted = 0;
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

const char *darwin_x86_shadow_enter(uint64_t rip, uint64_t rsp) {
    DarwinX86ThreadStacks stacks;
    x86_shadow_thread_init(&state, NULL, rip, rsp);
    if (darwin_x86_shadow_thread_stacks(&state, &stacks)) return "cannot allocate the x86-64 thread stacks";
    darwin_x86_shadow_run_thread(&state);
}

int64_t darwin_x86_arch_prctl(const GuestMemory *memory, uint64_t request, uint64_t argument) {
    X86ThreadState *current = pthread_getspecific(state_key);
    switch (request) {
    case 0x1001: // ARCH_SET_GS
        if (argument >= (UINT64_C(1) << 47)) return -LINUX_EPERM;
        current->gs_base = argument;
        return 0;
    case 0x1002: // ARCH_SET_FS
        if (argument >= (UINT64_C(1) << 47)) return -LINUX_EPERM;
        current->fs_base = argument;
        return 0;
    case 0x1003: // ARCH_GET_FS
        return guest_copy_out(memory, argument, &current->fs_base, sizeof(current->fs_base));
    case 0x1004: // ARCH_GET_GS
        return guest_copy_out(memory, argument, &current->gs_base, sizeof(current->gs_base));
    default:
        return -LINUX_EINVAL;
    }
}
