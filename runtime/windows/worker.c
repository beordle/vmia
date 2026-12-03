#include "worker.h"
#include "memory.h"
#include "rootfs.h"
#include "fd_events.h"
#include "host_dir.h"
#include "children.h"
#include "fork.h"
#include "host_pipe.h"
#include "signals.h"
#include "stream.h"
#include "threads.h"
#include "win_hal.h"
#include "../abi/guest_abi.h"
#include "../abi/x86_64/context.h"
#include "../core/abi_wire.h"
#include "../core/epoll.h"
#include "../core/errno_map.h"
#include "../core/exec_hooks.h"
#include "../core/file_io.h"
#include "../core/futex.h"
#include "../core/guest.h"
#include "../core/pipe.h"
#include "../core/signal.h"
#include "../core/sys_task.h"
#include "../core/sys_signal.h"
#include "../core/signalfd.h"
#include "../core/task.h"
#include "../core/vdso.h"
#include "../core/vfork.h"
#include "../core/vfs.h"
#include "../core/socket.h"

#include <bcrypt.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ELF_RUNTIME_X86_SHADOW
#include "../engine/shadow/x86_64.h"
#else
enum TrapKind {
    TRAP_SYSCALL, TRAP_FS_MOVE, TRAP_FS_ADD, TRAP_FS_SUB, TRAP_FS_CMP, TRAP_FS_XCHG,
    TRAP_FS_MOVHPS, TRAP_FS_MOVUPS, TRAP_FS_TEST, TRAP_FS_INC,
};
enum FsOperands { FS_MEMORY_DESTINATION = 1, FS_IMMEDIATE = 2, FS_HIGH_BYTE = 4 };

typedef struct {
    uint64_t address;
    enum TrapKind kind;
    uint8_t length;
    uint8_t reg;
    uint8_t width;
    uint8_t destination_width;
    int8_t base, index;
    uint8_t scale;
    int32_t displacement;
    uint8_t operands;
    int64_t immediate;
    unsigned char bytes[15];
} TrapSite;

typedef struct {
    const unsigned char *digest;
    const TrapSite *sites;
    size_t count;
    int interpreter;
} RewriteProfile;

#include "static_profile.h"
#endif

enum { GUEST_STACK_BYTES = 1 << 20, DISPATCH_STACK_BYTES = 1 << 16, EXEC_PATH_MAX = 4096 };

typedef struct {
    unsigned char *base;
    uint64_t low;
    size_t size;
#ifndef ELF_RUNTIME_X86_SHADOW
    const RewriteProfile *profile;
#endif
    const unsigned char *file;
    ElfImage segments;
    uint64_t file_mapped, bss_mapped;
} MappedElf;

typedef struct {
    GuestMemory memory;
    MappedElf mapped[128];
    size_t mapped_count;
    WindowsAllocation *allocations;
    GuestAddress vdso;
    uint64_t brk;
} WindowsImage;

typedef struct WindowsThread {
#ifdef ELF_RUNTIME_X86_SHADOW
    _Alignas(16) X86ThreadState shadow;
#else
    CONTEXT saved;
    uintptr_t dispatch_sp;
#endif
    WindowsGuestThread guest;
    uint64_t fs_base;
    uint32_t *set_tid;
    HANDLE ready;
    int running;
} WindowsThread;

static _Thread_local WindowsThread *active;
static WindowsThread main_thread;

static struct {
    KernelProcess process; // its memory is image.memory
    WindowsImage image;
    GuestFdTable files;
    int trace;
    int stats;
    HANDLE replacement;
    char *replacement_path;
    HANDLE rootfs; // the read-only rootfs pack, which fork children open again
    HANDLE executable; // the running program's ELF: /proc/self/exe for execve
#ifndef ELF_RUNTIME_X86_SHADOW
    CONTEXT initial;
#endif
    KernelFutexTable futex;
    KernelVfs vfs;
    WindowsHostMount host_mount;
    char cwd[EXEC_PATH_MAX];
    SRWLOCK fd_lock;
    SRWLOCK memory_lock;
} worker;

static int reject(const char *message) {
    fprintf(stderr, "elfrun: %s\n", message);
    return 125;
}

static unsigned char *read_elf(HANDLE input, size_t *size) {
    LARGE_INTEGER length;
    if (GetFileType(input) != FILE_TYPE_DISK || !GetFileSizeEx(input, &length) || length.QuadPart <= 0 ||
        (uint64_t)length.QuadPart > UINT32_MAX)
        return NULL;
    *size = (size_t)length.QuadPart;
    unsigned char *data = malloc(*size);
    if (!data) return NULL;
    size_t position = 0;
    while (position < *size) {
        DWORD requested = *size - position > (1u << 20) ? 1u << 20 : (DWORD)(*size - position);
        DWORD count;
        // At an offset: a fork child shares the handle, and with it the file position.
        OVERLAPPED at = {.Offset = (DWORD)position};
        if (!ReadFile(input, data + position, requested, &count, &at) || !count) {
            free(data);
            return NULL;
        }
        position += count;
    }
    return data;
}

#ifndef ELF_RUNTIME_X86_SHADOW
static const RewriteProfile *find_profile(const unsigned char *data, size_t size) {
    if (size > UINT32_MAX) return NULL;
    BCRYPT_ALG_HANDLE algorithm;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0) return NULL;
    unsigned char digest[32];
    NTSTATUS status = BCryptHash(algorithm, NULL, 0, (unsigned char *)data, (ULONG)size, digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) return NULL;
    for (size_t index = 0; index < sizeof(profiles) / sizeof(profiles[0]); ++index)
        if (!memcmp(digest, profiles[index].digest, sizeof(digest))) return &profiles[index];
    return NULL;
}
#endif

static DWORD protection(unsigned permissions) {
#ifdef ELF_RUNTIME_X86_SHADOW
    if (permissions & GUEST_WRITE) return PAGE_READWRITE;
    if (permissions & (GUEST_READ | GUEST_EXEC)) return PAGE_READONLY;
    return PAGE_NOACCESS;
#else
    if (permissions & GUEST_EXEC) return PAGE_EXECUTE_READ;
    if (permissions & GUEST_WRITE) return PAGE_READWRITE;
    if (permissions & GUEST_READ) return PAGE_READONLY;
    return PAGE_NOACCESS;
#endif
}

static int map_elf(const unsigned char *data, ElfImage *image,
#ifndef ELF_RUNTIME_X86_SHADOW
                   const RewriteProfile *profile,
#endif
                   WindowsImage *candidate, GuestAddress *bias) {
    if (candidate->mapped_count == sizeof(candidate->mapped) / sizeof(candidate->mapped[0])) return -8;
    size_t previous_count = candidate->memory.region_count;
    size_t total = previous_count + image->region_count;
    GuestRegion *regions = realloc(candidate->memory.regions, total * sizeof(*regions));
    if (!regions) return -12;
    candidate->memory.regions = regions;
    GuestRegion *pages = regions + previous_count;
    uint64_t mask = candidate->memory.page_size - 1;
    uint64_t low = image->regions[0].start.value & ~mask;
    uint64_t high = low;
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        uint64_t start = region.start.value & ~mask;
        uint64_t end = region.start.value + region.size;
        if (start < high || end > UINT64_MAX - mask)
            return -8;
        high = (end + mask) & ~mask;
        pages[i] = (GuestRegion){{start}, high - start, region.permissions};
    }
    unsigned char *base = windows_guest_alloc((size_t)(high - low), MEM_RESERVE, PAGE_NOACCESS);
    if (!base) return -12;
#ifndef ELF_RUNTIME_X86_SHADOW
    size_t patched = 0;
#endif
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        unsigned char *start = base + (pages[i].start.value - low);
        if (VirtualAlloc(start, (size_t)pages[i].size, MEM_COMMIT, PAGE_READWRITE) != start)
            goto failure;
        unsigned char *contents = start + (region.start.value & mask);
        size_t size = (size_t)image->file_segments[i].size;
        memcpy(contents, data + image->file_segments[i].offset, size);
#ifndef ELF_RUNTIME_X86_SHADOW
        if (region.permissions & GUEST_EXEC) {
            uint64_t address = region.start.value;
            for (; patched < profile->count; ++patched) {
                const TrapSite *trap = &profile->sites[patched];
                uint64_t site = trap->address;
                if (site >= address + size) break;
                if (site < address || address + size - site < trap->length)
                    goto failure;
                unsigned char *instruction = contents + (site - address);
                if (memcmp(instruction, trap->bytes, trap->length))
                    goto failure;
                instruction[0] = 0x0f;
                instruction[1] = 0x0b; // ud2
            }
        }
#endif
        DWORD previous;
        if (!VirtualProtect(start, (size_t)pages[i].size, protection(region.permissions), &previous))
            goto failure;
#ifndef ELF_RUNTIME_X86_SHADOW
        if ((region.permissions & GUEST_EXEC) && !FlushInstructionCache(GetCurrentProcess(), start,
                                                                        (size_t)pages[i].size))
            goto failure;
#endif
        pages[i].start.value = (uintptr_t)start;
    }
#ifndef ELF_RUNTIME_X86_SHADOW
    if (patched != profile->count) goto failure;
    candidate->mapped[candidate->mapped_count++] = (MappedElf){.base = base, .low = low,
        .size = (size_t)(high - low), .profile = profile};
#else
    candidate->mapped[candidate->mapped_count++] = (MappedElf){.base = base, .low = low,
        .size = (size_t)(high - low)};
#endif
    candidate->memory.region_count = total;
    if (candidate->mapped_count == 1) candidate->brk = (uintptr_t)base + (high - low);
    if (bias) bias->value = (uintptr_t)base - low;
    image->entry.value = (uintptr_t)(base + (image->entry.value - low));
    image->phdr.value = (uintptr_t)(base + (image->phdr.value - low));
    return 0;
failure:
    VirtualFree(base, 0, MEM_RELEASE);
    return -8;
}

static void release_image(WindowsImage *image) {
    windows_release_allocations(image->allocations);
    if (image->vdso.value) VirtualFree((void *)(uintptr_t)image->vdso.value, 0, MEM_RELEASE);
    for (size_t index = 0; index < image->mapped_count; ++index) {
        VirtualFree(image->mapped[index].base, 0, MEM_RELEASE);
        elf_plan_destroy(&image->mapped[index].segments);
    }
    free(image->memory.regions);
}

static int install_vdso(WindowsImage *image) {
    size_t page = image->memory.page_size;
    void *address = windows_guest_alloc(page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!address) return -12;
    DWORD previous;
#ifdef ELF_RUNTIME_X86_SHADOW
    // The shadow translator recognizes syscall itself; the trap rewriter needs a faulting ud2.
    const uint32_t trap = GUEST_VDSO_X86_SYSCALL;
    const DWORD vdso_protection = PAGE_READONLY;
#else
    const uint32_t trap = GUEST_VDSO_X86_UD2;
    const DWORD vdso_protection = PAGE_EXECUTE_READ;
#endif
    if (guest_vdso_build(address, page, GUEST_X86_64, trap) ||
        !VirtualProtect(address, page, vdso_protection, &previous) ||
        ((vdso_protection & PAGE_EXECUTE_READ) && !FlushInstructionCache(GetCurrentProcess(), address, page))) {
        VirtualFree(address, 0, MEM_RELEASE);
        return -13;
    }
    size_t count = image->memory.region_count;
    GuestRegion *regions = realloc(image->memory.regions, (count + 1) * sizeof(*regions));
    if (!regions) {
        VirtualFree(address, 0, MEM_RELEASE);
        return -12;
    }
    image->vdso = (GuestAddress){(uintptr_t)address};
    regions[count] = (GuestRegion){image->vdso, page, GUEST_READ | GUEST_EXEC};
    image->memory.regions = regions;
    image->memory.region_count = count + 1;
    return 0;
}

static int load_image(HANDLE file, WindowsImage *output, ElfImage *elf, GuestAddress *bias) {
    size_t size;
    unsigned char *data = read_elf(file, &size);
    if (!data) return -8;
    int result = -8;
#ifdef ELF_RUNTIME_X86_SHADOW
    if (!elf_plan(data, size, GUEST_X86_64, elf))
        result = map_elf(data, elf, output, bias);
#else
    const RewriteProfile *profile = find_profile(data, size);
    if (profile && (!bias || profile->interpreter) && !elf_plan(data, size, GUEST_X86_64, elf))
        result = map_elf(data, elf, profile, output, bias);
#endif
    free(data);
    return result;
}

static int initialize_streams(void) {
    guest_fd_table_init(&worker.files);
    windows_events_init(&worker.files, &worker.fd_lock, &worker.memory_lock);
    return windows_streams_install_standard(&worker.files);
}

static int mapped(uint64_t address, size_t size, unsigned permissions);

static void unlock_for_io(void) {
    ReleaseSRWLockExclusive(&worker.fd_lock);
    ReleaseSRWLockShared(&worker.memory_lock);
}

static void lock_after_io(void) {
    AcquireSRWLockShared(&worker.memory_lock);
    AcquireSRWLockExclusive(&worker.fd_lock);
}

static const GuestSockets sockets = {
    .memory = &worker.image.memory, .files = &worker.files, .unlock = unlock_for_io, .lock = lock_after_io,
};

static void unlock_for_io_ctx(void *ctx) {
    (void)ctx;
    unlock_for_io();
}

static void lock_after_io_ctx(void *ctx) {
    (void)ctx;
    lock_after_io();
}

static const KernelBlockHooks io_block_hooks = {
    .unlock_before_sleep = unlock_for_io_ctx,
    .lock_after_sleep = lock_after_io_ctx,
    .ctx = NULL,
};

static int64_t stream_io(GuestFdResource resource, GuestAddress address, size_t size, int writing) {
    if (guest_socket_resource(resource)) return guest_socket_rw(&sockets, resource, address, size, writing);
    if (windows_rootfs_is_file(resource))
        return writing ? -9 : windows_rootfs_read(resource, (void *)(uintptr_t)address.value, size);
    if (windows_events_is_virtual(resource))
        return windows_events_io(resource, address, size, writing, &worker.image.memory);
    int64_t count = windows_stream_rw(&worker.image.memory, resource, address, size, writing, &io_block_hooks);
    if (writing && count > 0) windows_events_notify();
    return count;
}

static int64_t stream_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    if (guest_socket_resource(resource)) return guest_socket_writev(&sockets, resource, vectors, count);
    if (windows_rootfs_is_file(resource)) return -LINUX_EBADF;
    if (windows_events_is_virtual(resource))
        return windows_kernel_fd_iov(&worker.image.memory, resource, vectors, count, 1, &io_block_hooks);
    int64_t result = windows_stream_writev(&worker.image.memory, resource, vectors, count, &io_block_hooks);
    if (result > 0) windows_events_notify();
    return result;
}

static int64_t stream_read_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    if (guest_socket_resource(resource)) return guest_socket_readv(&sockets, resource, vectors, count);
    if (windows_rootfs_is_file(resource)) {
        int64_t total = 0;
        for (size_t i = 0; i < count; ++i) {
            if (!vectors[i].length) continue;
            int64_t n = windows_rootfs_read(resource, (void *)(uintptr_t)vectors[i].base.value,
                                            (size_t)vectors[i].length);
            if (n < 0) return total ? total : n;
            total += n;
            if ((uint64_t)n < vectors[i].length) break;
        }
        return total;
    }
    if (windows_events_is_virtual(resource))
        return windows_kernel_fd_iov(&worker.image.memory, resource, vectors, count, 0, &io_block_hooks);
    return windows_stream_readv(&worker.image.memory, resource, vectors, count, &io_block_hooks);
}

#ifdef ELF_RUNTIME_X86_SHADOW
static void set_entry_state(X86ThreadState *state, GuestAddress entry, GuestAddress sp) {
    x86_shadow_thread_init(state, state->dispatch_sp, entry.value, sp.value);
}

// The Win32 side of the shadow engine (engine/shadow/x86_64.h). The TEB is the thread block.
static void *shadow_allocate_code(uintptr_t address, size_t size) {
    return VirtualAlloc((void *)address, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
}

static void shadow_protect_page(uint64_t page, int writable) {
    DWORD old;
    VirtualProtect((void *)(uintptr_t)page, 4096, writable ? PAGE_READWRITE : PAGE_READONLY, &old);
}

static void shadow_lock_memory(void) { AcquireSRWLockShared(&worker.memory_lock); }
static void shadow_unlock_memory(void) { ReleaseSRWLockShared(&worker.memory_lock); }

static _Noreturn void shadow_fault(uint64_t guest_rip, X86ShadowFault fault) {
    (void)guest_rip;
    // The exit statuses of the signals Linux would kill the process with.
    ExitProcess(fault == X86_SHADOW_FAULT_INTERNAL ? 125 : fault == X86_SHADOW_FAULT_ILLEGAL ? 132 : 139);
}

static LONG WINAPI shadow_write_watch(EXCEPTION_POINTERS *exception) {
    const EXCEPTION_RECORD *record = exception->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2 ||
        record->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    return x86_shadow_write_fault((uint64_t)record->ExceptionInformation[1]) ? EXCEPTION_CONTINUE_EXECUTION
                                                                             : EXCEPTION_CONTINUE_SEARCH;
}
#else
static void set_entry_context(CONTEXT *context, GuestAddress entry, GuestAddress sp) {
    *context = worker.initial;
    context->ContextFlags = CONTEXT_FULL;
    context->Rax = context->Rbx = context->Rcx = context->Rdx = 0;
    context->R8 = context->R9 = context->R10 = context->R11 = 0;
    context->R12 = context->R13 = context->R14 = context->R15 = 0;
    context->Rsi = context->Rdi = context->Rbp = 0;
    context->EFlags = 0x202;
    context->Rip = entry.value;
    context->Rsp = sp.value;
}
#endif

// The programs execve can run: the one running now (/proc/self/exe) and the one the worker was
// handed for it (--exec). NULL for any other.
static HANDLE exec_file(const char *path) {
    if (!strcmp(path, "/proc/self/exe")) return worker.executable;
    if (worker.replacement_path && !strcmp(path, worker.replacement_path)) return worker.replacement;
    return NULL;
}

static int64_t become_vfork_child(KernelTask *task, uint64_t number);

static int64_t exec_guest(KernelTask *task, const uint64_t args[6]) {
    if (active != &main_thread || windows_thread_count() != 1)
        return -16;
    const GuestMemory *memory = &worker.image.memory;
    char path[EXEC_PATH_MAX];
    int result = guest_copy_string(memory, args[0], path, sizeof(path));
    if (result) return result;
    HANDLE program = exec_file(path);
    if (!program) return -LINUX_ENOENT;
    if (kernel_vfork_active(&worker.process)) return become_vfork_child(task, 59);

    size_t remaining = 128 * 1024;
    char *strings = malloc(remaining);
    if (!strings) return -12;
    char *cursor = strings;
    char *argv[256], *envp[256];
    size_t argc, envc;
    result = guest_copy_string_vector(memory, args[1], argv, 256, &cursor, &remaining, &argc);
    if (!result)
        result = guest_copy_string_vector(memory, args[2], envp, 256, &cursor, &remaining, &envc);
    if (result) {
        free(strings);
        return result;
    }
    if (!argc) argv[argc++] = "";

    WindowsImage candidate = {.memory = {.page_size = memory->page_size, .stack = memory->stack}};
    ElfImage elf = {0};
    result = load_image(program, &candidate, &elf, NULL);
    if (!result && elf.interpreter) result = -8;
    if (!result) result = install_vdso(&candidate);
    unsigned char *stack = NULL;
    unsigned char random[16];
    GuestAddress sp;
    if (!result) {
        stack = calloc(1, (size_t)candidate.memory.stack.size);
        if (!stack) result = -12;
        else if (BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            result = -5;
        else if (guest_initial_stack(&elf, candidate.memory.stack, stack, candidate.memory.page_size,
                                     (GuestAddress){0}, candidate.vdso, 0, random, path, argc, argv, envc, envp, &sp))
            result = -7;
    }
    free(strings);
    if (!result) {
        memcpy((void *)(uintptr_t)candidate.memory.stack.start.value, stack, (size_t)candidate.memory.stack.size);
#ifdef ELF_RUNTIME_X86_SHADOW
        x86_shadow_reset_all();
#endif
        release_image(&worker.image);
        worker.image = candidate;
        worker.executable = program;
        guest_fd_close_on_exec(&worker.files);
        kernel_signal_on_exec(&active->guest.task);
        active->fs_base = 0;
        active->guest.clear_tid = 0;
#ifdef ELF_RUNTIME_X86_SHADOW
        set_entry_state(&active->shadow, elf.entry, sp);
#else
        set_entry_context(&active->saved, elf.entry, sp);
#endif
    } else {
        release_image(&candidate);
    }
    elf_plan_destroy(&elf);
    free(stack);
    return result;
}

static int mapped(uint64_t address, size_t size, unsigned permissions) {
    return guest_memory_prefix(&worker.image.memory, (GuestAddress){address}, size, permissions) == size;
}

static int user_base(uint64_t address) {
    return address < UINT64_C(0x0000800000000000);
}

static void set_fs_base(uint64_t base) {
    active->fs_base = base;
#ifdef ELF_RUNTIME_X86_SHADOW
    active->shadow.fs_base = base;
#endif
}

static int arch_prctl(uint64_t code, uint64_t argument) {
    switch (code) {
    case 0x1002: // ARCH_SET_FS
        if (!user_base(argument)) return -1;
        set_fs_base(argument);
        return 0;
    case 0x1003: // ARCH_GET_FS
        if (!mapped(argument, sizeof(active->fs_base), GUEST_WRITE)) return -14;
        memcpy((void *)(uintptr_t)argument, &active->fs_base, sizeof(active->fs_base));
        return 0;
    default:
        return -22;
    }
}

static void futex_unlock_memory(void *ctx) {
    (void)ctx;
    ReleaseSRWLockShared(&worker.memory_lock);
}

static void futex_lock_memory(void *ctx) {
    (void)ctx;
    AcquireSRWLockShared(&worker.memory_lock);
}

static int64_t futex_guest(const uint64_t args[6]) {
    AcquireSRWLockShared(&worker.memory_lock);
    KernelFutexHooks hooks = {
        .unlock_before_sleep = futex_unlock_memory,
        .lock_after_sleep    = futex_lock_memory,
        .ctx                 = NULL,
    };
    int64_t result = kernel_futex_op(&worker.futex, &worker.image.memory, args, &hooks);
    ReleaseSRWLockShared(&worker.memory_lock);
    return result;
}

static int unmap_guest(uint64_t start, uint64_t size) {
    uint64_t mask = worker.image.memory.page_size - 1;
    if (size > UINT64_MAX - mask) return -LINUX_EINVAL;
    size = (size + mask) & ~mask;
    if (kernel_futex_has_waiter_in_range(&worker.futex, start, size))
        return -LINUX_EBUSY;
    exec_invalidate(start, size);
    return windows_munmap(&worker.image.memory, &worker.image.allocations, start, size);
}

// ---- Threads and signals (windows/threads.h, windows/signals.h) -----------------------------------

// A thread waiting for signals (rt_sigsuspend, pause, rt_sigtimedwait) holds the memory map's lock
// shared, as most calls do (handle_syscall), and lets go of it while it sleeps.
static void release_for_signal_wait(void *context) {
    (void)context;
    ReleaseSRWLockShared(&worker.memory_lock);
}

static void retake_after_signal_wait(void *context) {
    (void)context;
    AcquireSRWLockShared(&worker.memory_lock);
}

static const KernelBlockHooks signal_wait_hooks = {
    .unlock_before_sleep = release_for_signal_wait, .lock_after_sleep = retake_after_signal_wait,
};

static void set_dispatch_stack(WindowsThread *thread, unsigned char *end) {
#ifdef ELF_RUNTIME_X86_SHADOW
    thread->shadow.dispatch_sp = (void *)(((uintptr_t)end & ~(uintptr_t)15) - 16);
#else
    thread->dispatch_sp = ((uintptr_t)end & ~(uintptr_t)15) - 40;
    *(uintptr_t *)thread->dispatch_sp = 0;
#endif
}

static unsigned __stdcall enter_child(void *argument) {
    WindowsThread *thread = argument;
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    set_dispatch_stack(thread, dispatch_stack + sizeof(dispatch_stack));
    if (WaitForSingleObject(thread->ready, INFINITE) != WAIT_OBJECT_0) ExitProcess(125);
    CloseHandle(thread->ready);
    active = thread;
    if (thread->set_tid) {
        AcquireSRWLockShared(&worker.memory_lock);
        if (mapped((uintptr_t)thread->set_tid, sizeof(*thread->set_tid), GUEST_WRITE))
            __atomic_store_n(thread->set_tid, thread->guest.tid, __ATOMIC_RELEASE);
        ReleaseSRWLockShared(&worker.memory_lock);
    }
    thread->running = 1;
#ifdef ELF_RUNTIME_X86_SHADOW
    uintptr_t shadow_pc = x86_shadow_lookup_or_translate(thread->shadow.saved_rip);
    x86_64_shadow_enter_asm(&thread->shadow, shadow_pc);
#else
    RtlRestoreContext(&thread->saved, NULL);
#endif
    ExitProcess(125);
}

static int64_t clone_thread(const uint64_t args[6]) {
    // core/ checked the flags and the tid words (core/sys_task.h); args are KernelCloneArgs.
    enum {
        SETTLS = KERNEL_CLONE_SETTLS, PARENT_SETTID = KERNEL_CLONE_PARENT_SETTID,
        CHILD_CLEARTID = KERNEL_CLONE_CHILD_CLEARTID, CHILD_SETTID = KERNEL_CLONE_CHILD_SETTID,
    };
    uint64_t flags = args[0];
    if (args[1] < 4096 || !mapped(args[1] - 4096, 4096, GUEST_WRITE)) return -14;
    if ((flags & SETTLS) && !user_base(args[4])) return -1;

    WindowsThread *child = calloc(1, sizeof(*child));
    if (!child) return -12;
    child->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!child->ready) {
        free(child);
        return -11;
    }
    HANDLE ready = child->ready;
    child->fs_base = flags & SETTLS ? args[4] : active->fs_base;
    if (flags & CHILD_SETTID) child->set_tid = (void *)(uintptr_t)args[3];
    if (flags & CHILD_CLEARTID) child->guest.clear_tid = args[3];
#ifdef ELF_RUNTIME_X86_SHADOW
    // The dispatch stack is the child's own, set when it starts (enter_child).
    x86_shadow_thread_clone(&child->shadow, &active->shadow, NULL, args[1]);
    child->shadow.fs_base = child->fs_base;
#else
    child->saved = active->saved;
    child->saved.Rsp = args[1];
    child->saved.Rax = 0;
#endif
    uint32_t tid = windows_thread_add(&child->guest, &active->guest);
    uintptr_t native = _beginthreadex(NULL, 0, enter_child, child, 0, NULL);
    if (!native) {
        windows_thread_remove(&child->guest);
        CloseHandle(ready);
        free(child);
        return -11;
    }
    CloseHandle((HANDLE)native);
    if (flags & PARENT_SETTID) __atomic_store_n((uint32_t *)(uintptr_t)args[2], tid, __ATOMIC_RELEASE);
    if (!SetEvent(ready)) ExitProcess(125);
    return tid;
}

static unsigned linux_protection(unsigned protection) {
    return (protection & GUEST_READ ? 1 : 0) | (protection & GUEST_WRITE ? 2 : 0) |
           (protection & GUEST_EXEC ? 4 : 0);
}

static int64_t mmap_guest(const uint64_t args[6]) {
    enum { FILE_PRIVATE = 0x02, FILE_FIXED = 0x12, BSS_FIXED = 0x32 };
    WindowsImage *image = &worker.image;
    uint64_t flags = args[3];
    if (flags != FILE_PRIVATE && flags != FILE_FIXED && flags != BSS_FIXED) {
        if ((flags & 0x10) && args[0] && args[1])
            exec_invalidate(args[0], args[1]);
        return windows_mmap(&image->memory, &image->allocations, args);
    }

    WindowsRootFile file = {0};
    if (flags != BSS_FIXED) {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[4]);
        if (!fd || !windows_rootfs_is_file(*fd)) return -9;
        file = windows_rootfs_file(*fd);
        if (file.directory) return -19;
    }
    uint64_t mask = image->memory.page_size - 1;
    if (!args[1] || args[1] > SIZE_MAX - mask || (args[5] & mask)) return -22;
    uint64_t size = (args[1] + mask) & ~mask;
    if (flags == FILE_PRIVATE) {
        if ((args[2] & ~UINT64_C(3)) || args[5] >= file.size) return -13;
#ifdef ELF_RUNTIME_X86_SHADOW
        int is_elf = !args[0] && !args[5] && file.size >= 4 && !memcmp(file.bytes, "\177ELF", 4);
        if (is_elf) {
            ElfImage plan;
            const char *error = elf_plan_library(file.bytes, file.size, GUEST_X86_64, &plan);
            if (!error) {
                GuestRegion first = plan.regions[0], last = plan.regions[plan.region_count - 1];
                uint64_t high = last.start.value + last.size;
                if (plan.region_count < 64 && !first.start.value && !plan.file_segments[0].offset &&
                    args[2] == linux_protection(first.permissions) && high <= UINT64_MAX - mask &&
                    size == ((high + mask) & ~mask)) {
                    int result = map_elf(file.bytes, &plan, image, NULL);
                    if (result) { elf_plan_destroy(&plan); return result; }
                    MappedElf *library = &image->mapped[image->mapped_count - 1];
                    library->file = file.bytes;
                    library->segments = plan;
                    return (uintptr_t)library->base;
                }
                elf_plan_destroy(&plan);
            }
        }
#else
        const RewriteProfile *profile = !args[0] && !args[5] && file.size >= 4 &&
            !memcmp(file.bytes, "\177ELF", 4) ? find_profile(file.bytes, file.size) : NULL;
        if (profile) {
            ElfImage plan;
            const char *error = elf_plan_library(file.bytes, file.size, GUEST_X86_64, &plan);
            if (error) return -8;
            GuestRegion first = plan.regions[0], last = plan.regions[plan.region_count - 1];
            uint64_t high = last.start.value + last.size;
            if (plan.region_count < 64 && !first.start.value && !plan.file_segments[0].offset &&
                args[2] == linux_protection(first.permissions) && high <= UINT64_MAX - mask &&
                size == ((high + mask) & ~mask)) {
                int result = map_elf(file.bytes, &plan, profile, image, NULL);
                if (result) { elf_plan_destroy(&plan); return result; }
                MappedElf *library = &image->mapped[image->mapped_count - 1];
                library->file = file.bytes;
                library->segments = plan;
                return (uintptr_t)library->base;
            }
            elf_plan_destroy(&plan);
        }
#endif
        uint64_t request[6] = {args[0], size, 3, 0x22, 0, 0};
        int64_t address = windows_mmap(&image->memory, &image->allocations, request);
        if (address < 0) return address;
        size_t available = file.size - args[5];
        memcpy((void *)(uintptr_t)address, file.bytes + args[5], size < available ? size : available);
        image->memory.regions[image->memory.region_count - 1].permissions &= ~GUEST_ANONYMOUS;
        int result = windows_mprotect(&image->memory, address, size, args[2]);
        if (!result) return address;
        windows_munmap(&image->memory, &image->allocations, address, size);
        return result;
    }
    for (size_t index = 0; index < image->mapped_count; ++index) {
        MappedElf *library = &image->mapped[index];
        uint64_t base = (uintptr_t)library->base;
        if (!library->file || args[0] - base >= library->size) continue;
        if (flags == FILE_FIXED && library->file != file.bytes) return -13;
        ElfImage *plan = &library->segments;
        for (size_t segment = 1; segment < plan->region_count; ++segment) {
            GuestRegion region = plan->regions[segment];
            struct ElfFileSegment contents = plan->file_segments[segment];
            if (args[2] != linux_protection(region.permissions)) continue;
            uint64_t start = region.start.value & ~mask;
            uint64_t end = (region.start.value + region.size + mask) & ~mask;
            uint64_t offset = contents.offset & ~mask;
            uint64_t bit = UINT64_C(1) << segment;
            uint64_t *done = &library->file_mapped;
            if (flags == BSS_FIXED) {
                if (!(library->file_mapped & bit) || !(region.permissions & GUEST_WRITE)) continue;
                start = (region.start.value + contents.size + mask) & ~mask;
                offset = 0;
                done = &library->bss_mapped;
            }
            if (!(*done & bit) && start < end && args[0] == base + start &&
                size == end - start && args[5] == offset) {
                *done |= bit;
                return args[0];
            }
        }
        return -13;
    }
    if (flags != BSS_FIXED) return -13;
    exec_invalidate(args[0], size);
    return windows_mmap(&image->memory, &image->allocations, args);
}

static int path_argument_norm(uint64_t dir, uint64_t address, char abs_path[EXEC_PATH_MAX], int *dir_req) {
    char raw[EXEC_PATH_MAX];
    int error = guest_copy_string(&worker.image.memory, address, raw, sizeof(raw));
    if (error) return error;
    if (!*raw) return -LINUX_ENOENT;
    if (*raw != '/' && (int)(uint32_t)dir != KERNEL_AT_FDCWD) return -LINUX_EBADF;
    return kernel_path_normalize(worker.cwd[0] ? worker.cwd : "/", raw, abs_path, EXEC_PATH_MAX, dir_req);
}

static int path_argument(uint64_t dir, uint64_t address, char *path) {
    return path_argument_norm(dir, address, path, NULL);
}

static int fill_kernel_stat_fd(int fd_num, KernelStat *ks) {
    *ks = (KernelStat){.nlink = 1, .uid = guest_effective_uid(), .gid = guest_effective_gid(), .blksize = 4096};
    const GuestFdResource *fd = guest_fd_get(&worker.files, fd_num);
    if (!fd) return -LINUX_EBADF;
    WindowsRootFile file = {0};
    if (windows_rootfs_is_file(*fd)) file = windows_rootfs_file(*fd);
    else if (windows_events_is_virtual(*fd)) {
        if (fd->ops && fd->ops->stat) return fd->ops->stat(fd->metadata, ks);
        ks->mode = 0600u;
    }
    else if (guest_socket_resource(*fd)) ks->mode = 0140777u;
    else {
        HANDLE handle = (HANDLE)fd->handle;
        DWORD type = GetFileType(handle);
        ks->mode = (type == FILE_TYPE_PIPE ? 0010000u : type == FILE_TYPE_CHAR ? 0020000u : 0100000u) | 0600u;
        LARGE_INTEGER bytes;
        if (type == FILE_TYPE_DISK && GetFileSizeEx(handle, &bytes)) ks->size = bytes.QuadPart;
    }
    if (file.directory) {
        ks->ino = file.file_offset;
        ks->mode = 0040555u;
        ks->nlink = 2;
    } else if (file.bytes) {
        ks->ino = file.file_offset;
        ks->mode = 0100444u;
        ks->size = (int64_t)file.size;
    }
    ks->blocks = ks->size / 512 + (ks->size % 512 != 0);
    return 0;
}

static int fill_kernel_stat_path(uint64_t dir, uint64_t path_addr, uint64_t flags, KernelStat *ks) {
    char path[EXEC_PATH_MAX];
    int error = guest_copy_string(&worker.image.memory, path_addr, path, sizeof(path));
    if (error) return error;
    if (!*path && (flags & KERNEL_AT_EMPTY_PATH)) {
        if ((int)(uint32_t)dir == KERNEL_AT_FDCWD) strcpy(path, "/");
        else return fill_kernel_stat_fd((int)(uint32_t)dir, ks);
    } else {
        if (!*path) return -LINUX_ENOENT;
        if (*path != '/' && (int)(uint32_t)dir != KERNEL_AT_FDCWD) return -LINUX_EBADF;
    }
    char abs_path[EXEC_PATH_MAX];
    error = kernel_path_normalize(worker.cwd[0] ? worker.cwd : "/", path, abs_path, sizeof(abs_path), NULL);
    if (error) return error;
    int64_t vr = kernel_vfs_try_stat(&worker.vfs, abs_path, (flags & KERNEL_AT_SYMLINK_NOFOLLOW) != 0, ks);
    if (vr != KERNEL_VFS_PASSTHROUGH) return (int)vr;
    int64_t mr = windows_host_mount_stat(&worker.host_mount, abs_path, ks);
    if (mr != KERNEL_VFS_PASSTHROUGH) return (int)mr;
    WindowsRootFile file = {0};
    error = windows_rootfs_lookup(abs_path, &file);
    if (error == -LINUX_ENOENT) {
        int64_t fb = kernel_vfs_try_etc_fallback_stat(&worker.vfs, abs_path, ks);
        if (fb != KERNEL_VFS_PASSTHROUGH) return (int)fb;
    }
    if (error) return error;
    *ks = (KernelStat){.nlink = 1, .uid = guest_effective_uid(), .gid = guest_effective_gid(), .blksize = 4096};
    if (file.directory) {
        ks->ino = file.file_offset;
        ks->mode = 0040555u;
        ks->nlink = 2;
    } else {
        ks->ino = file.file_offset;
        ks->mode = 0100444u;
        ks->size = (int64_t)file.size;
    }
    ks->blocks = ks->size / 512 + (ks->size % 512 != 0);
    return 0;
}

static int64_t file_status(GuestOperation op, const uint64_t args[6]) {
    uint64_t output = op == GUEST_FSTAT ? args[1] : args[2];
    if (!mapped(output, sizeof(LinuxStatX86_64), GUEST_WRITE)) return -LINUX_EFAULT;
    KernelStat ks;
    int error = op == GUEST_FSTAT
                    ? fill_kernel_stat_fd((int)(uint32_t)args[0], &ks)
                    : fill_kernel_stat_path(args[0], args[1], args[3], &ks);
    if (error) return error;
    LinuxStatX86_64 wire;
    abi_encode_stat_x86_64(&ks, &wire);
    memcpy((void *)(uintptr_t)output, &wire, sizeof(wire));
    return 0;
}

static int64_t file_statx(const uint64_t args[6]) {
    uint64_t flags = args[2], mask = args[3], output = args[4];
    if ((flags & ~(uint64_t)(KERNEL_AT_EMPTY_PATH | KERNEL_AT_SYMLINK_NOFOLLOW |
                             KERNEL_AT_NO_AUTOMOUNT | KERNEL_AT_STATX_SYNC_TYPE)) ||
        (flags & KERNEL_AT_STATX_SYNC_TYPE) == KERNEL_AT_STATX_SYNC_TYPE ||
        (mask & UINT64_C(0x80000000)))
        return -LINUX_EINVAL;
    if (!mapped(output, sizeof(LinuxStatx), GUEST_WRITE)) return -LINUX_EFAULT;
    KernelStat ks;
    int error = fill_kernel_stat_path(args[0], args[1], flags, &ks);
    if (error) return error;
    LinuxStatx wire;
    abi_encode_statx(&ks, &wire);
    memcpy((void *)(uintptr_t)output, &wire, sizeof(wire));
    return 0;
}

static int64_t emit_windows_statfs(uint64_t output) {
    if (!mapped(output, sizeof(LinuxStatfs), GUEST_WRITE)) return -LINUX_EFAULT;
    KernelStatfs fs = {
        .f_type = LINUX_SQUASHFS_MAGIC,
        .f_bsize = 4096,
        .f_blocks = 262144,
        .f_bfree = 0,
        .f_bavail = 0,
        .f_files = 65536,
        .f_ffree = 0,
        .f_namelen = 255,
        .f_frsize = 4096,
    };
    LinuxStatfs wire;
    abi_encode_statfs(&fs, &wire);
    memcpy((void *)(uintptr_t)output, &wire, sizeof(wire));
    return 0;
}

static int64_t guest_random(const uint64_t args[6]) {
    if (args[2] & ~UINT64_C(7)) return -22;
    size_t size = args[1] > 256 * 1024 ? 256 * 1024 : (size_t)args[1];
    if (!size) return 0;
    size = guest_memory_prefix(&worker.image.memory, (GuestAddress){args[0]}, size, GUEST_WRITE);
    if (!size) return -14;
    if (BCryptGenRandom(NULL, (void *)(uintptr_t)args[0], (ULONG)size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return -5;
    return size;
}

static int64_t guest_pipe(const uint64_t args[6]) {
    int fds[2];
    if (!mapped(args[0], sizeof(fds), GUEST_WRITE)) return -LINUX_EFAULT;
    int err = windows_pipe_create(&worker.files, args[1], fds);
    if (err) return err;
    memcpy((void *)(uintptr_t)args[0], fds, sizeof(fds));
    return 0;
}

static int64_t guest_socketpair(const uint64_t args[6]) {
    enum { LINUX_AF_UNIX = 1, LINUX_SOCK_NONBLOCK = 04000, LINUX_SOCK_CLOEXEC = 02000000 };
    if (args[0] != LINUX_AF_UNIX) return -LINUX_EAFNOSUPPORT;
    if (args[2] != 0) return -LINUX_EPROTONOSUPPORT;
    int fds[2];
    if (!mapped(args[3], sizeof(fds), GUEST_WRITE)) return -LINUX_EFAULT;
    uint64_t open_flags = ((args[1] & LINUX_SOCK_NONBLOCK) ? KOPEN_NONBLOCK : 0) |
                          ((args[1] & LINUX_SOCK_CLOEXEC) ? KOPEN_CLOEXEC : 0);
    int err = kernel_socketpair_create(&worker.files, (int)(args[1] & 0xff), open_flags, fds);
    if (err) return err;
    memcpy((void *)(uintptr_t)args[3], fds, sizeof(fds));
    return 0;
}

static int64_t poll_now(uint64_t address, uint64_t count) {
    if (!count) return 0;
    if (count > GUEST_FD_LIMIT) return -22;
    size_t size = (size_t)count * sizeof(GuestPollFd);
    if (!mapped(address, size, GUEST_READ | GUEST_WRITE)) return -LINUX_EFAULT;
    GuestPollFd stack_entries[64];
    GuestPollFd *entries = count <= 64 ? stack_entries : malloc(size);
    if (!entries) return -LINUX_ENOMEM;
    memcpy(entries, (const void *)(uintptr_t)address, size);
    int ready = 0;
    for (size_t index = 0; index < count; ++index) {
        GuestPollFd *entry = &entries[index];
        const GuestFdResource *fd = guest_fd_get(&worker.files, entry->fd);
        entry->revents = 0;
        if (!fd) entry->revents = entry->fd < 0 ? 0 : 32;
        else if (windows_rootfs_is_file(*fd)) entry->revents = entry->events & 5;
        else if (guest_socket_resource(*fd))
            entry->revents = (uint16_t)guest_socket_poll(*fd, entry->events & 7);
        else if (windows_events_is_virtual(*fd)) {
            if (entries != stack_entries) free(entries);
            return -LINUX_ENOSYS;
        }
        else
            entry->revents = (uint16_t)(windows_stream_poll(*fd) &
                                        (entry->events | GUEST_EVENT_ERR | GUEST_EVENT_HUP));
        ready += entry->revents != 0;
    }
    memcpy((void *)(uintptr_t)address, entries, size);
    if (entries != stack_entries) free(entries);
    return ready;
}

static int64_t guest_nanosleep(uint64_t address, uint64_t left) {
    KernelBlockHooks hooks = {
        .unlock_before_sleep = futex_unlock_memory,
        .lock_after_sleep    = futex_lock_memory,
        .ctx                 = NULL,
    };
    return windows_nanosleep_guest(&worker.image.memory, address, left, &hooks);
}

// ---- fork ---------------------------------------------------------------------------------------
//
// A child process is a new worker started from a snapshot of this one (windows/fork.h): the
// guest's memory, the calling thread's registers, the file descriptors that can live in another
// process, the signal dispositions, and what the worker keeps about them. The calling thread is
// the child's only one.

enum { PART_PROCESS = 1, PART_THREAD, PART_FILES, PART_ALLOCATIONS };

typedef struct {
    int32_t parent;
    uint32_t trace, stats;
    uint64_t brk, vdso, vdso_sigreturn;
    uint64_t replacement, rootfs, executable; // inherited handles, or 0
    uint64_t mapped_count;
    struct { uint64_t base, low, size; } mapped[128];
    LinuxSigAction actions[64];
    char cwd[EXEC_PATH_MAX];
    char replacement_path[EXEC_PATH_MAX];
} ForkProcess;

enum { FORK_XSAVE_BYTES = 4096 };

typedef struct {
    GuestContext regs; // its xsave points nowhere: the area follows
    _Alignas(64) unsigned char xsave[FORK_XSAVE_BYTES];
    uint64_t fs_base, clear_tid;
    uint64_t signal_mask;
    LinuxStackT altstack;
} ForkThread;

typedef struct {
    int32_t fd;
    uint32_t flags; // GUEST_FD_CLOEXEC
    WindowsStreamRecord stream;
} ForkFile;

// The descriptors that can live in another process, each with an inheritable copy of its handle
// listed in `snapshot`; their copies are closed with `copies` after the child starts.
static int snapshot_files(WindowsSnapshot *snapshot, ForkFile **files, size_t *count) {
    *files = calloc(GUEST_FD_LIMIT, sizeof(**files));
    *count = 0;
    if (!*files) return -LINUX_ENOMEM;
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        const GuestFdResource *resource = guest_fd_get(&worker.files, fd);
        ForkFile *file = &(*files)[*count];
        if (!resource || !windows_stream_inherit(*resource, &file->stream)) continue;
        file->fd = fd;
        file->flags = (uint32_t)guest_fd_get_flags(&worker.files, fd);
        ++*count;
        int error = windows_snapshot_inherit(snapshot, (HANDLE)(uintptr_t)file->stream.handle);
        if (error) return error;
    }
    return 0;
}

static void close_file_copies(ForkFile *files, size_t count) {
    for (size_t index = 0; index < count; ++index) CloseHandle((HANDLE)(uintptr_t)files[index].stream.handle);
    free(files);
}

// Starts a process that is this one, but for its thread: `regs`, its TLS and its clear_tid word.
// Returns its pid, or a negative errno.
static int64_t spawn_child(KernelTask *task, const GuestContext *regs, uint64_t fs_base, uint64_t clear_tid) {
    if (regs->xsave_size > FORK_XSAVE_BYTES) return -LINUX_ENOSYS;
    static ForkProcess process; // big, and only the forking thread writes it, under memory_lock
    process = (ForkProcess){
        .parent = worker.process.pid, .trace = (uint32_t)worker.trace, .stats = (uint32_t)worker.stats,
        .brk = worker.image.brk, .vdso = worker.image.vdso.value, .vdso_sigreturn = worker.process.vdso_sigreturn,
        .replacement = worker.replacement != INVALID_HANDLE_VALUE ? (uintptr_t)worker.replacement : 0,
        .rootfs = (uintptr_t)worker.rootfs, .executable = (uintptr_t)worker.executable,
        .mapped_count = worker.image.mapped_count,
    };
    for (size_t index = 0; index < worker.image.mapped_count; ++index) {
        const MappedElf *elf = &worker.image.mapped[index];
        process.mapped[index].base = (uintptr_t)elf->base;
        process.mapped[index].low = elf->low;
        process.mapped[index].size = elf->size;
    }
    memcpy(process.actions, worker.process.actions, sizeof(process.actions));
    strcpy(process.cwd, worker.cwd);
    if (worker.replacement_path) strcpy(process.replacement_path, worker.replacement_path);

    static ForkThread thread;
    thread = (ForkThread){.regs = *regs, .fs_base = fs_base, .clear_tid = clear_tid,
                          .signal_mask = task->signal_mask, .altstack = task->altstack};
    if (regs->xsave) memcpy(thread.xsave, regs->xsave, regs->xsave_size);
    thread.regs.xsave = NULL;

    size_t allocation_count = windows_allocations_list(worker.image.allocations, NULL, 0);
    uint64_t (*allocations)[2] = malloc((allocation_count ? allocation_count : 1) * sizeof(*allocations));
    WindowsSnapshot *snapshot = windows_snapshot_new();
    ForkFile *files = NULL;
    size_t file_count = 0;
    int error = !allocations || !snapshot ? -LINUX_ENOMEM : 0;
    if (!error) {
        windows_allocations_list(worker.image.allocations, allocations, allocation_count);
        error = snapshot_files(snapshot, &files, &file_count);
    }
    if (!error) error = windows_snapshot_add(snapshot, PART_PROCESS, &process, sizeof(process));
    if (!error) error = windows_snapshot_add(snapshot, PART_THREAD, &thread, sizeof(thread));
    if (!error) error = windows_snapshot_add(snapshot, PART_FILES, files, file_count * sizeof(*files));
    if (!error) error = windows_snapshot_add(snapshot, PART_ALLOCATIONS, allocations,
                                             allocation_count * sizeof(*allocations));
    if (!error) error = windows_snapshot_add_memory(snapshot, &worker.image.memory);
    if (!error && process.replacement) error = windows_snapshot_inherit(snapshot, worker.replacement);
    if (!error && process.rootfs) error = windows_snapshot_inherit(snapshot, worker.rootfs);
    if (!error && process.executable) error = windows_snapshot_inherit(snapshot, worker.executable);
    HANDLE child = NULL;
    int32_t pid = 0;
    if (!error) error = windows_snapshot_spawn(snapshot, &child, &pid);
    if (!error) error = windows_child_add(child, pid);
    if (files) close_file_copies(files, file_count);
    windows_snapshot_free(snapshot);
    free(allocations);
    return error ? error : pid;
}

// vfork (core/vfork.h): the child runs in this process until it calls execve or exits; then it
// becomes a process of its own that makes that call again (become_vfork_child), and the thread is
// its parent again. What the parent keeps of the worker's own state; the core keeps the rest.
typedef struct {
    uint64_t fs_base, clear_tid;
    char cwd[EXEC_PATH_MAX];
} VforkHost;

static int64_t start_vfork(KernelTask *task, const KernelCloneArgs *request) {
    VforkHost *host = malloc(sizeof(*host));
    if (!host) return -LINUX_ENOMEM;
    *host = (VforkHost){.fs_base = active->fs_base, .clear_tid = active->guest.clear_tid};
    strcpy(host->cwd, worker.cwd);
    int error = kernel_vfork_start(task, &worker.files, host);
    if (error) {
        free(host);
        return error;
    }
    if (request->flags & KERNEL_CLONE_SETTLS) set_fs_base(request->tls);
    active->guest.clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    if (request->stack) worker.process.abi->set_stack_pointer(task->regs, request->stack);
    return 0;
}

// The vfork child that runs now makes system call `number`, execve or an exit, in a process of
// its own; the thread is the parent again, with its registers. Returns what the parent's clone
// returns: the child's pid, or a negative errno.
static int64_t become_vfork_child(KernelTask *task, uint64_t number) {
    GuestContext *again = worker.process.abi->context_save(task->regs);
    int64_t pid = -LINUX_ENOMEM;
    if (again) {
        worker.process.abi->syscall_restart(again, number);
        pid = spawn_child(task, again, active->fs_base, active->guest.clear_tid);
        free(again);
    }
    VforkHost *host = kernel_vfork_finish(task, &worker.files);
    strcpy(worker.cwd, host->cwd);
    set_fs_base(host->fs_base);
    active->guest.clear_tid = host->clear_tid;
    free(host);
    return pid;
}

static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    KernelCloneArgs request = {args[0], args[1], args[2], args[3], args[4]};
    GuestContext *regs = task->regs;
    if (!regs) return -LINUX_ENOSYS;
    if ((request.flags & KERNEL_CLONE_SETTLS) && !user_base(request.tls)) return -LINUX_EPERM;
    if (request.flags & KERNEL_CLONE_VM) return start_vfork(task, &request);
    GuestContext child = *regs;
    worker.process.abi->syscall_return(&child, 0);
    if (request.stack) worker.process.abi->set_stack_pointer(&child, request.stack);
    return spawn_child(task, &child, request.flags & KERNEL_CLONE_SETTLS ? request.tls : active->fs_base,
                       request.flags & KERNEL_CLONE_CHILD_CLEARTID ? request.child_tid : 0);
}

// The fork child's start: everything the snapshot says, put back where it was. Returns only on
// failure, with a message.
static const char *restore_fork(const WindowsSnapshotView *view, const ForkThread **thread) {
    size_t size;
    const ForkProcess *process = windows_snapshot_find(view, PART_PROCESS, &size);
    if (!process || size != sizeof(*process)) return "fork snapshot without its process";
    *thread = windows_snapshot_find(view, PART_THREAD, &size);
    if (!*thread || size != sizeof(**thread)) return "fork snapshot without its thread";
    if (windows_snapshot_restore_memory(view, &worker.image.memory, protection))
        return "an address of the parent is taken in the child";

    worker.trace = (int)process->trace;
    worker.stats = (int)process->stats;
    worker.image.brk = process->brk;
    worker.image.vdso = (GuestAddress){process->vdso};
    worker.image.mapped_count = process->mapped_count;
    for (size_t index = 0; index < process->mapped_count; ++index)
        worker.image.mapped[index] = (MappedElf){.base = (unsigned char *)(uintptr_t)process->mapped[index].base,
                                                 .low = process->mapped[index].low,
                                                 .size = (size_t)process->mapped[index].size};
    const uint64_t (*allocations)[2] = windows_snapshot_find(view, PART_ALLOCATIONS, &size);
    worker.image.allocations = allocations ? windows_allocations_adopt(allocations, size / sizeof(*allocations)) : NULL;
    strcpy(worker.cwd, process->cwd);
    worker.replacement = process->replacement ? (HANDLE)(uintptr_t)process->replacement : INVALID_HANDLE_VALUE;
    if (process->replacement_path[0] && !(worker.replacement_path = _strdup(process->replacement_path)))
        return "cannot allocate the exec path";
    worker.executable = (HANDLE)(uintptr_t)process->executable;
    if (process->rootfs) {
        worker.rootfs = (HANDLE)(uintptr_t)process->rootfs;
        if (windows_rootfs_init(worker.rootfs)) return "invalid read-only Linux rootfs pack";
    }

    guest_fd_table_init(&worker.files);
    windows_events_init(&worker.files, &worker.fd_lock, &worker.memory_lock);
    const ForkFile *files = windows_snapshot_find(view, PART_FILES, &size);
    for (size_t index = 0; files && index < size / sizeof(*files); ++index) {
        GuestFdResource resource;
        if (windows_stream_adopt(&files[index].stream, &resource) ||
            guest_fd_install(&worker.files, files[index].fd, resource, files[index].flags) < 0)
            return "cannot adopt a file descriptor";
    }

    windows_children_init(process->parent);
    worker.process = (KernelProcess){.machine = GUEST_X86_64, .pid = (int32_t)GetCurrentProcessId(),
                                     .abi = &guest_abi_x86_64, .memory = &worker.image.memory,
                                     .vdso_sigreturn = process->vdso_sigreturn};
    memcpy(worker.process.actions, process->actions, sizeof(process->actions));
    return NULL;
}

static int64_t operation(KernelTask *task, GuestOperation op, const uint64_t args[6]) {
    (void)task; // the calling thread is `active`
    if (op == GUEST_SOCKETPAIR) return guest_socketpair(args);
    if (op == GUEST_SHUTDOWN || op == GUEST_SENDTO || op == GUEST_RECVFROM) {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (fd && windows_events_is_virtual(*fd)) {
            if (op == GUEST_SHUTDOWN)
                return (fd->ops && fd->ops->shutdown) ? fd->ops->shutdown(fd->metadata, (int)args[1]) : -LINUX_ENOTSOCK;
            if (fd->ops && (op == GUEST_SENDTO ? fd->ops->sendto != NULL : fd->ops->recvfrom != NULL))
                return guest_socket_operation(&sockets, op, args);
            int writing = (op == GUEST_SENDTO);
            if (!mapped(args[1], (size_t)args[2], writing ? GUEST_READ : GUEST_WRITE)) return -LINUX_EFAULT;
            int nb_msg = (args[3] & 0x40u) != 0; // MSG_DONTWAIT
            return windows_kernel_fd_rw(&worker.image.memory, *fd, (GuestAddress){args[1]},
                                        (size_t)args[2], writing, nb_msg ? NULL : &io_block_hooks);
        }
    }
    if (op >= GUEST_SOCKET && op <= GUEST_RECVMSG) return guest_socket_operation(&sockets, op, args);
    switch (op) {
    case GUEST_OPENAT: case GUEST_ACCESSAT: {
        char path[EXEC_PATH_MAX];
        int dir_req = 0;
        int error = path_argument_norm(args[0], args[1], path, &dir_req);
        if (error) return error;
        if (op == GUEST_OPENAT) {
            int64_t vfd = kernel_vfs_try_open(&worker.vfs, path, dir_req, args[2], (uint32_t)args[3]);
            if (vfd != KERNEL_VFS_PASSTHROUGH) return vfd;
            int64_t mfd = windows_host_mount_open(&worker.host_mount, &worker.files, path, dir_req, args[2], (uint32_t)args[3]);
            if (mfd != KERNEL_VFS_PASSTHROUGH) return mfd;
            int64_t rfd = windows_rootfs_open(&worker.files, path, args[2]);
            if (rfd == -LINUX_ENOENT) {
                int64_t fb = kernel_vfs_try_etc_fallback_open(&worker.vfs, path, args[2]);
                if (fb != KERNEL_VFS_PASSTHROUGH) return fb;
            }
            return rfd;
        }
        int64_t va = kernel_vfs_try_access(&worker.vfs, path, (uint32_t)args[2]);
        if (va != KERNEL_VFS_PASSTHROUGH) return va;
        KernelStat mks;
        int64_t ma = windows_host_mount_stat(&worker.host_mount, path, &mks);
        if (ma != KERNEL_VFS_PASSTHROUGH) return ma;
        WindowsRootFile file;
        error = windows_rootfs_lookup(path, &file);
        if (error == -LINUX_ENOENT) {
            KernelStat ks;
            int64_t fb = kernel_vfs_try_etc_fallback_stat(&worker.vfs, path, &ks);
            if (fb != KERNEL_VFS_PASSTHROUGH) return fb;
        }
        return error ? error : (args[2] & 3) ? -LINUX_EACCES : 0;
    }
    case GUEST_MKDIRAT: {
        char path[EXEC_PATH_MAX];
        int error = path_argument(args[0], args[1], path);
        if (error) return error;
        int64_t vr = kernel_vfs_try_mkdir(&worker.vfs, path, (uint32_t)args[2]);
        if (vr != KERNEL_VFS_PASSTHROUGH) return vr;
        int64_t mr = windows_host_mount_mkdir(&worker.host_mount, path);
        return mr != KERNEL_VFS_PASSTHROUGH ? mr : -LINUX_EROFS;
    }
    case GUEST_UNLINKAT: {
        char path[EXEC_PATH_MAX];
        int error = path_argument(args[0], args[1], path);
        if (error) return error;
        int64_t vr = kernel_vfs_try_unlink(&worker.vfs, path, (args[2] & KERNEL_AT_REMOVEDIR) != 0);
        if (vr != KERNEL_VFS_PASSTHROUGH) return vr;
        int64_t mr = windows_host_mount_unlink(&worker.host_mount, path, (args[2] & KERNEL_AT_REMOVEDIR) != 0);
        return mr != KERNEL_VFS_PASSTHROUGH ? mr : -LINUX_EROFS;
    }
    case GUEST_RENAMEAT: {
        char p1[EXEC_PATH_MAX], p2[EXEC_PATH_MAX];
        int e1 = path_argument(args[0], args[1], p1);
        int e2 = e1 ? e1 : path_argument(args[2], args[3], p2);
        if (e2) return e2;
        int64_t vr = kernel_vfs_try_rename(&worker.vfs, p1, p2);
        return vr != KERNEL_VFS_PASSTHROUGH ? vr : -LINUX_EROFS;
    }
    case GUEST_SYMLINKAT: {
        char target[EXEC_PATH_MAX], linkp[EXEC_PATH_MAX];
        int e1 = guest_copy_string(&worker.image.memory, args[0], target, sizeof(target));
        int e2 = e1 ? e1 : path_argument(args[1], args[2], linkp);
        if (e2) return e2;
        int64_t vr = kernel_vfs_try_symlink(&worker.vfs, target, linkp);
        return vr != KERNEL_VFS_PASSTHROUGH ? vr : -LINUX_EROFS;
    }
    case GUEST_READLINKAT: {
        if (!args[3]) return -LINUX_EINVAL;
        char path[EXEC_PATH_MAX];
        int error = path_argument(args[0], args[1], path);
        if (error) return error;
        char out[EXEC_PATH_MAX];
        int64_t vr = kernel_vfs_try_readlink(&worker.vfs, path, out, sizeof(out));
        if (vr == KERNEL_VFS_PASSTHROUGH) return -LINUX_EINVAL;
        if (vr < 0) return vr;
        size_t n = (size_t)vr < args[3] ? (size_t)vr : (size_t)args[3];
        if (!mapped(args[2], n, GUEST_WRITE)) return -LINUX_EFAULT;
        if (n) memcpy((void *)(uintptr_t)args[2], out, n);
        return (int64_t)n;
    }
    case GUEST_FTRUNCATE: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        if (fd->kind == GUEST_FILE_KERNEL && fd->ops && fd->ops->ftruncate)
            return fd->ops->ftruncate(fd->metadata, (int64_t)args[1]);
        return -LINUX_EINVAL;
    }
    case GUEST_CHDIR: {
        char path[EXEC_PATH_MAX];
        int error = path_argument(KERNEL_AT_FDCWD, args[0], path);
        if (error) return error;
        KernelStat ks;
        int64_t vr = kernel_vfs_try_stat(&worker.vfs, path, 0, &ks);
        if (vr != KERNEL_VFS_PASSTHROUGH) {
            if (vr < 0) return vr;
            if ((ks.mode & 0170000u) != 0040000u) return -LINUX_ENOTDIR;
        } else {
            WindowsRootFile f;
            error = windows_rootfs_lookup(path, &f);
            if (error) return error;
            if (!f.directory) return -LINUX_ENOTDIR;
        }
        strcpy(worker.cwd, path);
        return 0;
    }
    case GUEST_FSTAT: case GUEST_STATAT: return file_status(op, args);
    case GUEST_STATX: return file_statx(args);
    case GUEST_STATFS: {
        char path[EXEC_PATH_MAX];
        int error = path_argument(KERNEL_AT_FDCWD, args[0], path);
        if (error) return error;
        KernelStatfs kfs;
        int64_t vr = kernel_vfs_try_statfs(&worker.vfs, path, &kfs);
        if (vr != KERNEL_VFS_PASSTHROUGH) {
            if (vr < 0) return vr;
            if (!mapped(args[1], sizeof(LinuxStatfs), GUEST_WRITE)) return -LINUX_EFAULT;
            LinuxStatfs wire;
            abi_encode_statfs(&kfs, &wire);
            memcpy((void *)(uintptr_t)args[1], &wire, sizeof(wire));
            return 0;
        }
        WindowsRootFile file;
        error = windows_rootfs_lookup(path, &file);
        return error ? error : emit_windows_statfs(args[1]);
    }
    case GUEST_FSTATFS: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        if (fd->kind == GUEST_FILE_KERNEL && fd->ops && fd->ops->statfs) {
            if (!mapped(args[1], sizeof(LinuxStatfs), GUEST_WRITE)) return -LINUX_EFAULT;
            KernelStatfs kfs;
            int err = fd->ops->statfs(fd->metadata, &kfs);
            if (err) return err;
            LinuxStatfs wire;
            abi_encode_statfs(&kfs, &wire);
            memcpy((void *)(uintptr_t)args[1], &wire, sizeof(wire));
            return 0;
        }
        return emit_windows_statfs(args[1]);
    }
    case GUEST_PREAD: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        if (fd->kind == GUEST_FILE_KERNEL && fd->ops && fd->ops->pread)
            return fd->ops->pread(fd->metadata, (void *)(uintptr_t)args[1], (size_t)args[2], (int64_t)args[3]);
        if (windows_rootfs_is_file(*fd))
            return windows_rootfs_pread(*fd, (void *)(uintptr_t)args[1], (size_t)args[2], args[3]);
        return -LINUX_ESPIPE;
    }
    case GUEST_PWRITE: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        if (fd->kind == GUEST_FILE_KERNEL && fd->ops && fd->ops->pwrite)
            return fd->ops->pwrite(fd->metadata, (const void *)(uintptr_t)args[1], (size_t)args[2], (int64_t)args[3]);
        return windows_rootfs_is_file(*fd) ? -LINUX_EROFS : -LINUX_ESPIPE;
    }
    case GUEST_FSYNC: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        return fd ? 0 : -LINUX_EBADF;
    }
    case GUEST_FLOCK: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        return fd ? 0 : -LINUX_EBADF;
    }
    case GUEST_GETDENTS: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        size_t capacity = args[2] > INT32_MAX ? INT32_MAX : (size_t)args[2];
        size_t available = guest_memory_prefix(&worker.image.memory, (GuestAddress){args[1]},
                                               capacity, GUEST_WRITE);
        if (capacity && !available) return -LINUX_EFAULT;
        if (fd->kind == GUEST_FILE_KERNEL && fd->ops) {
            if (!fd->ops->getdents) return -LINUX_ENOTDIR;
            return fd->ops->getdents(fd->metadata, (void *)(uintptr_t)args[1], available);
        }
        if (!windows_rootfs_is_file(*fd) || !windows_rootfs_file(*fd).directory) return -LINUX_ENOTDIR;
        int64_t result = windows_rootfs_getdents(*fd, (void *)(uintptr_t)args[1], available);
        return result == -LINUX_EINVAL && available < capacity ? -LINUX_EFAULT : result;
    }
    case GUEST_LSEEK: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        if (fd->kind == GUEST_FILE_KERNEL && fd->ops)
            return fd->ops->lseek ? fd->ops->lseek(fd->metadata, (int64_t)args[1], (int)args[2]) : -LINUX_ESPIPE;
        return windows_rootfs_is_file(*fd) ? windows_rootfs_seek(*fd, args[1], args[2]) : -LINUX_ESPIPE;
    }
    case GUEST_FCNTL: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (args[1] == 5 || args[1] == 6 || args[1] == 7 ||
            args[1] == 36 || args[1] == 37 || args[1] == 38) {
            if (!mapped(args[2], 32, GUEST_READ)) return -LINUX_EFAULT;
            if (args[1] == 5 || args[1] == 36) {
                if (!mapped(args[2], 32, GUEST_WRITE)) return -LINUX_EFAULT;
                int16_t unlck = 2; // F_UNLCK
                memcpy((void *)(uintptr_t)args[2], &unlck, sizeof(unlck));
            }
            return 0;
        }
        if (guest_socket_resource(*fd)) return guest_socket_fcntl(*fd, args[1], args[2]);
        if (windows_events_is_virtual(*fd)) return windows_events_fcntl(*fd, args[1], args[2]);
        if (windows_rootfs_is_file(*fd))
            return args[1] == 3 ? (windows_rootfs_file(*fd).directory ? KOPEN_DIRECTORY : 0) : -LINUX_EINVAL;
        return windows_stream_fcntl(*fd, (unsigned)args[1], args[2]);
    }
    case GUEST_IOCTL: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        if (windows_events_is_virtual(*fd))
            return windows_kernel_fd_ioctl(&worker.image.memory, *fd, (uint32_t)args[1], args[2]);
        if (args[1] != KERNEL_FIONBIO || windows_rootfs_is_file(*fd)) return -LINUX_ENOTTY;
        int setting;
        if (!mapped(args[2], sizeof(setting), GUEST_READ)) return -LINUX_EFAULT;
        memcpy(&setting, (const void *)(uintptr_t)args[2], sizeof(setting));
        if (guest_socket_resource(*fd)) return guest_socket_fcntl(*fd, 4, setting ? GUEST_EVENT_NONBLOCK : 0);
        return windows_stream_set_flags(*fd, setting ? GUEST_EVENT_NONBLOCK : 0);
    }
    case GUEST_PIPE: return guest_pipe(args);
    case GUEST_TIMERFD_CREATE: return kernel_timerfd_create(&worker.files, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET: return windows_timerfd_settime_guest(&worker.files, &worker.image.memory, args);
    case GUEST_TIMERFD_GET: return windows_timerfd_gettime_guest(&worker.files, &worker.image.memory, args);
    case GUEST_POLL_NOW: return poll_now(args[0], args[1]);
    case GUEST_GETCWD: {
        const char *dir = worker.cwd[0] ? worker.cwd : "/";
        size_t len = strlen(dir) + 1;
        if (args[1] < len) return -LINUX_ERANGE;
        if (!mapped(args[0], len, GUEST_WRITE)) return -LINUX_EFAULT;
        memcpy((void *)(uintptr_t)args[0], dir, len);
        return (int64_t)len;
    }
    case GUEST_GETPPID: return windows_parent_pid();
    case GUEST_FORK: return fork_process(task, args);
    case GUEST_WAIT: return windows_children_wait(&worker.image.memory, args, &signal_wait_hooks);
    case GUEST_GETPID: return GetCurrentProcessId();
    case GUEST_GETTID: return active->guest.tid;
    case GUEST_EXECVE: return exec_guest(task, args);
    case GUEST_ARCH_PRCTL: return arch_prctl(args[0], args[1]);
    case GUEST_CLONE_THREAD: return clone_thread(args);
    case GUEST_FUTEX: return futex_guest(args);
    case GUEST_MMAP: return mmap_guest(args);
    case GUEST_MPROTECT:
        exec_invalidate(args[0], args[1]);
        return windows_mprotect(&worker.image.memory, args[0], args[1], args[2]);
    case GUEST_MUNMAP: return unmap_guest(args[0], args[1]);
    case GUEST_MREMAP: {
        uint64_t mask = worker.image.memory.page_size - 1;
        uint64_t a_old = args[1] <= SIZE_MAX - mask ? ((args[1] + mask) & ~mask) : args[1];
        if (a_old && kernel_futex_has_waiter_in_range(&worker.futex, args[0], a_old))
            return -LINUX_EBUSY;
        if (args[1]) exec_invalidate(args[0], args[1]);
        return windows_mremap(&worker.image.memory, &worker.image.allocations, args);
    }
    case GUEST_BRK: return worker.image.brk;
    case GUEST_GETRANDOM: return guest_random(args);
    case GUEST_MADVISE:
        if (args[2] == 4) exec_invalidate(args[0], args[1]);
        return windows_madvise(&worker.image.memory, args[0], args[1], args[2]);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(&worker.image.memory, op, args, windows_sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP: return args[0] > 1 || args[1] ? -38 : guest_nanosleep(args[2], args[3]);
    case GUEST_YIELD: SwitchToThread(); return 0;
    case GUEST_SET_TID_ADDRESS:
        if (args[0] && ((args[0] & 3) || !mapped(args[0], sizeof(uint32_t), GUEST_WRITE))) return -14;
        active->guest.clear_tid = args[0];
        return active->guest.tid;
    default:
        return -38;
    }
}

static const GuestHost windows_host = {
    .files = &worker.files, .rw = stream_io, .writev = stream_vectors, .readv = stream_read_vectors,
    .operation = operation, .events = &windows_fd_events,
};

static void dump_shadow_stats_if_enabled(void) {
#ifdef ELF_RUNTIME_X86_SHADOW
    if (!worker.stats) return;
    X86ShadowStats st = x86_shadow_stats();
    fprintf(stderr,
            "elfrun-x86-shadow stats: blocks=%llu direct_patches=%llu invalidations=%llu watch_faults=%llu shadow_bytes=%llu\n",
            (unsigned long long)st.blocks_translated,
            (unsigned long long)st.direct_patches,
            (unsigned long long)st.invalidations,
            (unsigned long long)st.write_watch_faults,
            (unsigned long long)st.shadow_bytes_used);
#endif
}

static void exit_guest_thread(unsigned status) {
    WindowsThread *thread = active;
    AcquireSRWLockShared(&worker.memory_lock);
    windows_thread_clear_tid(&thread->guest, &worker.futex);
    ReleaseSRWLockShared(&worker.memory_lock);
    if (!windows_thread_remove(&thread->guest)) {
        dump_shadow_stats_if_enabled();
        ExitProcess(status);
    }
    active = NULL;
    if (thread == &main_thread) {
        // The initial guest stack is mapped on this thread until the process ends.
        for (;;) Sleep(INFINITE);
    }
    free(thread);
    _endthreadex(status);
}

// The calls that change process-wide tables in core/ and take fd_lock for it: the fd table, and
// with rt_sigaction (13) the signal dispositions (refactor/02-context.md 2.8 replaces this list).
static int fd_syscall(uint64_t number) {
    switch (number) {
    case 13:
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9:
    case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 32: case 33: case 53: case 59:
    case 41: case 42: case 43: case 44: case 45: case 46: case 47: case 48: case 49: case 50:
    case 51: case 52: case 54: case 55: case 56: case 57: case 58:
    case 72: case 73: case 74: case 75: case 77: case 79: case 80: case 82: case 83: case 84:
    case 87: case 88: case 89: case 137: case 138:
    case 213: case 217: case 232: case 233: case 257: case 258: case 262: case 263: case 264:
    case 266: case 267: case 269: case 270: case 271: case 281: case 282:
    case 283: case 284: case 286: case 287: case 288: case 289: case 290: case 291: case 292: case 293:
    case 316: case 332: case 439: return 1;
    default: return 0;
    }
}

// Whether munmap ends the thread: musl's __unmapself unmaps the thread's own stack, then issues
// exit(0) without touching it.
static int unmap_exits_thread(const GuestSyscall *call, const GuestContext *regs) {
#ifdef ELF_RUNTIME_X86_SHADOW
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x05};
#else
    // The rewritten syscall traps (ud2): a second trap would need that stack, so the verified
    // tail ends here.
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x0b};
#endif
    size_t mask = worker.image.memory.page_size - 1;
    size_t size = (call->args[1] + mask) & ~mask;
    return regs->rsp - call->args[0] < size && mapped(regs->rip, sizeof(tail), GUEST_READ | GUEST_EXEC) &&
           !memcmp((const void *)(uintptr_t)regs->rip, tail, sizeof(tail));
}

// The active thread's system call, the guest's registers at it (after the instruction) in
// `regs`. core/ ends it (kernel_syscall_exit): the result, a restart, signal handlers. Returns 1
// when execve replaced the program, whose registers the engine's state now holds instead.
static int handle_syscall(GuestContext *regs) {
    KernelTask *task = &active->guest.task;
    GuestSyscall call = {
        .number = regs->rax,
        .args = {regs->rdi, regs->rsi, regs->rdx, regs->r10, regs->r8, regs->r9},
        .regs = regs,
    };
    // fork takes the memory and file descriptors as they are: nothing changes them meanwhile. So
    // does a vfork child's exit, which becomes a process of its own (become_vfork_child).
    int vfork_exit = (call.number == 60 || call.number == 231 || call.number == 11) &&
                     kernel_vfork_active(&worker.process);
    int memory_write = call.number == 9 || call.number == 10 || call.number == 11 ||
                       call.number == 25 || call.number == 28 || call.number == 59 ||
                       call.number == 56 || call.number == 57 || call.number == 58 || vfork_exit;
    int futex = call.number == 202;
    if (memory_write) AcquireSRWLockExclusive(&worker.memory_lock);
    else if (!futex) AcquireSRWLockShared(&worker.memory_lock); // futex_guest takes it itself
    int lock = fd_syscall(call.number) || vfork_exit;
    if (lock) AcquireSRWLockExclusive(&worker.fd_lock);
    GuestSyscallResult result = linux_x86_64_syscall(task, &windows_host, &call);
    if (futex) AcquireSRWLockShared(&worker.memory_lock); // for signal frames
    if (call.number == 11 && result.value == 0 && unmap_exits_thread(&call, regs))
        result.exited = GUEST_EXIT_THREAD;
    if (result.exited && vfork_exit) // the child becomes a process only to end with its status
        result = (GuestSyscallResult){.value = become_vfork_child(task, call.number)};
    if (worker.trace) {
        const char *origin = guest_vdso_trap(worker.image.vdso, GUEST_X86_64, regs->rip - 2) ? " [vDSO]" : "";
        fprintf(stderr, "linux syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld%s\n",
                (unsigned long long)call.number, (unsigned long long)call.args[0],
                (unsigned long long)call.args[1], (unsigned long long)call.args[2],
                (unsigned long long)call.args[3], (unsigned long long)call.args[4],
                (unsigned long long)call.args[5], (long long)result.value, origin);
    }
    int replaced = call.number == 59 && result.value == 0;
    if (!result.exited && !replaced) {
        // Delivery changes the dispositions (SA_RESETHAND), which fd_lock guards.
        int deliver = !lock && kernel_signal_deliverable(task);
        if (deliver) AcquireSRWLockExclusive(&worker.fd_lock);
        kernel_syscall_exit(task, call.number, result.value);
        if (deliver) ReleaseSRWLockExclusive(&worker.fd_lock);
    }
    if (lock) ReleaseSRWLockExclusive(&worker.fd_lock);
    if (memory_write) ReleaseSRWLockExclusive(&worker.memory_lock);
    else ReleaseSRWLockShared(&worker.memory_lock);
    if (result.exited == GUEST_EXIT_PROCESS) {
        dump_shadow_stats_if_enabled();
        ExitProcess((UINT)result.value);
    }
    if (result.exited == GUEST_EXIT_THREAD) exit_guest_thread((UINT)result.value);
    return replaced;
}

#ifdef ELF_RUNTIME_X86_SHADOW
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    state->saved_rip = next_rip;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    if (!handle_syscall(&regs)) x86_shadow_load_context(state, &regs);
    return x86_shadow_lookup_or_translate(state->saved_rip);
}
#else
// The legacy XSAVE area of CONTEXT, with an XSAVE header after it for the signal frame: x87 and
// SSE state only.
enum { CONTEXT_XSAVE_BYTES = 576 };

static void save_context(GuestContext *regs, const CONTEXT *context, unsigned char *xsave) {
    *regs = (GuestContext){
        .r8 = context->R8, .r9 = context->R9, .r10 = context->R10, .r11 = context->R11,
        .r12 = context->R12, .r13 = context->R13, .r14 = context->R14, .r15 = context->R15,
        .rdi = context->Rdi, .rsi = context->Rsi, .rbp = context->Rbp, .rbx = context->Rbx,
        .rdx = context->Rdx, .rax = context->Rax, .rcx = context->Rcx, .rsp = context->Rsp,
        .rip = context->Rip, .rflags = context->EFlags,
        .xsave = xsave, .xsave_size = CONTEXT_XSAVE_BYTES, .xsave_features = 3,
    };
    memset(xsave, 0, CONTEXT_XSAVE_BYTES);
    memcpy(xsave, &context->FltSave, sizeof(context->FltSave));
    xsave[512] = 3; // XSTATE_BV: x87 and SSE
}

static void load_context(CONTEXT *context, const GuestContext *regs) {
    context->R8 = regs->r8, context->R9 = regs->r9, context->R10 = regs->r10, context->R11 = regs->r11;
    context->R12 = regs->r12, context->R13 = regs->r13, context->R14 = regs->r14, context->R15 = regs->r15;
    context->Rdi = regs->rdi, context->Rsi = regs->rsi, context->Rbp = regs->rbp, context->Rbx = regs->rbx;
    context->Rdx = regs->rdx, context->Rax = regs->rax, context->Rcx = regs->rcx, context->Rsp = regs->rsp;
    context->Rip = regs->rip;
    context->EFlags = (DWORD)regs->rflags;
    memcpy(&context->FltSave, regs->xsave, sizeof(context->FltSave));
}

static void dispatch(void) {
    CONTEXT *context = &active->saved;
    _Alignas(64) unsigned char xsave[CONTEXT_XSAVE_BYTES];
    GuestContext regs;
    save_context(&regs, context, xsave);
    if (!handle_syscall(&regs)) load_context(context, &regs);
    active->running = 1;
    RtlRestoreContext(&active->saved, NULL);
    ExitProcess(125);
}

static uint64_t *integer_register(CONTEXT *regs, unsigned index) {
    static const size_t offsets[] = {
        offsetof(CONTEXT, Rax), offsetof(CONTEXT, Rcx), offsetof(CONTEXT, Rdx), offsetof(CONTEXT, Rbx),
        offsetof(CONTEXT, Rsp), offsetof(CONTEXT, Rbp), offsetof(CONTEXT, Rsi), offsetof(CONTEXT, Rdi),
        offsetof(CONTEXT, R8), offsetof(CONTEXT, R9), offsetof(CONTEXT, R10), offsetof(CONTEXT, R11),
        offsetof(CONTEXT, R12), offsetof(CONTEXT, R13), offsetof(CONTEXT, R14), offsetof(CONTEXT, R15),
        offsetof(CONTEXT, Rip),
    };
    return (void *)((unsigned char *)regs + offsets[index]);
}

static void store_register(uint64_t *reg, uint64_t value, unsigned width, int high_byte) {
    if (width == 8) *reg = value;
    else if (width == 4) *reg = (uint32_t)value;
    else memcpy((unsigned char *)reg + high_byte, &value, width);
}

static void emulate_fs(CONTEXT *regs, const TrapSite *trap) {
    uint64_t address = active->fs_base + (uint64_t)(int64_t)trap->displacement;
    if (trap->base >= 0) address += *integer_register(regs, trap->base);
    if (trap->index >= 0) address += *integer_register(regs, trap->index) * trap->scale;
    int writing = trap->operands & FS_MEMORY_DESTINATION;
    int high_byte = !!(trap->operands & FS_HIGH_BYTE);
    unsigned required = writing && trap->kind != TRAP_FS_CMP ? GUEST_WRITE : GUEST_READ;
    if (!user_base(address) || !mapped(address, trap->width, required)) {
        if (worker.trace) fprintf(stderr, "linux invalid FS address %#llx at %#llx\n", address, trap->address);
        ExitProcess(139);
    }
    uint64_t *reg = integer_register(regs, trap->reg);
    void *memory = (void *)(uintptr_t)address;
    if (trap->kind == TRAP_FS_MOVUPS) {
        memcpy(memory, &regs->FltSave.XmmRegisters[trap->reg], trap->width);
        return;
    }
    uint64_t value = 0, operand = high_byte ? *reg >> 8 : *reg;
    if (trap->operands & FS_IMMEDIATE) operand = trap->immediate;
    if (trap->kind == TRAP_FS_XCHG) {
        switch (trap->width) {
        case 1: value = __atomic_exchange_n((uint8_t *)memory, operand, __ATOMIC_SEQ_CST); break;
        case 2: value = __atomic_exchange_n((uint16_t *)memory, operand, __ATOMIC_SEQ_CST); break;
        case 4: value = __atomic_exchange_n((uint32_t *)memory, operand, __ATOMIC_SEQ_CST); break;
        case 8: value = __atomic_exchange_n((uint64_t *)memory, operand, __ATOMIC_SEQ_CST); break;
        }
        store_register(reg, value, trap->width, high_byte);
        return;
    }
    if (trap->kind == TRAP_FS_MOVE && writing) {
        memcpy(memory, &operand, trap->width);
        return;
    }
    memcpy(&value, memory, trap->width);
    if (trap->kind == TRAP_FS_MOVE) {
        store_register(reg, value, trap->destination_width, high_byte);
        return;
    }
    if (trap->kind == TRAP_FS_MOVHPS) {
        regs->FltSave.XmmRegisters[trap->reg].High = value;
        return;
    }
    if (trap->kind == TRAP_FS_TEST) {
        unsigned byte = (uint8_t)(operand & value);
        const DWORD test_flags = 0x8c5; // CF, PF, ZF, SF and OF
        DWORD result_flags = (byte ? 0 : 0x40) | (byte & 0x80) |
                             (__builtin_parity(byte) ? 0 : 0x4);
        regs->EFlags = (regs->EFlags & ~test_flags) | result_flags;
        return;
    }
    uint64_t result = writing ? value : operand;
    uint64_t rhs = writing ? operand : value;
    if (trap->kind == TRAP_FS_INC) rhs = 1;
    uint64_t flags = 0;
#define FS_ARITHMETIC(suffix, part)                                                           \
    if (trap->kind == TRAP_FS_ADD || trap->kind == TRAP_FS_INC)                                 \
        __asm__ volatile("add" suffix " %" part "2, %" part "0; pushfq; popq %1"              \
                         : "+r"(result), "=&r"(flags) : "r"(rhs) : "cc", "memory");          \
    else                                                                                       \
        __asm__ volatile("sub" suffix " %" part "2, %" part "0; pushfq; popq %1"              \
                         : "+r"(result), "=&r"(flags) : "r"(rhs) : "cc", "memory");
    switch (trap->width) {
    case 1: FS_ARITHMETIC("b", "b"); break;
    case 2: FS_ARITHMETIC("w", "w"); break;
    case 4: FS_ARITHMETIC("l", "k"); break;
    case 8: FS_ARITHMETIC("q", "q"); break;
    }
#undef FS_ARITHMETIC
    const DWORD arithmetic_flags = trap->kind == TRAP_FS_INC ? 0x8d4 : 0x8d5;
    regs->EFlags = (regs->EFlags & ~arithmetic_flags) | ((DWORD)flags & arithmetic_flags);
    if (trap->kind != TRAP_FS_CMP) {
        if (writing) memcpy(memory, &result, trap->width);
        else store_register(reg, result, trap->width, high_byte);
    }
}

static const TrapSite *find_trap(uintptr_t pc) {
    static const TrapSite vdso_syscall = {.kind = TRAP_SYSCALL, .length = 2};
    if (guest_vdso_trap(worker.image.vdso, GUEST_X86_64, pc)) return &vdso_syscall;
    for (size_t index = 0; index < worker.image.mapped_count; ++index) {
        const MappedElf *elf = &worker.image.mapped[index];
        uintptr_t base = (uintptr_t)elf->base;
        if (pc < base || pc - base >= elf->size) continue;
        uint64_t address = pc - base + elf->low;
        size_t low = 0, high = elf->profile->count;
        while (low < high) {
            size_t middle = low + (high - low) / 2;
            const TrapSite *trap = &elf->profile->sites[middle];
            if (trap->address == address) return trap;
            if (trap->address < address) low = middle + 1;
            else high = middle;
        }
    }
    return NULL;
}

static LONG WINAPI handle_trap(EXCEPTION_POINTERS *exception) {
    WindowsThread *thread = active;
    if (!thread || !thread->running ||
        exception->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *regs = exception->ContextRecord;
    uintptr_t pc = (uintptr_t)exception->ExceptionRecord->ExceptionAddress;
    if (regs->Rip != pc) return EXCEPTION_CONTINUE_SEARCH;
    AcquireSRWLockShared(&worker.memory_lock);
    const TrapSite *trap = find_trap(pc);
    if (!trap) {
        ReleaseSRWLockShared(&worker.memory_lock);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    thread->running = 0;
    if (trap->kind != TRAP_SYSCALL) {
        regs->Rip = pc + trap->length;
        regs->EFlags &= ~0x10000u;
        emulate_fs(regs, trap);
        ReleaseSRWLockShared(&worker.memory_lock);
        thread->running = 1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    ReleaseSRWLockShared(&worker.memory_lock);
    thread->saved = *regs;
    thread->saved.ContextFlags = CONTEXT_FULL;
    thread->saved.Rip = pc + trap->length;
    thread->saved.EFlags &= ~0x10000u; // RF is supplied by the exception machinery.
    thread->saved.Rcx = pc + 2;
    thread->saved.R11 = thread->saved.EFlags;
    regs->Rip = (uintptr_t)dispatch;
    regs->Rsp = thread->dispatch_sp;
    regs->EFlags &= ~0x10500u; // Clear RF, TF and DF before entering Win64 C code.
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

static int64_t win_vfs_pid(void) { return (int64_t)GetCurrentProcessId(); }
static int64_t win_vfs_ppid(void) { return windows_parent_pid(); }

// The process and its first thread, as a guest program starts (start_guest) or a fork child
// (windows_run_fork) does: worker.process is filled in. The thread's registers are its caller's
// to set; the dispatch stack is on the caller's frame, which never returns.
static int open_process(unsigned char *dispatch_end) {
    if (windows_signals_init(&worker.process, &signal_wait_hooks)) return reject("cannot set up signals");
    active = &main_thread;
    windows_threads_start(&active->guest, &worker.process);
    set_dispatch_stack(active, dispatch_end);
    return 0;
}

// Starts the engine: 0, or the worker's failure.
static int start_engine(void) {
#ifdef ELF_RUNTIME_X86_SHADOW
    const X86ShadowHost shadow_host = {
        .memory = &worker.image.memory,
        .allocate_code = shadow_allocate_code,
        .protect_page = shadow_protect_page,
        .lock_memory = shadow_lock_memory,
        .unlock_memory = shadow_unlock_memory,
        .fault = shadow_fault,
        .trace = worker.trace,
    };
    if (x86_shadow_init(&shadow_host))
        return reject("cannot initialize x86-64 shadow engine");
    if (!AddVectoredExceptionHandler(1, shadow_write_watch))
        return reject("cannot register shadow write-watch handler");
#else
    if (!AddVectoredExceptionHandler(1, handle_trap)) return reject("cannot register guest exception handler");
    RtlCaptureContext(&worker.initial);
#endif
    return 0;
}

// Runs the guest on the first thread, from the registers it was given. Returns only if it cannot.
static int enter_guest(void) {
    active->running = 1;
#ifdef ELF_RUNTIME_X86_SHADOW
    uintptr_t shadow_pc = x86_shadow_lookup_or_translate(active->shadow.saved_rip);
    x86_64_shadow_enter_asm(&active->shadow, shadow_pc);
#else
    RtlRestoreContext(&active->saved, NULL);
#endif
    return reject("guest context did not take control");
}

static int start_guest(const ElfImage *image, GuestAddress entry, GuestAddress interpreter_base,
                       size_t argc, char **argv) {
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
#ifdef ELF_RUNTIME_X86_SHADOW
    // The guest's stack is memory of its own, which a fork child can have at the same address:
    // the Windows thread's stack is where the child's own thread stack is.
    unsigned char *guest_stack = windows_guest_alloc(GUEST_STACK_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!guest_stack) return reject("cannot allocate the guest stack");
#else
    // In the Windows thread's reserved stack: exception dispatch uses guest RSP before the
    // handler can switch to an ordinary Win64 frame. A fork child cannot have it there.
    _Alignas(16) unsigned char guest_stack[GUEST_STACK_BYTES];
#endif
    GuestMemory *memory = &worker.image.memory;
    memory->stack = (GuestRegion){{(uintptr_t)guest_stack}, GUEST_STACK_BYTES, GUEST_READ | GUEST_WRITE};
    worker.process = (KernelProcess){.machine = GUEST_X86_64, .pid = (int32_t)GetCurrentProcessId(),
                                     .abi = &guest_abi_x86_64, .memory = &worker.image.memory};
    int error = open_process(dispatch_stack + sizeof(dispatch_stack));
    if (error) return error;
    unsigned char random[16];
    if (BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return reject("cannot generate ELF auxiliary random bytes");
    GuestAddress sp;
    char *environment[] = {"PATH=/usr/bin:/bin", "HOME=/root"};
    size_t envc = interpreter_base.value ? sizeof(environment) / sizeof(environment[0]) : 0;
    if (guest_initial_stack(image, memory->stack, guest_stack, memory->page_size,
                            interpreter_base, worker.image.vdso, 0, random, argv[0], argc, argv, envc, environment, &sp))
        return reject("guest arguments exceed stack capacity");
    if ((error = start_engine())) return error;
#ifdef ELF_RUNTIME_X86_SHADOW
    set_entry_state(&active->shadow, entry, sp);
#else
    set_entry_context(&active->saved, entry, sp);
#endif
    return enter_guest();
}

int windows_run_fork(HANDLE section) {
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    WindowsSnapshotView view;
    if (windows_snapshot_open(section, &view)) return reject("invalid fork snapshot");
    kernel_futex_init(&worker.futex);
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    worker.image.memory.page_size = system.dwPageSize;
    const ForkThread *thread;
    const char *failure = restore_fork(&view, &thread);
    if (failure) return reject(failure);
    kernel_vfs_init(&worker.vfs, GUEST_X86_64,
                    KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV | KERNEL_VFS_MOUNT_SYS |
                    KERNEL_VFS_MOUNT_TMP | KERNEL_VFS_ETC_FALLBACK,
                    &worker.image.memory, &worker.files,
                    windows_get_random, win_vfs_pid, win_vfs_ppid);
    (void)windows_host_mount_init_env(&worker.host_mount);
    int error = open_process(dispatch_stack + sizeof(dispatch_stack));
    if (error) return error;
    KernelTask *task = &active->guest.task;
    task->signal_mask = thread->signal_mask;
    task->altstack = thread->altstack;
    active->guest.clear_tid = thread->clear_tid;
    active->fs_base = thread->fs_base;
    if ((error = start_engine())) return error;
    GuestContext regs = thread->regs;
    regs.xsave = (unsigned char *)thread->xsave;
#ifdef ELF_RUNTIME_X86_SHADOW
    set_entry_state(&active->shadow, (GuestAddress){regs.rip}, (GuestAddress){regs.rsp});
    x86_shadow_load_context(&active->shadow, &regs);
    memcpy(x86_xsave_area(&active->shadow), thread->xsave, X86_XSAVE_BYTES);
    active->shadow.fs_base = thread->fs_base;
#else
    set_entry_context(&active->saved, (GuestAddress){regs.rip}, (GuestAddress){regs.rsp});
    load_context(&active->saved, &regs);
#endif
    windows_snapshot_close(&view);
    return enter_guest();
}

static char *utf8(const wchar_t *text) {
    int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, NULL, 0, NULL, NULL);
    if (!length) return NULL;
    char *result = malloc((size_t)length);
    if (result && !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, result, length, NULL, NULL)) {
        free(result);
        result = NULL;
    }
    return result;
}


int windows_run_elf(HANDLE input, HANDLE interpreter, const wchar_t *interpreter_path,
                    HANDLE replacement, const wchar_t *replacement_path,
                    HANDLE rootfs, size_t argc, wchar_t **arguments) {
    if (!argc) return reject("worker requires a guest program");
#ifdef ELF_RUNTIME_ENGINE_TEST
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif
    wchar_t trace_buf[128];
    DWORD trace_len = GetEnvironmentVariableW(L"ELFRUN_TRACE", trace_buf, 128);
    worker.trace = trace_len == 1 && trace_buf[0] == L'1';
    worker.stats = GetEnvironmentVariableW(L"ELFRUN_STATS", NULL, 0) != 0;
    kernel_futex_init(&worker.futex);
    strcpy(worker.cwd, "/");
    kernel_vfs_init(&worker.vfs, GUEST_X86_64,
                    KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV | KERNEL_VFS_MOUNT_SYS |
                    KERNEL_VFS_MOUNT_TMP | KERNEL_VFS_ETC_FALLBACK,
                    &worker.image.memory, &worker.files,
                    windows_get_random, win_vfs_pid, win_vfs_ppid);
    (void)windows_host_mount_init_env(&worker.host_mount);
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    worker.image.memory.page_size = system.dwPageSize;
    if (worker.image.memory.page_size != 4096) return reject("x86-64 worker requires 4 KiB native pages");
    if (rootfs != INVALID_HANDLE_VALUE) {
        int error = windows_rootfs_init(rootfs);
        if (error) return reject("invalid read-only Linux rootfs pack");
        worker.rootfs = rootfs;
    }
    ElfImage image = {0};
    int error = load_image(input, &worker.image, &image, NULL);
    worker.executable = input;
    if (error) return reject("cannot load ELF from the x86-64 rewrite profiles");
    GuestAddress entry = image.entry, interpreter_base = {0};
    if (image.interpreter) {
        char *path = interpreter != INVALID_HANDLE_VALUE ? utf8(interpreter_path) : NULL;
        int matches = path && !strcmp(image.interpreter, path);
        free(path);
        if (!matches) return reject("ELF PT_INTERP has no matching read-only handle");
        ElfImage loader = {0};
        error = load_image(interpreter, &worker.image, &loader, &interpreter_base);
        CloseHandle(interpreter);
        if (error || loader.interpreter) return reject("cannot load the supplied ELF interpreter");
        entry = loader.entry;
        elf_plan_destroy(&loader);
    } else if (interpreter != INVALID_HANDLE_VALUE) {
        return reject("unexpected interpreter for static ELF");
    }
    if (install_vdso(&worker.image)) return reject("cannot map the Linux vDSO");
    worker.replacement = replacement;
    if (replacement != INVALID_HANDLE_VALUE) {
        worker.replacement_path = utf8(replacement_path);
        if (!worker.replacement_path || strlen(worker.replacement_path) >= EXEC_PATH_MAX)
            return reject("invalid exec guest path");
    }
    char **argv = calloc(argc, sizeof(*argv));
    if (!argv) return reject("cannot allocate guest argument table");
    for (size_t index = 0; index < argc; ++index) {
        argv[index] = utf8(arguments[index]);
        if (!argv[index]) return reject("cannot convert guest argument to UTF-8");
    }
    if (initialize_streams()) return reject("cannot duplicate worker standard streams");
    kernel_vfs_set_process_info(&worker.vfs, argv[0], argc, argv);
    return start_guest(&image, entry, interpreter_base, argc, argv);
}
