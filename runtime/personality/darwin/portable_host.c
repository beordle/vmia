// Host-independent DarwinHost callbacks for non-macOS workers (darwin_portable_host.h).
// Pure core/: no host system headers.

#include "personality/darwin/portable_host.h"
#include "personality/darwin/internal.h"
#include "personality/darwin/state.h"
#include "abi/darwin/cache.h"
#include "core/event/futex.h"
#include "core/fd/files.h"
#include "core/fs/kernfs.h"
#include "core/host.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <stdint.h>
#include <stdio.h>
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

#if defined(__aarch64__)
static uint64_t portable_gcd_u64(uint64_t a, uint64_t b) {
    while (b) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1;
}
#endif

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
    // Apple Silicon macOS arm64 binaries (including libswift_Concurrency's
    // swift_dispatchEnqueueWithDeadline) hardcode the 24 MHz Apple timebase
    // (125/3 ns per tick). Match it on non-AArch64 hosts so Swift Task.sleep
    // and dispatch_after deadlines agree with mach_continuous_time / CNTVCT_EL0.
    result[0] = 125;
    result[1] = 3;
    return 0;
}

static uint64_t portable_ticks(void) {
#if defined(__aarch64__)
    return kernel_clock_cntvct();
#else
    return (uint64_t)((__uint128_t)(uint64_t)kernel_clock_monotonic_ns() * 3u / 125u);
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
        const int32_t cpus = kernel_online_cpus();
        result[0] = cpus;                // max_cpus
        result[1] = cpus;                // avail_cpus
        result[2] = (int32_t)(1u << 31); // memory_size (capped 32-bit)
        result[3] = 0x0100000c;          // CPU_TYPE_ARM64
        result[4] = 1;                   // CPU_SUBTYPE_ARM64_V8
        result[5] = 0;                   // cpu_threadtype
        result[6] = cpus;                // physical_cpu
        result[7] = cpus;                // physical_cpu_max
        result[8] = cpus;                // logical_cpu
        result[9] = cpus;                // logical_cpu_max
        uint64_t max_mem = (uint64_t)KERNEL_RAM_KB * 1024;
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
        {"hw.product", 6, 127},
        {"hw.targettype", 6, 128},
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
    if (!strcmp(name, "kern.bootargs")) return copy_sysctl_str("", data, size);
    if (!strcmp(name, "hw.machine")) return copy_sysctl_str("arm64", data, size);
    if (!strcmp(name, "hw.model") || !strcmp(name, "hw.product")) return copy_sysctl_str("VirtualMac2,1", data, size);
    if (!strcmp(name, "hw.targettype")) return copy_sysctl_str("J314c", data, size);
    if (!strcmp(name, "hw.ncpu") || !strcmp(name, "hw.activecpu") ||
        !strcmp(name, "hw.logicalcpu") || !strcmp(name, "hw.logicalcpu_max") ||
        !strcmp(name, "hw.physicalcpu") || !strcmp(name, "hw.physicalcpu_max")) {
        int32_t v = kernel_online_cpus();
        return copy_sysctl_val(&v, sizeof(v), data, size);
    }
    if (!strcmp(name, "hw.pagesize") || !strcmp(name, "vm.pagesize")) {
        int32_t v = kernel_current && kernel_current->process->memory
                        ? (int32_t)kernel_current->process->memory->page_size
                        : 4096;
        return copy_sysctl_val(&v, sizeof(v), data, size);
    }
    if (!strcmp(name, "hw.memsize")) {
        uint64_t v = (uint64_t)KERNEL_RAM_KB * 1024;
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
    (void)volume;
    // Defer to darwin_fs.c's portable fallback so /System/* reports
    // DARWIN_MNT_RDONLY | DARWIN_MNT_ROOTFS and DARWIN_VOL_CAP_FMT_SEALED.
    return -LINUX_EOPNOTSUPP;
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
    uint64_t template_off;
} PortableCacheSeg;

enum { DSC_SLIDE_MAGIC = 0x564d494144534331ULL }; // "VMIADSC1"

typedef struct {
    uint64_t magic;
    uint64_t cache_key;
    uint64_t chosen_base;
    uint64_t total_size;
    uint32_t slid_count;
    uint32_t page_size;
} DscSlideHeader;

static uint64_t dsc_fnv1a(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = data;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

// The numbers of a key, each as its little-endian bytes.
static uint64_t dsc_fnv1a_u64(uint64_t h, const uint64_t *values, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        for (unsigned shift = 0; shift < 64; shift += 8) {
            h ^= values[i] >> shift & 0xffu;
            h *= UINT64_C(1099511628211);
        }
    }
    return h;
}

static uint64_t darwin_prot_to_linux(uint32_t p) {
    return ((p & 1u) ? PORTABLE_PROT_READ : 0u) |
           ((p & 2u) ? PORTABLE_PROT_WRITE : 0u) |
           ((p & 4u) ? PORTABLE_PROT_EXEC : 0u);
}

static int dsc_pwrite_all(const GuestFdResource *res, const void *buf, size_t len, int64_t off) {
    if (!res || !res->ops || !res->ops->pwrite) return -1;
    const unsigned char *p = buf;
    size_t done = 0;
    while (done < len) {
        int64_t n = res->ops->pwrite(res->metadata, p + done, len - done, off + (int64_t)done);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int dsc_pread_all(const GuestFdResource *res, void *buf, size_t len, int64_t off) {
    if (!res || !res->ops || !res->ops->pread) return -1;
    unsigned char *p = buf;
    size_t done = 0;
    while (done < len) {
        int64_t n = res->ops->pread(res->metadata, p + done, len - done, off + (int64_t)done);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

// Try to map all slid segments directly from a pre-slid template file in guest /tmp.
// Returns 1 on full cache hit, 0 on cache miss (leaving slid segments untouched).
static int dsc_try_map_template(KernelTask *task, const HostMem *mem,
                                const PortableCacheSeg *segs, size_t mapping_count,
                                uint64_t first, uint64_t chosen, uint64_t cache_key,
                                uint64_t total_size, uint32_t slid_count, uint32_t page_size,
                                const char *final_path) {
    if (!mem->map || !slid_count || !task->process->files || !task->process->files->table) return 0;
    KernelPath kp;
    if (kernel_path_resolve(task->process->files, KERNEL_AT_FDCWD, final_path, 0, &kp) != 0)
        return 0;
    int hit = 0;
    if (kp.mount && kp.mount->ops && kp.mount->ops->open) {
        KernelOpened opened = {0};
        if (kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened) == 0) {
            const GuestFdResource *res = kernel_opened_resource(&opened);
            DscSlideHeader hdr = {0};
            if (res && dsc_pread_all(res, &hdr, sizeof(hdr), 0) == 0 &&
                hdr.magic == DSC_SLIDE_MAGIC && hdr.cache_key == cache_key &&
                hdr.chosen_base == chosen && hdr.total_size == total_size &&
                hdr.slid_count == slid_count && hdr.page_size == page_size) {
                int tfd = kernel_files_install(task->process->files->table, &opened,
                                               KOPEN_RDONLY | KOPEN_CLOEXEC);
                if (tfd >= 0) {
                    int ok = 1;
                    for (size_t i = 0; i < mapping_count; ++i) {
                        const CacheMapping *m = &segs[i].mapping;
                        if (!m->slide_size) continue;
                        uint64_t dest = chosen + (m->address - first);
                        uint64_t prot = darwin_prot_to_linux(m->init_prot);
                        uint64_t args[6] = {
                            dest, m->size, prot, PORTABLE_MAP_PRIVATE | PORTABLE_MAP_FIXED,
                            (uint64_t)tfd, segs[i].template_off,
                        };
                        if (mem->map(task, args) < 0) {
                            ok = 0;
                            break;
                        }
                    }
                    guest_fd_close(task->process->files->table, tfd);
                    hit = ok;
                } else {
                    kernel_opened_release(&opened);
                }
            } else {
                kernel_opened_release(&opened);
            }
        }
    }
    kernel_path_release(&kp);
    return hit;
}

// Persist rebased slid segments to a cross-process template file and immediately remap them
// with MAP_PRIVATE|MAP_FIXED so even the first process drops its 300+ MB COW dirty footprint.
static int dsc_publish_and_remap_template(KernelTask *task, const GuestMemory *memory,
                                          const HostMem *mem, const PortableCacheSeg *segs,
                                          size_t mapping_count, uint64_t first, uint64_t chosen,
                                          uint64_t cache_key, uint64_t total_size,
                                          uint32_t slid_count, uint32_t page_size,
                                          const char *final_path) {
    if (!mem->map || !slid_count || !task->process->files || !task->process->files->table) return 0;
    char tmp_path[128];
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/.vmia-dsc-%016llx.%d.tmp",
             (unsigned long long)cache_key, (int)task->process->pid);
    KernelPath tmp_kp;
    if (kernel_path_resolve(task->process->files, KERNEL_AT_FDCWD, tmp_path, KERNEL_PATH_ENTRY, &tmp_kp) != 0)
        return 0;
    int wrote = 0;
    if (tmp_kp.mount && tmp_kp.mount->ops && tmp_kp.mount->ops->open && tmp_kp.mount->ops->rename) {
        KernelOpened opened = {0};
        KernelChange leaving;
        kernel_path_changing(&tmp_kp, &leaving);
        if (tmp_kp.mount->ops->open(tmp_kp.mount->fs, tmp_kp.node, tmp_kp.rest,
                                    KOPEN_RDWR | KOPEN_CREAT | KOPEN_TRUNC, 0644, NULL, &opened) == 0) {
            const GuestFdResource *res = kernel_opened_resource(&opened);
            DscSlideHeader hdr = {
                .magic = DSC_SLIDE_MAGIC,
                .cache_key = cache_key,
                .chosen_base = chosen,
                .total_size = total_size,
                .slid_count = slid_count,
                .page_size = page_size,
            };
            enum { CHUNK = 262144 };
            unsigned char *stage = malloc(CHUNK);
            if (res && stage && dsc_pwrite_all(res, &hdr, sizeof(hdr), 0) == 0) {
                wrote = 1;
                for (size_t i = 0; i < mapping_count && wrote; ++i) {
                    const CacheMapping *m = &segs[i].mapping;
                    if (!m->slide_size) continue;
                    uint64_t src = chosen + (m->address - first);
                    for (uint64_t off = 0; off < m->size;) {
                        size_t n = (m->size - off) < CHUNK ? (size_t)(m->size - off) : CHUNK;
                        if (guest_copy_in(memory, src + off, stage, n) ||
                            dsc_pwrite_all(res, stage, n, (int64_t)(segs[i].template_off + off)) != 0) {
                            wrote = 0;
                            break;
                        }
                        off += n;
                    }
                }
            }
            free(stage);
            kernel_opened_release(&opened);
            if (wrote) {
                KernelPath dst_kp;
                if (kernel_path_resolve(task->process->files, KERNEL_AT_FDCWD, final_path,
                                        KERNEL_PATH_ENTRY, &dst_kp) == 0) {
                    KernelChange arriving;
                    kernel_path_changing(&dst_kp, &arriving);
                    int error = dst_kp.mount != tmp_kp.mount
                                    ? -LINUX_EXDEV
                                    : tmp_kp.mount->ops->rename(tmp_kp.mount->fs, tmp_kp.node, tmp_kp.rest,
                                                                dst_kp.node, dst_kp.rest, 0);
                    kernel_path_change_end(&dst_kp, &arriving, error);
                    if (error) wrote = 0;
                    kernel_path_release(&dst_kp);
                } else {
                    wrote = 0;
                }
            }
            if (!wrote && tmp_kp.mount->ops->unlink) {
                (void)tmp_kp.mount->ops->unlink(tmp_kp.mount->fs, tmp_kp.node, tmp_kp.rest, 0);
            }
        }
        // The temporary file came and went, one way or another.
        kernel_path_change_end(&tmp_kp, &leaving, 0);
    }
    kernel_path_release(&tmp_kp);
    if (!wrote) return 0;
    return dsc_try_map_template(task, mem, segs, mapping_count, first, chosen, cache_key,
                                total_size, slid_count, page_size, final_path);
}

static int cmp_cache_seg(const void *a, const void *b) {
    uint64_t la = ((const PortableCacheSeg *)a)->mapping.address;
    uint64_t lb = ((const PortableCacheSeg *)b)->mapping.address;
    return (la > lb) - (la < lb);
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

    // Prefer a stable virtual hint address so multiple launches and processes share the
    // same pre-slid dyld_shared_cache template file (no MAP_FIXED: falls back if occupied).
    uint64_t reserve_args[6] = {
        UINT64_C(0x7800000000), span, 0, PORTABLE_MAP_PRIVATE | PORTABLE_MAP_ANONYMOUS, (uint64_t)-1, 0,
    };
    int64_t chosen = mem->map(task, reserve_args);
    if (chosen < 0) {
        free(segs);
        return (int)chosen;
    }

    // Pass 1a: map all non-slid segments (__TEXT, __LINKEDIT, __OBJC_RO, inline regions).
    uint32_t slid_count = 0;
    uint64_t template_cursor = memory->page_size;
    for (size_t i = 0; i < mapping_count; ++i) {
        const CacheMapping *m = &segs[i].mapping;
        if (m->slide_size) {
            segs[i].template_off = template_cursor;
            template_cursor += (m->size + mask) & ~mask;
            ++slid_count;
            continue;
        }
        uint64_t dest = (uint64_t)chosen + (m->address - first);
        uint64_t prot = darwin_prot_to_linux(m->init_prot);
        uint64_t map_prot = (segs[i].fd < 0) ? (prot | PORTABLE_PROT_READ | PORTABLE_PROT_WRITE) : prot;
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

    // Compute deterministic template key from (chosen, first, span, cache header, slid layout).
    uint64_t cache_key = UINT64_C(14695981039346656037);
    char template_path[128] = {0};
    int template_hit = 0;
    if (!err && slid_count > 0) {
        uint64_t meta[4] = {(uint64_t)chosen, first, span, (uint64_t)mapping_count};
        cache_key = dsc_fnv1a_u64(cache_key, meta, sizeof(meta) / sizeof(*meta));
        unsigned char dsc_hdr[64] = {0};
        if (guest_copy_in(memory, (uint64_t)chosen, dsc_hdr, sizeof(dsc_hdr)) == 0)
            cache_key = dsc_fnv1a(cache_key, dsc_hdr, sizeof(dsc_hdr));
        for (size_t i = 0; i < mapping_count; ++i) {
            if (!segs[i].mapping.slide_size) continue;
            uint64_t mvals[6] = {
                segs[i].mapping.address,
                segs[i].mapping.size,
                segs[i].mapping.file_offset,
                segs[i].mapping.slide_size,
                segs[i].mapping.slide_address,
                ((uint64_t)segs[i].mapping.max_prot << 32) | segs[i].mapping.init_prot,
            };
            cache_key = dsc_fnv1a_u64(cache_key, mvals, sizeof(mvals) / sizeof(*mvals));
        }
        snprintf(template_path, sizeof(template_path), "/tmp/.vmia-dsc-%016llx.slide",
                 (unsigned long long)cache_key);
        template_hit = dsc_try_map_template(task, mem, segs, mapping_count, first, (uint64_t)chosen,
                                            cache_key, template_cursor, slid_count,
                                            (uint32_t)memory->page_size, template_path);
    }

    // Pass 1b + Pass 2 (cold cache miss only): map slid segments RW and rebase them.
    for (size_t i = 0; !err && !template_hit && i < mapping_count; ++i) {
        const CacheMapping *m = &segs[i].mapping;
        if (!m->slide_size) continue;
        uint64_t dest = (uint64_t)chosen + (m->address - first);
        uint64_t prot = darwin_prot_to_linux(m->init_prot) | PORTABLE_PROT_READ | PORTABLE_PROT_WRITE;
        uint64_t flags = PORTABLE_MAP_PRIVATE | PORTABLE_MAP_FIXED |
                         (segs[i].fd < 0 ? PORTABLE_MAP_ANONYMOUS : 0u);
        uint64_t args[6] = {
            dest, m->size, prot, flags,
            segs[i].fd < 0 ? (uint64_t)-1 : (uint64_t)segs[i].fd,
            segs[i].fd < 0 ? 0 : m->file_offset,
        };
        int64_t res = mem->map(task, args);
        if (res < 0) {
            err = (int)res;
            break;
        }
    }

    // Pass 2: rebase slid segments (slide_address lies in one of the mapped LINKEDIT segments).
    for (size_t i = 0; !err && !template_hit && i < mapping_count; ++i) {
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

    if (!err && !template_hit && slid_count > 0 && template_path[0]) {
        template_hit = dsc_publish_and_remap_template(
            task, memory, mem, segs, mapping_count, first, (uint64_t)chosen, cache_key,
            template_cursor, slid_count, (uint32_t)memory->page_size, template_path);
    }

    // Pass 3: restore final segment protections for any segment not already mapped with final prot.
    for (size_t i = 0; !err && i < mapping_count; ++i) {
        const CacheMapping *m = &segs[i].mapping;
        if (m->slide_size && template_hit) continue;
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

    // Record shared-cache segment backings so Darwin snapshot save emits zero-copy
    // REGION_RO_FILE / REGION_RO_FILE_REBASED / REGION_RW_FILE_REBASED records instead
    // of dumping the entire ~1.7 GiB dyld_shared_cache as anonymous pages.
    KernelProcess *proc = task ? task->process : NULL;
    DarwinAbiState *dstate = proc ? kernel_darwin_state(proc) : NULL;
    if (dstate) {
        dstate->cache_backing_count = 0;
        for (size_t i = 0; i < mapping_count && dstate->cache_backing_count < DARWIN_CACHE_BACKINGS_MAX; ++i) {
            const CacheMapping *m = &segs[i].mapping;
            if (!(m->init_prot & PORTABLE_PROT_READ) || segs[i].fd < 0) continue;
            char fpath[256] = "";
            if (darwin_fd_guest_path(task, segs[i].fd, fpath, sizeof(fpath)) != 0 || fpath[0] != '/') continue;

            DarwinCacheBacking *b = &dstate->cache_backings[dstate->cache_backing_count];
            memset(b, 0, sizeof(*b));
            b->guest_start = (uint64_t)chosen + (m->address - first);
            b->size = m->size;
            b->file_offset = m->file_offset;
            b->writable = (m->init_prot & PORTABLE_PROT_WRITE) ? 1u : 0u;
            snprintf(b->path, sizeof(b->path), "%s", fpath);
            int ok = 1;
            if (m->slide_size) {
                ok = 0;
                for (size_t j = 0; j < mapping_count; ++j) {
                    const CacheMapping *fm = &segs[j].mapping;
                    if (segs[j].fd >= 0 && (fm->init_prot & PORTABLE_PROT_READ) &&
                        m->slide_address >= fm->address && m->slide_size <= fm->size &&
                        m->slide_address - fm->address <= fm->size - m->slide_size) {
                        char spath[256] = "";
                        if (darwin_fd_guest_path(task, segs[j].fd, spath, sizeof(spath)) == 0 && spath[0] == '/') {
                            b->slide_info_offset = fm->file_offset + (m->slide_address - fm->address);
                            b->slide_info_size = m->slide_size;
                            b->cache_first = first;
                            b->cache_guest_base = (uint64_t)chosen;
                            b->cache_span = span;
                            snprintf(b->slide_info_path, sizeof(b->slide_info_path), "%s", spath);
                            ok = 1;
                        }
                        break;
                    }
                }
            }
            if (ok) dstate->cache_backing_count++;
        }
    }

    *base = (uint64_t)chosen;
    if (protected_code) *protected_code = 1;
    free(segs);
    return 0;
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
