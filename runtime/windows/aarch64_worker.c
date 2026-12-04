#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "worker.h"
#include "fd_events.h"
#include "host_file.h"
#include "host_pipe.h"
#include "image.h"
#include "memory.h"
#include "mounts.h"
#include "signals.h"
#include "snapshot.h"
#include "threads.h"
#include "win_hal.h"
#include "../abi/guest_abi.h"
#include "../core/cred.h"
#include "../core/epoll.h"
#include "../core/errno_map.h"
#include "../core/exec_hooks.h"
#include "../core/futex.h"
#include "../core/guest.h"
#include "../core/net/unix_socket.h"
#include "../core/pipe.h"
#include "../core/program.h"
#include "../core/sha256.h"
#include "../core/sys_signal.h"
#include "../core/sys_task.h"
#include "../core/task.h"
#include "../core/vdso.h"
#include "../arch/aarch64/insn_isa.h"
#include "../engine/shadow/aarch64.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    WIN_GUARD_BYTES = 64 * 1024,
    WIN_LOW_WINDOW = UINT64_C(1) << 32,
    WIN_GUEST_STACK_SIZE = 8 << 20,
    WIN_DISPATCH_STACK_SIZE = 1 << 18,
    WIN_BANK_BYTES = 64 << 20,
    WIN_RESERVE_PAGE_BYTES = FN_PAGE_WORDS * 24 * sizeof(uint32_t),
};

typedef struct WinThread {
    AArch64ThreadState arch; // Must be first so AArch64ThreadState* == WinThread*.
    void *dispatch_stack;
    WindowsGuestThread guest;
    // Where the thread enters translated code next, until it does (engine/shadow/aarch64.h).
    uint64_t start_pc;
    // The Windows thread, which a kick suspends to steer it to a safe point (kick_thread). Set once
    // it exists; closed as the thread exits.
    HANDLE host;
} WinThread;

static WinThread *thread_of(KernelTask *task) {
    return (WinThread *)((char *)task - offsetof(WinThread, guest.task));
}

typedef struct WinCodeBank {
    unsigned char *base;
    size_t capacity;
    size_t used;
    AArch64ShadowPage *pages;
    struct WinCodeBank *next;
} WinCodeBank;

typedef struct {
    uintptr_t page;
    int protected;
} WinWatch;

typedef struct {
    uintptr_t patch_site;
    uint32_t orig_insn;
    uint64_t target_page;
} WinDirectPatch;

static _Atomic(AArch64ShadowPage *) shadow_table[FN_TABLE_SIZE];

// The worker's one lock, `lock`, is held by every thread that runs anything but guest code: system
// calls, translation and the write-watch fault handler. A call that blocks in the host drops it
// (win_arm64_hooks). The process's locks are in KERNEL_LOCKS_HOST mode with this lock as theirs
// (KernelLocks.host), so that a snapshot's control thread holds it as core/ expects.
static struct {
    KernelProcess process; // its memory is image.memory
    WindowsImage image;
    GuestFdTable files;
    KernelFiles kernel_files; // the mount table, working directory and umask over `files`
    WindowsMounts mounts;     // what the guest's file systems are made of
    KernelProgram program;    // the program that runs now: /proc/self shows it
    SRWLOCK lock;
    KernelFutexTable futex;
    // Guest addresses below 4 GiB are at fixed_bias + address on the host when redirect_low_window
    // is set: a fixed-address program whose own addresses Windows has taken runs from the
    // reservation [reservation, reservation + reservation_size) (place_fixed).
    uintptr_t reservation;
    size_t reservation_size;
    uintptr_t fixed_bias;
    int redirect_low_window;
    int started; // guest code runs: fixed_bias and redirect_low_window no longer change
    _Atomic(WinCodeBank *) banks;
    _Atomic(uint64_t) next_gen;
    WinWatch *watches;
    size_t watch_count, watch_capacity;
    WinDirectPatch *patches;
    size_t patch_count, patch_capacity;
    uint64_t translated_pages, indirect_misses, direct_patches, syscalls;
    int stats;
    // The CPU the guest is shown (abi/cpu_model.h) and the instruction set it is held to
    // (abi/isa_policy.h, arch/aarch64/insn_isa.h), chosen at start (--cpu).
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    char cpu_features[1024]; // /proc/cpuinfo's Features
} win_engine;

static size_t table_index(uint64_t guest_page) {
    return (size_t)((guest_page >> FN_PAGE_SHIFT) & (FN_TABLE_SIZE - 1));
}

static WinCodeBank *allocate_bank(void) {
    unsigned char *mem = VirtualAlloc(NULL, WIN_BANK_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!mem) return NULL;
    WinCodeBank *bank = calloc(1, sizeof(*bank));
    if (!bank) { VirtualFree(mem, 0, MEM_RELEASE); return NULL; }
    if (aarch64_build_bank_header(mem, FN_BANK_HEADER_SIZE)) {
        free(bank);
        VirtualFree(mem, 0, MEM_RELEASE);
        return NULL;
    }
    FlushInstructionCache(GetCurrentProcess(), mem, FN_BANK_HEADER_SIZE);
    bank->base = mem;
    bank->capacity = WIN_BANK_BYTES;
    bank->used = FN_BANK_HEADER_SIZE;
    bank->next = atomic_load_explicit(&win_engine.banks, memory_order_relaxed);
    atomic_store_explicit(&win_engine.banks, bank, memory_order_release);
    return bank;
}

static void evict_page_from_table(uint64_t guest_page) {
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *cur = atomic_load_explicit(&shadow_table[idx], memory_order_relaxed);
    if (cur && cur->guest_page == guest_page)
        atomic_store_explicit(&shadow_table[idx], NULL, memory_order_release);
}

static void invalidate_range_locked(uint64_t start, size_t size) {
    if (!size) return;
    uint64_t mask = FN_PAGE_SIZE - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~mask;
    for (size_t i = 0; i < win_engine.watch_count; ++i)
        if (win_engine.watches[i].page >= first && win_engine.watches[i].page <= last &&
            win_engine.watches[i].protected) {
            DWORD old_prot;
            VirtualProtect(guest_memory_data(&win_engine.image.memory, win_engine.watches[i].page),
                           FN_PAGE_SIZE, PAGE_READWRITE, &old_prot);
            win_engine.watches[i].protected = 0;
        }
    for (size_t i = 0; i < win_engine.patch_count; ++i) {
        if (win_engine.patches[i].target_page >= first && win_engine.patches[i].target_page <= last) {
            uint32_t *site = (uint32_t *)win_engine.patches[i].patch_site;
            __atomic_store_n(site, win_engine.patches[i].orig_insn, __ATOMIC_RELEASE);
            FlushInstructionCache(GetCurrentProcess(), site, sizeof(uint32_t));
            win_engine.patches[i] = win_engine.patches[--win_engine.patch_count];
            --i;
        }
    }
    for (uint64_t page = first;; page += FN_PAGE_SIZE) {
        evict_page_from_table(page);
        if (page == last) break;
    }
}

static int arm_watch_locked(uint64_t guest_page) {
    size_t i;
    for (i = 0; i < win_engine.watch_count; ++i)
        if (win_engine.watches[i].page == guest_page) break;
    if (i == win_engine.watch_count) {
        if (win_engine.watch_count == win_engine.watch_capacity) {
            size_t cap = win_engine.watch_capacity ? win_engine.watch_capacity * 2 : 32;
            WinWatch *next = realloc(win_engine.watches, cap * sizeof(*next));
            if (!next) return 0;
            win_engine.watches = next;
            win_engine.watch_capacity = cap;
        }
        win_engine.watches[win_engine.watch_count++] = (WinWatch){.page = guest_page, .protected = 0};
    }
    if (!win_engine.watches[i].protected) {
        DWORD old_prot;
        void *host = guest_memory_data(&win_engine.image.memory, guest_page);
        if (!VirtualProtect(host, FN_PAGE_SIZE, PAGE_READONLY, &old_prot)) return 0;
        win_engine.watches[i].protected = 1;
    }
    return 1;
}

static int page_is_immutable(const GuestMemory *memory, uint64_t guest_page) {
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        uint64_t off = guest_page - r.start.value;
        if (off < r.size && FN_PAGE_SIZE <= r.size - off)
            return (r.permissions & (GUEST_EXEC | GUEST_WRITE)) == GUEST_EXEC;
    }
    return 0;
}

static AArch64ShadowPage *translate_page_locked(uint64_t guest_page) {
    const uint32_t *source = guest_memory_data(&win_engine.image.memory, guest_page);
    int immutable = page_is_immutable(&win_engine.image.memory, guest_page);
    int writable = guest_memory_prefix(&win_engine.image.memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_WRITE) == FN_PAGE_SIZE;
    if (writable) arm_watch_locked(guest_page);

    unsigned char digest[SHA256_DIGEST_BYTES] = {0};
    if (immutable) sha256(source, FN_PAGE_SIZE, digest);
    for (WinCodeBank *b = atomic_load_explicit(&win_engine.banks, memory_order_relaxed); b; b = b->next) {
        for (AArch64ShadowPage *p = b->pages; p; p = p->next_in_bank) {
            if (p->guest_page == guest_page && aarch64_page_same_source(p, source, immutable, digest)) {
                atomic_store_explicit(&shadow_table[table_index(guest_page)], p, memory_order_release);
                return p;
            }
        }
    }

    // A page the guest cannot write is translated in place (see AArch64ShadowPage.snapshot).
    uint32_t *snapshot = NULL;
    if (!immutable) {
        snapshot = malloc(FN_PAGE_SIZE);
        if (!snapshot) return NULL;
        memcpy(snapshot, source, FN_PAGE_SIZE);
    }

    WinCodeBank *bank = atomic_load_explicit(&win_engine.banks, memory_order_relaxed);
    if (!bank || bank->capacity - bank->used < WIN_RESERVE_PAGE_BYTES) {
        bank = allocate_bank();
        if (!bank) { free(snapshot); return NULL; }
    }

    uintptr_t shadow_base = (uintptr_t)(bank->base + bank->used);
    AArch64TranslateRequest req = {
        .source = immutable ? source : snapshot, .guest_page = guest_page,
        .bank_base = (uintptr_t)bank->base, .shadow_base = shadow_base,
        .fixed_bias = win_engine.fixed_bias,
        .redirect_low_window = win_engine.redirect_low_window,
        .immutable = immutable, .cpu = &win_engine.cpu, .isa = &win_engine.isa,
    };
    AArch64TranslateResult res;
    if (aarch64_translate_page(&req, &res)) { free(snapshot); return NULL; }

    size_t shadow_bytes = (res.code_bytes + 15u) & ~(size_t)15u;
    AArch64ShadowPage *page = calloc(1, sizeof(*page));
    if (!page) {
        free(res.code); free(res.offset_map); free(res.stub_pcs); free(snapshot);
        return NULL;
    }
    memcpy((void *)shadow_base, res.code, res.code_bytes);
    FlushInstructionCache(GetCurrentProcess(), (void *)shadow_base, res.code_bytes);
    free(res.code);
    bank->used += shadow_bytes;

    uint64_t gen = atomic_fetch_add_explicit(&win_engine.next_gen, 1, memory_order_acq_rel) + 1;
    *page = (AArch64ShadowPage){
        .guest_page = guest_page, .shadow_base = shadow_base,
        .offset_map = res.offset_map, .generation = gen,
        .shadow_bytes = shadow_bytes, .main_code_bytes = res.main_code_bytes,
        .stub_pcs = res.stub_pcs, .stub_pc_count = res.stub_pc_count,
        .snapshot = snapshot, .immutable = immutable, .next_in_bank = bank->pages,
    };
    memcpy(page->digest, digest, sizeof(page->digest));
    bank->pages = page;
    ++win_engine.translated_pages;
    atomic_store_explicit(&shadow_table[table_index(guest_page)], page, memory_order_release);
    return page;
}

static uintptr_t enter_guest_pc_locked(AArch64ThreadState *state, uint64_t guest_pc) {
    if (guest_pc & 3) return 0;
    uint64_t guest_page = guest_pc & ~(uint64_t)(FN_PAGE_SIZE - 1);
    if (guest_memory_prefix(&win_engine.image.memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_EXEC) != FN_PAGE_SIZE)
        return 0;
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *page = atomic_load_explicit(&shadow_table[idx], memory_order_acquire);
    if (!page || page->guest_page != guest_page) {
        page = translate_page_locked(guest_page);
        if (!page) return 0;
    }
    if (state) state->seen_gen = atomic_load_explicit(&win_engine.next_gen, memory_order_acquire);
    size_t word = (size_t)((guest_pc - guest_page) >> 2);
    return page->shadow_base + page->offset_map[word];
}

static void fatal_stop(uint64_t guest_pc, uint64_t fault_addr, int code, const char *reason) __attribute__((noreturn));
static void fatal_stop(uint64_t guest_pc, uint64_t fault_addr, int code, const char *reason) {
    fprintf(stderr, "elfrun-win-arm64: stopped at %#llx (address %#llx): %s\n",
            (unsigned long long)guest_pc, (unsigned long long)fault_addr, reason);
    ExitProcess((UINT)code);
}

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc) {
    AcquireSRWLockExclusive(&win_engine.lock);
    ++win_engine.indirect_misses;
    uintptr_t shadow = enter_guest_pc_locked(state, guest_pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow) fatal_stop(guest_pc, guest_pc, 139, "invalid instruction fetch");
    return shadow;
}

uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site, uint64_t guest_pc) {
    AcquireSRWLockExclusive(&win_engine.lock);
    uintptr_t shadow = enter_guest_pc_locked(state, guest_pc);
    uint64_t target_page = guest_pc & ~(uint64_t)(FN_PAGE_SIZE - 1);
    if (shadow && page_is_immutable(&win_engine.image.memory, target_page)) {
        int64_t delta = (int64_t)shadow - (int64_t)patch_site;
        if (!(delta & 3) && delta >= -(1LL << 27) && delta < (1LL << 27)) {
            uint32_t orig = __atomic_load_n((uint32_t *)patch_site, __ATOMIC_RELAXED);
            uint32_t patched = aarch64_encode_b(delta / 4);
            if (orig != patched) {
                if (win_engine.patch_count == win_engine.patch_capacity) {
                    size_t cap = win_engine.patch_capacity ? win_engine.patch_capacity * 2 : 1024;
                    WinDirectPatch *next = realloc(win_engine.patches, cap * sizeof(*next));
                    if (next) { win_engine.patches = next; win_engine.patch_capacity = cap; }
                }
                if (win_engine.patch_count < win_engine.patch_capacity) {
                    win_engine.patches[win_engine.patch_count++] = (WinDirectPatch){
                        .patch_site = patch_site, .orig_insn = orig, .target_page = target_page,
                    };
                    __atomic_store_n((uint32_t *)patch_site, patched, __ATOMIC_RELEASE);
                    FlushInstructionCache(GetCurrentProcess(), (void *)patch_site, sizeof(uint32_t));
                    ++win_engine.direct_patches;
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow) fatal_stop(guest_pc, guest_pc, 139, "invalid instruction fetch");
    return shadow;
}

// Entry point of the shared async-signal trampoline (arch/aarch64/shadow_entry.S), where a kick
// steered the thread (kick_thread): its safe point (engine/shadow/aarch64.h).
uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *state, uint64_t guest_pc) {
    AcquireSRWLockExclusive(&win_engine.lock);
    guest_pc = aarch64_shadow_safe_point(&((WinThread *)state)->guest.task, state, guest_pc);
    uintptr_t shadow = enter_guest_pc_locked(state, guest_pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow) fatal_stop(guest_pc, guest_pc, 139, "invalid async signal target PC");
    return shadow;
}

uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind) {
    WinThread *thread = (WinThread *)state;
    uint64_t pc;
    AcquireSRWLockExclusive(&win_engine.lock);
    uintptr_t shadow = 0;
    if (!aarch64_shadow_trap_signal(&thread->guest.task, state, guest_pc, kind, &pc))
        shadow = enter_guest_pc_locked(state, pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (shadow) return shadow;
    if (kind == FN_TRAP_RAW_SVC) fatal_stop(guest_pc, 0, 132, "expected Linux SVC");
    if (kind == FN_TRAP_BRK) fatal_stop(guest_pc, guest_pc, 133, "guest BRK");
    if (kind == FN_TRAP_ILLEGAL) fatal_stop(guest_pc, guest_pc, 132, "an instruction the guest's CPU lacks");
    fatal_stop(guest_pc, guest_pc, 132, "unsupported instruction");
}

// ---- Kicks: a thread in translated code to its safe point --------------------------------------
//
// windows_threads_set_kick: SuspendThread, GetThreadContext, and where the thread is at the start
// of a guest instruction's translation (aarch64_shadow_guest_pc_exact), SetThreadContext to the
// async signal trampoline with that guest pc (engine/shadow/aarch64.h). The same steering as
// macOS's interrupt_guest in a host signal handler (macos/fixed_native.c). A thread that is not in
// translated code reaches the kernel by itself, or goes back into translated code, where the next
// kick (kernel_signal_stop_others kicks every 10 ms) finds it; one in translated code between two
// instruction starts is tried again until it reaches one.

// The guest pc of the instruction whose translation starts at `host_pc`, if one does. The pages
// are only added to, each before it is published (translate_page_locked).
static int exact_guest_pc(uintptr_t host_pc, uint64_t *guest_pc, int *in_bank) {
    for (WinCodeBank *b = atomic_load_explicit(&win_engine.banks, memory_order_acquire); b; b = b->next) {
        if (host_pc < (uintptr_t)b->base || host_pc >= (uintptr_t)b->base + b->capacity) continue;
        *in_bank = 1;
        for (AArch64ShadowPage *p = b->pages; p; p = p->next_in_bank)
            if (host_pc >= p->shadow_base && host_pc < p->shadow_base + p->shadow_bytes)
                return aarch64_shadow_guest_pc_exact(p, host_pc, guest_pc);
        return 0;
    }
    return 0;
}

// Mirror: windows/worker.c:kick_thread
static void kick_thread(WindowsGuestThread *guest) {
    enum { KICK_ATTEMPTS = 200 };
    WinThread *thread = (WinThread *)((char *)guest - offsetof(WinThread, guest));
    HANDLE host = __atomic_load_n(&thread->host, __ATOMIC_ACQUIRE);
    // The thread itself (a signal it posts to itself) takes its signals as its system call ends.
    if (!host || GetThreadId(host) == GetCurrentThreadId()) return;
    for (int attempt = 0; attempt < KICK_ATTEMPTS; ++attempt) {
        if (SuspendThread(host) == (DWORD)-1) return;
        CONTEXT context = {.ContextFlags = CONTEXT_CONTROL};
        int in_bank = 0, steered = 0;
        uint64_t guest_pc;
        if (GetThreadContext(host, &context) && exact_guest_pc((uintptr_t)context.Pc, &guest_pc, &in_bank)) {
            thread->arch.trap_arg = guest_pc;
            context.Pc = (DWORD64)(uintptr_t)aarch64_shadow_async_signal_trampoline;
            steered = SetThreadContext(host, &context) != 0;
        }
        ResumeThread(host);
        if (steered || !in_bank) return;
        SwitchToThread();
    }
}

static void win_arm64_futex_unlock(void *ctx) {
    (void)ctx;
    ReleaseSRWLockExclusive(&win_engine.lock);
}

static void win_arm64_futex_lock(void *ctx) {
    (void)ctx;
    AcquireSRWLockExclusive(&win_engine.lock);
}

static const KernelBlockHooks win_arm64_hooks = {
    .unlock_before_sleep = win_arm64_futex_unlock,
    .lock_after_sleep    = win_arm64_futex_lock,
    .ctx                 = NULL,
};

// The engine's side of the kernel's memory calls (core/exec_hooks.h): guest code is data to the
// host, and a change to guest memory drops the translations of its pages. Called with
// win_engine.lock held, as every system call is.
static void exec_no_op(void) {}

static const ExecHooks win_exec_hooks = {
    .invalidate = invalidate_range_locked,
    .host_block = exec_no_op,
    .host_unblock = exec_no_op,
};

// ---- Program images (windows/image.h) -----------------------------------------------------------

// Reserves the 4 GiB window that guest addresses below 4 GiB are redirected to, and makes
// guest_memory_data find them there. Only before guest code runs, as the engine bakes fixed_bias
// into every thread and translation.
static int open_low_window(void) {
    size_t size = (size_t)(WIN_GUARD_BYTES + WIN_LOW_WINDOW + WIN_GUARD_BYTES);
    unsigned char *reservation = VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!reservation) return 0;
    win_engine.reservation = (uintptr_t)reservation;
    win_engine.reservation_size = size;
    win_engine.fixed_bias = (uintptr_t)reservation + WIN_GUARD_BYTES;
    win_engine.redirect_low_window = 1;
    GuestMemory *memory = &win_engine.image.memory;
    memory->fixed_start = 0;
    memory->fixed_end = WIN_LOW_WINDOW;
    memory->fixed_backing = (unsigned char *)win_engine.fixed_bias;
    return 1;
}

// WindowsLoader.place_fixed: a fixed-address program goes at its own address when Windows has left
// it free, else into the low window, which opens for the process's first program only.
static unsigned char *place_fixed(uint64_t low, size_t size) {
    if (!win_engine.redirect_low_window) {
        unsigned char *direct = VirtualAlloc((void *)(uintptr_t)low, size, MEM_RESERVE, PAGE_NOACCESS);
        if ((uintptr_t)direct == low) return direct;
        if (direct) VirtualFree(direct, 0, MEM_RELEASE);
        if (win_engine.started || !open_low_window()) return NULL;
    }
    if (low >= WIN_LOW_WINDOW || size > WIN_LOW_WINDOW - low) return NULL;
    return (unsigned char *)(win_engine.fixed_bias + low);
}

// WindowsLoader.prepare_vdso: the vDSO's clock reads the virtual counter, calibrated against the
// host clocks here.
static void calibrate_vdso(void *page, size_t size) {
    (void)size;
    uint64_t frequency = 0, count = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    int64_t monotonic[2] = {0}, realtime[2] = {0};
    windows_sample_clock(1, 0, monotonic);
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(count));
    windows_sample_clock(0, 0, realtime);
    guest_vdso_set_clock(page, frequency, count,
                         (uint64_t)monotonic[0] * UINT64_C(1000000000) + (uint64_t)monotonic[1],
                         (uint64_t)realtime[0] * UINT64_C(1000000000) + (uint64_t)realtime[1]);
}

static const WindowsLoader win_loader = {
    .machine = GUEST_AARCH64,
    .cpu = &win_engine.cpu,
    .vdso_trap = 0xd4000001u, // svc #0
    .place_fixed = place_fixed,
    .prepare_vdso = calibrate_vdso,
};

// The registers a program starts with: all zero but sp, at `entry`, which the thread runs next.
static void set_entry_state(WinThread *thread, GuestAddress entry, GuestAddress sp) {
    memset(&thread->arch.saved_v, 0, sizeof(thread->arch.saved_v));
    thread->start_pc = aarch64_shadow_load_context(&thread->arch, &(GuestContext){.sp = sp.value, .pc = entry.value});
    thread->arch.tls = 0;
}

// execve: everything that can fail is done before the old program goes. On success the thread
// continues at thread->start_pc with the new program's registers.
static int64_t exec_guest(WinThread *thread, const uint64_t args[6]) {
    if (windows_thread_count() != 1) return -LINUX_EBUSY; // Linux ends the other threads; this worker cannot yet
    WindowsImage *image = &win_engine.image;
    KernelProgram program = {0};
    int error = kernel_exec_copy(&win_engine.kernel_files, &image->memory, args[0], args[1], args[2], &program.exec);
    if (!error) error = kernel_program_prepare(&win_engine.kernel_files, GUEST_AARCH64, &program);
    WindowsImage candidate;
    GuestAddress entry, sp;
    // A program that needs the old one's addresses (a static program linked where this one is) is
    // built once the old one is gone, past the point of no return (windows_image_exec_overlaps).
    int replace = !error && windows_image_exec_overlaps(&program, image);
    if (!error && !replace) error = windows_image_exec_build(&win_loader, &program, image, &candidate, &entry, &sp);
    if (error) {
        kernel_program_release(&program);
        return error;
    }
    for (size_t index = 0; index < image->memory.region_count; ++index)
        invalidate_range_locked(image->memory.regions[index].start.value, (size_t)image->memory.regions[index].size);
    invalidate_range_locked(image->memory.stack.start.value, (size_t)image->memory.stack.size);
    if (replace) {
        windows_image_exec_clear(image);
        // As Linux, a failure from here on ends the process with SIGSEGV.
        if (windows_image_exec_build(&win_loader, &program, image, &candidate, &entry, &sp)) ExitProcess(139);
    }
    windows_image_exec_commit(image, &candidate, &win_engine.program, &program, &win_engine.mounts.vfs,
                              &win_engine.files, &thread->guest.task);
    win_engine.process.vdso_sigreturn = guest_vdso_arm64_sigreturn(image->vdso).value;
    thread->guest.clear_tid = 0;
    set_entry_state(thread, entry, sp);
    return 0;
}

// ---- System calls -------------------------------------------------------------------------------

static int64_t clone_thread(WinThread *parent, const uint64_t args[6]);


// This worker has no instance (it is its only process): its AF_UNIX socket pairs are the core's
// over an area of its own, made at the first (core/net/unix_socket.h). No other process wakes it.
static KernelUnix *private_unix_sockets(void) {
    static KernelUnix view;
    static KernelWake wake;
    static KernelProcessTable table = {.self = 1};
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static int ready;
    BOOL pending;
    if (!InitOnceBeginInitialize(&once, 0, &pending, NULL)) return NULL;
    if (pending) {
        KernelUnixArea *area = calloc(1, sizeof(*area));
        KernelUnixData *data = calloc(1, sizeof(*data));
        if (area && data) {
            kernel_unix_format(area);
            kernel_wake_init(&wake, NULL, &table, NULL, NULL);
            kernel_unix_attach(&view, area, data, &table, &wake);
            ready = 1;
        } else {
            free(area);
            free(data);
        }
        InitOnceComplete(&once, 0, NULL);
    }
    return ready ? &view : NULL;
}

static int64_t win_operation(KernelTask *task, GuestOperation op, const uint64_t args[6]) {
    WinThread *thread = thread_of(task);
    GuestMemory *memory = &win_engine.image.memory;
    switch (op) {
    case GUEST_GETPID: return task->process->pid;
    case GUEST_GETTID: return thread->guest.tid;
    case GUEST_SET_TID_ADDRESS:
        if (args[0] && ((args[0] & 3) ||
                        guest_memory_prefix(memory, (GuestAddress){args[0]}, sizeof(uint32_t), GUEST_WRITE) !=
                            sizeof(uint32_t)))
            return -LINUX_EFAULT;
        thread->guest.clear_tid = args[0];
        return thread->guest.tid;
    case GUEST_CLONE_THREAD: return clone_thread(thread, args);
    case GUEST_GETPPID: return 0; // the instance's only process: its parent is outside it
    case GUEST_EXECVE: return exec_guest(thread, args);
    case GUEST_BRK: return (int64_t)win_engine.image.brk;
    case GUEST_FUTEX:
        return kernel_futex_op(&win_engine.futex, memory, args, &win_arm64_hooks);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY:
        return linux_clock_operation(memory, op, args, windows_sample_clock);
    case GUEST_NANOSLEEP:
        return windows_nanosleep_guest(memory, args[0], args[1], &win_arm64_hooks);
    case GUEST_CLOCK_NANOSLEEP:
        return windows_clock_nanosleep_guest(memory, args, &win_arm64_hooks);
    case GUEST_PIPE: {
        int fds[2];
        if (guest_memory_prefix(memory, (GuestAddress){args[0]}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
            return -LINUX_EFAULT;
        int err = windows_pipe_create(&win_engine.files, args[1], &win_arm64_hooks, fds);
        if (err) return err;
        memcpy(guest_memory_data(memory, args[0]), fds, sizeof(fds));
        return 0;
    }
    case GUEST_SOCKETPAIR: {
        enum { LINUX_AF_UNIX = 1 };
        if (args[0] != LINUX_AF_UNIX) return -LINUX_EAFNOSUPPORT;
        if (args[2] != 0 && args[2] != LINUX_AF_UNIX) return -LINUX_EPROTONOSUPPORT;
        int fds[2];
        if (guest_memory_prefix(memory, (GuestAddress){args[3]}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
            return -LINUX_EFAULT;
        KernelUnix *view = private_unix_sockets();
        if (!view) return -LINUX_ENOMEM;
        int err = kernel_unix_socketpair_files(view, &win_engine.files, (uint32_t)args[1], fds);
        if (err) return err;
        memcpy(guest_memory_data(memory, args[3]), fds, sizeof(fds));
        return 0;
    }
    case GUEST_TIMERFD_CREATE:
        return kernel_timerfd_create(&win_engine.files, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET:
        return kernel_timerfd_settime_guest(&win_engine.files, memory, args);
    case GUEST_TIMERFD_GET:
        return kernel_timerfd_gettime_guest(&win_engine.files, memory, args);
    case GUEST_GETRANDOM: {
        size_t n = guest_memory_prefix(memory, (GuestAddress){args[0]}, (size_t)args[1], GUEST_WRITE);
        if (!n) return -LINUX_EFAULT;
        int err = windows_get_random(guest_memory_data(memory, args[0]), n);
        return err ? err : (int64_t)n;
    }
    case GUEST_MMAP:
        return windows_image_mmap(&win_loader, &win_engine.image, &win_engine.files, args);
    case GUEST_MPROTECT: {
        invalidate_range_locked(args[0], (size_t)args[1]);
        return windows_mprotect(memory, &win_engine.image.allocations, args[0], args[1], args[2]);
    }
    case GUEST_MSYNC: return windows_msync(memory, &win_engine.image.allocations, args[0], args[1], args[2]);
    case GUEST_MUNMAP: {
        invalidate_range_locked(args[0], (size_t)args[1]);
        return windows_munmap(memory, &win_engine.image.allocations, args[0], args[1]);
    }
    case GUEST_MREMAP: {
        if (args[1]) invalidate_range_locked(args[0], (size_t)args[1]);
        return windows_mremap(memory, &win_engine.image.allocations, args);
    }
    case GUEST_MADVISE: {
        invalidate_range_locked(args[0], (size_t)args[1]);
        return windows_madvise(memory, &win_engine.image.allocations, args[0], args[1], args[2]);
    }
    case GUEST_YIELD:
        SwitchToThread();
        return 0;
    default:
        return -LINUX_ENOSYS;
    }
}

// The process's files are on core's mount table (core/sys_file.h): core answers every file system
// call, and the worker only says what is mounted where (windows/mounts.h).
static const GuestHost win_guest_host = {
    .files = &win_engine.files,
    .kernel_files = &win_engine.kernel_files,
    .operation = win_operation,
    .events = &windows_fd_events,
};

static WinThread *alloc_thread_state(void) {
    WinThread *st = _aligned_malloc(sizeof(*st), 64);
    if (!st) return NULL;
    memset(st, 0, sizeof(*st));
    st->dispatch_stack = VirtualAlloc(NULL, WIN_DISPATCH_STACK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!st->dispatch_stack) { _aligned_free(st); return NULL; }
    st->arch.dispatch_sp = (unsigned char *)st->dispatch_stack + WIN_DISPATCH_STACK_SIZE;
    st->arch.fixed_bias = win_engine.fixed_bias;
    st->arch.table_base = (uintptr_t)shadow_table;
    return st;
}

static void free_thread_state(WinThread *st) {
    VirtualFree(st->dispatch_stack, 0, MEM_RELEASE);
    _aligned_free(st);
}

static DWORD WINAPI win_thread_entry(LPVOID param) {
    WinThread *st = param;
    AcquireSRWLockExclusive(&win_engine.lock);
    uintptr_t shadow = enter_guest_pc_locked(&st->arch, st->start_pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow) ExitProcess(139);
    aarch64_shadow_enter_asm(&st->arch, shadow);
}

// GUEST_CLONE_THREAD: core/ checked the flags and writes the tid words (core/sys_task.h); args
// are KernelCloneArgs. The child starts with the parent's registers at the call, which
// win_engine.lock keeps it from running before the call returns.
static int64_t clone_thread(WinThread *parent, const uint64_t args[6]) {
    WinThread *child = alloc_thread_state();
    if (!child) return -LINUX_ENOMEM;
    child->start_pc = aarch64_shadow_load_context(&child->arch, parent->guest.task.regs);
    child->arch.saved_x[0] = 0;
    if (args[1]) child->arch.saved_sp = args[1];
    child->arch.tls = (args[0] & KERNEL_CLONE_SETTLS) ? args[4] : parent->arch.tls;
    if (args[0] & KERNEL_CLONE_CHILD_CLEARTID) child->guest.clear_tid = args[3];
    uint32_t tid = windows_thread_add(&child->guest, &parent->guest, 0);
    HANDLE native = CreateThread(NULL, 0, win_thread_entry, child, 0, NULL);
    if (!native) {
        windows_thread_remove(&child->guest);
        free_thread_state(child);
        return -LINUX_EAGAIN;
    }
    __atomic_store_n(&child->host, native, __ATOMIC_RELEASE);
    kernel_task_link(&child->guest.task); // under the worker's lock; it can be interrupted now
    return tid;
}

static void dump_stats_if_enabled(void) {
    if (!win_engine.stats) return;
    fprintf(stderr, "elfrun-win-arm64 stats: syscalls=%llu pages=%llu indirect_misses=%llu direct_patches=%llu\n",
            (unsigned long long)win_engine.syscalls, (unsigned long long)win_engine.translated_pages,
            (unsigned long long)win_engine.indirect_misses, (unsigned long long)win_engine.direct_patches);
}

// exit and exit_group, with win_engine.lock held. The thread's state stays allocated: its
// dispatch stack is the one this runs on.
static _Noreturn void exit_guest(WinThread *thread, GuestSyscallResult result) {
    if (result.exited == GUEST_EXIT_PROCESS) {
        dump_stats_if_enabled();
        ExitProcess((UINT)result.value);
    }
    windows_thread_clear_tid(&thread->guest, &win_engine.futex);
    if (!windows_thread_remove(&thread->guest)) {
        dump_stats_if_enabled();
        ExitProcess((UINT)result.value);
    }
    kernel_task_unlink(&thread->guest.task); // which wakes a freeze waiting for it
    HANDLE host = thread->host;
    __atomic_store_n(&thread->host, NULL, __ATOMIC_RELEASE); // out of the registry: no kick uses it
    if (host) CloseHandle(host);
    ReleaseSRWLockExclusive(&win_engine.lock);
    ExitThread(0);
}

// The thread's system call, `next_pc` after its SVC. core/ runs it and ends it
// (kernel_syscall_exit) in a GuestContext of the thread's state: the result, a restart, signal
// handlers; the state and the pc to continue at come back from it. A successful execve set the
// state and pc of the new program itself.
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    WinThread *thread = (WinThread *)arch_state;
    KernelTask *task = &thread->guest.task;
    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    GuestSyscall call = {
        .number = regs.x[8],
        .args = {regs.x[0], regs.x[1], regs.x[2], regs.x[3], regs.x[4], regs.x[5]},
        .regs = &regs,
    };

    AcquireSRWLockExclusive(&win_engine.lock);
    ++win_engine.syscalls;
    GuestSyscallResult result = linux_aarch64_syscall(task, &win_guest_host, &call);
    if (result.exited) exit_guest(thread, result);
    uint64_t pc;
    if (call.number == 221 && result.value == 0) {
        pc = thread->start_pc;
    } else {
        kernel_syscall_exit(task, call.number, result.value);
        kernel_signal_park(task, &regs); // the process is frozen (kernel_signal_freeze)
        task->regs = NULL;
        pc = aarch64_shadow_load_context(arch_state, &regs);
    }
    uintptr_t shadow = enter_guest_pc_locked(arch_state, pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow) fatal_stop(pc, pc, 139, "invalid continuation PC");
    return shadow;
}

static LONG CALLBACK win_veh_handler(PEXCEPTION_POINTERS info) {
    DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2 &&
        info->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t raw = info->ExceptionRecord->ExceptionInformation[1];
        uint64_t gaddr = (win_engine.redirect_low_window && raw >= win_engine.reservation &&
                          raw < win_engine.reservation + win_engine.reservation_size)
                         ? (uint64_t)(raw - win_engine.fixed_bias) : (uint64_t)raw;
        uint64_t gpage = gaddr & ~(uint64_t)(FN_PAGE_SIZE - 1);
        AcquireSRWLockExclusive(&win_engine.lock);
        for (size_t i = 0; i < win_engine.watch_count; ++i) {
            if (win_engine.watches[i].page == gpage && win_engine.watches[i].protected) {
                evict_page_from_table(gpage);
                DWORD old_prot;
                VirtualProtect(guest_memory_data(&win_engine.image.memory, gpage), FN_PAGE_SIZE, PAGE_READWRITE,
                               &old_prot);
                win_engine.watches[i].protected = 0;
                ReleaseSRWLockExclusive(&win_engine.lock);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        ReleaseSRWLockExclusive(&win_engine.lock);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- Start (windows/worker.h) -------------------------------------------------------------------

static int reject(const char *message) {
    fprintf(stderr, "elfrun-win-arm64: %s\n", message);
    return 125;
}

static int64_t win_vfs_pid(void) { return (int64_t)GetCurrentProcessId(); }
static int64_t win_vfs_ppid(void) { return 0; }

// The process, with nothing in it yet (start_guest, restore_guest). NULL, or what failed.
static const char *open_process(void) {
    win_engine.process = (KernelProcess){
        .machine = GUEST_AARCH64, .pid = (int32_t)GetCurrentProcessId(), .abi = &guest_abi_aarch64,
        .memory = &win_engine.image.memory};
    win_engine.process.locks.host = &win_arm64_hooks; // KERNEL_LOCKS_HOST: win_engine.lock
    if (windows_signals_init(&win_engine.process, &win_arm64_hooks)) return "cannot set up signals";
    windows_threads_set_kick(kick_thread);
    return NULL;
}

static void thread_state(void *host, KernelTask *task, uint64_t *tls, uint64_t *clear_child_tid) {
    (void)host;
    WinThread *thread = thread_of(task);
    *tls = thread->arch.tls;
    *clear_child_tid = thread->guest.clear_tid;
}

static const WindowsSnapshotProcess snapshot_process = {
    .process = &win_engine.process, .files = &win_engine.kernel_files, .image = &win_engine.image,
    .proc = &win_engine.mounts.vfs.proc, .program = &win_engine.program, .cpu = &win_engine.cpu,
    .isa = &win_engine.isa, .thread_state = thread_state};

// The process's first thread runs guest code from its start_pc, the others started already
// (waiting for win_engine.lock, which this holds); and the control channel answers. Returns only
// if it cannot.
static int run_main_thread(WinThread *main_thread, const WindowsWorkerOptions *options) {
    if (!AddVectoredExceptionHandler(1, win_veh_handler)) return reject("cannot register the write-watch handler");
    exec_hooks_set(&win_exec_hooks);
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_thread->host,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                         FALSE, 0))
        return reject("cannot open the guest's first thread");
    kernel_task_link(&main_thread->guest.task);
    if (windows_snapshot_control(options->control, &snapshot_process)) return reject("cannot start the control channel");
    win_engine.started = 1;
    uint64_t pc = main_thread->start_pc;
    uintptr_t shadow_entry = enter_guest_pc_locked(&main_thread->arch, pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow_entry) fatal_stop(pc, pc, 139, "cannot translate entry");
    aarch64_shadow_enter_asm(&main_thread->arch, shadow_entry);
}

// ---- Snapshots (core/snapshot.h, refactor/11-snapshot.md) ----------------------------------------
//
// As the x64 shadow worker's (windows/worker.c), through the same shared code (windows/snapshot.h):
// the control channel freezes every thread where it reaches the kernel (handle_syscall) or at its
// safe point, which a kick steers it to (kick_thread, aarch64_shadow_handle_async_signal); `--restore
// FILE` continues a process this worker or the macOS worker froze. Only the registers are the
// engine's (aarch64_shadow_thread_restore). A fixed-address program whose addresses Windows had
// taken runs from the low window (place_fixed), which a restore does not open: its snapshot is
// refused ("a mapping of the snapshot lies outside the guest's window"), as on the x64 worker.

// The threads of the process being restored, the first one first.
static KernelSnapshotRestoredThreads restoring;

// KernelSnapshotRestore.thread: a thread of the registry with the snapshot's tid, not running.
// Mirror: windows/worker.c:restore_thread
static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    (void)restore;
    WinThread *thread = alloc_thread_state();
    if (!thread) return -LINUX_ENOMEM;
    if (kernel_snapshot_threads_add(&restoring, thread, record)) {
        free_thread_state(thread);
        return -LINUX_ENOMEM;
    }
    if (restoring.count == 1) {
        windows_threads_start(&thread->guest, &win_engine.process);
        thread->guest.tid = record->tid; // the process's first thread may have ended before
    } else {
        windows_thread_add(&thread->guest, &((WinThread *)restoring.threads[0].thread)->guest, record->tid);
    }
    thread->arch.tls = record->tls;
    thread->guest.clear_tid = record->clear_child_tid;
    *task = &thread->guest.task;
    return 0;
}

// Continues the process the snapshot `options->snapshot` holds, with win_engine.lock held. Returns
// only if it cannot.
// Mirror: windows/worker.c:restore_guest
static int restore_guest(const WindowsWorkerOptions *options) {
    const char *failure = open_process();
    if (failure) return reject(failure);
    char message[320];
    failure = windows_snapshot_restore(options->snapshot, &snapshot_process, options->remap, &aarch64_isa_translator,
                                       restore_thread, &restoring, &win_engine.isa, message, sizeof(message));
    if (failure) return reject(failure);
    guest_cpu_features_text(&win_engine.cpu, win_engine.cpu_features, sizeof(win_engine.cpu_features));
    for (size_t index = 0; index < restoring.count; ++index) {
        WinThread *thread = restoring.threads[index].thread;
        if (aarch64_shadow_thread_restore(&thread->arch, restoring.threads[index].regs,
                                          restoring.threads[index].regs_size, thread->arch.tls, &thread->start_pc))
            return reject("cannot restore the snapshot: a thread's registers are damaged");
    }
    WinThread *main_thread = restoring.threads[0].thread;
    for (size_t index = 1; index < restoring.count; ++index) {
        WinThread *thread = restoring.threads[index].thread;
        HANDLE native = CreateThread(NULL, 0, win_thread_entry, thread, 0, NULL); // waits for the lock
        if (!native) return reject("cannot start a thread of the snapshot");
        __atomic_store_n(&thread->host, native, __ATOMIC_RELEASE);
        kernel_task_link(&thread->guest.task);
    }
    kernel_snapshot_threads_release(&restoring);
    return run_main_thread(main_thread, options);
}

// Runs win_engine.program, prepared, as the process's first program, with win_engine.lock held.
// Returns only if it cannot.
static int start_guest(const WindowsWorkerOptions *options) {
    GuestMemory *memory = &win_engine.image.memory;
    size_t page = memory->page_size;
    unsigned char *stack = windows_guest_alloc(memory, 0, page + WIN_GUEST_STACK_SIZE, MEM_RESERVE | MEM_COMMIT,
                                               PAGE_READWRITE);
    DWORD previous;
    if (!stack || !VirtualProtect(stack, page, PAGE_NOACCESS, &previous)) return reject("cannot allocate the guest stack");
    stack += page; // below it, a guard page
    memory->stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = WIN_GUEST_STACK_SIZE, .permissions = GUEST_READ | GUEST_WRITE};
    GuestAddress entry, sp;
    int error = windows_image_build(&win_loader, &win_engine.program, &win_engine.image, stack, &entry, &sp);
    if (error == -LINUX_E2BIG) return reject("guest arguments exceed stack capacity");
    if (error) return reject("cannot load the program into the AArch64 guest");

    const char *failure = open_process();
    if (failure) return reject(failure);
    win_engine.process.vdso_sigreturn = guest_vdso_arm64_sigreturn(win_engine.image.vdso).value;
    if (kernel_signal_set_cpu(&win_engine.process, &win_engine.cpu)) return reject("the guest's CPU has no signal frame layout");
    WinThread *main_thread = alloc_thread_state(); // after the program decided fixed_bias
    if (!main_thread) return reject("cannot allocate the main thread");
    windows_threads_start(&main_thread->guest, &win_engine.process);
    set_entry_state(main_thread, entry, sp);
    return run_main_thread(main_thread, options);
}

int windows_run_worker(const WindowsWorkerOptions *options) {
    int restoring_snapshot = options->snapshot != INVALID_HANDLE_VALUE;
    if (!restoring_snapshot && !options->argc) return reject("worker requires a guest program");
    linux_trace_set_mask(linux_trace_parse_env(options->trace));
    win_engine.stats = options->stats;
    if (kernel_identity_setup(options->user, options->allow_setuid ? "1" : NULL))
        return reject("--user takes UID or UID:GID");
    // The CPU the guest is shown: a named baseline is also its instruction set, which the
    // translator holds it to (arch/aarch64/insn_isa.h).
    int baseline = options->cpu ? guest_cpu_baseline_parse(GUEST_AARCH64, options->cpu)
                                : (int)guest_cpu_default_baseline(GUEST_AARCH64);
    if (baseline < 0) return reject("unknown CPU baseline");
    const char *cpu_failure = guest_isa_choose(&aarch64_isa_translator, (GuestCpuBaseline)baseline, &win_engine.cpu,
                                               &win_engine.isa, NULL);
    if (cpu_failure) return reject(cpu_failure);
    guest_cpu_features_text(&win_engine.cpu, win_engine.cpu_features, sizeof(win_engine.cpu_features));
    if (options->insn_policy) return reject("--insn-policy sets the x86-64 engine's policy");
    InitializeSRWLock(&win_engine.lock);
    // Held until the guest runs: opening the program can block, which drops it (win_arm64_hooks).
    AcquireSRWLockExclusive(&win_engine.lock);
    kernel_futex_init(&win_engine.futex);

    guest_fd_table_init(&win_engine.files);
    windows_events_init(&win_engine.files, &win_engine.lock, NULL);
    const char *failure = windows_image_set_page_size(&win_engine.image, &guest_abi_aarch64);
    if (!failure) failure = windows_mounts_from_options(&win_engine.mounts, options);
    if (!failure)
        failure = windows_mounts_mount(&win_engine.mounts, &win_engine.kernel_files, &win_engine.files, GUEST_AARCH64,
                                       &win_engine.image.memory, win_vfs_pid, win_vfs_ppid, &win_arm64_hooks);
    if (failure) return reject(failure);
    win_engine.mounts.vfs.proc.cpu_features = win_engine.cpu_features;
    // The snapshot has the descriptors, the standard streams among them, and the CPU.
    if (restoring_snapshot) return restore_guest(options);
    if (windows_files_install_standard(&win_engine.files, &win_arm64_hooks))
        return reject("cannot duplicate worker standard streams");
    int error = windows_image_open_program(&win_loader, options, &win_engine.kernel_files, &win_engine.mounts.vfs,
                                           &win_engine.program);
    if (error) {
        char message[64];
        snprintf(message, sizeof(message), "cannot run the guest program (Linux errno %d)", -error);
        return reject(message);
    }
    return start_guest(options);
}

// This worker does not fork (GUEST_FORK is ENOSYS), so no snapshot is ever made for a child of it.
int windows_run_fork(HANDLE section) {
    CloseHandle(section);
    return reject("the AArch64 worker cannot start fork children");
}
