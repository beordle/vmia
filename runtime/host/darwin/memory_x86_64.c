#include "memory_x86_64.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>

#include "darwin_file.h"
#include "host/posix/errno_map.h"
#include "core/task/task.h"

static int protection(unsigned access) {
    return (access & GUEST_READ ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

// Darwin's private file views stop seeing writes through a shared view as soon as they
// are mapped. Linux uses the file's live pages until the private view writes to a page.
// Keep those pages mapped shared with a read-only maximum, then detach on first write.
static int native_region(uint64_t start, uint64_t *end, vm_region_submap_info_data_64_t *info) {
    mach_vm_address_t address = start;
    mach_vm_size_t size = 0;
    natural_t depth = 0;
    kern_return_t result;
    do {
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        result = mach_vm_region_recurse(mach_task_self(), &address, &size, &depth,
                                       (vm_region_recurse_info_t)info, &count);
        if (result != KERN_SUCCESS || address > start || size <= start - address) return 0;
        ++depth;
    } while (info->is_submap);
    *end = address + size;
    return 1;
}

static int private_file(const GuestMemory *memory, uint64_t address, unsigned access) {
    size_t index;
    if (!mm_find_region(memory, address, &index)) return 0;
    unsigned permissions = memory->regions[index].permissions;
    return !(permissions & (GUEST_ANONYMOUS | GUEST_SHARED)) && (permissions & access) == access;
}

static pthread_mutex_t copy_lock = PTHREAD_MUTEX_INITIALIZER;

DarwinPrivateFault darwin_x86_private_write_fault(KernelTask *task, uint64_t address) {
    if (!task || task->block_depth) return DARWIN_PRIVATE_UNHANDLED;
    const GuestMemory *memory = task->process->memory;
    DarwinPrivateFault fault = DARWIN_PRIVATE_UNHANDLED;
    if (private_file(memory, address, GUEST_WRITE)) {
        size_t size = memory->page_size;
        uint64_t page = address & ~(uint64_t)(size - 1);
        pthread_mutex_lock(&copy_lock);
        vm_region_submap_info_data_64_t info;
        uint64_t end;
        if (native_region(page, &end, &info)) {
            if (info.max_protection == VM_PROT_READ) {
                kern_return_t result = mach_vm_inherit(mach_task_self(), page, size, VM_INHERIT_COPY);
                if (result == KERN_SUCCESS) {
                    result = mach_vm_protect(mach_task_self(), page, size, FALSE,
                                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
                    if (result != KERN_SUCCESS)
                        mach_vm_inherit(mach_task_self(), page, size, VM_INHERIT_SHARE);
                }
                if (result == KERN_SUCCESS) fault = DARWIN_PRIVATE_COPIED;
            } else if (info.max_protection == (VM_PROT_READ | VM_PROT_WRITE) &&
                       (info.protection & VM_PROT_WRITE)) {
                // A concurrent fault may already have detached the page.
                fault = DARWIN_PRIVATE_ALREADY_WRITABLE;
            }
        }
        pthread_mutex_unlock(&copy_lock);
    }
    return fault;
}

int darwin_x86_watch_protect(uint64_t page, size_t size, int writable) {
    vm_region_submap_info_data_64_t info;
    uint64_t end;
    if (writable && native_region(page, &end, &info) && info.max_protection == VM_PROT_READ)
        return 0; // A write to a live private file page still needs to detach it.
    return mprotect((void *)(uintptr_t)page, size, PROT_READ | (writable ? PROT_WRITE : 0));
}

// ---- The host's side of core/mm/mm.h: guest mappings are host mappings at the same addresses -------
//
// The space follows core's layout (core/mm/mm.h), as the Linux and Windows workers' do, so that a
// snapshot restores here what they took and they what this worker took: guest memory goes in the
// arena, which is the guest's alone; below it and above it the host shares the window (dyld,
// Rosetta's runtime, the worker's heap and stacks: MmSpace.shared_high, shared_low), where core
// claims each piece the guest has nothing in before it replaces anything, and unmaps only the guest's
// own mappings. What is left here are the three primitives: a mapping that replaces nothing, one
// that replaces what the guest had, and an unmap.

// [start, start + size) taken for the guest without replacing anything: -LINUX_EEXIST where anything,
// the host's or the guest's, is mapped there.
static int claim(uint64_t start, uint64_t size) {
    mach_vm_address_t address = start;
    kern_return_t status = mach_vm_allocate(mach_task_self(), &address, size, VM_FLAGS_FIXED);
    if (status == KERN_SUCCESS && address == start) return 0;
    if (status == KERN_SUCCESS) mach_vm_deallocate(mach_task_self(), address, size);
    return status == KERN_NO_SPACE || status == KERN_SUCCESS ? -LINUX_EEXIST : -LINUX_ENOMEM;
}

static int map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
               const MmSource *source, uint64_t offset) {
    if (start < space->low || start >= space->high || size > space->high - start) return -LINUX_ENOMEM;
    if (offset > INT64_MAX) return -LINUX_EOVERFLOW;
    int claimed = !(flags & MM_REPLACE);
    if (claimed) {
        int error = claim(start, size);
        if (error) return error;
    }
    int live_file = source && !(flags & MM_SHARED);
    int map_flags = MAP_FIXED | (flags & MM_SHARED || live_file ? MAP_SHARED : MAP_PRIVATE) |
                    (source ? 0 : MAP_ANON);
    int prot = protection(access);
    if (live_file && (prot & PROT_WRITE)) prot = PROT_READ;
    void *mapped = mmap((void *)(uintptr_t)start, size, prot, map_flags,
                        source ? (int)source->host_file : -1, (off_t)offset);
    if (mapped == MAP_FAILED) {
        int error = -linux_errno_from_posix(errno);
        if (claimed) mach_vm_deallocate(mach_task_self(), start, size);
        return error;
    }
    if (live_file && mach_vm_protect(mach_task_self(), start, size, TRUE, VM_PROT_READ) != KERN_SUCCESS) {
        munmap(mapped, size);
        return -LINUX_ENOMEM;
    }
    return 0;
}

// core passes only what is the guest's (core/mm/mm.c, unmap_guest).
static int unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space;
    return munmap((void *)(uintptr_t)start, size) ? -linux_errno_from_posix(errno) : 0;
}

static int protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    int prot = protection(access);
    if (!(prot & PROT_WRITE))
        return mprotect((void *)(uintptr_t)start, size, prot) ? -linux_errno_from_posix(errno) : 0;
    uint64_t end = start + size;
    while (start < end) {
        vm_region_submap_info_data_64_t info;
        uint64_t limit;
        if (!native_region(start, &limit, &info)) return -LINUX_ENOMEM;
        if (limit > end) limit = end;
        int native = info.max_protection == VM_PROT_READ && private_file(space->memory, start, 0)
                     ? PROT_READ : prot;
        if (mprotect((void *)(uintptr_t)start, limit - start, native))
            return -linux_errno_from_posix(errno);
        start = limit;
    }
    return 0;
}

static int advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    static const int hints[] = {MADV_NORMAL, MADV_RANDOM, MADV_SEQUENTIAL, MADV_WILLNEED};
    if (advice < sizeof(hints) / sizeof(*hints))
        return madvise((void *)(uintptr_t)start, size, hints[advice]) ? -linux_errno_from_posix(errno) : 0;

    enum { DONTNEED = 4, FREE = 8, DONTNEED_LOCKED = 24 };
    if (advice != DONTNEED && advice != FREE && advice != DONTNEED_LOCKED) return -LINUX_EINVAL;
    uint64_t end = start + size;
    while (start < end) {
        size_t index;
        if (!mm_find_region(space->memory, start, &index)) return -LINUX_ENOMEM;
        GuestRegion region = space->memory->regions[index];
        uint64_t limit = region.start.value + region.size;
        uint64_t length = (end < limit ? end : limit) - start;
        if ((region.permissions & (GUEST_ANONYMOUS | GUEST_SHARED)) == GUEST_ANONYMOUS) {
            // Darwin's MADV_DONTNEED is a paging hint. Linux requires zeroes for private anonymous memory.
            int error = map(space, start, length, mm_host_access(region.permissions), MM_REPLACE, NULL, 0);
            if (error) return error;
        } else {
            if (!(region.permissions & GUEST_SHARED) || advice == FREE) return -LINUX_EINVAL;
            if (madvise((void *)(uintptr_t)start, length, MADV_DONTNEED)) return -linux_errno_from_posix(errno);
        }
        start += length;
    }
    return 0;
}

static const MmHost darwin_host = {.map = map, .unmap = unmap, .protect = protect, .advise = advise};

// The lowest guest address, as Linux's usual vm.mmap_min_addr (the Linux worker's too).
#define GUEST_LOW UINT64_C(0x10000)

// Discover the translated task's shared region to keep fixed-address allocation probes
// within the virtual address space available to the guest.
static uint64_t guest_address_limit(void) {
    const uint64_t canonical_end = UINT64_C(1) << 47;
    mach_vm_address_t cursor = UINT64_C(0x7f0000000000);
    while (cursor < canonical_end) {
        mach_vm_address_t start = cursor;
        mach_vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &start, &size, &depth,
                                    (vm_region_recurse_info_t)&info, &count) != KERN_SUCCESS ||
            start >= canonical_end || !size)
            break;
        if (info.is_submap) return start;
        cursor = start + size;
    }
    return canonical_end;
}

int darwin_x86_memory_init(DarwinX86Memory *address_space, GuestMemory *memory) {
    uint64_t high = guest_address_limit();
    if (high <= MM_ARENA_END) return -LINUX_ENOMEM;
    *address_space = (DarwinX86Memory){
        .space = {.memory = memory, .low = GUEST_LOW, .high = high, .shared_high = MM_ARENA,
                  .shared_low = MM_ARENA_END, .map_32bit_limit = UINT64_C(0x80000000), .host = &darwin_host,
                  .context = address_space},
    };
    return 0;
}

void darwin_x86_memory_destroy(DarwinX86Memory *address_space) {
    GuestMemory *memory = address_space->space.memory;
    if (!memory) return;
    for (size_t i = 0; i < memory->region_count; ++i)
        munmap((void *)(uintptr_t)memory->regions[i].start.value, memory->regions[i].size);
    if (memory->stack.size) munmap((void *)(uintptr_t)memory->stack.start.value, memory->stack.size);
    free(memory->regions);
    *memory = (GuestMemory){.page_size = memory->page_size, .objects = memory->objects};
    *address_space = (DarwinX86Memory){0};
}

int64_t darwin_x86_memory_map_stack(DarwinX86Memory *address_space, uint64_t size) {
    const MmSpace *space = &address_space->space;
    const unsigned permissions = GUEST_READ | GUEST_WRITE;
    int64_t address = mm_place(space, 0, size, permissions, 0);
    if (address < 0) return address;
    // GuestMemory keeps the stack apart from the region list.
    int error = mm_record_unmap(space->memory, (uint64_t)address, size);
    if (error) {
        munmap((void *)(uintptr_t)address, size);
        return error;
    }
    space->memory->stack = (GuestRegion){.start = {(uint64_t)address}, .size = size, .permissions = permissions};
    return address;
}

static int64_t map_guest(const MmSpace *space, const GuestFdTable *files, const uint64_t given[6]) {
    // The object's offset may be another than the file's (KernelFileOps.memory_object).
    uint64_t args[6] = {given[0], given[1], given[2], given[3], given[4], given[5]};
    if (args[3] & LINUX_MAP_ANONYMOUS) return mm_map(space, args, NULL);
    const GuestFdResource *resource = guest_fd_get(files, (int)(uint32_t)args[4]);
    if (!resource) return -LINUX_EBADF;
    int fd = darwin_file_mappable(resource);
    // A file whose bytes are a host memory object (a perf event's ring) maps the object.
    if (fd < 0 && resource->ops && resource->ops->memory_object) {
        int64_t handle;
        uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
        uint64_t capacity, identity;
        int error = resource->ops->memory_object(resource->metadata, end, &args[5], &handle, &capacity, &identity);
        if (error) return error;
        fd = (int)handle;
    }
    if (fd < 0) return -LINUX_ENODEV;
    MmSource source = {.host_file = fd};
    return mm_map(space, args, &source);
}

int darwin_x86_mmap_noreplace_collision(const DarwinX86Memory *address_space, const uint64_t args[6]) {
    return mm_mmap_noreplace_collision(&address_space->space, args);
}

int64_t darwin_x86_memory_call(DarwinX86Memory *address_space, const GuestFdTable *files,
                              GuestOperation op, const uint64_t args[6]) {
    const MmSpace *space = &address_space->space;
    switch (op) {
    case GUEST_MMAP:
#ifdef VMIA_X86_COMPAT_UNICORN
        // A 64-bit loader can use an unconstrained anonymous allocation to reserve a
        // 32-bit image. Prefer guest addresses representable by either execution mode.
        if (!args[0] && (args[3] & LINUX_MAP_ANONYMOUS) && !(args[3] & (0x10 | LINUX_MAP_FIXED_NOREPLACE))) {
            uint64_t low_args[6] = {args[0], args[1], args[2], args[3] | 0x40 /* MAP_32BIT */, args[4], args[5]};
            int64_t result = map_guest(space, files, low_args);
            if (result != -LINUX_ENOMEM) return result;
        }
#endif
        return map_guest(space, files, args);
    case GUEST_MUNMAP: return mm_unmap(space, args[0], args[1]);
    case GUEST_MPROTECT: return mm_protect(space, args[0], args[1], args[2]);
    case GUEST_MREMAP: return mm_remap(space, args);
    case GUEST_MSYNC: return mm_sync(space, args[0], args[1], args[2]);
    case GUEST_MADVISE: return mm_advise(space, args[0], args[1], args[2]);
    case GUEST_MINCORE: return mm_mincore(space, args[0], args[1], args[2]);
    case GUEST_BRK: return (int64_t)mm_brk(space, address_space->brk_start, &address_space->brk, args[0]);
    default: return -LINUX_ENOSYS;
    }
}
