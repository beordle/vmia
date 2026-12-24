// The x86-64 shadow engine on a Linux x86-64 host (host/linux/engine.h): the host side of
// engine/shadow/x86_64.h.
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
#include "broker.h"
#include "snapshot_lazy.h"
#include "syscall_filter.h"
#include "../../abi/guest_abi.h"
#include "../../abi/x86_64/context.h"
#include "../../arch/x86_64/shadow_abi.h"
#include "host/posix/errno_map.h"
#include "core/event/kernel_lock.h"
#include "core/host_sync.h"
#include "core/task/clock.h"
#include "core/instance/code_share.h"
#include "core/instance/process_table.h"
#include "core/task/image.h"
#include "../../engine/shadow/share_cache.h"
#include "core/util/cache_budget.h"
#include "core/mm/mm.h"
#include "core/task/task.h"
#include "core/util/debug_options.h"
#include "../../engine/shadow/x86_64.h"

#include <asm/hwcap2.h>
#include <asm/prctl.h>
#include <cpuid.h>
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
#include <sys/auxv.h>
#include <unistd.h>

_Static_assert(offsetof(LinuxGuestThread, engine_state) == X86_THREAD_BLOCK_STATE, "thread block: state");
_Static_assert(offsetof(LinuxGuestThread, self) == X86_THREAD_BLOCK_SELF, "thread block: self");
_Static_assert(offsetof(LinuxGuestThread, tid) == 16, "thread block: tid (the signal shells)");
_Static_assert(offsetof(LinuxGuestThread, hybrid_r11) == 0x20, "thread block: hybrid_r11");
_Static_assert(offsetof(LinuxGuestThread, hybrid_target) == 0x38, "thread block: hybrid_target");
_Static_assert(offsetof(LinuxGuestThread, hybrid_rax) == 0x40, "thread block: hybrid_rax");
_Static_assert(offsetof(ucontext_t, uc_mcontext.gregs[REG_RIP]) == 168, "ucontext: REG_RIP");
_Static_assert(offsetof(ucontext_t, uc_mcontext.gregs[REG_ERR]) == 192, "ucontext: REG_ERR");
_Static_assert(offsetof(ucontext_t, uc_mcontext.gregs[REG_TRAPNO]) == 200, "ucontext: REG_TRAPNO");
_Static_assert((MM_ARENA_END >> 32) == 0x5000, "MM_ARENA_END >> 32");
_Static_assert(X86_NATIVE_FS_HOST == 0 && X86_NATIVE_FS_GUEST == 1 && X86_NATIVE_FS_SIGNAL == 2,
               "the signal shells' in_native_fs values");

enum {
    PAGE_BYTES = 4096,
    EXIT_WORKER_FAILURE = 125,
};

// The engine of one guest address space (LinuxEngine.open), and what this host keeps of it: the
// context of its X86ShadowHost.
struct LinuxEngineSpace {
    LinuxAddressSpace *space; // NULL while closed (LinuxEngine.close), until open hands it out again
    X86ShadowSpace *shadow; // the engine of `space`
    struct LinuxEngineSpace *next;
};

static struct {
    LinuxSyscallHandler handler;
    LinuxSafePoint safe_point;
    void (*sent_signal)(int signal, siginfo_t *info, void *context);
    X86InsnPolicy insn_policy;
    // --debug shadow-stats: the engine's statistics go to stderr when the guest calls exit_group.
    int print_stats;
    int trace_faults;
    int write_guest; // whether write_guest works here (write_guest_works)
    uint32_t has_fsgsbase; // kernel-enabled user-space WRFSBASE/RDFSBASE (AT_HWCAP2 bit 1)
    int hybrid_allowed;    // host CPUID passed the audited-ISA gate for --debug shadow-hybrid
    // The engines of the address spaces this process holds, in the order they were opened: only
    // ever added to.
    LinuxEngineSpace *spaces;
    // --debug window-variant: how translated code of a linear guest window finds its base
    // (arch/x86_64/window.h): the GS base (Linux's own), or as on Windows, where GS is the thread
    // block, its window word (X86_WINDOW_SLOT) or r15 (X86_WINDOW_REG).
    enum { VARIANT_GS, VARIANT_SLOT, VARIANT_REG } window_variant;
} engine;

// Whether a guest process of this host process runs guest code natively (--debug shadow-hybrid,
// no guest window): only then is a guest thread's GS its thread block, which the signal shells ask
// about a fault above the arena. Set once, never cleared; a fork's child has it.
unsigned char linux_hybrid_native_live __attribute__((visibility("hidden")));

// Whether `window`'s code finds the base in the thread block's window words (the slot and reg
// variants), whose GS base is then the thread block as without a window.
static int window_by_words(const GuestWindow *window) {
    return engine.window_variant != VARIANT_GS && guest_window_active(window) && !guest_window_chunked(window);
}

// Whether host address `address` is of `space`'s guest memory: [low, high) of its addresses, where
// its window (arch/window.h; none: at the same addresses) has them.
static int holds(const LinuxEngineSpace *space, uint64_t address) {
    const LinuxAddressSpace *own = __atomic_load_n(&space->space, __ATOMIC_ACQUIRE);
    if (!own) return 0;
    if (!guest_window_active(&own->window.view)) return address >= own->low && address < own->high;
    if (!guest_window_holds(&own->window.view, (uintptr_t)address)) return 0;
    uint64_t guest = guest_window_guest(&own->window.view, (uintptr_t)address);
    return guest >= own->low && guest < own->high;
}

// The space whose guest memory holds host address `address`, or NULL.
static LinuxEngineSpace *space_holding(uint64_t address) {
    for (LinuxEngineSpace *space = engine.spaces; space; space = space->next)
        if (holds(space, address)) return space;
    return NULL;
}

// The guest's address for host address `address` of `space`'s memory.
static uint64_t guest_of(const LinuxEngineSpace *space, uint64_t address) {
    return guest_window_guest(&space->space->window.view, address);
}

// The state of the thread that runs, for translated code of a guest window (x86_window_state_offset):
// its GS base is the window's.
static __thread X86ThreadState *window_state __attribute__((tls_model("initial-exec")));

// Each guest thread's translator state and the top of the host stack its engine code runs on. The
// state is first: the thread block's engine_state points to both.
typedef struct {
    _Alignas(16) X86ThreadState state;
    void *dispatch_top;
    LinuxGuestThread *thread; // whose state it is (shadow_kick_state)
    LinuxEngineSpace *space;  // the engine the thread runs in (LinuxEngine.attach)
    LinuxLazyRetry lazy_retry;
} ShadowThread;

static const LinuxEngineSpace *shadow_space_of(X86ThreadState *state) { return ((ShadowThread *)state)->space; }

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
// writes any more.
//
// The banks are added under banks.lock, into a released bank's record when there is one. The
// engine calls its host under its own lock, so finding a bank (bank_of) needs no other, and a
// bank's pages change only under that lock.

enum { BANK_PAGES = 64 * 1024 * 1024 / PAGE_BYTES, MAX_CODE_BANKS = 1024 };

typedef struct {
    unsigned char *exec, *write; // the bank, and the writable view of its code
    size_t size;                 // 0 once released
    int fd;                      // the memfd the write view maps
    dev_t fd_device;             // which memfd that is: a copy of the process may have closed fd
    ino_t fd_inode;
    unsigned generation;         // of `forks` when the write view became this process's own
    size_t mapped;               // bytes of code from the bank's start that are committed
    uint64_t own[BANK_PAGES / 64]; // the pages that run from the memfd of the write view
} CodeBank;

static struct {
    pthread_mutex_t lock;
    CodeBank *list[MAX_CODE_BANKS];
    size_t count;
} banks = {.lock = PTHREAD_MUTEX_INITIALIZER};

// Host forks so far, in this process and its parents: each makes every bank's memfd shared. It
// counts a fork before it happens, with the engine's lock held, so that no write of the engine
// reaches a memfd the other process runs.
static unsigned forks;

static void forking(void) { __atomic_add_fetch(&forks, 1, __ATOMIC_RELEASE); }

static unsigned fork_count(void) { return __atomic_load_n(&forks, __ATOMIC_ACQUIRE); }

static CodeBank *bank_of(const void *address) {
    size_t count = __atomic_load_n(&banks.count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i) {
        CodeBank *bank = banks.list[i];
        size_t size = __atomic_load_n(&bank->size, __ATOMIC_ACQUIRE); // 0: released
        if ((uintptr_t)address - (uintptr_t)bank->exec < size) return bank;
    }
    return NULL;
}

// A released bank's record, for a new bank, or NULL. Under banks.lock.
static CodeBank *released_bank(void) {
    for (size_t i = 0; i < banks.count; ++i)
        if (!__atomic_load_n(&banks.list[i]->size, __ATOMIC_RELAXED)) return banks.list[i];
    return NULL;
}

static _Noreturn void code_failure(const char *what) {
    fprintf(stderr, "vmia: code memory: %s: %s\n", what, strerror(errno));
    _exit(EXIT_WORKER_FAILURE);
}

// A new memfd for the bank, sparse (its pages take memory once written). 0, or -1.
static int code_memfd(CodeBank *bank) {
    int fd = memfd_create("vmia-code", MFD_CLOEXEC);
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
    // Code banks never go in the part of the guest's window that is the guest's alone: the guest
    // could map over them. Above it, the guest maps only where the worker has nothing
    // (MmSpace.shared_low).
    for (const LinuxEngineSpace *space = engine.spaces; address && space; space = space->next) {
        const LinuxAddressSpace *own = __atomic_load_n(&space->space, __ATOMIC_ACQUIRE);
        if (own && !guest_window_active(&own->window.view) && address + size > own->low && address < own->shared_low)
            return NULL;
    }
    if (size > (size_t)BANK_PAGES * PAGE_BYTES) return NULL;
    void *code = mmap((void *)address, size, PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (address ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (code == MAP_FAILED) return NULL;
    if (address && (uintptr_t)code != address) { // a kernel without MAP_FIXED_NOREPLACE
        munmap(code, size);
        return NULL;
    }
    CodeBank new = {.exec = code, .size = size, .fd = -1, .generation = fork_count()};
    void *write = MAP_FAILED;
    if (!code_memfd(&new)) write = mmap(NULL, size, PROT_NONE, MAP_SHARED, new.fd, 0);
    new.write = write;
    pthread_mutex_lock(&banks.lock);
    CodeBank *bank = NULL;
    if (write != MAP_FAILED) {
        bank = released_bank();
        if (!bank && banks.count < MAX_CODE_BANKS && (bank = malloc(sizeof(*bank)))) {
            __atomic_store_n(&banks.list[banks.count], bank, __ATOMIC_RELAXED);
            __atomic_store_n(&banks.count, banks.count + 1, __ATOMIC_RELEASE);
        }
    }
    if (bank) *bank = new;
    pthread_mutex_unlock(&banks.lock);
    if (bank) return code;
    if (write != MAP_FAILED) munmap(write, size);
    if (new.fd >= 0) close(new.fd);
    munmap(code, size);
    return NULL;
}

static void release_code(void *address, size_t size) {
    CodeBank *bank = bank_of(address);
    if (bank) {
        munmap(bank->write, size);
        close_memfd(bank);
        __atomic_store_n(&bank->size, 0, __ATOMIC_RELEASE);
    }
    munmap(address, size);
}

// The engine's tables are private anonymous memory: a host fork copies a page of them only once a
// process writes it, and dropping the pages empties them without that.
static void *allocate_tables(size_t size) {
    void *tables = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return tables == MAP_FAILED ? NULL : tables;
}

static void clear_tables(void *address, size_t size) {
    if (madvise(address, size, MADV_DONTNEED)) code_failure("cannot empty the engine's tables");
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

#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif

// Code the engine commits it is about to fill: each page would fault twice, once as the engine
// writes it (the write view) and once as a thread first runs it (where it runs, another mapping
// with page tables of its own). One request for each view takes the pages in at once. Only a
// speed-up: a kernel without MADV_POPULATE_* (before Linux 5.14) faults them in as before.
static void populate_code(CodeBank *bank, size_t offset, size_t size) {
    if (madvise(bank->write + offset, size, MADV_POPULATE_WRITE)) return;
    (void)madvise(bank->exec + offset, size, MADV_POPULATE_READ);
}

static int commit_code(void *address, size_t size, int cells) {
    if (cells) return mprotect(address, size, PROT_READ | PROT_WRITE) ? -1 : 0;
    CodeBank *bank = bank_of(address);
    if (!bank) return -1;
    make_own(bank);
    size_t offset = (size_t)((unsigned char *)address - bank->exec), end = offset + size;
    if (offset < bank->mapped) offset = bank->mapped;
    if (offset >= end) return 0;
    if (mprotect(bank->write + offset, end - offset, PROT_READ | PROT_WRITE) || map_runs(bank, offset, end - offset))
        return -1;
    for (size_t page = offset / PAGE_BYTES; page < end / PAGE_BYTES; ++page) set_own(bank, page);
    bank->mapped = end;
    populate_code(bank, offset, end - offset);
    return 0;
}

static unsigned char *shared_code(const void *address);

static unsigned char *writable_code(void *address, size_t size) {
    unsigned char *shared = shared_code(address);
    if (shared) return shared;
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

// ---- Shared banks (engine/shadow/x86_64.h, X86SharedBanks) -------------------------------------------
//
// The instance's processes share translations of code that is the same in all of them
// (refactor/27-shared-translations.md) in banks at the same address in each: the first worker makes
// them before it forks the zygote (linux_shadow_share_reserve), and every worker of the instance
// descends from it, a guest fork's child as one the zygote started. Each bank, in one reservation:
//
// - Its header: the process's own, a bank of its own for the code above (CodeBank), which the engine
//   commits as it starts, so that a fork makes it the child's own as any bank's code.
// - Its code: one memfd for all the banks (vmia-code), mapped shared and read-execute in full,
//   and once more shared and read-write in full where the engine writes it. A fork does not make it
//   the process's own: it is the instance's.
// - Its cells: a private, copy-on-write mapping of the template, another memfd (vmia-cells), whose
//   pages the engine fills with empty cells as it hands them out: a cell is the template's until the
//   process writes it, and the template's again once the engine gives its page back (reset_cells).
//
// They are reserved at the end of the guest's arena, where the engine opens its own banks for the
// guest's libraries and its interpreter (allocate_bank): within reach of their code and of every
// other bank. A program image at MM_ARENA_PROGRAMS is far from any bank, shared or not: the part of
// the window around it is the guest's alone (MmSpace.shared_low).

enum { SHARED_BANKS = 8, SHARED_PLACES = 64, SHARED_VIEWS = 128 };

// The banks mapped again for another engine of this process (X86SharedBanks.view): a guest window's
// process other than the first one this process runs (refactor/22-single-process.md, section 15).
// Each, in one reservation as the banks at `base`: headers of its own (CodeBank, as there), the code
// memfd mapped read-execute, and a private mapping of the cells' template. An engine keeps its view
// for as long as the process lives, as it keeps its own banks' reservations (shadow_close), and so
// does a closed engine that open hands out again.
typedef struct {
    unsigned char *base;
    X86SharedBanks banks;
} SharedView;

static struct {
    unsigned char *base; // NULL: none
    size_t count;
    unsigned char *code, *cells; // the writable views of the banks' code and of the cells' template
    int code_fd, cells_fd;       // their memfds, which views map
    SharedView views[SHARED_VIEWS];
    size_t view_count; // stored with views_lock held, read without it (shared_offset)
    pthread_mutex_t views_lock;
    uint64_t token;              // drawn as they were made (X86SharedBanks.token)
    X86SharedBanks banks;        // for the engine (shared_banks_start)
    int ready, taken;            // banks is set; an engine has them (shared_banks_take)
    KernelCodeShare *area;
    KernelProcessTable *processes;
    struct Instance *instance;
    // The file this instance's shared translations are kept in for later ones (refactor/30), as
    // messages name it; how many entries it gave the index; what made it (share_cache.h,
    // ShadowCacheBanks.build).
    char cache[4096];
    int keeping; // the broker has the file's name: the first process keeps what it has when it ends
    long loaded;
    uint64_t build[4];
} shared = {.code_fd = -1, .cells_fd = -1, .views_lock = PTHREAD_MUTEX_INITIALIZER};

// Where `address` is in the shared banks, at base or in a view: 0, with its offset from the banks'
// start in *offset, or -1 when it is in none.
static int shared_offset(uintptr_t address, size_t *offset) {
    size_t size = shared.count * X86_SHARED_BANK_BYTES;
    if (!shared.base) return -1;
    if (address - (uintptr_t)shared.base < size) {
        *offset = address - (uintptr_t)shared.base;
        return 0;
    }
    size_t views = __atomic_load_n(&shared.view_count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < views; ++i)
        if (address - (uintptr_t)shared.views[i].base < size) {
            *offset = address - (uintptr_t)shared.views[i].base;
            return 0;
        }
    return -1;
}

// The writable view of shared code at `address`, NULL when it is not in a shared bank's code.
static unsigned char *shared_code(const void *address) {
    size_t offset;
    if (shared_offset((uintptr_t)address, &offset)) return NULL;
    size_t in_bank = offset % X86_SHARED_BANK_BYTES;
    return in_bank >= X86_SHARED_HEADER_BYTES && in_bank < X86_SHARED_CODE_END ? shared.code + offset : NULL;
}

static unsigned char *shared_cells_template(uintptr_t address, size_t size) {
    (void)size;
    size_t offset;
    return shared_offset(address, &offset) ? NULL : shared.cells + offset;
}

static int shared_reset_cells(uintptr_t address, size_t size) {
    if (madvise((void *)address, size, MADV_DONTNEED)) code_failure("cannot empty shared cells");
    return 0;
}

// As populate_code: the engine writes the pages through the writable view, and this process runs
// them where they are; another process that runs them later takes each page in once.
// Only a speed-up: the pages are there either way.
static int shared_prepare_code(uintptr_t address, size_t size) {
    size_t offset;
    if (!shared_offset(address, &offset) && !madvise(shared.code + offset, size, MADV_POPULATE_WRITE))
        (void)madvise((void *)address, size, MADV_POPULATE_READ);
    return 0;
}

// Pages of cells this process wrote are its own (anonymous) copies of the template's, which
// /proc/self/pagemap tells from the template's own pages (a file's) and from pages never touched.
static int shared_written_cells(uintptr_t address, size_t pages, unsigned char *written) {
    enum { PRESENT = 63, SWAPPED = 62, FILE_OR_SHARED = 61, BATCH = 512 };
    int error = 0;
    uint64_t entries[BATCH];
    for (size_t done = 0; done < pages && !error;) {
        size_t count = pages - done < BATCH ? pages - done : BATCH;
        error = linux_memory_pagemap(address / PAGE_BYTES + done, count, entries) != 0;
        for (size_t i = 0; i < count && !error; ++i) {
            uint64_t e = entries[i];
            written[done + i] = (e >> SWAPPED & 1) || ((e >> PRESENT & 1) && !(e >> FILE_OR_SHARED & 1));
        }
        done += count;
    }
    return error ? -1 : 0;
}

static int shared_image_identity(uint64_t slot, uint64_t generation, uint64_t identity[7], int *persistent) {
    KernelImageKey key;
    if (kernel_image_identity(shared.instance, slot, generation, &key, persistent)) return -1;
    const uint64_t words[7] = {key.dev, key.ino, key.size, (uint64_t)key.mtime_sec, (uint64_t)key.mtime_nsec,
                               (uint64_t)key.ctime_sec, (uint64_t)key.ctime_nsec};
    memcpy(identity, words, sizeof(words));
    return 0;
}

static void shared_lock(void) { kernel_ptable_lock_word(shared.processes, &shared.area->lock); }
static int shared_try_lock(void) { return kernel_ptable_try_lock_word(shared.processes, &shared.area->lock); }
static void shared_unlock(void) { kernel_ptable_unlock_word(&shared.area->lock); }

// A memfd of `size` bytes, sparse. -1 when there is none.
static int sparse_memfd(const char *name, size_t size) {
    int fd = memfd_create(name, MFD_CLOEXEC);
    if (fd >= 0 && ftruncate(fd, (off_t)size)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

// ---- Kept for later instances (refactor/30-persistent-translations.md) ------------------------------

static uint64_t fnv1a(uint64_t hash, const void *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) hash = (hash ^ ((const unsigned char *)bytes)[i]) * UINT64_C(0x100000001b3);
    return hash;
}

// The worker's build, as its executable's identity says: any build, or another copy, is another.
static int worker_build(uint64_t build[4]) {
    struct stat self;
    if (stat("/proc/self/exe", &self)) return -1;
    build[0] = (uint64_t)self.st_dev;
    build[1] = (uint64_t)self.st_ino;
    build[2] = (uint64_t)self.st_size;
    build[3] = (uint64_t)self.st_ctim.tv_sec * 1000000000 + (uint64_t)self.st_ctim.tv_nsec;
    return 0;
}

static int read_all(void *context, void *to, size_t size) {
    int fd = *(const int *)context;
    for (size_t done = 0; done < size;) {
        ssize_t got = read(fd, (unsigned char *)to + done, size - done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        done += (size_t)got;
    }
    return 0;
}

static int write_all(void *context, const void *from, size_t size) {
    int fd = *(const int *)context;
    for (size_t done = 0; done < size;) {
        ssize_t put = write(fd, (const unsigned char *)from + done, size - done);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return -1;
        done += (size_t)put;
    }
    return 0;
}

static void no_lock(void) {}

static ShadowCacheBanks cache_banks(void *area, void (*lock)(void), void (*unlock)(void)) {
    // The x86-64 engine's layout of a shared bank (engine/shadow/x86_64.c, share_layout), and the
    // empty block header its cells hold the address of (X86_BANK_EMPTY_HEADER: the stubs, then the
    // table's address).
    ShadowCacheBanks banks = {
        .base = (uintptr_t)shared.base, .count = shared.count,
        .layout = {.code_end = X86_SHARED_CODE_END, .cell_bytes = X86_SHARED_CELL_BYTES},
        .empty_cell = X86_SHADOW_EMPTY_HEADER,
        .code = shared.code, .cells = shared.cells, .area = area, .lock = lock, .unlock = unlock,
    };
    memcpy(banks.build, shared.build, sizeof(banks.build));
    return banks;
}

// The instance's first worker, before anything runs: the file for `program` names this instance's
// file, and what it holds goes into the banks and `area`. The broker opens it (host/linux/broker.h,
// linux_broker_cache): the worker names no path in the state directory.
static void cache_load(const char *program, const LinuxShadowShare *settings, KernelCodeShareArea *area) {
    if (!program || !area || !settings->cache_directory || worker_build(shared.build)) return;
    const char *root = settings->root;
    uint64_t name = fnv1a(UINT64_C(0xcbf29ce484222325), shared.build, sizeof(shared.build));
    name = fnv1a(name, &shared.base, sizeof(shared.base));
    name = fnv1a(name, program, strlen(program) + 1);
    if (root) name = fnv1a(name, root, strlen(root) + 1);
    char file[32];
    snprintf(file, sizeof(file), "%016llx", (unsigned long long)name);
    int fd = linux_broker_cache(LINUX_BROKER_CACHE_OPEN, LINUX_BROKER_CACHE_X86_64_GUESTS, file);
    if (fd < 0 && errno != ENOENT) return; // nothing kept either
    shared.keeping = 1;
    snprintf(shared.cache, sizeof(shared.cache), "%s/%s", settings->cache_directory, file); // for messages
    if (fd < 0) return;
    struct stat status;
    if (!fstat(fd, &status)) {
        ShadowCacheBanks banks = cache_banks(area->bytes, no_lock, no_lock);
        shared.loaded = shadow_cache_load(&banks, read_all, &fd, (uint64_t)status.st_size);
        linux_broker_cache(shared.loaded >= 0 ? LINUX_BROKER_CACHE_TAKEN : LINUX_BROKER_CACHE_REFUSED, LINUX_BROKER_CACHE_X86_64_GUESTS, NULL);
        if (debug_option("shadow-trace"))
            fprintf(stderr, "vmia-x86-shadow: %ld kept translations taken from %s\n", shared.loaded, shared.cache);
    }
    close(fd);
    if (shared.loaded < 0) shared.loaded = 0;
}

void linux_shadow_share_keep(void) {
    if (!shared.base || !shared.area || !shared.keeping) return;
    shared.keeping = 0; // once
    // No more than any budget of the directory: the broker holds the directory to its own
    // (core/util/cache_budget.h), and drops this file if it alone is larger.
    const char *setting = debug_option("translation-cache-limit");
    uint64_t limit = setting ? strtoull(setting, NULL, 0) : CACHE_BUDGET_MOST;
    // A new file, which the broker puts in the old one's place (linux_broker_cache).
    int fd = linux_broker_cache(LINUX_BROKER_CACHE_WRITE, LINUX_BROKER_CACHE_X86_64_GUESTS, NULL);
    ShadowCacheSaved saved = SHADOW_CACHE_FAILED;
    if (fd >= 0) {
        ShadowCacheBanks banks = cache_banks(shared.banks.area, shared_lock, shared_unlock);
        saved = shadow_cache_save(&banks, shared.loaded, limit, write_all, &fd);
        close(fd);
    }
    LinuxBrokerCache step = saved == SHADOW_CACHE_SAVED ? LINUX_BROKER_CACHE_KEEP
                            : saved == SHADOW_CACHE_TOO_LARGE ? LINUX_BROKER_CACHE_DROP : LINUX_BROKER_CACHE_DISCARD;
    if (linux_broker_cache(step, LINUX_BROKER_CACHE_X86_64_GUESTS, NULL) && saved == SHADOW_CACHE_SAVED)
        saved = errno == EFBIG ? SHADOW_CACHE_TOO_LARGE : SHADOW_CACHE_FAILED;
    if (debug_option("shadow-trace"))
        fprintf(stderr, "vmia-x86-shadow: translations kept in %s: %s\n", shared.cache,
                saved == SHADOW_CACHE_SAVED ? "saved" : saved == SHADOW_CACHE_UNCHANGED ? "nothing new"
                                         : saved == SHADOW_CACHE_TOO_LARGE ? "too large, dropped" : "failed");
}

// X86ShadowHost.report_id: the host process's id names the engine's reports.
static long report_id(void) { return (long)getpid(); }

const DebugOptionInfo linux_shadow_debug_options[] = {
    {"shadow-stats", NULL, "print the engine's counters when a process ends"},
    {"shadow-trace", NULL, "report what the engine translates, shares and keeps"},
    {"shadow-perfmap", NULL, "write /tmp/perf-PID.map for perf to name translated code"},
    {"shadow-no-share", NULL, "the instance's processes share no translations, and keep none"},
    {"no-translation-cache", NULL, "take and keep no translations between instances"},
    {"translation-cache-limit", "BYTES", "the most the kept translations of all programs may take (default: from the disk's room)"},
    {"window-variant", "gs|slot|reg", "with a linear --debug window: how translated code finds its base"},
    {"shadow-hybrid", NULL, "experimental: run baseline-clean pages natively via 3-insn seccomp-bpf + NX fallback"},
    {NULL, NULL, NULL},
};

// Maps the code and cells of `count` shared banks in the reservation at `base` from the memfds
// `code` and `cells`: 0, or -1.
static int map_banks(unsigned char *base, size_t count, int code, int cells) {
    for (size_t i = 0; i < count; ++i) {
        size_t bank = i * X86_SHARED_BANK_BYTES, at = bank + X86_SHARED_HEADER_BYTES;
        size_t cells_at = bank + X86_SHARED_BANK_BYTES - X86_SHARED_CELL_BYTES;
        if (mmap(base + at, X86_SHARED_CODE_END - X86_SHARED_HEADER_BYTES, PROT_READ | PROT_EXEC,
                 MAP_SHARED | MAP_FIXED, code, (off_t)at) == MAP_FAILED ||
            mmap(base + cells_at, X86_SHARED_CELL_BYTES, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, cells, (off_t)cells_at) == MAP_FAILED)
            return -1;
    }
    return 0;
}

static void perf_map_open(void); // --debug shadow-perfmap, below

void linux_shadow_share_reserve(const char *program, const LinuxShadowShare *settings, KernelCodeShareArea *area) {
    if (debug_option("shadow-perfmap")) perf_map_open(); // before the cage, which opens no path
    if (debug_option("shadow-no-share")) return;
    size_t count = SHARED_BANKS, size = count * X86_SHARED_BANK_BYTES;
    unsigned char *base = NULL;
    for (size_t place = 0; place < SHARED_PLACES && !base; ++place) {
        void *want = (void *)(uintptr_t)(MM_ARENA_END + place * X86_SHARED_BANK_BYTES);
        void *got = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (got == want) base = got;
        else if (got != MAP_FAILED) munmap(got, size); // a kernel without MAP_FIXED_NOREPLACE
    }
    if (!base) return;
    int code = sparse_memfd("vmia-code", size), cells = sparse_memfd("vmia-cells", size);
    void *code_view = code < 0 ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, code, 0);
    void *cells_view = cells < 0 ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, cells, 0);
    int failed = code_view == MAP_FAILED || cells_view == MAP_FAILED || map_banks(base, count, code, cells);
    if (failed) {
        if (code >= 0) close(code);
        if (cells >= 0) close(cells);
        if (code_view != MAP_FAILED) munmap(code_view, size);
        if (cells_view != MAP_FAILED) munmap(cells_view, size);
        munmap(base, size);
        return;
    }
    // Kept for views (shared_view_make), and with them by every worker a host fork makes.
    shared.code_fd = code;
    shared.cells_fd = cells;
    shared.base = base;
    shared.count = count;
    // Inherited by every worker that has these banks, and by no other.
    if (getrandom(&shared.token, sizeof(shared.token), 0) != (ssize_t)sizeof(shared.token) || !shared.token)
        shared.token = (uint64_t)(uintptr_t)base ^ (uint64_t)getpid() << 32 ^ (uint64_t)time(NULL);
    shared.code = code_view;
    shared.cells = cells_view;
    cache_load(program, settings, area);
}

// The shared banks' headers, each a bank of this process's own (above), and the banks for the
// engines (shared_banks_take). None when the process has no shared banks, or no instance memory to
// share them through.
// The headers of the shared banks at `base`, each a bank of this process's own (CodeBank): 0, or -1
// (the headers made so far stay, unused).
static int shared_headers(unsigned char *base) {
    for (size_t i = 0; i < shared.count; ++i) {
        CodeBank header = {.exec = base + i * X86_SHARED_BANK_BYTES, .size = X86_SHARED_HEADER_BYTES, .fd = -1,
                           .generation = fork_count()};
        void *write = code_memfd(&header) ? MAP_FAILED : mmap(NULL, header.size, PROT_NONE, MAP_SHARED, header.fd, 0);
        pthread_mutex_lock(&banks.lock);
        CodeBank *bank = write == MAP_FAILED || banks.count == MAX_CODE_BANKS ? NULL : malloc(sizeof(*bank));
        if (bank) {
            header.write = write;
            *bank = header;
            __atomic_store_n(&banks.list[banks.count], bank, __ATOMIC_RELAXED);
            __atomic_store_n(&banks.count, banks.count + 1, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&banks.lock);
        if (!bank) {
            if (write != MAP_FAILED) munmap(write, header.size);
            if (header.fd >= 0) close(header.fd);
            return -1;
        }
    }
    return 0;
}

static void shared_banks_start(const LinuxEngineConfig *config) {
    if (!shared.base || !config->code_share || !config->code_share_area || !config->processes) return;
    if (shared_headers(shared.base)) return;
    shared.area = config->code_share;
    shared.processes = config->processes;
    shared.instance = config->instance;
    shared.banks = (X86SharedBanks){
        .base = (uintptr_t)shared.base, .count = shared.count, .token = shared.token,
        .area = config->code_share_area->bytes, .area_bytes = sizeof(config->code_share_area->bytes),
        .lock = shared_lock, .try_lock = shared_try_lock, .unlock = shared_unlock,
        .cells_template = shared_cells_template, .reset_cells = shared_reset_cells,
        .prepare_code = shared_prepare_code, .written_cells = shared_written_cells,
        .image_identity = shared_image_identity,
    };
    shared.ready = 1;
}

// A new view of the shared banks (SharedView), NULL when there is none: right after the banks at base
// (or after the views there already), where it can, within reach of the code and banks near them.
static const X86SharedBanks *shared_view_make(void) {
    size_t size = shared.count * X86_SHARED_BANK_BYTES;
    pthread_mutex_lock(&shared.views_lock);
    const X86SharedBanks *made = NULL;
    size_t number = shared.view_count;
    unsigned char *base = NULL;
    for (size_t place = 1; number < SHARED_VIEWS && place <= SHARED_PLACES && !base; ++place) {
        void *want = shared.base + (number + place) * size;
        void *got = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (got == want) base = got;
        else if (got != MAP_FAILED) munmap(got, size); // a kernel without MAP_FIXED_NOREPLACE
    }
    if (number < SHARED_VIEWS && !base) {
        void *got = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (got != MAP_FAILED) base = got;
    }
    if (base && (map_banks(base, shared.count, shared.code_fd, shared.cells_fd) || shared_headers(base))) {
        munmap(base, size); // the headers made, if any, stay listed, and are never found again
        base = NULL;
    }
    if (base) {
        SharedView *view = &shared.views[number];
        view->base = base;
        view->banks = shared.banks;
        view->banks.view = (uintptr_t)base;
        __atomic_store_n(&shared.view_count, number + 1, __ATOMIC_RELEASE);
        made = &view->banks;
    }
    pthread_mutex_unlock(&shared.views_lock);
    return made;
}

// The shared banks for the engine of an address space this process opens (LinuxEngine.open): those at
// base for the first, whose headers are there; any other a view of its own when it is a guest
// window's (only code of one runs in a view, X86SharedBanks.view), NULL otherwise.
static const X86SharedBanks *shared_banks_take(const LinuxAddressSpace *space) {
    if (!shared.ready) return NULL;
    if (!__atomic_exchange_n(&shared.taken, 1, __ATOMIC_ACQ_REL)) return &shared.banks;
    if (!guest_window_active(&space->window.view) || shared.code_fd < 0) return NULL;
    return shared_view_make();
}

static int protect_page(void *context, uint64_t page, int writable) {
    const LinuxEngineSpace *space = context;
    // The page keeps its guest permissions apart from write; guest pages are never host-executable
    // (host/linux/memory.c).
    void *host = (void *)guest_window_host(&space->space->window.view, page);
    return mprotect(host, PAGE_BYTES, PROT_READ | (writable ? PROT_WRITE : 0)) ? -1 : 0;
}

static int protect_exec(void *context, uint64_t page, int executable) {
    const LinuxEngineSpace *space = context;
    void *host = (void *)guest_window_host(&space->space->window.view, page);
    return mprotect(host, PAGE_BYTES, PROT_READ | (executable ? PROT_EXEC : 0)) ? -1 : 0;
}

// The view of guest memory the engine replays stores to watched pages through
// (X86ShadowHost.write_guest): /proc/self/mem, whose writes reach pages this process mapped
// read-only (the kernel's FOLL_FORCE), without a protection change. Opened again in a forked
// child, whose own memory the parent's file does not show. The engine calls write_guest with its
// lock held, which a fork holds too (shadow_init). A single aligned write of up to 8 bytes was
// not seen torn by a concurrent reader (refactor/perf-shadow.md, "JIT"), though the kernel does not
// promise it.
static struct {
    int fd;
    pid_t pid;
} self_mem = {-1, 0};

static int open_self_mem(void) {
    if (linux_broker_is_caged()) return -1;
    if (self_mem.fd >= 0) close(self_mem.fd);
    self_mem.fd = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
    self_mem.pid = getpid();
    return self_mem.fd >= 0 ? 0 : -1;
}

static int write_guest(void *context, uint64_t address, const void *bytes, size_t size) {
    const LinuxEngineSpace *space = context; // NULL: a host address (write_guest_works)
    if (space) address = guest_window_host(&space->space->window.view, address);
    if (self_mem.pid != getpid() && open_self_mem()) return -1;
    return pwrite(self_mem.fd, bytes, size, (off_t)address) == (ssize_t)size ? 0 : -1;
}

// Whether write_guest writes a read-only page here: some kernels refuse /proc/self/mem's writes
// (proc_mem.force_override=never), and some environments have no /proc.
static int write_guest_works(void) {
    unsigned char *page = mmap(NULL, PAGE_BYTES, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return 0;
    const uint64_t probe = 0x0123456789abcdefu;
    uint64_t seen = 0;
    int works = !open_self_mem() && !write_guest(NULL, (uintptr_t)page + 8, &probe, sizeof(probe));
    if (works) memcpy(&seen, page + 8, sizeof(seen));
    munmap(page, PAGE_BYTES);
    return works && seen == probe;
}

static _Noreturn void fault(void *context, uint64_t guest_rip, X86ShadowFault kind) {
    (void)context;
    if (engine.trace_faults)
        fprintf(stderr, "vmia-x86-shadow: fatal translation fault kind=%d rip=%#llx\n",
                (int)kind, (unsigned long long)guest_rip);
    if (kind == X86_SHADOW_FAULT_INTERNAL) _exit(EXIT_WORKER_FAILURE);
    // There is no guest handler to run: the process ends with the signal, as on Linux.
    int signal_number = kind == X86_SHADOW_FAULT_ILLEGAL ? SIGILL : SIGSEGV;
    (void)signal(signal_number, SIG_DFL);
    linux_signal_self(signal_number);
    _exit(128 + signal_number);
}

// The engine reads guest memory under the address space's lock, which a thread inside a system call
// holds already when its class took it (core/event/kernel_lock.h): the engine's own lock on a
// fork (pthread_atfork, below) and code invalidated by a change to the address space. Taking it
// again there would be a read lock of a lock the thread holds for writing, or one taken after
// `files`, which stands in for it (KERNEL_HELD_MEMORY), out of order. Whether the thread
// holds it does not change between a lock and its unlock.
static int holds_memory(void) {
    const KernelTask *task = kernel_current;
    return task && (task->locks_held & KERNEL_HELD_MEMORY);
}

static void lock_memory(void *context) {
    if (!holds_memory()) linux_memory_read_lock(((LinuxEngineSpace *)context)->space);
}

static void unlock_memory(void *context) {
    if (!holds_memory()) linux_memory_read_unlock(((LinuxEngineSpace *)context)->space);
}

// X86ShadowHost.try_lock_memory, for a write fault and the diverter: the read side, if no thread
// holds or awaits the write side; nothing to take where the thread holds the address space.
static int try_lock_memory(void *context) {
    return holds_memory() || linux_memory_try_read_lock(((LinuxEngineSpace *)context)->space);
}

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

void linux_hybrid_on_fault_c(int signal, siginfo_t *info, void *context) __attribute__((visibility("hidden")));
void linux_hybrid_on_sigsys_c(int signal, siginfo_t *info, void *context) __attribute__((visibility("hidden")));
void linux_hybrid_enter_native_fsgsbase(void) __attribute__((visibility("hidden")));
void linux_hybrid_enter_native_syscall(void) __attribute__((visibility("hidden")));
void linux_hybrid_on_fault_asm(int signal, siginfo_t *info, void *context) __attribute__((visibility("hidden")));
void linux_hybrid_on_sigsys_asm(int signal, siginfo_t *info, void *context) __attribute__((visibility("hidden")));
void linux_hybrid_signals_catch_asm(int signal, siginfo_t *info, void *context) __attribute__((visibility("hidden")));

__asm__(
    ".pushsection .text\n"
    ".p2align 4\n"
    ".globl linux_hybrid_enter_native_fsgsbase\n"
    ".type linux_hybrid_enter_native_fsgsbase, @function\n"
    "linux_hybrid_enter_native_fsgsbase:\n"
    "    mov %r11, %gs:0x38\n"
    "    mov %rax, %gs:0x40\n"
    "    mov %gs:0x28, %rax\n"
    "    mov 0(%rax), %r11\n"
    "    movl $1, 3496(%rax)\n"
    "linux_hybrid_fs_window_start:\n"
    "    wrfsbase %r11\n"
    "    mov %gs:0x20, %r11\n"
    "    mov %gs:0x40, %rax\n"
    "    jmp *%gs:0x38\n"
    "\n"
    ".p2align 4\n"
    ".globl linux_hybrid_enter_native_syscall\n"
    ".type linux_hybrid_enter_native_syscall, @function\n"
    "linux_hybrid_enter_native_syscall:\n"
    "    mov %r11, %gs:0x38\n"
    "    mov %rax, %gs:0x40\n"
    "    mov %gs:0x28, %rax\n"
    "    mov %rcx, 3504(%rax)\n"
    "    mov %rdi, 3512(%rax)\n"
    "    mov %rsi, 3520(%rax)\n"
    "    mov 0(%rax), %rsi\n"
    "    mov $0x1002, %edi\n"
    "    movl $1, 3496(%rax)\n"
    "    mov $158, %eax\n"
    "    syscall\n"
    "    mov %gs:0x28, %rax\n"
    "    mov 3504(%rax), %rcx\n"
    "    mov 3512(%rax), %rdi\n"
    "    mov 3520(%rax), %rsi\n"
    "    mov %gs:0x20, %r11\n"
    "    mov %gs:0x40, %rax\n"
    "    jmp *%gs:0x38\n"
    "\n"
    ".p2align 4\n"
    "linux_hybrid_sig_return_native:\n"
    "    movl $1, 3496(%r12)\n"
    "    mov 0(%r12), %rsi\n"
    "    cmpl $0, 3500(%r12)\n"
    "    je 1f\n"
    "    wrfsbase %rsi\n"
    "    jmp 2f\n"
    "1:\n"
    "    mov $158, %eax\n"
    "    mov $0x1002, %edi\n"
    "    syscall\n"
    "2:\n"
    "    pop %r13\n"
    "    pop %r12\n"
    "    pop %rbx\n"
    "    ret\n"
    "linux_hybrid_fs_window_end:\n"
    "\n"
        ".macro linux_hybrid_sig_shell name, target\n"
    ".p2align 4\n"
    ".globl \\name\n"
    ".type \\name, @function\n"
    "\\name:\n"
    "    mov 168(%rdx), %r10\n"
    "    mov %r10, %rax\n"
    "    shr $32, %rax\n"
    "    cmp $0x5000, %rax\n"
    "    jb 1f\n"
    "    lea linux_hybrid_fs_window_start(%rip), %rax\n"
    "    sub %rax, %r10\n"
    "    cmp $(linux_hybrid_fs_window_end - linux_hybrid_fs_window_start), %r10\n"
    "    jb 1f\n"
    // The worker's own code, unless native guest code jumped here, which is where an instruction
    // fetch faults: guest memory above the arena (a guest's MAP_FIXED). Only where guest code runs
    // natively at all (linux_hybrid_native_live), a SIGSEGV of a #PF (trap 14) whose error code has
    // instruction fetch (16) asks which thread it is: a guest thread's GS is its thread block,
    // whose tid is the host thread's own. A thread the worker started from a guest thread has
    // that thread's GS (clone copies it) but another tid; any other thread's GS is 0.
    // arch_prctl(ARCH_GET_GS) and gettid: two calls, beside a fault that is rare.
    "    cmpb $0, linux_hybrid_native_live(%rip)\n"
    "    je \\target\n"
    "    cmp $11, %edi\n"
    "    jne \\target\n"
    "    cmpq $14, 200(%rdx)\n"
    "    jne \\target\n"
    "    testb $0x10, 192(%rdx)\n"
    "    jz \\target\n"
    "    push %rdi\n"
    "    push %rsi\n"
    "    push %rdx\n"
    "    push $0\n"
    "    mov $158, %eax\n"
    "    mov $0x1004, %edi\n"
    "    mov %rsp, %rsi\n"
    "    syscall\n"
    "    mov $186, %eax\n"
    "    syscall\n"
    "    pop %r10\n"
    "    pop %rdx\n"
    "    pop %rsi\n"
    "    pop %rdi\n"
    "    test %r10, %r10\n"
    "    jz \\target\n"
    "    cmp 16(%r10), %eax\n"
    "    jne \\target\n"
    "1:\n"
    "    push %rbx\n"
    "    push %r12\n"
    "    push %r13\n"
    "    mov %rdx, %rbx\n"
    "    mov %gs:0x28, %r12\n"
    "    test %r12, %r12\n"
    "    jz 2f\n"
    "    cmpl $0, 3496(%r12)\n"
    "    je 2f\n"
    // FS is the guest's: the worker's again for the handler. The handler sees 2 in in_native_fs
    // where the signal interrupted native guest code (wherever its PC is: an instruction fetch's
    // is the target's), and 0 in the window, the worker's own way in and out; r13 keeps the PC,
    // which the handler leaves as it is to have the instruction go again.
    "    mov 168(%rbx), %r13\n"
    "    mov %r13, %r10\n"
    "    lea linux_hybrid_fs_window_start(%rip), %rax\n"
    "    sub %rax, %r10\n"
    "    cmp $(linux_hybrid_fs_window_end - linux_hybrid_fs_window_start), %r10\n"
    "    jb 11f\n"
    "    movl $2, 3496(%r12)\n"
    "    jmp 12f\n"
    "11:\n"
    "    movl $0, 3496(%r12)\n"
    "12:\n"
    "    mov 3488(%r12), %rax\n"
    "    cmpl $0, 3500(%r12)\n"
    "    je 10f\n"
    "    wrfsbase %rax\n"
    "    jmp 2f\n"
    "10:\n"
    "    push %rdi\n"
    "    push %rsi\n"
    "    mov %rax, %rsi\n"
    "    mov $158, %eax\n"
    "    mov $0x1002, %edi\n"
    "    syscall\n"
    "    pop %rsi\n"
    "    pop %rdi\n"
    "    mov %rbx, %rdx\n"
    "2:\n"
    "    call \\target\n"
    "    test %r12, %r12\n"
    "    jz 3f\n"
    "    mov 168(%rbx), %r10\n"
    "    mov %r10, %rax\n"
    "    shr $32, %rax\n"
    "    cmp $0x5000, %rax\n"
    "    jb linux_hybrid_sig_return_native\n"
    "    lea linux_hybrid_fs_window_start(%rip), %rax\n"
    "    sub %rax, %r10\n"
    "    cmp $(linux_hybrid_fs_window_end - linux_hybrid_fs_window_start), %r10\n"
    "    jb linux_hybrid_sig_return_native\n"
    // Above the arena: native again only where the signal took native code and the handler
    // retries its instruction (a page made, a lazy snapshot's page brought in, a watched write).
    "    cmpl $2, 3496(%r12)\n"
    "    jne 4f\n"
    "    cmp %r13, 168(%rbx)\n"
    "    je linux_hybrid_sig_return_native\n"
    "4:\n"
    "    movl $0, 3496(%r12)\n"
    "3:\n"
    "    pop %r13\n"
    "    pop %r12\n"
    "    pop %rbx\n"
    "    ret\n"
    ".endm\n"
    "linux_hybrid_sig_shell linux_hybrid_on_fault_asm, linux_hybrid_on_fault_c\n"
    "linux_hybrid_sig_shell linux_hybrid_on_sigsys_asm, linux_hybrid_on_sigsys_c\n"
    "linux_hybrid_sig_shell linux_hybrid_signals_catch_asm, linux_signals_catch\n"
    ".popsection\n"
);

// The kernel's XSAVE of a signal frame drops an AMD CPU's x87 pointers, and sigreturn loads the
// frame's: a guest of AMD's gets them back where it goes on, whatever the signal (a write watch, a
// page made, a system call caught, a kick or a guest's signal: LinuxEngine.signal_frame).
static void shadow_signal_frame(LinuxGuestThread *thread, void *context) {
    x86_resume_x87_pointers(thread_state(thread), ((ucontext_t *)context)->uc_mcontext.fpregs);
}

void linux_hybrid_on_fault_c(int signal, siginfo_t *info, void *context) {
    enum { RFLAGS_TF = 0x100, RFLAGS_AC = 0x40000 };
    shadow_signal_frame(linux_thread_current(), context);
    // A page of a chunked window's tables that translated code reads first: made, and the read goes
    // again (arch/window.h).
    // Translated code reads its own window's tables: the faulting thread's space's. (Another
    // process's space may be closing meanwhile, its address space going.)
    if (signal == SIGSEGV) {
        X86ThreadState *own = thread_state(linux_thread_current());
        LinuxEngineSpace *eng = own ? (LinuxEngineSpace *)((ShadowThread *)own)->space : NULL;
        LinuxAddressSpace *space = eng ? eng->space : NULL;
        if (space && guest_window_table_fault(&space->window, (uintptr_t)info->si_addr)) return;
        if (space && space->memory.lazy && info->si_code == SEGV_ACCERR &&
            holds(eng, (uintptr_t)info->si_addr) &&
            linux_snapshot_lazy_fault(space->memory.lazy->host, guest_of(eng, (uintptr_t)info->si_addr),
                                      &((ShadowThread *)own)->lazy_retry) == 1)
            return;
    }
    if (signal == SIGSEGV && info->si_code == SEGV_ACCERR) {
        // Experimental (--debug shadow-hybrid): instruction fetch on an NX guest shadow page
        // from native code (PF_INSTR = 0x10). Enter the shadow translation directly. The target
        // may be above the arena (guest memory at an address of its own), where the signal shell
        // left 2 in in_native_fs for a thread it took from native code.
        const ucontext_t *uc = context;
        uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
        uintptr_t faddr = (uintptr_t)info->si_addr;
        X86ThreadState *from = thread_state(linux_thread_current());
        int from_native = from && from->in_native_fs == X86_NATIVE_FS_SIGNAL;
        if ((uc->uc_mcontext.gregs[REG_ERR] & 0x10) && (rip < MM_ARENA_END || from_native) && faddr - rip < 16) {
            X86ThreadState *own = from;
            LinuxEngineSpace *eng = own ? (LinuxEngineSpace *)((ShadowThread *)own)->space : NULL;
            uint64_t rsp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
            uintptr_t pc = eng ? x86_shadow_hybrid_enter(eng->shadow, own, (uint64_t)rip, (uint64_t)faddr, rsp) : 0;
            if (pc) {
                ((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP] = (greg_t)pc;
                return;
            }
        }
        // A write watch: the engine did the store (the thread goes on after it), or the write is
        // retried on a writable page.
        GuestContext regs;
        host_registers(&regs, context);
        fpregset_t fp = ((const ucontext_t *)context)->uc_mcontext.fpregs;
        const unsigned char(*xmm)[16] = fp ? (const unsigned char(*)[16])(const void *)fp->_xmm : NULL;
        // The faulting thread's own space first: another process's may be closing meanwhile.
        X86ThreadState *own = thread_state(linux_thread_current());
        LinuxEngineSpace *space = own ? (LinuxEngineSpace *)((ShadowThread *)own)->space : NULL;
        if (!space || !holds(space, (uintptr_t)info->si_addr)) space = space_holding((uintptr_t)info->si_addr);
        int watch = space ? x86_shadow_write_fault(space->shadow, thread_state(linux_thread_current()),
                                                   guest_of(space, (uintptr_t)info->si_addr), &regs, xmm) : 0;
        if (watch == X86_WRITE_REPLAYED) set_host_registers(context, &regs);
        if (watch) return;
    }
    // Translated code never runs with the guest's AC (X86ThreadState.guest_ac), but a page the
    // guest runs natively (protect_exec) does: its POPF turns on alignment checks for the engine's
    // code too, which then faults with #AC on its first unaligned access. The engine does not
    // check alignment for the guest: AC is cleared and the access retried.
    greg_t *flags = &((ucontext_t *)context)->uc_mcontext.gregs[REG_EFL];
    if (signal == SIGBUS && info->si_code == BUS_ADRALN && (*flags & RFLAGS_AC)) {
        *flags &= ~(greg_t)RFLAGS_AC;
        return;
    }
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
        // The CPU's exception, as the host kernel's sigcontext names it, is the guest's too.
        const ucontext_t *uc = context;
        // An address in a guest window is the guest's to see (a host PC, SIGILL's and SIGFPE's, is not).
        uint64_t address = (uintptr_t)info->si_addr;
        const LinuxEngineSpace *in = shadow_space_of(state);
        const GuestWindow *window = &in->space->window.view;
        if (guest_window_holds(window, (uintptr_t)address)) address = guest_window_guest(window, address);
        X86ShadowSignal fault = {.signal = signal, .code = info->si_code, .address = address,
                                 .after = signal == SIGTRAP, .has_trap = 1,
                                 .trapno = (uint32_t)uc->uc_mcontext.gregs[REG_TRAPNO],
                                 .error = (uint32_t)uc->uc_mcontext.gregs[REG_ERR]};
        if (x86_shadow_catch_fault(state, &regs, &fault)) {
            set_host_registers(context, &regs);
            return;
        }
    }
    // This handler can interrupt the worker itself. Keep the diagnostic async-signal-safe: where
    // the host faulted (its PC, the address, the CPU's trap and error code) and whether the
    // faulting thread runs a guest, to find the fault in the worker's binary (addr2line).
    if (engine.trace_faults && signal == SIGSEGV) {
        // "... at host PC 0x... (0x... into the worker's image), address 0x..., code 0x..., trap
        // 0x..., error 0x..., in a guest thread": formatted by hand. The image's offset is what
        // addr2line takes.
        // The linker defines it (the image's ELF header); its name is the linker's, not one to choose.
        extern const char __ehdr_start[]; // NOLINT(bugprone-reserved-identifier): defined by the linker
        const ucontext_t *uc = context;
        char message[320];
        size_t n = 0;
        const char *parts[] = {"vmia-x86-shadow: unhandled host SIGSEGV at host PC ", " (", " into the image), address ",
                               ", code ", ", trap ", ", error ",
                               state ? ", in a guest thread\n" : ", in no guest thread\n"};
        uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
        uint64_t values[] = {pc, pc - (uint64_t)(uintptr_t)__ehdr_start, (uint64_t)(uintptr_t)info->si_addr,
                             (uint64_t)(uint32_t)info->si_code, (uint64_t)uc->uc_mcontext.gregs[REG_TRAPNO],
                             (uint64_t)uc->uc_mcontext.gregs[REG_ERR]};
        enum { VALUES = sizeof(values) / sizeof(values[0]) };
        for (int part = 0; part <= VALUES; ++part) {
            for (const char *c = parts[part]; *c; ++c) message[n++] = *c;
            if (part == VALUES) break;
            message[n++] = '0', message[n++] = 'x';
            int digits = 1;
            while (digits < 16 && values[part] >> (4 * digits)) ++digits;
            for (int d = digits - 1; d >= 0; --d) message[n++] = "0123456789abcdef"[(values[part] >> (4 * d)) & 15u];
        }
        (void)write(STDERR_FILENO, message, n);
    }
    // Not guest code's: the process ends with the signal, once this handler returns.
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, signal);
    sigprocmask(SIG_UNBLOCK, &unblock, NULL);
    // Not raise(): its tkill is on neither filter, which would end the process with SIGSYS instead
    // (host/linux/syscall_filter.h, linux_signal_self).
    linux_signal_self(signal);
}

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif

void linux_hybrid_on_sigsys_c(int signal, siginfo_t *info, void *context) {
    (void)signal;
    shadow_signal_frame(linux_thread_current(), context);
    X86ThreadState *state = thread_state(linux_thread_current());
    if (state && info && info->si_code == SYS_SECCOMP) {
        GuestContext regs;
        host_registers(&regs, context);
        if (regs.rip < MM_ARENA_END && x86_shadow_catch_syscall(state, &regs)) {
            set_host_registers(context, &regs);
            return;
        }
    }
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(SIGSYS, &action, NULL);
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGSYS);
    sigprocmask(SIG_UNBLOCK, &unblock, NULL);
    linux_signal_self(SIGSYS);
}

// The thread's guest registers as a GuestContext for the worker, and back from it.
static void worker_context(GuestContext *regs, LinuxGuestThread *thread, X86ThreadState *state) {
    x86_shadow_save_context(regs, state);
    thread->guest_fs = state->fs_base;
}

static void engine_context(X86ThreadState *state, LinuxGuestThread *thread, const GuestContext *regs) {
    state->fs_base = thread->guest_fs; // arch_prctl(ARCH_SET_FS)
    x86_shadow_load_context(state, regs); // an FS selector the context changes brings its base
    thread->guest_fs = state->fs_base;
}

static void safe_point(X86ThreadState *state, const X86ShadowSignal *signal) {
    LinuxGuestThread *thread = linux_thread_current();
    GuestContext regs;
    worker_context(&regs, thread, state);
    if (signal) x86_shadow_fault_context(&regs, signal);
    if (signal && engine.trace_faults && (signal->signal == SIGSEGV || signal->signal == SIGBUS)) {
        // The pager can finish a chunk between the fault and this sample.
        SnapshotLazy *lazy = shadow_space_of(state)->space->memory.lazy;
        const LinuxLazyRetry *retry = &((ShadowThread *)state)->lazy_retry;
        fprintf(stderr, "vmia-x86-shadow: guest fault tid=%u signal=%d code=%d rip=%#llx address=%#llx "
                        "trap=%llu error=%#llx lazy=%d missing=%zu ready=%d last_retry_matches=%d\n",
                thread->tid, signal->signal, signal->code, (unsigned long long)regs.rip,
                (unsigned long long)signal->address, (unsigned long long)regs.trapno,
                (unsigned long long)regs.error, !!lazy,
                lazy ? atomic_load_explicit(&lazy->missing_count, memory_order_acquire) : (size_t)0,
                lazy ? snapshot_lazy_chunk_ready(lazy, signal->address) : 0,
                retry->retried && retry->address == signal->address);
        // The file the faulting code is in, as /proc/PID/maps would name it: its device, inode and
        // the offset of rip in it. Read without the memory's lock: a report, not a decision.
        const GuestMemory *memory = &shadow_space_of(state)->space->memory;
        for (const GuestRegion *region = guest_region_next(memory, NULL); region;
             region = guest_region_next(memory, region)) {
            if (regs.rip < region->start.value || regs.rip - region->start.value >= region->size) continue;
            fprintf(stderr, "vmia-x86-shadow: rip in %#llx-%#llx dev=%#llx ino=%llu offset=%#llx\n",
                    (unsigned long long)region->start.value,
                    (unsigned long long)(region->start.value + region->size),
                    (unsigned long long)region->mapping.dev, (unsigned long long)region->mapping.ino,
                    (unsigned long long)(region->mapping.offset + regs.rip - region->start.value));
            break;
        }
    }
    KernelGuestFault fault;
    if (signal)
        fault = (KernelGuestFault){.signal = signal->signal, .code = signal->code, .address = signal->address,
                                  .precise = signal->precise};
    engine.safe_point(thread, &regs, signal ? &fault : NULL);
    engine_context(state, thread, &regs);
}

static void shadow_kick(LinuxGuestThread *thread);

// X86ShadowHost.kick. The engine only kicks threads it lists, which have not detached yet.
static void shadow_kick_state(X86ThreadState *state) { shadow_kick(((ShadowThread *)state)->thread); }

// --debug shadow-perfmap: perf's map of translated code (X86ShadowHost.name_code), which perf reads
// for code that no file backs: /tmp/perf-PID.map of the worker's process, opened before the worker
// enters its cage (linux_shadow_share_reserve), and again as the engine starts where that was not
// done (--debug no-seccomp, --unsafe). A forked child opens its own as it names code; where it
// cannot, its names go on to the parent's map. A caged worker opens no path: the cage without
// Landlock kills the process at the first open (syscall_filter.h), and with Landlock /tmp is not
// the worker's to write. Its processes all write the first worker's map, which names the shared
// banks' code at the same addresses in each of them (perf finds it by PID: link it as
// /tmp/perf-CHILD.map).
static struct {
    int fd;
    pid_t pid;
    int reopen; // after a fork, in the child
} perf_map = {.fd = -1};

static void perf_map_open(void) {
    pid_t pid = getpid();
    if (linux_broker_is_caged() && perf_map.fd >= 0) {
        perf_map.pid = pid; // the inherited map, from now on without asking again
        return;
    }
    if (linux_broker_is_caged()) return;
    char path[64];
    snprintf(path, sizeof(path), "/tmp/perf-%d.map", (int)pid);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    if (perf_map.fd >= 0) close(perf_map.fd);
    perf_map.fd = fd;
    perf_map.pid = pid;
}

static void name_code(uintptr_t start, size_t size, const char *name) {
    // A forked child (fork_child) opens its own: no getpid for each name, which cost as much as
    // the write.
    if (perf_map.reopen) {
        perf_map.reopen = 0;
        perf_map_open();
    }
    if (perf_map.fd < 0) return;
    char line[128];
    int length = snprintf(line, sizeof(line), "%lx %zx %s\n", (unsigned long)start, size, name);
    if (length > 0 && (size_t)length < sizeof(line) && write(perf_map.fd, line, (size_t)length) < 0) {
        // A profile only misses the name.
    }
}

// Before a guest fork, in the parent: every space's engine lock, across the fork, taken in the
// order the spaces were opened; and after it.
static void fork_prepare(void) {
    for (LinuxEngineSpace *space = engine.spaces; space; space = space->next) x86_shadow_lock(space->shadow);
}

static void fork_parent(void) {
    for (LinuxEngineSpace *space = engine.spaces; space; space = space->next) x86_shadow_unlock(space->shadow);
}

// After a guest fork, in the child: the forking thread is the only one, in its own space, and
// the engines' locks, which it took for the fork, are let go.
static void fork_child(void) {
    if (perf_map.fd >= 0) perf_map.reopen = 1;
    X86ThreadState *state = thread_state(linux_thread_current());
    for (LinuxEngineSpace *space = engine.spaces; space; space = space->next) {
        x86_shadow_thread_alone(space->shadow, state && state->engine == space->shadow ? state : NULL);
        x86_shadow_unlock(space->shadow);
    }
}

// The engines of the address spaces whose processes ended, which open hands out again: a chunk of
// the host's memory (the engine's tables, its code banks' reservations) each, which the next process
// would make again.
static pthread_mutex_t closed_lock = PTHREAD_MUTEX_INITIALIZER;

static LinuxEngineSpace *reopen(LinuxAddressSpace *space) {
    pthread_mutex_lock(&closed_lock);
    LinuxEngineSpace *found = NULL;
    for (LinuxEngineSpace *at = engine.spaces; at && !found; at = at->next)
        if (!at->space) found = at;
    if (found) {
        x86_shadow_rebind(found->shadow, &space->memory, &space->window.view);
        __atomic_store_n(&found->space, space, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&closed_lock);
    return found;
}

static void shadow_close(LinuxEngineSpace *space) {
    x86_shadow_close(space->shadow);
    pthread_mutex_lock(&closed_lock);
    __atomic_store_n(&space->space, NULL, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&closed_lock);
}

// BMI2 from CPUID leaf 7 directly: __builtin_cpu_supports needs the compiler runtime's __cpu_model,
// which a static link against musl does not carry.
static int host_has_bmi2(void) {
    unsigned eax, ebx, ecx, edx;
    if (__get_cpuid_max(0, NULL) < 7) return 0;
    __cpuid_count(7, 0, eax, ebx, ecx, edx);
    (void)eax; (void)ecx; (void)edx;
    return (ebx >> 8) & 1;
}

// Runtime host CPUID gate for --debug shadow-hybrid: verifies the host CPU does not expose
// unaudited future encoding/system extensions (such as Intel APX_F EVEX-encoded USER_MSR/new
// system opcodes) beyond the ISA audited in hybrid_page_has_forbidden_bytes().
static int hybrid_host_cpu_audited(void) {
    unsigned max_leaf = __get_cpuid_max(0, NULL);
    if (max_leaf >= 7) {
        unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
        __cpuid_count(7, 0, eax, ebx, ecx, edx);
        if (eax >= 1) {
            unsigned a1 = 0, b1 = 0, c1 = 0, d1 = 0;
            __cpuid_count(7, 1, a1, b1, c1, d1);
            // Leaf 7.1 EDX[21] = APX_F (adds EVEX-encoded forms of USER_MSR / system ops not
            // covered by legacy 0f 38 f8 byte sweeps); Leaf 7.1 EAX[17] = FRED.
            if (d1 & (1u << 21)) return 0;
        }
    }
    return 1;
}

static const char *shadow_open(LinuxAddressSpace *space, LinuxEngineSpace **opened) {
    if ((*opened = reopen(space))) return NULL;
    LinuxEngineSpace *own = calloc(1, sizeof(*own));
    if (!own) return "no memory for the shadow engine";
    own->space = space;
    // Translated code of a guest window reads its base from GS (arch/x86_64/window.h): rdgsbase in
    // user mode, which the CPU and the kernel must allow.
    if (guest_window_active(&space->window.view) && !window_by_words(&space->window.view) &&
        !(getauxval(AT_HWCAP2) & HWCAP2_FSGSBASE)) {
        free(own);
        return "a guest window needs FSGSBASE (rdgsbase in user mode)";
    }
    // A chunked one's code finds the chunk with rorx (arch/x86_64/window.c).
    if (guest_window_chunked(&space->window.view) && !host_has_bmi2()) {
        free(own);
        return "a chunked guest window needs BMI2";
    }
    // The shared banks' headers are this process's: the first engine it opens has them, every other
    // a view of its own.
    const X86SharedBanks *banks = shared_banks_take(space);
    // A reg window's threads keep their guest r15 in their window words, at this offset from GS
    // (every space of the process has the same kind of window).
    if (window_by_words(&space->window.view) && engine.window_variant == VARIANT_REG)
        x86_window_reg_slot = (int32_t)offsetof(LinuxGuestThread, window_words);
    // Guest code runs natively (--debug shadow-hybrid) where no guest window is: then a guest
    // thread's GS is its thread block, which the signal shells read for a fault above the arena.
    int native = engine.hybrid_allowed && !guest_window_active(&space->window.view);
    if (native) __atomic_store_n(&linux_hybrid_native_live, 1, __ATOMIC_RELAXED);
    const X86ShadowHost host = {
        .monotonic_ns = host_clock_monotonic_ns, // the engine's pace: the host's clock
        .memory = &space->memory,
        .window = space->window.view,
        .window_slot = window_by_words(&space->window.view) ? (int32_t)offsetof(LinuxGuestThread, window_words) : 0,
        .window_reg = window_by_words(&space->window.view) && engine.window_variant == VARIANT_REG,
        .context = own,
        .lock_memory = lock_memory,
        .unlock_memory = unlock_memory,
        .try_lock_memory = try_lock_memory,
        .allocate_code = allocate_code,
        .release_code = release_code,
        .allocate_tables = allocate_tables,
        .clear_tables = clear_tables,
        .commit_code = commit_code,
        .writable_code = writable_code,
        .protect_page = protect_page,
        .protect_exec = native ? protect_exec : NULL,
        .hybrid_arena_end = MM_ARENA_END,
        .hybrid_enter_tramp = engine.has_fsgsbase ? (uintptr_t)linux_hybrid_enter_native_fsgsbase
                                                  : (uintptr_t)linux_hybrid_enter_native_syscall,
        .hybrid_all = debug_option("shadow-hybrid") && !strcmp(debug_option("shadow-hybrid"), "all"),
        .write_guest = engine.write_guest ? write_guest : NULL,
        .fault = fault,
        .ia32_syscalls = 1, // core/syscall_ia32.c
        .safe_point = engine.safe_point ? safe_point : NULL,
        .kick = engine.safe_point ? shadow_kick_state : NULL,
        .policy = engine.insn_policy,
        .insn = {.random = host_random_bytes},
        .trace = debug_option("shadow-trace") != NULL,
        .stats = debug_option("shadow-stats") != NULL || debug_option("shadow-trap-sites") != NULL,
        .report_id = report_id,
        .name_code = perf_map.fd >= 0 ? name_code : NULL,
        .shared = banks,
    };
    const char *why = NULL;
    if (!(own->shadow = x86_shadow_init_why(&host, &why))) {
        if (banks == &shared.banks) shared.taken = 0; // a view stays, unused
        free(own);
        static char message[256];
        snprintf(message, sizeof(message), "cannot start the shadow engine%s%s", why ? ": " : "", why ? why : "");
        return message;
    }
    LinuxEngineSpace **link = &engine.spaces;
    while (*link) link = &(*link)->next;
    __atomic_store_n(link, own, __ATOMIC_RELEASE); // a fault handler may walk the list meanwhile
    *opened = own;
    return NULL;
}

static const char *shadow_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.safe_point = config->safe_point;
    engine.sent_signal = config->sent_signal;
    engine.insn_policy = config->insn_policy;
    engine.print_stats = debug_option("shadow-stats") != NULL;
    engine.trace_faults = debug_option("shadow-faults") != NULL;
    engine.write_guest = write_guest_works();
    engine.has_fsgsbase = (getauxval(AT_HWCAP2) & 2UL) != 0;
    engine.hybrid_allowed = debug_option("shadow-hybrid") != NULL && hybrid_host_cpu_audited();
    if (debug_option("shadow-hybrid") && !engine.hybrid_allowed && debug_option("shadow-trace"))
        fprintf(stderr, "vmia-x86-shadow: host CPU exposes unaudited ISA extensions; shadow-hybrid disabled\n");
    const char *variant = debug_option("window-variant");
    if (variant && !strcmp(variant, "slot")) engine.window_variant = VARIANT_SLOT;
    else if (variant && !strcmp(variant, "reg")) engine.window_variant = VARIANT_REG;
    else if (variant && strcmp(variant, "gs")) return "--debug window-variant is not gs, slot or reg";
    // Where window_state is from the FS base, for translated code of guest windows.
    unsigned long fs_base = 0;
    if (syscall(SYS_arch_prctl, ARCH_GET_FS, &fs_base)) return "cannot read the FS base";
    x86_window_state_offset = (int32_t)((intptr_t)&window_state - (intptr_t)fs_base);
    if (debug_option("shadow-perfmap") && perf_map.pid != getpid()) perf_map_open();
    shared_banks_start(config);
    // The worker forks (guest fork): the child must not inherit the engine's lock held. Both
    // processes then share the banks' memfds (writable_code):
    // the fork is counted with the lock held (prepare handlers run in the reverse order of their
    // registration).
    if (pthread_atfork(forking, NULL, NULL) || pthread_atfork(fork_prepare, fork_parent, fork_child))
        return "cannot register the engine's fork handlers";
    int hybrid = debug_option("shadow-hybrid") != NULL;
    struct sigaction action = {.sa_sigaction = hybrid ? linux_hybrid_on_fault_asm : linux_hybrid_on_fault_c,
                               .sa_flags = SA_SIGINFO | SA_ONSTACK};
    // A kick waits until the fault is dealt with: it must see where the thread goes on.
    // In hybrid mode, mask all async signals so the FS switch shell + rt_sigreturn is atomic.
    if (hybrid) {
        sigfillset(&action.sa_mask);
    } else {
        sigemptyset(&action.sa_mask);
        sigaddset(&action.sa_mask, LINUX_KICK_SIGNAL);
    }
    const int caught[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install the engine's signal handlers";
    if (hybrid) {
        struct sigaction sys_action = {.sa_sigaction = linux_hybrid_on_sigsys_asm, .sa_flags = SA_SIGINFO | SA_ONSTACK};
        sigfillset(&sys_action.sa_mask);
        if (sigaction(SIGSYS, &sys_action, NULL)) return "cannot install the hybrid SIGSYS handler";
    }
    return NULL;
}

static ShadowThread *shadow_of(LinuxGuestThread *thread) { return (ShadowThread *)thread->engine_state; }

// Into translated code at `pc`: a thread of a guest window by the entry that leaves GS alone, but
// for a window whose base is in the thread block's words (window_by_words), whose thread block holds
// the base and the registers translated code borrows, and in the reg variant the guest's r15 too
// while the thread runs.
static _Noreturn void enter_translated(X86ThreadState *state, uintptr_t pc) {
    if (state->window && window_by_words(state->window)) {
        LinuxGuestThread *thread = ((ShadowThread *)state)->thread;
        thread->window_words[X86_WINDOW_WORD_BASE / 8] = state->window->base;
        state->window_words = thread->window_words;
        x86_64_shadow_enter_asm(state, pc);
    }
    if (state->window) x86_64_shadow_enter_window_asm(state, pc);
    x86_64_shadow_enter_asm(state, pc);
}

static ShadowThread *new_shadow_thread(void) {
    ShadowThread *shadow = aligned_alloc(16, sizeof(*shadow));
    if (shadow) memset(shadow, 0, sizeof(*shadow));
    return shadow;
}

static int shadow_attach(LinuxGuestThread *thread, LinuxEngineSpace *space, void *dispatch_top) {
    ShadowThread *shadow = shadow_of(thread);
    int created = !shadow;
    if (created && !(shadow = new_shadow_thread())) return -LINUX_ENOMEM;
    int error = linux_thread_prepare(thread);
    // GS: the thread block, or a guest window's base (whose threads find their state in window_state).
    // GS: the thread block, or a guest window's base, or a chunked one's delta table (arch/window.h).
    // GS: the thread block for a window whose base is in its words (window_by_words).
    const GuestWindow *window = &space->space->window.view;
    uintptr_t gs = guest_window_chunked(window) ? (uintptr_t)window->delta
                   : window->base && !window_by_words(window) ? window->base
                                                              : (uintptr_t)thread;
    window_state = &shadow->state;
    if (!error && syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)gs)) {
        linux_thread_release(thread);
        error = -LINUX_EPERM;
    }
    if (error) {
        if (created) free(shadow);
        return error;
    }
    shadow->dispatch_top = dispatch_top;
    shadow->thread = thread;
    shadow->space = space;
    shadow->state.dispatch_sp = dispatch_top;
    shadow->state.task = thread->task;
    unsigned long host_fs = 0;
    if (syscall(SYS_arch_prctl, ARCH_GET_FS, &host_fs) == 0) shadow->state.host_fs = (uint64_t)host_fs;
    shadow->state.in_native_fs = 0;
    shadow->state.has_fsgsbase = engine.has_fsgsbase;
    thread->engine_state = &shadow->state;
    return 0;
}

// In execve, inside the call: the state is the thread's own until the call returns
// (x86_shadow_host_syscall), which loads `regs` back into it, and its dispatch stack is the one
// the call runs on, at the same top. A kick not yet answered by a safe point (thread->interrupted,
// which only the safe point clears) is still the new program's to answer: every host call would
// fail with EINTR until it is.
static void shadow_start(LinuxGuestThread *thread, const LinuxProgram *program, GuestContext *regs) {
    ShadowThread *shadow = shadow_of(thread);
    x86_shadow_thread_init(shadow->space->shadow, &shadow->state, shadow->dispatch_top, program->entry, program->sp);
    if (program->machine == GUEST_I386) x86_shadow_thread_ia32(&shadow->state);
    if (atomic_load(&thread->interrupted)) x86_shadow_request_safe_point(&shadow->state);
    shadow->state.fs_base = thread->guest_fs;
    shadow->state.task = thread->task;
    if (regs) worker_context(regs, thread, &shadow->state);
}

static int shadow_clone(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack) {
    ShadowThread *shadow = new_shadow_thread();
    if (!shadow) return -LINUX_ENOMEM;
    x86_shadow_thread_clone(&shadow->state, &shadow_of(parent)->state, NULL, stack);
    shadow->thread = child;
    shadow->space = shadow_of(parent)->space;
    shadow->state.fs_base = child->guest_fs;
    shadow->state.task = child->task;
    child->engine_state = &shadow->state;
    return 0;
}

static int shadow_fork(LinuxGuestThread *parent, LinuxGuestThread *child, LinuxEngineSpace *space, uint64_t stack) {
    ShadowThread *shadow = new_shadow_thread();
    if (!shadow) return -LINUX_ENOMEM;
    // The child's engine starts from what its parent's shares (x86_shadow_fork_space).
    x86_shadow_fork_space(space->shadow, shadow_of(parent)->space->shadow);
    x86_shadow_thread_fork(&shadow->state, &shadow_of(parent)->state, space->shadow, stack);
    shadow->thread = child;
    shadow->space = space;
    shadow->state.fs_base = child->guest_fs;
    shadow->state.task = child->task;
    child->engine_state = &shadow->state;
    return 0;
}

static _Noreturn void shadow_resume(LinuxGuestThread *thread) {
    X86ThreadState *state = &shadow_of(thread)->state;
    if (atomic_load(&thread->interrupted)) x86_shadow_request_safe_point(state);
    enter_translated(state, x86_shadow_continue(state));
}

static int shadow_restore(LinuxGuestThread *thread, const unsigned char *record, size_t size) {
    ShadowThread *shadow = shadow_of(thread);
    int error = x86_shadow_thread_restore(shadow->space->shadow, &shadow->state, shadow->dispatch_top, record, size, thread->guest_fs);
    shadow->state.task = thread->task;
    return error;
}

static void shadow_detach(LinuxGuestThread *thread) {
    if (shadow_of(thread)) x86_shadow_thread_exit(&shadow_of(thread)->state);
    linux_thread_release(thread);
    free(shadow_of(thread));
    thread->engine_state = NULL;
}

static void shadow_forget(LinuxGuestThread *thread) {
    if (shadow_of(thread)) x86_shadow_thread_forget(&shadow_of(thread)->state);
    linux_thread_forget(thread);
    free(shadow_of(thread));
    thread->engine_state = NULL;
}

// The engine's system calls that core/ does not answer itself (engine/shadow/x86_64.h), on the
// thread's dispatch stack.
uintptr_t x86_shadow_host_syscall(X86ThreadState *state, uint64_t next_rip) {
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
    if (state->ia32_call) { // int $0x80: IA-32's number in eax, its arguments in ebx, ecx, edx, esi, edi, ebp
        state->ia32_call = 0;
        call = (GuestSyscall){
            .number = (uint32_t)state->saved_rax,
            .args = {(uint32_t)state->saved_rbx, (uint32_t)state->saved_rcx, (uint32_t)state->saved_rdx,
                     (uint32_t)state->saved_rsi, (uint32_t)state->saved_rdi, (uint32_t)state->saved_rbp},
            .abi = GUEST_I386,
            .regs = &regs,
        };
    }
    if (call.number == SYS_exit_group) {
        if (engine.print_stats) x86_shadow_print_stats(state->engine); // with the trap sites
        else x86_shadow_print_trap_sites(state->engine);
    } else {
        x86_shadow_trap_sites_due(state->engine); // --debug shadow-trap-sites=SECONDS
    }
    engine.handler(thread, &call);
    engine_context(state, thread, &regs);
    return x86_shadow_continue(state);
}

// The host thread's mark first, then the engine's request: a state set up again meanwhile
// (shadow_start) either keeps the request or sees the mark.
static void shadow_kick(LinuxGuestThread *thread) {
    atomic_store(&thread->interrupted, 1);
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

static int64_t shadow_arch_prctl(LinuxGuestThread *thread, uint64_t code, uint64_t argument) {
    X86ThreadState *state = &shadow_of(thread)->state;
    state->fs_base = thread->guest_fs;
    int64_t result = x86_shadow_arch_prctl(state, code, argument);
    thread->guest_fs = state->fs_base;
    return result;
}

static int64_t shadow_tls_area(LinuxGuestThread *thread, int set, LinuxUserDesc *desc) {
    X86TlsDescriptor tls = {.entry = desc->entry, .base = desc->base, .limit = desc->limit, .flags = desc->flags};
    int64_t result = x86_shadow_tls_area(&shadow_of(thread)->state, set, &tls);
    *desc = (LinuxUserDesc){.entry = tls.entry, .base = tls.base, .limit = tls.limit, .flags = tls.flags};
    return result;
}

static int64_t shadow_modify_ldt(LinuxGuestThread *thread, const LinuxUserDesc *desc, int old_mode, void *bytes,
                                 size_t size) {
    X86ThreadState *state = &shadow_of(thread)->state;
    X86TlsDescriptor ldt = desc ? (X86TlsDescriptor){.entry = desc->entry, .base = desc->base, .limit = desc->limit,
                                                      .flags = desc->flags}
                                : (X86TlsDescriptor){0};
    state->fs_base = thread->guest_fs;
    int64_t result = x86_shadow_modify_ldt(state, desc ? &ldt : NULL, old_mode, bytes, size);
    thread->guest_fs = state->fs_base;
    return result;
}

static void shadow_thread_bases(LinuxGuestThread *thread, int set, uint64_t base[2]) {
    X86ThreadState *state = &shadow_of(thread)->state;
    state->fs_base = thread->guest_fs;
    x86_shadow_thread_bases(state, set, base);
    thread->guest_fs = state->fs_base;
}

void linux_shadow_mapped_file(LinuxEngineSpace *space, uint64_t start, uint64_t size, uint64_t offset,
                              const X86FileIdentity *file) {
    x86_shadow_mapped_file(space->shadow, start, size, offset, file);
}

// LinuxEngine.exec: the program the engine translated goes.
static void shadow_exec(LinuxEngineSpace *space) { x86_shadow_exec(space->shadow); }

const LinuxEngine linux_shadow_engine = {
    .name = "x86-64",
    .init = shadow_init,
    .open = shadow_open,
    .attach = shadow_attach,
    .exec = shadow_exec,
    .start = shadow_start,
    .clone = shadow_clone,
    .fork = shadow_fork,
    .close = shadow_close,
    .resume = shadow_resume,
    .restore = shadow_restore,
    .detach = shadow_detach,
    .forget = shadow_forget,
    .kick = shadow_kick,
    .interrupted = shadow_interrupted,
    .signal_frame = shadow_signal_frame,
    .arch_prctl = shadow_arch_prctl,
    .thread_bases = shadow_thread_bases,
    .tls_area = shadow_tls_area,
    .modify_ldt = shadow_modify_ldt,
    .mapped_file = linux_shadow_mapped_file,
};

