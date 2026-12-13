// Check Mach host_info's variable-length replies and the legacy five-word prefix.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

static int check(host_t host, int flavor, unsigned capacity, unsigned expected, const int *prefix) {
    integer_t words[HOST_BASIC_INFO_COUNT + 2];
    memset(words, 0x55, sizeof(words));
    mach_msg_type_number_t count = capacity;
    kern_return_t kr = host_info(host, flavor, words, &count);
    if (kr != (expected ? KERN_SUCCESS : KERN_FAILURE) || count != (expected ? expected : capacity)) {
        fprintf(stderr, "host_info flavor=%d capacity=%u kr=%d count=%u\n", flavor, capacity, kr, count);
        return 1;
    }
    for (unsigned i = expected; i < sizeof(words) / sizeof(words[0]); ++i)
        if (words[i] != 0x55555555) return 2;
    if (expected && prefix && memcmp(words, prefix, expected * sizeof(*words))) return 3;
    return 0;
}

int main(void) {
    host_t host = mach_host_self();
    host_basic_info_data_t basic = {0};
    mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
    kern_return_t kr = host_info(host, HOST_BASIC_INFO, (host_info_t)&basic, &count);
    if (kr || count != HOST_BASIC_INFO_COUNT) {
        fprintf(stderr, "HOST_BASIC_INFO kr=%d count=%u\n", kr, count);
        return 1;
    }
    uint64_t memory = 0;
    size_t size = sizeof(memory);
    if (sysctlbyname("hw.memsize", &memory, &size, NULL, 0) || size != sizeof(memory) ||
        !memory || basic.max_mem != memory || basic.cpu_type != CPU_TYPE_ARM64 ||
        basic.avail_cpus < 1 || basic.max_cpus < basic.avail_cpus ||
        basic.logical_cpu < 1 || basic.logical_cpu_max < basic.logical_cpu ||
        basic.physical_cpu < 1 || basic.physical_cpu_max < basic.physical_cpu) return 2;
    for (unsigned n = 0; n <= HOST_BASIC_INFO_COUNT + 1; ++n) {
        unsigned expected = n >= HOST_BASIC_INFO_COUNT ? HOST_BASIC_INFO_COUNT : n >= 5 ? 5 : 0;
        if (check(host, HOST_BASIC_INFO, n, expected, (const int *)&basic)) return 3;
        if (check(host, HOST_PRIORITY_INFO, n, n >= HOST_PRIORITY_INFO_COUNT ? HOST_PRIORITY_INFO_COUNT : 0,
                  NULL)) return 4;
    }
    if (mach_port_deallocate(mach_task_self(), host)) return 5;
    puts("Mach host_info basic, legacy and priority replies passed");
    return 0;
}
