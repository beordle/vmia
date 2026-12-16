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
#elif defined(__APPLE__) || defined(__linux__)
#include <sys/mman.h>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#endif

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

static int guest_check_snapshot_cb(void *ctx, int *exit_after_snap) {
    Wasm32GuestCtx *g = (Wasm32GuestCtx *)ctx;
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

#if defined(_WIN32)
static void wasm32_jit_write_begin_cb(void *ctx) {
    (void)ctx;
}
static void wasm32_jit_write_end_cb(void *ctx, void *ptr, size_t len) {
    (void)ctx;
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
#elif defined(__linux__) && defined(__aarch64__)
static void wasm32_jit_write_begin_cb(void *ctx) {
    (void)ctx;
}
static void wasm32_jit_write_end_cb(void *ctx, void *ptr, size_t len) {
    (void)ctx;
    if (ptr && len > 0) __builtin___clear_cache((char *)ptr, (char *)ptr + len);
}
#endif

static uint8_t *wasm32_jit_arena_alloc(Wasm32HostOps *ops) {
    if (debug_option("wasm-interp")) return NULL;
#if defined(_WIN32)
    void *p = VirtualAlloc(NULL, WASM32_JIT_ARENA_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!p) return NULL;
    ops->jit_code_base = (uint8_t *)p;
    ops->jit_code_cap = WASM32_JIT_ARENA_BYTES;
    ops->jit_write_begin = wasm32_jit_write_begin_cb;
    ops->jit_write_end = wasm32_jit_write_end_cb;
    return (uint8_t *)p;
#elif defined(__APPLE__) || defined(__linux__)
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(__APPLE__) && defined(MAP_JIT)
    flags |= MAP_JIT;
#endif
    void *p = mmap(NULL, WASM32_JIT_ARENA_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, flags, -1, 0);
#if defined(__APPLE__) && defined(MAP_JIT)
    if (p == MAP_FAILED) {
        p = mmap(NULL, WASM32_JIT_ARENA_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
#endif
    if (p == MAP_FAILED) return NULL;
    ops->jit_code_base = (uint8_t *)p;
    ops->jit_code_cap = WASM32_JIT_ARENA_BYTES;
#if (defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))) || \
    (defined(__linux__) && defined(__aarch64__))
    ops->jit_write_begin = wasm32_jit_write_begin_cb;
    ops->jit_write_end = wasm32_jit_write_end_cb;
#endif
    return (uint8_t *)p;
#else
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
    Wasm32HostOps ops = {
        .ctx = &g,
        .syscall = guest_syscall_cb,
        .read_vfs_file = guest_read_vfs_cb,
        .check_snapshot = snap_out_path ? guest_check_snapshot_cb : NULL,
        .on_snapshot = snap_out_path ? guest_on_snapshot_cb : NULL,
    };
    uint8_t *jit_arena = wasm32_jit_arena_alloc(&ops);
    Wasm32Vm *vm = wasm32_vm_create(&ops);
    if (!vm) {
        wasm32_jit_arena_free(jit_arena);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "cannot allocate wasm32 vm");
        return 125;
    }
    if (prog_path && prog_path[0]) wasm32_vm_set_main_path(vm, prog_path);
    for (size_t i = 0; i < envc; ++i) {
        if (envp[i] && strncmp(envp[i], "LD_LIBRARY_PATH=", 16) == 0) {
            wasm32_vm_set_ld_library_path(vm, envp[i] + 16);
        }
    }
    int rc = wasm32_vm_run(vm, raw_wasm, raw_size, enable_asyncify || (snap_out_path != NULL), err_buf, err_cap);
    wasm32_vm_destroy(vm);
    wasm32_jit_arena_free(jit_arena);
    return rc;
}

int wasm32_guest_restore(KernelTask *task, const uint8_t *snap_bytes, size_t snap_size,
                         char *err_buf, size_t err_cap) {
    Wasm32GuestCtx g = {.task = task};
    Wasm32HostOps ops = {
        .ctx = &g,
        .syscall = guest_syscall_cb,
        .read_vfs_file = guest_read_vfs_cb,
    };
    uint8_t *jit_arena = wasm32_jit_arena_alloc(&ops);
    Wasm32Vm *vm = wasm32_vm_create(&ops);
    if (!vm) {
        wasm32_jit_arena_free(jit_arena);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "cannot allocate wasm32 vm");
        return 125;
    }
    int rc = wasm32_vm_restore_and_run(vm, snap_bytes, snap_size, err_buf, err_cap);
    wasm32_vm_destroy(vm);
    wasm32_jit_arena_free(jit_arena);
    return rc;
}
