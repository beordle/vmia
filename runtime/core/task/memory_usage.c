// On-demand instance accounting. Workers return byte counts and object-relative
// residency bits. The requester never needs a pointer into another address space.
#include "core/task/memory_usage.h"
#include "core/task/remote.h"
#include "core/task/sys_process.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

// Only actual shared mappings are interchangeable. In particular an image ID
// on a private, potentially modified mapping is provenance, not page identity.
static int tracked(const GuestRegion *r) {
    return (r->permissions & GUEST_SHARED) && kernel_object_valid(r->object);
}

typedef struct {
    uint64_t private_bytes;
    int64_t sampled_at_ns;
    KernelObjectId object;
    uint64_t first_page;
    uint32_t pages, more;
    uint64_t bits[];
} Report;

enum { MAX_PAGES = (KERNEL_TRANSFER_BLOCK - sizeof(Report)) / sizeof(uint64_t) * 64 };
_Static_assert(KERNEL_TRANSFER_BLOCK >= sizeof(Report) + 8, "room for shared residency");

static size_t report_size(uint32_t pages) {
    return sizeof(Report) + (pages + 63u) / 64u * sizeof(uint64_t);
}

// The first reply includes all private memory, counted in one pass so the
// host's sparse working-set optimization still applies.
static int64_t private_rss(const HostMem *mem, const GuestMemory *memory, uint64_t mapped, uint64_t shared) {
    if (!shared) return mem->resident(memory, mapped, NULL);
    GuestMemory view = *memory;
    view.regions = calloc(memory->region_count, sizeof(*view.regions));
    if (!view.regions) return -LINUX_ENOMEM;
    view.region_count = 0;
    for (size_t i = 0; i < memory->region_count; ++i)
        if (!tracked(&memory->regions[i])) view.regions[view.region_count++] = memory->regions[i];
    int64_t result = mem->resident(&view, mapped - shared, NULL);
    free(view.regions);
    return result;
}

static int report_locked(KernelProcess *process, uint64_t identity, uint64_t skip, Report *out, size_t *size) {
    KernelProcessTable *table = kernel_process_table(process);
    const GuestMemory *memory = process->memory;
    const HostMem *mem = process->host ? process->host->mem : NULL;
    if (!mem || !mem->resident || !memory || !memory->page_size) return -LINUX_ENOSYS;
    KernelPidRecord p;
    if (kernel_ptable_get(table, process->pid, &p) || p.identity != identity || p.exiting ||
        p.state == KERNEL_PID_ZOMBIE || (p.flags & KERNEL_PID_HOST_GONE)) return -LINUX_ESRCH;
    uint64_t page = memory->page_size, shared = 0;
    const GuestRegion *range = NULL;
    uint64_t start = 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        const GuestRegion *r = &memory->regions[i];
        if (!tracked(r)) continue;
        if (!range && shared + r->size > skip) range = r, start = skip - shared;
        shared += r->size;
    }
    if (shared > p.mapped_bytes || (skip && !range)) return -LINUX_EAGAIN;
    *out = (Report){0};
    int64_t now = host_clock_monotonic_ns();
    if (!shared && p.resident_at_ns > 0 && now >= p.resident_at_ns && now - p.resident_at_ns < 1000000000) {
        out->private_bytes = p.resident_bytes;
        out->sampled_at_ns = p.resident_at_ns;
        *size = sizeof(*out);
        return 0;
    }
    if (!skip) {
        int64_t bytes = private_rss(mem, memory, p.mapped_bytes, shared);
        if (bytes < 0) return (int)bytes;
        out->private_bytes = (uint64_t)bytes;
    }
    uint64_t rss = out->private_bytes;
    if (range) {
        uint64_t pages = (range->size - start) / page;
        if (!pages || (range->offset + start) % page) return -LINUX_EIO;
        out->pages = pages > MAX_PAGES ? MAX_PAGES : (uint32_t)pages;
        out->object = range->object;
        out->first_page = (range->offset + start) / page;
        GuestRegion slice = *range;
        slice.start.value += start;
        slice.size = out->pages * page;
        slice.offset += start;
        out->more = skip + slice.size < shared;
        GuestMemory view = *memory;
        view.stack = (GuestRegion){0};
        view.regions = &slice;
        view.region_count = 1;
        memset(out->bits, 0, report_size(out->pages) - sizeof(*out));
        int64_t bytes = mem->resident(&view, slice.size, out->bits);
        if (bytes < 0) return (int)bytes;
        rss += (uint64_t)bytes;
    }
    *size = report_size(out->pages);
    // The ordinary per-PID view can reuse a complete, single-lock sample.
    if (!skip && !out->more)
        return kernel_ptable_resident(table, process->pid, identity, rss, host_clock_monotonic_ns());
    return 0;
}

int kernel_memory_report(KernelProcess *process, uint64_t identity, uint64_t skip, void *output, size_t *size) {
    kernel_mutex_lock(&process->locks.resident);
    int result = report_locked(process, identity, skip, output, size);
    kernel_mutex_unlock(&process->locks.resident);
    return result;
}

// Sparse bitmaps, allocated only for chunks with resident pages. A mapping at
// a high file offset costs as little as a mapping at the start of the file.
enum { BUCKETS = 257, WORDS = 64 };
typedef struct Block {
    struct Block *next;
    KernelObjectId object;
    uint64_t index, bits[WORDS];
} Block;

static int merge_word(Block **buckets, KernelObjectId object, uint64_t word, uint64_t bits, uint64_t *pages) {
    if (!bits) return 0;
    uint64_t index = word / WORDS;
    Block **link = &buckets[(index + object.index * 31u + object.generation) % BUCKETS];
    while (*link && (!kernel_object_same((*link)->object, object) || (*link)->index != index))
        link = &(*link)->next;
    if (!*link) {
        *link = calloc(1, sizeof(Block));
        if (!*link) return -LINUX_ENOMEM;
        (*link)->object = object;
        (*link)->index = index;
    }
    uint64_t *seen = &(*link)->bits[word % WORDS];
    *pages += (unsigned)__builtin_popcountll(bits & ~*seen);
    *seen |= bits;
    return 0;
}

static int merge_report(Block **buckets, const Report *part, uint64_t *pages) {
    unsigned shift = part->first_page % 64;
    for (uint32_t i = 0; i < part->pages; i += 64) {
        uint64_t bits = part->bits[i / 64], word = part->first_page / 64 + i / 64;
        if (part->pages - i < 64) bits &= (UINT64_C(1) << (part->pages - i)) - 1;
        int error = merge_word(buckets, part->object, word, bits << shift, pages);
        if (!error && shift) error = merge_word(buckets, part->object, word + 1, bits >> (64 - shift), pages);
        if (error) return error;
    }
    return 0;
}

// Neither the process-table lock nor a worker lock spans a remote wait.
static int collect_memory(KernelTask *task, KernelUsageSample *sample, int64_t now) {
    KernelProcess *owner = task->process;
    KernelProcessTable *table = kernel_process_table(owner);
    if (!table || !owner->host || !owner->host->mem || !owner->host->mem->resident) return 0;
    uint64_t page = owner->memory->page_size;
    KernelMemoryMember *members = calloc(KERNEL_PID_SLOTS, sizeof(*members));
    Report *part = malloc(KERNEL_TRANSFER_BLOCK);
    Block *buckets[BUCKETS] = {0};
    int error = members && part ? 0 : -LINUX_ENOMEM;
    size_t count = error ? 0 : kernel_ptable_memory_members(table, members, KERNEL_PID_SLOTS);
    uint64_t private_bytes = 0, pages = 0;
    for (size_t i = 0; i < count && !error; ++i) {
        KernelMemoryMember m = members[i];
        uint64_t skip = 0;
        do {
            size_t size = 0;
            if (owner->pid == m.pid) {
                error = kernel_memory_report(owner, m.identity, skip, part, &size);
            } else {
                KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = KERNEL_REMOTE_USAGE,
                                               .target = m.pid, .address = m.identity, .length = skip};
                error = (int)kernel_remote_call(task, &request, NULL, part, KERNEL_TRANSFER_BLOCK);
                size = request.size;
            }
            if (error == -LINUX_ESRCH && !skip) { error = 0; break; }
            if (error) break;
            if (size < sizeof(*part) || part->pages > MAX_PAGES || size != report_size(part->pages) ||
                (part->more && !part->pages) || (part->pages && !kernel_object_valid(part->object))) {
                error = -LINUX_EIO;
                break;
            }
            // Reusing a PID sample must not extend its lifetime by another second.
            if (part->sampled_at_ns > 0 && part->sampled_at_ns < now) now = part->sampled_at_ns;
            private_bytes += part->private_bytes;
            error = merge_report(buckets, part, &pages);
            skip += part->pages * page;
        } while (!error && part->more);
    }
    for (size_t i = 0; i < BUCKETS; ++i) {
        while (buckets[i]) {
            Block *next = buckets[i]->next;
            free(buckets[i]);
            buckets[i] = next;
        }
    }
    free(part);
    free(members);
    if (error) return error;
    sample->memory = (KernelMemoryTotals){private_bytes + pages * page, pages * page, now};
    kernel_ptable_memory_publish(table, sample->memory);
    return 0;
}

int kernel_memory_usage(KernelTask *task, KernelUsageSample *sample) {
    int64_t now = host_clock_monotonic_ns();
    if (sample->memory.at_ns > 0 && now >= sample->memory.at_ns && now - sample->memory.at_ns < 1000000000)
        return 0;
    int error = collect_memory(task, sample, now);
    // A worker can exit or unmap a range between packets. Discard partial
    // unions and retry once with a fresh member list, even under churn.
    if (error == -LINUX_ESRCH || error == -LINUX_EAGAIN)
        return collect_memory(task, sample, host_clock_monotonic_ns());
    return error;
}
