// Host-independent DarwinHost callbacks for non-macOS workers (darwin_portable_host.h).
// Pure core/: no host system headers.

#include "core/task/darwin_portable_host.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <stdint.h>
#include <string.h>

static int portable_timebase(uint32_t result[2]) {
    result[0] = 1;
    result[1] = 1;
    return 0;
}

static uint64_t portable_ticks(void) {
    return (uint64_t)kernel_clock_monotonic_ns();
}

static void portable_entropy(void *data, size_t size) {
    if (!data || !size) return;
    if (host_random_bytes(data, size) != 0)
        memset(data, 0, size);
}

static int portable_read_host_info(int32_t flavor, int32_t result[12]) {
    memset(result, 0, 12 * sizeof(int32_t));
    if (flavor == 1) { // HOST_BASIC_INFO
        result[0] = 4;                  // max_cpus
        result[1] = 4;                  // avail_cpus
        result[2] = (int32_t)(1u << 31); // memory_size (capped 32-bit)
        result[3] = 0x0100000c;         // CPU_TYPE_ARM64
        result[4] = 1;                  // CPU_SUBTYPE_ARM64_V8
        result[5] = 0;                  // cpu_threadtype
        result[6] = 4;                  // physical_cpu
        result[7] = 4;                  // physical_cpu_max
        result[8] = 4;                  // logical_cpu
        result[9] = 4;                  // logical_cpu_max
        uint64_t max_mem = UINT64_C(4) * 1024 * 1024 * 1024;
        memcpy(&result[10], &max_mem, sizeof(max_mem));
        return 0;
    }
    return -LINUX_ENOSYS;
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
    if (!strcmp(name, "kern.osrelease")) return copy_sysctl_str("24.0.0", data, size);
    if (!strcmp(name, "kern.osversion")) return copy_sysctl_str("24A335", data, size);
    if (!strcmp(name, "kern.osproductversion")) return copy_sysctl_str("15.0", data, size);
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
    (void)memory;
    (void)fd;
    (void)address;
    return 0;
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

static void portable_unlock_before_wait(void) {
    if (kernel_current && kernel_current->process)
        kernel_darwin_abi_unlock(kernel_current->process);
}

static void portable_lock_after_wait(void) {
    if (kernel_current && kernel_current->process)
        kernel_darwin_abi_lock(kernel_current->process);
}

const DarwinHost darwin_portable_host = {
    .sysctl_read = portable_sysctl_read,
    .read_host_info = portable_read_host_info,
    .timebase = portable_timebase,
    .absolute_ticks = portable_ticks,
    .continuous_ticks = portable_ticks,
    .entropy = portable_entropy,
    .register_signature = portable_register_signature,
    .validate_library = portable_validate_library,
    .immutable_code = portable_immutable_code,
    .unlock_before_wait = portable_unlock_before_wait,
    .lock_after_wait = portable_lock_after_wait,
};
