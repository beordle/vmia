#include "worker.h"
#include "memory.h"
#include "rootfs.h"
#include "fd_events.h"
#include "../core/file_io.h"
#include "../core/guest.h"
#include "../core/vdso.h"
#include "../core/socket.h"

#include <bcrypt.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

enum { GUEST_STACK_BYTES = 1 << 20, DISPATCH_STACK_BYTES = 1 << 16, EXEC_PATH_MAX = 4096 };

typedef struct {
    unsigned char *base;
    uint64_t low;
    size_t size;
    const RewriteProfile *profile;
    const unsigned char *file;
    ElfImage segments;
    uint64_t file_mapped, bss_mapped;
} MappedElf;

typedef struct {
    GuestMemory memory;
    MappedElf mapped[32];
    size_t mapped_count;
    WindowsAllocation *allocations;
    GuestAddress vdso;
    uint64_t brk;
} WindowsImage;

typedef struct WindowsThread {
    CONTEXT saved;
    uintptr_t dispatch_sp;
    uint64_t fs_base;
    uint64_t signal_mask;
    uint32_t *clear_tid;
    uint32_t *set_tid;
    uint32_t tid;
    HANDLE ready;
    int running;
} WindowsThread;

typedef struct FutexWaiter {
    uint32_t *address;
    CONDITION_VARIABLE event;
    int private_key;
    int woken;
    struct FutexWaiter *next;
} FutexWaiter;

typedef struct {
    volatile LONG flags;
    int inherited;
} NativeStream;

static int stream_flags(GuestFdResource resource) {
    NativeStream *stream = resource.metadata;
    return InterlockedCompareExchange(&stream->flags, 0, 0);
}

static _Thread_local WindowsThread *active;
static WindowsThread main_thread;

static struct {
    WindowsImage image;
    GuestFdTable files;
    int trace;
    HANDLE replacement;
    char *replacement_path;
    CONTEXT initial;
    volatile LONG live_threads;
    volatile LONG next_tid;
    SRWLOCK futex_lock;
    SRWLOCK fd_lock;
    SRWLOCK memory_lock;
    SRWLOCK signal_lock;
    uint64_t sigactions[64][4];
    FutexWaiter *waiters;
} worker;

static int reject(const char *message) {
    fprintf(stderr, "elfrun: %s\n", message);
    return 125;
}

static unsigned char *read_elf(HANDLE input, size_t *size) {
    LARGE_INTEGER length;
    if (GetFileType(input) != FILE_TYPE_DISK || !GetFileSizeEx(input, &length) || length.QuadPart <= 0 ||
        (uint64_t)length.QuadPart > UINT32_MAX || !SetFilePointerEx(input, (LARGE_INTEGER){0}, NULL, FILE_BEGIN))
        return NULL;
    *size = (size_t)length.QuadPart;
    unsigned char *data = malloc(*size);
    if (!data) return NULL;
    size_t position = 0;
    while (position < *size) {
        DWORD requested = *size - position > (1u << 20) ? 1u << 20 : (DWORD)(*size - position);
        DWORD count;
        if (!ReadFile(input, data + position, requested, &count, NULL) || !count) {
            free(data);
            return NULL;
        }
        position += count;
    }
    return data;
}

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

static DWORD protection(unsigned permissions) {
    if (permissions & GUEST_EXEC) return PAGE_EXECUTE_READ;
    if (permissions & GUEST_WRITE) return PAGE_READWRITE;
    if (permissions & GUEST_READ) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

static int map_elf(const unsigned char *data, ElfImage *image, const RewriteProfile *profile,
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
    unsigned char *base = VirtualAlloc(NULL, (size_t)(high - low), MEM_RESERVE, PAGE_NOACCESS);
    if (!base) return -12;
    size_t patched = 0;
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        unsigned char *start = base + (pages[i].start.value - low);
        if (VirtualAlloc(start, (size_t)pages[i].size, MEM_COMMIT, PAGE_READWRITE) != start)
            goto failure;
        unsigned char *contents = start + (region.start.value & mask);
        size_t size = (size_t)image->file_segments[i].size;
        memcpy(contents, data + image->file_segments[i].offset, size);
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
        DWORD previous;
        if (!VirtualProtect(start, (size_t)pages[i].size, protection(region.permissions), &previous))
            goto failure;
        if ((region.permissions & GUEST_EXEC) && !FlushInstructionCache(GetCurrentProcess(), start,
                                                                        (size_t)pages[i].size))
            goto failure;
        pages[i].start.value = (uintptr_t)start;
    }
    if (patched != profile->count) goto failure;
    candidate->mapped[candidate->mapped_count++] = (MappedElf){.base = base, .low = low,
        .size = (size_t)(high - low), .profile = profile};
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
    void *address = VirtualAlloc(NULL, page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!address) return -12;
    DWORD previous;
    if (guest_vdso_build(address, page, GUEST_X86_64, 0) ||
        !VirtualProtect(address, page, PAGE_EXECUTE_READ, &previous) ||
        !FlushInstructionCache(GetCurrentProcess(), address, page)) {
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
    const RewriteProfile *profile = find_profile(data, size);
    int result = -8;
    if (profile && (!bias || profile->interpreter) && !elf_plan(data, size, GUEST_X86_64, elf))
        result = map_elf(data, elf, profile, output, bias);
    free(data);
    return result;
}

static void close_native_stream(GuestFdResource resource) {
    CloseHandle((HANDLE)resource.handle);
    free(resource.metadata);
}

static int stream_resource(HANDLE handle, unsigned flags, int inherited, GuestFdResource *resource) {
    NativeStream *stream = malloc(sizeof(*stream));
    if (!stream) { CloseHandle(handle); return -12; }
    *stream = (NativeStream){(LONG)flags, inherited};
    *resource = (GuestFdResource){.handle = (uintptr_t)handle, .metadata = stream,
                                 .kind = GUEST_FILE_STREAM, .close = close_native_stream};
    return 0;
}

static int initialize_streams(void) {
    const DWORD names[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    guest_fd_table_init(&worker.files);
    windows_events_init(&worker.files, &worker.fd_lock, &worker.memory_lock);
    for (int fd = 0; fd < 3; ++fd) {
        HANDLE handle = GetStdHandle(names[fd]);
        if (!handle || handle == INVALID_HANDLE_VALUE) continue;
        HANDLE copy;
        HANDLE process = GetCurrentProcess();
        if (!DuplicateHandle(process, handle, process, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return -1;
        GuestFdResource resource;
        if (stream_resource(copy, fd != 0, 1, &resource)) return -1;
        if (guest_fd_install(&worker.files, fd, resource, 0) < 0) return -1;
    }
    return 0;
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

static int64_t native_stream_io(GuestFdResource resource, void *buffer, size_t size, int writing) {
    int flags = stream_flags(resource);
    if (writing != (flags & 1)) return -9;
    HANDLE handle = (HANDLE)resource.handle;
    int nonblocking = flags & GUEST_EVENT_NONBLOCK;
    if (nonblocking && !writing && GetFileType(handle) == FILE_TYPE_PIPE) {
        DWORD available;
        if (PeekNamedPipe(handle, NULL, 0, NULL, &available, NULL)) {
            if (!available) return -11;
            if (size > available) size = available;
        }
    }
    DWORD count;
    BOOL ok = writing ? WriteFile(handle, buffer, (DWORD)size, &count, NULL)
                      : ReadFile(handle, buffer, (DWORD)size, &count, NULL);
    if (ok) return count;
    DWORD error = GetLastError();
    if (error == ERROR_NO_DATA && nonblocking) return -11;
    if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA) return writing ? -32 : 0;
    if (error == ERROR_HANDLE_EOF && !writing) return 0;
    if (error == ERROR_INVALID_HANDLE || error == ERROR_ACCESS_DENIED) return -9;
    if (error == ERROR_OPERATION_ABORTED) return -4;
    return -5;
}

static int64_t staged_stream_io(const void *context, GuestFdResource resource, void *buffer, size_t size, int writing) {
    (void)context;
    unlock_for_io();
    int64_t count = native_stream_io(resource, buffer, size, writing);
    lock_after_io();
    return count;
}

static int64_t stream_io(GuestFdResource resource, GuestAddress address, size_t size, int writing) {
    if (guest_socket_resource(resource)) return guest_socket_rw(&sockets, resource, address, size, writing);
    if (windows_rootfs_is_file(resource))
        return writing ? -9 : windows_rootfs_read(resource, (void *)(uintptr_t)address.value, size);
    if (windows_events_is_virtual(resource))
        return windows_events_io(resource, address, size, writing, &worker.image.memory);
    int64_t count = guest_stream_rw(&worker.image.memory, resource, address, size, writing, staged_stream_io, NULL);
    if (writing && count > 0) windows_events_notify();
    return count;
}

static int64_t stream_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    if (guest_socket_resource(resource)) return guest_socket_writev(&sockets, resource, vectors, count);
    if (windows_rootfs_is_file(resource)) return -9;
    if (windows_events_is_virtual(resource)) return -22;
    int64_t result = guest_stream_writev(&worker.image.memory, resource, vectors, count, staged_stream_io, NULL);
    if (result > 0) windows_events_notify();
    return result;
}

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

static int exec_guest(const uint64_t args[6]) {
    if (active != &main_thread || InterlockedCompareExchange(&worker.live_threads, 0, 0) != 1)
        return -16;
    const GuestMemory *memory = &worker.image.memory;
    char path[EXEC_PATH_MAX];
    int result = guest_copy_string(memory, args[0], path, sizeof(path));
    if (result) return result;
    if (!worker.replacement_path || strcmp(path, worker.replacement_path)) return -2;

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
    result = load_image(worker.replacement, &candidate, &elf, NULL);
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
        release_image(&worker.image);
        worker.image = candidate;
        guest_fd_close_on_exec(&worker.files);
        for (size_t signum = 0; signum < 64; ++signum)
            if (worker.sigactions[signum][0] != 1)
                memset(worker.sigactions[signum], 0, sizeof(worker.sigactions[signum]));
        active->fs_base = 0;
        active->clear_tid = NULL;
        set_entry_context(&active->saved, elf.entry, sp);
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

static int arch_prctl(uint64_t code, uint64_t argument) {
    switch (code) {
    case 0x1002: // ARCH_SET_FS
        if (!user_base(argument)) return -1;
        active->fs_base = argument;
        return 0;
    case 0x1003: // ARCH_GET_FS
        if (!mapped(argument, sizeof(active->fs_base), GUEST_WRITE)) return -14;
        memcpy((void *)(uintptr_t)argument, &active->fs_base, sizeof(active->fs_base));
        return 0;
    default:
        return -22;
    }
}

static int signal_mask(const uint64_t args[6]) {
    uint64_t previous = active->signal_mask, set;
    if (args[3] != sizeof(set)) return -22;
    if (args[1]) {
        if ((uint32_t)args[0] > 2) return -22;
        if (!mapped(args[1], sizeof(set), GUEST_READ)) return -14;
        memcpy(&set, (void *)(uintptr_t)args[1], sizeof(set));
        set &= ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18)); // SIGKILL and SIGSTOP
        switch ((uint32_t)args[0]) {
        case 0: set = previous | set; break;
        case 1: set = previous & ~set; break;
        }
    }
    if (args[2] && !mapped(args[2], sizeof(previous), GUEST_WRITE)) return -14;
    if (args[1]) active->signal_mask = set;
    if (args[2]) memcpy((void *)(uintptr_t)args[2], &previous, sizeof(previous));
    return 0;
}

static int futex_change(uint32_t *address, uint32_t *target, int wake, int move,
                        int private_key, int compare, uint32_t expected) {
    int woken = 0, moved = 0;
    AcquireSRWLockExclusive(&worker.futex_lock);
    if (compare && __atomic_load_n(address, __ATOMIC_ACQUIRE) != expected) {
        ReleaseSRWLockExclusive(&worker.futex_lock);
        return -11;
    }
    for (FutexWaiter *waiter = worker.waiters; waiter && (woken < wake || moved < move); waiter = waiter->next) {
        if (waiter->address != address || waiter->private_key != private_key || waiter->woken) continue;
        if (woken < wake) {
            waiter->woken = 1;
            WakeConditionVariable(&waiter->event);
            ++woken;
        } else {
            waiter->address = target;
            ++moved;
        }
    }
    ReleaseSRWLockExclusive(&worker.futex_lock);
    return woken + moved;
}

static int futex_wake(uint32_t *address, int limit, int private_key) {
    return futex_change(address, NULL, limit, 0, private_key, 0, 0);
}

static int futex_wait(uint32_t *address, uint32_t expected, int private_key) {
    AcquireSRWLockExclusive(&worker.futex_lock);
    if (__atomic_load_n(address, __ATOMIC_ACQUIRE) != expected) {
        ReleaseSRWLockExclusive(&worker.futex_lock);
        ReleaseSRWLockShared(&worker.memory_lock);
        return -11;
    }
    FutexWaiter waiter = {.address = address, .private_key = private_key, .next = worker.waiters};
    InitializeConditionVariable(&waiter.event);
    worker.waiters = &waiter;
    ReleaseSRWLockShared(&worker.memory_lock);
    int error = 0;
    while (!waiter.woken) {
        if (!SleepConditionVariableSRW(&waiter.event, &worker.futex_lock, INFINITE, 0)) {
            error = -5;
            break;
        }
    }
    FutexWaiter **link = &worker.waiters;
    while (*link != &waiter) link = &(*link)->next;
    *link = waiter.next;
    ReleaseSRWLockExclusive(&worker.futex_lock);
    return error;
}

static int futex_guest(const uint64_t args[6]) {
    if (args[0] & 3) return -22;
    AcquireSRWLockShared(&worker.memory_lock);
    if (!mapped(args[0], sizeof(uint32_t), GUEST_READ)) {
        ReleaseSRWLockShared(&worker.memory_lock);
        return -14;
    }
    uint32_t *address = (void *)(uintptr_t)args[0];
    int private_key = !!(args[1] & 128);
    uint64_t command = args[1] & ~UINT64_C(128);
    if (command == 0 && !args[3]) return futex_wait(address, (uint32_t)args[2], private_key);
    int result = -38;
    if (command == 1) result = args[2] > INT32_MAX ? -22 : futex_wake(address, (int)args[2], private_key);
    if (command == 3 || command == 4) {
        uint32_t wake = (uint32_t)args[2], move = (uint32_t)args[3];
        if (wake > INT32_MAX || move > INT32_MAX || args[4] == args[0] || (args[4] & 3)) result = -22;
        else if (!mapped(args[4], sizeof(uint32_t), GUEST_READ)) result = -14;
        else result = futex_change(address, (void *)(uintptr_t)args[4], wake, move, private_key,
                                   command == 4, (uint32_t)args[5]);
    }
    ReleaseSRWLockShared(&worker.memory_lock);
    return result;
}

static int unmap_guest(uint64_t start, uint64_t size) {
    uint64_t mask = worker.image.memory.page_size - 1;
    if (size > UINT64_MAX - mask) return -22;
    size = (size + mask) & ~mask;
    AcquireSRWLockShared(&worker.futex_lock);
    for (FutexWaiter *waiter = worker.waiters; waiter; waiter = waiter->next) {
        uintptr_t address = (uintptr_t)waiter->address;
        if (address >= start && address - start < size) {
            ReleaseSRWLockShared(&worker.futex_lock);
            return -16;
        }
    }
    ReleaseSRWLockShared(&worker.futex_lock);
    return windows_munmap(&worker.image.memory, &worker.image.allocations, start, size);
}

static void set_dispatch_stack(WindowsThread *thread, unsigned char *end) {
    thread->dispatch_sp = ((uintptr_t)end & ~(uintptr_t)15) - 40;
    *(uintptr_t *)thread->dispatch_sp = 0;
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
            __atomic_store_n(thread->set_tid, thread->tid, __ATOMIC_RELEASE);
        ReleaseSRWLockShared(&worker.memory_lock);
    }
    thread->running = 1;
    RtlRestoreContext(&thread->saved, NULL);
    ExitProcess(125);
}

static int64_t clone_thread(const uint64_t args[6]) {
    enum {
        THREAD_FLAGS = 0x50f00, SETTLS = 0x80000, PARENT_SETTID = 0x100000,
        CHILD_CLEARTID = 0x200000, DETACHED = 0x400000, CHILD_SETTID = 0x1000000,
    };
    uint64_t flags = args[0];
    if ((flags & THREAD_FLAGS) != THREAD_FLAGS ||
        (flags & ~(THREAD_FLAGS | SETTLS | PARENT_SETTID | CHILD_CLEARTID | DETACHED | CHILD_SETTID)))
        return -38;
    if (args[1] < 4096 || !mapped(args[1] - 4096, 4096, GUEST_WRITE)) return -14;
    if ((flags & SETTLS) && !user_base(args[4])) return -1;
    if ((flags & PARENT_SETTID) && ((args[2] & 3) || !mapped(args[2], sizeof(uint32_t), GUEST_WRITE))) return -14;
    if ((flags & (CHILD_CLEARTID | CHILD_SETTID)) &&
        ((args[3] & 3) || !mapped(args[3], sizeof(uint32_t), GUEST_WRITE))) return -14;

    WindowsThread *child = calloc(1, sizeof(*child));
    if (!child) return -12;
    child->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!child->ready) {
        free(child);
        return -11;
    }
    HANDLE ready = child->ready;
    uint32_t tid = (uint32_t)InterlockedIncrement(&worker.next_tid);
    child->tid = tid;
    child->fs_base = flags & SETTLS ? args[4] : active->fs_base;
    child->signal_mask = active->signal_mask;
    if (flags & CHILD_SETTID) child->set_tid = (void *)(uintptr_t)args[3];
    if (flags & CHILD_CLEARTID) child->clear_tid = (void *)(uintptr_t)args[3];
    child->saved = active->saved;
    child->saved.Rsp = args[1];
    child->saved.Rax = 0;
    InterlockedIncrement(&worker.live_threads);
    uintptr_t native = _beginthreadex(NULL, 0, enter_child, child, 0, NULL);
    if (!native) {
        InterlockedDecrement(&worker.live_threads);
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
    if (flags != FILE_PRIVATE && flags != FILE_FIXED && flags != BSS_FIXED)
        return windows_mmap(&image->memory, &image->allocations, args);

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
    return flags == BSS_FIXED ? windows_mmap(&image->memory, &image->allocations, args) : -13;
}

typedef struct {
    uint64_t device, inode, links;
    uint32_t mode, uid, gid, padding;
    uint64_t rdevice;
    int64_t size, block_size, blocks, times[6], reserved[3];
} LinuxStat64;
_Static_assert(sizeof(LinuxStat64) == 144, "Linux x86-64 stat layout");

static int path_argument(uint64_t dir, uint64_t address, char *path) {
    int error = guest_copy_string(&worker.image.memory, address, path, EXEC_PATH_MAX);
    if (error) return error;
    if (!*path) return -2;
    if (*path != '/' && (int)(uint32_t)dir != -100) return -9;
    return 0;
}

static int64_t file_status(GuestOperation op, const uint64_t args[6]) {
    LinuxStat64 status = {.links = 1, .uid = 1000, .gid = 1000, .block_size = 4096};
    WindowsRootFile file = {0};
    uint64_t output = op == GUEST_FSTAT ? args[1] : args[2];
    if (!mapped(output, sizeof(status), GUEST_WRITE)) return -14;
    if (op == GUEST_FSTAT) {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -9;
        if (windows_rootfs_is_file(*fd)) file = windows_rootfs_file(*fd);
        else if (windows_events_is_virtual(*fd)) status.mode = 0600u;
        else if (guest_socket_resource(*fd)) status.mode = 0140777u;
        else {
            HANDLE handle = (HANDLE)fd->handle;
            DWORD type = GetFileType(handle);
            status.mode = (type == FILE_TYPE_PIPE ? 0010000u : type == FILE_TYPE_CHAR ? 0020000u : 0100000u) | 0600u;
            LARGE_INTEGER bytes;
            if (type == FILE_TYPE_DISK && GetFileSizeEx(handle, &bytes)) status.size = bytes.QuadPart;
        }
    } else {
        char path[EXEC_PATH_MAX];
        int error = path_argument(args[0], args[1], path);
        if (!error) error = windows_rootfs_lookup(path, &file);
        if (error) return error;
    }
    if (file.directory) {
        status.inode = file.file_offset;
        status.mode = 0040555;
        status.links = 2;
    } else if (file.bytes) {
        status.inode = file.file_offset;
        status.mode = 0100444;
        status.size = file.size;
    }
    status.blocks = status.size / 512 + (status.size % 512 != 0);
    memcpy((void *)(uintptr_t)output, &status, sizeof(status));
    return 0;
}

static uint64_t filetime_ticks(FILETIME time) {
    return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
}

static int sample_clock(uint32_t clock, int resolution, int64_t value[2]) {
    if (clock > 7) return -22;
    if (resolution) {
        value[0] = 0;
        value[1] = clock == 5 || clock == 6 ? 1000000 : 100;
    } else if (clock == 0 || clock == 5) {
        FILETIME now;
        GetSystemTimePreciseAsFileTime(&now);
        uint64_t ticks = filetime_ticks(now) - UINT64_C(116444736000000000);
        value[0] = ticks / 10000000;
        value[1] = (ticks % 10000000) * 100;
    } else if (clock == 2 || clock == 3) {
        FILETIME start, end, kernel, user;
        BOOL ok = clock == 2 ? GetProcessTimes(GetCurrentProcess(), &start, &end, &kernel, &user)
                             : GetThreadTimes(GetCurrentThread(), &start, &end, &kernel, &user);
        if (!ok) return -5;
        uint64_t ticks = filetime_ticks(kernel) + filetime_ticks(user);
        value[0] = ticks / 10000000;
        value[1] = (ticks % 10000000) * 100;
    } else {
        LARGE_INTEGER counter, frequency;
        if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&frequency)) return -5;
        value[0] = counter.QuadPart / frequency.QuadPart;
        value[1] = (int64_t)((double)(counter.QuadPart % frequency.QuadPart) * 1e9 / frequency.QuadPart);
    }
    if (clock == 5 || clock == 6) value[1] -= value[1] % 1000000;
    return 0;
}

static int64_t guest_sigaction(const uint64_t args[6]) {
    unsigned signum = (uint32_t)args[0];
    uint64_t next[4];
    if (!signum || signum > 64 || args[3] != sizeof(uint64_t)) return -22;
    if (args[1]) {
        if (signum == 9 || signum == 19) return -22;
        if (!mapped(args[1], sizeof(next), GUEST_READ)) return -14;
        memcpy(next, (const void *)(uintptr_t)args[1], sizeof(next));
    }
    if (args[2] && !mapped(args[2], sizeof(next), GUEST_WRITE)) return -14;
    AcquireSRWLockExclusive(&worker.signal_lock);
    uint64_t *current = worker.sigactions[signum - 1];
    if (args[2]) memcpy((void *)(uintptr_t)args[2], current, sizeof(next));
    if (args[1]) memcpy(current, next, sizeof(next));
    ReleaseSRWLockExclusive(&worker.signal_lock);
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

static int64_t stream_set_flags(GuestFdResource fd, uint64_t flags) {
    NativeStream *stream = fd.metadata;
    LONG before = stream_flags(fd);
    LONG after = (before & 1) | (flags & GUEST_EVENT_NONBLOCK);
    HANDLE handle = (HANDLE)fd.handle;
    if (before != after && (after & 1) && GetFileType(handle) == FILE_TYPE_PIPE) {
        DWORD mode = after & GUEST_EVENT_NONBLOCK ? PIPE_NOWAIT : PIPE_WAIT;
        // Standard output may be an imported handle without permission to
        // change its host wait mode. Keep the inherited transport usable.
        if (!SetNamedPipeHandleState(handle, &mode, NULL, NULL) && !stream->inherited) return -22;
    }
    InterlockedExchange(&stream->flags, after);
    return 0;
}

static int64_t guest_pipe(const uint64_t args[6]) {
    if (args[1] & ~(uint64_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -22;
    int fds[2];
    if (!mapped(args[0], sizeof(fds), GUEST_WRITE)) return -14;
    HANDLE read, write;
    if (!CreatePipe(&read, &write, NULL, 0)) return -24;
    GuestFdResource reader, writer;
    int error = stream_resource(read, 0, 0, &reader);
    if (error) { CloseHandle(write); return error; }
    error = stream_resource(write, 1, 0, &writer);
    if (!error && (args[1] & GUEST_EVENT_NONBLOCK)) {
        error = (int)stream_set_flags(writer, args[1]);
        if (error) writer.close(writer);
        else stream_set_flags(reader, args[1]);
    }
    if (error) { reader.close(reader); return error; }
    unsigned entry_flags = args[1] & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    fds[0] = guest_fd_add(&worker.files, reader, entry_flags);
    if (fds[0] < 0) { writer.close(writer); return fds[0]; }
    fds[1] = guest_fd_add(&worker.files, writer, entry_flags);
    if (fds[1] < 0) { guest_fd_close(&worker.files, fds[0]); return fds[1]; }
    memcpy((void *)(uintptr_t)args[0], fds, sizeof(fds));
    return 0;
}

static int64_t poll_now(uint64_t address, uint64_t count) {
    if (!count) return 0;
    if (count > GUEST_FD_LIMIT) return -22;
    size_t size = (size_t)count * sizeof(GuestPollFd);
    if (!mapped(address, size, GUEST_READ | GUEST_WRITE)) return -14;
    GuestPollFd entries[GUEST_FD_LIMIT];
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
        else if (windows_events_is_virtual(*fd)) return -38;
        else {
            HANDLE native = (HANDLE)fd->handle;
            DWORD type = GetFileType(native);
            if (type == FILE_TYPE_PIPE) {
                DWORD available;
                if (PeekNamedPipe(native, NULL, 0, NULL, &available, NULL))
                    entry->revents = available ? entry->events & 1 : 0;
                else {
                    DWORD error = GetLastError();
                    entry->revents = error == ERROR_ACCESS_DENIED ? entry->events & 4 :
                                     error == ERROR_BROKEN_PIPE ? 16 : 8;
                }
            } else entry->revents = entry->events & 5;
        }
        ready += entry->revents != 0;
    }
    memcpy((void *)(uintptr_t)address, entries, size);
    return ready;
}

static int64_t guest_nanosleep(uint64_t address) {
    int64_t time[2];
    if (!mapped(address, sizeof(time), GUEST_READ)) return -14;
    memcpy(time, (const void *)(uintptr_t)address, sizeof(time));
    if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000000) return -22;
    int64_t fraction = (time[1] + 99) / 100;
    if (time[0] > (INT64_MAX - fraction) / 10000000) return -22;
    LARGE_INTEGER due = {.QuadPart = -(time[0] * 10000000 + fraction)};
    if (!due.QuadPart) return 0;
    HANDLE timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (!timer) return -12;
    DWORD result = WAIT_FAILED;
    if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
        ReleaseSRWLockShared(&worker.memory_lock);
        result = WaitForSingleObject(timer, INFINITE);
        AcquireSRWLockShared(&worker.memory_lock);
    }
    CloseHandle(timer);
    return result == WAIT_OBJECT_0 ? 0 : -5;
}

static int64_t operation(GuestOperation op, const uint64_t args[6]) {
    if (op >= GUEST_SOCKET && op <= GUEST_GETSOCKOPT) return guest_socket_operation(&sockets, op, args);
    switch (op) {
    case GUEST_OPENAT: case GUEST_ACCESSAT: {
        char path[EXEC_PATH_MAX];
        int error = path_argument(args[0], args[1], path);
        if (error) return error;
        if (op == GUEST_OPENAT) return windows_rootfs_open(&worker.files, path, args[2]);
        WindowsRootFile file;
        error = windows_rootfs_lookup(path, &file);
        return error ? error : (args[2] & 3) ? -13 : 0;
    }
    case GUEST_FSTAT: case GUEST_STATAT: return file_status(op, args);
    case GUEST_GETDENTS: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -9;
        if (!windows_rootfs_is_file(*fd) || !windows_rootfs_file(*fd).directory) return -20;
        size_t capacity = args[2] > INT32_MAX ? INT32_MAX : (size_t)args[2];
        size_t available = guest_memory_prefix(&worker.image.memory, (GuestAddress){args[1]},
                                               capacity, GUEST_WRITE);
        if (capacity && !available) return -14;
        int64_t result = windows_rootfs_getdents(*fd, (void *)(uintptr_t)args[1], available);
        return result == -22 && available < capacity ? -14 : result;
    }
    case GUEST_LSEEK: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -9;
        return windows_rootfs_is_file(*fd) ? windows_rootfs_seek(*fd, args[1], args[2]) : -29;
    }
    case GUEST_FCNTL: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (guest_socket_resource(*fd)) return guest_socket_fcntl(*fd, args[1], args[2]);
        if (windows_events_is_virtual(*fd)) return windows_events_fcntl(*fd, args[1], args[2]);
        if (windows_rootfs_is_file(*fd))
            return args[1] == 3 ? (windows_rootfs_file(*fd).directory ? 00040000 : 0) : -22;
        if (args[1] == 3) return stream_flags(*fd);
        if (args[1] == 4) return stream_set_flags(*fd, args[2]);
        return -22;
    }
    case GUEST_IOCTL: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -9;
        if (args[1] != 0x5421 || windows_rootfs_is_file(*fd) || windows_events_is_virtual(*fd)) return -25;
        int setting;
        if (!mapped(args[2], sizeof(setting), GUEST_READ)) return -14;
        memcpy(&setting, (const void *)(uintptr_t)args[2], sizeof(setting));
        if (guest_socket_resource(*fd)) return guest_socket_fcntl(*fd, 4, setting ? GUEST_EVENT_NONBLOCK : 0);
        return stream_set_flags(*fd, setting ? GUEST_EVENT_NONBLOCK : 0);
    }
    case GUEST_PIPE: return guest_pipe(args);
    case GUEST_POLL_NOW: return poll_now(args[0], args[1]);
    case GUEST_GETCWD: {
        static const char root[] = "/";
        if (args[1] < sizeof(root)) return -34;
        if (!mapped(args[0], sizeof(root), GUEST_WRITE)) return -14;
        memcpy((void *)(uintptr_t)args[0], root, sizeof(root));
        return sizeof(root);
    }
    case GUEST_GETPID: return GetCurrentProcessId();
    case GUEST_GETTID: return active->tid;
    case GUEST_EXECVE: return exec_guest(args);
    case GUEST_ARCH_PRCTL: return arch_prctl(args[0], args[1]);
    case GUEST_CLONE_THREAD: return clone_thread(args);
    case GUEST_FUTEX: return futex_guest(args);
    case GUEST_MMAP: return mmap_guest(args);
    case GUEST_MPROTECT: return windows_mprotect(&worker.image.memory, args[0], args[1], args[2]);
    case GUEST_MUNMAP: return unmap_guest(args[0], args[1]);
    case GUEST_BRK: return worker.image.brk;
    case GUEST_GETRANDOM: return guest_random(args);
    case GUEST_MADVISE: return windows_madvise(&worker.image.memory, args[0], args[1], args[2]);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(&worker.image.memory, op, args, sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(args[0]);
    case GUEST_CLOCK_NANOSLEEP: return args[0] > 1 || args[1] ? -38 : guest_nanosleep(args[2]);
    case GUEST_SIGACTION: return guest_sigaction(args);
    case GUEST_SIGMASK: return signal_mask(args);
    case GUEST_YIELD: SwitchToThread(); return 0;
    case GUEST_SET_TID_ADDRESS:
        if (args[0] && ((args[0] & 3) || !mapped(args[0], sizeof(uint32_t), GUEST_WRITE))) return -14;
        active->clear_tid = (void *)(uintptr_t)args[0];
        return active->tid;
    default:
        return -38;
    }
}

static const GuestHost windows_host = {
    .files = &worker.files, .rw = stream_io, .writev = stream_vectors, .operation = operation,
    .events = &windows_fd_events,
};

static void exit_guest_thread(unsigned status) {
    WindowsThread *thread = active;
    AcquireSRWLockShared(&worker.memory_lock);
    if (thread->clear_tid && mapped((uintptr_t)thread->clear_tid, sizeof(*thread->clear_tid), GUEST_WRITE)) {
        __atomic_store_n(thread->clear_tid, 0, __ATOMIC_RELEASE);
        futex_wake(thread->clear_tid, 1, 0);
    }
    ReleaseSRWLockShared(&worker.memory_lock);
    if (!InterlockedDecrement(&worker.live_threads)) ExitProcess(status);
    active = NULL;
    if (thread == &main_thread) {
        // The initial guest stack is mapped on this thread until the process ends.
        for (;;) Sleep(INFINITE);
    }
    free(thread);
    _endthreadex(status);
}

static int fd_syscall(uint64_t number) {
    switch (number) {
    case 0: case 1: case 2: case 3: case 5: case 7: case 8: case 9: case 16: case 20: case 22: case 32: case 59:
    case 41: case 42: case 43: case 44: case 45: case 48: case 49: case 50: case 51: case 52: case 54: case 55:
    case 72: case 213: case 217: case 232: case 233: case 257: case 262: case 281: case 284: case 288:
    case 290: case 291:
    case 292: case 293: return 1;
    default: return 0;
    }
}

static int unmap_exits_thread(const GuestSyscall *call, const CONTEXT *regs) {
    // musl's __unmapself issues exit(0) without touching the unmapped stack.
    // A second VEH trap would require that stack, so finish the verified tail here.
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x0b};
    size_t mask = worker.image.memory.page_size - 1;
    size_t size = (call->args[1] + mask) & ~mask;
    return regs->Rsp - call->args[0] < size && mapped(regs->Rip, sizeof(tail), GUEST_READ | GUEST_EXEC) &&
           !memcmp((const void *)(uintptr_t)regs->Rip, tail, sizeof(tail));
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

static void dispatch(void) {
    CONTEXT *regs = &active->saved;
    GuestSyscall call = {
        .number = regs->Rax,
        .args = {regs->Rdi, regs->Rsi, regs->Rdx, regs->R10, regs->R8, regs->R9},
    };
    int memory_write = call.number == 9 || call.number == 10 || call.number == 11 ||
                       call.number == 28 || call.number == 59;
    int futex = call.number == 202;
    if (memory_write) AcquireSRWLockExclusive(&worker.memory_lock);
    else if (!futex) AcquireSRWLockShared(&worker.memory_lock);
    int lock = fd_syscall(call.number);
    if (lock) AcquireSRWLockExclusive(&worker.fd_lock);
    GuestSyscallResult result = linux_x86_64_syscall(&worker.image.memory, &windows_host, &call);
    if (call.number == 11 && result.value == 0 && unmap_exits_thread(&call, regs))
        result.exited = GUEST_EXIT_THREAD;
    if (worker.trace) {
        const char *origin = guest_vdso_trap(worker.image.vdso, GUEST_X86_64, regs->Rip - 2) ? " [vDSO]" : "";
        fprintf(stderr, "linux syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld%s\n",
                (unsigned long long)call.number, (unsigned long long)call.args[0],
                (unsigned long long)call.args[1], (unsigned long long)call.args[2],
                (unsigned long long)call.args[3], (unsigned long long)call.args[4],
                (unsigned long long)call.args[5], (long long)result.value, origin);
    }
    if (lock) ReleaseSRWLockExclusive(&worker.fd_lock);
    if (memory_write) ReleaseSRWLockExclusive(&worker.memory_lock);
    else if (!futex) ReleaseSRWLockShared(&worker.memory_lock);
    if (result.exited == GUEST_EXIT_PROCESS) ExitProcess((UINT)result.value);
    if (result.exited == GUEST_EXIT_THREAD) exit_guest_thread((UINT)result.value);
    regs->Rax = (uint64_t)result.value;
    active->running = 1;
    RtlRestoreContext(regs, NULL);
    ExitProcess(125);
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

static int start_guest(const ElfImage *image, GuestAddress entry, GuestAddress interpreter_base,
                       size_t argc, char **argv) {
    _Alignas(16) unsigned char guest_stack[GUEST_STACK_BYTES];
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    // Both stacks are in the Windows thread's reserved stack. Exception dispatch
    // uses guest RSP before the handler can switch to an ordinary Win64 frame.
    GuestMemory *memory = &worker.image.memory;
    memory->stack = (GuestRegion){{(uintptr_t)guest_stack}, sizeof(guest_stack), GUEST_READ | GUEST_WRITE};
    active = &main_thread;
    active->tid = GetCurrentProcessId();
    worker.next_tid = (LONG)active->tid;
    worker.live_threads = 1;
    set_dispatch_stack(active, dispatch_stack + sizeof(dispatch_stack));
    unsigned char random[16];
    if (BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return reject("cannot generate ELF auxiliary random bytes");
    GuestAddress sp;
    char *environment[] = {"PATH=/usr/bin:/bin", "HOME=/root"};
    size_t envc = interpreter_base.value ? sizeof(environment) / sizeof(environment[0]) : 0;
    if (guest_initial_stack(image, memory->stack, guest_stack, memory->page_size,
                            interpreter_base, worker.image.vdso, 0, random, argv[0], argc, argv, envc, environment, &sp))
        return reject("guest arguments exceed stack capacity");
    if (!AddVectoredExceptionHandler(1, handle_trap)) return reject("cannot register guest exception handler");
    RtlCaptureContext(&worker.initial);
    set_entry_context(&active->saved, entry, sp);
    active->running = 1;
    RtlRestoreContext(&active->saved, NULL);
    return reject("guest context did not take control");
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
    worker.trace = GetEnvironmentVariableW(L"ELFRUN_TRACE", NULL, 0) != 0;
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    worker.image.memory.page_size = system.dwPageSize;
    if (worker.image.memory.page_size != 4096) return reject("x86-64 worker requires 4 KiB native pages");
    if (rootfs != INVALID_HANDLE_VALUE) {
        int error = windows_rootfs_init(rootfs);
        CloseHandle(rootfs);
        if (error) return reject("invalid read-only Linux rootfs pack");
    }
    ElfImage image = {0};
    int error = load_image(input, &worker.image, &image, NULL);
    CloseHandle(input);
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
    return start_guest(&image, entry, interpreter_base, argc, argv);
}
