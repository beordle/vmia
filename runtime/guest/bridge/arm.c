// A thread's AArch64 side and calls into it (bridge.h; refactor/60-native-bridge.md, sections 4.4
// and 5). The device runs AArch64 code until it leaves for something the x86-64 side does: a
// function's return, a door (hvc), a system call that is not the kernel's to answer for AArch64
// code, a signal, a fault.

#include "bridge.h"

enum {
    LINUX_EAGAIN = 11,
    LINUX_EINVAL = 22,
    LINUX_ENOSYS = 38,
};

// AArch64's numbers of the calls the bridge answers.
enum {
    A64_EXIT = 93,
    A64_EXIT_GROUP = 94,
    A64_SET_TID_ADDRESS = 96,
    A64_SET_ROBUST_LIST = 99,
    A64_SIGALTSTACK = 132,
    A64_RT_SIGACTION = 134,
    A64_RT_SIGPROCMASK = 135,
    A64_RT_SIGRETURN = 139,
    A64_PRCTL = 167,
    A64_CLONE = 220,
    A64_EXECVE = 221,
    A64_EXECVEAT = 281,
    A64_CLONE3 = 435,
};
static const uint16_t forwarded[] = {
    A64_EXIT,      A64_EXIT_GROUP,     A64_SET_TID_ADDRESS, A64_SET_ROBUST_LIST, A64_SIGALTSTACK, A64_RT_SIGACTION,
    A64_RT_SIGPROCMASK, A64_RT_SIGRETURN, A64_PRCTL, A64_CLONE, A64_EXECVE, A64_EXECVEAT, A64_CLONE3,
};

// x86-64's.
enum {
    X64_EXECVE = 59,
    X64_EXIT = 60,
    X64_PRCTL = 157,
    X64_FUTEX = 202,
    X64_EXECVEAT = 322,
};

Bridge bridge = {.device = -1};

// The key of a thread's ArmThread: pthread's, not a thread-local variable of this library, whose
// place in a thread is the dynamic linker's to find.
static unsigned thread_key;
static bool have_key;

ArmThread *arm_thread(void) { return have_key ? pthread_getspecific(thread_key) : NULL; }

// ---- The log ---------------------------------------------------------------------------------------------

static void log_text(int priority, const char *text) {
    static int (*write_log)(int, const char *, const char *);
    static bool looked;
    if (!looked) {
        void *library = dlopen("liblog.so", 2 /* RTLD_NOW */);
        void *found = library ? dlsym(library, "__android_log_write") : NULL;
        memcpy(&write_log, &found, sizeof(write_log));
        looked = true;
    }
    if (write_log) {
        write_log(priority, "vmia-bridge", text);
        return;
    }
    static const char tag[] = "vmia-bridge: ";
    gles_sys6(1 /* write */, 2, (long)tag, sizeof(tag) - 1, 0, 0, 0);
    gles_sys6(1, 2, (long)text, (long)strlen(text), 0, 0, 0);
    gles_sys6(1, 2, (long)"\n", 1, 0, 0, 0);
}

void bridge_log(int priority, const char *format, ...) {
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    log_text(priority, text);
}

void bridge_die(const char *format, ...) {
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    log_text(7 /* fatal */, text);
    __builtin_trap();
}

// ---- The device --------------------------------------------------------------------------------------------

// Opens the device and reads what it runs into *info: the descriptor, or -1.
static int open_device(struct vmia_isa_info *info) {
    int device = sys_open_rw(VMIA_ISA_DEVICE);
    if (device < 0) {
        bridge_log(BRIDGE_WARN, "no %s (error %d): this kernel runs no AArch64 libraries", VMIA_ISA_DEVICE, -device);
        return -1;
    }
    if (!sys_ioctl(device, VMIA_ISA_INFO, info) && info->version == VMIA_ISA_VERSION && info->isas & VMIA_ISA_AARCH64)
        return device;
    bridge_log(BRIDGE_WARN, "%s (version %u) does not run AArch64 code in this process", VMIA_ISA_DEVICE, info->version);
    sys_close(device);
    return -1;
}

bool bridge_available(void) {
    struct vmia_isa_info info = {0};
    int device = open_device(&info);
    if (device >= 0) sys_close(device);
    return device >= 0;
}

static bool set_up_device(void) {
    if (bridge.device >= 0) return true;
    int device = open_device(&bridge.info);
    if (device < 0) return false;
    struct vmia_isa_setup setup = {.size = sizeof(setup)};
    for (size_t i = 0; i < sizeof(forwarded) / sizeof(forwarded[0]); ++i)
        setup.forward[forwarded[i] / 64] |= 1ull << (forwarded[i] % 64);
    if (sys_ioctl(device, VMIA_ISA_SETUP, &setup)) {
        sys_close(device);
        return false;
    }
    bridge.device = device;
    return true;
}

// ---- System calls the bridge answers ------------------------------------------------------------------------

enum { SIGNALS = 64 };
static struct {
    uint64_t handler, flags, restorer, mask; // the kernel's struct sigaction
} arm_actions[SIGNALS + 1];

// A handler is AArch64 code: nothing calls it yet (section 12, step 2), so installing one fails, and
// says so. While the AArch64 half starts it is kept and reported as installed: those are the crash
// handlers of its own dynamic linker, and a crash is the process's, which has its own.
static int64_t answer_sigaction(uint64_t number, const void *new, void *old, uint64_t size) {
    if (size != 8 || number < 1 || number > SIGNALS) return -LINUX_EINVAL;
    unsigned char previous[sizeof(arm_actions[0])];
    memcpy(previous, &arm_actions[number], sizeof(previous));
    if (new) {
        uint64_t handler;
        memcpy(&handler, new, sizeof(handler));
        if (handler > 1 && bridge.host.version) {
            bridge_log(BRIDGE_ERROR, "an AArch64 handler for signal %u: not supported yet", (unsigned)number);
            return -LINUX_ENOSYS;
        }
        if (handler <= 1 && arm_actions[number].handler != handler) {
            // Through the C library's function, which the runtime's signal chain stands in front of.
            void (*disposition)(int);
            memcpy(&disposition, &handler, sizeof(disposition));
            if (signal((int)number, disposition) == (void (*)(int))-1) return -LINUX_EINVAL;
        }
        memcpy(&arm_actions[number], new, sizeof(arm_actions[number]));
    }
    if (old) memcpy(old, previous, sizeof(previous));
    return 0;
}

static int64_t answer_sigprocmask(int how, const void *new, void *old, uint64_t size) {
    if (size != 8) return -LINUX_EINVAL;
    // Larger than any C library's sigset_t; its first 64 bits are the kernel's.
    uint64_t set[16] = {0}, previous[16] = {0};
    if (new) memcpy(set, new, 8);
    if (sigprocmask(how, new ? set : NULL, previous)) return -LINUX_EINVAL;
    if (old) memcpy(old, previous, 8);
    return 0;
}

static int64_t answer_sigaltstack(ArmThread *thread, const uint64_t *new, uint64_t *old) {
    enum { SS_DISABLE_ = 2 };
    uint64_t previous[3];
    memcpy(previous, thread->alternate_stack, sizeof(previous));
    if (new) {
        if ((uint32_t)new[1] & ~(uint32_t)SS_DISABLE_) return -LINUX_EINVAL;
        memcpy(thread->alternate_stack, new, sizeof(thread->alternate_stack));
    }
    if (old) {
        memcpy(old, previous, sizeof(previous));
        if (!previous[2]) ((uint32_t *)old)[2] = SS_DISABLE_;
    }
    return 0;
}

// What only AArch64 processes have: pointer authentication, tagged addresses, SVE, MTE.
static int64_t answer_prctl(const uint64_t *x) {
    switch ((uint32_t)x[0]) {
    case 50: case 51: // PR_SVE_*
    case 54:          // PR_PAC_RESET_KEYS
    case 55: case 56: // PR_*_TAGGED_ADDR_CTRL
    case 60: case 61: // PR_PAC_*_ENABLED_KEYS
        return -LINUX_EINVAL;
    default: return gles_sys6(X64_PRCTL, (long)x[0], (long)x[1], (long)x[2], (long)x[3], (long)x[4], 0);
    }
}

// The AArch64 side of the process ends: true when its exit is what bridge_exit runs, and the run is over.
static bool exit_group(uint64_t status) {
    if (bridge.ending || !bridge.host.version) return true;
    bridge.ending = true; // its exit handlers have run already
    exit((int)status);
}

// Returns true when the run is over: the AArch64 side has exited.
static bool answer(ArmThread *thread, struct vmia_isa_run *run) {
    uint64_t *x = run->x;
    int64_t value;
    switch (run->exit_addr) {
    case A64_EXIT_GROUP: return exit_group(x[0]);
    case A64_EXIT:
        // The thread's end. Only the process's main thread runs AArch64 code yet; it ends as Linux ends
        // it, and the process goes on without it.
        if (thread->clear_tid) {
            __atomic_store_n((uint32_t *)(uintptr_t)thread->clear_tid, 0, __ATOMIC_SEQ_CST);
            gles_sys6(X64_FUTEX, (long)thread->clear_tid, 1 /* FUTEX_WAKE */, 1, 0, 0, 0);
        }
        for (;;) gles_sys6(X64_EXIT, (long)x[0], 0, 0, 0, 0, 0);
    case A64_SET_TID_ADDRESS:
        thread->clear_tid = x[0];
        value = sys_gettid();
        break;
    case A64_RT_SIGACTION:
        value = answer_sigaction(x[0], (const void *)(uintptr_t)x[1], (void *)(uintptr_t)x[2], x[3]);
        break;
    case A64_RT_SIGPROCMASK:
        value = answer_sigprocmask((int)x[0], (const void *)(uintptr_t)x[1], (void *)(uintptr_t)x[2], x[3]);
        break;
    case A64_SIGALTSTACK:
        value = answer_sigaltstack(thread, (const uint64_t *)(uintptr_t)x[0], (uint64_t *)(uintptr_t)x[1]);
        break;
    case A64_PRCTL: value = answer_prctl(x); break;
    case A64_EXECVE: value = gles_sys6(X64_EXECVE, (long)x[0], (long)x[1], (long)x[2], 0, 0, 0); break;
    case A64_EXECVEAT:
        value = gles_sys6(X64_EXECVEAT, (long)x[0], (long)x[1], (long)x[2], (long)x[3], (long)x[4], 0);
        break;
    case A64_CLONE:
    case A64_CLONE3:
        // Section 5.5: the x86-64 C library makes every thread. Until it does so here (step 2), a
        // thread or a process that AArch64 code asks for is one the system has no room for.
        bridge_log(BRIDGE_ERROR, "AArch64 code asks for a new thread or process: not supported yet");
        value = run->exit_addr == A64_CLONE ? -LINUX_EAGAIN : -LINUX_ENOSYS;
        break;
    case A64_RT_SIGRETURN: bridge_die("AArch64 code returns from a signal it never had");
    default: value = -LINUX_ENOSYS; break; // set_robust_list: the thread has one list, its C library's
    }
    x[0] = (uint64_t)value;
    return false;
}

// ---- Running ------------------------------------------------------------------------------------------------

uint64_t arm_run(ArmThread *thread, struct vmia_isa_run *run, uint32_t until) {
    struct vmia_isa_run *outer = thread->running;
    uint64_t outer_sp = thread->sp;
    for (;;) {
        thread->running = run;
        long error = sys_ioctl(bridge.device, VMIA_ISA_RUN, run);
        if (error) bridge_die("the device refuses to run AArch64 code at %#llx: error %ld", (unsigned long long)run->pc, -error);
        // A signal: its handler has returned. A fault: so has its handler, which says that the
        // instruction can go on, as on a CPU.
        if (run->exit_reason == VMIA_ISA_EXIT_SIGNAL || run->exit_reason == VMIA_ISA_EXIT_FAULT) continue;
        // What the x86-64 side does now may call AArch64 code again: below this one's stack, with
        // the thread's registers as this one leaves them.
        thread->sp = run->sp;
        thread->tpidr_el0 = run->tpidr_el0;
        thread->fpcr = run->fpcr;
        thread->fpsr = run->fpsr;
        if (run->exit_reason == VMIA_ISA_EXIT_SYSCALL) {
            if (answer(thread, run)) break;
        } else if (run->exit_info == until) {
            break;
        } else if (!jni_door(thread, run, run->exit_info)) {
            bridge_die("AArch64 code at %#llx leaves by hvc #%u, which is nothing", (unsigned long long)run->pc - 4,
                       run->exit_info);
        }
    }
    thread->running = outer;
    thread->sp = outer_sp;
    return run->x[0];
}

void arm_prepare(const ArmThread *thread, struct vmia_isa_run *run, uint64_t function) {
    memset(run, 0, sizeof(*run));
    run->size = sizeof(*run);
    run->pc = function;
    run->sp = thread->sp & ~(uint64_t)15;
    run->x[30] = bridge.host.return_address;
    run->tpidr_el0 = thread->tpidr_el0;
    run->fpcr = thread->fpcr;
    run->fpsr = thread->fpsr;
}

uint64_t arm_call(ArmThread *thread, struct vmia_isa_run *run) { return arm_run(thread, run, BRIDGE_HVC_RETURN); }

uint64_t arm_call6(ArmThread *thread, uint64_t function, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                   uint64_t f) {
    struct vmia_isa_run run;
    arm_prepare(thread, &run, function);
    uint64_t values[6] = {a, b, c, d, e, f};
    memcpy(run.x, values, sizeof(values));
    return arm_call(thread, &run);
}

bool arm_report_fault(int signal, void *info, void *context) {
    (void)info, (void)context;
    ArmThread *thread = arm_thread();
    const struct vmia_isa_run *run = thread ? thread->running : NULL;
    if (!run || run->exit_reason != VMIA_ISA_EXIT_FAULT || (run->exit_info & 0xffff) != (uint32_t)signal) return false;
    bridge_log(BRIDGE_ERROR, "signal %d (code %u, address %#llx) in AArch64 code: pc %#llx lr %#llx sp %#llx", signal,
               run->exit_info >> 16, (unsigned long long)run->exit_addr, (unsigned long long)run->pc,
               (unsigned long long)run->x[30], (unsigned long long)run->sp);
    for (unsigned i = 0; i < 30; i += 3)
        bridge_log(BRIDGE_ERROR, "    x%-2u %016llx  x%-2u %016llx  x%-2u %016llx", i, (unsigned long long)run->x[i], i + 1,
                   (unsigned long long)run->x[i + 1], i + 2, (unsigned long long)run->x[i + 2]);
    return false;
}

// ---- The start and the end ------------------------------------------------------------------------------------

// The process exits, by x86-64's exit: the AArch64 main returns, and its C library's exit handlers
// and buffers are done before the process ends. On another thread than its own they are not: the
// AArch64 side's main thread may be in its code.
static void bridge_exit(void *unused) {
    (void)unused;
    ArmThread *thread = arm_thread();
    if (bridge.ending || thread != &bridge.main) return;
    bridge.ending = true;
    bridge.parked.x[0] = 0;
    arm_run(thread, &bridge.parked, BRIDGE_HVC_READY);
}

bool arm_start(void) {
    if (!set_up_device()) return false;
    if (!have_key && pthread_key_create(&thread_key, NULL)) return false;
    have_key = true;
    ArmThread *thread = &bridge.main;
    struct vmia_isa_run *run = &bridge.parked;
    if (!arm_load(run) || pthread_setspecific(thread_key, thread)) return false;
    thread->sp = run->sp;
    uint64_t table = arm_run(thread, run, BRIDGE_HVC_READY);
    if (run->exit_reason != VMIA_ISA_EXIT_HVC) {
        bridge_log(BRIDGE_ERROR, "the AArch64 side's start failed with status %d (its linker wrote why)", (int)run->x[0]);
    } else {
        memcpy(&bridge.host, (const void *)(uintptr_t)table, sizeof(bridge.host));
        if (bridge.host.version == BRIDGE_HOST_VERSION && !__cxa_atexit(bridge_exit, NULL, NULL)) {
            thread->sp = run->sp;
            thread->tpidr_el0 = run->tpidr_el0;
            thread->fpcr = run->fpcr;
            thread->fpsr = run->fpsr;
            return true;
        }
        bridge_log(BRIDGE_ERROR, "the AArch64 side's program is of version %llu, not %d",
                   (unsigned long long)bridge.host.version, BRIDGE_HOST_VERSION);
    }
    bridge.host.version = 0;
    pthread_setspecific(thread_key, NULL);
    return false;
}
