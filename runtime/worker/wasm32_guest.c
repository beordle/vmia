#include "wasm32_guest.h"

#include "core/event/kernel_lock.h"
#include "core/fd/sys_file.h"
#include "core/guest.h"
#include "core/linux_errno.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/util/debug_options.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <setjmp.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <libkern/OSCacheControl.h>
#endif
#endif

#define WASM32_FUTEX_BUCKETS 64u

typedef struct Wasm32GuestCtx {
    KernelTask *task;
    size_t argc;
    char *const *argv;
    size_t envc;
    char *const *envp;
    GuestMemory mem;
    GuestRegion region;
    const char *snap_out_path;
    uint64_t snap_after_writes;
    uint64_t stdout_writes;
    int snap_taken;
    uint8_t *jit_arena;
    size_t jit_arena_cap;
#if defined(_WIN32)
    CRITICAL_SECTION vm_lock;
    SRWLOCK futex_locks[WASM32_FUTEX_BUCKETS];
    CONDITION_VARIABLE futex_cvs[WASM32_FUTEX_BUCKETS];
#elif defined(__APPLE__) || defined(__linux__)
    pthread_mutex_t vm_lock;
    pthread_mutex_t futex_locks[WASM32_FUTEX_BUCKETS];
    pthread_cond_t futex_cvs[WASM32_FUTEX_BUCKETS];
#endif
} Wasm32GuestCtx;

static void sync_guest_memory(Wasm32GuestCtx *g, Wasm32Vm *vm) {
    size_t bytes = 0;
    uint8_t *base = wasm32_vm_memory(vm, &bytes);
    g->region.start = (GuestAddress){0};
    g->region.size = (uint64_t)bytes;
    g->region.permissions = GUEST_READ | GUEST_WRITE;
    g->mem.regions = &g->region;
    g->mem.region_count = 1;
    g->mem.page_size = 4096;
    g->mem.fixed_start = 0;
    g->mem.fixed_end = (uint64_t)bytes;
    g->mem.fixed_backing = base;
    g->mem.regions_index_disabled = 1;
    g->task->process->memory = &g->mem;
}

static int64_t pack_string_list(uint8_t *mem, size_t mem_bytes, uint32_t dst_addr, uint32_t cap,
                                size_t count, char *const items[]) {
    if (!dst_addr || !cap || (size_t)dst_addr >= mem_bytes) return 0;
    size_t avail = mem_bytes - dst_addr;
    if (cap > avail) cap = (uint32_t)avail;
    size_t pos = 0;
    for (size_t i = 0; i < count; ++i) {
        const char *s = items[i] ? items[i] : "";
        size_t n = strlen(s);
        if (pos + n + 1 > cap) break;
        memcpy(mem + dst_addr + pos, s, n);
        mem[dst_addr + pos + n] = '\0';
        pos += n + 1;
    }
    return (int64_t)pos;
}

static int64_t guest_syscall_cb(void *ctx, Wasm32Vm *vm, int64_t nr, int64_t a0, int64_t a1,
                                int64_t a2, int64_t a3, int64_t a4, int64_t a5,
                                int *exited, int *exit_code) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
    uint32_t nr32 = (uint32_t)nr;

    if (nr32 == 0x564d0005u) { // VNR_VMIA_GET_ARGS(kind: 0=argv, 1=envp, dst, cap)
        size_t mem_bytes = 0;
        uint8_t *mem = wasm32_vm_memory(vm, &mem_bytes);
        if (a0 == 0) return pack_string_list(mem, mem_bytes, (uint32_t)a1, (uint32_t)a2, g->argc, g->argv);
        if (a0 == 1) return pack_string_list(mem, mem_bytes, (uint32_t)a1, (uint32_t)a2, g->envc, g->envp);
        return -LINUX_EINVAL;
    }

    // Track stdout writes for deterministic snapshot trigger (--debug wasm-snap-out)
    if (nr == 64 /* write */ && a0 == 1 && a2 > 0) {
        g->stdout_writes++;
    } else if (nr == 66 /* writev */ && a0 == 1 && a2 > 0) {
        g->stdout_writes++;
    }

    GuestMemory *saved_mem = g->task->process->memory;
    GuestMachine saved_machine = g->task->process->machine;
    sync_guest_memory(g, vm);
    g->task->process->machine = GUEST_AARCH64;

    GuestSyscall call = {
        .number = (uint64_t)nr,
        .args = {(uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4, (uint64_t)a5},
        .regs = NULL,
        .seccomp_checked = 0,
    };
    GuestSyscallResult r = linux_aarch64_syscall(g->task, &call);
    if (!r.exited) {
        (void)kernel_syscall_exit(g->task, call.number, r.value);
    }
    kernel_lock_release(g->task);

    g->task->process->memory = saved_mem;
    g->task->process->machine = saved_machine;

    if (r.exited) {
        *exited = 1;
        *exit_code = (int)(r.value & 0xff);
        return 0;
    }
    return r.value;
}

static int guest_read_vfs_cb(void *ctx, const char *path, uint8_t **out_bytes, size_t *out_size) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
    if (!g->task || !g->task->process || !g->task->process->files) return -1;
    KernelFileBytes fb = {0};
    int err = kernel_files_load(g->task->process->files, path, &fb, NULL);
    if (err != 0 || !fb.data || fb.size == 0) {
        kernel_file_bytes_release(&fb);
        return -1;
    }
    uint8_t *copy = (uint8_t *)malloc(fb.size);
    if (!copy) {
        kernel_file_bytes_release(&fb);
        return -1;
    }
    memcpy(copy, fb.data, fb.size);
    *out_bytes = copy;
    *out_size = fb.size;
    kernel_file_bytes_release(&fb);
    return 0;
}

#if defined(__APPLE__) || defined(__linux__)
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int active;
    int req;             // 1 when control thread requests a live VMIAWASM v4 snapshot
    int ready;           // 1 when guest delivered snap_bytes and is paused awaiting resume
    int resume_decision; // 0 = waiting, 1 = continue, 2 = exit
    const uint8_t *snap_bytes;
    size_t snap_size;
} Wasm32CtlSnap;

static Wasm32CtlSnap g_wasm32_ctl_snap = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
};

static void wasm32_ctl_set_active(int on) {
    pthread_mutex_lock(&g_wasm32_ctl_snap.mu);
    g_wasm32_ctl_snap.active = on;
    if (!on) {
        g_wasm32_ctl_snap.req = 0;
        g_wasm32_ctl_snap.ready = 0;
        g_wasm32_ctl_snap.resume_decision = 0;
        g_wasm32_ctl_snap.snap_bytes = NULL;
        g_wasm32_ctl_snap.snap_size = 0;
        pthread_cond_broadcast(&g_wasm32_ctl_snap.cv);
    }
    pthread_mutex_unlock(&g_wasm32_ctl_snap.mu);
}

int wasm32_guest_is_active(void) {
    pthread_mutex_lock(&g_wasm32_ctl_snap.mu);
    int a = g_wasm32_ctl_snap.active;
    pthread_mutex_unlock(&g_wasm32_ctl_snap.mu);
    return a;
}

int wasm32_guest_take_snapshot(int (*emit)(void *context, const void *data, size_t size),
                               void *context, char *message, size_t capacity) {
    pthread_mutex_lock(&g_wasm32_ctl_snap.mu);
    if (!g_wasm32_ctl_snap.active) {
        pthread_mutex_unlock(&g_wasm32_ctl_snap.mu);
        if (message && capacity) snprintf(message, capacity, "wasm32 guest is not active");
        return -3; // -ESRCH
    }
    g_wasm32_ctl_snap.req = 1;
    g_wasm32_ctl_snap.ready = 0;
    g_wasm32_ctl_snap.resume_decision = 0;
    g_wasm32_ctl_snap.snap_bytes = NULL;
    g_wasm32_ctl_snap.snap_size = 0;
    while (g_wasm32_ctl_snap.active && !g_wasm32_ctl_snap.ready) {
        pthread_cond_wait(&g_wasm32_ctl_snap.cv, &g_wasm32_ctl_snap.mu);
    }
    if (!g_wasm32_ctl_snap.ready || !g_wasm32_ctl_snap.snap_bytes || g_wasm32_ctl_snap.snap_size == 0) {
        g_wasm32_ctl_snap.req = 0;
        pthread_mutex_unlock(&g_wasm32_ctl_snap.mu);
        if (message && capacity) snprintf(message, capacity, "wasm32 guest exited before snapshot completed");
        return -3; // -ESRCH
    }
    const uint8_t *bytes = g_wasm32_ctl_snap.snap_bytes;
    size_t sz = g_wasm32_ctl_snap.snap_size;
    pthread_mutex_unlock(&g_wasm32_ctl_snap.mu);

    // Stream the VMIAWASM v4 snapshot while the guest remains paused until resume_snapshot().
    int err = 0;
    size_t off = 0;
    while (off < sz && err == 0) {
        size_t chunk = (sz - off) > 65536u ? 65536u : (sz - off);
        err = emit(context, bytes + off, chunk);
        off += chunk;
    }
    if (err != 0) {
        if (message && capacity) snprintf(message, capacity, "failed to stream VMIAWASM snapshot");
        wasm32_guest_resume_snapshot(0);
    }
    return err;
}

void wasm32_guest_resume_snapshot(int end) {
    pthread_mutex_lock(&g_wasm32_ctl_snap.mu);
    g_wasm32_ctl_snap.req = 0;
    g_wasm32_ctl_snap.resume_decision = end ? 2 : 1;
    pthread_cond_broadcast(&g_wasm32_ctl_snap.cv);
    pthread_mutex_unlock(&g_wasm32_ctl_snap.mu);
}
#else
static void wasm32_ctl_set_active(int on) { (void)on; }
int wasm32_guest_is_active(void) { return 0; }
int wasm32_guest_take_snapshot(int (*emit)(void *context, const void *data, size_t size),
                               void *context, char *message, size_t capacity) {
    (void)emit; (void)context;
    if (message && capacity) snprintf(message, capacity, "live wasm32 control snapshot unsupported on this host");
    return -38;
}
void wasm32_guest_resume_snapshot(int end) { (void)end; }
#endif

static int guest_check_snapshot_cb(void *ctx, int *exit_after_snap) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
#if defined(__APPLE__) || defined(__linux__)
    if (__atomic_load_n(&g_wasm32_ctl_snap.req, __ATOMIC_ACQUIRE)) {
        *exit_after_snap = 0;
        return 1;
    }
#endif
    if (g->snap_out_path && !g->snap_taken && g->snap_after_writes > 0 &&
        g->stdout_writes >= g->snap_after_writes) {
        g->snap_taken = 1;
        *exit_after_snap = 1;
        return 1;
    }
    return 0;
}

static void guest_on_snapshot_cb(void *ctx, const uint8_t *snap_bytes, size_t snap_size) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
#if defined(__APPLE__) || defined(__linux__)
    pthread_mutex_lock(&g_wasm32_ctl_snap.mu);
    if (g_wasm32_ctl_snap.req) {
        g_wasm32_ctl_snap.snap_bytes = snap_bytes;
        g_wasm32_ctl_snap.snap_size = snap_size;
        g_wasm32_ctl_snap.ready = 1;
        pthread_cond_broadcast(&g_wasm32_ctl_snap.cv);
        while (g_wasm32_ctl_snap.resume_decision == 0 && g_wasm32_ctl_snap.active) {
            pthread_cond_wait(&g_wasm32_ctl_snap.cv, &g_wasm32_ctl_snap.mu);
        }
        int dec = g_wasm32_ctl_snap.resume_decision;
        g_wasm32_ctl_snap.ready = 0;
        g_wasm32_ctl_snap.resume_decision = 0;
        g_wasm32_ctl_snap.snap_bytes = NULL;
        g_wasm32_ctl_snap.snap_size = 0;
        pthread_mutex_unlock(&g_wasm32_ctl_snap.mu);
        if (dec == 2) _exit(0);
        return;
    }
    pthread_mutex_unlock(&g_wasm32_ctl_snap.mu);
#endif
    if (!g->snap_out_path) return;
    FILE *f = fopen(g->snap_out_path, "wb");
    if (f) {
        (void)fwrite(snap_bytes, 1, snap_size, f);
        (void)fclose(f);
        return;
    }
    // Inside macOS App Sandbox, direct host fopen() is blocked; write via guest VFS instead!
    if (!g->task || !g->task->process) return;
    GuestMemory *saved_mem = g->task->process->memory;
    GuestMachine saved_machine = g->task->process->machine;
    size_t plen = strlen(g->snap_out_path) + 1;
    size_t buf_sz = (plen + 16 + snap_size + 4095) & ~(size_t)4095;
    uint8_t *tmp = (uint8_t *)malloc(buf_sz);
    if (!tmp) return;
    memcpy(tmp, g->snap_out_path, plen);
    size_t data_off = (plen + 15) & ~(size_t)15;
    memcpy(tmp + data_off, snap_bytes, snap_size);
    GuestRegion reg = {.start = {0}, .size = (uint64_t)buf_sz, .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory gm = {.regions = &reg, .region_count = 1, .page_size = 4096,
                      .fixed_start = 0, .fixed_end = (uint64_t)buf_sz, .fixed_backing = tmp,
                      .regions_index_disabled = 1};
    g->task->process->memory = &gm;
    g->task->process->machine = GUEST_AARCH64;
    GuestSyscall open_c = {.number = 56 /* openat */, .args = {(uint64_t)-100 /* AT_FDCWD */, 0, 0x241 /* WRONLY|CREAT|TRUNC */, 0644, 0, 0}};
    GuestSyscallResult or = linux_aarch64_syscall(g->task, &open_c);
    kernel_lock_release(g->task);
    if (or.value >= 0) {
        uint64_t fd = (uint64_t)or.value;
        size_t sent = 0;
        while (sent < snap_size) {
            GuestSyscall wc = {.number = 64 /* write */, .args = {fd, data_off + sent, snap_size - sent, 0, 0, 0}};
            GuestSyscallResult wr = linux_aarch64_syscall(g->task, &wc);
            kernel_lock_release(g->task);
            if (wr.value <= 0) break;
            sent += (size_t)wr.value;
        }
        GuestSyscall cc = {.number = 57 /* close */, .args = {fd, 0, 0, 0, 0, 0}};
        (void)linux_aarch64_syscall(g->task, &cc);
        kernel_lock_release(g->task);
    }
    g->task->process->memory = saved_mem;
    g->task->process->machine = saved_machine;
    free(tmp);
}

#define WASM32_JIT_ARENA_BYTES (16u * 1024u * 1024u)
#define WASM32_GUARD_MEM_BYTES ((size_t)8u * 1024u * 1024u * 1024u) // 4 GiB addr space + 4 GiB guard
#define WASM32_TRAP_MEM_OOB    4

#if defined(_WIN32)
static __thread jmp_buf g_w32_oob_jmp;
static __thread uint8_t *g_w32_guard_base = NULL;
static __thread size_t g_w32_guard_len = 0;
static __thread int g_w32_guard_active = 0;

static LONG CALLBACK wasm32_veh_handler(PEXCEPTION_POINTERS ep) {
    if (g_w32_guard_active && ep && ep->ExceptionRecord &&
        ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        ep->ExceptionRecord->NumberParameters >= 2) {
        uintptr_t fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base = (uintptr_t)g_w32_guard_base;
        if (fault >= base && fault < base + g_w32_guard_len) {
            g_w32_guard_active = 0;
            longjmp(g_w32_oob_jmp, 1);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static uint8_t *wasm32_guard_mem_reserve(void *ctx, size_t *out_bytes) {
    (void)ctx;
    void *p = VirtualAlloc(NULL, WASM32_GUARD_MEM_BYTES, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) return NULL;
    if (out_bytes) *out_bytes = WASM32_GUARD_MEM_BYTES;
    return (uint8_t *)p;
}
static int wasm32_guard_mem_commit(void *ctx, uint8_t *base, size_t old_bytes, size_t new_bytes) {
    (void)ctx;
    if (new_bytes <= old_bytes) return 0;
    return VirtualAlloc(base + old_bytes, new_bytes - old_bytes, MEM_COMMIT, PAGE_READWRITE) ? 0 : -1;
}
static void wasm32_guard_mem_release(void *ctx, uint8_t *base, size_t reserved_bytes) {
    (void)ctx;
    (void)reserved_bytes;
    if (base) (void)VirtualFree(base, 0, MEM_RELEASE);
}
static volatile LONG g_w32_veh_installed = 0;

static int wasm32_jit_call_guarded_cb(void *ctx, int (*fn)(void *), void *arg,
                                      uint8_t *mem_base, size_t mem_reserved) {
    (void)ctx;
    if (InterlockedExchange(&g_w32_veh_installed, 1) == 0) {
        (void)AddVectoredExceptionHandler(1, wasm32_veh_handler);
    }
    jmp_buf prev_jmp;
    memcpy(&prev_jmp, &g_w32_oob_jmp, sizeof(prev_jmp));
    uint8_t *prev_base = g_w32_guard_base;
    size_t prev_len = g_w32_guard_len;
    int prev_active = g_w32_guard_active;
    g_w32_guard_base = mem_base;
    g_w32_guard_len = mem_reserved;
    g_w32_guard_active = 1;
    int rc;
    if (setjmp(g_w32_oob_jmp) == 0) {
        rc = fn(arg);
    } else {
        rc = WASM32_TRAP_MEM_OOB;
    }
    g_w32_guard_active = prev_active;
    g_w32_guard_base = prev_base;
    g_w32_guard_len = prev_len;
    memcpy(&g_w32_oob_jmp, &prev_jmp, sizeof(prev_jmp));
    return rc;
}
#elif defined(__APPLE__) || defined(__linux__)
static __thread sigjmp_buf g_posix_oob_jmp;
static __thread uint8_t *g_posix_guard_base = NULL;
static __thread size_t g_posix_guard_len = 0;
static __thread int g_posix_guard_active = 0;

static void wasm32_posix_sig_handler(int sig, siginfo_t *info, void *ucontext) {
    (void)ucontext;
    if (g_posix_guard_active && info) {
        uintptr_t fault = (uintptr_t)info->si_addr;
        uintptr_t base = (uintptr_t)g_posix_guard_base;
        if (fault >= base && fault < base + g_posix_guard_len) {
            g_posix_guard_active = 0;
            siglongjmp(g_posix_oob_jmp, 1);
        }
    }
    (void)signal(sig, SIG_DFL);
    (void)raise(sig);
}

static uint8_t *wasm32_guard_mem_reserve(void *ctx, size_t *out_bytes) {
    (void)ctx;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#endif
    void *p = mmap(NULL, WASM32_GUARD_MEM_BYTES, PROT_NONE, flags, -1, 0);
    if (p == MAP_FAILED) return NULL;
    if (out_bytes) *out_bytes = WASM32_GUARD_MEM_BYTES;
    return (uint8_t *)p;
}
static int wasm32_guard_mem_commit(void *ctx, uint8_t *base, size_t old_bytes, size_t new_bytes) {
    (void)ctx;
    if (new_bytes <= old_bytes) return 0;
    return mprotect(base + old_bytes, new_bytes - old_bytes, PROT_READ | PROT_WRITE) == 0 ? 0 : -1;
}
static void wasm32_guard_mem_release(void *ctx, uint8_t *base, size_t reserved_bytes) {
    (void)ctx;
    if (base && reserved_bytes) (void)munmap(base, reserved_bytes);
}
static int g_posix_sig_installed = 0;

static int wasm32_jit_call_guarded_cb(void *ctx, int (*fn)(void *), void *arg,
                                      uint8_t *mem_base, size_t mem_reserved) {
    (void)ctx;
    if (__atomic_exchange_n(&g_posix_sig_installed, 1, __ATOMIC_ACQ_REL) == 0) {
        struct sigaction sa = {0};
        sa.sa_sigaction = wasm32_posix_sig_handler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGSEGV, &sa, NULL);
        (void)sigaction(SIGBUS, &sa, NULL);
    }
    sigjmp_buf prev_jmp;
    memcpy(&prev_jmp, &g_posix_oob_jmp, sizeof(prev_jmp));
    uint8_t *prev_base = g_posix_guard_base;
    size_t prev_len = g_posix_guard_len;
    int prev_active = g_posix_guard_active;
    g_posix_guard_base = mem_base;
    g_posix_guard_len = mem_reserved;
    g_posix_guard_active = 1;
    int rc;
    if (sigsetjmp(g_posix_oob_jmp, 1) == 0) {
        rc = fn(arg);
    } else {
        rc = WASM32_TRAP_MEM_OOB;
    }
    g_posix_guard_active = prev_active;
    g_posix_guard_base = prev_base;
    g_posix_guard_len = prev_len;
    memcpy(&g_posix_oob_jmp, &prev_jmp, sizeof(prev_jmp));
    return rc;
}
#endif

/* ---- Multi-Core OS Threading & Futex Host Primitives ---- */
typedef struct Wasm32HostThreadArg {
    void (*entry)(void *);
    void *arg;
} Wasm32HostThreadArg;

#if defined(_WIN32)
static void wasm32_guest_mt_init(Wasm32GuestCtx *g) {
    InitializeCriticalSection(&g->vm_lock);
    for (uint32_t i = 0; i < WASM32_FUTEX_BUCKETS; ++i) {
        InitializeSRWLock(&g->futex_locks[i]);
        InitializeConditionVariable(&g->futex_cvs[i]);
    }
}
static void wasm32_guest_mt_destroy(Wasm32GuestCtx *g) {
    DeleteCriticalSection(&g->vm_lock);
}
static void guest_lock_vm_cb(void *ctx) {
    EnterCriticalSection(&((Wasm32GuestCtx *)ctx)->vm_lock);
}
static void guest_unlock_vm_cb(void *ctx) {
    LeaveCriticalSection(&((Wasm32GuestCtx *)ctx)->vm_lock);
}
static DWORD WINAPI win32_guest_thread_entry(LPVOID p) {
    Wasm32HostThreadArg *ta = (Wasm32HostThreadArg *)p;
    void (*fn)(void *) = ta->entry;
    void *arg = ta->arg;
    free(ta);
    fn(arg);
    return 0;
}
static int guest_spawn_thread_cb(void *ctx, void (*entry)(void *), void *arg) {
    (void)ctx;
    Wasm32HostThreadArg *ta = (Wasm32HostThreadArg *)malloc(sizeof(*ta));
    if (!ta) return -1;
    ta->entry = entry;
    ta->arg = arg;
    HANDLE h = CreateThread(NULL, 2u * 1024u * 1024u, win32_guest_thread_entry, ta, 0, NULL);
    if (!h) { free(ta); return -1; }
    CloseHandle(h);
    return 0;
}
static int64_t guest_futex_op_cb(void *ctx, uint8_t *mem, size_t mem_bytes,
                                 uint32_t uaddr, int op, uint32_t val, uint32_t timeout_addr) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
    if (op == 0x201) { /* WASM32_FUTEX_WAKE_ALL (STW snapshot safepoint) */
        for (uint32_t i = 0; i < WASM32_FUTEX_BUCKETS; ++i) {
            AcquireSRWLockExclusive(&g->futex_locks[i]);
            WakeAllConditionVariable(&g->futex_cvs[i]);
            ReleaseSRWLockExclusive(&g->futex_locks[i]);
        }
        return 0;
    }
    if (!uaddr || (uaddr & 3u) != 0 || (size_t)uaddr + 4u > mem_bytes) return -LINUX_EFAULT;
    uint32_t b = (uaddr >> 2) & (WASM32_FUTEX_BUCKETS - 1u);
    int cmd = op & 0x7f;
    if (op != 0x200 && (cmd == 1 /* WAKE */ || cmd == 3 /* REQUEUE */ || cmd == 10 /* WAKE_BITSET */)) {
        AcquireSRWLockExclusive(&g->futex_locks[b]);
        /* Always wake all in hash bucket: distinct uaddrs can share a bucket */
        WakeAllConditionVariable(&g->futex_cvs[b]);
        ReleaseSRWLockExclusive(&g->futex_locks[b]);
        return (int64_t)(val ? val : 1u);
    }
    if (op == 0x200 || cmd == 0 /* WAIT */ || cmd == 9 /* WAIT_BITSET */) {
        DWORD wait_ms = INFINITE;
        if (op == 0x200) {
            wait_ms = (DWORD)timeout_addr;
        } else if (timeout_addr && (size_t)timeout_addr + 16u <= mem_bytes) {
            int64_t sec = 0, nsec = 0;
            memcpy(&sec, mem + timeout_addr, 8);
            memcpy(&nsec, mem + timeout_addr + 8, 8);
            if (cmd == 0) {
                int64_t ms = sec * 1000 + (nsec + 999999) / 1000000;
                wait_ms = ms <= 0 ? 0u : (DWORD)ms;
            } else {
                wait_ms = 50u;
            }
        }
        AcquireSRWLockExclusive(&g->futex_locks[b]);
        uint32_t cur = __atomic_load_n((volatile uint32_t *)(mem + uaddr), __ATOMIC_SEQ_CST);
        if (cur != val) {
            ReleaseSRWLockExclusive(&g->futex_locks[b]);
            return -LINUX_EAGAIN;
        }
        BOOL ok = SleepConditionVariableSRW(&g->futex_cvs[b], &g->futex_locks[b], wait_ms, 0);
        DWORD err = ok ? 0u : GetLastError();
        ReleaseSRWLockExclusive(&g->futex_locks[b]);
        if (!ok && err == ERROR_TIMEOUT) return -LINUX_ETIMEDOUT;
        return 0;
    }
    return -LINUX_ENOSYS;
}
#elif defined(__APPLE__) || defined(__linux__)
static void wasm32_guest_mt_init(Wasm32GuestCtx *g) {
    pthread_mutex_init(&g->vm_lock, NULL);
    for (uint32_t i = 0; i < WASM32_FUTEX_BUCKETS; ++i) {
        pthread_mutex_init(&g->futex_locks[i], NULL);
        pthread_cond_init(&g->futex_cvs[i], NULL);
    }
}
static void wasm32_guest_mt_destroy(Wasm32GuestCtx *g) {
    pthread_mutex_destroy(&g->vm_lock);
    for (uint32_t i = 0; i < WASM32_FUTEX_BUCKETS; ++i) {
        pthread_mutex_destroy(&g->futex_locks[i]);
        pthread_cond_destroy(&g->futex_cvs[i]);
    }
}
static void guest_lock_vm_cb(void *ctx) {
    pthread_mutex_lock(&((Wasm32GuestCtx *)ctx)->vm_lock);
}
static void guest_unlock_vm_cb(void *ctx) {
    pthread_mutex_unlock(&((Wasm32GuestCtx *)ctx)->vm_lock);
}
static void *posix_guest_thread_entry(void *p) {
    Wasm32HostThreadArg *ta = (Wasm32HostThreadArg *)p;
    void (*fn)(void *) = ta->entry;
    void *arg = ta->arg;
    free(ta);
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    pthread_jit_write_protect_np(1);
#endif
    fn(arg);
    return NULL;
}
static int guest_spawn_thread_cb(void *ctx, void (*entry)(void *), void *arg) {
    (void)ctx;
    Wasm32HostThreadArg *ta = (Wasm32HostThreadArg *)malloc(sizeof(*ta));
    if (!ta) return -1;
    ta->entry = entry;
    ta->arg = arg;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
    pthread_t th;
    int rc = pthread_create(&th, &attr, posix_guest_thread_entry, ta);
    pthread_attr_destroy(&attr);
    if (rc != 0) { free(ta); return -1; }
    return 0;
}
static int64_t guest_futex_op_cb(void *ctx, uint8_t *mem, size_t mem_bytes,
                                 uint32_t uaddr, int op, uint32_t val, uint32_t timeout_addr) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
    if (op == 0x201) { /* WASM32_FUTEX_WAKE_ALL (STW snapshot safepoint) */
        for (uint32_t i = 0; i < WASM32_FUTEX_BUCKETS; ++i) {
            pthread_mutex_lock(&g->futex_locks[i]);
            pthread_cond_broadcast(&g->futex_cvs[i]);
            pthread_mutex_unlock(&g->futex_locks[i]);
        }
        return 0;
    }
    if (!uaddr || (uaddr & 3u) != 0 || (size_t)uaddr + 4u > mem_bytes) return -LINUX_EFAULT;
    uint32_t b = (uaddr >> 2) & (WASM32_FUTEX_BUCKETS - 1u);
    int cmd = op & 0x7f;
    if (op != 0x200 && (cmd == 1 /* WAKE */ || cmd == 3 /* REQUEUE */ || cmd == 10 /* WAKE_BITSET */)) {
        pthread_mutex_lock(&g->futex_locks[b]);
        /* Always broadcast in hash bucket: distinct uaddrs can share a bucket */
        pthread_cond_broadcast(&g->futex_cvs[b]);
        pthread_mutex_unlock(&g->futex_locks[b]);
        return (int64_t)(val ? val : 1u);
    }
    if (op == 0x200 || cmd == 0 /* WAIT */ || cmd == 9 /* WAIT_BITSET */) {
        int has_timeout = 0;
        struct timespec absts = {0};
        if (op == 0x200) {
            has_timeout = 1;
            clock_gettime(CLOCK_REALTIME, &absts);
            absts.tv_sec += (time_t)(timeout_addr / 1000u);
            absts.tv_nsec += (long)(timeout_addr % 1000u) * 1000000L;
            if (absts.tv_nsec >= 1000000000L) { absts.tv_sec++; absts.tv_nsec -= 1000000000L; }
        } else if (timeout_addr && (size_t)timeout_addr + 16u <= mem_bytes) {
            int64_t sec = 0, nsec = 0;
            memcpy(&sec, mem + timeout_addr, 8);
            memcpy(&nsec, mem + timeout_addr + 8, 8);
            has_timeout = 1;
            if (cmd == 0) {
                clock_gettime(CLOCK_REALTIME, &absts);
                absts.tv_sec += (time_t)sec;
                absts.tv_nsec += (long)nsec;
                if (absts.tv_nsec >= 1000000000L) { absts.tv_sec++; absts.tv_nsec -= 1000000000L; }
            } else if (op & 0x100 /* FUTEX_CLOCK_REALTIME */) {
                absts.tv_sec = (time_t)sec;
                absts.tv_nsec = (long)nsec;
            } else {
                struct timespec mono = {0}, real = {0};
                clock_gettime(CLOCK_MONOTONIC, &mono);
                clock_gettime(CLOCK_REALTIME, &real);
                int64_t dns = (sec - (int64_t)mono.tv_sec) * 1000000000LL + (nsec - (int64_t)mono.tv_nsec);
                if (dns < 0) dns = 0;
                absts.tv_sec = real.tv_sec + (time_t)(dns / 1000000000LL);
                absts.tv_nsec = real.tv_nsec + (long)(dns % 1000000000LL);
                if (absts.tv_nsec >= 1000000000L) { absts.tv_sec++; absts.tv_nsec -= 1000000000L; }
            }
        }
        pthread_mutex_lock(&g->futex_locks[b]);
        uint32_t cur = __atomic_load_n((volatile uint32_t *)(mem + uaddr), __ATOMIC_SEQ_CST);
        if (cur != val) {
            pthread_mutex_unlock(&g->futex_locks[b]);
            return -LINUX_EAGAIN;
        }
        int wrc = has_timeout
            ? pthread_cond_timedwait(&g->futex_cvs[b], &g->futex_locks[b], &absts)
            : pthread_cond_wait(&g->futex_cvs[b], &g->futex_locks[b]);
        pthread_mutex_unlock(&g->futex_locks[b]);
        if (wrc == ETIMEDOUT) return -LINUX_ETIMEDOUT;
        return 0;
    }
    return -LINUX_ENOSYS;
}
#endif

static void wasm32_attach_mt_ops(Wasm32HostOps *ops) {
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    ops->spawn_thread = guest_spawn_thread_cb;
    ops->lock_vm = guest_lock_vm_cb;
    ops->unlock_vm = guest_unlock_vm_cb;
    ops->futex_op = guest_futex_op_cb;
#else
    (void)ops;
#endif
}

static void wasm32_attach_guard_ops(Wasm32HostOps *ops) {
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    if (ops->jit_code_base) {
        ops->mem_reserve = wasm32_guard_mem_reserve;
        ops->mem_commit = wasm32_guard_mem_commit;
        ops->mem_release = wasm32_guard_mem_release;
        ops->jit_call_guarded = wasm32_jit_call_guarded_cb;
    }
#else
    (void)ops;
#endif
}

#if defined(_WIN32)
static void wasm32_jit_write_begin_cb(void *ctx) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
    if (g && g->jit_arena && g->jit_arena_cap > 0) {
        DWORD old = 0;
        (void)VirtualProtect(g->jit_arena, g->jit_arena_cap, PAGE_READWRITE, &old);
    }
}
static void wasm32_jit_write_end_cb(void *ctx, void *ptr, size_t len) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
    if (g && g->jit_arena && g->jit_arena_cap > 0) {
        DWORD old = 0;
        (void)VirtualProtect(g->jit_arena, g->jit_arena_cap, PAGE_EXECUTE_READ, &old);
    }
    if (ptr && len > 0) (void)FlushInstructionCache(GetCurrentProcess(), ptr, len);
}
#elif defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
static void wasm32_jit_write_begin_cb(void *ctx) {
    (void)ctx;
    pthread_jit_write_protect_np(0);
}
static void wasm32_jit_write_end_cb(void *ctx, void *ptr, size_t len) {
    (void)ctx;
    pthread_jit_write_protect_np(1);
    if (ptr && len > 0) sys_icache_invalidate(ptr, len);
}
#elif defined(__APPLE__) || defined(__linux__)
static void wasm32_jit_write_begin_cb(void *ctx) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
    if (g && g->jit_arena && g->jit_arena_cap > 0) {
        (void)mprotect(g->jit_arena, g->jit_arena_cap, PROT_READ | PROT_WRITE);
    }
}
static void wasm32_jit_write_end_cb(void *ctx, void *ptr, size_t len) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
    if (g && g->jit_arena && g->jit_arena_cap > 0) {
        (void)mprotect(g->jit_arena, g->jit_arena_cap, PROT_READ | PROT_EXEC);
    }
#if defined(__linux__) && defined(__aarch64__)
    if (ptr && len > 0) __builtin___clear_cache((char *)ptr, (char *)ptr + len);
#else
    (void)ptr;
    (void)len;
#endif
}
#endif

static uint8_t *wasm32_jit_arena_alloc(Wasm32GuestCtx *g, Wasm32HostOps *ops) {
    if (debug_option("wasm-interp")) return NULL;
#if defined(_WIN32)
    /* Strict W^X: allocate RW, flip to RX in wasm32_jit_write_end_cb */
    void *p = VirtualAlloc(NULL, WASM32_JIT_ARENA_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) return NULL;
    g->jit_arena = (uint8_t *)p;
    g->jit_arena_cap = WASM32_JIT_ARENA_BYTES;
    ops->jit_code_base = (uint8_t *)p;
    ops->jit_code_cap = WASM32_JIT_ARENA_BYTES;
    ops->jit_write_begin = wasm32_jit_write_begin_cb;
    ops->jit_write_end = wasm32_jit_write_end_cb;
    return (uint8_t *)p;
#elif defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_JIT
    flags |= MAP_JIT;
#endif
    void *p = mmap(NULL, WASM32_JIT_ARENA_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, flags, -1, 0);
#ifdef MAP_JIT
    if (p == MAP_FAILED) {
        p = mmap(NULL, WASM32_JIT_ARENA_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
#endif
    if (p == MAP_FAILED) return NULL;
    g->jit_arena = (uint8_t *)p;
    g->jit_arena_cap = WASM32_JIT_ARENA_BYTES;
    ops->jit_code_base = (uint8_t *)p;
    ops->jit_code_cap = WASM32_JIT_ARENA_BYTES;
    ops->jit_write_begin = wasm32_jit_write_begin_cb;
    ops->jit_write_end = wasm32_jit_write_end_cb;
    return (uint8_t *)p;
#elif defined(__APPLE__) || defined(__linux__)
    /* Strict W^X: allocate RW, flip to RX in wasm32_jit_write_end_cb (never RWX) */
    void *p = mmap(NULL, WASM32_JIT_ARENA_BYTES, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    g->jit_arena = (uint8_t *)p;
    g->jit_arena_cap = WASM32_JIT_ARENA_BYTES;
    ops->jit_code_base = (uint8_t *)p;
    ops->jit_code_cap = WASM32_JIT_ARENA_BYTES;
    ops->jit_write_begin = wasm32_jit_write_begin_cb;
    ops->jit_write_end = wasm32_jit_write_end_cb;
    return (uint8_t *)p;
#else
    (void)g;
    (void)ops;
    return NULL;
#endif
}

static void wasm32_jit_arena_free(uint8_t *arena) {
#if defined(_WIN32)
    if (arena) (void)VirtualFree(arena, 0, MEM_RELEASE);
#elif defined(__APPLE__) || defined(__linux__)
    if (arena) (void)munmap(arena, WASM32_JIT_ARENA_BYTES);
#else
    (void)arena;
#endif
}

int wasm32_guest_run(KernelTask *task, const uint8_t *raw_wasm, size_t raw_size,
                     const char *prog_path, size_t argc, char *const argv[],
                     size_t envc, char *const envp[],
                     int enable_asyncify, const char *snap_out_path,
                     uint64_t snap_after_writes, char *err_buf, size_t err_cap) {
    Wasm32GuestCtx g = {
        .task = task,
        .argc = argc,
        .argv = argv,
        .envc = envc,
        .envp = envp,
        .snap_out_path = snap_out_path,
        .snap_after_writes = snap_after_writes,
    };
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    wasm32_guest_mt_init(&g);
#endif
    Wasm32HostOps ops = {
        .ctx = &g,
        .syscall = guest_syscall_cb,
        .read_vfs_file = guest_read_vfs_cb,
        .check_snapshot = guest_check_snapshot_cb,
        .on_snapshot = guest_on_snapshot_cb,
    };
    uint8_t *jit_arena = wasm32_jit_arena_alloc(&g, &ops);
    wasm32_attach_guard_ops(&ops);
    wasm32_attach_mt_ops(&ops);
    Wasm32Vm *vm = wasm32_vm_create(&ops);
    if (!vm) {
        wasm32_jit_arena_free(jit_arena);
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
        wasm32_guest_mt_destroy(&g);
#endif
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "cannot allocate wasm32 vm");
        return 125;
    }
    if (prog_path && prog_path[0]) wasm32_vm_set_main_path(vm, prog_path);
    for (size_t i = 0; i < envc; ++i) {
        if (envp[i] && strncmp(envp[i], "LD_LIBRARY_PATH=", 16) == 0) {
            wasm32_vm_set_ld_library_path(vm, envp[i] + 16);
        }
    }
    wasm32_ctl_set_active(1);
    int rc = wasm32_vm_run(vm, raw_wasm, raw_size, enable_asyncify || (snap_out_path != NULL), err_buf, err_cap);
    wasm32_ctl_set_active(0);
    wasm32_vm_destroy(vm);
    wasm32_jit_arena_free(jit_arena);
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    wasm32_guest_mt_destroy(&g);
#endif
    return rc;
}

int wasm32_guest_restore(KernelTask *task, const uint8_t *snap_bytes, size_t snap_size,
                         char *err_buf, size_t err_cap) {
    Wasm32GuestCtx g = {.task = task};
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    wasm32_guest_mt_init(&g);
#endif
    Wasm32HostOps ops = {
        .ctx = &g,
        .syscall = guest_syscall_cb,
        .read_vfs_file = guest_read_vfs_cb,
        .check_snapshot = guest_check_snapshot_cb,
        .on_snapshot = guest_on_snapshot_cb,
    };
    uint8_t *jit_arena = wasm32_jit_arena_alloc(&g, &ops);
    wasm32_attach_guard_ops(&ops);
    wasm32_attach_mt_ops(&ops);
    Wasm32Vm *vm = wasm32_vm_create(&ops);
    if (!vm) {
        wasm32_jit_arena_free(jit_arena);
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
        wasm32_guest_mt_destroy(&g);
#endif
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "cannot allocate wasm32 vm");
        return 125;
    }
    wasm32_ctl_set_active(1);
    int rc = wasm32_vm_restore_and_run(vm, snap_bytes, snap_size, err_buf, err_cap);
    wasm32_ctl_set_active(0);
    wasm32_vm_destroy(vm);
    wasm32_jit_arena_free(jit_arena);
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
    wasm32_guest_mt_destroy(&g);
#endif
    return rc;
}
