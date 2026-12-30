#include "memory_x86_64.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "darwin_file.h"
#include "host/posix/errno_map.h"
#include "core/fs/imagefs.h"
#include "core/task/task.h"

// ---- The guest's low addresses -------------------------------------------------------------------
//
// An x86-64 guest has its addresses below 4 GiB: a fixed-address program (0x400000, or 0x1000000 as
// lld links one), MAP_32BIT, a snapshot's mappings. The x86_64 slice is laid out for it
// (tools/macho_low.py, refactor/06-hosts.md section 6.4.7): its page zero is one page, it is not
// position-independent (XNU extends a PIE executable's page zero by its slide, up to 256 MiB, and
// then nothing below the image could be mapped), its image is where a linker puts one, at 4 GiB, and
// a segment of its own, __VMIALOW, holds [0x10000, 4 GiB) from the moment the kernel loads it, before
// dyld, malloc or Rosetta place anything: what they place without an address goes above 4 GiB.
//
// Before main (a constructor, as rosetta_cpu.c's) the slice makes that segment the guest's
// reservation (no access, tagged DARWIN_X86_LOW_TAG), and every other range of
// [DARWIN_X86_LOW_START, DARWIN_X86_LOW_END) still free a reservation too (a vmia linked without the
// segment: the host's later placements then pass over the reservation, but what came before the
// constructor stays the host's; a guest mapping over any of it fails, and load_image says where the
// host's memory is).
//
// A guest mapping in the window replaces the reservation (darwin_x86_low_claim, then MAP_FIXED);
// one that goes becomes reservation again (darwin_x86_low_release), never a hole the host could take.
enum { DARWIN_X86_LOW_TAG = VM_MEMORY_APPLICATION_SPECIFIC_1 + 7 };
#define DARWIN_X86_LOW_START UINT64_C(0x10000)
#define DARWIN_X86_LOW_END UINT64_C(0x100000000)

// The host's region that holds `address`, or the first above it: 0 with [*start, *end) and its
// tag, -1 when there is none.
static int host_region(uint64_t address, uint64_t *start, uint64_t *end, unsigned *tag) {
    mach_vm_address_t at = address;
    mach_vm_size_t size = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&info, &count) !=
            KERN_SUCCESS || !size)
        return -1;
    *start = at;
    *end = at + size;
    *tag = info.user_tag;
    return 0;
}

static int reserve_free(uint64_t start, uint64_t end) {
    mach_vm_address_t address = start;
    return mach_vm_map(mach_task_self(), &address, end - start, 0, VM_FLAGS_FIXED | VM_MAKE_TAG(DARWIN_X86_LOW_TAG),
                       MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) == KERN_SUCCESS &&
                   address == start
               ? 0
               : -1;
}

// The segment tools/macho_low.py gives the main executable, where it was loaded, clipped to the
// window: [*start, *end), or 0 when the executable has none.
static int low_segment(uint64_t *start, uint64_t *end) {
    const struct mach_header_64 *header = (const struct mach_header_64 *)_dyld_get_image_header(0);
    if (!header || header->magic != MH_MAGIC_64) return 0;
    const unsigned char *command = (const unsigned char *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        const struct load_command *load = (const struct load_command *)command;
        if (load->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *)command;
            if (!strncmp(segment->segname, "__VMIALOW", sizeof(segment->segname))) {
                uint64_t slide = (uint64_t)_dyld_get_image_vmaddr_slide(0);
                *start = segment->vmaddr + slide;
                *end = *start + segment->vmsize;
                if (*start < DARWIN_X86_LOW_START) *start = DARWIN_X86_LOW_START;
                if (*end > DARWIN_X86_LOW_END) *end = DARWIN_X86_LOW_END;
                return *start < *end;
            }
        }
        command += load->cmdsize;
    }
    return 0;
}

__attribute__((constructor)) static void reserve_low_addresses(void) {
    uint64_t segment_start, segment_end;
    if (low_segment(&segment_start, &segment_end)) {
        // In one step, the segment's no-access memory for the reservation's: nothing else can be there.
        // If it cannot be replaced, it goes, and the loop below reserves the range.
        mach_vm_address_t address = segment_start;
        if (mach_vm_map(mach_task_self(), &address, segment_end - segment_start, 0,
                        VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE | VM_MAKE_TAG(DARWIN_X86_LOW_TAG), MEMORY_OBJECT_NULL, 0,
                        FALSE, VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) != KERN_SUCCESS)
            (void)mach_vm_deallocate(mach_task_self(), segment_start, segment_end - segment_start);
    }
    uint64_t at = DARWIN_X86_LOW_START;
    while (at < DARWIN_X86_LOW_END) {
        uint64_t start, end;
        unsigned tag;
        int found = host_region(at, &start, &end, &tag) == 0 && start < DARWIN_X86_LOW_END;
        uint64_t free_end = found ? start : DARWIN_X86_LOW_END;
        if (free_end > at) (void)reserve_free(at, free_end); // a range taken meanwhile stays the host's
        if (!found) break;
        at = end;
    }
}

int darwin_x86_low_claim(uint64_t start, uint64_t size) {
    uint64_t end = start + size;
    // First that nothing but the reservation is there, then the free ranges: a range another
    // thread takes in between fails the second pass.
    for (uint64_t at = start; at < end;) {
        uint64_t region_start, region_end;
        unsigned tag;
        if (host_region(at, &region_start, &region_end, &tag) || region_start >= end) break;
        if (tag != DARWIN_X86_LOW_TAG) return -LINUX_EEXIST;
        at = region_end;
    }
    for (uint64_t at = start; at < end;) {
        uint64_t region_start, region_end;
        unsigned tag;
        int found = host_region(at, &region_start, &region_end, &tag) == 0 && region_start < end;
        uint64_t free_end = found ? region_start : end;
        if (free_end > at && reserve_free(at, free_end)) {
            if (at > start) darwin_x86_low_release(start, at - start);
            return -LINUX_EEXIST;
        }
        if (!found) break;
        if (tag != DARWIN_X86_LOW_TAG) {
            if (region_start > start) darwin_x86_low_release(start, region_start - start);
            return -LINUX_EEXIST;
        }
        at = region_end;
    }
    return 0;
}

void darwin_x86_low_release(uint64_t start, uint64_t size) {
    uint64_t end = start + size;
    uint64_t low = start > DARWIN_X86_LOW_START ? start : DARWIN_X86_LOW_START;
    uint64_t high = end < DARWIN_X86_LOW_END ? end : DARWIN_X86_LOW_END;
    if (low >= high) {
        munmap((void *)(uintptr_t)start, size);
        return;
    }
    if (start < low) munmap((void *)(uintptr_t)start, low - start);
    if (end > high) munmap((void *)(uintptr_t)high, end - high);
    // In one step, so that no other thread's placement finds the range free in between.
    if (mmap((void *)(uintptr_t)low, high - low, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON,
             VM_MAKE_TAG(DARWIN_X86_LOW_TAG), 0) == MAP_FAILED)
        munmap((void *)(uintptr_t)low, high - low);
}

int darwin_x86_low_holder(uint64_t start, uint64_t size, uint64_t *holder_start, uint64_t *holder_end,
                          unsigned *tag) {
    uint64_t end = start + size;
    for (uint64_t at = start; at < end;) {
        if (host_region(at, holder_start, holder_end, tag) || *holder_start >= end) return -1;
        if (*tag != DARWIN_X86_LOW_TAG) return 0;
        at = *holder_end;
    }
    return -1;
}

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
    unsigned permissions = guest_region_at(memory, index)->permissions;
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

// A reservation may be reused by its guest, including holes left by munmap.
static int reserved(uint64_t start, uint64_t end, uint64_t low, uint64_t high) {
    if (end <= low || start >= high || low == high) return 0;
    return start >= low && end <= high ? 1 : -1;
}

// A fixed replacement can cover both guest mappings and holes. Reserve each hole without
// overwriting any host allocation before the single MAP_FIXED call touches existing mappings.
static int visit_holes(const GuestMemory *memory, uint64_t start, uint64_t end, int reserve,
                       uint64_t *stopped) {
    while (start < end) {
        size_t index;
        if (mm_find_region(memory, start, &index)) {
            GuestRegion region = *guest_region_at(memory, index);
            start = region.start.value + region.size;
            continue;
        }
        uint64_t next = end;
        GuestRegion after;
        if (mm_region_at_or_after(memory, start, &after) &&
            after.start.value > start && after.start.value < next)
            next = after.start.value;
        if (reserve) {
            if (darwin_x86_low_claim(start, next - start)) {
                *stopped = start;
                return -LINUX_EEXIST;
            }
        } else {
            darwin_x86_low_release(start, next - start);
        }
        start = next;
    }
    return 0;
}

static int map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
               const MmSource *source, uint64_t offset) {
    if (start < space->low || start >= space->high || size > space->high - start) return -LINUX_ENOMEM;
    if (offset > INT64_MAX) return -LINUX_EOVERFLOW;
    const DarwinX86Memory *address_space = space->context;
    uint64_t end = start + size;
    int fixed_range = reserved(start, end, address_space->fixed_start,
                               address_space->fixed_start + address_space->fixed_size);
    if (fixed_range < 0) return -LINUX_ENOMEM;
    int outside = !fixed_range;
    if (outside) {
        if (!(flags & MM_REPLACE) && !mm_range_free(space->memory, start, size)) return -LINUX_EEXIST;
        uint64_t stopped;
        int error = visit_holes(space->memory, start, end, 1, &stopped);
        if (error) {
            visit_holes(space->memory, start, stopped, 0, NULL);
            return error;
        }
    }
    if (source && source->contents) {
        int prot = protection(access);
        void *mapped = mmap((void *)(uintptr_t)start, size, PROT_READ | PROT_WRITE,
                            MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mapped == MAP_FAILED) {
            int error = -linux_errno_from_posix(errno);
            if (outside) visit_holes(space->memory, start, end, 0, NULL);
            return error;
        }
        if (offset < source->length) {
            size_t take = (size_t)(source->length - offset < size ? source->length - offset : size);
            memcpy(mapped, (const unsigned char *)source->contents + offset, take);
        }
        if (prot != (PROT_READ | PROT_WRITE) && mprotect(mapped, size, prot) != 0) {
            int error = -linux_errno_from_posix(errno);
            if (outside) visit_holes(space->memory, start, end, 0, NULL);
            else (void)mmap((void *)(uintptr_t)start, size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
            return error;
        }
        return 0;
    }
    int live_file = source && !(flags & MM_SHARED) && !address_space->loading_image;
    int map_flags = MAP_FIXED | (flags & MM_SHARED || live_file ? MAP_SHARED : MAP_PRIVATE) |
                    (source ? 0 : MAP_ANON);
    int prot = protection(access);
    if (live_file && (prot & PROT_WRITE)) prot = PROT_READ;
    void *mapped = mmap((void *)(uintptr_t)start, size, prot, map_flags,
                        source ? (int)source->host_file : -1, (off_t)offset);
    if (mapped == MAP_FAILED) {
        int error = -linux_errno_from_posix(errno);
        if (outside) visit_holes(space->memory, start, end, 0, NULL);
        return error;
    }
    if (live_file && mach_vm_protect(mach_task_self(), start, size, TRUE, VM_PROT_READ) != KERN_SUCCESS) {
        darwin_x86_low_release(start, size);
        return -LINUX_ENOMEM;
    }
    return 0;
}

static int unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    const DarwinX86Memory *address_space = space->context;
    uint64_t end = start + size;
    int fixed_range = reserved(start, end, address_space->fixed_start,
                               address_space->fixed_start + address_space->fixed_size);
    if (fixed_range < 0) return -LINUX_EINVAL;
    if (fixed_range) return map(space, start, size, 0, 0, NULL, 0);
    for (size_t i = 0; i < space->memory->region_count; ++i) {
        GuestRegion region = *guest_region_at(space->memory, i);
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end) break;
        if (high <= start) continue;
        if (low < start) low = start;
        if (high > end) high = end;
        darwin_x86_low_release(low, high - low);
    }
    GuestRegion stack = space->memory->stack;
    if (stack.size && start <= stack.start.value && end >= stack.start.value + stack.size)
        darwin_x86_low_release(stack.start.value - space->memory->page_size, stack.size + space->memory->page_size);
    return 0;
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
        GuestRegion region = *guest_region_at(space->memory, index);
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

static const MmHost darwin_host = {
    .map = map, .unmap = unmap, .protect = protect, .advise = advise, .file_granule = 4096,
};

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
    uint64_t limit = guest_address_limit();
    if (limit < MM_ARENA_END) return -LINUX_ENOMEM;
    *address_space = (DarwinX86Memory){
        .user_limit = limit,
        .space = {.memory = memory, .low = MM_ARENA, .high = MM_ARENA_END, .use_window_arena = 0,
                  .map_32bit_limit = UINT64_C(0x80000000), .host = &darwin_host, .context = address_space},
    };
    return 0;
}

void darwin_x86_memory_destroy(DarwinX86Memory *address_space) {
    const MmSpace *space = &address_space->space;
    GuestMemory *memory = space->memory;
    if (!memory) return;
    if (memory->stack.size) {
        uint64_t guard = memory->stack.start.value - memory->page_size;
        darwin_x86_low_release(guard, memory->stack.size + memory->page_size);
    }
    uint64_t fixed_start = address_space->fixed_start;
    uint64_t fixed_end = fixed_start + address_space->fixed_size;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = *guest_region_at(memory, i);
        uint64_t start = region.start.value, end = start + region.size;
        if (fixed_end > fixed_start && reserved(start, end, fixed_start, fixed_end)) {
            if (start < fixed_start) munmap((void *)(uintptr_t)start, fixed_start - start);
            start = fixed_end;
        }
        if (start < end) darwin_x86_low_release(start, end - start);
    }
    if (address_space->fixed_size)
        munmap((void *)(uintptr_t)address_space->fixed_start, address_space->fixed_size);
    mm_regions_release(memory);
    *memory = (GuestMemory){.page_size = memory->page_size};
    *address_space = (DarwinX86Memory){0};
}

static int64_t map_guest(const MmSpace *space, const GuestFdTable *files, const uint64_t args[6]) {
    if (args[3] & LINUX_MAP_ANONYMOUS) return mm_map(space, args, NULL);
    GuestFileDescription *file = guest_fd_file(files, (int)(uint32_t)args[4]);
    const GuestFdResource *resource = guest_file_resource(file);
    if (!resource) return -LINUX_EBADF;
    GuestMapping mapping = mm_file_mapping(file, args[5]);
    const void *pack_bytes;
    size_t pack_size;
    if (!kernel_imagefs_contents(resource, &pack_bytes, &pack_size)) {
        MmSource copy = {.mapping = mapping, .host_file = -1, .contents = pack_bytes, .length = pack_size};
        return mm_map(space, args, &copy);
    }
    if (kernel_imagefs_is_file(resource)) {
        unsigned char *slice = NULL;
        size_t slice_len = 0;
        int err = kernel_imagefs_read_slice(resource, args[5], (size_t)args[1], &slice, &slice_len);
        if (err) return err;
        uint64_t zero_off[6] = {args[0], args[1], args[2], args[3], args[4], 0};
        MmSource copy = {.mapping = mapping, .host_file = -1, .contents = slice, .length = slice_len};
        int64_t res = mm_map(space, zero_off, &copy);
        free(slice);
        return res;
    }
    int fd = darwin_file_mappable(resource);
    // A file whose bytes are a host memory object (a perf event's ring) maps the object.
    // Where the file's bytes are in the object: unchanged for most, one of several objects for some
    // devices (fd_table.h, memory_object).
    uint64_t at[6] = {args[0], args[1], args[2], args[3], args[4], args[5]};
    if (fd < 0 && resource->ops && resource->ops->memory_object) {
        int64_t handle;
        uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
        uint64_t capacity, identity;
        int error = resource->ops->memory_object(resource->metadata, end, &at[5], &handle, &capacity, &identity);
        if (error) return error;
        fd = (int)handle;
    }
    if (fd < 0) return -LINUX_ENODEV;
    MmSource source = {.mapping = mapping, .host_file = fd};
    return mm_map(space, at, &source);
}

static MmSpace guest_address_window(const DarwinX86Memory *address_space) {
    MmSpace full = address_space->space;
    full.low = UINT64_C(0x1000);
    full.high = address_space->user_limit;
    return full;
}

MmSpace darwin_x86_memory_view(const DarwinX86Memory *address_space) { return guest_address_window(address_space); }

int darwin_x86_mmap_noreplace_collision(const DarwinX86Memory *address_space, const uint64_t args[6]) {
    MmSpace full = guest_address_window(address_space);
    return mm_mmap_noreplace_collision(&full, args);
}

int64_t darwin_x86_map(DarwinX86Memory *address_space, const GuestFdTable *files, const uint64_t args[6]) {
    const MmSpace *space = &address_space->space;
    MmSpace full = guest_address_window(address_space);
    enum { MAP_FIXED_LINUX = 0x10, MAP_32BIT_LINUX = 0x40 };
    if (args[3] & (MAP_FIXED_LINUX | LINUX_MAP_FIXED_NOREPLACE)) return map_guest(&full, files, args);
    if (args[3] & MAP_32BIT_LINUX) {
        MmSpace low = full;
        low.low = UINT64_C(0x40000000);
        low.high = low.map_32bit_limit;
        return map_guest(&low, files, args);
    }
#ifdef VMIA_X86_COMPAT_UNICORN
    // A 64-bit loader can use an unconstrained anonymous allocation to reserve a
    // 32-bit image. Prefer guest addresses representable by either execution mode.
    if (!args[0] && (args[3] & LINUX_MAP_ANONYMOUS)) {
        MmSpace low = full;
        low.low = UINT64_C(0x10000000);
        low.high = low.map_32bit_limit;
        int64_t result = map_guest(&low, files, args);
        if (result != -LINUX_ENOMEM) return result;
    }
#endif
    return map_guest(space, files, args);
}

int64_t darwin_x86_map_aligned(DarwinX86Memory *address_space, const uint64_t args[6], uint64_t alignment) {
    if (!(args[3] & LINUX_MAP_ANONYMOUS)) return -LINUX_ENOSYS;
    const MmSpace *space = &address_space->space;
    MmSpace full = guest_address_window(address_space);
    enum { MAP_FIXED_LINUX = 0x10, MAP_32BIT_LINUX = 0x40 };
    if (args[3] & (MAP_FIXED_LINUX | LINUX_MAP_FIXED_NOREPLACE)) return mm_map_aligned(&full, args, NULL, alignment);
    if (args[3] & MAP_32BIT_LINUX) {
        MmSpace low = full;
        low.low = UINT64_C(0x40000000);
        low.high = low.map_32bit_limit;
        return mm_map_aligned(&low, args, NULL, alignment);
    }
#ifdef VMIA_X86_COMPAT_UNICORN
    if (!args[0]) {
        MmSpace low = full;
        low.low = UINT64_C(0x10000000);
        low.high = low.map_32bit_limit;
        int64_t result = mm_map_aligned(&low, args, NULL, alignment);
        if (result != -LINUX_ENOMEM) return result;
    }
#endif
    return mm_map_aligned(space, args, NULL, alignment);
}

int64_t darwin_x86_remap(DarwinX86Memory *address_space, const uint64_t args[6]) {
    MmSpace full = guest_address_window(address_space);
    enum { MREMAP_FIXED_LINUX = 2 };
    if (args[3] & MREMAP_FIXED_LINUX) return mm_remap(&full, args);
    int low_mapping = args[0] < full.map_32bit_limit;
    MmSpace resize = low_mapping ? full : address_space->space;
    if (low_mapping) resize.high = full.map_32bit_limit;
    return mm_remap(&resize, args);
}

uint64_t darwin_x86_brk(DarwinX86Memory *address_space, uint64_t address) {
    return mm_brk(&address_space->space, address_space->heap_start, &address_space->brk, address);
}
