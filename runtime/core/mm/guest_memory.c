// Bounds-checked access to guest memory, shared by every part of core/.

#include "core/guest.h"
#include "core/instance/record_mm.h"
#include "core/mm/region_index.h"
#include "core/linux_errno.h"
#include "core/task/exec_hooks.h"
#include "core/instance/object.h"
#include "core/mm/guest_paged.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int (*mm_guard_enter_fn)(const GuestMemory *memory);
static void (*mm_guard_leave_fn)(int token);

void guest_memory_set_read_guard(int (*enter)(const GuestMemory *memory), void (*leave)(int token)) {
    mm_guard_enter_fn = enter;
    mm_guard_leave_fn = leave;
}

static inline int mm_guard_enter(const GuestMemory *memory) {
    return mm_guard_enter_fn ? mm_guard_enter_fn(memory) : 0;
}

static inline void mm_guard_leave(int token) {
    if (token && mm_guard_leave_fn) mm_guard_leave_fn(token);
}

static uint64_t available(GuestRegion region, uint64_t address, unsigned required) {
    if ((region.permissions & required) != required || address < region.start.value) return 0;
    uint64_t displacement = address - region.start.value;
    return displacement < region.size ? region.size - displacement : 0;
}

size_t guest_memory_piece(const GuestMemory *memory, uint64_t address, size_t requested) {
    if (memory->window) return (size_t)guest_window_piece(memory->window, address, requested);
    if (memory->fixed_backing && address < memory->fixed_end) {
        uint64_t limit = address < memory->fixed_start ? memory->fixed_start : memory->fixed_end;
        if (requested > limit - address) requested = (size_t)(limit - address);
    }
    return requested;
}

// No more of `bytes` from `address` of `region`, a shared mapping of a file, than lies below the end
// of the file, its last page whole: past it, Linux's page fault finds no page of the file, which is
// SIGBUS to the guest's instructions and EFAULT to a system call's copy (tests/linux/smoke.c,
// memfd-sparse-map-efault). There the host's mapping is the file's own object, which faults past its
// end (a POSIX host's mmap of a memfd or file) or would hold a page the file does not (a Windows
// section's capacity), where a copy cannot take the fault: the copy stops here instead. Only shared
// mappings ask the file (GuestMapping.end, a stat): a private one is the process's own memory on the
// hosts that copy it (Windows) and is left as it was, so that a system call's copy from a mapped
// library's pages asks nothing.
static uint64_t within_file(const GuestMemory *memory, const GuestRegion *region, uint64_t address, uint64_t bytes) {
    if (!bytes || !(region->permissions & GUEST_SHARED) || !region->mapping.file || !region->mapping.end) return bytes;
    uint64_t size = region->mapping.end(region->mapping.file);
    if (size == UINT64_MAX) return bytes;
    uint64_t page = memory->page_size ? memory->page_size : 4096;
    uint64_t end = size > UINT64_MAX - (page - 1) ? UINT64_MAX : (size + page - 1) & ~(page - 1);
    uint64_t at = region->mapping.offset + (address - region->start.value);
    if (at >= end) return 0;
    return bytes < end - at ? bytes : end - at;
}

static _Atomic uint64_t g_guest_memory_gen = 1;

uint64_t guest_memory_next_gen(void) {
    return atomic_fetch_add_explicit(&g_guest_memory_gen, 1, memory_order_relaxed) + 1;
}

typedef struct {
    const GuestMemory *memory;
    const void *root;
    uint64_t gen;
    uint64_t start;
    uint64_t size;
    const GuestRegion *region;
} VmaTlsSlot;

static _Thread_local VmaTlsSlot vma_tls[4];
static _Thread_local unsigned vma_tls_next;

static uint64_t accessible(const GuestMemory *memory, uint64_t address, unsigned required,
                           const GuestRegion **region) {
    *region = &memory->stack;
    uint64_t bytes = available(**region, address, required);
    if (bytes) return bytes;
    if (region_indexed(memory)) {
        const void *root = memory->region_root;
        uint64_t gen = root ? memory->region_gen : 0;
        if (gen) {
            for (unsigned i = 0; i < 4; ++i) {
                if (vma_tls[i].gen == gen && vma_tls[i].root == root && vma_tls[i].memory == memory &&
                    address - vma_tls[i].start < vma_tls[i].size) {
                    const GuestRegion *found = vma_tls[i].region;
                    *region = found;
                    bytes = within_file(memory, found, address, available(*found, address, required));
                    mm_measure(MM_ACCESS, memory->region_count, 0, !bytes);
                    return bytes;
                }
            }
        }
        size_t probes = 0;
        const GuestRegion *found = region_bound(memory, address, NULL, &probes);
        if (found) {
            *region = found;
            bytes = available(*found, address, required);
            if (gen && address - found->start.value < found->size) {
                unsigned slot = vma_tls_next++ & 3u;
                vma_tls[slot] = (VmaTlsSlot){
                    .memory = memory, .root = root, .gen = gen,
                    .start = found->start.value, .size = found->size,
                    .region = found,
                };
            }
            bytes = within_file(memory, found, address, bytes);
        }
        mm_measure(MM_ACCESS, memory->region_count, probes, !bytes);
        return bytes;
    }
    size_t index = 0;
    for (; !bytes && index < memory->region_count; ++index) {
        *region = guest_region_at(memory, index);
        bytes = available(**region, address, required);
    }
    bytes = within_file(memory, *region, address, bytes);
    mm_measure(MM_ACCESS, memory->region_count, index, !bytes);
    return bytes;
}

int guest_memory_region_near(const GuestMemory *memory, uint64_t address, size_t *index) {
    int token = mm_guard_enter(memory);
    int found_ok = 0;
    if (*index < memory->region_count) {
        const GuestRegion *cached = guest_region_at(memory, *index);
        if (address - cached->start.value < cached->size) {
            mm_guard_leave(token);
            return 1;
        }
    }
    if (region_indexed(memory)) {
        size_t rank;
        const GuestRegion *found = region_bound(memory, address, &rank, NULL);
        if (found && found->start.value <= address) {
            *index = rank;
            found_ok = 1;
        }
        mm_guard_leave(token);
        return found_ok;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        const GuestRegion *r = guest_region_at(memory, i);
        if (address - r->start.value < r->size) {
            *index = i;
            found_ok = 1;
            break;
        }
    }
    mm_guard_leave(token);
    return found_ok;
}

int guest_memory_own(const GuestMemory *memory, uint64_t address, size_t size) {
    if (!memory->paged || !size) return 0;
    return guest_paged_own(memory->paged, address, size) == size ? 0 : -LINUX_ENOMEM;
}

static size_t mapped_prefix(const GuestMemory *memory, GuestAddress start, size_t requested, unsigned required);

static size_t guest_memory_prefix_unlocked(const GuestMemory *memory, GuestAddress start, size_t requested,
                                           unsigned required) {
    size_t mapped = mapped_prefix(memory, start, requested, required);
    if (memory->swap && memory->swap->ready && mapped)
        (void)memory->swap->ready(memory->swap_context, start.value, mapped);
    if (!(required & GUEST_WRITE) || !memory->paged || !mapped) return mapped;
    return (size_t)guest_paged_own(memory->paged, start.value, mapped);
}

size_t guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t requested,
                           unsigned required) {
    int token = mm_guard_enter(memory);
    size_t result = guest_memory_prefix_unlocked(memory, start, requested, required);
    mm_guard_leave(token);
    return result;
}

static size_t mapped_prefix(const GuestMemory *memory, GuestAddress start, size_t requested,
                            unsigned required) {
    uint64_t address = start.value;
    size_t count = 0;
    while (count < requested) {
        const GuestRegion *region;
        uint64_t bytes = accessible(memory, address, required, &region);
        if (!bytes) break;
        if (bytes >= requested - count) return requested;
        count += (size_t)bytes;
        address += bytes;
    }
    return count;
}

size_t guest_memory_piece_prefix(const GuestMemory *memory, GuestAddress start, size_t size, unsigned required) {
    return guest_memory_prefix(memory, start, guest_memory_piece(memory, start.value, size), required);
}

void guest_memory_read(const GuestMemory *memory, uint64_t address, void *out, size_t size) {
    (void)guest_memory_ready(memory, address, size);
    for (size_t done = 0; done < size;) {
        size_t piece = guest_memory_piece(memory, address + done, size - done);
        memcpy((unsigned char *)out + done, guest_memory_data(memory, address + done), piece);
        done += piece;
    }
}

// [address, address + size) the process's own before a write that needs it to be: without memory
// for that, there is no going on.
static void own_or_die(const GuestMemory *memory, uint64_t address, size_t size) {
    if (!guest_memory_own(memory, address, size)) return;
    fprintf(stderr, "vmia: no memory left for a copy of the guest's memory at %#llx\n", (unsigned long long)address);
    abort();
}

void guest_memory_write(const GuestMemory *memory, uint64_t address, const void *data, size_t size) {
    (void)guest_memory_ready(memory, address, size);
    own_or_die(memory, address, size);
    for (size_t done = 0; done < size;) {
        size_t piece = guest_memory_piece(memory, address + done, size - done);
        memcpy(guest_memory_data(memory, address + done), (const unsigned char *)data + done, piece);
        done += piece;
    }
}

void guest_memory_fill(const GuestMemory *memory, uint64_t address, int byte, size_t size) {
    (void)guest_memory_ready(memory, address, size);
    own_or_die(memory, address, size);
    for (size_t done = 0; done < size;) {
        size_t piece = guest_memory_piece(memory, address + done, size - done);
        memset(guest_memory_data(memory, address + done), byte, piece);
        done += piece;
    }
}

void *guest_memory_span(const GuestMemory *memory, uint64_t address, size_t size) {
    if (guest_memory_piece(memory, address, size) != size) return NULL;
    (void)guest_memory_ready(memory, address, size);
    return guest_memory_data(memory, address);
}

int guest_copy_in(const GuestMemory *memory, uint64_t address, void *out, size_t size) {
    int token = mm_guard_enter(memory);
    int err = 0;
    if (guest_memory_prefix_unlocked(memory, (GuestAddress){address}, size, GUEST_READ) != size) err = -LINUX_EFAULT;
    else guest_memory_read(memory, address, out, size);
    mm_guard_leave(token);
    return err;
}

int guest_copy_out(const GuestMemory *memory, uint64_t address, const void *data, size_t size) {
    int token = mm_guard_enter(memory);
    int err = 0;
    if (guest_memory_prefix_unlocked(memory, (GuestAddress){address}, size, GUEST_WRITE) != size) err = -LINUX_EFAULT;
    else guest_memory_write(memory, address, data, size);
    mm_guard_leave(token);
    return err;
}

size_t guest_copy_out_prefix(const GuestMemory *memory, GuestAddress start, const void *data, size_t size) {
    int token = mm_guard_enter(memory);
    size_t copied = 0;
    while (copied < size) {
        GuestAddress dst = {start.value + copied};
        const GuestRegion *region;
        uint64_t bytes = accessible(memory, dst.value, GUEST_WRITE, &region);
        if (!bytes) break;
        size_t count = bytes < size - copied ? (size_t)bytes : size - copied;
        count = guest_memory_piece(memory, dst.value, count); // the backend's copy is of one piece
        (void)guest_memory_ready(memory, dst.value, count);
        size_t written = exec_copy_out(memory, region, dst, (const unsigned char *)data + copied, count);
        copied += written;
        if (written != count) break;
    }
    mm_guard_leave(token);
    return copied;
}

static int guest_copy_string_unlocked(const GuestMemory *memory, uint64_t address, char *out, size_t capacity) {
    size_t done = 0;
    while (done < capacity) { // piece by piece, up to the NUL
        const GuestRegion *region;
        uint64_t avail = accessible(memory, address + done, GUEST_READ, &region);
        if (!avail) return -LINUX_EFAULT;
        size_t chunk = avail < capacity - done ? (size_t)avail : capacity - done;
        size_t piece = guest_memory_piece(memory, address + done, chunk);
        if (memory->swap && memory->swap->ready)
            (void)memory->swap->ready(memory->swap_context, address + done, piece);
        (void)guest_memory_ready(memory, address + done, piece);
        const char *bytes = guest_memory_data(memory, address + done);
        const char *end = memchr(bytes, 0, piece);
        size_t take = end ? (size_t)(end - bytes) + 1 : piece;
        memcpy(out + done, bytes, take);
        if (end) return 0;
        done += take;
    }
    return -LINUX_ENAMETOOLONG;
}

int guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity) {
    int token = mm_guard_enter(memory);
    int err = guest_copy_string_unlocked(memory, address, out, capacity);
    mm_guard_leave(token);
    return err;
}

int guest_copy_string_vector(const GuestMemory *memory, uint64_t address, char **vector, size_t slots,
                             char **cursor, size_t *remaining, size_t *count) {
    *count = 0;
    if (!address) return 0;
    int token = mm_guard_enter(memory);
    int result = -LINUX_E2BIG;
    for (size_t index = 0; index < slots; ++index) {
        uint64_t pointer;
        GuestAddress item = {address + index * sizeof(pointer)};
        if (item.value < address ||
            guest_memory_prefix_unlocked(memory, item, sizeof(pointer), GUEST_READ) != sizeof(pointer)) {
            result = -LINUX_EFAULT;
            break;
        }
        guest_memory_read(memory, item.value, &pointer, sizeof(pointer));
        if (!pointer) {
            *count = index;
            result = 0;
            break;
        }
        if (!*remaining || index + 1 == slots) {
            result = -LINUX_E2BIG;
            break;
        }
        int error = guest_copy_string_unlocked(memory, pointer, *cursor, *remaining);
        if (error) {
            result = error == -LINUX_ENAMETOOLONG ? -LINUX_E2BIG : error;
            break;
        }
        vector[index] = *cursor;
        size_t size = strlen(*cursor) + 1;
        *cursor += size;
        *remaining -= size;
    }
    mm_guard_leave(token);
    return result;
}

int guest_memory_plain_stores(const GuestMemory *memory) { return exec_plain_stores(memory); }

int guest_region_image(const GuestMemory *memory, const GuestRegion *region, uint64_t key[2]) {
    KernelObjectKey object;
    if (!memory->objects || !kernel_object_valid(region->object) ||
        kernel_object_key(memory->objects, region->object, &object) || object.kind != KERNEL_OBJECT_IMAGE)
        return 0;
    key[0] = object.key[0];
    key[1] = object.key[1];
    return 1;
}
