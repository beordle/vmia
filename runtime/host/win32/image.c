#include "image.h"
#include "host_file.h"
#include "memory.h"
#include "window_memory.h"
#include "../../abi/cpu_model.h"
#include "host/win32/errno_map.h"
#include "core/task/exec_hooks.h"
#include "../../core/fs/imagefs.h"
#include "core/fd/sys_file.h"
#include "core/fs/tmpfs.h"
#include "core/mm/mm.h"
#include "core/task/sys_exec.h"
#include "core/task/sys_signal.h"
#include "core/task/vdso.h"
#include "core/task/clock.h"
#include "core/task/image.h"

#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- ELF images ---------------------------------------------------------------------------------

int windows_image_reserve(WindowsImage *image, size_t count) {
    if (count <= image->mapped_capacity) return 0;
    const size_t limit = SIZE_MAX / sizeof(*image->mapped);
    if (count > limit) return -LINUX_ENOMEM;
    size_t capacity = image->mapped_capacity ? image->mapped_capacity : 8;
    while (capacity < count) capacity = capacity > limit / 2 ? count : capacity * 2;
    WindowsMappedElf *mapped = realloc(image->mapped, capacity * sizeof(*mapped));
    if (!mapped) return -LINUX_ENOMEM;
    image->mapped = mapped;
    image->mapped_capacity = capacity;
    return 0;
}

const char *windows_image_set_abi(WindowsImage *image, const GuestAbi *abi) {
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    image->machine = abi->machine;
    image->memory.page_size = abi->page_size;
    return guest_abi_check_host_page(abi, system.dwPageSize);
}

DWORD windows_image_data_protection(unsigned permissions) {
    if (permissions & GUEST_WRITE) return PAGE_READWRITE;
    if (permissions & (GUEST_READ | GUEST_EXEC)) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

// Reserves the pages of `plan`, [low, low + size) in the file's terms: a fixed-address image at its
// own guest address, anything else where core/mm/mm.h's layout puts it (`hint`: MM_ARENA_PROGRAMS
// for the program, 0 for the rest). *placed is set when the host
// address is not the guest address (WindowsLoader.place_fixed).
static unsigned char *reserve_image(const WindowsLoader *loader, WindowsImage *image, const ElfImage *plan,
                                    uint64_t hint, uint64_t low, size_t size, unsigned char **placed) {
    *placed = NULL;
    if (!plan->fixed) return windows_guest_alloc(&image->memory, hint, size, MEM_RESERVE, PAGE_NOACCESS);
    unsigned char *host = loader->place_fixed
        ? loader->place_fixed(&image->memory, low, size)
        : VirtualAlloc((void *)(uintptr_t)low, size, MEM_RESERVE, PAGE_NOACCESS);
    if (host && (uintptr_t)host != low) {
        if (!loader->place_fixed) {
            VirtualFree(host, 0, MEM_RELEASE);
            return NULL;
        }
        *placed = host;
    }
    return host;
}

static void free_image_pages(unsigned char *host, size_t size, int placed) {
    if (placed) VirtualFree(host, size, MEM_DECOMMIT);
    else VirtualFree(host, 0, MEM_RELEASE);
}

// Maps fixed-address ELF file `data` into `image` (WindowsLoader.place_fixed): its segments get
// regions, its entry and program headers guest addresses, and *bias (when given) its load bias.
// 0 or a negative Linux errno.
static int map_fixed_elf(const WindowsLoader *loader, const unsigned char *data, ElfImage *plan, WindowsImage *image,
                         uint64_t hint, GuestAddress *bias) {
    size_t previous_count = image->memory.region_count;
    size_t total = previous_count + plan->region_count;
    GuestRegion *regions = guest_regions_reserve(&image->memory, total);
    if (!regions) return -LINUX_ENOMEM;
    image->memory.regions_indexed = 0;
    image->memory.regions = regions;
    GuestRegion *pages = regions + previous_count;
    uint64_t mask = image->memory.page_size - 1;
    uint64_t low = plan->regions[0].start.value & ~mask;
    uint64_t high = low;
    for (size_t i = 0; i < plan->region_count; ++i) {
        GuestRegion region = plan->regions[i];
        uint64_t start = region.start.value & ~mask;
        uint64_t end = region.start.value + region.size;
        if (start < high || end > UINT64_MAX - mask) return -LINUX_ENOEXEC;
        high = (end + mask) & ~mask;
        pages[i] = (GuestRegion){.start = {start}, .size = high - start, .permissions = region.permissions};
    }
    unsigned char *placed;
    unsigned char *host = reserve_image(loader, image, plan, hint, low, (size_t)(high - low), &placed);
    if (!host) return -LINUX_ENOMEM;
    uint64_t base = plan->fixed ? low : (uintptr_t)host;
    for (size_t i = 0; i < plan->region_count; ++i) {
        unsigned char *start = host + (pages[i].start.value - low);
        if (VirtualAlloc(start, (size_t)pages[i].size, MEM_COMMIT, PAGE_READWRITE) != start) goto failure;
        memcpy(host + (plan->regions[i].start.value - low), data + plan->file_segments[i].offset,
               (size_t)plan->file_segments[i].size);
    }
    for (size_t i = 0; i < plan->region_count; ++i) {
        unsigned char *start = host + (pages[i].start.value - low);
        DWORD previous;
        if (!VirtualProtect(start, (size_t)pages[i].size, windows_image_data_protection(pages[i].permissions), &previous))
            goto failure;
        pages[i].start.value = base + (pages[i].start.value - low);
    }
    image->mapped[image->mapped_count++] = (WindowsMappedElf){
        .base = (unsigned char *)(uintptr_t)base, .low = low, .size = (size_t)(high - low),
        .placed = placed,
    };
    image->memory.region_count = total;
    if (image->mapped_count == 1) image->brk = image->brk_start = base + (high - low);
    if (bias) bias->value = base - low;
    plan->entry.value = base + (plan->entry.value - low);
    plan->phdr.value = base + (plan->phdr.value - low);
    return 0;
failure:
    free_image_pages(host, (size_t)(high - low), placed != NULL);
    return -LINUX_ENOEXEC;
}

// Maps planned ELF file `file` into `image`, as core loads an image (core/task/image.h: the instance's
// copy of it where there is one): a fixed-address one at its own addresses, as on Linux, any other
// where core/mm/mm.h's layout puts it (`hint`). Only a worker whose guest addresses are not the
// host's (WindowsLoader.place_fixed) maps a fixed-address one apart, as map_fixed_elf does. Sets
// *bias (when given) to its load bias. 0 or a negative Linux errno.
//
// Every other image goes through the address space (MmSpace), as a snapshot's restore makes its
// memory again: mprotect, munmap and the snapshot see the same regions in a process that started
// here and in one restored from any host.
static int map_elf(const WindowsLoader *loader, const KernelImageFile *file, ElfImage *plan, WindowsImage *image,
                   uint64_t hint, GuestAddress *bias) {
    // Both placement paths append only after the mapping succeeds.
    int error = windows_image_reserve(image, image->mapped_count + 1);
    if (error) return error;
    // A guest window holds a fixed-address image at its own addresses (window_memory.h).
    if (plan->fixed && loader->place_fixed && !image->memory.window)
        return map_fixed_elf(loader, file->bytes->data, plan, image, hint, bias);
    uint64_t low, high;
    error = kernel_image_span(plan, image->memory.page_size, &low, &high);
    if (error) return error;
    uint64_t at = 0;
    if (!plan->fixed) {
        // Free address space where the layout puts it, which no other image of this process holds
        // (an execve builds the new image beside the old one), for core to place the image at.
        void *free_space = windows_guest_alloc(&image->memory, hint, (size_t)(high - low), MEM_RESERVE, PAGE_NOACCESS);
        if (!free_space) return -LINUX_ENOMEM;
        windows_guest_free(&image->memory, free_space, (size_t)(high - low));
        at = (uintptr_t)free_space;
    }
    MmSpace space = windows_memory_space(&image->memory, &image->allocations);
    int64_t moved = kernel_image_load(&space, loader->instance, file, plan, at, !plan->fixed);
    if (moved < 0) return (int)moved;
    uint64_t base = low + (uint64_t)moved;
    image->mapped[image->mapped_count++] = (WindowsMappedElf){
        .base = (unsigned char *)(uintptr_t)base, .low = low, .size = (size_t)(high - low), .allocated = 1,
    };
    // The heap starts past the image's last granule, which a view of the image owns whole
    // (host/win32/memory.h): Linux places the heap anywhere above the image too.
    if (image->mapped_count == 1)
        image->brk = image->brk_start = (base + (high - low) + MM_GRANULE - 1) & ~(uint64_t)(MM_GRANULE - 1);
    if (bias) bias->value = (uint64_t)moved;
    return 0;
}

// The program's vDSO; ARM's is its vectors page, no vDSO (image->vdso stays 0).
static int install_vdso(const WindowsLoader *loader, WindowsImage *image) {
    if (image->machine == GUEST_AARCH32)
        return kernel_image_map_vectors(windows_memory_space(&image->memory, &image->allocations));
    size_t page = image->memory.page_size;
    void *address = windows_guest_alloc(&image->memory, 0, page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!address) return -LINUX_ENOMEM;
    void *host = guest_memory_data(&image->memory, (uintptr_t)address);
    DWORD previous;
    if (guest_vdso_build(host, page, image->machine, loader->vdso_trap)) {
        windows_guest_free(&image->memory, address, page);
        return -LINUX_EACCES;
    }
    if (loader->prepare_vdso) loader->prepare_vdso(host, page);
    if (!VirtualProtect(host, page, PAGE_READONLY, &previous)) {
        windows_guest_free(&image->memory, address, page);
        return -LINUX_EACCES;
    }
    size_t count = image->memory.region_count;
    GuestRegion *regions = guest_regions_reserve(&image->memory, count + 1);
    if (!regions) {
        windows_guest_free(&image->memory, address, page);
        return -LINUX_ENOMEM;
    }
    image->vdso = (GuestAddress){(uintptr_t)address};
    regions[count] = (GuestRegion){.start = image->vdso, .size = page, .permissions = GUEST_READ | GUEST_EXEC};
    image->memory.regions_indexed = 0;
    image->memory.regions = regions;
    image->memory.region_count = count + 1;
    return 0;
}

int windows_image_build(const WindowsLoader *loader, KernelProgram *program, WindowsImage *image,
                        unsigned char *stack, GuestAddress *entry, GuestAddress *sp) {
    const KernelExec *exec = &program->exec;
    // The program goes where the layout puts programs (core/mm/mm.h), its interpreter anywhere.
    KernelImageFile program_file = kernel_program_image(program);
    int error = map_elf(loader, &program_file, &program->image, image, MM_ARENA_PROGRAMS, NULL);
    GuestAddress interpreter_base = {0};
    *entry = program->image.entry;
    if (!error && program->image.interpreter) {
        KernelImageFile interpreter_file = kernel_program_interpreter_image(program);
        error = map_elf(loader, &interpreter_file, &program->interpreter, image, 0, &interpreter_base);
        *entry = program->interpreter.entry;
    }
    if (!error) error = install_vdso(loader, image);
    unsigned char random[16];
    if (!error && BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        error = -LINUX_EIO;
    // The guest is shown the CPU the worker chose, else its architecture's default baseline
    // (abi/cpu_model.h).
    GuestCpuModel cpu;
    GuestCpuAux cpu_aux;
    const GuestCpuAux *aux = &cpu_aux;
    if (loader->cpu) cpu = *loader->cpu;
    else if (guest_cpu_model_default(image->machine, &cpu)) aux = NULL;
    if (aux) guest_cpu_auxv(&cpu, &cpu_aux);
    if (!error && guest_initial_stack(&program->image, &image->memory, stack,
                                      interpreter_base, image->vdso, aux, random, exec->path, exec->argc,
                                      exec->argv, exec->envc, exec->envp, sp))
        error = -LINUX_E2BIG;
    return error;
}

int windows_image_exec_build(const WindowsLoader *loader, KernelProgram *program, const WindowsImage *current,
                             WindowsImage *candidate, GuestAddress *entry, GuestAddress *sp) {
    const GuestMemory *memory = &current->memory;
    *candidate = (WindowsImage){.machine = current->machine, .memory = {
        .objects = memory->objects, .page_size = memory->page_size, .stack = memory->stack,
        .fixed_start = memory->fixed_start, .fixed_end = memory->fixed_end, .fixed_backing = memory->fixed_backing,
        .window = memory->window,
    }};
    unsigned char *stack = calloc(1, (size_t)memory->stack.size);
    int error = stack ? windows_image_build(loader, program, candidate, stack, entry, sp) : -LINUX_ENOMEM;
    if (error) windows_image_release(candidate);
    else guest_memory_write(memory, memory->stack.start.value, stack, (size_t)memory->stack.size);
    free(stack);
    return error;
}

// Whether the fixed-address `plan` has a page in a granule that [start, start + size) touches.
static int plan_overlaps(const ElfImage *plan, uint64_t start, uint64_t size) {
    enum { GRANULE = 64 * 1024 };
    if (!plan->fixed || !size) return 0;
    uint64_t low = start & ~(uint64_t)(GRANULE - 1);
    uint64_t high = (start + size + GRANULE - 1) & ~(uint64_t)(GRANULE - 1);
    for (size_t i = 0; i < plan->region_count; ++i) {
        uint64_t begin = plan->regions[i].start.value, end = begin + plan->regions[i].size;
        if (begin < high && end > low) return 1;
    }
    return 0;
}

int windows_image_exec_overlaps(const KernelProgram *program, const WindowsImage *current) {
    const GuestMemory *memory = &current->memory;
    const ElfImage *plans[2] = {&program->image, program->image.interpreter ? &program->interpreter : NULL};
    for (size_t p = 0; p < 2 && plans[p]; ++p) {
        // The stack stays (windows_image_exec_clear): a program that needs its addresses cannot be
        // built either way, and its execve fails as it did.
        if (plan_overlaps(plans[p], memory->stack.start.value, memory->stack.size)) return 0;
    }
    for (size_t p = 0; p < 2 && plans[p]; ++p) {
        for (size_t index = 0; index < memory->region_count; ++index)
            if (plan_overlaps(plans[p], guest_region_at(memory, index)->start.value, guest_region_at(memory, index)->size)) return 1;
    }
    return 0;
}

void windows_image_exec_clear(WindowsImage *image) {
    const GuestMemory *memory = &image->memory;
    WindowsImage cleared = {.machine = image->machine, .memory = {
        .objects = memory->objects, .page_size = memory->page_size, .stack = memory->stack,
        .fixed_start = memory->fixed_start, .fixed_end = memory->fixed_end, .fixed_backing = memory->fixed_backing,
        .window = memory->window,
    }};
    windows_image_release(image);
    *image = cleared;
}

void windows_image_exec_commit(WindowsImage *image, WindowsImage *candidate, KernelProgram *program,
                               KernelProgram *next, KernelBuiltinMounts *vfs) {
    // The engine's hooks are the process's, whichever program it runs (core/task/exec_hooks.h).
    candidate->memory.exec = image->memory.exec;
    candidate->memory.exec_backend = image->memory.exec_backend;
    windows_image_release(image);
    *image = *candidate;
    kernel_program_release(program);
    *program = *next;
    *next = (KernelProgram){0};
    if (vfs) kernel_program_show(vfs, program);
}

void windows_image_release(WindowsImage *image) {
    windows_release_allocations(&image->memory, image->allocations);
    if (image->vdso.value)
        windows_guest_free(&image->memory, (void *)(uintptr_t)image->vdso.value, image->memory.page_size);
    for (size_t index = 0; index < image->mapped_count; ++index) {
        WindowsMappedElf *elf = &image->mapped[index];
        if (!elf->allocated) free_image_pages(elf->placed ? elf->placed : elf->base, elf->size, elf->placed != NULL);
        elf_plan_destroy(&elf->segments);
    }
    free(image->mapped);
    kernel_objects_forget(&image->memory);
    mm_regions_release(&image->memory);
}

// ---- File mappings ------------------------------------------------------------------------------

static unsigned linux_protection(unsigned permissions) {
    return (permissions & GUEST_READ ? 1 : 0) | (permissions & GUEST_WRITE ? 2 : 0) |
           (permissions & GUEST_EXEC ? 4 : 0);
}

enum { MAP_FILE_PRIVATE = 0x02, MAP_FILE_FIXED = 0x12, MAP_BSS_FIXED = 0x32 };

// What a private file mapping copies from: an image file's own bytes (core/fs/imagefs.h), else a
// copy read with pread, in `owned`.
typedef struct {
    GuestFileDescription *identity;
    const unsigned char *bytes;
    size_t size;
    void *owned;
    KernelFileBytes loaded; // `bytes` with the file's stat before they were read (core/task/image.h)
} FileContents;

static int file_contents(GuestFdTable *files, int fd, FileContents *out) {
    *out = (FileContents){0};
    const GuestFdResource *file = guest_fd_get(files, fd);
    if (!file) return -LINUX_EBADF;
    out->identity = guest_fd_file(files, fd);
    KernelStat status;
    int64_t read_ns = kernel_clock_realtime_ns();
    int stated = file->ops && file->ops->stat && !file->ops->stat(file->metadata, &status);
    const void *bytes;
    if (!kernel_imagefs_contents(file, &bytes, &out->size)) {
        out->bytes = bytes;
        out->loaded = (KernelFileBytes){.data = bytes, .size = out->size, .status = stated ? status : (KernelStat){0},
                                        .read_ns = read_ns};
        return 0;
    }
    if (!stated || !file->ops->pread) return -LINUX_ENODEV;
    if ((status.mode & 0170000) != 0100000) return -LINUX_ENODEV;
    unsigned char *copy = malloc(status.size ? (size_t)status.size : 1);
    if (!copy) return -LINUX_ENOMEM;
    size_t done = 0;
    while (done < (size_t)status.size) {
        int64_t count = file->ops->pread(file->metadata, copy + done, (size_t)status.size - done, (int64_t)done);
        if (count < 0) {
            free(copy);
            return (int)count;
        }
        if (!count) break;
        done += (size_t)count;
    }
    *out = (FileContents){.identity = out->identity, .bytes = copy, .size = done, .owned = copy,
                          .loaded = {.data = copy, .size = done, .status = status, .read_ns = read_ns}};
    return 0;
}

// A whole library for a MAP_PRIVATE mapping of its file at offset 0 that spans its image: its
// base, or 0 when the mapping is not one, for a copy.
static int64_t map_library(const WindowsLoader *loader, WindowsImage *image, const uint64_t args[6],
                           const FileContents *file, uint64_t size) {
    uint64_t mask = image->memory.page_size - 1;
    if (args[0] || args[5] || file->size < 4 || memcmp(file->bytes, "\177ELF", 4)) return 0;
    ElfImage plan;
    if (elf_plan_library(file->bytes, file->size, image->machine, &plan)) return 0;
    GuestRegion first = plan.regions[0], last = plan.regions[plan.region_count - 1];
    uint64_t high = last.start.value + last.size;
    if (plan.region_count >= 64 || first.start.value || plan.file_segments[0].offset ||
        args[2] != linux_protection(first.permissions) || high > UINT64_MAX - mask ||
        size != ((high + mask) & ~mask)) {
        elf_plan_destroy(&plan);
        return 0;
    }
    KernelImageFile image_file = {.bytes = &file->loaded, .file = file->identity};
    int result = map_elf(loader, &image_file, &plan, image, 0, NULL);
    if (result) {
        elf_plan_destroy(&plan);
        return result;
    }
    WindowsMappedElf *library = &image->mapped[image->mapped_count - 1];
    library->file = file->identity;
    library->segments = plan;
    return (uintptr_t)library->base;
}

static int64_t map_file(const WindowsLoader *loader, WindowsImage *image, const uint64_t args[6],
                        const FileContents *file) {
    uint64_t flags = args[3];
    uint64_t mask = image->memory.page_size - 1;
    if (!args[1] || args[1] > SIZE_MAX - mask || (args[5] & mask)) return -LINUX_EINVAL;
    uint64_t size = (args[1] + mask) & ~mask;
    if (flags == MAP_FILE_PRIVATE) {
        // PROT_EXEC too: the first segment of a library linked without a read-only one is its code.
        if ((args[2] & ~UINT64_C(7)) || args[5] >= file->size) return -LINUX_EACCES;
        int64_t library = map_library(loader, image, args, file, size);
        if (library) return library;
        MmSource copy = {.host_file = -1, .contents = file->bytes, .length = file->size};
        return windows_mmap_file(&image->memory, &image->allocations, args, &copy);
    }
    for (size_t index = 0; index < image->mapped_count; ++index) {
        WindowsMappedElf *library = &image->mapped[index];
        uint64_t base = (uintptr_t)library->base;
        if (!library->file || args[0] - base >= library->size) continue;
        if (flags == MAP_FILE_FIXED && library->file != file->identity) break;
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
            if (flags == MAP_BSS_FIXED) {
                if (!(library->file_mapped & bit) || !(region.permissions & GUEST_WRITE)) continue;
                start = (region.start.value + contents.size + mask) & ~mask;
                offset = 0;
                done = &library->bss_mapped;
            }
            // A segment's file mapping spans its memory (musl's loader) or only its file bytes, with
            // the rest anonymous (glibc's: the bss mapping above).
            uint64_t file_end = (region.start.value + contents.size + mask) & ~mask;
            int spans = size == end - start || (flags == MAP_FILE_FIXED && size == file_end - start);
            if (!(*done & bit) && start < end && args[0] == base + start && spans && args[5] == offset) {
                *done |= bit;
                return args[0];
            }
        }
        break;
    }
    // Not what the library's loader maps next of the image that is there already: a mapping of its own.
    if (flags != MAP_BSS_FIXED) {
        MmSource copy = {.host_file = -1, .contents = file->bytes, .length = file->size};
        return windows_mmap_file(&image->memory, &image->allocations, args, &copy);
    }
    return windows_mmap(&image->memory, &image->allocations, args);
}

// A shared mapping of the file open as `fd` (host/win32/memory.h): a host file's own pages, the
// open's or the one that does its I/O (guest_resource_host_file: a FUSE passthrough's); the
// bytes of an image file, which never changes; nothing else (ENODEV), since a copy of a file that
// changes would not see the changes, nor make its own.
static int64_t map_memfd(void *context, const uint64_t args[6], const MmSource *source) {
    WindowsImage *image = context;
    return windows_mmap_file(&image->memory, &image->allocations, args, source);
}

static int64_t map_resource(WindowsImage *image, const GuestFdResource *file, const uint64_t args[6],
                            GuestMapping mapping) {
    MmFileMap call = {image, map_memfd, mapping};
    if (file->ops && file->ops->mmap) return file->ops->mmap(file->metadata, args, mm_map_backing, &call);
    if (kernel_tmpfs_is_memfd(file) || kernel_tmpfs_is_darwin_shm(file))
        return kernel_tmpfs_object_map(file, args, mm_map_backing, &call);
    const void *bytes;
    size_t size;
    if (!kernel_imagefs_contents(file, &bytes, &size)) {
        MmSource copy = {.host_file = -1, .contents = bytes, .length = size};
        return mm_map_backing(&call, args, &copy);
    }
    int open_flags = file->ops && file->ops->get_flags ? file->ops->get_flags(file->metadata) : 0;
    // A file whose bytes are a memory object (a tmpfs file): its section.
    if (file->ops && file->ops->memory_object && !(open_flags & KOPEN_PATH)) {
        if ((open_flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EACCES;
        uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
        MmSource object = {.writable = (open_flags & KOPEN_ACCMODE) == KOPEN_RDWR};
        uint64_t identity, at[6] = {args[0], args[1], args[2], args[3], args[4], args[5]};
        int error = file->ops->memory_object(file->metadata, end, &at[5], &object.host_file, &object.length, &identity);
        if (error) return error;
        object.object = kernel_object_tmpfs_key(identity);
        return mm_map_backing(&call, at, &object);
    }
    // The host file behind the open file: itself, or a FUSE passthrough open's backing file.
    const GuestFdResource *host = guest_resource_host_file(file);
    KernelStat status;
    void *handle = windows_file_handle(host);
    int flags = handle && file->ops->get_flags ? file->ops->get_flags(file->metadata) : 0;
    if (flags & KOPEN_PATH) return -LINUX_EBADF;
    if (!handle || host->ops->stat(host->metadata, &status) || (status.mode & 0170000) != 0100000)
        return -LINUX_ENODEV;
    // As Linux: the file must be open for reading, and for writing too to be written through.
    if ((flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EACCES;
    MmSource source = {.host_file = (int64_t)(uintptr_t)handle, .writable = (flags & KOPEN_ACCMODE) == KOPEN_RDWR,
                       .object = kernel_object_host_file_key(&status)};
    return mm_map_backing(&call, args, &source);
}

int64_t windows_image_map_shared(WindowsImage *image, const GuestFdResource *file, const uint64_t args[6]) {
    return map_resource(image, file, args, (GuestMapping){0});
}

static int in_mapped_elf(const WindowsImage *image, uint64_t address) {
    for (size_t index = 0; index < image->mapped_count; ++index) {
        const WindowsMappedElf *library = &image->mapped[index];
        uint64_t base = (uintptr_t)library->base;
        if (library->file && address - base < library->size) return 1;
    }
    return 0;
}

static int is_elf_file(const GuestFdResource *file) {
    const void *bytes;
    size_t size;
    if (!kernel_imagefs_contents(file, &bytes, &size))
        return size >= 4 && memcmp(bytes, "\177ELF", 4) == 0;
    if (!file->ops || !file->ops->pread) return 0;
    unsigned char magic[4];
    return file->ops->pread(file->metadata, magic, sizeof(magic), 0) == sizeof(magic) &&
           memcmp(magic, "\177ELF", 4) == 0;
}

int64_t windows_image_mmap(const WindowsLoader *loader, WindowsImage *image, GuestFdTable *files,
                           const uint64_t call[6]) {
    enum { MAP_TYPE = 0x0f, MAP_SHARED = 0x01, MAP_PRIVATE = 0x02, MAP_SHARED_VALIDATE = 0x03, MAP_ANONYMOUS = 0x20 };
    // Flags Linux ignores, which glibc's dynamic linker still passes (MAP_DENYWRITE) when it maps
    // a library.
    enum { MAP_DENYWRITE = 0x800, MAP_EXECUTABLE = 0x1000 };
    uint64_t args[6];
    memcpy(args, call, sizeof(args));
    args[3] &= ~(uint64_t)(MAP_DENYWRITE | MAP_EXECUTABLE);
    uint64_t flags = args[3];
    uint64_t type = flags & MAP_TYPE;
    if (!(flags & MAP_ANONYMOUS) && (type == MAP_SHARED || type == MAP_SHARED_VALIDATE)) {
        GuestFileDescription *file = guest_fd_file(files, (int)(uint32_t)args[4]);
        return file ? map_resource(image, guest_file_resource(file), args, mm_file_mapping(file, args[5])) : -LINUX_EBADF;
    }
    if (!(flags & MAP_ANONYMOUS) && type == MAP_PRIVATE) {
        GuestFileDescription *file = guest_fd_file(files, (int)(uint32_t)args[4]);
        const GuestFdResource *guest_file = guest_file_resource(file);
        if (!guest_file) return -LINUX_EBADF;
        int elf_segment = flags == MAP_FILE_FIXED && in_mapped_elf(image, args[0]);
        int elf_library = flags == MAP_FILE_PRIVATE && !args[0] && !args[5] && is_elf_file(guest_file);
        if (!elf_segment && !elf_library) {
            int64_t mapped = map_resource(image, guest_file, args, mm_file_mapping(file, args[5]));
            if (mapped >= 0 || (mapped != -LINUX_EINVAL && mapped != -LINUX_EEXIST && mapped != -LINUX_ENODEV) ||
                (flags != MAP_FILE_PRIVATE && flags != MAP_FILE_FIXED))
                return mapped;
        }
    }
    if (flags != MAP_FILE_PRIVATE && flags != MAP_FILE_FIXED && flags != MAP_BSS_FIXED) {
        return windows_mmap(&image->memory, &image->allocations, args);
    }
    FileContents file = {0};
    if (flags != MAP_BSS_FIXED) {
        int error = file_contents(files, (int)(uint32_t)args[4], &file);
        if (error) return error;
    }
    int64_t result = map_file(loader, image, args, &file);
    free(file.owned);
    return result;
}

// ---- The first program --------------------------------------------------------------------------

int windows_image_find_program(const WindowsWorkerOptions *options, KernelFiles *files, KernelProgram *program) {
    const WorkerStart *start = &options->start;
    if (start->cwd && kernel_files_chdir(files, start->cwd)) return -LINUX_ENOTDIR;
    return kernel_exec_search(files, start->argv.items[0], start->argv.count, (char *const *)start->argv.items,
                              start->env.count, (char *const *)start->env.items, &program->exec);
}

const char *windows_image_open_failure(int error, char buffer[48]) {
    switch (error) {
    case -LINUX_ENOENT: return "no such file in the guest";
    case -LINUX_ENOTDIR: return "not a directory of the guest";
    case -LINUX_EACCES: return "permission denied";
    case -LINUX_ENOEXEC: return "not a program the guest can run";
    case -LINUX_ELIBBAD: return "its interpreter is not one the guest can run";
    case -LINUX_ENOMEM: return "out of memory";
    }
    snprintf(buffer, 48, "Linux errno %d", -error);
    return buffer;
}
