// The x86-64 engine on a Linux x86-64 host (linux/engine.h): the host side of
// engine/shadow/x86_64.h, in either of its modes (LinuxEngineConfig.mode): the shadow engine,
// and the AOT engine, which translates each image whole ahead of time (x86_shadow_translate_image):
// the program, its interpreter and the vDSO before it starts, and each library the guest maps
// when the thread that maps it leaves the kernel (ExecHooks.image_mapped), with translated images
// kept in the host's content cache (host/posix/content_cache.h).
//
// Translated code reaches the thread's X86ThreadState through the GS base, which points to the
// thread's LinuxGuestThread (its `self` and `engine_state` fields). The FS base stays the host's:
// translated code reads the guest's from the thread state. So C code here needs no segment
// switching.
//
// Write watches on writable guest code fault with SIGSEGV. Any other fault or trap in translated
// code is the guest's: the engine stops the thread there (x86_shadow_catch_fault) and the worker
// delivers the signal (LinuxEngineConfig.safe_point). The same host signals sent by a process go to
// the worker's handler for signals. A kick (LinuxEngine.kick) asks the engine for a safe point
// and interrupts the thread; the worker's handler of the kick signal hands the interrupted
// registers to x86_shadow_steer, and the single-step traps on the way come here.

#include "engine.h"
#include "../abi/guest_abi.h"
#include "../abi/x86_64/context.h"
#include "../arch/x86_64/shadow_abi.h"
#include "../core/errno_map.h"
#include "../engine/shadow/x86_64.h"
#include "../host/posix/content_cache.h"

#include <asm/prctl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <ucontext.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

_Static_assert(offsetof(LinuxGuestThread, engine_state) == X86_THREAD_BLOCK_STATE, "thread block: state");
_Static_assert(offsetof(LinuxGuestThread, self) == X86_THREAD_BLOCK_SELF, "thread block: self");

enum {
    PAGE_BYTES = 4096,
    EXIT_WORKER_FAILURE = 125,
};

static struct {
    LinuxSyscallHandler handler;
    LinuxAddressSpace *space;
    LinuxSafePoint safe_point;
    void (*sent_signal)(int signal, siginfo_t *info, void *context);
    // ELFRUN_SHADOW_STATS: the engine's statistics go to stderr when the guest calls exit_group.
    int print_stats;
} engine;

// Each guest thread's translator state and the top of the host stack its engine code runs on. The
// state is first: the thread block's engine_state points to both.
typedef struct {
    _Alignas(16) X86ThreadState state;
    void *dispatch_top;
    LinuxGuestThread *thread; // whose state it is (shadow_kick_state)
} ShadowThread;

// ---- Code banks: never writable and executable at once ----------------------------------------
//
// A bank's code is a memfd mapped twice (engine/shadow/x86_64.h, X86ShadowHost): shared and
// read-execute where the CPU runs it, in the bank's reservation, and shared and read-write in a
// reservation of its own, where the engine writes. Its cells are private anonymous memory at the
// end of the reservation, read-write. A host fork shares a memfd where it copied private memory:
// after one, each page of a bank's code is the process's own again only once the process writes it
// (writable_code), as a private page would be after a fork. The process then has a new memfd for
// the bank, whose write view replaces the old one: the page is copied into it and mapped from it
// where it runs, page by page; pages it does not write stay the old memfd's, which no process
// writes any more. Code mapped from the cache (ContentCache.map: a private read-execute file
// mapping) becomes the memfd's the same way when the engine first writes it.
//
// The banks are only ever added, under banks.lock; any thread finds one without it (a released
// bank keeps its slot, empty). A bank's pages change only under the engine's lock, or, for a bank
// an image is built in, by its builder alone (the engine's thread, or the copy of the process that
// finishes the images, run_apart), which the engine's lock does not cover (x86_64_image.c).

enum { BANK_PAGES = 64 * 1024 * 1024 / PAGE_BYTES, MAX_CODE_BANKS = 1024 };

typedef struct {
    unsigned char *exec, *write; // the bank, and the writable view of its code
    size_t size;                 // 0 once released
    int fd;                      // the memfd the write view maps
    dev_t fd_device;             // which memfd that is: a copy of the process may have closed fd
    ino_t fd_inode;
    unsigned generation;         // of `forks` when the write view became this process's own
    size_t mapped;               // bytes of code from the bank's start that are committed or mapped from the cache
    uint64_t own[BANK_PAGES / 64]; // the pages that run from the memfd of the write view
} CodeBank;

static struct {
    pthread_mutex_t lock;
    CodeBank *list[MAX_CODE_BANKS];
    size_t count;
} banks = {.lock = PTHREAD_MUTEX_INITIALIZER};

// Host forks so far, in this process and its parents: each makes every bank's memfd shared. It
// counts a fork before it happens, with the engine's lock held, so that no write of the engine
// reaches a memfd the other process runs. A bank an image is being built in, which the lock does
// not cover, is written after the fork by at most one of the two processes, which then makes it its
// own first like any other.
static unsigned forks;

static void forking(void) { __atomic_add_fetch(&forks, 1, __ATOMIC_RELEASE); }

static unsigned fork_count(void) { return __atomic_load_n(&forks, __ATOMIC_ACQUIRE); }

static CodeBank *bank_of(const void *address) {
    size_t count = __atomic_load_n(&banks.count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i) {
        CodeBank *bank = banks.list[i];
        if ((uintptr_t)address - (uintptr_t)bank->exec < __atomic_load_n(&bank->size, __ATOMIC_ACQUIRE)) return bank;
    }
    return NULL;
}

static _Noreturn void code_failure(const char *what) {
    fprintf(stderr, "elfrun-linux: code memory: %s: %s\n", what, strerror(errno));
    _exit(EXIT_WORKER_FAILURE);
}

// A new memfd for the bank, sparse (its pages take memory once written). 0, or -1.
static int code_memfd(CodeBank *bank) {
    int fd = memfd_create("elfrun-code", MFD_CLOEXEC);
    struct stat status;
    if (fd >= 0 && (ftruncate(fd, (off_t)bank->size) || fstat(fd, &status))) {
        close(fd);
        fd = -1;
    }
    if (fd < 0) return -1;
    bank->fd = fd;
    bank->fd_device = status.st_dev;
    bank->fd_inode = status.st_ino;
    return 0;
}

// Closes the bank's memfd, if the descriptor is still that (a copy of the process that closed its
// descriptors may have reused the number).
static void close_memfd(const CodeBank *bank) {
    struct stat status;
    if (!fstat(bank->fd, &status) && status.st_dev == bank->fd_device && status.st_ino == bank->fd_inode)
        close(bank->fd);
}

// Code banks are reserved without access and without commit charge (MAP_NORESERVE).
static void *allocate_code(uintptr_t address, size_t size) {
    // Code banks never go inside the guest's address range: the guest could map over them.
    if (address && address + size > engine.space->low && address < engine.space->high) return NULL;
    if (size > (size_t)BANK_PAGES * PAGE_BYTES) return NULL;
    void *code = mmap((void *)address, size, PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (address ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (code == MAP_FAILED) return NULL;
    if (address && (uintptr_t)code != address) { // a kernel without MAP_FIXED_NOREPLACE
        munmap(code, size);
        return NULL;
    }
    CodeBank *bank = calloc(1, sizeof(*bank));
    void *write = MAP_FAILED;
    if (bank) {
        *bank = (CodeBank){.exec = code, .size = size, .fd = -1, .generation = fork_count()};
        if (!code_memfd(bank)) write = mmap(NULL, size, PROT_NONE, MAP_SHARED, bank->fd, 0);
        bank->write = write;
    }
    pthread_mutex_lock(&banks.lock);
    int listed = write != MAP_FAILED && banks.count < MAX_CODE_BANKS;
    if (listed) {
        __atomic_store_n(&banks.list[banks.count], bank, __ATOMIC_RELAXED);
        __atomic_store_n(&banks.count, banks.count + 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&banks.lock);
    if (listed) return code;
    if (write != MAP_FAILED) munmap(write, size);
    if (bank && bank->fd >= 0) close(bank->fd);
    free(bank);
    munmap(code, size);
    return NULL;
}

static void release_code(void *address, size_t size) {
    CodeBank *bank = bank_of(address);
    if (bank) {
        __atomic_store_n(&bank->size, 0, __ATOMIC_RELEASE);
        munmap(bank->write, size);
        close_memfd(bank);
    }
    munmap(address, size);
}

static void set_own(CodeBank *bank, size_t page) { bank->own[page / 64] |= UINT64_C(1) << (page % 64); }
static int is_own(const CodeBank *bank, size_t page) { return (int)(bank->own[page / 64] >> (page % 64) & 1); }

// Maps [offset, offset + size) of the bank's memfd where its code runs.
static int map_runs(CodeBank *bank, size_t offset, size_t size) {
    void *at = bank->exec + offset;
    return mmap(at, size, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, bank->fd, (off_t)offset) == at ? 0 : -1;
}

// After a fork, the bank's memfd is shared with another process: the write view takes a new one,
// which holds none of the pages yet.
static void make_own(CodeBank *bank) {
    if (bank->generation == fork_count()) return;
    CodeBank old = *bank;
    if (code_memfd(bank) || mmap(bank->write, bank->size, PROT_NONE, MAP_SHARED | MAP_FIXED, bank->fd, 0) != bank->write ||
        mprotect(bank->write, bank->mapped, PROT_READ | PROT_WRITE))
        code_failure("cannot make a bank its own after a fork");
    close_memfd(&old);
    bank->generation = fork_count();
    memset(bank->own, 0, sizeof(bank->own));
}

static int commit_code(void *address, size_t size, int cells) {
    if (cells) return mprotect(address, size, PROT_READ | PROT_WRITE) ? -1 : 0;
    CodeBank *bank = bank_of(address);
    if (!bank) return -1;
    make_own(bank);
    size_t offset = (size_t)((unsigned char *)address - bank->exec), end = offset + size;
    // What the cache mapped stays as it is until it is written.
    if (offset < bank->mapped) offset = bank->mapped;
    if (offset >= end) return 0;
    if (mprotect(bank->write + offset, end - offset, PROT_READ | PROT_WRITE) || map_runs(bank, offset, end - offset))
        return -1;
    for (size_t page = offset / PAGE_BYTES; page < end / PAGE_BYTES; ++page) set_own(bank, page);
    bank->mapped = end;
    return 0;
}

static unsigned char *writable_code(void *address, size_t size) {
    CodeBank *bank = bank_of(address);
    if (!bank) code_failure("not a bank");
    make_own(bank);
    size_t offset = (size_t)((unsigned char *)address - bank->exec);
    for (size_t page = offset / PAGE_BYTES; page <= (offset + size - 1) / PAGE_BYTES; ++page) {
        if (is_own(bank, page)) continue;
        size_t at = page * PAGE_BYTES;
        memcpy(bank->write + at, bank->exec + at, PAGE_BYTES);
        if (map_runs(bank, at, PAGE_BYTES)) code_failure("cannot map a page of code");
        set_own(bank, page);
    }
    return bank->write + offset;
}

// The cache's entries are mapped read-execute, and are the bank's code until the engine writes
// them (writable_code).
static int map_cached_code(void *handle, uint64_t offset, void *address, size_t size) {
    CodeBank *bank = bank_of(address);
    if (!bank || address != bank->exec || bank->mapped || posix_content_cache.map(handle, offset, address, size))
        return -1;
    size_t end = (size + PAGE_BYTES - 1) & ~(size_t)(PAGE_BYTES - 1);
    if (mprotect(bank->write, end, PROT_READ | PROT_WRITE)) return -1;
    bank->mapped = end;
    return 0;
}

static ContentCache code_cache;

static int protect_page(uint64_t page, int writable) {
    // The page keeps its guest permissions apart from write; guest pages are never host-executable
    // (linux/memory.c).
    return mprotect((void *)(uintptr_t)page, PAGE_BYTES, PROT_READ | (writable ? PROT_WRITE : 0)) ? -1 : 0;
}

static _Noreturn void fault(uint64_t guest_rip, X86ShadowFault kind) {
    (void)guest_rip;
    if (kind == X86_SHADOW_FAULT_INTERNAL) _exit(EXIT_WORKER_FAILURE);
    // There is no guest handler to run: the process ends with the signal, as on Linux.
    int signal_number = kind == X86_SHADOW_FAULT_ILLEGAL ? SIGILL : SIGSEGV;
    signal(signal_number, SIG_DFL);
    raise(signal_number);
    _exit(128 + signal_number);
}

static int random_bytes(void *buffer, size_t size) {
    return getrandom(buffer, size, 0) == (ssize_t)size ? 0 : -1;
}

// The engine's thread (X86ShadowHost.start_thread): a host thread with every signal blocked, so
// that no guest signal and no kick ever lands on it.
typedef struct {
    void (*run)(void *argument);
    void *argument;
} ThreadStart;

static void *engine_thread_main(void *start) {
    ThreadStart what = *(ThreadStart *)start;
    free(start);
    what.run(what.argument);
    return NULL;
}

static int start_thread(void (*run)(void *argument), void *argument) {
    ThreadStart *start = malloc(sizeof(*start));
    if (!start) return -1;
    *start = (ThreadStart){run, argument};
    sigset_t all, previous;
    sigfillset(&all);
    pthread_attr_t attributes;
    pthread_t thread;
    int error = pthread_attr_init(&attributes);
    if (error) {
        free(start);
        return -1;
    }
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    error = pthread_create(&thread, &attributes, engine_thread_main, start);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    pthread_attr_destroy(&attributes);
    if (error) free(start);
    return error ? -1 : 0;
}

// A copy of the worker that outlives it (X86ShadowHost.run_apart): forked, in a session of its own,
// with nothing open but /dev/null. The instance's broker waits for the processes of its own group
// only (linux/broker.c), so the instance can end while the copy finishes; the worker goes on once
// the copy has left the group.
static int run_apart(void (*run)(void *argument), void *argument) {
    int ready[2];
    if (pipe2(ready, O_CLOEXEC)) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(ready[0]);
        close(ready[1]);
        return -1;
    }
    if (!pid) {
        setsid();
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        for (int fd = 0; fd < 3; ++fd) {
            if (null >= 0) dup2(null, fd);
            else close(fd);
        }
        for (int fd = 3; fd < ready[1]; ++fd) close(fd);
        if (syscall(SYS_close_range, ready[1] + 1, ~0U, 0)) {
            long limit = sysconf(_SC_OPEN_MAX);
            for (long fd = ready[1] + 1; fd < limit && fd < 65536; ++fd) close((int)fd);
        }
        char byte = 1;
        while (write(ready[1], &byte, 1) < 0 && errno == EINTR) {}
        close(ready[1]);
        sigset_t none;
        sigemptyset(&none);
        pthread_sigmask(SIG_SETMASK, &none, NULL);
        run(argument);
        _exit(0);
    }
    close(ready[1]);
    char byte;
    while (read(ready[0], &byte, 1) < 0 && errno == EINTR) {}
    close(ready[0]);
    return 0;
}

static void lock_memory(void) { linux_memory_read_lock(engine.space); }
static void unlock_memory(void) { linux_memory_read_unlock(engine.space); }

// A host signal handler's interrupted registers, which struct sigcontext lists in GuestContext's
// order, and back.
_Static_assert(REG_R8 == 0 && REG_EFL == 17 && offsetof(GuestContext, rflags) == 17 * sizeof(uint64_t),
               "ucontext_t registers");

static void host_registers(GuestContext *regs, const void *context) {
    *regs = (GuestContext){0};
    memcpy(regs, ((const ucontext_t *)context)->uc_mcontext.gregs, 18 * sizeof(uint64_t));
}

static void set_host_registers(void *context, const GuestContext *regs) {
    memcpy(((ucontext_t *)context)->uc_mcontext.gregs, regs, 18 * sizeof(uint64_t));
}

static X86ThreadState *thread_state(LinuxGuestThread *thread) {
    return thread ? (X86ThreadState *)thread->engine_state : NULL;
}

static void on_fault(int signal, siginfo_t *info, void *context) {
    enum { RFLAGS_TF = 0x100 };
    if (signal == SIGSEGV && info->si_code == SEGV_ACCERR && x86_shadow_write_fault((uintptr_t)info->si_addr))
        return; // a write watch: the write is retried on a writable page
    if (info->si_code <= 0 && engine.sent_signal) { // kill, tkill, sigqueue: not a fault
        engine.sent_signal(signal, info, context);
        return;
    }
    X86ThreadState *state = thread_state(linux_thread_current());
    if (state) {
        GuestContext regs;
        host_registers(&regs, context);
        if (signal == SIGTRAP && info->si_code == TRAP_TRACE) {
            // A step toward a safe point. The guest itself cannot single-step here: a trap flag it
            // set is dropped.
            if (!x86_shadow_steer(state, &regs)) regs.rflags &= ~(uint64_t)RFLAGS_TF;
            set_host_registers(context, &regs);
            return;
        }
        // The CPU reports traps (#BP, #DB) past the instruction, faults at it.
        X86ShadowSignal fault = {.signal = signal, .code = info->si_code, .address = (uintptr_t)info->si_addr,
                                 .after = signal == SIGTRAP};
        if (x86_shadow_catch_fault(state, &regs, &fault)) {
            set_host_registers(context, &regs);
            return;
        }
    }
    // Not guest code's: the process ends with the signal, once this handler returns.
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
    raise(signal);
}

// The thread's guest registers as a GuestContext for the worker, and back from it.
static void worker_context(GuestContext *regs, LinuxGuestThread *thread, X86ThreadState *state) {
    x86_shadow_save_context(regs, state);
    thread->guest_fs = state->fs_base;
}

static void engine_context(X86ThreadState *state, LinuxGuestThread *thread, const GuestContext *regs) {
    x86_shadow_load_context(state, regs);
    state->fs_base = thread->guest_fs; // arch_prctl(ARCH_SET_FS)
}

static void safe_point(X86ThreadState *state, const X86ShadowSignal *signal) {
    LinuxGuestThread *thread = linux_thread_current();
    GuestContext regs;
    worker_context(&regs, thread, state);
    LinuxGuestFault fault;
    if (signal)
        fault = (LinuxGuestFault){.signal = signal->signal, .code = signal->code, .address = signal->address,
                                  .precise = signal->precise};
    engine.safe_point(thread, &regs, signal ? &fault : NULL);
    engine_context(state, thread, &regs);
}

static void shadow_kick(LinuxGuestThread *thread);

// X86ShadowHost.kick. The engine only kicks threads it lists, which have not detached yet.
static void shadow_kick_state(X86ThreadState *state) { shadow_kick(((ShadowThread *)state)->thread); }

// After a guest fork, in the child: the forking thread is the only one, the engine's thread is
// the parent's, and the engine's lock, which it took for the fork, is let go.
static void fork_child(void) {
    x86_shadow_thread_alone(thread_state(linux_thread_current()));
    x86_shadow_fork_child(); // which lets the lock go
}

static const char *shadow_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.space = config->space;
    engine.safe_point = config->safe_point;
    engine.sent_signal = config->sent_signal;
    engine.print_stats = getenv("ELFRUN_SHADOW_STATS") != NULL;
    code_cache = posix_content_cache;
    code_cache.map = map_cached_code;
    const X86ShadowHost host = {
        .memory = &config->space->memory,
        .lock_memory = lock_memory,
        .unlock_memory = unlock_memory,
        .allocate_code = allocate_code,
        .release_code = release_code,
        .commit_code = commit_code,
        .writable_code = writable_code,
        .protect_page = protect_page,
        .fault = fault,
        .safe_point = config->safe_point ? safe_point : NULL,
        .kick = config->safe_point ? shadow_kick_state : NULL,
        .policy = config->insn_policy,
        .insn = {.random = random_bytes},
        .mode = config->mode,
        .cache = &code_cache,
        .start_thread = start_thread,
        .run_apart = run_apart,
        .trace = getenv("ELFRUN_SHADOW_TRACE") != NULL,
    };
    if (x86_shadow_init(&host)) return "cannot start the shadow engine";
    // The worker forks (guest fork): the child must not inherit the engine's lock held, nor work
    // for a thread it does not have. Both processes then share the banks' memfds (writable_code):
    // the fork is counted with the lock held (prepare handlers run in the reverse order of their
    // registration).
    if (pthread_atfork(forking, NULL, NULL) || pthread_atfork(x86_shadow_lock, x86_shadow_unlock, fork_child))
        return "cannot register the engine's fork handlers";
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    // A kick waits until the fault is dealt with: it must see where the thread goes on.
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, LINUX_KICK_SIGNAL);
    const int caught[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install the engine's signal handlers";
    return NULL;
}

static ShadowThread *shadow_of(LinuxGuestThread *thread) { return (ShadowThread *)thread->engine_state; }

static ShadowThread *new_shadow_thread(void) {
    ShadowThread *shadow = aligned_alloc(16, sizeof(*shadow));
    if (shadow) memset(shadow, 0, sizeof(*shadow));
    return shadow;
}

static int shadow_attach(LinuxGuestThread *thread, void *dispatch_top) {
    ShadowThread *shadow = shadow_of(thread);
    int created = !shadow;
    if (created && !(shadow = new_shadow_thread())) return -LINUX_ENOMEM;
    int error = linux_thread_prepare(thread);
    if (!error && syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)(uintptr_t)thread)) {
        linux_thread_release(thread);
        error = -LINUX_EPERM;
    }
    if (error) {
        if (created) free(shadow);
        return error;
    }
    shadow->dispatch_top = dispatch_top;
    shadow->thread = thread;
    shadow->state.dispatch_sp = dispatch_top;
    thread->engine_state = &shadow->state;
    return 0;
}

static _Noreturn void shadow_enter(LinuxGuestThread *thread, const LinuxProgram *program) {
    // The AOT engine translates the images first; the shadow engine as the guest reaches them.
    for (size_t i = 0; i < program->image_count; ++i) x86_shadow_translate_image(&program->images[i]);
    ShadowThread *shadow = shadow_of(thread);
    x86_shadow_thread_init(&shadow->state, shadow->dispatch_top, program->entry, program->sp);
    shadow->state.fs_base = thread->guest_fs;
    x86_64_shadow_enter_asm(&shadow->state, x86_shadow_continue(&shadow->state));
}

static int shadow_clone(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack) {
    ShadowThread *shadow = new_shadow_thread();
    if (!shadow) return -LINUX_ENOMEM;
    x86_shadow_thread_clone(&shadow->state, &shadow_of(parent)->state, NULL, stack);
    shadow->thread = child;
    shadow->state.fs_base = child->guest_fs;
    child->engine_state = &shadow->state;
    return 0;
}

static _Noreturn void shadow_resume(LinuxGuestThread *thread) {
    X86ThreadState *state = &shadow_of(thread)->state;
    x86_64_shadow_enter_asm(state, x86_shadow_continue(state));
}

static int shadow_restore(LinuxGuestThread *thread, const unsigned char *record, size_t size) {
    ShadowThread *shadow = shadow_of(thread);
    return x86_shadow_thread_restore(&shadow->state, shadow->dispatch_top, record, size, thread->guest_fs);
}

static void shadow_detach(LinuxGuestThread *thread) {
    if (shadow_of(thread)) x86_shadow_thread_exit(&shadow_of(thread)->state);
    linux_thread_release(thread);
    free(shadow_of(thread));
    thread->engine_state = NULL;
}

// Called by the syscall trampoline of translated code (arch/x86_64/shadow_entry.S), on the
// thread's dispatch stack.
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    LinuxGuestThread *thread = linux_thread_current();
    state->saved_rip = next_rip;
    GuestContext regs;
    worker_context(&regs, thread, state);
    GuestSyscall call = {
        .number = state->saved_rax,
        .args = {state->saved_rdi, state->saved_rsi, state->saved_rdx,
                 state->saved_r10, state->saved_r8, state->saved_r9},
        .regs = &regs,
    };
    if (engine.print_stats && call.number == SYS_exit_group) x86_shadow_print_stats();
    engine.handler(thread, &call);
    engine_context(state, thread, &regs);
    return x86_shadow_continue(state);
}

static void shadow_kick(LinuxGuestThread *thread) {
    X86ThreadState *state = thread_state(thread);
    if (state) x86_shadow_request_safe_point(state);
    linux_thread_kick(thread);
}

static void shadow_interrupted(LinuxGuestThread *thread, void *context) {
    X86ThreadState *state = thread_state(thread);
    if (!state) return;
    GuestContext regs;
    host_registers(&regs, context);
    if (x86_shadow_steer(state, &regs)) set_host_registers(context, &regs);
}

const LinuxEngine linux_shadow_engine = {
    .name = "x86-64",
    .init = shadow_init,
    .attach = shadow_attach,
    .enter = shadow_enter,
    .clone = shadow_clone,
    .resume = shadow_resume,
    .restore = shadow_restore,
    .detach = shadow_detach,
    .kick = shadow_kick,
    .interrupted = shadow_interrupted,
    .finish = x86_shadow_finish_images,
};

