// Bounds-checked access to guest memory, shared by every part of core/.

#include "core/guest.h"
#include "core/instance/record_mm.h"
#include "core/mm/region_index.h"
#include "core/linux_errno.h"
#include "core/task/exec_hooks.h"
#include "core/instance/object.h"
#include "core/mm/guest_paged.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

// No more of `bytes` from `address` of `region`, a mapping of a file, than lies below the end of the
// file, its last page whole: past it, Linux's page fault finds no page of the file, which is SIGBUS
// to the guest's instructions and EFAULT to a system call's copy (tests/linux/smoke.c,
// memfd-sparse-map-efault; gVisor's MMapFileTest.InternalSigBus). There the host's mapping is the
// file's own object, which faults past its end (a POSIX host's mmap of a memfd or file, shared or
// private) or would hold a page the file does not (a Windows section's capacity, a private copy),
// where a copy cannot take the fault: the copy stops here instead. A private mapping asks the file
// (GuestMapping.end, a stat) only past the size the file had when it was mapped, so that a system
// call's copy from a mapped library's pages asks nothing. (A private page the process wrote before
// the file was cut short is its own, and Linux reads it; here the copy stops at the file's end.)
static uint64_t within_file(const GuestMemory *memory, const GuestRegion *region, uint64_t address, uint64_t bytes) {
    if (!bytes || !region->mapping.file || !region->mapping.end) return bytes;
    uint64_t page = memory->page_size ? memory->page_size : 4096;
    uint64_t at = region->mapping.offset + (address - region->start.value);
    if (!(region->permissions & GUEST_SHARED)) {
        uint64_t mapped = region->mapping.mapped_size;
        mapped = mapped > UINT64_MAX - (page - 1) ? UINT64_MAX : (mapped + page - 1) & ~(page - 1);
        if (at < mapped && bytes <= mapped - at) return bytes;
    }
    uint64_t size = region->mapping.end(region->mapping.file);
    if (size == UINT64_MAX) return bytes;
    uint64_t end = size > UINT64_MAX - (page - 1) ? UINT64_MAX : (size + page - 1) & ~(page - 1);
    if (at >= end) return 0;
    return bytes < end - at ? bytes : end - at;
}

typedef struct {
    const GuestMemory *mem;
    uint64_t gen;
    const GuestRegion *regions[4];
    unsigned next;
} AccessHint;

static _Thread_local AccessHint tls_access;

static uint64_t accessible(const GuestMemory *memory, uint64_t address, unsigned required,
                           const GuestRegion **region) {
    *region = &memory->stack;
    uint64_t bytes = available(**region, address, required);
    if (!bytes && region_indexed(memory)) {
        if (memory->region_root && memory->region_gen) {
            if (tls_access.mem == memory && tls_access.gen == memory->region_gen) {
                for (unsigned i = 0; i < 4; ++i) {
                    const GuestRegion *cached = tls_access.regions[i];
                    if (cached && (bytes = available(*cached, address, required))) {
                        *region = cached;
                        bytes = within_file(memory, cached, address, bytes);
                        mm_measure(MM_ACCESS, memory->region_count, 0, !bytes);
                        return bytes;
                    }
                }
            } else {
                tls_access = (AccessHint){.mem = memory, .gen = memory->region_gen};
            }
        }
        size_t probes = 0;
        const GuestRegion *found = region_bound(memory, address, NULL, &probes);
        if (found) {
            *region = found;
            bytes = within_file(memory, found, address, available(*found, address, required));
            if (bytes && memory->region_root && memory->region_gen) {
                tls_access.regions[tls_access.next++ & 3u] = found;
            }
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

int guest_memory_access_at(const GuestMemory *memory, uint64_t address) {
    const unsigned access = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    if (available(memory->stack, address, 0)) return (int)(memory->stack.permissions & access);
    size_t index = 0;
    if (!guest_memory_region_near(memory, address, &index)) return -1;
    return (int)(guest_region_at(memory, index)->permissions & access);
}

int guest_memory_region_near(const GuestMemory *memory, uint64_t address, size_t *index) {
    if (*index < memory->region_count) {
        const GuestRegion *cached = guest_region_at(memory, *index);
        if (address - cached->start.value < cached->size) return 1;
    }
    if (region_indexed(memory)) {
        size_t rank;
        const GuestRegion *found = region_bound(memory, address, &rank, NULL);
        if (!found || found->start.value > address) return 0;
        *index = rank;
        return 1;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        const GuestRegion *r = guest_region_at(memory, i);
        if (address - r->start.value < r->size) {
            *index = i;
            return 1;
        }
    }
    return 0;
}

int guest_memory_own(const GuestMemory *memory, uint64_t address, size_t size) {
    if (!memory->paged || !size) return 0;
    return guest_paged_own(memory->paged, address, size) == size ? 0 : -LINUX_ENOMEM;
}

static size_t mapped_prefix(const GuestMemory *memory, GuestAddress start, size_t requested, unsigned required);

size_t guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t requested,
                           unsigned required) {
    size_t mapped = mapped_prefix(memory, start, requested, required);
    // The caller goes on to the memory itself: what is still to be loaded into it is loaded first,
    // or would later be laid over what the caller wrote there.
    if (mapped && (required & (GUEST_READ | GUEST_WRITE | GUEST_EXEC))) {
        if (guest_memory_ready(memory, start.value, mapped) < 0) return 0;
    } else if (memory->swap && memory->swap->ready && mapped) {
        (void)memory->swap->ready(memory->swap_context, start.value, mapped);
    }
    if (!(required & GUEST_WRITE) || !memory->paged || !mapped) return mapped;
    return (size_t)guest_paged_own(memory->paged, start.value, mapped);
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

int guest_memory_vectors_ready(const GuestMemory *memory, const GuestIOVec *vectors, size_t count, size_t total) {
    if (!memory->lazy && !memory->swap) return 0;
    for (size_t index = 0; index < count && total; ++index) {
        size_t length = vectors[index].length < total ? (size_t)vectors[index].length : total;
        if (guest_memory_ready(memory, vectors[index].base.value, length) < 0) return -LINUX_EFAULT;
        total -= length;
    }
    return 0;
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
    if (guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_READ) != size) return -LINUX_EFAULT;
    guest_memory_read(memory, address, out, size);
    return 0;
}

int guest_copy_struct_in(const GuestMemory *memory, uint64_t address, uint64_t size, void *out, size_t known) {
    if (size > UINT64_MAX - address) return -LINUX_EFAULT;
    memset(out, 0, known);
    for (uint64_t offset = known; offset < size;) {
        unsigned char tail[64];
        static const unsigned char zero[sizeof(tail)];
        size_t count = size - offset < sizeof(tail) ? (size_t)(size - offset) : sizeof(tail);
        if (guest_copy_in(memory, address + offset, tail, count)) return -LINUX_EFAULT;
        if (memcmp(tail, zero, count)) return -LINUX_E2BIG;
        offset += count;
    }
    return guest_copy_in(memory, address, out, size < known ? (size_t)size : known);
}

int guest_copy_out(const GuestMemory *memory, uint64_t address, const void *data, size_t size) {
    if (guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_WRITE) != size) return -LINUX_EFAULT;
    guest_memory_write(memory, address, data, size);
    return 0;
}

size_t guest_copy_out_prefix(const GuestMemory *memory, GuestAddress start, const void *data, size_t size) {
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
    return copied;
}

int guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity) {
    size_t size = guest_memory_prefix(memory, (GuestAddress){address}, capacity, GUEST_READ);
    for (size_t done = 0; done < size;) { // piece by piece, up to the NUL
        size_t piece = guest_memory_piece(memory, address + done, size - done);
        (void)guest_memory_ready(memory, address + done, piece);
        const char *bytes = guest_memory_data(memory, address + done), *end = memchr(bytes, 0, piece);
        size_t take = end ? (size_t)(end - bytes) + 1 : piece;
        memcpy(out + done, bytes, take);
        if (end) return 0;
        done += take;
    }
    return size == capacity ? -LINUX_ENAMETOOLONG : -LINUX_EFAULT;
}

int guest_copy_string_vector(const GuestMemory *memory, uint64_t address, size_t pointer_bytes, char **vector,
                             size_t slots, char **cursor, size_t *remaining, size_t *count) {
    *count = 0;
    if (!address) return 0;
    for (size_t index = 0; index < slots; ++index) {
        uint64_t pointer = 0; // little-endian: a 4-byte pointer is its low half
        GuestAddress item = {address + index * pointer_bytes};
        if (item.value < address ||
            guest_memory_prefix(memory, item, pointer_bytes, GUEST_READ) != pointer_bytes)
            return -LINUX_EFAULT;
        guest_memory_read(memory, item.value, &pointer, pointer_bytes);
        if (!pointer) {
            *count = index;
            return 0;
        }
        if (!*remaining || index + 1 == slots) return -LINUX_E2BIG;
        int error = guest_copy_string(memory, pointer, *cursor, *remaining);
        if (error) return error == -LINUX_ENAMETOOLONG ? -LINUX_E2BIG : error;
        vector[index] = *cursor;
        size_t size = strlen(*cursor) + 1;
        *cursor += size;
        *remaining -= size;
    }
    return -LINUX_E2BIG;
}

int guest_memory_plain_stores(const GuestMemory *memory) { return exec_plain_stores(memory); }

int guest_region_backing(const GuestMemory *memory, const GuestRegion *region) {
    KernelObjectKey object;
    return memory->objects && kernel_object_valid(region->object) &&
           !kernel_object_key(memory->objects, region->object, &object) &&
           (object.kind == KERNEL_OBJECT_BACKED_MEMORY || object.kind == KERNEL_OBJECT_BACKED_SURFACE);
}

int guest_region_image(const GuestMemory *memory, const GuestRegion *region, uint64_t key[2]) {
    KernelObjectKey object;
    if (!memory->objects || !kernel_object_valid(region->object) ||
        kernel_object_key(memory->objects, region->object, &object) || object.kind != KERNEL_OBJECT_IMAGE)
        return 0;
    key[0] = object.key[0];
    key[1] = object.key[1];
    return 1;
}
