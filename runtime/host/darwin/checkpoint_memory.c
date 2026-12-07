#include "checkpoint_memory.h"
#include "window_memory.h"
#include "guest_advice.h"
#include "core/errno_map.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static const uint64_t base = UINT64_C(0x8000000000);
static const size_t capacity = UINT64_C(8) << 30;
static uint64_t next;

int darwin_checkpoint_memory_init(void) {
    mach_vm_address_t address = base;
    // VM_FLAGS_FIXED without OVERWRITE cannot replace a host mapping.
    if (mach_vm_map(mach_task_self(), &address, capacity, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0,
                    FALSE, VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) != KERN_SUCCESS)
        return -LINUX_ENOMEM;
    next = base + capacity;
    return 0;
}

int darwin_checkpoint_memory_active(void) { return next != 0; }

int darwin_checkpoint_memory_contains(uint64_t start, size_t size) {
    return next && start >= base && start < base + capacity && size && size <= base + capacity - start;
}

int darwin_guest_memory_managed(void) { return next || darwin_window(); }

void *darwin_guest_memory_at(uint64_t guest) {
    const GuestWindow *window = darwin_window();
    return (void *)(window ? guest_window_host(window, guest) : (uintptr_t)guest);
}

void *darwin_guest_map(void *hint, size_t size, int protection, int flags, int fd, off_t offset) {
    if (darwin_window()) return darwin_window_map((uintptr_t)hint, size, protection, flags, fd, offset);
    if (!next) return mmap(hint, size, protection, flags, fd, offset);
    uint64_t start = (uintptr_t)hint;
    if (!(flags & MAP_FIXED)) {
        size_t mask = (size_t)getpagesize() - 1;
        if (size > next - base || size > SIZE_MAX - mask) { errno = ENOMEM; return MAP_FAILED; }
        start = (next - size) & ~(uint64_t)mask;
    }
    if (!darwin_checkpoint_memory_contains(start, size)) { errno = ENOMEM; return MAP_FAILED; }
    void *result = mmap((void *)(uintptr_t)start, size, protection, flags | MAP_FIXED, fd, offset);
    if (result == MAP_FAILED) return result;
    // A private file mapping's file, kept for madvise (guest_advice.h).
    int error = darwin_advice_mapped(start, size, (flags & MAP_ANON) ? -1 : fd, !(flags & MAP_SHARED),
                                     (uint64_t)offset);
    if (error) {
        int host_error = error == -LINUX_ENOMEM ? ENOMEM : errno; // else fstat's or fcntl's
        mmap(result, size, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
        errno = host_error;
        return MAP_FAILED;
    }
    if (start < next) next = start;
    return result;
}

int darwin_guest_unmap(void *address, size_t size) {
    if (darwin_window()) return darwin_window_unmap((uintptr_t)address, size);
    if (!next) return munmap(address, size);
    return darwin_guest_map(address, size, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED ? -1 : 0;
}

void darwin_checkpoint_memory_reset(const GuestMemory *memory) {
    if (darwin_window()) darwin_window_reset(memory);
    if (next && !memory->region_count && !memory->stack.size) next = base + capacity;
}

static int native_protection(unsigned access) {
    return (access & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

static int map_region(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                      const MmSource *source, uint64_t offset) {
    (void)space;
    int native = (flags & MM_SHARED) ? MAP_SHARED : MAP_PRIVATE;
    int fd = source ? (int)source->host_file : -1;
    if (source && fd < 0) return -LINUX_ENOTSUP;
    if (fd < 0) native |= MAP_ANON;
    void *mapped = darwin_guest_map((void *)(uintptr_t)start, size, native_protection(access),
                                   native | MAP_FIXED, fd, (off_t)offset);
    return mapped == MAP_FAILED ? -linux_errno_from_posix(errno) : 0;
}

static int unmap_region(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space;
    return darwin_guest_unmap((void *)(uintptr_t)start, size) ? -linux_errno_from_posix(errno) : 0;
}

static int protect_region(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)space;
    if (!darwin_checkpoint_memory_contains(start, size)) return -LINUX_EINVAL;
    return mprotect((void *)(uintptr_t)start, size, native_protection(access)) ? -linux_errno_from_posix(errno) : 0;
}

static int advise_region(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    static const GuestWindow identity; // guest addresses are the host's
    return darwin_advice_advise(&identity, space, start, size, advice);
}

MmSpace darwin_checkpoint_memory_space(GuestMemory *memory) {
    if (darwin_window()) return darwin_window_space(memory);
    static const MmHost host = {.map = map_region, .unmap = unmap_region, .protect = protect_region,
                                .advise = advise_region};
    return (MmSpace){.memory = memory, .low = base, .high = base + capacity, .use_window_arena = 1, .host = &host};
}

int darwin_checkpoint_read_page(void *context, const void *address, void *page, size_t size) {
    (void)context;
    mach_vm_size_t copied = 0;
    kern_return_t result = mach_vm_read_overwrite(mach_task_self(), (uintptr_t)address, size,
                                                  (uintptr_t)page, &copied);
    if (result == KERN_SUCCESS && copied == size) return 0;
    // ELF loaders reserve file spans that can extend beyond the last backed page. The core
    // keeps their address range and subsequent overlays while omitting pages with no backing.
    if (result == KERN_INVALID_ADDRESS) {
        memset(page, 0, size);
        return 0;
    }
    return -LINUX_EIO;
}
