#include "worker.h"
#include "memory.h"
#include "rootfs.h"
#include "fd_events.h"
#include "host_dir.h"
#include "win_hal.h"
#include "../core/abi_wire.h"
#include "../core/epoll.h"
#include "../core/dns.h"
#include "../core/egress.h"
#include "../core/errno_map.h"
#include "../core/file_io.h"
#include "../core/futex.h"
#include "../core/guest.h"
#include "../core/job_control.h"
#include "../core/mm.h"
#include "../core/pipe.h"
#include "../core/signal.h"
#include "../core/timezone.h"
#include "../core/vdso.h"
#include "../core/vfs.h"
#include "../core/socket.h"
#ifdef VMIA_EMBED_ALPINE
#include "desktop_process.h"
#include "unix_pair.h"
#endif

#include <bcrypt.h>
#include <errno.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ELF_RUNTIME_X86_SHADOW
#include "x86_shadow.h"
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

enum { GUEST_STACK_BYTES = 1 << 20, DISPATCH_STACK_BYTES = 1 << 16, EXEC_PATH_MAX = 4096, WIN_PATH_LIMIT = 32767 };

typedef struct {
    unsigned char *base;
    uint64_t low;
    size_t size;
#ifndef ELF_RUNTIME_X86_SHADOW
    const RewriteProfile *profile;
#endif
    const unsigned char *file;
    GuestFileDescription *host_file;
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
    uint64_t fs_base;
    uint64_t signal_mask;
    uint32_t *clear_tid;
    uint32_t *set_tid;
    uint32_t tid;
    HANDLE ready;
    int running;
} WindowsThread;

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
    int stats;
    HANDLE replacement;
    char *replacement_path;
    enum { ROOTFS_EXEC_DISABLED, ROOTFS_EXEC_PACK, ROOTFS_EXEC_DESKTOP } rootfs_exec;
#ifdef VMIA_EMBED_ALPINE
    const wchar_t *desktop_home;
    char resolv_conf[128];
    DWORD parent_pid;
    WindowsDesktopSession desktop_session;
    PROCESS_INFORMATION children[MAXIMUM_WAIT_OBJECTS];
    size_t child_count;
#endif
#ifndef ELF_RUNTIME_X86_SHADOW
    CONTEXT initial;
#endif
    volatile LONG live_threads;
    volatile LONG next_tid;
    KernelFutexTable futex;
    KernelSignalState sigstate;
    KernelVfs vfs;
    GuestJobs jobs;
    uint64_t proc_started_ns;
    WindowsHostMount host_mount;
    WindowsHostMount package_mount, whiteout_mount;
    KernelWhiteouts whiteouts;
    volatile LONG *whiteout_index, *link_index;
    char cwd[EXEC_PATH_MAX];
    SRWLOCK fd_lock;
    SRWLOCK memory_lock;
    SRWLOCK signal_lock;
    uint64_t sigactions[64][4];
} worker;

static WindowsHostMount *guest_host_mount(const char *path) {
    return windows_host_mount_contains(&worker.host_mount, path) ? &worker.host_mount : &worker.package_mount;
}

static int logical_host_path(const char *backing, char *scratch, const char **out) {
    int result = windows_host_namespace_path(guest_host_mount(backing), backing, scratch, 1);
    if (result < 0) return result;
    *out = result ? backing : scratch;
    return 0;
}

static int reject(const char *message) {
    fprintf(stderr, "elfrun: %s\n", message);
    return 125;
}

#ifdef VMIA_EMBED_ALPINE
static int publish_desktop_process(void) {
    KernelProcIdentity identity;
    kernel_vfs_proc_identity(&worker.vfs, mm_mapped_bytes(&worker.image.memory), &identity);
    unsigned threads = (unsigned)InterlockedCompareExchange(&worker.live_threads, 0, 0);
    return windows_desktop_publish(&worker.desktop_session, worker.parent_pid, &identity, threads);
}
#endif

static int may_be_guest_link(void *context, const char *path, const char *name, size_t size) {
    (void)context;
    // Resolve executable links as paths. Keep descriptor links in the virtual FD dispatcher.
    if (!strncmp(path, "/proc/", 6)) return size == 3 && !memcmp(name, "exe", 3);
    if (!strncmp(path, "/tmp/", 5) || !strncmp(path, "/dev/shm/", 9)) return 1;
    uint32_t hash = windows_path_hash(name, size);
    LONG bit = (LONG)(UINT32_C(1) << (hash & 31));
    return windows_rootfs_may_link(hash) || (worker.link_index &&
        (__atomic_load_n(worker.link_index + ((hash >> 5) % WINDOWS_PATH_INDEX_WORDS), __ATOMIC_ACQUIRE) & bit));
}

static int register_guest_link(const char *path) {
    if (!worker.link_index) return -LINUX_EROFS;
    const char *name = strrchr(path, '/') + 1;
    uint32_t hash = windows_path_hash(name, strlen(name));
    volatile LONG *word = worker.link_index + ((hash >> 5) % WINDOWS_PATH_INDEX_WORDS);
    LONG bit = (LONG)(UINT32_C(1) << (hash & 31));
    // Index basenames so links remain discoverable when an ancestor moves.
    if (!(InterlockedOr(word, bit) & bit) &&
        !FlushViewOfFile((const void *)worker.link_index, WINDOWS_PATH_INDEX_WORDS * sizeof(*word)))
        return -linux_errno_from_win32(GetLastError());
    return 0;
}

static int64_t read_guest_link(void *context, const char *path, char *out, size_t cap) {
    (void)context;
    int64_t result = kernel_vfs_try_readlink(&worker.vfs, path, out, cap);
    if (result != KERNEL_VFS_PASSTHROUGH) return result;
    result = windows_host_mount_readlink(&worker.host_mount, path, out, cap);
    if (result != KERNEL_VFS_PASSTHROUGH) return result;
    result = windows_host_mount_readlink(&worker.package_mount, path, out, cap);
    if (result != KERNEL_VFS_PASSTHROUGH && result != -LINUX_ENOENT) return result;
    WindowsRootFile file;
    int error = windows_rootfs_lookup(path, &file);
    if (error) return error;
    if (!file.link) return -LINUX_EINVAL;
    if (file.size > cap) return -LINUX_ENAMETOOLONG;
    memcpy(out, file.link, file.size);
    return (int64_t)file.size;
}

static int fill_kernel_stat_absolute(const char *abs_path, uint64_t flags, KernelStat *ks);

static int check_guest_directory(void *context, const char *path) {
    (void)context;
    KernelStat stat;
    int error = fill_kernel_stat_absolute(path, 0, &stat);
    if (error) return error;
    return (stat.mode & 0170000u) == 0040000u ? 0 : -LINUX_ENOTDIR;
}

static int resolve_guest_links(const char *cwd, const char *path, int nofollow,
                               char *out, size_t cap, int *dir_required) {
    const KernelLinkResolver resolver = {.may_link = may_be_guest_link, .readlink = read_guest_link,
                                         .check_directory = check_guest_directory};
    return kernel_vfs_resolve_links(&resolver, cwd, path, nofollow, out, cap, dir_required);
}

static int resolve_guest_from_cwd(const char *path, char *out, int *directory) {
    const char *cwd = "/";
    int error = *path == '/' ? 0 : logical_host_path(worker.cwd, out, &cwd);
    return error ? error : resolve_guest_links(cwd, path, 0, out, EXEC_PATH_MAX, directory);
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
    int error = mm_reserve_regions(&candidate->memory, image->region_count);
    if (error) return error;
    size_t total = previous_count + image->region_count;
    GuestRegion *pages = candidate->memory.regions + previous_count;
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
        pages[i] = (GuestRegion){.start = {start}, .size = high - start, .permissions = region.permissions};
    }
    unsigned char *base = windows_allocate_guest((size_t)(high - low), MEM_RESERVE, PAGE_NOACCESS);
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
        if (image->mapped[index].host_file) guest_file_release(image->mapped[index].host_file);
        elf_plan_destroy(&image->mapped[index].segments);
    }
    mm_clear_regions(&image->memory);
}

static int install_vdso(WindowsImage *image) {
    size_t page = image->memory.page_size;
    void *address = windows_allocate_guest(page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!address) return -12;
    DWORD previous;
    if (guest_vdso_build(address, page, GUEST_X86_64, 0)) {
        VirtualFree(address, 0, MEM_RELEASE);
        return -13;
    }
#ifdef ELF_RUNTIME_X86_SHADOW
    for (size_t off = 0; off + 2 <= page; ++off) {
        if (guest_vdso_trap((GuestAddress){(uintptr_t)address}, GUEST_X86_64, (uintptr_t)address + off)) {
            unsigned char *p = (unsigned char *)address + off;
            if (p[0] == 0x0fu && p[1] == 0x0bu) p[1] = 0x05u; // ud2 -> syscall for shadow translator
        }
    }
    if (!VirtualProtect(address, page, PAGE_READONLY, &previous)) {
        VirtualFree(address, 0, MEM_RELEASE);
        return -13;
    }
#else
    if (!VirtualProtect(address, page, PAGE_EXECUTE_READ, &previous) ||
        !FlushInstructionCache(GetCurrentProcess(), address, page)) {
        VirtualFree(address, 0, MEM_RELEASE);
        return -13;
    }
#endif
    int error = mm_reserve_regions(&image->memory, 1);
    if (error) {
        VirtualFree(address, 0, MEM_RELEASE);
        return error;
    }
    image->vdso = (GuestAddress){(uintptr_t)address};
    mm_add_region(&image->memory, (GuestRegion){.start = image->vdso, .size = page,
                                               .permissions = GUEST_READ | GUEST_EXEC});
    return 0;
}

static int load_image_bytes(const unsigned char *data, size_t size, WindowsImage *output,
                            ElfImage *elf, GuestAddress *bias) {
    int result = -8;
#ifdef ELF_RUNTIME_X86_SHADOW
    if (!elf_plan(data, size, GUEST_X86_64, elf))
        result = map_elf(data, elf, output, bias);
#else
    const RewriteProfile *profile = find_profile(data, size);
    if (profile && (!bias || profile->interpreter) && !elf_plan(data, size, GUEST_X86_64, elf))
        result = map_elf(data, elf, profile, output, bias);
#endif
    return result;
}

static int load_image(HANDLE file, WindowsImage *output, ElfImage *elf, GuestAddress *bias) {
    size_t size;
    unsigned char *data = read_elf(file, &size);
    if (!data) return -8;
    int result = load_image_bytes(data, size, output, elf, bias);
    free(data);
    return result;
}

static HANDLE rootfs_exec_upper(const char *path, int *error) {
    *error = -LINUX_ENOENT;
    if (worker.rootfs_exec != ROOTFS_EXEC_DESKTOP) return INVALID_HANDLE_VALUE;
    HANDLE upper = windows_host_mount_read_file(&worker.host_mount, path, error);
    if (upper == INVALID_HANDLE_VALUE && *error == -LINUX_ENOENT)
        upper = windows_host_mount_read_file(&worker.package_mount, path, error);
    return upper;
}

static int load_rootfs_image(const char *path, WindowsImage *output, ElfImage *elf, GuestAddress *bias) {
    char resolved[EXEC_PATH_MAX];
    int error = resolve_guest_links("/", path, 0, resolved, sizeof(resolved), NULL);
    if (error) return error;
    path = resolved;
    HANDLE upper = rootfs_exec_upper(path, &error);
    if (upper != INVALID_HANDLE_VALUE) {
        error = load_image(upper, output, elf, bias);
        CloseHandle(upper);
        return error;
    }
    if (error != -LINUX_ENOENT) return error;
    WindowsRootFile file;
    error = windows_rootfs_lookup(path, &file);
    if (error) return error;
    if (file.directory) return -LINUX_EISDIR;
    return load_image_bytes(file.bytes, file.size, output, elf, bias);
}

static int rootfs_script(const char *path, char line[GUEST_SCRIPT_HEADER], char **interpreter, char **option) {
    size_t size;
    char resolved[EXEC_PATH_MAX];
    int error = resolve_guest_links("/", path, 0, resolved, sizeof(resolved), NULL);
    if (error) return error;
    path = resolved;
    HANDLE upper = rootfs_exec_upper(path, &error);
    if (upper != INVALID_HANDLE_VALUE) {
        DWORD read;
        BOOL ok = ReadFile(upper, line, GUEST_SCRIPT_HEADER - 1, &read, NULL);
        CloseHandle(upper);
        if (!ok) return -LINUX_EIO;
        size = read;
    } else {
        if (error != -LINUX_ENOENT) return error;
        WindowsRootFile lower;
        error = windows_rootfs_lookup(path, &lower);
        if (error || lower.directory) return -LINUX_ENOEXEC;
        size = lower.size < GUEST_SCRIPT_HEADER ? lower.size : GUEST_SCRIPT_HEADER - 1;
        memcpy(line, lower.bytes, size);
    }
    return guest_exec_script(line, size, interpreter, option);
}

#ifdef VMIA_EMBED_ALPINE
static int desktop_program(const char *name, char path[EXEC_PATH_MAX]) {
    if (!*name) return -LINUX_ENOENT;
    size_t length = strlen(name);
    if (length >= EXEC_PATH_MAX) return -LINUX_ENAMETOOLONG;
    if (strchr(name, '/')) {
        if (kernel_vfs_needs_dot_lookup(name))
            return resolve_guest_links("/", name, 1, path, EXEC_PATH_MAX, NULL);
        return kernel_vfs_normalize("/", name, path, EXEC_PATH_MAX, NULL);
    }
    const char *directories[] = {"/usr/local/sbin/", "/usr/local/bin/", "/usr/sbin/", "/usr/bin/", "/sbin/", "/bin/"};
    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i) {
        int count = snprintf(path, EXEC_PATH_MAX, "%s%s", directories[i], name);
        if (count < 0 || count >= EXEC_PATH_MAX) return -LINUX_ENAMETOOLONG;
        char resolved[EXEC_PATH_MAX];
        if (resolve_guest_links("/", path, 0, resolved, sizeof(resolved), NULL)) continue;
        KernelStat stat;
        int64_t upper = windows_host_mount_stat(&worker.package_mount, resolved, &stat);
        if (!upper && (stat.mode & 0170000u) == 0100000u) return 0;
        if (upper != -LINUX_ENOENT && upper != KERNEL_VFS_PASSTHROUGH) continue;
        WindowsRootFile file;
        if (!windows_rootfs_lookup(resolved, &file) && !file.directory) return 0;
    }
    return -LINUX_ENOENT;
}
#endif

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
    return guest_stream_rw(&worker.image.memory, resource, address, size, writing, staged_stream_io, NULL);
}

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

static int64_t stream_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    if (guest_socket_resource(resource)) return guest_socket_writev(&sockets, resource, vectors, count);
    if (windows_rootfs_is_file(resource)) return -LINUX_EBADF;
#ifdef VMIA_EMBED_ALPINE
    if (windows_unix_packet_resource(resource))
        return windows_unix_packet_vectors(&sockets, resource, vectors, count, 1, &io_block_hooks);
#endif
    if (windows_events_is_virtual(resource))
        return windows_kernel_fd_iov(&worker.image.memory, resource, vectors, count, 1, &io_block_hooks);
    return guest_stream_writev(&worker.image.memory, resource, vectors, count, staged_stream_io, NULL);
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
    if (windows_events_is_virtual(resource)) {
#ifdef VMIA_EMBED_ALPINE
        if (windows_unix_packet_resource(resource))
            return windows_unix_packet_vectors(&sockets, resource, vectors, count, 0, &io_block_hooks);
#endif
        return windows_kernel_fd_iov(&worker.image.memory, resource, vectors, count, 0, &io_block_hooks);
    }
    return guest_stream_readv(&worker.image.memory, resource, vectors, count, staged_stream_io, NULL);
}

#ifdef ELF_RUNTIME_X86_SHADOW
static void set_entry_state(X86ThreadState *state, GuestAddress entry, GuestAddress sp) {
    void *dsp = state->dispatch_sp;
    memset(state, 0, sizeof(*state));
    state->dispatch_sp = dsp;
    state->table_base = (uintptr_t)x86_shadow_table;
    state->saved_rflags = 0x202;
    state->saved_rip = entry.value;
    state->saved_rsp = sp.value;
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

static int exec_guest(const uint64_t args[6]) {
    if (active != &main_thread || InterlockedCompareExchange(&worker.live_threads, 0, 0) != 1)
        return -16;
    const GuestMemory *memory = &worker.image.memory;
    char path[EXEC_PATH_MAX];
    int result = guest_copy_string(memory, args[0], path, sizeof(path));
    if (result) return result;
    int use_replacement = worker.replacement_path && !strcmp(path, worker.replacement_path);
    if (!use_replacement && (!worker.rootfs_exec || !*path)) return -LINUX_ENOENT;
    const char *program = path;
    char absolute[EXEC_PATH_MAX];
    if (!use_replacement) {
        int directory;
        result = resolve_guest_from_cwd(path, absolute, &directory);
        if (result) return result;
        if (directory) return -LINUX_ENOTDIR;
        program = absolute;
    }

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
    GuestAddress entry = {0}, interpreter_base = {0};
    char shebang[GUEST_SCRIPT_HEADER];
    char script_loader[EXEC_PATH_MAX];
    const char *executable = program;
    if (!use_replacement) {
        result = load_rootfs_image(program, &candidate, &elf, NULL);
        if (result == -LINUX_ENOEXEC) {
            char *interpreter, *option;
            result = rootfs_script(program, shebang, &interpreter, &option);
            if (!result) {
                size_t extra = option ? 2 : 1;
                if (argc + extra > sizeof(argv) / sizeof(argv[0])) result = -LINUX_E2BIG;
                else {
                    memmove(argv + 1 + extra, argv + 1, (argc - 1) * sizeof(*argv));
                    argv[0] = interpreter;
                    if (option) argv[1] = option;
                    argv[extra] = (char *)program;
                    argc += extra;
                    result = resolve_guest_from_cwd(interpreter, script_loader, NULL);
                    if (!result) {
                        executable = script_loader;
                        result = load_rootfs_image(executable, &candidate, &elf, NULL);
                    }
                }
            }
        }
        entry = elf.entry;
        if (!result && elf.interpreter) {
            ElfImage loader = {0};
            result = load_rootfs_image(elf.interpreter, &candidate, &loader, &interpreter_base);
            if (!result && loader.interpreter) result = -LINUX_ENOEXEC;
            entry = loader.entry;
            elf_plan_destroy(&loader);
        }
    } else {
        result = load_image(worker.replacement, &candidate, &elf, NULL);
        if (!result && elf.interpreter) result = -LINUX_ENOEXEC;
        entry = elf.entry;
    }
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
                                     interpreter_base, candidate.vdso, 0, random, program, argc, argv, envc, envp, &sp))
            result = -7;
    }
    if (!result) {
        memcpy((void *)(uintptr_t)candidate.memory.stack.start.value, stack, (size_t)candidate.memory.stack.size);
#ifdef ELF_RUNTIME_X86_SHADOW
        x86_shadow_reset_all();
#endif
        release_image(&worker.image);
        worker.image = candidate;
        kernel_vfs_set_process_info(&worker.vfs, executable, argc, argv);
#ifdef VMIA_EMBED_ALPINE
        if (worker.desktop_home) (void)publish_desktop_process();
#endif
        guest_fd_close_on_exec(&worker.files);
        kernel_signal_clear_all(&worker.sigstate);
        for (size_t signum = 0; signum < 64; ++signum)
            if (worker.sigactions[signum][0] != 1)
                memset(worker.sigactions[signum], 0, sizeof(worker.sigactions[signum]));
        active->fs_base = 0;
        active->clear_tid = NULL;
#ifdef ELF_RUNTIME_X86_SHADOW
        set_entry_state(&active->shadow, entry, sp);
#else
        set_entry_context(&active->saved, entry, sp);
#endif
    } else {
        release_image(&candidate);
    }
    free(strings);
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
#ifdef ELF_RUNTIME_X86_SHADOW
        active->shadow.fs_base = argument;
#endif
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
#ifdef ELF_RUNTIME_X86_SHADOW
    x86_shadow_invalidate_range(start, size);
#endif
    return windows_munmap(&worker.image.memory, &worker.image.allocations, start, size);
}

#ifdef VMIA_EMBED_ALPINE
typedef struct {
    HANDLE handle;
    HANDLE memfd_anchor;
    HANDLE shared_flags;
    HANDLE packed_position;
    size_t data_offset;
    unsigned fd_flags, open_flags;
    int stream, packed, packed_alias, socket, unix_pair, device, guest_links;
} ForkFd;

typedef struct {
    size_t length, image_count, reservation_count, region_count, page_bytes, fd_data_bytes;
    X86ThreadState registers;
    DWORD parent;
    uint16_t dns_port;
    char proxy_url[VMIA_PROXY_URL_SIZE];
    HANDLE session_mapping, session_mutex;
    WindowsUnixEscrow unix_escrow;
    uint64_t signal_mask;
    uint64_t sigactions[64][4];
    uint64_t brk;
    uint64_t proc_boot_epoch_ns;
    uint64_t proc_started_ns;
    char cwd[EXEC_PATH_MAX];
    wchar_t home[WIN_PATH_LIMIT];
    char exe_path[KERNEL_VFS_PATH_MAX];
    char cmdline[sizeof(((KernelVfs *)0)->cmdline)];
    size_t cmdline_len;
    ForkFd fds[GUEST_FD_LIMIT];
} ForkSnapshot;

static const char *fork_fd_path(GuestFdResource resource) {
    const char *device = kernel_vfs_device_path(resource, NULL);
    if (device) return device;
    HANDLE anchor;
    const char *name = windows_memfd_backing(resource, &anchor);
    if (name) return name;
    const char *path = windows_rootfs_resource_path(resource);
    return path ? path : windows_host_directory_path(resource);
}

static int snapshot_fds(ForkSnapshot *snapshot, char *data, HANDLE *inherit, size_t *count) {
    HANDLE self = GetCurrentProcess();
    size_t used = 0;
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        const GuestFdResource *resource = guest_fd_get(&worker.files, fd);
        if (!resource) continue;
        ForkFd *saved = &snapshot->fds[fd];
        saved->fd_flags = guest_fd_get_flags(&worker.files, fd);
        if (windows_rootfs_is_file(*resource)) {
            const GuestFileDescription *description = guest_fd_file(&worker.files, fd);
            for (int previous = 0; previous < fd; ++previous) {
                if (snapshot->fds[previous].packed && guest_fd_file(&worker.files, previous) == description) {
                    saved->packed_alias = previous + 1;
                    break;
                }
            }
            if (saved->packed_alias) continue;
        }
        if (windows_unix_pair_resource(*resource)) {
            WindowsUnixPairState state;
            int error = windows_unix_pair_inherit(*resource, self, TRUE, &state);
            if (error) return error;
            saved->unix_pair = 1;
            saved->data_offset = used + 1;
            memcpy(data + used, &state, sizeof(state));
            used += sizeof(state);
            for (size_t i = 0; i < WINDOWS_UNIX_PAIR_HANDLES; ++i) inherit[(*count)++] = state.handles[i];
            continue;
        }
        if (guest_socket_resource(*resource)) {
            saved->socket = 1;
            saved->data_offset = used + 1;
            used += guest_socket_fork_bytes();
            continue;
        }
        const char *path = fork_fd_path(*resource);
        if (path) {
            size_t length = strlen(path) + 1;
            memcpy(data + used, path, length);
            saved->data_offset = used + 1;
            used += length;
        }
        saved->device = kernel_vfs_device_path(*resource, &saved->open_flags) != NULL;
        if (saved->device) continue;
        saved->packed = windows_rootfs_is_file(*resource);
        if (saved->packed) {
            saved->open_flags = windows_rootfs_get_flags(*resource);
            int error = windows_rootfs_inherit_position(*resource, &saved->packed_position);
            if (error) return error;
            if (saved->packed_position) inherit[(*count)++] = saved->packed_position;
            continue;
        }
        saved->stream = resource->kind == GUEST_FILE_STREAM;
        HANDLE handle;
        if (saved->stream) {
            handle = (HANDLE)resource->handle;
            saved->open_flags = (unsigned)stream_flags(*resource);
        } else {
            handle = windows_host_file_handle(*resource, &saved->open_flags);
            if (handle == INVALID_HANDLE_VALUE) {
                if (worker.trace) fprintf(stderr, "elfrun: fork cannot inherit fd %d (kind %d)\n", fd, resource->kind);
                return -LINUX_EOPNOTSUPP;
            }
            saved->guest_links = windows_host_file_guest_links(*resource);
        }
        if (!DuplicateHandle(self, handle, self, &saved->handle, 0, TRUE, DUPLICATE_SAME_ACCESS))
            return -linux_errno_from_win32(GetLastError());
        inherit[(*count)++] = saved->handle;
        HANDLE status = windows_host_file_shared_flags(*resource);
        if (status) {
            if (!DuplicateHandle(self, status, self, &saved->shared_flags, 0, TRUE, DUPLICATE_SAME_ACCESS))
                return -linux_errno_from_win32(GetLastError());
            inherit[(*count)++] = saved->shared_flags;
        }
        HANDLE anchor;
        if (windows_memfd_backing(*resource, &anchor)) {
            saved->memfd_anchor = saved->handle;
            if (anchor != handle) {
                if (!DuplicateHandle(self, anchor, self, &saved->memfd_anchor, 0, TRUE, DUPLICATE_SAME_ACCESS))
                    return -linux_errno_from_win32(GetLastError());
                inherit[(*count)++] = saved->memfd_anchor;
            }
        }
    }
    return 0;
}

static int share_fork_sockets(const ForkSnapshot *snapshot, char *data, DWORD child) {
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        const ForkFd *saved = &snapshot->fds[fd];
        if (!saved->socket) continue;
        const GuestFdResource *resource = guest_fd_get(&worker.files, fd);
        int error = guest_socket_fork_save(*resource, child, data + saved->data_offset - 1);
        if (error) return error;
    }
    return 0;
}

static int64_t desktop_fork(const uint64_t args[6]) {
    WindowsImage *image = &worker.image;
    if (!worker.desktop_home || args[0] != 17 || args[1]) return -LINUX_ENOSYS;
    if (active != &main_thread || InterlockedCompareExchange(&worker.live_threads, 0, 0) != 1 ||
        worker.child_count == MAXIMUM_WAIT_OBJECTS) return -LINUX_EAGAIN;
    size_t reservations = 2 + image->mapped_count;
    for (WindowsAllocation *entry = image->allocations; entry; entry = entry->next) ++reservations;
    size_t page_bytes;
    int error = windows_fork_memory_size(&image->memory, &page_bytes);
    if (error) return error;
    size_t reserve_bytes, region_bytes, header;
    size_t fd_data_bytes = 0;
    size_t fd_handle_count = 0;
    int has_unix_pair = 0;
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        const GuestFdResource *resource = guest_fd_get(&worker.files, fd);
        if (!resource) continue;
        const char *path = fork_fd_path(*resource);
        if (path) fd_data_bytes += strlen(path) + 1;
        if (guest_socket_resource(*resource)) fd_data_bytes += guest_socket_fork_bytes();
        else if (windows_unix_pair_resource(*resource)) {
            has_unix_pair = 1;
            fd_data_bytes += sizeof(WindowsUnixPairState);
            fd_handle_count += WINDOWS_UNIX_PAIR_HANDLES;
        } else {
            fd_handle_count += windows_rootfs_is_file(*resource) ? 1 : 3;
        }
    }
    if (__builtin_mul_overflow(reservations, sizeof(WindowsForkRange), &reserve_bytes) ||
        __builtin_mul_overflow(image->memory.region_count, sizeof(GuestRegion), &region_bytes) ||
        __builtin_add_overflow(sizeof(ForkSnapshot), reserve_bytes, &header) ||
        __builtin_add_overflow(header, region_bytes, &header) ||
        __builtin_add_overflow(header, fd_data_bytes, &header)) return -LINUX_ENOMEM;
    if (page_bytes > SIZE_MAX - header) return -LINUX_ENOMEM;
    HANDLE mapping = windows_fork_mapping(header + page_bytes);
    if (!mapping) return -LINUX_ENOMEM;
    ForkSnapshot *snapshot = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0);
    if (!snapshot) { CloseHandle(mapping); return -LINUX_ENOMEM; }
    snapshot->length = header + page_bytes;
    snapshot->image_count = image->mapped_count;
    snapshot->reservation_count = reservations;
    snapshot->region_count = image->memory.region_count;
    snapshot->page_bytes = page_bytes;
    snapshot->fd_data_bytes = fd_data_bytes;
    snapshot->registers = active->shadow;
    snapshot->registers.saved_rax = 0;
    snapshot->parent = GetCurrentProcessId();
    snapshot->dns_port = vmia_dns_port();
    snprintf(snapshot->proxy_url, sizeof(snapshot->proxy_url), "%s",
             vmia_egress_proxy() ? vmia_egress_proxy() : "");
    snapshot->session_mapping = worker.desktop_session.mapping;
    snapshot->session_mutex = worker.desktop_session.mutex;
    snapshot->signal_mask = active->signal_mask;
    snapshot->brk = image->brk;
    snapshot->proc_boot_epoch_ns = worker.jobs.proc_boot_epoch_ns;
    snapshot->proc_started_ns = worker.proc_started_ns;
    memcpy(snapshot->sigactions, worker.sigactions, sizeof(snapshot->sigactions));
    strcpy(snapshot->cwd, worker.cwd);
    wcscpy(snapshot->home, worker.desktop_home);
    memcpy(snapshot->exe_path, worker.vfs.exe_path, sizeof(snapshot->exe_path));
    memcpy(snapshot->cmdline, worker.vfs.cmdline, sizeof(snapshot->cmdline));
    snapshot->cmdline_len = worker.vfs.cmdline_len;
    WindowsForkRange *ranges = (void *)(snapshot + 1);
    ranges[0] = (WindowsForkRange){.address = image->memory.stack.start.value, .size = image->memory.stack.size};
    ranges[1] = (WindowsForkRange){.address = image->vdso.value, .size = image->memory.page_size};
    size_t next = 2;
    for (size_t i = 0; i < image->mapped_count; ++i)
        ranges[next++] = (WindowsForkRange){.address = (uintptr_t)image->mapped[i].base, .size = image->mapped[i].size};
    HANDLE *inherit = malloc((fd_handle_count + reservations + 6) * sizeof(*inherit));
    if (!inherit) {
        UnmapViewOfFile(snapshot);
        CloseHandle(mapping);
        return -LINUX_ENOMEM;
    }
    size_t count = 4;
    HANDLE self = GetCurrentProcess();
    for (WindowsAllocation *entry = image->allocations; entry; entry = entry->next) {
        WindowsForkRange range = {.address = entry->base, .size = entry->size};
        if (entry->view && entry->view_access == FILE_MAP_COPY) {
            // Restore the private pages into a regular reservation at the same address.
            range.address = (uintptr_t)entry->view;
            range.size += entry->base - range.address;
        } else if (entry->view) {
            if (!DuplicateHandle(self, entry->section, self, &range.section, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
                error = -linux_errno_from_win32(GetLastError());
                break;
            }
            range.view = (uintptr_t)entry->view;
            range.view_offset = entry->view_offset;
            range.view_size = entry->view_size;
            range.view_access = entry->view_access;
            inherit[count++] = range.section;
        }
        ranges[next++] = range;
    }
    memcpy(ranges + reservations, image->memory.regions, region_bytes);
    if (!error) error = windows_fork_memory_save(&image->memory, (unsigned char *)snapshot + header, page_bytes);
    SECURITY_ATTRIBUTES attributes = {.nLength = sizeof(attributes), .bInheritHandle = TRUE};
    HANDLE ready = error ? NULL : CreateEventW(&attributes, TRUE, FALSE, NULL);
    if (!ready && !error) error = -LINUX_EAGAIN;
    inherit[0] = mapping;
    inherit[1] = ready;
    inherit[2] = snapshot->session_mapping;
    inherit[3] = snapshot->session_mutex;
    if (!error) error = windows_unix_escrow_inherit(&snapshot->unix_escrow, has_unix_pair);
    if (snapshot->unix_escrow.process) {
        inherit[count++] = snapshot->unix_escrow.process;
        inherit[count++] = snapshot->unix_escrow.lease;
    }
    PROCESS_INFORMATION child = {0};
    char *fd_data = (char *)snapshot + header - fd_data_bytes;
    if (!error) error = snapshot_fds(snapshot, fd_data, inherit, &count);
    if (!error) error = windows_fork_launch(mapping, ready, inherit, count, &child);
    if (!error) error = share_fork_sockets(snapshot, fd_data, child.dwProcessId);
    if (!error && ResumeThread(child.hThread) == (DWORD)-1) error = -LINUX_EAGAIN;
    if (child.hThread) CloseHandle(child.hThread);
    if (error && child.hProcess) {
        TerminateProcess(child.hProcess, 125);
        CloseHandle(child.hProcess);
    }
    for (size_t i = 4; i < count; ++i) CloseHandle(inherit[i]);
    free(inherit);
    UnmapViewOfFile(snapshot);
    CloseHandle(mapping);
    if (!error) {
        HANDLE launched[] = {ready, child.hProcess};
        DWORD state = WaitForMultipleObjects(2, launched, FALSE, INFINITE);
        if (state == WAIT_OBJECT_0) worker.children[worker.child_count++] = child;
        else {
            if (state == WAIT_FAILED) TerminateProcess(child.hProcess, 125);
            else windows_desktop_reap(&worker.desktop_session, child.dwProcessId, child.hProcess);
            CloseHandle(child.hProcess);
            error = -LINUX_EAGAIN;
        }
    }
    if (ready) CloseHandle(ready);
    return error ? error : (int64_t)child.dwProcessId;
}

static int64_t desktop_wait(const uint64_t args[6]) {
    enum { WAIT_NOHANG = 1, WAIT_UNTRACED = 2, WAIT_CONTINUED = 8, RUSAGE_BYTES = 144 };
    int32_t pid = (int32_t)args[0];
    if (args[2] & ~(uint64_t)(WAIT_NOHANG | WAIT_UNTRACED | WAIT_CONTINUED)) return -LINUX_EINVAL;
    if ((args[1] && !mapped(args[1], sizeof(uint32_t), GUEST_WRITE)) ||
        (args[3] && !mapped(args[3], RUSAGE_BYTES, GUEST_WRITE))) return -LINUX_EFAULT;
    HANDLE pending[MAXIMUM_WAIT_OBJECTS];
    size_t indices[MAXIMUM_WAIT_OBJECTS];
    DWORD count = 0;
    for (size_t i = 0; i < worker.child_count; ++i) {
        PROCESS_INFORMATION *child = &worker.children[i];
        if (pid > 0 && child->dwProcessId != (DWORD)pid) continue;
        if (pid < -1 && (int64_t)pid != -(int64_t)GetCurrentProcessId()) continue;
        pending[count] = child->hProcess;
        indices[count++] = i;
    }
    if (!count) return -LINUX_ECHILD;
    // The desktop fork path has one guest thread while it waits for children.
    DWORD event = WaitForMultipleObjects(count, pending, FALSE, (args[2] & WAIT_NOHANG) ? 0 : INFINITE);
    if (event == WAIT_TIMEOUT) return 0;
    if (event >= WAIT_OBJECT_0 + count) return -LINUX_EIO;
    size_t index = indices[event - WAIT_OBJECT_0];
    PROCESS_INFORMATION child = worker.children[index];
    DWORD code;
    if (!GetExitCodeProcess(child.hProcess, &code)) return -LINUX_EIO;
    windows_unix_reap_pairs(&worker.files, child.dwProcessId);
    windows_desktop_reap(&worker.desktop_session, child.dwProcessId, child.hProcess);
    CloseHandle(child.hProcess);
    worker.children[index] = worker.children[--worker.child_count];
    uint32_t status = (code & 0xff) << 8;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_STACK_OVERFLOW) status = 11;
    if (code == EXCEPTION_ILLEGAL_INSTRUCTION) status = 4;
    if (args[1]) memcpy((void *)(uintptr_t)args[1], &status, sizeof(status));
    if (args[3]) memset((void *)(uintptr_t)args[3], 0, RUSAGE_BYTES);
    return child.dwProcessId;
}
#endif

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
            __atomic_store_n(thread->set_tid, thread->tid, __ATOMIC_RELEASE);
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
#ifdef ELF_RUNTIME_X86_SHADOW
    child->shadow = active->shadow;
    child->shadow.fs_base = child->fs_base;
    child->shadow.table_base = (uintptr_t)x86_shadow_table;
    child->shadow.saved_rsp = args[1];
    child->shadow.saved_rax = 0;
#else
    child->saved = active->saved;
    child->saved.Rsp = args[1];
    child->saved.Rax = 0;
#endif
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

static int64_t map_file_bytes(WindowsImage *image, WindowsRootFile file, const uint64_t args[6],
                              uint64_t size, uint64_t mask, int host_backed, int shared) {
    if ((args[2] & ~UINT64_C(3)) || args[5] >= file.size) return -13;
#ifdef ELF_RUNTIME_X86_SHADOW
    int is_elf = !shared && !args[0] && !args[5] && file.size >= 4 && !memcmp(file.bytes, "\177ELF", 4);
    if (is_elf) {
        ElfImage plan;
        const char *error = elf_plan_library(file.bytes, file.size, GUEST_X86_64, &plan);
        // A loader can reserve and overlay the segments of a PIE with PT_INTERP as well.
        if (error) error = elf_plan(file.bytes, file.size, GUEST_X86_64, &plan);
        if (!error) {
            GuestRegion first = plan.regions[0], last = plan.regions[plan.region_count - 1];
            uint64_t high = last.start.value + last.size;
            if (plan.region_count < 64 && !first.start.value && !plan.file_segments[0].offset &&
                args[2] == linux_protection(first.permissions) && high <= UINT64_MAX - mask &&
                size == ((high + mask) & ~mask)) {
                int result = map_elf(file.bytes, &plan, image, NULL);
                if (result) { elf_plan_destroy(&plan); return result; }
                MappedElf *library = &image->mapped[image->mapped_count - 1];
                library->file = host_backed ? NULL : file.bytes;
                if (host_backed) library->host_file = guest_fd_acquire(&worker.files, (int32_t)args[4]);
                library->segments = plan;
                return (uintptr_t)library->base;
            }
            elf_plan_destroy(&plan);
        }
    }
#else
    const RewriteProfile *profile = !shared && !args[0] && !args[5] && file.size >= 4 &&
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
            library->file = host_backed ? NULL : file.bytes;
            if (host_backed) library->host_file = guest_fd_acquire(&worker.files, (int32_t)args[4]);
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
    size_t mapped_region;
    if (mm_find_region(&image->memory, (uint64_t)address, &mapped_region)) {
        GuestRegion *region = &image->memory.regions[mapped_region];
        region->flags = GUEST_MAP_FILE | (shared ? GUEST_MAP_SHARED : 0);
        region->offset = args[5];
        if (host_backed) {
            const GuestFdResource *source = guest_fd_get(&worker.files, (int32_t)args[4]);
            unsigned open_flags;
            region->backing = windows_file_backing(windows_host_file_handle(*source, &open_flags));
        } else {
            region->backing = (GuestBacking){GUEST_BACKING_ARCHIVE_DEVICE, file.file_offset + 1};
        }
    }
    int result = windows_mprotect(&image->memory, address, size, args[2]);
    if (!result) return address;
    windows_munmap(&image->memory, &image->allocations, address, size);
    return result;
}

static int64_t mmap_guest(const uint64_t args[6]) {
    enum { FILE_SHARED = 0x01, FILE_PRIVATE = 0x02, FILE_FIXED = 0x12, BSS_FIXED = 0x32 };
    WindowsImage *image = &worker.image;
    uint64_t flags = args[3];
    const GuestFdResource *fd = flags & 0x20 ? NULL : guest_fd_get(&worker.files, (int)(uint32_t)args[4]);
    if (fd && windows_is_memfd(*fd)) {
        unsigned open_flags;
        HANDLE file = windows_host_file_handle(*fd, &open_flags);
        return windows_mmap_file(&image->memory, &image->allocations, args, file, open_flags);
    }
    if (flags != FILE_SHARED && flags != FILE_PRIVATE && flags != FILE_FIXED && flags != BSS_FIXED) {
#ifdef ELF_RUNTIME_X86_SHADOW
        if ((flags & 0x10) && args[0] && args[1])
            x86_shadow_invalidate_range(args[0], args[1]);
#endif
        return windows_mmap(&image->memory, &image->allocations, args);
    }

    WindowsRootFile file = {0};
    int host_backed = 0;
    if (flags != BSS_FIXED) {
        if (!fd) return -LINUX_EBADF;
        if (windows_rootfs_is_file(*fd)) {
            if (windows_rootfs_get_flags(*fd) & KOPEN_PATH) return -LINUX_EBADF;
            file = windows_rootfs_file(*fd);
            if (file.directory) return -LINUX_ENODEV;
        } else host_backed = 1;
    }
    uint64_t mask = image->memory.page_size - 1;
    uint64_t size = args[1];
    int error = mm_prepare_map(&image->memory, args[2], args[5], &size);
    if (error) return error;
    if (flags == FILE_SHARED) {
        if (host_backed) {
            unsigned open_flags;
            HANDLE handle = windows_host_file_handle(*fd, &open_flags);
            if (handle == INVALID_HANDLE_VALUE || (open_flags & KOPEN_PATH)) return -LINUX_EBADF;
            return windows_mmap_file(&image->memory, &image->allocations, args, handle, open_flags);
        }
        if (args[2] & 2) return -LINUX_EACCES;
        return map_file_bytes(image, file, args, size, mask, 0, 1);
    }
    if (flags == FILE_PRIVATE) {
        unsigned char *snapshot = NULL;
        if (host_backed) {
            int error = windows_host_file_snapshot(*fd, &snapshot, &file.size);
            if (error) return error;
            file.bytes = snapshot;
        }
        int64_t result = map_file_bytes(image, file, args, size, mask, host_backed, 0);
        free(snapshot);
        return result;
    }
    for (size_t index = 0; index < image->mapped_count; ++index) {
        MappedElf *library = &image->mapped[index];
        uint64_t base = (uintptr_t)library->base;
        if ((!library->file && !library->host_file) || args[0] - base >= library->size) continue;
        if (flags == FILE_FIXED) {
            if (host_backed) {
                if (library->host_file != guest_fd_file(&worker.files, (int32_t)args[4])) return -13;
            } else if (library->file != file.bytes) return -13;
        }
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
    return flags == BSS_FIXED ? (
#ifdef ELF_RUNTIME_X86_SHADOW
        x86_shadow_invalidate_range(args[0], size),
#endif
        windows_mmap(&image->memory, &image->allocations, args)) : -13;
}

static int guest_directory(int fd, char virtual_path[EXEC_PATH_MAX], const char **out) {
    const GuestFdResource *resource = guest_fd_get(&worker.files, fd);
    if (!resource) return -LINUX_EBADF;
    const char *path = windows_rootfs_directory_path(*resource);
    if (!path) {
        const char *backing = windows_host_directory_path(*resource);
        if (backing) return logical_host_path(backing, virtual_path, out);
    }
    if (!path) {
        if (kernel_vfs_dir_path(*resource, virtual_path, EXEC_PATH_MAX)) return -LINUX_ENOTDIR;
        path = virtual_path;
    }
    *out = path;
    return 0;
}

static int normalize_guest_path(uint64_t dir, const char *raw, int nofollow, char abs_path[EXEC_PATH_MAX], int *dir_req) {
    if (!raw[0]) return -LINUX_ENOENT;
    const char *cwd = "/";
    if (raw[0] != '/') {
        int error = (int32_t)dir == KERNEL_AT_FDCWD ? logical_host_path(worker.cwd, abs_path, &cwd)
                                                   : guest_directory((int32_t)dir, abs_path, &cwd);
        if (error) return error;
    }
    return resolve_guest_links(cwd, raw, nofollow, abs_path, EXEC_PATH_MAX, dir_req);
}

static int path_argument_norm(uint64_t dir, uint64_t address, int nofollow, char abs_path[EXEC_PATH_MAX], int *dir_req) {
    char raw[EXEC_PATH_MAX];
    int error = guest_copy_string(&worker.image.memory, address, raw, sizeof(raw));
    return error ? error : normalize_guest_path(dir, raw, nofollow, abs_path, dir_req);
}

static int mutation_path_argument(uint64_t dir, uint64_t address, char *path, int *dir_required, int *dot_leaf) {
    char raw[EXEC_PATH_MAX];
    int error = guest_copy_string(&worker.image.memory, address, raw, sizeof(raw));
    if (error) return error;
    size_t length = strlen(raw);
    if (dir_required) *dir_required = length && raw[length - 1] == '/';
    // Preserve the trailing directory requirement without following the final link.
    while (length > 1 && raw[length - 1] == '/') raw[--length] = 0;
    if (dot_leaf) *dot_leaf = kernel_vfs_dot_leaf(raw);
    return normalize_guest_path(dir, raw, 1, path, NULL);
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
    else if (fd->ops && fd->ops->stat) return fd->ops->stat(fd->metadata, ks);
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
    } else if (file.bytes || file.link) {
        ks->ino = file.file_offset;
        ks->mode = file.link ? 0120777u : 0100444u;
        ks->size = (int64_t)file.size;
    }
    ks->blocks = ks->size / 512 + (ks->size % 512 != 0);
    return 0;
}

static int fill_kernel_stat_absolute(const char *abs_path, uint64_t flags, KernelStat *ks) {
    int64_t vr = kernel_vfs_try_stat(&worker.vfs, abs_path, (flags & KERNEL_AT_SYMLINK_NOFOLLOW) != 0, ks);
    if (vr != KERNEL_VFS_PASSTHROUGH) return (int)vr;
    int64_t mr = windows_host_mount_stat(&worker.host_mount, abs_path, ks);
    if (mr != KERNEL_VFS_PASSTHROUGH) return (int)mr;
    mr = windows_host_mount_stat(&worker.package_mount, abs_path, ks);
    if (mr != KERNEL_VFS_PASSTHROUGH && mr != -LINUX_ENOENT) return (int)mr;
    WindowsRootFile file = {0};
    int error = windows_rootfs_lookup(abs_path, &file);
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
        ks->mode = file.link ? 0120777u : 0100444u;
        ks->size = (int64_t)file.size;
    }
    ks->blocks = ks->size / 512 + (ks->size % 512 != 0);
    return 0;
}

static int fill_kernel_stat_path(uint64_t dir, uint64_t path_addr, uint64_t flags, KernelStat *ks) {
    char path[EXEC_PATH_MAX];
    int error = guest_copy_string(&worker.image.memory, path_addr, path, sizeof(path));
    if (error) return error;
    if (!*path) {
        if (!(flags & KERNEL_AT_EMPTY_PATH)) return -LINUX_ENOENT;
        if ((int32_t)dir != KERNEL_AT_FDCWD) return fill_kernel_stat_fd((int32_t)dir, ks);
        char scratch[EXEC_PATH_MAX];
        const char *cwd;
        error = logical_host_path(worker.cwd, scratch, &cwd);
        return error ? error : fill_kernel_stat_absolute(cwd, flags, ks);
    }
    char abs_path[EXEC_PATH_MAX];
    int directory;
    error = normalize_guest_path(dir, path, (flags & KERNEL_AT_SYMLINK_NOFOLLOW) != 0, abs_path, &directory);
    if (error) return error;
    error = fill_kernel_stat_absolute(abs_path, flags, ks);
    if (!error && directory && (ks->mode & 0170000u) != 0040000u) return -LINUX_ENOTDIR;
    return error;
}

// Only materialize a packed directory when a write needs it.
static int ensure_package_parent(void *context, const char *parent) {
    (void)context;
    KernelStat stat;
    int result = (int)windows_host_mount_stat(&worker.package_mount, parent, &stat);
    if (!result && (stat.mode & 0170000u) != 0040000u) return -LINUX_ENOTDIR;
    if (result == -LINUX_ENOENT) {
        WindowsRootFile lower;
        result = windows_rootfs_lookup(parent, &lower);
        if (result) return result;
        if (!lower.directory) return -LINUX_ENOTDIR;
        result = (int)windows_host_mount_mkdir(&worker.package_mount, parent);
        if (result == -LINUX_EEXIST) result = 0;
    }
    return result;
}

static int ensure_package_parents(const char *path) {
    return kernel_vfs_ensure_parents(path, ensure_package_parent, NULL);
}

#ifdef VMIA_EMBED_ALPINE
static int ensure_whiteout_parent(void *context, const char *parent) {
    WindowsHostMount *mount = context;
    int64_t result = windows_host_mount_mkdir(mount, parent);
    return result == -LINUX_EEXIST ? 0 : (int)result;
}

static int windows_whiteout_filter(void *context, const char *path, size_t size, KernelWhiteoutAction action) {
    (void)context;
    uint32_t hash = UINT32_C(2166136261);
    for (size_t i = 0; i < size; ++i) hash = (hash ^ (unsigned char)path[i]) * UINT32_C(16777619);
    volatile LONG *word = worker.whiteout_index + ((hash >> 5) % WINDOWS_WHITEOUT_WORDS);
    LONG bit = (LONG)(UINT32_C(1) << (hash & 31));
    if (action == KERNEL_WHITEOUT_PROBE)
        return (__atomic_load_n(word, __ATOMIC_ACQUIRE) & bit) != 0;
    // Set the bit before publishing the marker. Bits never clear, so a hash
    // collision or cancelled removal can only add an exact lookup.
    if (!(InterlockedOr(word, bit) & bit) &&
        !FlushViewOfFile((const void *)worker.whiteout_index, WINDOWS_WHITEOUT_WORDS * sizeof(*word)))
        return -linux_errno_from_win32(GetLastError());
    return 0;
}

static int windows_whiteout_access(void *context, const char *key, KernelWhiteoutAction action) {
    WindowsHostMount *mount = context;
    if (action == KERNEL_WHITEOUT_PROBE) {
        KernelStat stat;
        int64_t result = windows_host_mount_stat(mount, key, &stat);
        return result == -LINUX_ENOENT ? 0 : result ? (int)result : 1;
    }
    if (action == KERNEL_WHITEOUT_CANCEL) {
        int64_t result = windows_host_mount_unlink(mount, key, 0);
        return result == -LINUX_ENOENT ? 0 : (int)result;
    }
    int error = kernel_vfs_ensure_parents(key, ensure_whiteout_parent, mount);
    return error ? error : windows_host_mount_create_marker(mount, key);
}
#endif

static int package_whiteout(const char *path, KernelWhiteoutAction action) {
    return kernel_vfs_whiteout(&worker.whiteouts, path, action);
}

static int copy_package_file(const char *path, const WindowsRootFile *file) {
    int fd = (int)windows_host_mount_open(&worker.package_mount, &worker.files, path, 0,
                                        KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644);
    if (fd == -LINUX_EEXIST) return 0;
    if (fd < 0) return fd;
    const GuestFdResource *resource = guest_fd_get(&worker.files, fd);
    size_t position = 0;
    int error = 0;
    while (position < file->size) {
        int64_t written = resource->ops->write(resource->metadata, file->bytes + position,
                                              file->size - position, KOPEN_WRONLY);
        if (written <= 0) { error = written ? (int)written : -LINUX_EIO; break; }
        position += (size_t)written;
    }
    guest_fd_close(&worker.files, fd);
    if (error) windows_host_mount_unlink(&worker.package_mount, path, 0);
    return error;
}

static int64_t open_package_path(const char *path, int directory, uint64_t flags, uint32_t mode) {
    if (!worker.package_mount.active) return KERNEL_VFS_PASSTHROUGH;
    if (!(flags & (KOPEN_ACCMODE | KOPEN_CREAT | KOPEN_TRUNC | KOPEN_APPEND)))
        return windows_host_mount_open(&worker.package_mount, &worker.files, path, directory, flags, mode);

    KernelStat stat;
    int64_t result = windows_host_mount_stat(&worker.package_mount, path, &stat);
    if (!result) return windows_host_mount_open(&worker.package_mount, &worker.files, path, directory, flags, mode);
    if (result != -LINUX_ENOENT) return result;
    WindowsRootFile lower;
    int lookup = windows_rootfs_lookup(path, &lower);
    if (lookup && lookup != -LINUX_ENOENT) return lookup;
    int found = !lookup;
    if (found && (flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL))
        return -LINUX_EEXIST;
    if (found && lower.directory) return -LINUX_EISDIR;
    if (found && lower.link) return -LINUX_ELOOP;
    if (found && (directory || (flags & KOPEN_DIRECTORY))) return -LINUX_ENOTDIR;
    if (!found && !(flags & KOPEN_CREAT)) return -LINUX_ENOENT;
    result = ensure_package_parents(path);
    if (result) return result;
    if (found) {
        if (flags & KOPEN_TRUNC) flags |= KOPEN_CREAT;
        else {
            result = copy_package_file(path, &lower);
            if (result) return result;
        }
    }
    result = windows_host_mount_open(&worker.package_mount, &worker.files, path, directory, flags, mode);
    return result;
}

static int package_directory_empty(const char *path) {
    int64_t fd = windows_host_mount_open(&worker.package_mount, &worker.files, path, 1, KOPEN_DIRECTORY, 0);
    if (fd == -LINUX_ENOENT) fd = windows_rootfs_open(&worker.files, path, 1, KOPEN_DIRECTORY);
    if (fd < 0) return (int)fd;
    const GuestFdResource *file = guest_fd_get(&worker.files, (int)fd);
    char entries[1024];
    int result = 0;
    while (!result) {
        int64_t count = file->ops && file->ops->getdents ?
                        file->ops->getdents(file->metadata, entries, sizeof(entries)) :
                        windows_rootfs_getdents(*file, entries, sizeof(entries));
        if (count <= 0) { result = (int)count; break; }
        for (size_t position = 0; position < (size_t)count;) {
            uint16_t size;
            memcpy(&size, entries + position + 16, sizeof(size));
            const char *name = entries + position + 19;
            if (strcmp(name, ".") && strcmp(name, "..")) { result = -LINUX_ENOTEMPTY; break; }
            position += size;
        }
    }
    guest_fd_close(&worker.files, (int)fd);
    return result;
}

typedef struct {
    WindowsRootFile lower;
    uint32_t mode;
    int has_lower, has_upper, directory, link;
} PackageEntry;

static int package_entry(const char *path, PackageEntry *entry) {
    KernelStat upper;
    int result = (int)windows_host_mount_stat(&worker.package_mount, path, &upper);
    if (result && result != -LINUX_ENOENT) return result;
    entry->has_upper = !result;
    result = windows_rootfs_lookup(path, &entry->lower);
    if (result && result != -LINUX_ENOENT) return result;
    entry->has_lower = !result;
    if (entry->has_upper) entry->mode = upper.mode;
    else if (entry->has_lower)
        entry->mode = entry->lower.directory ? 0040000u : entry->lower.link ? 0120000u : 0100000u;
    entry->directory = (entry->mode & 0170000u) == 0040000u;
    entry->link = (entry->mode & 0170000u) == 0120000u;
    return 0;
}

static int64_t remove_package_entry(const char *path, int directory, const PackageEntry *entry) {
    if (!entry->has_upper && !entry->has_lower) return -LINUX_ENOENT;
    if (directory != entry->directory) return directory ? -LINUX_ENOTDIR : -LINUX_EISDIR;
    if (directory) {
        int error = package_directory_empty(path);
        if (error) return error;
    }
    int marker = entry->has_lower ? package_whiteout(path, KERNEL_WHITEOUT_RECORD) : 0;
    if (marker < 0) return marker;
    int64_t result = entry->has_upper ? windows_host_mount_unlink(&worker.package_mount, path, directory) : 0;
    if (result && marker) (void)package_whiteout(path, KERNEL_WHITEOUT_CANCEL);
    return result;
}

static int64_t unlink_package_path(const char *path, int directory) {
    if (!strcmp(path, "/")) return -LINUX_EBUSY;
    PackageEntry entry = {0};
    int64_t result = package_entry(path, &entry);
    if (result) return result;
    if (!entry.has_lower) return remove_package_entry(path, directory, &entry);
    HANDLE lock;
    result = windows_host_mount_lock_markers(&worker.whiteout_mount, &lock);
    if (result) return result;
    result = package_entry(path, &entry);
    if (!result) result = remove_package_entry(path, directory, &entry);
    CloseHandle(lock);
    return result;
}

static int64_t rename_package_entry(const char *old_path, const char *new_path, KernelRename request,
                                    const PackageEntry *source) {
    PackageEntry target = {0};
    int64_t result = package_entry(new_path, &target);
    if (result) return result;
    result = kernel_vfs_check_rename(request, source->mode, target.mode);
    if (result) return result;
    if (request.flags == KERNEL_RENAME_EXCHANGE) {
        if (source->has_lower || target.has_lower) return -LINUX_EXDEV;
        if (source->link || target.link) {
            result = register_guest_link(old_path);
            if (!result) result = register_guest_link(new_path);
            if (result) return result;
        }
        return windows_host_mount_rename(&worker.package_mount, old_path, new_path, request);
    }
    if (!strcmp(old_path, new_path)) return 0;
    if (source->directory && source->has_lower) return -LINUX_EXDEV;
    if (target.mode && source->directory != target.directory)
        return source->directory ? -LINUX_ENOTDIR : -LINUX_EISDIR;
    if (target.directory && (result = package_directory_empty(new_path))) return result;
    if (!source->has_upper) {
        result = ensure_package_parents(old_path);
        if (!result && source->link) {
            result = register_guest_link(old_path);
            if (!result) result = windows_host_mount_symlink(&worker.package_mount, old_path, source->lower.link);
        } else if (!result) result = copy_package_file(old_path, &source->lower);
        if (result) return result;
    }
    result = ensure_package_parents(new_path);
    if (!result && source->link) result = register_guest_link(new_path);
    if (result) return result;
    int marker = source->has_lower ? package_whiteout(old_path, KERNEL_WHITEOUT_RECORD) : 0;
    if (marker < 0) return marker;
    result = windows_host_mount_rename(&worker.package_mount, old_path, new_path, request);
    if (result && marker) (void)package_whiteout(old_path, KERNEL_WHITEOUT_CANCEL);
    return result;
}

static int64_t rename_package_path(const char *old_path, const char *new_path, KernelRename request) {
    if (!strcmp(old_path, "/") || !strcmp(new_path, "/")) return -LINUX_EBUSY;
    PackageEntry source = {0};
    int64_t result = package_entry(old_path, &source);
    if (result) return result;
    if (!source.has_lower) return rename_package_entry(old_path, new_path, request, &source);
    HANDLE lock;
    result = windows_host_mount_lock_markers(&worker.whiteout_mount, &lock);
    if (result) return result;
    result = package_entry(old_path, &source);
    if (!result) result = rename_package_entry(old_path, new_path, request, &source);
    CloseHandle(lock);
    return result;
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

#ifdef VMIA_EMBED_ALPINE
static int desktop_pipe(unsigned flags, int fds[2]) {
    if (flags & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -LINUX_EINVAL;
    HANDLE handles[2];
    if (!CreatePipe(&handles[0], &handles[1], NULL, 65536)) return -linux_errno_from_win32(GetLastError());
    unsigned fd_flags = (flags & GUEST_EVENT_CLOEXEC) ? GUEST_FD_CLOEXEC : 0;
    for (int i = 0; i < 2; ++i) {
        GuestFdResource resource;
        int error = stream_resource(handles[i], (unsigned)i, 0, &resource);
        if (!error) {
            fds[i] = guest_fd_add(&worker.files, resource, fd_flags);
            if (fds[i] < 0) error = fds[i];
        }
        if (error) {
            if (i) guest_fd_close(&worker.files, fds[0]);
            else CloseHandle(handles[1]);
            return error;
        }
        if (flags & GUEST_EVENT_NONBLOCK) {
            error = (int)stream_set_flags(*guest_fd_get(&worker.files, fds[i]), flags);
            if (error) {
                guest_fd_close(&worker.files, fds[i]);
                if (i) guest_fd_close(&worker.files, fds[0]);
                else CloseHandle(handles[1]);
                return error;
            }
        }
    }
    return 0;
}
#endif

static int64_t guest_pipe(const uint64_t args[6]) {
    int fds[2];
    if (!mapped(args[0], sizeof(fds), GUEST_WRITE)) return -LINUX_EFAULT;
    int err;
#ifdef VMIA_EMBED_ALPINE
    if (worker.desktop_home) err = desktop_pipe((unsigned)args[1], fds);
    else
#endif
        err = kernel_pipe_create(&worker.files, args[1], fds);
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
    int type = (int)(args[1] & 0xff);
    int err;
#ifdef VMIA_EMBED_ALPINE
    if (worker.desktop_home) err = windows_unix_pair_create(&worker.files, type, (unsigned)open_flags, fds);
    else
#endif
        err = kernel_socketpair_create(&worker.files, type, open_flags, fds);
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
#ifdef VMIA_EMBED_ALPINE
        else if (windows_unix_pair_resource(*fd))
            entry->revents = (uint16_t)(fd->ops->poll_mask(fd->metadata) & (entry->events | GUEST_EVENT_HUP | GUEST_EVENT_ERR));
#endif
        else if (windows_events_is_virtual(*fd)) {
            if (entries != stack_entries) free(entries);
            return -LINUX_ENOSYS;
        }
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
    if (entries != stack_entries) free(entries);
    return ready;
}

static int64_t guest_nanosleep(uint64_t address) {
    KernelBlockHooks hooks = {
        .unlock_before_sleep = futex_unlock_memory,
        .lock_after_sleep    = futex_lock_memory,
        .ctx                 = NULL,
    };
    return windows_nanosleep_guest(&worker.image.memory, address, &hooks);
}

static int64_t reopen_memfd(GuestFdResource resource, int dir_required, uint64_t flags) {
    return windows_memfd_reopen(&worker.files, resource, dir_required, flags);
}

static int64_t operation(GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SOCKETPAIR) return guest_socketpair(args);
#ifdef VMIA_EMBED_ALPINE
    if (op == GUEST_SENDMSG || op == GUEST_RECVMSG) {
        int number = (int)(uint32_t)args[0];
        const GuestFdResource *fd = guest_fd_get(&worker.files, number);
        if (fd && windows_unix_pair_resource(*fd)) {
            GuestFileDescription *file = guest_fd_acquire(&worker.files, number);
            int64_t result = windows_unix_message(&sockets, *fd, op == GUEST_SENDMSG, args[1], args[2], &io_block_hooks);
            guest_file_release(file);
            return result;
        }
    }
#endif
    if (op == GUEST_SHUTDOWN || op == GUEST_SENDTO || op == GUEST_RECVFROM) {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (fd && windows_events_is_virtual(*fd)) {
            if (op == GUEST_SHUTDOWN)
                return (fd->ops && fd->ops->shutdown) ? fd->ops->shutdown(fd->metadata, (int)args[1]) : -LINUX_ENOTSOCK;
#ifdef VMIA_EMBED_ALPINE
            if (windows_unix_pair_resource(*fd)) {
                GuestFileDescription *file = guest_fd_acquire(&worker.files, (int)(uint32_t)args[0]);
                int64_t n = windows_unix_data(&sockets, *fd, op == GUEST_SENDTO, args, &io_block_hooks);
                guest_file_release(file);
                return n;
            }
#endif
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
    case GUEST_MEMFD_CREATE: {
        enum { MFD_CLOEXEC = 1 };
        char name[250];
        int error = guest_copy_string(&worker.image.memory, args[0], name, sizeof(name));
        if (error) return error == -LINUX_ENAMETOOLONG ? -LINUX_EINVAL : error;
        GuestFdResource file;
        error = windows_memfd_create(name, args[1], &file);
        if (error) return error;
        AcquireSRWLockExclusive(&worker.fd_lock);
        int fd = guest_fd_add(&worker.files, file, (args[1] & MFD_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
        ReleaseSRWLockExclusive(&worker.fd_lock);
        return fd;
    }
    case GUEST_OPENAT: case GUEST_ACCESSAT: {
        char path[EXEC_PATH_MAX];
        int dir_req = 0;
        uint64_t flags = op == GUEST_OPENAT ? kernel_open_request_flags(args[2]) : args[2];
        int nofollow = op == GUEST_OPENAT ?
            (flags & KOPEN_NOFOLLOW) || (flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL) :
            (args[3] & KERNEL_AT_SYMLINK_NOFOLLOW) != 0;
        int error = path_argument_norm(args[0], args[1], nofollow, path, &dir_req);
        if (error) return error;
        if (op == GUEST_OPENAT) {
            int64_t vfd = kernel_vfs_try_open(&worker.vfs, path, dir_req, flags, (uint32_t)args[3]);
            if (vfd != KERNEL_VFS_PASSTHROUGH) return vfd;
            int64_t mfd = windows_host_mount_open(&worker.host_mount, &worker.files, path, dir_req, flags, (uint32_t)args[3]);
            if (mfd != KERNEL_VFS_PASSTHROUGH) return mfd;
            mfd = open_package_path(path, dir_req, flags, (uint32_t)args[3]);
            if (mfd != KERNEL_VFS_PASSTHROUGH &&
                (mfd != -LINUX_ENOENT || (flags & (KOPEN_ACCMODE | KOPEN_CREAT | KOPEN_TRUNC | KOPEN_APPEND))))
                return mfd;
            int64_t rfd = windows_rootfs_open(&worker.files, path, dir_req, flags);
            if (rfd == -LINUX_ENOENT && !dir_req) {
                int64_t fb = kernel_vfs_try_etc_fallback_open(&worker.vfs, path, flags);
                if (fb != KERNEL_VFS_PASSTHROUGH) return fb;
            }
            return rfd;
        }
        int64_t va = kernel_vfs_try_access(&worker.vfs, path, (uint32_t)args[2], nofollow, dir_req);
        if (va != KERNEL_VFS_PASSTHROUGH) return va;
        KernelStat mks;
        int64_t ma = windows_host_mount_stat(&worker.host_mount, path, &mks);
        if (ma != KERNEL_VFS_PASSTHROUGH)
            return !ma && dir_req && (mks.mode & 0170000u) != 0040000u ? -LINUX_ENOTDIR : ma;
        ma = windows_host_mount_stat(&worker.package_mount, path, &mks);
        if (ma != KERNEL_VFS_PASSTHROUGH && ma != -LINUX_ENOENT)
            return !ma && dir_req && (mks.mode & 0170000u) != 0040000u ? -LINUX_ENOTDIR : ma;
        WindowsRootFile file;
        error = windows_rootfs_lookup(path, &file);
        if (error == -LINUX_ENOENT) {
            KernelStat ks;
            int64_t fb = kernel_vfs_try_etc_fallback_stat(&worker.vfs, path, &ks);
            if (fb != KERNEL_VFS_PASSTHROUGH)
                return !fb && dir_req && (ks.mode & 0170000u) != 0040000u ? -LINUX_ENOTDIR : fb;
        }
        if (!error && dir_req && !file.directory) return -LINUX_ENOTDIR;
        return error ? error : (!worker.package_mount.active && (args[2] & 3)) ? -LINUX_EACCES : 0;
    }
    case GUEST_MKDIRAT: {
        char path[EXEC_PATH_MAX];
        int error = mutation_path_argument(args[0], args[1], path, NULL, NULL);
        if (error) return error;
        int64_t vr = kernel_vfs_try_mkdir(&worker.vfs, path, (uint32_t)args[2]);
        if (vr != KERNEL_VFS_PASSTHROUGH) return vr;
        int64_t mr = windows_host_mount_mkdir(&worker.host_mount, path);
        if (mr != KERNEL_VFS_PASSTHROUGH) return mr;
        if (!worker.package_mount.active) return -LINUX_EROFS;
        WindowsRootFile lower;
        error = windows_rootfs_lookup(path, &lower);
        if (error != -LINUX_ENOENT) return error ? error : -LINUX_EEXIST;
        error = ensure_package_parents(path);
        return error ? error : windows_host_mount_mkdir(&worker.package_mount, path);
    }
    case GUEST_UNLINKAT: {
        char path[EXEC_PATH_MAX];
        int dir_required, dot_leaf;
        int error = mutation_path_argument(args[0], args[1], path, &dir_required, &dot_leaf);
        if (error) return error;
        int directory = (args[2] & KERNEL_AT_REMOVEDIR) != 0;
        if (dot_leaf) return kernel_vfs_unlink_dot(dot_leaf, directory);
        int64_t vr = kernel_vfs_try_unlink(&worker.vfs, path, directory, dir_required);
        if (vr != KERNEL_VFS_PASSTHROUGH) return vr;
        if (dir_required && !directory) {
            KernelStat stat;
            error = fill_kernel_stat_absolute(path, KERNEL_AT_SYMLINK_NOFOLLOW, &stat);
            if (error) return error;
            return (stat.mode & 0170000u) == 0040000u ? -LINUX_EISDIR : -LINUX_ENOTDIR;
        }
        int64_t mr = windows_host_mount_unlink(&worker.host_mount, path, directory);
        if (mr != KERNEL_VFS_PASSTHROUGH) return mr;
        if (!worker.package_mount.active) return -LINUX_EROFS;
        return unlink_package_path(path, directory);
    }
    case GUEST_RENAMEAT: {
        char p1[EXEC_PATH_MAX], p2[EXEC_PATH_MAX];
        KernelRename request = {.flags = args[4]};
        if (!kernel_vfs_valid_rename_flags(request.flags)) return -LINUX_EINVAL;
        int source_dot, target_dot;
        int e1 = mutation_path_argument(args[0], args[1], p1, &request.source_directory, &source_dot);
        int e2 = e1 ? e1 : mutation_path_argument(args[2], args[3], p2, &request.target_directory, &target_dot);
        if (e2) return e2;
        if (source_dot || target_dot) return -LINUX_EBUSY;
        int64_t vr = kernel_vfs_try_rename(&worker.vfs, p1, p2, request);
        if (vr != KERNEL_VFS_PASSTHROUGH) return vr;
        KernelStat stat;
        int64_t source = windows_host_mount_stat(&worker.host_mount, p1, &stat);
        if (request.flags == KERNEL_RENAME_EXCHANGE &&
            windows_host_mount_contains(&worker.host_mount, p1) &&
            windows_host_mount_contains(&worker.host_mount, p2) && worker.host_mount.guest_links) {
            int error = register_guest_link(p1);
            if (!error) error = register_guest_link(p2);
            if (error) return error;
        } else if (!source && (stat.mode & 0170000u) == 0120000u) {
            int error = register_guest_link(p2);
            if (error) return error;
        }
        if (source != KERNEL_VFS_PASSTHROUGH ||
            windows_host_mount_stat(&worker.host_mount, p2, &stat) != KERNEL_VFS_PASSTHROUGH)
            return windows_host_mount_rename(&worker.host_mount, p1, p2, request);
        if (!worker.package_mount.active) return -LINUX_EROFS;
        return rename_package_path(p1, p2, request);
    }
    case GUEST_SYMLINKAT: {
        char target[EXEC_PATH_MAX], linkp[EXEC_PATH_MAX];
        int directory;
        int e1 = guest_copy_string(&worker.image.memory, args[0], target, sizeof(target));
        int e2 = e1 ? e1 : mutation_path_argument(args[1], args[2], linkp, &directory, NULL);
        if (e2) return e2;
        if (!target[0]) return -LINUX_ENOENT;
        int64_t vr = kernel_vfs_try_symlink(&worker.vfs, target, linkp, directory);
        if (vr != KERNEL_VFS_PASSTHROUGH) return vr;
        if (!worker.link_index) return -LINUX_EROFS;
        KernelStat stat;
        int result = fill_kernel_stat_absolute(linkp, KERNEL_AT_SYMLINK_NOFOLLOW, &stat);
        if (result != -LINUX_ENOENT) return result ? result : -LINUX_EEXIST;
        if (directory) return -LINUX_ENOENT;
        result = register_guest_link(linkp);
        if (result) return result;
        vr = windows_host_mount_symlink(&worker.host_mount, linkp, target);
        if (vr != KERNEL_VFS_PASSTHROUGH) return vr;
        result = ensure_package_parents(linkp);
        return result ? result : windows_host_mount_symlink(&worker.package_mount, linkp, target);
    }
    case GUEST_LINKAT: {
        if (args[4] & ~((uint64_t)KERNEL_AT_SYMLINK_FOLLOW)) return -LINUX_EINVAL;
        char source[EXEC_PATH_MAX], destination[EXEC_PATH_MAX];
        int source_directory, target_directory;
        int error = path_argument_norm(args[0], args[1], !(args[4] & KERNEL_AT_SYMLINK_FOLLOW),
                                       source, &source_directory);
        if (!error)
            error = mutation_path_argument(args[2], args[3], destination, &target_directory, NULL);
        if (error) return error;
        int64_t result = kernel_vfs_try_link(&worker.vfs, source, destination, source_directory, target_directory);
        return result == KERNEL_VFS_PASSTHROUGH ? -LINUX_ENOSYS : result;
    }
    case GUEST_READLINKAT: {
        int32_t capacity = (int32_t)args[3];
        if (capacity <= 0) return -LINUX_EINVAL;
        char raw[EXEC_PATH_MAX], out[EXEC_PATH_MAX];
        int error = guest_copy_string(&worker.image.memory, args[1], raw, sizeof(raw));
        if (error) return error;
        int64_t vr;
        if (!raw[0]) {
            int number = (int32_t)args[0];
            if (number == KERNEL_AT_FDCWD) return -LINUX_ENOENT;
            const GuestFdResource *fd = guest_fd_get(&worker.files, number);
            if (!fd) return -LINUX_EBADF;
            vr = kernel_vfs_try_readlink_fd(*fd, out, sizeof(out));
            if (vr == KERNEL_VFS_PASSTHROUGH)
                vr = windows_rootfs_is_file(*fd) ? windows_rootfs_readlink(*fd, out, sizeof(out)) :
                                                   windows_host_file_readlink(*fd, out, sizeof(out));
        } else {
            char path[EXEC_PATH_MAX];
            int dir_required;
            error = normalize_guest_path(args[0], raw, 1, path, &dir_required);
            if (error) return error;
            if (dir_required) {
                KernelStat stat;
                error = fill_kernel_stat_absolute(path, 0, &stat);
                return error ? error : (stat.mode & 0170000u) == 0040000u ? -LINUX_EINVAL : -LINUX_ENOTDIR;
            }
            vr = read_guest_link(NULL, path, out, sizeof(out));
        }
        if (vr == KERNEL_VFS_PASSTHROUGH) return -LINUX_EINVAL;
        if (vr < 0) return vr;
        size_t n = vr < capacity ? (size_t)vr : (size_t)capacity;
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
    case GUEST_CHDIR: case GUEST_FCHDIR: {
        char path[EXEC_PATH_MAX];
        int error;
        if (op == GUEST_CHDIR) {
            error = path_argument_norm(KERNEL_AT_FDCWD, args[0], 0, path, NULL);
        } else {
            char virtual_path[EXEC_PATH_MAX];
            const char *directory;
            error = guest_directory((int32_t)args[0], virtual_path, &directory);
            if (!error) error = kernel_vfs_normalize("/", directory, path, sizeof(path), NULL);
        }
        if (error) return error;
        KernelStat ks;
        error = fill_kernel_stat_absolute(path, 0, &ks);
        if (error) return error;
        if ((ks.mode & 0170000u) != 0040000u) return -LINUX_ENOTDIR;
        error = windows_host_namespace_path(guest_host_mount(path), path, worker.cwd, 0);
        if (error < 0) return error;
        if (error) strcpy(worker.cwd, path);
        return 0;
    }
    case GUEST_FSTAT: case GUEST_STATAT: return file_status(op, args);
    case GUEST_STATX: return file_statx(args);
    case GUEST_STATFS: {
        char path[EXEC_PATH_MAX];
        int error = path_argument_norm(KERNEL_AT_FDCWD, args[0], 0, path, NULL);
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
        KernelStat stat;
        error = fill_kernel_stat_absolute(path, 0, &stat);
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
    case GUEST_UTIMENSAT: {
        char path[EXEC_PATH_MAX];
        int error = path_argument_norm(args[0], args[1], (args[3] & KERNEL_AT_SYMLINK_NOFOLLOW) != 0, path, NULL);
        if (error) return error;
        if (args[3] & ~(uint64_t)KERNEL_AT_SYMLINK_NOFOLLOW) return -LINUX_EINVAL;
        KernelTimespec times[2];
        if (args[2]) {
            if (!mapped(args[2], sizeof(times), GUEST_READ)) return -LINUX_EFAULT;
            memcpy(times, (const void *)(uintptr_t)args[2], sizeof(times));
        }
        const KernelTimespec *set = args[2] ? times : NULL;
        int64_t result = windows_host_mount_set_times(&worker.host_mount, path, set);
        if (result != KERNEL_VFS_PASSTHROUGH) return result;
        result = windows_host_mount_set_times(&worker.package_mount, path, set);
        return result == KERNEL_VFS_PASSTHROUGH ? -LINUX_EROFS : result;
    }
    case GUEST_FSYNC: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        return fd ? windows_host_file_sync(*fd) : -LINUX_EBADF;
    }
    case GUEST_FLOCK: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        return fd ? windows_host_file_flock(*fd, (unsigned)args[1]) : -LINUX_EBADF;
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
        if (windows_rootfs_is_file(*fd)) {
            unsigned flags = windows_rootfs_get_flags(*fd);
            if (args[1] == 3) return flags;
            return args[1] == 4 && (flags & KOPEN_PATH) ? -LINUX_EBADF : -LINUX_EINVAL;
        }
        if (args[1] == 3) return stream_flags(*fd);
        if (args[1] == 4) return stream_set_flags(*fd, args[2]);
        return -22;
    }
    case GUEST_IOCTL: {
        const GuestFdResource *fd = guest_fd_get(&worker.files, (int)(uint32_t)args[0]);
        if (!fd) return -LINUX_EBADF;
        if (windows_events_is_virtual(*fd))
            return windows_kernel_fd_ioctl(&worker.image.memory, *fd, (uint32_t)args[1], args[2]);
        if (args[1] != 0x5421 || windows_rootfs_is_file(*fd)) return -LINUX_ENOTTY;
        int setting;
        if (!mapped(args[2], sizeof(setting), GUEST_READ)) return -LINUX_EFAULT;
        memcpy(&setting, (const void *)(uintptr_t)args[2], sizeof(setting));
        if (guest_socket_resource(*fd)) return guest_socket_fcntl(*fd, 4, setting ? GUEST_EVENT_NONBLOCK : 0);
        return stream_set_flags(*fd, setting ? GUEST_EVENT_NONBLOCK : 0);
    }
    case GUEST_PIPE: return guest_pipe(args);
    case GUEST_TIMERFD_CREATE: return kernel_timerfd_create(&worker.files, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET: return windows_timerfd_settime_guest(&worker.files, &worker.image.memory, args);
    case GUEST_TIMERFD_GET: return windows_timerfd_gettime_guest(&worker.files, &worker.image.memory, args);
    case GUEST_POLL_NOW: return poll_now(args[0], args[1]);
    case GUEST_GETCWD: {
        char scratch[EXEC_PATH_MAX];
        const char *dir;
        int error = logical_host_path(worker.cwd[0] ? worker.cwd : "/", scratch, &dir);
        if (error) return error;
        size_t len = strlen(dir) + 1;
        if (args[1] < len) return -LINUX_ERANGE;
        if (!mapped(args[0], len, GUEST_WRITE)) return -LINUX_EFAULT;
        memcpy((void *)(uintptr_t)args[0], dir, len);
        return (int64_t)len;
    }
    case GUEST_GETPPID:
#ifdef VMIA_EMBED_ALPINE
        if (worker.parent_pid) return worker.parent_pid;
#endif
        return 1;
    case GUEST_GETPID: return GetCurrentProcessId();
    case GUEST_GETTID: return active->tid;
    case GUEST_EXECVE: return exec_guest(args);
    case GUEST_ARCH_PRCTL: return arch_prctl(args[0], args[1]);
    case GUEST_CLONE_THREAD:
#ifdef VMIA_EMBED_ALPINE
        if (worker.desktop_home && args[0] == 17) return desktop_fork(args);
#endif
        return clone_thread(args);
#ifdef VMIA_EMBED_ALPINE
    case GUEST_FORK: return desktop_fork(args);
    case GUEST_WAIT: return worker.desktop_home ? desktop_wait(args) : -LINUX_ENOSYS;
#endif
    case GUEST_FUTEX: return futex_guest(args);
    case GUEST_MMAP: return mmap_guest(args);
    case GUEST_MPROTECT:
#ifdef ELF_RUNTIME_X86_SHADOW
        x86_shadow_invalidate_range(args[0], args[1]);
#endif
        return windows_mprotect(&worker.image.memory, args[0], args[1], args[2]);
    case GUEST_MUNMAP: return unmap_guest(args[0], args[1]);
    case GUEST_MREMAP: {
        uint64_t mask = worker.image.memory.page_size - 1;
        uint64_t a_old = args[1] <= SIZE_MAX - mask ? ((args[1] + mask) & ~mask) : args[1];
        if (a_old && kernel_futex_has_waiter_in_range(&worker.futex, args[0], a_old))
            return -LINUX_EBUSY;
#ifdef ELF_RUNTIME_X86_SHADOW
        if (args[1]) x86_shadow_invalidate_range(args[0], args[1]);
#endif
        return windows_mremap(&worker.image.memory, &worker.image.allocations, args);
    }
    case GUEST_BRK: return worker.image.brk;
    case GUEST_GETRANDOM: return guest_random(args);
    case GUEST_MADVISE:
#ifdef ELF_RUNTIME_X86_SHADOW
        if (args[2] == 4) x86_shadow_invalidate_range(args[0], args[1]);
#endif
        return windows_madvise(&worker.image.memory, args[0], args[1], args[2]);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(&worker.image.memory, op, args, windows_sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(args[0]);
    case GUEST_CLOCK_NANOSLEEP: return args[0] > 1 || args[1] ? -38 : guest_nanosleep(args[2]);
    case GUEST_SIGACTION: return guest_sigaction(args);
    case GUEST_SIGMASK: return signal_mask(args);
    case GUEST_SIGNALFD:
        return kernel_signalfd_op(&worker.files, &worker.sigstate,
                                  (int)(int32_t)args[0], args[1], (unsigned)args[2]);
    case GUEST_KILL: {
        int32_t target = (int32_t)args[0];
        int32_t sig = (int32_t)args[1];
        int kind = (int)args[2];
        if (sig < 0 || sig > 64) return -LINUX_EINVAL;
        DWORD self = GetCurrentProcessId();
        if (target == 0 || (DWORD)target == self || (kind == 1 && (uint32_t)target == active->tid)) {
            if (!sig) return 0;
            return kernel_signal_queue(&worker.sigstate, sig, (uint32_t)self, GUEST_DEFAULT_UID,
                                       kind ? LINUX_SI_TKILL : LINUX_SI_USER);
        }
        return -LINUX_ESRCH;
    }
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

static _Noreturn void exit_guest_process(unsigned status) {
#ifdef VMIA_EMBED_ALPINE
    AcquireSRWLockExclusive(&worker.fd_lock);
    windows_unix_close_pairs(&worker.files);
    ReleaseSRWLockExclusive(&worker.fd_lock);
#endif
    dump_shadow_stats_if_enabled();
    ExitProcess(status);
}

static void exit_guest_thread(unsigned status) {
    WindowsThread *thread = active;
    AcquireSRWLockShared(&worker.memory_lock);
    if (thread->clear_tid && mapped((uintptr_t)thread->clear_tid, sizeof(*thread->clear_tid), GUEST_WRITE)) {
        __atomic_store_n(thread->clear_tid, 0, __ATOMIC_RELEASE);
        kernel_futex_wake(&worker.futex, (uintptr_t)thread->clear_tid, 1, 0, UINT32_MAX);
    }
    ReleaseSRWLockShared(&worker.memory_lock);
    if (!InterlockedDecrement(&worker.live_threads)) exit_guest_process(status);
    active = NULL;
    if (thread == &main_thread) {
        // The initial guest stack is mapped on this thread until the process ends.
        for (;;) Sleep(INFINITE);
    }
    free(thread);
    _endthreadex(status);
}

enum { FD_CALL = 1, PATH_CALL, PATH_WRITE };

static int fd_syscall(const GuestSyscall *call) {
    switch (call->number) {
    case 2: case 257:
        return call->args[call->number == 2 ? 1 : 2] & (KOPEN_CREAT | KOPEN_TRUNC) ? PATH_WRITE : PATH_CALL;
    case 82: case 83: case 84: case 86: case 87: case 88: case 258: case 263: case 264:
    case 265: case 266: case 280: case 316: return PATH_WRITE;
    case 4: case 6: case 21: case 59: case 79: case 80: case 81: case 89:
    case 137: case 217: case 262: case 267: case 269: case 332: case 439: return PATH_CALL;
    case 0: case 1: case 3: case 5: case 7: case 8: case 9:
    case 16: case 17: case 18: case 19: case 20: case 22: case 23: case 32: case 33: case 53:
    case 56: case 57: case 61:
    case 41: case 42: case 43: case 44: case 45: case 46: case 47: case 48: case 49: case 50:
    case 51: case 52: case 54: case 55:
    case 72: case 73: case 74: case 75: case 77: case 138:
    case 213: case 232: case 233:
    case 270: case 271: case 281: case 282:
    case 283: case 284: case 286: case 287: case 288: case 289: case 290: case 291: case 292: case 293:
        return FD_CALL;
    default: return 0;
    }
}

static GuestSyscallResult dispatch_guest_call(const GuestSyscall *call, int file_scope) {
    if (file_scope < PATH_CALL) return linux_x86_64_syscall(&worker.image.memory, &windows_host, call);
    int writing = file_scope == PATH_WRITE;
    int error = windows_host_namespace_begin(&worker.host_mount, writing);
    if (error) return (GuestSyscallResult){.value = error};
    error = windows_host_namespace_begin(&worker.package_mount, writing);
    GuestSyscallResult result = {.value = error};
    if (!error) {
        result = linux_x86_64_syscall(&worker.image.memory, &windows_host, call);
        windows_host_namespace_end(&worker.package_mount, writing);
    }
    windows_host_namespace_end(&worker.host_mount, writing);
    return result;
}

#ifdef ELF_RUNTIME_X86_SHADOW
static int unmap_exits_thread(const GuestSyscall *call, uint64_t rsp, uint64_t rip) {
    // musl's __unmapself issues exit(0) without touching the unmapped stack.
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x05};
    size_t mask = worker.image.memory.page_size - 1;
    size_t size = (call->args[1] + mask) & ~mask;
    return rsp - call->args[0] < size && mapped(rip, sizeof(tail), GUEST_READ | GUEST_EXEC) &&
           !memcmp((const void *)(uintptr_t)rip, tail, sizeof(tail));
}

uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    state->saved_rip = next_rip;
    GuestSyscall call = {
        .number = state->saved_rax,
        .args = {state->saved_rdi, state->saved_rsi, state->saved_rdx,
                 state->saved_r10, state->saved_r8, state->saved_r9},
    };
    int memory_write = call.number == 9 || call.number == 10 || call.number == 11 ||
                       call.number == 25 || call.number == 28 || call.number == 59;
#ifdef VMIA_EMBED_ALPINE
    if (worker.desktop_home && (call.number == 57 || (call.number == 56 && call.args[0] == 17))) memory_write = 1;
#endif
    int futex = call.number == 202;
    if (memory_write) AcquireSRWLockExclusive(&worker.memory_lock);
    else if (!futex) AcquireSRWLockShared(&worker.memory_lock);
    int lock = fd_syscall(&call);
    if (lock) AcquireSRWLockExclusive(&worker.fd_lock);
    GuestSyscallResult result = dispatch_guest_call(&call, lock);
    if (call.number == 11 && result.value == 0 && unmap_exits_thread(&call, state->saved_rsp, state->saved_rip))
        result.exited = GUEST_EXIT_THREAD;
    if (worker.trace) {
        const char *origin = guest_vdso_trap(worker.image.vdso, GUEST_X86_64, next_rip - 2) ? " [vDSO]" : "";
        fprintf(stderr, "linux syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld%s\n",
                (unsigned long long)call.number, (unsigned long long)call.args[0],
                (unsigned long long)call.args[1], (unsigned long long)call.args[2],
                (unsigned long long)call.args[3], (unsigned long long)call.args[4],
                (unsigned long long)call.args[5], (long long)result.value, origin);
    }
    if (lock) ReleaseSRWLockExclusive(&worker.fd_lock);
    if (memory_write) ReleaseSRWLockExclusive(&worker.memory_lock);
    else if (!futex) ReleaseSRWLockShared(&worker.memory_lock);
    if (result.exited == GUEST_EXIT_PROCESS) exit_guest_process((UINT)result.value);
    if (result.exited == GUEST_EXIT_THREAD) exit_guest_thread((UINT)result.value);
    if (!(call.number == 59 && result.value == 0))
        state->saved_rax = (uint64_t)result.value;
    return x86_shadow_lookup_or_translate(state->saved_rip);
}
#else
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
                       call.number == 25 || call.number == 28 || call.number == 59;
    int futex = call.number == 202;
    if (memory_write) AcquireSRWLockExclusive(&worker.memory_lock);
    else if (!futex) AcquireSRWLockShared(&worker.memory_lock);
    int lock = fd_syscall(&call);
    if (lock) AcquireSRWLockExclusive(&worker.fd_lock);
    GuestSyscallResult result = dispatch_guest_call(&call, lock);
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
    if (result.exited == GUEST_EXIT_PROCESS) exit_guest_process((UINT)result.value);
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
#endif

static int start_guest(const ElfImage *image, GuestAddress entry, GuestAddress interpreter_base,
                       size_t argc, char **argv) {
    _Alignas(16) unsigned char guest_stack[GUEST_STACK_BYTES];
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    // Both stacks are in the Windows thread's reserved stack. Exception dispatch
    // uses guest RSP before the handler can switch to an ordinary Win64 frame.
    GuestMemory *memory = &worker.image.memory;
    memory->stack = (GuestRegion){.start = {(uintptr_t)guest_stack}, .size = sizeof(guest_stack),
                                 .permissions = GUEST_READ | GUEST_WRITE};
#ifdef VMIA_EMBED_ALPINE
    if (worker.desktop_home) {
        void *stack = windows_allocate_guest(GUEST_STACK_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!stack) return reject("cannot allocate a forkable guest stack");
        memory->stack.start.value = (uintptr_t)stack;
    }
#endif
    active = &main_thread;
    active->tid = GetCurrentProcessId();
    worker.next_tid = (LONG)active->tid;
    worker.live_threads = 1;
    set_dispatch_stack(active, dispatch_stack + sizeof(dispatch_stack));
    unsigned char random[16];
    if (BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return reject("cannot generate ELF auxiliary random bytes");
    GuestAddress sp;
    char *environment[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", NULL};
    size_t envc = interpreter_base.value ? 2 : 0;
#ifdef VMIA_EMBED_ALPINE
    char timezone[VMIA_TIMEZONE_SIZE + sizeof("TZ=")];
    if (worker.desktop_home) {
        int configured_timezone = guest_timezone_environment(timezone);
        if (configured_timezone < 0) return reject("VMIA_TZ is too long");
        if (configured_timezone) environment[envc++] = timezone;
    }
#endif
    if (guest_initial_stack(image, memory->stack, (void *)(uintptr_t)memory->stack.start.value, memory->page_size,
                            interpreter_base, worker.image.vdso, 0, random, argv[0], argc, argv, envc, environment, &sp))
        return reject("guest arguments exceed stack capacity");
#ifdef VMIA_EMBED_ALPINE
    if (worker.desktop_home && publish_desktop_process()) return reject("cannot register desktop process");
#endif
#ifdef ELF_RUNTIME_X86_SHADOW
    if (x86_shadow_init(&worker.image.memory, &worker.memory_lock, worker.trace))
        return reject("cannot initialize x86-64 shadow engine");
    if (!AddVectoredExceptionHandler(1, x86_shadow_handle_veh))
        return reject("cannot register shadow write-watch handler");
    set_entry_state(&active->shadow, entry, sp);
    active->running = 1;
    uintptr_t shadow_pc = x86_shadow_lookup_or_translate(entry.value);
    x86_64_shadow_enter_asm(&active->shadow, shadow_pc);
    return reject("guest context did not take control");
#else
    if (!AddVectoredExceptionHandler(1, handle_trap)) return reject("cannot register guest exception handler");
    RtlCaptureContext(&worker.initial);
    set_entry_context(&active->saved, entry, sp);
    active->running = 1;
    RtlRestoreContext(&active->saved, NULL);
    return reject("guest context did not take control");
#endif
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

static int64_t win_vfs_pid(void) { return (int64_t)GetCurrentProcessId(); }
static int64_t win_vfs_ppid(void) {
#ifdef VMIA_EMBED_ALPINE
    if (worker.parent_pid) return worker.parent_pid;
#endif
    return 1;
}

static int win_proc_sample(int32_t pid, KernelProcSample *sample) {
    if (pid != win_vfs_pid()) return ESRCH;
    int error = windows_sample_current_process(sample);
    if (!error) sample->threads = (uint32_t)InterlockedCompareExchange(&worker.live_threads, 0, 0);
    return error;
}

static int win_proc_error(int error) {
    switch (error) {
    case 0: return 0;
    case ESRCH: return -LINUX_ESRCH;
    case ENOMEM: return -LINUX_ENOMEM;
    case EINVAL: return -LINUX_EINVAL;
    default: return -LINUX_EIO;
    }
}

static int win_proc_task(int32_t pid, KernelProcTask *task) {
#ifdef VMIA_EMBED_ALPINE
    if (worker.desktop_home) {
        if (pid == (int32_t)win_vfs_pid()) (void)publish_desktop_process();
        return windows_desktop_proc_task(&worker.desktop_session, worker.jobs.proc_boot_epoch_ns, pid, task);
    }
#endif
    // A Windows worker contains one guest process and all of its guest threads.
    if (pid != win_vfs_pid()) return -LINUX_ESRCH;
    KernelProcIdentity identity;
    kernel_vfs_proc_identity(&worker.vfs, mm_mapped_bytes(&worker.image.memory), &identity);
    int error = guest_jobs_proc_identity(&worker.jobs, pid, &identity, 0);
    if (!error) error = guest_jobs_proc_task(&worker.jobs, pid, win_proc_sample, task);
    return win_proc_error(error);
}

static int win_proc_summary(KernelProcSummary *summary, int32_t **pids) {
    MEMORYSTATUSEX memory = {.dwLength = sizeof(memory)};
    DWORD cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!GlobalMemoryStatusEx(&memory) || !cpus) return -LINUX_EIO;
    *summary = (KernelProcSummary){
        .boot_epoch_ns = worker.jobs.proc_boot_epoch_ns,
        .elapsed_ns = kernel_clock_monotonic_ns() - worker.proc_started_ns,
        .memory_capacity_bytes = memory.ullTotalPhys,
        .cpus = cpus,
    };
#ifdef VMIA_EMBED_ALPINE
    if (worker.desktop_home) {
        (void)publish_desktop_process();
        return windows_desktop_proc_summary(&worker.desktop_session, summary, pids);
    }
#endif
    int error = guest_jobs_proc_summary(&worker.jobs, win_proc_sample, summary, pids);
    return win_proc_error(error);
}

static int initialize_guest_runtime(const wchar_t *desktop_home) {
#ifdef ELF_RUNTIME_ENGINE_TEST
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif
    if (desktop_home && _putenv("ELFRUN_FAKEROOT=1")) return reject("cannot set the desktop guest user");
    wchar_t trace_buf[128];
    DWORD trace_len = GetEnvironmentVariableW(L"ELFRUN_TRACE", trace_buf, 128);
    worker.trace = trace_len == 1 && trace_buf[0] == L'1';
    worker.stats = GetEnvironmentVariableW(L"ELFRUN_STATS", NULL, 0) != 0;
    kernel_futex_init(&worker.futex);
    kernel_signal_state_init(&worker.sigstate);
    strcpy(worker.cwd, "/");
    kernel_vfs_init(&worker.vfs, GUEST_X86_64,
                    KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV | KERNEL_VFS_MOUNT_SYS |
                    KERNEL_VFS_MOUNT_TMP | KERNEL_VFS_ETC_FALLBACK,
                    &worker.image.memory, &worker.files,
                    windows_get_random, win_vfs_pid, win_vfs_ppid);
    worker.proc_started_ns = kernel_clock_monotonic_ns();
    worker.jobs.proc_boot_epoch_ns = kernel_clock_realtime_ns();
    if (guest_jobs_start(&worker.jobs, (int32_t)win_vfs_pid(), 0))
        return reject("cannot register the guest process");
    worker.vfs.proc_summary = win_proc_summary;
    if (vmia_dns_port()) {
        worker.vfs.strict_dns = 1;
        worker.vfs.resolv_conf = VMIA_DNS_RESOLV_CONF;
    }
    worker.vfs.reopen_host_fd = reopen_memfd;
    worker.vfs.describe_host_fd = windows_memfd_describe;
    worker.vfs.proc_task = win_proc_task;
    if (desktop_home) {
        if (windows_host_mount_init(&worker.host_mount, "/root", desktop_home, 0) != 1)
            return reject("cannot open persistent /root");
        strcpy(worker.cwd, "/root");
#ifdef VMIA_EMBED_ALPINE
        worker.desktop_home = desktop_home;
        worker.rootfs_exec = ROOTFS_EXEC_DESKTOP;
        if (!worker.vfs.strict_dns) {
            windows_desktop_resolv_conf(worker.resolv_conf, sizeof(worker.resolv_conf));
            if (worker.resolv_conf[0]) worker.vfs.resolv_conf = worker.resolv_conf;
        }
        const wchar_t *separator = wcsrchr(desktop_home, L'\\');
        if (!separator) return reject("invalid desktop state path");
        size_t prefix = (size_t)(separator - desktop_home) + 1;
        static const wchar_t package_suffix[] = L"packages", whiteout_suffix[] = L"whiteouts", links_suffix[] = L"links";
        wchar_t package_path[WIN_PATH_LIMIT];
        if (prefix + sizeof(whiteout_suffix) / sizeof(whiteout_suffix[0]) > WIN_PATH_LIMIT)
            return reject("desktop package state path is too long");
        memcpy(package_path, desktop_home, prefix * sizeof(wchar_t));
        memcpy(package_path + prefix, package_suffix, sizeof(package_suffix));
        if ((!CreateDirectoryW(package_path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) ||
            windows_host_mount_init(&worker.package_mount, "/", package_path, 0) != 1)
            return reject("cannot open persistent desktop package state");
        memcpy(package_path + prefix, whiteout_suffix, sizeof(whiteout_suffix));
        int fresh = CreateDirectoryW(package_path, NULL);
        if ((!fresh && GetLastError() != ERROR_ALREADY_EXISTS) ||
            windows_host_mount_init(&worker.whiteout_mount, "/", package_path, 0) != 1 ||
            windows_host_mount_marker_index(&worker.whiteout_mount, L".index-v1", fresh, &worker.whiteout_index))
            return reject("cannot open persistent desktop deletion state");
        worker.whiteouts = (KernelWhiteouts){.context = &worker.whiteout_mount, .access = windows_whiteout_access,
                                             .filter = windows_whiteout_filter};
        worker.vfs.whiteouts = &worker.whiteouts;
        windows_rootfs_set_whiteouts(worker.whiteouts);
        memcpy(package_path + prefix, links_suffix, sizeof(links_suffix));
        fresh = CreateDirectoryW(package_path, NULL);
        WindowsHostMount links;
        if ((!fresh && GetLastError() != ERROR_ALREADY_EXISTS) ||
            windows_host_mount_init(&links, "/", package_path, 0) != 1)
            return reject("cannot open persistent link state");
        int link_error = windows_host_mount_marker_index(&links, L".names-v1", fresh, &worker.link_index);
        windows_host_mount_close(&links);
        if (link_error) return reject("cannot open link index");
        worker.host_mount.guest_links = worker.package_mount.guest_links = 1;
        if (windows_host_mount_enable_namespace(&worker.host_mount) ||
            windows_host_mount_enable_namespace(&worker.package_mount))
            return reject("cannot open persistent directory-entry state");
        windows_memory_use_fork_layout();
#endif
    } else {
        (void)windows_host_mount_init_env(&worker.host_mount);
    }
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    worker.image.memory.page_size = system.dwPageSize;
    if (worker.image.memory.page_size != 4096) return reject("x86-64 worker requires 4 KiB native pages");
    return 0;
}

#ifdef VMIA_EMBED_ALPINE
int windows_run_fork_child(HANDLE mapping, HANDLE ready) {
    const ForkSnapshot *snapshot = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapping);
    MEMORY_BASIC_INFORMATION view;
    if (!snapshot || !VirtualQuery(snapshot, &view, sizeof(view)) || view.RegionSize < sizeof(*snapshot))
        return reject("cannot read desktop fork snapshot");
    size_t room = view.RegionSize - sizeof(*snapshot);
    if (snapshot->reservation_count > room / sizeof(WindowsForkRange) || snapshot->reservation_count < 2 ||
        snapshot->image_count > snapshot->reservation_count - 2 ||
        snapshot->image_count > sizeof(worker.image.mapped) / sizeof(worker.image.mapped[0]))
        return reject("invalid desktop fork reservations");
    room -= snapshot->reservation_count * sizeof(WindowsForkRange);
    if (snapshot->region_count > room / sizeof(GuestRegion) || snapshot->cmdline_len > sizeof(snapshot->cmdline) ||
        snapshot->home[WIN_PATH_LIMIT - 1] || snapshot->cwd[EXEC_PATH_MAX - 1])
        return reject("invalid desktop fork metadata");
    room -= snapshot->region_count * sizeof(GuestRegion);
    if (snapshot->fd_data_bytes > room) return reject("invalid desktop fork descriptor metadata");
    room -= snapshot->fd_data_bytes;
    if (snapshot->page_bytes > room || snapshot->length != view.RegionSize - (room - snapshot->page_bytes))
        return reject("truncated desktop fork memory");
    wchar_t *home = _wcsdup(snapshot->home);
    if (!home) return reject("cannot preserve persistent home on fork");
    worker.parent_pid = snapshot->parent;
    vmia_dns_set_port(snapshot->dns_port);
    if (snapshot->proxy_url[sizeof(snapshot->proxy_url) - 1] ||
        vmia_egress_configure(*snapshot->proxy_url ? snapshot->proxy_url : NULL))
        return reject("invalid proxy in desktop fork snapshot");
    if (initialize_guest_runtime(home) || windows_rootfs_init_embedded())
        return reject("cannot initialize desktop fork child");
    if (!snapshot->session_mapping || !snapshot->session_mutex ||
        windows_desktop_session_open(&worker.desktop_session, snapshot->session_mapping, snapshot->session_mutex))
        return reject("cannot attach to desktop session");

    const WindowsForkRange *ranges = (const void *)(snapshot + 1);
    const GuestRegion *regions = (const void *)(ranges + snapshot->reservation_count);
    const char *fd_data = (const void *)(regions + snapshot->region_count);
    const unsigned char *pages = (const void *)(fd_data + snapshot->fd_data_bytes);
    WindowsImage *image = &worker.image;
    for (size_t i = 0; i < snapshot->reservation_count; ++i)
        if (windows_fork_reserve(ranges[i], regions, snapshot->region_count))
            return reject("cannot reserve inherited guest memory");
    if (windows_fork_memory_restore(pages, snapshot->page_bytes, ranges, snapshot->reservation_count))
        return reject("cannot restore inherited guest memory");
    image->memory.stack = (GuestRegion){.start = {ranges[0].address}, .size = ranges[0].size,
                                        .permissions = GUEST_READ | GUEST_WRITE};
    image->vdso.value = ranges[1].address;
    image->brk = snapshot->brk;
    size_t region_bytes = snapshot->region_count * sizeof(*regions);
    image->memory.regions = malloc(region_bytes);
    if (!image->memory.regions) return reject("cannot allocate inherited guest regions");
    memcpy(image->memory.regions, regions, region_bytes);
    image->memory.region_count = snapshot->region_count;
    image->memory.region_capacity = snapshot->region_count;
    for (size_t i = 0; i < snapshot->image_count; ++i)
        image->mapped[image->mapped_count++] = (MappedElf){.base = (void *)ranges[i + 2].address, .size = ranges[i + 2].size};
    for (size_t i = 2 + snapshot->image_count; i < snapshot->reservation_count; ++i) {
        WindowsAllocation *allocation = malloc(sizeof(*allocation));
        if (!allocation) return reject("cannot allocate inherited mapping records");
        *allocation = (WindowsAllocation){.base = ranges[i].address, .size = ranges[i].size, .next = image->allocations,
            .view = (void *)ranges[i].view, .section = ranges[i].section, .view_offset = ranges[i].view_offset,
            .view_size = ranges[i].view_size, .view_access = ranges[i].view_access};
        image->allocations = allocation;
    }

    guest_fd_table_init(&worker.files);
    windows_events_init(&worker.files, &worker.fd_lock, &worker.memory_lock);
    windows_unix_escrow_restore(snapshot->unix_escrow);
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        ForkFd saved = snapshot->fds[fd];
        if (saved.packed_alias) {
            if (saved.packed_alias < 1 || saved.packed_alias > fd || !snapshot->fds[saved.packed_alias - 1].packed)
                return reject("invalid inherited Alpine descriptor alias");
            GuestFileDescription *description = guest_fd_file(&worker.files, saved.packed_alias - 1);
            if (guest_fd_install_description(&worker.files, fd, description, saved.fd_flags) < 0)
                return reject("cannot restore inherited Alpine descriptor alias");
            continue;
        }
        if (!saved.handle && !saved.packed && !saved.socket && !saved.unix_pair && !saved.device) continue;
        const char *path = NULL;
        size_t bytes = 0;
        if (saved.data_offset) {
            size_t offset = saved.data_offset - 1;
            if (offset >= snapshot->fd_data_bytes) return reject("invalid inherited descriptor offset");
            path = fd_data + offset;
            bytes = snapshot->fd_data_bytes - offset;
            if (!saved.socket && !saved.unix_pair && !memchr(path, 0, bytes))
                return reject("invalid inherited descriptor path");
        }
        GuestFdResource resource;
        int error;
        if (saved.unix_pair) {
            WindowsUnixPairState state;
            if (bytes < sizeof(state)) return reject("truncated inherited Unix socket state");
            memcpy(&state, path, sizeof(state));
            error = windows_unix_pair_restore(&state, &resource);
        } else if (saved.socket) {
            if (bytes < guest_socket_fork_bytes()) return reject("truncated inherited socket state");
            error = guest_socket_fork_restore(path, &resource);
        } else if (saved.device) {
            if (!path) return reject("missing inherited device path");
            error = kernel_vfs_device_resource(&worker.vfs, path, saved.open_flags, &resource);
        } else if (saved.packed) {
            if (!path) return reject("missing inherited Alpine descriptor path");
            error = windows_rootfs_restore_resource(path, saved.open_flags, saved.packed_position, &resource);
        } else if (saved.stream) {
            error = stream_resource(saved.handle, saved.open_flags, 0, &resource);
        } else if (saved.memfd_anchor) {
            if (!path) return reject("missing inherited memfd name");
            error = windows_memfd_import(saved.handle, saved.memfd_anchor, saved.open_flags, path, &resource);
        } else {
            error = windows_host_file_import(saved.handle, saved.open_flags, saved.guest_links, &resource);
            if (!error && path) {
                WindowsHostMount *mount = guest_host_mount(path);
                const int merge = mount == &worker.package_mount;
                char scratch[EXEC_PATH_MAX];
                const char *logical;
                error = logical_host_path(path, scratch, &logical);
                if (!error) error = windows_host_set_directory_path(resource, mount, path, logical, merge);
                if (error) resource.ops->close(resource.metadata);
            }
        }
        if (!error && saved.shared_flags) {
            error = windows_host_file_attach_flags(resource, saved.shared_flags);
            if (error) resource.ops->close(resource.metadata);
        }
        if (error || guest_fd_install(&worker.files, fd, resource, saved.fd_flags) < 0) {
            windows_unix_close_pairs(&worker.files);
            return reject("cannot restore inherited descriptor");
        }
    }
    strcpy(worker.cwd, snapshot->cwd);
    memcpy(worker.vfs.exe_path, snapshot->exe_path, sizeof(worker.vfs.exe_path));
    memcpy(worker.vfs.cmdline, snapshot->cmdline, sizeof(worker.vfs.cmdline));
    worker.vfs.cmdline_len = snapshot->cmdline_len;
    memcpy(worker.sigactions, snapshot->sigactions, sizeof(worker.sigactions));
    worker.jobs.proc_boot_epoch_ns = snapshot->proc_boot_epoch_ns;
    worker.proc_started_ns = snapshot->proc_started_ns;
    active = &main_thread;
    active->tid = GetCurrentProcessId();
    worker.next_tid = (LONG)active->tid;
    worker.live_threads = 1;
    active->signal_mask = snapshot->signal_mask;
    active->shadow = snapshot->registers;
    active->fs_base = active->shadow.fs_base;
    active->shadow.table_base = (uintptr_t)x86_shadow_table;
    UnmapViewOfFile(snapshot);

    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    set_dispatch_stack(active, dispatch_stack + sizeof(dispatch_stack));
    if (x86_shadow_init(&image->memory, &worker.memory_lock, worker.trace) ||
        !AddVectoredExceptionHandler(1, x86_shadow_handle_veh)) return reject("cannot resume forked guest");
    active->running = 1;
    uintptr_t pc = x86_shadow_lookup_or_translate(active->shadow.saved_rip);
    if (publish_desktop_process()) return reject("cannot register forked desktop process");
    if (!SetEvent(ready)) return reject("cannot report desktop fork readiness");
    CloseHandle(ready);
    x86_64_shadow_enter_asm(&active->shadow, pc);
}
#endif

int windows_run_elf(HANDLE input, HANDLE interpreter, const wchar_t *interpreter_path,
                    HANDLE replacement, const wchar_t *replacement_path,
                    HANDLE rootfs, const wchar_t *desktop_home, size_t argc, wchar_t **arguments) {
    if (!argc) return reject("worker requires a guest program");
    if (desktop_home && vmia_dns_use_port(getenv(VMIA_DNS_PORT_ENV))) return reject("invalid strict DNS endpoint");
    if (desktop_home && vmia_egress_configure(getenv(VMIA_PROXY_WORKER_ENV))) return reject("invalid instance proxy");
    int initialized = initialize_guest_runtime(desktop_home);
    if (initialized) return initialized;
#ifdef VMIA_EMBED_ALPINE
    if (desktop_home && windows_desktop_session_open(&worker.desktop_session, NULL, NULL))
        return reject("cannot create desktop process session");
#endif
    char **argv = calloc(argc, sizeof(*argv));
    if (!argv) return reject("cannot allocate guest argument table");
    for (size_t index = 0; index < argc; ++index) {
        argv[index] = utf8(arguments[index]);
        if (!argv[index]) return reject("cannot convert guest argument to UTF-8");
    }
    const char *program = argv[0];
    if (rootfs != INVALID_HANDLE_VALUE) {
        int error = windows_rootfs_init(rootfs);
        CloseHandle(rootfs);
        if (error) return reject("invalid read-only Linux rootfs pack");
#if defined(ELF_RUNTIME_ENGINE_TEST) && defined(ELF_RUNTIME_X86_SHADOW)
        worker.rootfs_exec = ROOTFS_EXEC_PACK;
#endif
    }
    ElfImage image = {0};
    int error;
    char resolved_path[EXEC_PATH_MAX];
#ifdef VMIA_EMBED_ALPINE
    int embedded = input == INVALID_HANDLE_VALUE;
    char embedded_path[EXEC_PATH_MAX];
    if (embedded) {
        if (windows_rootfs_init_embedded()) return reject("invalid embedded Alpine rootfs");
        if (desktop_program(argv[0], embedded_path)) return reject("program is missing from embedded Alpine");
        if (resolve_guest_links("/", embedded_path, 0, resolved_path, sizeof(resolved_path), NULL))
            return reject("cannot resolve program from embedded Alpine");
        program = resolved_path;
        error = load_rootfs_image(program, &worker.image, &image, NULL);
        if (error) return reject("cannot load program from embedded Alpine");
    } else
#endif
    {
        if (rootfs != INVALID_HANDLE_VALUE && program[0] == '/' &&
            !resolve_guest_links("/", program, 0, resolved_path, sizeof(resolved_path), NULL))
            program = resolved_path;
        error = load_image(input, &worker.image, &image, NULL);
        CloseHandle(input);
    }
    if (error) return reject("cannot load ELF from the x86-64 rewrite profiles");
    GuestAddress entry = image.entry, interpreter_base = {0};
    if (image.interpreter) {
        ElfImage loader = {0};
#ifdef VMIA_EMBED_ALPINE
        if (embedded) {
            error = load_rootfs_image(image.interpreter, &worker.image, &loader, &interpreter_base);
        } else
#endif
        {
            char *path = interpreter != INVALID_HANDLE_VALUE ? utf8(interpreter_path) : NULL;
            int matches = path && !strcmp(image.interpreter, path);
            free(path);
            if (!matches) return reject("ELF PT_INTERP has no matching read-only handle");
            error = load_image(interpreter, &worker.image, &loader, &interpreter_base);
            CloseHandle(interpreter);
        }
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
    if (initialize_streams()) return reject("cannot duplicate worker standard streams");
    kernel_vfs_set_process_info(&worker.vfs, program, argc, argv);
    return start_guest(&image, entry, interpreter_base, argc, argv);
}
