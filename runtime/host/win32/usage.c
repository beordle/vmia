// The resource usage of the process on Windows (usage.h).

#include "usage.h"
#include "host/win32/errno_map.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <windows.h>
#include <psapi.h>
#include <stdlib.h>

static uint64_t time_ns(FILETIME time) {
    return ((uint64_t)time.dwHighDateTime << 32 | time.dwLowDateTime) * 100;
}

int windows_sample_worker(KernelProcessTable *table, void *process, uint32_t host, uint64_t *committed) {
    if (committed) {
        PROCESS_MEMORY_COUNTERS_EX counters = {.cb = sizeof(counters)};
        if (!GetProcessMemoryInfo(process, (PROCESS_MEMORY_COUNTERS *)&counters, sizeof(counters))) return 0;
        *committed += counters.PrivateUsage;
    }
    FILETIME created, exited, kernel, user;
    if (GetProcessTimes(process, &created, &exited, &kernel, &user))
        kernel_ptable_sample_worker(table, host, time_ns(user), time_ns(kernel));
    return 1;
}

// A FILETIME span (100 ns units) as a timeval.
static KernelTimeval timeval_of(FILETIME time) {
    uint64_t ticks = (uint64_t)time.dwHighDateTime << 32 | time.dwLowDateTime;
    return (KernelTimeval){(int64_t)(ticks / 10000000), (int64_t)(ticks % 10000000 / 10)};
}

int windows_usage(KernelTask *task, int who, KernelRusage *out) {
    *out = (KernelRusage){0};
    if (who == KERNEL_RUSAGE_CHILDREN) {
        int64_t times[4];
        kernel_children_usage(task->process, times);
        out->utime = (KernelTimeval){times[0], times[1]};
        out->stime = (KernelTimeval){times[2], times[3]};
        return 0;
    }
    FILETIME creation, exit, kernel, user;
    BOOL ok = who == KERNEL_RUSAGE_THREAD ? GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)
                                          : GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user);
    if (!ok) return -linux_errno_from_win32(GetLastError());
    out->utime = timeval_of(user);
    out->stime = timeval_of(kernel);
    return 0;
}

// Windows x64's working set describes 4 KiB host pages. Translate guest
// addresses without reading them (in particular, without touching lazy pages).
enum { WS_PAGE = 4096, WS_BATCH = 4096 };

static const GuestRegion *mapping(const GuestMemory *memory, size_t i) {
    return i == memory->region_count ? &memory->stack : &memory->regions[i];
}

static int count_batch(PSAPI_WORKING_SET_EX_INFORMATION *pages, size_t used, int64_t *total) {
    if (!QueryWorkingSetEx(GetCurrentProcess(), pages, (DWORD)(used * sizeof(*pages)))) return 0;
    for (size_t j = 0; j < used; ++j) *total += pages[j].VirtualAttributes.Valid * WS_PAGE;
    return 1;
}

// Bounded scratch space even for a large process. Query each virtual mapping
// separately, including multiple mappings of the same shared file.
static int64_t resident_pages(const GuestMemory *memory) {
    PSAPI_WORKING_SET_EX_INFORMATION *pages = malloc(WS_BATCH * sizeof(*pages));
    if (!pages) return -LINUX_ENOMEM;
    int64_t total = 0;
    size_t used = 0;
    for (size_t i = 0; i <= memory->region_count; ++i) {
        const GuestRegion *r = mapping(memory, i);
        for (uint64_t offset = 0; offset < r->size; offset += WS_PAGE) {
            void *address = guest_memory_data(memory, r->start.value + offset);
            if (address) pages[used++].VirtualAddress = address;
            if (used == WS_BATCH) {
                if (!count_batch(pages, used, &total)) goto fail;
                used = 0;
            }
        }
    }
    if (used && !count_batch(pages, used, &total)) goto fail;
    free(pages);
    return total;
fail:
    free(pages);
    return -LINUX_EIO;
}

typedef struct { uintptr_t start, end; } ResidentRange;

static int compare_range(const void *a, const void *b) {
    uintptr_t left = ((const ResidentRange *)a)->start, right = ((const ResidentRange *)b)->start;
    return (left > right) - (left < right);
}

// For sparse address spaces enumerate resident pages instead. Count a host
// page only if it lies in a guest mapping. Nonlinear or aliased backing goes
// through the per-address query above, as does a working set that grew too fast.
static int64_t resident_sparse(const GuestMemory *memory, size_t capacity) {
    ResidentRange *ranges = calloc(memory->region_count + 1, sizeof(*ranges));
    if (!ranges) return -LINUX_ENOMEM;
    size_t count = 0;
    int64_t total = -LINUX_EIO;
    for (size_t i = 0; i <= memory->region_count; ++i) {
        const GuestRegion *r = mapping(memory, i);
        if (!r->size) continue;
        if (guest_memory_piece(memory, r->start.value, r->size) != r->size) goto done;
        uintptr_t start = (uintptr_t)guest_memory_data(memory, r->start.value);
        if (!start || r->size > UINTPTR_MAX - start) goto done;
        ranges[count++] = (ResidentRange){start, start + r->size};
    }
    qsort(ranges, count, sizeof(*ranges), compare_range);
    for (size_t i = 1; i < count; ++i)
        if (ranges[i - 1].end > ranges[i].start) goto done;
    PSAPI_WORKING_SET_INFORMATION *set = malloc(capacity);
    if (!set) goto done;
    if (QueryWorkingSet(GetCurrentProcess(), set, (DWORD)capacity)) {
        total = 0;
        for (size_t i = 0; i < set->NumberOfEntries; ++i) {
            uintptr_t address = (uintptr_t)set->WorkingSetInfo[i].VirtualPage * WS_PAGE;
            size_t lo = 0, hi = count;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (address < ranges[mid].start) hi = mid;
                else if (address >= ranges[mid].end) lo = mid + 1;
                else { total += WS_PAGE; break; }
            }
        }
    }
    free(set);
done:
    free(ranges);
    return total;
}

int64_t windows_guest_resident(const GuestMemory *memory, uint64_t mapped_bytes) {
    PROCESS_MEMORY_COUNTERS counters = {.cb = sizeof(counters)};
    if (mapped_bytes >= (256u << 20) && !memory->paged &&
        GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) &&
        counters.WorkingSetSize < mapped_bytes / 2) {
        // Leave room for the query buffer itself and concurrent page faults.
        size_t pages = counters.WorkingSetSize / WS_PAGE;
        size_t capacity = sizeof(PSAPI_WORKING_SET_INFORMATION) +
                          (pages + pages / 4 + WS_BATCH) * sizeof(PSAPI_WORKING_SET_BLOCK);
        if (capacity <= (16u << 20)) {
            int64_t bytes = resident_sparse(memory, capacity);
            if (bytes >= 0) return bytes;
        }
    }
    return resident_pages(memory);
}
