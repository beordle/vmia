// Host-independent DarwinHost callbacks for non-macOS workers (darwin_portable_host.h).
// Pure core/: no host system headers.

#include "core/task/darwin_portable_host.h"
#include "abi/darwin/cache.h"
#include "core/event/futex.h"
#include "core/host.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    PORTABLE_PROT_READ = 1,
    PORTABLE_PROT_WRITE = 2,
    PORTABLE_PROT_EXEC = 4,
    PORTABLE_MAP_PRIVATE = 0x02,
    PORTABLE_MAP_FIXED = 0x10,
    PORTABLE_MAP_ANONYMOUS = 0x20,
    PORTABLE_MAP_FIXED_NOREPLACE = 0x100000,
    PORTABLE_MNT_LOCAL = 0x00001000,
};

static uint64_t portable_gcd_u64(uint64_t a, uint64_t b) {
    while (b) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1;
}

static int portable_timebase(uint32_t result[2]) {
#if defined(__aarch64__)
    uint64_t freq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq > 0) {
        uint64_t ns = UINT64_C(1000000000);
        uint64_t g = portable_gcd_u64(ns, freq);
        result[0] = (uint32_t)(ns / g);
        result[1] = (uint32_t)(freq / g);
        return 0;
    }
#endif
    result[0] = 1;
    result[1] = 1;
    return 0;
}

static uint64_t portable_ticks(void) {
#if defined(__aarch64__)
    uint64_t vct = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(vct));
    return vct;
#else
    return (uint64_t)kernel_clock_monotonic_ns();
#endif
}

static void portable_entropy(void *data, size_t size) {
    if (!data || !size) return;
    if (host_random_bytes(data, size) != 0)
        memset(data, 0, size);
}

static int portable_read_host_info(int32_t flavor, int32_t result[12]) {
    memset(result, 0, 12 * sizeof(int32_t));
    if (flavor == 1) { // HOST_BASIC_INFO
        result[0] = 4;                   // max_cpus
        result[1] = 4;                   // avail_cpus
        result[2] = (int32_t)(1u << 31); // memory_size (capped 32-bit)
        result[3] = 0x0100000c;          // CPU_TYPE_ARM64
        result[4] = 1;                   // CPU_SUBTYPE_ARM64_V8
        result[5] = 0;                   // cpu_threadtype
        result[6] = 4;                   // physical_cpu
        result[7] = 4;                   // physical_cpu_max
        result[8] = 4;                   // logical_cpu
        result[9] = 4;                   // logical_cpu_max
        uint64_t max_mem = UINT64_C(4) * 1024 * 1024 * 1024;
        memcpy(&result[10], &max_mem, sizeof(max_mem));
        return 0;
    }
    if (flavor == 3) { // HOST_SCHED_INFO
        result[0] = 10; // min_timeout (ms)
        result[1] = 10; // min_quantum (ms)
        return 0;
    }
    if (flavor == 5) { // HOST_PRIORITY_INFO
        result[0] = 80; // kernel_priority
        result[1] = 80; // system_priority
        result[2] = 64; // server_priority
        result[3] = 31; // user_priority
        result[4] = 0;  // depress_priority
        result[5] = 0;  // idle_priority
        result[6] = 0;  // minimum_priority
        result[7] = 63; // maximum_priority
        return 0;
    }
    if (flavor == 12) { // HOST_PREFERRED_USER_ARCH
        result[0] = 0x0100000c; // CPU_TYPE_ARM64
        result[1] = 1;          // CPU_SUBTYPE_ARM64_V8
        return 0;
    }
    return -LINUX_ENOSYS;
}

static int portable_read_host_statistics(int wide, int32_t flavor, int32_t *words, uint32_t *count) {
    if (!words || !count) return -LINUX_EINVAL;
    uint32_t cap = *count;
    if (!wide && flavor == 2) { // HOST_VM_INFO (15 natural_t words)
        uint32_t n = cap < 15u ? cap : 15u;
        memset(words, 0, n * sizeof(int32_t));
        if (n > 0) words[0] = 524288; // free_count
        if (n > 1) words[1] = 131072; // active_count
        if (n > 2) words[2] = 65536;  // inactive_count
        if (n > 3) words[3] = 32768;  // wire_count
        *count = n;
        return 0;
    }
    if (wide && flavor == 4) { // HOST_VM_INFO64 (38 natural_t words)
        uint32_t n = cap < 38u ? cap : 38u;
        memset(words, 0, n * sizeof(int32_t));
        if (n > 0) words[0] = 524288; // free_count
        if (n > 1) words[1] = 131072; // active_count
        if (n > 2) words[2] = 65536;  // inactive_count
        if (n > 3) words[3] = 32768;  // wire_count
        *count = n;
        return 0;
    }
    if (!wide && flavor == 3) { // HOST_CPU_LOAD_INFO (4 words)
        uint32_t n = cap < 4u ? cap : 4u;
        memset(words, 0, n * sizeof(int32_t));
        if (n > 2) words[2] = 1000; // idle ticks
        *count = n;
        return 0;
    }
    return -LINUX_ENOSYS;
}

static int portable_sysctl_mib(const char *name, int *mib, size_t *count) {
    if (!name || !mib || !count || *count < 2) return -LINUX_EINVAL;
    static const struct {
        const char *name;
        int c0, c1;
    } table[] = {
        {"kern.ostype", 1, 1},
        {"kern.osrelease", 1, 2},
        {"kern.version", 1, 4},
        {"kern.osversion", 1, 65},
        {"kern.osproductversion", 1, 138},
        {"kern.osreleasetype", 1, 139},
        {"kern.iossupportversion", 1, 140},
        {"kern.bootargs", 1, 141},
        {"hw.machine", 6, 1},
        {"hw.model", 6, 2},
        {"hw.ncpu", 6, 3},
        {"hw.cputype", 6, 10},
        {"hw.cpusubtype", 6, 11},
        {"hw.memsize", 6, 24},
        {"hw.activecpu", 6, 25},
        {"hw.pagesize", 6, 115},
        {"hw.pagesize32", 6, 116},
        {"hw.logicalcpu", 6, 117},
        {"hw.physicalcpu", 6, 118},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (!strcmp(name, table[i].name)) {
            mib[0] = table[i].c0;
            mib[1] = table[i].c1;
            *count = 2;
            return 0;
        }
    }
    return -LINUX_ENOENT;
}

static int copy_sysctl_str(const char *s, void *data, size_t *size) {
    size_t len = strlen(s) + 1;
    if (!data) {
        *size = len;
        return 0;
    }
    if (*size < len) {
        *size = len;
        return -LINUX_ENOMEM;
    }
    memcpy(data, s, len);
    *size = len;
    return 0;
}

static int copy_sysctl_val(const void *val, size_t len, void *data, size_t *size) {
    if (!data) {
        *size = len;
        return 0;
    }
    if (*size < len) {
        *size = len;
        return -LINUX_ENOMEM;
    }
    memcpy(data, val, len);
    *size = len;
    return 0;
}

static int portable_sysctl_read(const char *name, void *data, size_t *size) {
    if (!name || !size) return -LINUX_EINVAL;
    if (!strcmp(name, "kern.ostype")) return copy_sysctl_str("Darwin", data, size);
    if (!strcmp(name, "kern.osrelease")) return copy_sysctl_str("25.0.0", data, size);
    if (!strcmp(name, "kern.version"))
        return copy_sysctl_str("Darwin Kernel Version 25.0.0: VMIA Portable; RELEASE_ARM64_VMIA", data, size);
    if (!strcmp(name, "kern.osversion")) return copy_sysctl_str("25A354", data, size);
    if (!strcmp(name, "kern.osproductversion")) return copy_sysctl_str("26.0", data, size);
    if (!strcmp(name, "kern.osreleasetype")) return copy_sysctl_str("RELEASE", data, size);
    if (!strcmp(name, "kern.iossupportversion")) return copy_sysctl_str("19.0", data, size);
    if (!strcmp(name, "hw.machine")) return copy_sysctl_str("arm64", data, size);
    if (!strcmp(name, "hw.model")) return copy_sysctl_str("VirtualMac2,1", data, size);
    if (!strcmp(name, "hw.ncpu") || !strcmp(name, "hw.activecpu") ||
        !strcmp(name, "hw.logicalcpu") || !strcmp(name, "hw.logicalcpu_max") ||
        !strcmp(name, "hw.physicalcpu") || !strcmp(name, "hw.physicalcpu_max")) {
        int32_t v = 4;
        return copy_sysctl_val(&v, sizeof(v), data, size);
    }
    if (!strcmp(name, "hw.pagesize") || !strcmp(name, "vm.pagesize")) {
        int32_t v = kernel_current && kernel_current->process->memory
                        ? (int32_t)kernel_current->process->memory->page_size
                        : 4096;
        return copy_sysctl_val(&v, sizeof(v), data, size);
    }
    if (!strcmp(name, "hw.memsize")) {
        uint64_t v = UINT64_C(4) * 1024 * 1024 * 1024;
        return copy_sysctl_val(&v, sizeof(v), data, size);
    }
    if (!strcmp(name, "hw.cputype")) {
        int32_t v = 0x0100000c; // CPU_TYPE_ARM64
        return copy_sysctl_val(&v, sizeof(v), data, size);
    }
    if (!strcmp(name, "hw.cpusubtype")) {
        int32_t v = 1; // CPU_SUBTYPE_ARM64_V8
        return copy_sysctl_val(&v, sizeof(v), data, size);
    }
    return -LINUX_ENOENT;
}

static int portable_register_signature(const GuestMemory *memory, int fd, uint64_t address) {
    (void)fd;
    struct {
        uint64_t file_start;
        uint64_t blob_start;
        uint64_t blob_size;
    } sig;
    if (!memory || !address) return -LINUX_EFAULT;
    if (guest_copy_in(memory, address, &sig, sizeof(sig))) return -LINUX_EFAULT;
    // F_ADDFILESIGS_RETURN reports the signed code limit in fs_file_start.
    if (sig.blob_start > 0) sig.file_start = sig.blob_start;
    return guest_copy_out(memory, address, &sig, sizeof(sig));
}

static int portable_validate_library(const GuestMemory *memory, int fd, uint64_t address) {
    (void)memory;
    (void)fd;
    (void)address;
    return 0;
}

static int portable_immutable_code(const GuestFdResource *file) {
    (void)file;
    return 1;
}

static int portable_file_volume(const GuestFdResource *file, DarwinFileVolume *volume) {
    (void)file;
    if (!volume) return -LINUX_EINVAL;
    *volume = (DarwinFileVolume){
        .mount_flags = PORTABLE_MNT_LOCAL,
        .volume_format = 0,
        .volume_format_valid = 0,
        .extended_flags = 0,
    };
    return 0;
}

static int portable_root_device_status(uint64_t *status) {
    if (!status) return -LINUX_EINVAL;
    *status = 0;
    return 0;
}

static const HostMem *current_mem(KernelTask **task_out) {
    KernelTask *task = kernel_current;
    if (!task || !task->process || !task->process->host || !task->process->host->mem)
        return NULL;
    if (task_out) *task_out = task;
    return task->process->host->mem;
}

static int portable_reserve_guard_at(const GuestMemory *memory, uint64_t address, uint64_t size) {
    if (!memory || memory->window) return 46 /* DARWIN_KERN_NOT_SUPPORTED */;
    if (memory->fixed_backing && address < memory->fixed_end) {
        if (address < memory->fixed_start || size > memory->fixed_end - address)
            return 3 /* DARWIN_KERN_NO_SPACE */;
        return 0;
    }
    KernelTask *task = NULL;
    const HostMem *mem = current_mem(&task);
    if (!mem || !mem->map) return 46 /* DARWIN_KERN_NOT_SUPPORTED */;
    uint64_t args[6] = {
        address, size, 0,
        PORTABLE_MAP_PRIVATE | PORTABLE_MAP_ANONYMOUS | PORTABLE_MAP_FIXED_NOREPLACE,
        (uint64_t)-1, 0,
    };
    int64_t res = mem->map(task, args);
    return res < 0 ? 3 /* DARWIN_KERN_NO_SPACE */ : 0;
}

static void portable_release_guard_at(const GuestMemory *memory, uint64_t address, uint64_t size) {
    if (memory && memory->fixed_backing && address >= memory->fixed_start && address < memory->fixed_end)
        return;
    KernelTask *task = NULL;
    const HostMem *mem = current_mem(&task);
    if (mem && mem->unmap) (void)mem->unmap(task, address, size);
}

static int portable_remap_copy(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size) {
    if (!memory || !size) return 4 /* DARWIN_KERN_INVALID_ARGUMENT */;
    unsigned char buf[16384];
    for (uint64_t off = 0; off < size;) {
        size_t chunk = (size - off) < sizeof(buf) ? (size_t)(size - off) : sizeof(buf);
        if (guest_copy_in(memory, source + off, buf, chunk) ||
            guest_copy_out(memory, target + off, buf, chunk))
            return 1 /* DARWIN_KERN_INVALID_ADDRESS */;
        off += chunk;
    }
    return 0;
}

static int portable_remap_private(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size) {
    return portable_remap_copy(memory, target, source, size);
}

static int portable_remap_shared(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size,
                                 uint32_t *maximum) {
    int err = portable_remap_copy(memory, target, source, size);
    if (!err && maximum) *maximum = PORTABLE_PROT_READ | PORTABLE_PROT_WRITE | PORTABLE_PROT_EXEC;
    return err;
}

typedef struct {
    CacheMapping mapping;
    int32_t fd;
} PortableCacheSeg;

static int cmp_cache_seg(const void *a, const void *b) {
    uint64_t la = ((const PortableCacheSeg *)a)->mapping.address;
    uint64_t lb = ((const PortableCacheSeg *)b)->mapping.address;
    return (la > lb) - (la < lb);
}

static uint64_t darwin_prot_to_linux(uint32_t p) {
    return ((p & 1u) ? PORTABLE_PROT_READ : 0u) |
           ((p & 2u) ? PORTABLE_PROT_WRITE : 0u) |
           ((p & 4u) ? PORTABLE_PROT_EXEC : 0u);
}

typedef struct {
    const GuestMemory *memory;
    uint64_t start;
} PortableRebaseCtx;

static unsigned char *portable_rebase_page_at(void *ctx, uint64_t byte_offset) {
    PortableRebaseCtx *rc = ctx;
    return (unsigned char *)guest_memory_data(rc->memory, rc->start + byte_offset);
}

static uint64_t portable_pac_sign(uint64_t address, uint64_t modifier, int data_key) {
    (void)modifier;
    (void)data_key;
    return address;
}

static int portable_map_shared_cache(GuestMemory *memory, const CacheFile *files, size_t file_count,
                                     uint64_t mappings, size_t mapping_count, uint64_t *base,
                                     int *protected_code) {
    if (!memory || !files || !file_count || !mapping_count || mapping_count > DARWIN_CACHE_MAX_MAPPINGS || !base)
        return -LINUX_EINVAL;
    KernelTask *task = NULL;
    const HostMem *mem = current_mem(&task);
    if (!mem || !mem->map || !mem->unmap) return -LINUX_ENOSYS;

    PortableCacheSeg *segs = calloc(mapping_count, sizeof(*segs));
    if (!segs) return -LINUX_ENOMEM;

    const uint64_t mask = memory->page_size - 1;
    size_t idx = 0;
    int err = 0;
    for (size_t i = 0; i < file_count && !err; ++i) {
        if (!files[i].mapping_count || files[i].mapping_count > mapping_count - idx) {
            err = -LINUX_EINVAL;
            break;
        }
        for (uint32_t j = 0; j < files[i].mapping_count; ++j, ++idx) {
            CacheMapping *m = &segs[idx].mapping;
            if (guest_copy_in(memory, mappings + idx * sizeof(*m), m, sizeof(*m))) {
                err = -LINUX_EFAULT;
                break;
            }
            if (!m->size || ((m->address | m->size) & mask)) {
                err = -LINUX_EINVAL;
                break;
            }
            segs[idx].fd = files[i].fd;
        }
    }
    if (!err && idx != mapping_count) err = -LINUX_EINVAL;
    if (err) {
        free(segs);
        return err;
    }

    qsort(segs, mapping_count, sizeof(*segs), cmp_cache_seg);
    uint64_t first = segs[0].mapping.address;
    uint64_t last_end = segs[mapping_count - 1].mapping.address + segs[mapping_count - 1].mapping.size;
    if (last_end <= first) {
        free(segs);
        return -LINUX_EINVAL;
    }
    uint64_t span = last_end - first;

    uint64_t reserve_args[6] = {
        0, span, 0, PORTABLE_MAP_PRIVATE | PORTABLE_MAP_ANONYMOUS, (uint64_t)-1, 0,
    };
    int64_t chosen = mem->map(task, reserve_args);
    if (chosen < 0) {
        free(segs);
        return (int)chosen;
    }

    // Pass 1: map every cache segment (and copy inline data for fd == -1).
    for (size_t i = 0; i < mapping_count; ++i) {
        const CacheMapping *m = &segs[i].mapping;
        uint64_t dest = (uint64_t)chosen + (m->address - first);
        uint64_t prot = darwin_prot_to_linux(m->init_prot);
        uint64_t map_prot = (m->slide_size || segs[i].fd < 0)
                                ? (prot | PORTABLE_PROT_READ | PORTABLE_PROT_WRITE)
                                : prot;
        uint64_t flags = PORTABLE_MAP_PRIVATE | PORTABLE_MAP_FIXED |
                         (segs[i].fd < 0 ? PORTABLE_MAP_ANONYMOUS : 0u);
        uint64_t args[6] = {
            dest, m->size, map_prot, flags,
            segs[i].fd < 0 ? (uint64_t)-1 : (uint64_t)segs[i].fd,
            segs[i].fd < 0 ? 0 : m->file_offset,
        };
        int64_t res = mem->map(task, args);
        if (res < 0) {
            err = (int)res;
            break;
        }
        if (segs[i].fd < 0) {
            unsigned char buf[16384];
            for (uint64_t off = 0; off < m->size;) {
                size_t chunk = (m->size - off) < sizeof(buf) ? (size_t)(m->size - off) : sizeof(buf);
                if (guest_copy_in(memory, m->file_offset + off, buf, chunk) ||
                    guest_copy_out(memory, dest + off, buf, chunk)) {
                    err = -LINUX_EFAULT;
                    break;
                }
                off += chunk;
            }
            if (err) break;
        }
    }

    // Pass 2: rebase slid segments (slide_address lies in one of the mapped LINKEDIT segments).
    for (size_t i = 0; !err && i < mapping_count; ++i) {
        const CacheMapping *m = &segs[i].mapping;
        if (!m->slide_size) continue;
        if (m->slide_address < first || m->slide_address - first > span ||
            m->slide_size > span - (m->slide_address - first)) {
            err = -LINUX_ENOEXEC;
            break;
        }
        uint64_t dest = (uint64_t)chosen + (m->address - first);
        uint64_t info_guest = (uint64_t)chosen + (m->slide_address - first);
        unsigned char *info_buf = malloc((size_t)m->slide_size);
        if (!info_buf) {
            err = -LINUX_ENOMEM;
            break;
        }
        if (guest_copy_in(memory, info_guest, info_buf, (size_t)m->slide_size)) {
            free(info_buf);
            err = -LINUX_EFAULT;
            break;
        }
        PortableRebaseCtx rctx = {.memory = memory, .start = dest};
        if (darwin_cache_rebase_v5_pages(portable_rebase_page_at, &rctx, (size_t)m->size,
                                         info_buf, (size_t)m->slide_size,
                                         first, (uintptr_t)chosen, span, portable_pac_sign) != 0) {
            free(info_buf);
            err = -LINUX_EINVAL;
            break;
        }
        free(info_buf);
    }

    // Pass 3: restore final segment protections.
    for (size_t i = 0; !err && i < mapping_count; ++i) {
        const CacheMapping *m = &segs[i].mapping;
        if (!m->slide_size && segs[i].fd >= 0) continue;
        uint64_t dest = (uint64_t)chosen + (m->address - first);
        uint64_t prot = darwin_prot_to_linux(m->init_prot);
        if (mem->protect) (void)mem->protect(task, dest, m->size, prot);
    }

    if (err) {
        (void)mem->unmap(task, (uint64_t)chosen, span);
        free(segs);
        return err;
    }

    *base = (uint64_t)chosen;
    if (protected_code) *protected_code = 0;
    free(segs);
    return 0;
}

static int portable_futex_wait_until(const GuestMemory *memory, uint64_t address, uint32_t expected,
                                     const KernelTimespec *deadline, uint32_t tid) {
    (void)tid;
    KernelTask *task = kernel_current;
    if (!task || !task->process || !task->process->futex_words || !task->process->futex_words->wait)
        return -LINUX_ENOSYS;
    return task->process->futex_words->wait(task->process->futex_words, task, memory, address, expected, deadline, 0);
}

static void portable_unlock_before_wait(void) {
    kernel_block_begin_current();
}

static void portable_lock_after_wait(void) {
    kernel_block_end_current();
}

const DarwinHost darwin_portable_host = {
    .sysctl_mib = portable_sysctl_mib,
    .sysctl_read = portable_sysctl_read,
    .read_host_info = portable_read_host_info,
    .read_host_statistics = portable_read_host_statistics,
    .timebase = portable_timebase,
    .absolute_ticks = portable_ticks,
    .continuous_ticks = portable_ticks,
    .entropy = portable_entropy,
    .register_signature = portable_register_signature,
    .validate_library = portable_validate_library,
    .immutable_code = portable_immutable_code,
    .file_volume = portable_file_volume,
    .root_device_status = portable_root_device_status,
    .map_shared_cache = portable_map_shared_cache,
    .unlock_before_wait = portable_unlock_before_wait,
    .lock_after_wait = portable_lock_after_wait,
    .reserve_guard_at = portable_reserve_guard_at,
    .release_guard_at = portable_release_guard_at,
    .remap_private = portable_remap_private,
    .remap_shared = portable_remap_shared,
    .futex_wait_until = portable_futex_wait_until,
    .gpu_backend = &kernel_gpu_soft_backend,
};

void kernel_darwin_host_with_defaults(const DarwinHost *overrides, DarwinHost *out) {
    if (!out) return;
    DarwinHost merged = darwin_portable_host;
    if (overrides) {
        const uintptr_t *src = (const uintptr_t *)overrides;
        uintptr_t *dst = (uintptr_t *)&merged;
        size_t slots = sizeof(DarwinHost) / sizeof(uintptr_t);
        for (size_t i = 0; i < slots; ++i) {
            if (src[i]) dst[i] = src[i];
        }
    }
    *out = merged;
}
