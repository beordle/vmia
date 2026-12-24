#if defined(__aarch64__)

#include "host/linux/darwin_host.h"
#include "abi/darwin/cache.h"
#include "core/event/kernel_lock.h"
#include "core/fd/fd_table.h"
#include "core/fd/sys_file.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/task.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_file.h"

#include <errno.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>

static LinuxDarwinThreadStartFn g_thread_start;
static LinuxDarwinSpawnFn g_spawn;

void linux_darwin_set_thread_start(LinuxDarwinThreadStartFn fn) { g_thread_start = fn; }
void linux_darwin_set_spawn(LinuxDarwinSpawnFn fn) { g_spawn = fn; }

static int64_t host_spawn(struct KernelTask *task, const DarwinSpawnRequest *request) {
    if (g_spawn) return g_spawn(task, request);
    return -LINUX_ENOSYS;
}

static int host_sysctl_mib(const char *name, int *mib, size_t *count) {
    if (!name || !mib || !count || *count < 2) return -LINUX_EINVAL;
    static const struct {
        const char *name;
        int m0, m1;
    } table[] = {
        {"kern.ostype", 1, 1},
        {"kern.osrelease", 1, 2},
        {"kern.osrev", 1, 3},
        {"kern.version", 1, 4},
        {"kern.maxvnodes", 1, 5},
        {"kern.maxproc", 1, 6},
        {"kern.maxfiles", 1, 7},
        {"kern.argmax", 1, 8},
        {"kern.hostname", 1, 10},
        {"kern.hostid", 1, 11},
        {"kern.ngroups", 1, 18},
        {"kern.boottime", 1, 21},
        {"kern.usrstack64", 1, 59},
        {"kern.osversion", 1, 65},
        {"kern.bootargs", 1, 1001},
        {"kern.osproductversion", 1, 1002},
        {"kern.osreleasetype", 1, 1003},
        {"kern.iossupportversion", 1, 1004},
        {"hw.machine", 6, 1},
        {"hw.model", 6, 2},
        {"hw.ncpu", 6, 3},
        {"hw.pagesize", 6, 1000},
        {"hw.pagesize_compat", 6, 7},
        {"hw.pagesize32", 6, 1001},
        {"hw.memsize", 6, 24},
        {"hw.activecpu", 6, 25},
        {"hw.target", 6, 26},
        {"hw.logicalcpu", 6, 1002},
        {"hw.physicalcpu", 6, 1003},
        {"hw.logicalcpu_max", 6, 1004},
        {"hw.physicalcpu_max", 6, 1005},
        {"hw.cachelinesize", 6, 16},
        {"hw.l1icachesize", 6, 17},
        {"hw.l1dcachesize", 6, 18},
        {"hw.l2cachesize", 6, 20},
        {"hw.cputype", 6, 108},
        {"hw.cpusubtype", 6, 109},
        {"hw.cpu64bit_capable", 6, 110},
        {"hw.cpufamily", 6, 111},
        {"hw.nperflevels", 6, 1006},
        {"vm.pagesize", 2, 1001},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (!strcmp(name, table[i].name)) {
            mib[0] = table[i].m0;
            mib[1] = table[i].m1;
            *count = 2;
            return 0;
        }
    }
    return -LINUX_ENOENT;
}

static int host_sysctl_str(const char *val, void *data, size_t *size) {
    size_t len = strlen(val) + 1;
    if (data && *size < len) {
        memcpy(data, val, *size);
        *size = len;
        return -LINUX_ENOMEM;
    }
    if (data) memcpy(data, val, len);
    *size = len;
    return 0;
}

static int host_sysctl_i32(int32_t v, void *data, size_t *size) {
    if (data && *size >= sizeof(v)) memcpy(data, &v, sizeof(v));
    *size = sizeof(v);
    return 0;
}

static int host_sysctl_u64(uint64_t v, void *data, size_t *size) {
    if (data && *size >= sizeof(v)) memcpy(data, &v, sizeof(v));
    *size = sizeof(v);
    return 0;
}

static int host_sysctl_read(const char *name, void *data, size_t *size) {
    if (!name || !size) return -LINUX_EINVAL;
    if (linux_trace_mask()) dprintf(STDERR_FILENO, "[darwin-sysctl-hit] %s\n", name);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (!strcmp(name, "hw.ncpu") || !strcmp(name, "hw.logicalcpu") || !strcmp(name, "hw.physicalcpu") ||
        !strcmp(name, "hw.activecpu") || !strcmp(name, "hw.logicalcpu_max") || !strcmp(name, "hw.physicalcpu_max") ||
        !strcmp(name, "hw.nperflevels")) {
        return host_sysctl_i32(!strcmp(name, "hw.nperflevels") ? 1 : (int32_t)ncpu, data, size);
    }
    if (!strcmp(name, "hw.pagesize") || !strcmp(name, "vm.pagesize")) return host_sysctl_i32(16384, data, size);
    if (!strcmp(name, "hw.pagesize32")) return host_sysctl_i32(16384, data, size);
    if (!strcmp(name, "hw.cputype")) return host_sysctl_i32(0x0100000c, data, size);
    if (!strcmp(name, "hw.cpusubtype")) return host_sysctl_i32(0, data, size);
    if (!strcmp(name, "hw.cpufamily")) return host_sysctl_i32(0xda33d83d, data, size);
    if (!strcmp(name, "hw.memsize") || !strcmp(name, "hw.memsize_usable")) {
        struct sysinfo si;
        uint64_t v = UINT64_C(4) << 30;
        if (sysinfo(&si) == 0) v = (uint64_t)si.totalram * (uint64_t)si.mem_unit;
        return host_sysctl_u64(v, data, size);
    }
    if (!strcmp(name, "hw.cachelinesize")) return host_sysctl_u64(64, data, size);
    if (!strcmp(name, "hw.l1icachesize") || !strcmp(name, "hw.l1dcachesize")) return host_sysctl_u64(65536, data, size);
    if (!strcmp(name, "hw.l2cachesize")) return host_sysctl_u64(4 * 1024 * 1024, data, size);
    if (!strcmp(name, "hw.machine")) return host_sysctl_str("arm64", data, size);
    if (!strcmp(name, "hw.model") || !strcmp(name, "hw.target")) return host_sysctl_str("iPhone17,1", data, size);
    if (!strcmp(name, "kern.ostype")) return host_sysctl_str("Darwin", data, size);
    if (!strcmp(name, "kern.osrelease")) return host_sysctl_str("25.1.0", data, size);
    if (!strcmp(name, "kern.osversion")) return host_sysctl_str("23B86", data, size);
    if (!strcmp(name, "kern.osproductversion")) return host_sysctl_str("26.1", data, size);
    if (!strcmp(name, "kern.version")) return host_sysctl_str("Darwin Kernel Version 25.1.0: VMIA ARM64", data, size);
    if (!strcmp(name, "kern.bootargs")) return host_sysctl_str("", data, size);
    if (!strcmp(name, "kern.maxproc") || !strcmp(name, "kern.maxfiles")) return host_sysctl_i32(4096, data, size);
    if (!strcmp(name, "kern.argmax")) return host_sysctl_i32(1048576, data, size);
    if (!strcmp(name, "kern.ngroups")) return host_sysctl_i32(16, data, size);
    if (!strcmp(name, "kern.monotonic.supported") || !strcmp(name, "kern.secure_kernel") ||
        !strcmp(name, "kern.development") || !strcmp(name, "security.mac.amfi.developer_mode_status"))
        return host_sysctl_i32(0, data, size);
    if (!strncmp(name, "hw.optional.", 12)) return host_sysctl_i32(0, data, size);
    if (!strcmp(name, "vm.page_free_count")) return host_sysctl_i32(65536, data, size);
    if (linux_trace_mask()) dprintf(STDERR_FILENO, "[darwin-sysctl-miss] %s\n", name);
    return -LINUX_ENOENT;
}

static int host_read_host_info(int32_t flavor, int32_t result[12]) {
    memset(result, 0, 12 * sizeof(int32_t));
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    struct sysinfo si;
    uint64_t mem = UINT64_C(4) << 30;
    if (sysinfo(&si) == 0) mem = (uint64_t)si.totalram * (uint64_t)si.mem_unit;
    if (flavor == 1) { // HOST_BASIC_INFO
        result[0] = (int32_t)ncpu;      // max_cpus
        result[1] = (int32_t)ncpu;      // avail_cpus
        result[2] = (int32_t)(mem > 0x7fffffffu ? 0x7fffffffu : mem); // memory_size (32-bit clamped)
        result[3] = 0x0100000c;         // CPU_TYPE_ARM64
        result[4] = 0;                  // CPU_SUBTYPE_ARM64_ALL
        result[5] = 0;                  // cpu_threadtype
        result[6] = (int32_t)ncpu;      // physical_cpu
        result[7] = (int32_t)ncpu;      // physical_cpu_max
        result[8] = (int32_t)ncpu;      // logical_cpu
        result[9] = (int32_t)ncpu;      // logical_cpu_max
        result[10] = (int32_t)(mem & 0xffffffffu);
        result[11] = (int32_t)(mem >> 32);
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
        result[4] = 0;  // depressed_priority
        result[5] = 63; // maximum_priority
        result[6] = 0;  // minimum_priority
        result[7] = 63; // max_priority
        return 0;
    }
    if (flavor == 9) { // HOST_PREFERRED_USER_ARCH
        result[0] = 0x0100000c; // CPU_TYPE_ARM64
        result[1] = 0;          // CPU_SUBTYPE_ARM64_ALL
        return 0;
    }
    return -LINUX_EINVAL;
}

static int host_timebase(uint32_t result[2]) {
    uint64_t freq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0) {
        result[0] = 1;
        result[1] = 1;
        return 0;
    }
    // Convert ticks to ns: ns = ticks * 1e9 / freq; reduce fraction by gcd.
    uint64_t num = UINT64_C(1000000000);
    uint64_t den = freq;
    while (den != 0) {
        uint64_t t = num % den;
        num = den;
        den = t;
    }
    uint64_t g = num ? num : 1;
    result[0] = (uint32_t)(UINT64_C(1000000000) / g);
    result[1] = (uint32_t)(freq / g);
    return 0;
}

static uint64_t host_absolute_ticks(void) {
    uint64_t cnt = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
    return cnt;
}

static uint64_t host_continuous_ticks(void) {
    return host_absolute_ticks();
}

static void host_entropy(void *data, size_t size) {
    unsigned char *p = data;
    size_t done = 0;
    while (done < size) {
        ssize_t n = getrandom(p + done, size - done, 0);
        if (n > 0) {
            done += (size_t)n;
        } else if (errno != EINTR) {
            memset(p + done, 0x5a, size - done);
            break;
        }
    }
}

enum { LINUX_DARWIN_INO_CACHE = 16384 };
static struct {
    uint64_t ino;
    char path[512];
} g_ino_cache[LINUX_DARWIN_INO_CACHE];
static unsigned g_ino_cache_next;

void linux_darwin_record_open(struct KernelTask *task, int guest_fd, uint64_t guest_path_addr) {
    if (!task || !task->process || !task->process->files || !task->process->files->table ||
        !task->process->memory || guest_fd < 0 || !guest_path_addr)
        return;
    const GuestFdResource *res = guest_fd_get(task->process->files->table, guest_fd);
    if (!res || !res->ops || !res->ops->stat) return;
    KernelStat kst = {0};
    if (res->ops->stat(res->metadata, &kst) != 0 || !kst.ino) return;
    char gpath[512];
    if (guest_copy_string(task->process->memory, guest_path_addr, gpath, sizeof(gpath)) != 0 || !gpath[0]) return;
    for (size_t i = 0; i < LINUX_DARWIN_INO_CACHE; ++i) {
        if (g_ino_cache[i].ino == kst.ino) {
            snprintf(g_ino_cache[i].path, sizeof(g_ino_cache[i].path), "%s", gpath);
            return;
        }
    }
    unsigned slot = g_ino_cache_next++ & (LINUX_DARWIN_INO_CACHE - 1u);
    g_ino_cache[slot].ino = kst.ino;
    snprintf(g_ino_cache[slot].path, sizeof(g_ino_cache[slot].path), "%s", gpath);
}

static void record_guest_fd_ino(int guest_fd) {
    KernelTask *task = kernel_current;
    if (!task || !task->process || !task->process->files || !task->process->files->table) return;
    const GuestFdResource *res = guest_fd_get(task->process->files->table, guest_fd);
    if (!res) return;
    int hfd = host_file_fd(res);
    if (hfd < 0) return;
    struct stat st;
    char gpath[512];
    if (fstat(hfd, &st) != 0) return;
    if (kernel_files_describe_file(task->process->files, res, gpath, sizeof(gpath)) != 0 || !gpath[0]) return;
    for (size_t i = 0; i < LINUX_DARWIN_INO_CACHE; ++i) {
        if (g_ino_cache[i].ino == (uint64_t)st.st_ino) {
            snprintf(g_ino_cache[i].path, sizeof(g_ino_cache[i].path), "%s", gpath);
            return;
        }
    }
    unsigned slot = g_ino_cache_next++ & (LINUX_DARWIN_INO_CACHE - 1u);
    g_ino_cache[slot].ino = (uint64_t)st.st_ino;
    snprintf(g_ino_cache[slot].path, sizeof(g_ino_cache[slot].path), "%s", gpath);
}

static int host_register_signature(const GuestMemory *memory, int fd, uint64_t address) {
    record_guest_fd_ino(fd);
    if (!memory || !address) return 0;
    struct {
        int64_t fs_file_start;
        uint64_t fs_blob_start;
        uint64_t fs_blob_size;
    } sig;
    if (guest_copy_in(memory, address, &sig, sizeof(sig))) return -LINUX_EFAULT;
    // F_ADDFILESIGS_RETURN / F_ADDFILESIGS_FOR_DYLD_SIM returns the end offset of signed code in fs_file_start.
    sig.fs_file_start = (int64_t)((uint64_t)sig.fs_file_start + sig.fs_blob_start + sig.fs_blob_size);
    if (guest_copy_out(memory, address, &sig, sizeof(sig))) return -LINUX_EFAULT;
    return 0;
}

static int host_validate_library(const GuestMemory *memory, int fd, uint64_t address) {
    (void)memory;
    (void)fd;
    (void)address;
    return 0;
}

static int64_t host_fsgetpath(int32_t fsid0, int32_t fsid1, uint64_t objid, char *buf, size_t size) {
    (void)fsid0;
    (void)fsid1;
    for (size_t i = 0; i < LINUX_DARWIN_INO_CACHE; ++i) {
        if (g_ino_cache[i].ino == objid && g_ino_cache[i].path[0]) {
            size_t len = strlen(g_ino_cache[i].path) + 1;
            if (len > size) return -LINUX_ERANGE;
            memcpy(buf, g_ino_cache[i].path, len);
            return (int64_t)len;
        }
    }
    KernelTask *task = kernel_current;
    if (task && task->process && task->process->files && task->process->files->table) {
        GuestFdTable *table = task->process->files->table;
        for (int fd = 0; fd < 64; ++fd) {
            const GuestFdResource *res = guest_fd_get(table, fd);
            if (!res || !res->ops || !res->ops->stat) continue;
            KernelStat kst = {0};
            char gpath[1024];
            if (res->ops->stat(res->metadata, &kst) == 0 && kst.ino == objid &&
                kernel_files_describe_file(task->process->files, res, gpath, sizeof(gpath)) == 0 && gpath[0]) {
                size_t len = strlen(gpath) + 1;
                if (len > size) return -LINUX_ERANGE;
                memcpy(buf, gpath, len);
                return (int64_t)len;
            }
        }
    }
    if (linux_trace_mask())
        dprintf(STDERR_FILENO, "[darwin-fsgetpath-miss] fsid=%#x:%#x objid=%llu\n",
                (unsigned)fsid0, (unsigned)fsid1, (unsigned long long)objid);
    return -LINUX_ENOENT;
}

static int host_immutable_code(const GuestFdResource *file) {
    (void)file;
    return 1;
}

static int host_thread_start(struct KernelTask *parent, const DarwinThreadStart *start,
                             const DarwinAbiThread *thread) {
    if (g_thread_start) return g_thread_start(parent, start, thread);
    return -LINUX_ENOSYS;
}

static int host_futex_wait_until(const GuestMemory *memory, uint64_t address, uint32_t expected,
                                 const KernelTimespec *deadline, uint32_t tid) {
    (void)tid;
    if (!memory) return -LINUX_EFAULT;
    void *host_addr = guest_memory_data(memory, address);
    if (!host_addr) return -LINUX_EFAULT;
    struct timespec ts;
    struct timespec *tsp = NULL;
    if (deadline) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t dsec = (int64_t)deadline->sec - (int64_t)now.tv_sec;
        int64_t dnsec = (int64_t)deadline->nsec - (int64_t)now.tv_nsec;
        if (dnsec < 0) {
            dsec -= 1;
            dnsec += 1000000000;
        }
        if (dsec < 0) return -LINUX_ETIMEDOUT;
        ts.tv_sec = (time_t)dsec;
        ts.tv_nsec = (long)dnsec;
        tsp = &ts;
    }
    long r = syscall(SYS_futex, host_addr, FUTEX_WAIT_PRIVATE, expected, tsp, NULL, 0);
    if (r < 0) return -errno;
    return 0;
}

static void host_trace_stderr(const char *data, size_t size) {
    if (data && size) (void)!write(STDERR_FILENO, data, size);
}

static uint64_t linux_sign_cache_pointer(uint64_t address, uint64_t modifier, int data_key) {
    (void)modifier;
    (void)data_key;
    // Software PAC mode on non-Apple ARM64 hosts: keep raw 48-bit guest address unsigned.
    return address;
}

typedef struct {
    const GuestMemory *memory;
    uint64_t seg_guest;
} LinuxCachePageCtx;

static unsigned char *linux_cache_page_at(void *opaque, uint64_t byte_offset) {
    const LinuxCachePageCtx *ctx = opaque;
    return (unsigned char *)guest_memory_data(ctx->memory, ctx->seg_guest + byte_offset);
}

static int darwin_prot_to_linux(uint32_t init_prot) {
    int p = 0;
    if (init_prot & 1u) p |= PROT_READ;
    if (init_prot & 2u) p |= PROT_WRITE;
    if (init_prot & 4u) p |= PROT_EXEC;
    return p;
}

static int host_map_shared_cache(GuestMemory *memory, const CacheFile *files, size_t file_count,
                                 uint64_t mappings_addr, size_t count, uint64_t *base, int *protected_code) {
    if (!memory || !files || !file_count || !count || count > DARWIN_CACHE_MAX_MAPPINGS || !base)
        return -LINUX_EINVAL;
    KernelTask *task = kernel_current;
    if (!task || !task->process || !task->process->files || !task->process->files->table)
        return -LINUX_EBADF;

    CacheMapping *maps = calloc(count, sizeof(*maps));
    int *host_fds = calloc(count, sizeof(*host_fds));
    const GuestFdResource **fd_res = calloc(count, sizeof(*fd_res));
    if (!maps || !host_fds || !fd_res) {
        free(maps);
        free(host_fds);
        free(fd_res);
        return -LINUX_ENOMEM;
    }

    int err = 0;
    if (guest_copy_in(memory, mappings_addr, maps, count * sizeof(*maps))) {
        err = -LINUX_EFAULT;
        goto done;
    }

    size_t idx = 0;
    for (size_t f = 0; f < file_count && idx < count; ++f) {
        int hfd = -1;
        const GuestFdResource *res = NULL;
        if (files[f].fd >= 0) {
            res = guest_fd_get(task->process->files->table, files[f].fd);
            if (!res) {
                err = -LINUX_EBADF;
                goto done;
            }
            hfd = host_file_fd(res);
            if (hfd < 0) {
                err = -LINUX_EBADF;
                goto done;
            }
        }
        for (uint32_t m = 0; m < files[f].mapping_count && idx < count; ++m, ++idx) {
            host_fds[idx] = hfd;
            fd_res[idx] = res;
        }
    }
    if (idx != count) {
        err = -LINUX_EINVAL;
        goto done;
    }

    uint64_t first = maps[0].address;
    uint64_t last_end = maps[0].address + maps[0].size;
    for (size_t i = 1; i < count; ++i) {
        if (maps[i].address < first) first = maps[i].address;
        if (maps[i].address + maps[i].size > last_end) last_end = maps[i].address + maps[i].size;
    }
    uint64_t span = last_end - first;
    // 4 GiB-aligned guest VA inside the 47-bit chunked GuestWindow.
    uint64_t guest_base = UINT64_C(0x3000000000);
    LinuxAddressSpace *space = (LinuxAddressSpace *)memory;
    MmSpace mm = linux_memory_view(space);

    for (size_t i = 0; i < count; ++i) {
        const CacheMapping *m = &maps[i];
        uint64_t seg_guest = guest_base + (m->address - first);
        int prot = darwin_prot_to_linux(m->init_prot) | ((m->slide_size || host_fds[i] < 0) ? PROT_WRITE : 0);
        int flags = MAP_PRIVATE | MAP_FIXED | (host_fds[i] < 0 ? MAP_ANONYMOUS : 0);
        uint64_t map_args[6] = {
            seg_guest,
            m->size,
            (uint64_t)prot,
            (uint64_t)flags,
            host_fds[i] < 0 ? UINT64_MAX : (uint64_t)host_fds[i],
            host_fds[i] < 0 ? 0 : m->file_offset,
        };
        MmSource src = {.host_file = host_fds[i], .immutable_file = 1};
        int64_t mapped = mm_map(&mm, map_args, host_fds[i] < 0 ? NULL : &src);
        if (mapped < 0) {
            err = (int)mapped;
            goto done;
        }
        if (host_fds[i] < 0 && m->size) {
            // Anonymous copy from guest address m->file_offset
            unsigned char buf[16384];
            uint64_t copied = 0;
            while (copied < m->size) {
                uint64_t n = m->size - copied < sizeof(buf) ? m->size - copied : sizeof(buf);
                if (guest_copy_in(memory, m->file_offset + copied, buf, (size_t)n) ||
                    guest_copy_out(memory, seg_guest + copied, buf, (size_t)n)) {
                    err = -LINUX_EFAULT;
                    goto done;
                }
                copied += n;
            }
        }
    }

    for (size_t i = 0; i < count; ++i) {
        const CacheMapping *m = &maps[i];
        uint64_t seg_guest = guest_base + (m->address - first);
        if (m->slide_size) {
            uint64_t info_guest = guest_base + (m->slide_address - first);
            unsigned char *info_buf = malloc(m->slide_size);
            if (!info_buf) {
                err = -LINUX_ENOMEM;
                goto done;
            }
            if (guest_copy_in(memory, info_guest, info_buf, m->slide_size)) {
                free(info_buf);
                err = -LINUX_EFAULT;
                goto done;
            }
            LinuxCachePageCtx ctx = {.memory = memory, .seg_guest = seg_guest};
            err = darwin_cache_rebase_v5_pages(linux_cache_page_at, &ctx, m->size, info_buf, m->slide_size,
                                               first, guest_base, span, linux_sign_cache_pointer);
            free(info_buf);
            if (err) goto done;
        }
        if (m->slide_size || host_fds[i] < 0) {
            err = mm_protect(&mm, seg_guest, m->size, (uint64_t)darwin_prot_to_linux(m->init_prot));
            if (err) goto done;
        }
    }

    *base = guest_base;
    if (protected_code) *protected_code = 1;
done:
    free(maps);
    free(host_fds);
    free(fd_res);
    return err;
}

static int64_t host_map_shared_object(const struct MmSource *source, uint64_t offset, uint64_t size,
                                      unsigned protection) {
    KernelTask *task = kernel_current;
    if (!task || !task->process || !task->process->memory) return -LINUX_EINVAL;
    LinuxAddressSpace *space =
        (LinuxAddressSpace *)((char *)task->process->memory - offsetof(LinuxAddressSpace, memory));
    const uint64_t args[6] = {0, size, protection, 1 /* MAP_SHARED */, UINT64_MAX, offset};
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
    MmSpace mm = linux_memory_view(space);
    int64_t mapped = mm_map(&mm, args, source);
    kernel_lock_narrow(task, held);
    return mapped;
}

static int host_remap_private(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size) {
    if (!memory || !size) return DARWIN_KERN_INVALID_ARGUMENT;
    uint64_t done = 0;
    while (done < size) {
        size_t tp = guest_memory_piece(memory, target + done, (size_t)(size - done));
        size_t sp = guest_memory_piece(memory, source + done, (size_t)(size - done));
        size_t piece = tp < sp ? tp : sp;
        if (!piece) return DARWIN_KERN_NO_SPACE;
        void *dst = guest_memory_data(memory, target + done);
        const void *src = guest_memory_data(memory, source + done);
        if (!dst || !src) return DARWIN_KERN_NO_SPACE;
        uintptr_t pbase = (uintptr_t)dst & ~(uintptr_t)4095;
        size_t plen = (((uintptr_t)dst + piece + 4095) & ~(uintptr_t)4095) - pbase;
        (void)mprotect((void *)pbase, plen, PROT_READ | PROT_WRITE);
        memcpy(dst, src, piece);
        done += piece;
    }
    return 0;
}

static int host_remap_shared(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size,
                             uint32_t *maximum) {
    if (!memory || !size) return -LINUX_EINVAL;
    size_t idx = 0;
    if (mm_find_region(memory, source, &idx)) {
        const GuestRegion *reg = guest_region_at(memory, idx);
        KernelObjectKey key;
        KernelTask *cur = kernel_current;
        Instance *inst = (cur && cur->process) ? cur->process->instance : NULL;
        if (reg && (reg->permissions & GUEST_SHARED) && memory->objects && inst && inst->fetch_handle &&
            kernel_object_valid(reg->object) && !kernel_object_key(memory->objects, reg->object, &key) &&
            (key.kind == KERNEL_OBJECT_DARWIN_MEMORY || key.kind == KERNEL_OBJECT_DARWIN_SURFACE)) {
            int64_t fd = -1;
            if (!inst->fetch_handle(inst, (int64_t)key.key[0], 0, &fd) && fd >= 0) {
                uint64_t file_off = reg->offset + (source - reg->start.value);
                void *dst = guest_memory_data(memory, target);
                int prot = 0;
                if (reg->permissions & GUEST_READ) prot |= PROT_READ;
                if (reg->permissions & GUEST_WRITE) prot |= PROT_WRITE;
                if (reg->permissions & GUEST_EXEC) prot |= PROT_EXEC;
                void *mapped = dst ? mmap(dst, (size_t)size, prot, MAP_SHARED | MAP_FIXED, (int)fd, (off_t)file_off)
                                   : MAP_FAILED;
                close((int)fd);
                if (mapped != MAP_FAILED) {
                    if (maximum) *maximum = 7;
                    return 0;
                }
            }
        }
    }
    int err = host_remap_private(memory, target, source, size);
    if (err) return err;
    if (maximum) *maximum = 7; // VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE
    return 0;
}

static void host_unlock_before_wait(void) { kernel_block_begin_current(); }
static void host_lock_after_wait(void) { kernel_block_end_current(); }

static const DarwinHost linux_darwin_host_table = {
    .spawn = host_spawn,
    .sysctl_mib = host_sysctl_mib,
    .sysctl_read = host_sysctl_read,
    .read_host_info = host_read_host_info,
    .timebase = host_timebase,
    .absolute_ticks = host_absolute_ticks,
    .continuous_ticks = host_continuous_ticks,
    .entropy = host_entropy,
    .register_signature = host_register_signature,
    .validate_library = host_validate_library,
    .fsgetpath = host_fsgetpath,
    .immutable_code = host_immutable_code,
    .map_shared_cache = host_map_shared_cache,
    .map_shared_object = host_map_shared_object,
    .remap_private = host_remap_private,
    .remap_shared = host_remap_shared,
    .unlock_before_wait = host_unlock_before_wait,
    .lock_after_wait = host_lock_after_wait,
    .trace_stderr = host_trace_stderr,
    .thread_start = host_thread_start,
    .futex_wait_until = host_futex_wait_until,
};

const DarwinHost *linux_darwin_host(void) { return &linux_darwin_host_table; }

static void put_u16(unsigned char *p, size_t off, uint16_t v) { memcpy(p + off, &v, sizeof(v)); }
static void put_u32(unsigned char *p, size_t off, uint32_t v) { memcpy(p + off, &v, sizeof(v)); }
static void put_u64(unsigned char *p, size_t off, uint64_t v) { memcpy(p + off, &v, sizeof(v)); }

int linux_map_darwin_commpage(LinuxAddressSpace *space) {
    if (!space) return -LINUX_EINVAL;
    size_t page = space->memory.page_size;
    if (page == 0) page = 16384;
    // Standard ARM64 XNU commpage virtual addresses.
    static const uint64_t commpage_pages[] = {
        UINT64_C(0x0000000fffff4000),
        UINT64_C(0x0000000fffff8000),
        UINT64_C(0x0000000fffffc000),
    };
    MmSpace mm = linux_memory_view(space);
    for (size_t i = 0; i < sizeof(commpage_pages) / sizeof(commpage_pages[0]); ++i) {
        uint64_t addr = commpage_pages[i];
        uint64_t map_args[6] = {
            addr,
            page,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
            UINT64_MAX,
            0,
        };
        int64_t mapped = mm_map(&mm, map_args, NULL);
        if (linux_trace_mask())
            dprintf(STDERR_FILENO, "[darwin-commpage] addr=%#llx -> %lld\n",
                    (unsigned long long)addr, (long long)mapped);
        if (mapped < 0) continue;
        unsigned char *dst = guest_memory_data(&space->memory, addr);
        if (!dst) continue;
        memset(dst, 0, page);
        uint8_t page_shift = (page == 4096) ? 12 : 14;
        if (addr == UINT64_C(0x0000000fffff4000)) {
            dst[0x024] = page_shift;                         // _COMM_PAGE_USER_PAGE_SHIFT_32 (RO commpage)
            dst[0x025] = page_shift;                         // _COMM_PAGE_USER_PAGE_SHIFT_64 (RO commpage)
            dst[0x037] = page_shift;                         // _COMM_PAGE_KERNEL_PAGE_SHIFT  (RO commpage)
        } else if (addr == UINT64_C(0x0000000fffffc000)) {
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
            if (ncpu < 1) ncpu = 1;
            if (ncpu > 64) ncpu = 64;
            struct sysinfo si;
            uint64_t mem = UINT64_C(4) << 30;
            if (sysinfo(&si) == 0) mem = (uint64_t)si.totalram * (uint64_t)si.mem_unit;
            memcpy(dst + 0x000, "commpage 64-bit", 15);
            put_u64(dst, 0x010, 0x00000001ULL);              // _COMM_PAGE_CPU_CAPABILITIES64
            put_u16(dst, 0x01e, 3);                          // _COMM_PAGE_VERSION (arm64 XNU)
            put_u32(dst, 0x020, 0x00000001u);                // _COMM_PAGE_CPU_CAPABILITIES
            dst[0x024] = page_shift;                         // _COMM_PAGE_USER_PAGE_SHIFT_32
            dst[0x025] = page_shift;                         // _COMM_PAGE_USER_PAGE_SHIFT_64
            put_u16(dst, 0x026, 64);                         // _COMM_PAGE_CACHE_LINESIZE
            dst[0x034] = (uint8_t)ncpu;                      // _COMM_PAGE_PHYSICAL_CPUS
            dst[0x035] = (uint8_t)ncpu;                      // _COMM_PAGE_LOGICAL_CPUS
            dst[0x036] = (uint8_t)ncpu;                      // _COMM_PAGE_ACTIVE_CPUS
            dst[0x037] = page_shift;                         // _COMM_PAGE_KERNEL_PAGE_SHIFT
            put_u64(dst, 0x038, mem);                        // _COMM_PAGE_MEMORY_SIZE
            dst[0x090] = 1;                                  // _COMM_PAGE_USER_TIMEBASE = USER_TIMEBASE_SPEC (cntvct_el0)
        }
        (void)mm_protect(&mm, addr, page, GUEST_READ);
    }
    return 0;
}

#endif // __aarch64__
