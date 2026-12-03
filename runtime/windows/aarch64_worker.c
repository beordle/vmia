#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include "../abi/guest_abi.h"
#include "../core/epoll.h"
#include "../core/errno_map.h"
#include "../core/file_io.h"
#include "../core/futex.h"
#include "../core/guest.h"
#include "../core/pipe.h"
#include "../core/sha256.h"
#include "../core/sys_signal.h"
#include "../core/sys_task.h"
#include "../core/task.h"
#include "../core/vdso.h"
#include "../engine/shadow/aarch64.h"
#include "fd_events.h"
#include "host_file.h"
#include "host_pipe.h"
#include "memory.h"
#include "rootfs.h"
#include "signals.h"
#include "threads.h"
#include "win_hal.h"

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

static const uint64_t win_arm64_hwcap = (UINT64_C(1) << 0) | (UINT64_C(1) << 1) |
    (UINT64_C(1) << 3) | (UINT64_C(1) << 4) | (UINT64_C(1) << 5) |
    (UINT64_C(1) << 6) | (UINT64_C(1) << 7);

typedef struct WinThread {
    AArch64ThreadState arch; // Must be first so AArch64ThreadState* == WinThread*.
    void *dispatch_stack;
    WindowsGuestThread guest;
    uint64_t start_pc;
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

static struct {
    KernelProcess process; // its memory is `memory`
    GuestMemory memory;
    GuestFdTable files;
    WindowsAllocation *allocations;
    SRWLOCK lock;
    SRWLOCK fd_lock;
    KernelFutexTable futex;
    uintptr_t reservation;
    size_t reservation_size;
    uintptr_t fixed_bias;
    int redirect_low_window;
    _Atomic(WinCodeBank *) banks;
    _Atomic(uint64_t) next_gen;
    WinWatch *watches;
    size_t watch_count, watch_capacity;
    WinDirectPatch *patches;
    size_t patch_count, patch_capacity;
    uint64_t brk;
    uint64_t translated_pages, indirect_misses, direct_patches, syscalls;
    int trace;
} win_engine;

static size_t table_index(uint64_t guest_page) {
    return (size_t)((guest_page >> FN_PAGE_SHIFT) & (FN_TABLE_SIZE - 1));
}

static DWORD win_data_prot(unsigned guest) {
    if (guest & GUEST_WRITE) return PAGE_READWRITE;
    if (guest & (GUEST_READ | GUEST_EXEC)) return PAGE_READONLY;
    return PAGE_NOACCESS;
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
            VirtualProtect(guest_memory_data(&win_engine.memory, win_engine.watches[i].page),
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
        void *host = guest_memory_data(&win_engine.memory, guest_page);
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
    const uint32_t *source = guest_memory_data(&win_engine.memory, guest_page);
    int immutable = page_is_immutable(&win_engine.memory, guest_page);
    int writable = guest_memory_prefix(&win_engine.memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_WRITE) == FN_PAGE_SIZE;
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
        .immutable = immutable,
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
    if (guest_memory_prefix(&win_engine.memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_EXEC) != FN_PAGE_SIZE)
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
    if (shadow && page_is_immutable(&win_engine.memory, target_page)) {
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

// Entry point of the shared async-signal trampoline (arch/aarch64/shadow_entry.S).
// This worker delivers signals only where a system call ends (kernel_syscall_exit) and never
// redirects a thread there, so resuming at the interrupted guest PC is the complete contract.
uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *state, uint64_t guest_pc) {
    AcquireSRWLockExclusive(&win_engine.lock);
    uintptr_t shadow = enter_guest_pc_locked(state, guest_pc);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow) fatal_stop(guest_pc, guest_pc, 139, "invalid async signal target PC");
    return shadow;
}

void aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind) {
    (void)state;
    if (kind == FN_TRAP_RAW_SVC) fatal_stop(guest_pc, 0, 132, "expected Linux SVC");
    if (kind == FN_TRAP_BRK) fatal_stop(guest_pc, guest_pc, 133, "guest BRK");
    fatal_stop(guest_pc, guest_pc, 132, "unsupported instruction");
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

// A transfer of an open file with KernelFileOps, such as a Windows file (host_file.h), which drops
// the locks itself while it waits.
static int64_t file_transfer(const void *context, GuestFdResource resource, void *buffer, size_t size,
                             int writing) {
    return writing ? kernel_file_write(resource, buffer, size, context) : kernel_file_read(resource, buffer, size, context);
}

// F_GETFL and F_SETFL of a Windows file, of which only O_NONBLOCK changes; other commands are EINVAL.
static int64_t file_fcntl(const GuestFdResource *resource, unsigned command, uint64_t value) {
    enum { F_GETFL = 3, F_SETFL = 4 };
    int flags = resource->ops->get_flags(resource->metadata);
    if (command == F_GETFL) return flags;
    if (command != F_SETFL) return -LINUX_EINVAL;
    return resource->ops->set_flags(resource->metadata,
                                    ((unsigned)flags & ~KOPEN_NONBLOCK) | ((unsigned)value & KOPEN_NONBLOCK));
}

static int64_t win_rw(GuestFdResource resource, GuestAddress start, size_t size, int writing) {
    if (windows_events_is_virtual(resource))
        return windows_events_io(resource, start, size, writing, &win_engine.memory);
    if (windows_rootfs_is_file(resource))
        return writing ? -9 : windows_rootfs_read(resource, guest_memory_data(&win_engine.memory, start.value), size);
    return guest_stream_rw(&win_engine.memory, resource, start, size, writing, file_transfer, &win_arm64_hooks);
}

static int64_t win_writev(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    if (windows_file_handle(&resource))
        return guest_stream_writev(&win_engine.memory, resource, vectors, count, file_transfer, &win_arm64_hooks);
    int64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!vectors[i].length) continue;
        int64_t n = win_rw(resource, vectors[i].base, (size_t)vectors[i].length, 1);
        if (n < 0) return total ? total : n;
        total += n;
        if ((uint64_t)n < vectors[i].length) break;
    }
    return total;
}

static int64_t win_readv(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    if (windows_file_handle(&resource))
        return guest_stream_readv(&win_engine.memory, resource, vectors, count, file_transfer, &win_arm64_hooks);
    int64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!vectors[i].length) continue;
        int64_t n = win_rw(resource, vectors[i].base, (size_t)vectors[i].length, 0);
        if (n < 0) return total ? total : n;
        total += n;
        if ((uint64_t)n < vectors[i].length) break;
    }
    return total;
}

static int64_t clone_thread(WinThread *parent, const uint64_t args[6]);

static int64_t win_operation(KernelTask *task, GuestOperation op, const uint64_t args[6]) {
    WinThread *thread = thread_of(task);
    switch (op) {
    case GUEST_GETPID: return task->process->pid;
    case GUEST_GETTID: return thread->guest.tid;
    case GUEST_SET_TID_ADDRESS:
        if (args[0] && ((args[0] & 3) ||
                        guest_memory_prefix(&win_engine.memory, (GuestAddress){args[0]}, sizeof(uint32_t),
                                            GUEST_WRITE) != sizeof(uint32_t)))
            return -LINUX_EFAULT;
        thread->guest.clear_tid = args[0];
        return thread->guest.tid;
    case GUEST_CLONE_THREAD: return clone_thread(thread, args);
    case GUEST_GETPPID: return 1;
    case GUEST_BRK: return (int64_t)win_engine.brk;
    case GUEST_FUTEX:
        return kernel_futex_op(&win_engine.futex, &win_engine.memory, args, &win_arm64_hooks);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY:
        return linux_clock_operation(&win_engine.memory, op, args, windows_sample_clock);
    case GUEST_NANOSLEEP:
        return windows_nanosleep_guest(&win_engine.memory, args[0], args[1], &win_arm64_hooks);
    case GUEST_CLOCK_NANOSLEEP:
        return (args[0] > 1 || args[1]) ? -LINUX_ENOSYS
                                        : windows_nanosleep_guest(&win_engine.memory, args[2], args[3], &win_arm64_hooks);
    case GUEST_PIPE: {
        int fds[2];
        if (guest_memory_prefix(&win_engine.memory, (GuestAddress){args[0]}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
            return -LINUX_EFAULT;
        int err = windows_pipe_create(&win_engine.files, args[1], &win_arm64_hooks, fds);
        if (err) return err;
        memcpy(guest_memory_data(&win_engine.memory, args[0]), fds, sizeof(fds));
        return 0;
    }
    case GUEST_SOCKETPAIR: {
        enum { LINUX_AF_UNIX = 1, LINUX_SOCK_NONBLOCK = 04000, LINUX_SOCK_CLOEXEC = 02000000 };
        if (args[0] != LINUX_AF_UNIX) return -LINUX_EAFNOSUPPORT;
        if (args[2] != 0) return -LINUX_EPROTONOSUPPORT;
        int fds[2];
        if (guest_memory_prefix(&win_engine.memory, (GuestAddress){args[3]}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
            return -LINUX_EFAULT;
        uint64_t of = ((args[1] & LINUX_SOCK_NONBLOCK) ? KOPEN_NONBLOCK : 0) |
                      ((args[1] & LINUX_SOCK_CLOEXEC) ? KOPEN_CLOEXEC : 0);
        int err = kernel_socketpair_create(&win_engine.files, (int)(args[1] & 0xff), of, fds);
        if (err) return err;
        memcpy(guest_memory_data(&win_engine.memory, args[3]), fds, sizeof(fds));
        return 0;
    }
    case GUEST_TIMERFD_CREATE:
        return kernel_timerfd_create(&win_engine.files, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET:
        return windows_timerfd_settime_guest(&win_engine.files, &win_engine.memory, args);
    case GUEST_TIMERFD_GET:
        return windows_timerfd_gettime_guest(&win_engine.files, &win_engine.memory, args);
    case GUEST_FCNTL: {
        const GuestFdResource *fd = guest_fd_get(&win_engine.files, (int)(uint32_t)args[0]);
        if (fd && windows_events_is_virtual(*fd)) return windows_kernel_fd_fcntl(*fd, (unsigned)args[1], args[2]);
        return fd && windows_file_handle(fd) ? file_fcntl(fd, (unsigned)args[1], args[2]) : -LINUX_EINVAL;
    }
    case GUEST_IOCTL: {
        const GuestFdResource *fd = guest_fd_get(&win_engine.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        return windows_events_is_virtual(*fd)
                   ? windows_kernel_fd_ioctl(&win_engine.memory, *fd, (uint32_t)args[1], args[2])
                   : -LINUX_ENOTTY;
    }
    case GUEST_GETRANDOM: {
        size_t n = guest_memory_prefix(&win_engine.memory, (GuestAddress){args[0]}, (size_t)args[1], GUEST_WRITE);
        if (!n) return -LINUX_EFAULT;
        int err = windows_get_random(guest_memory_data(&win_engine.memory, args[0]), n);
        return err ? err : (int64_t)n;
    }
    case GUEST_MMAP: {
        int64_t r = windows_mmap(&win_engine.memory, &win_engine.allocations, args);
        if (r >= 0 && (args[3] & 0x10)) invalidate_range_locked(args[0], (size_t)args[1]);
        return r;
    }
    case GUEST_MPROTECT: {
        invalidate_range_locked(args[0], (size_t)args[1]);
        return windows_mprotect(&win_engine.memory, args[0], args[1], args[2]);
    }
    case GUEST_MUNMAP: {
        invalidate_range_locked(args[0], (size_t)args[1]);
        return windows_munmap(&win_engine.memory, &win_engine.allocations, args[0], args[1]);
    }
    case GUEST_MREMAP: {
        if (args[1]) invalidate_range_locked(args[0], (size_t)args[1]);
        return windows_mremap(&win_engine.memory, &win_engine.allocations, args);
    }
    case GUEST_MADVISE: {
        invalidate_range_locked(args[0], (size_t)args[1]);
        return windows_madvise(&win_engine.memory, args[0], args[1], args[2]);
    }
    case GUEST_YIELD:
        SwitchToThread();
        return 0;
    default:
        return -38;
    }
}


static const GuestHost win_guest_host = {
    .files = &win_engine.files,
    .rw = win_rw, .writev = win_writev, .readv = win_readv,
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
    uint32_t tid = windows_thread_add(&child->guest, &parent->guest);
    HANDLE native = CreateThread(NULL, 0, win_thread_entry, child, 0, NULL);
    if (!native) {
        windows_thread_remove(&child->guest);
        free_thread_state(child);
        return -LINUX_EAGAIN;
    }
    CloseHandle(native);
    return tid;
}

// exit and exit_group, with win_engine.lock held. The thread's state stays allocated: its
// dispatch stack is the one this runs on.
static _Noreturn void exit_guest(WinThread *thread, GuestSyscallResult result) {
    if (result.exited == GUEST_EXIT_PROCESS) ExitProcess((UINT)result.value);
    windows_thread_clear_tid(&thread->guest, &win_engine.futex);
    if (!windows_thread_remove(&thread->guest)) ExitProcess((UINT)result.value);
    ReleaseSRWLockExclusive(&win_engine.lock);
    ExitThread(0);
}

// The thread's system call, `next_pc` after its SVC. core/ runs it and ends it
// (kernel_syscall_exit) in a GuestContext of the thread's state: the result, a restart, signal
// handlers; the state and the pc to continue at come back from it.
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
    kernel_syscall_exit(task, call.number, result.value);
    uint64_t pc = aarch64_shadow_load_context(arch_state, &regs);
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
                VirtualProtect(guest_memory_data(&win_engine.memory, gpage), FN_PAGE_SIZE, PAGE_READWRITE, &old_prot);
                win_engine.watches[i].protected = 0;
                ReleaseSRWLockExclusive(&win_engine.lock);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        ReleaseSRWLockExclusive(&win_engine.lock);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static unsigned char *read_file_all(const char *path, size_t *out_size) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0) { CloseHandle(h); return NULL; }
    unsigned char *buf = malloc((size_t)sz.QuadPart);
    if (!buf) { CloseHandle(h); return NULL; }
    size_t got = 0;
    while (got < (size_t)sz.QuadPart) {
        DWORD chunk = (size_t)sz.QuadPart - got > (1 << 20) ? (1 << 20) : (DWORD)((size_t)sz.QuadPart - got);
        DWORD n = 0;
        if (!ReadFile(h, buf + got, chunk, &n, NULL) || !n) { free(buf); CloseHandle(h); return NULL; }
        got += n;
    }
    CloseHandle(h);
    *out_size = got;
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: elfrun-arm64.exe <aarch64-linux-elf> [args...]\n");
        return 2;
    }
    size_t elf_size = 0;
    unsigned char *elf_bytes = read_file_all(argv[1], &elf_size);
    if (!elf_bytes) { fprintf(stderr, "cannot read %s\n", argv[1]); return 125; }

    ElfImage plan = {0};
    const char *err = elf_plan_executable(elf_bytes, elf_size, GUEST_AARCH64, &plan);
    if (err) { fprintf(stderr, "ELF error: %s\n", err); return 125; }

    InitializeSRWLock(&win_engine.lock);
    InitializeSRWLock(&win_engine.fd_lock);
    kernel_futex_init(&win_engine.futex);
    guest_fd_table_init(&win_engine.files);
    windows_events_init_hooks(&win_engine.files, win_arm64_hooks);
    if (windows_files_install_standard(&win_engine.files, &win_arm64_hooks)) {
        fprintf(stderr, "cannot duplicate worker standard streams\n");
        return 125;
    }

    size_t page = FN_PAGE_SIZE;
    uint64_t mask = page - 1;
    GuestRegion *regions = calloc(plan.region_count + 1, sizeof(*regions));
    uint64_t bottom = UINT64_MAX, top = 0;
    for (size_t i = 0; i < plan.region_count; ++i) {
        uint64_t s = plan.regions[i].start.value & ~mask;
        uint64_t e = (plan.regions[i].start.value + plan.regions[i].size + mask) & ~mask;
        if (s < bottom) bottom = s;
        if (e > top) top = e;
        regions[i] = (GuestRegion){{s}, e - s, plan.regions[i].permissions};
    }

    // On Windows ARM64: try direct low-address mapping first (zero load/store overhead!),
    // otherwise reserve a 4 GiB relocated window and enable redirect_low_window = 1!
    unsigned char *base = NULL;
    if (plan.fixed) {
        base = VirtualAlloc((void *)(uintptr_t)bottom, (size_t)(top - bottom), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (base == (void *)(uintptr_t)bottom) {
            win_engine.redirect_low_window = 0;
            win_engine.fixed_bias = 0;
        } else {
            if (base) VirtualFree(base, 0, MEM_RELEASE);
            size_t rsize = (size_t)(WIN_GUARD_BYTES + WIN_LOW_WINDOW + WIN_GUARD_BYTES);
            unsigned char *rsv = VirtualAlloc(NULL, rsize, MEM_RESERVE, PAGE_NOACCESS);
            if (!rsv) { fprintf(stderr, "cannot reserve 4 GiB window\n"); return 125; }
            win_engine.reservation = (uintptr_t)rsv;
            win_engine.reservation_size = rsize;
            win_engine.fixed_bias = (uintptr_t)rsv + WIN_GUARD_BYTES;
            win_engine.redirect_low_window = 1;
            base = VirtualAlloc((void *)(win_engine.fixed_bias + bottom), (size_t)(top - bottom), MEM_COMMIT, PAGE_READWRITE);
            win_engine.memory.fixed_start = bottom;
            win_engine.memory.fixed_end = top;
            win_engine.memory.fixed_backing = base;
        }
    } else {
        base = VirtualAlloc(NULL, (size_t)(top - bottom), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        for (size_t i = 0; i < plan.region_count; ++i) regions[i].start.value += (uintptr_t)base - bottom;
        plan.entry.value += (uintptr_t)base - bottom;
        plan.phdr.value += (uintptr_t)base - bottom;
    }

    for (size_t i = 0; i < plan.region_count; ++i) {
        unsigned char *seg_dst = base + (regions[i].start.value - (plan.fixed ? bottom : (uintptr_t)base));
        uint64_t delta = plan.regions[i].start.value - (plan.regions[i].start.value & ~mask);
        if (plan.file_segments[i].size)
            memcpy(seg_dst + delta, elf_bytes + plan.file_segments[i].offset, (size_t)plan.file_segments[i].size);
        DWORD old_prot;
        VirtualProtect(seg_dst, (size_t)regions[i].size, win_data_prot(regions[i].permissions), &old_prot);
    }

    win_engine.memory.page_size = page;
    win_engine.memory.regions = regions;
    win_engine.memory.region_count = plan.region_count;
    win_engine.brk = top;

    GuestAddress vdso_addr = {0};
    unsigned char *vdso_page = VirtualAlloc(NULL, page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (vdso_page && guest_vdso_build(vdso_page, page, GUEST_AARCH64, 0xd4000001u) == 0) {
        uint64_t freq = 0, cnt = 0;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        int64_t mono_v[2] = {0}, rt_v[2] = {0};
        windows_sample_clock(1, 0, mono_v);
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(cnt));
        windows_sample_clock(0, 0, rt_v);
        uint64_t mono_ns = (uint64_t)mono_v[0] * UINT64_C(1000000000) + (uint64_t)mono_v[1];
        uint64_t rt_ns = (uint64_t)rt_v[0] * UINT64_C(1000000000) + (uint64_t)rt_v[1];
        guest_vdso_set_clock(vdso_page, freq, cnt, mono_ns, rt_ns);
        DWORD vdso_old;
        VirtualProtect(vdso_page, page, PAGE_READONLY, &vdso_old);
        vdso_addr.value = (uintptr_t)vdso_page;
        regions[plan.region_count] = (GuestRegion){vdso_addr, page, GUEST_READ | GUEST_EXEC};
        win_engine.memory.region_count = plan.region_count + 1;
    }

    unsigned char *stack = VirtualAlloc(NULL, page + WIN_GUEST_STACK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    DWORD old_prot;
    VirtualProtect(stack, page, PAGE_NOACCESS, &old_prot);
    stack += page;
    win_engine.memory.stack = (GuestRegion){{(uintptr_t)stack}, WIN_GUEST_STACK_SIZE, GUEST_READ | GUEST_WRITE};

    unsigned char random[16] = {0};
    BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    GuestAddress sp = {0};
    if (guest_initial_stack(&plan, win_engine.memory.stack, stack, page, (GuestAddress){0}, vdso_addr,
                            win_arm64_hwcap, random, argv[1], (size_t)(argc - 1), argv + 1, 0, NULL, &sp)) {
        fprintf(stderr, "initial stack setup failed\n");
        return 125;
    }

    AddVectoredExceptionHandler(1, win_veh_handler);
    win_engine.process = (KernelProcess){
        .machine = GUEST_AARCH64, .pid = (int32_t)GetCurrentProcessId(), .abi = &guest_abi_aarch64,
        .memory = &win_engine.memory, .vdso_sigreturn = guest_vdso_arm64_sigreturn(vdso_addr).value,
    };
    if (windows_signals_init(&win_engine.process, &win_arm64_hooks)) {
        fprintf(stderr, "cannot set up signals\n");
        return 125;
    }

    WinThread *main_t = alloc_thread_state();
    if (!main_t) { fprintf(stderr, "cannot allocate the main thread\n"); return 125; }
    windows_threads_start(&main_t->guest, &win_engine.process);
    main_t->arch.saved_sp = sp.value;
    AcquireSRWLockExclusive(&win_engine.lock);
    uintptr_t shadow_entry = enter_guest_pc_locked(&main_t->arch, plan.entry.value);
    ReleaseSRWLockExclusive(&win_engine.lock);
    if (!shadow_entry) fatal_stop(plan.entry.value, plan.entry.value, 139, "cannot translate entry");
    aarch64_shadow_enter_asm(&main_t->arch, shadow_entry);
}
