#include "guest_primitives.h"
#include "darwin_guest.h"
#include "shared_cache.h"
#include "core/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <string.h>
#include <stdlib.h>
#include <sys/sysctl.h>

static int host_mib(const char *name, int *mib, size_t *count) {
    return sysctlnametomib(name, mib, count) ? -darwin_linux_errno(errno) : 0;
}

static int host_sysctl(const char *name, void *data, size_t *size) {
    return sysctlbyname(name, data, size, NULL, 0) ? -darwin_linux_errno(errno) : 0;
}

static int host_register_signature(const GuestMemory *memory, int guest_fd, uint64_t address) {
    int fd = darwin_guest_file(guest_fd);
    fsignatures_t signature;
    if (fd < 0) return -LINUX_EBADF;
    if (guest_copy_in(memory, address, &signature, sizeof(signature))) return -LINUX_EFAULT;
    if (fcntl(fd, F_ADDFILESIGS_RETURN, &signature) < 0) return -darwin_linux_errno(errno);
    return guest_copy_out(memory, address, &signature, sizeof(signature));
}

static int host_priorities(int32_t values[8]) {
    host_priority_info_data_t priorities;
    mach_msg_type_number_t count = HOST_PRIORITY_INFO_COUNT;
    mach_port_t host = mach_host_self();
    kern_return_t result = host_info(host, HOST_PRIORITY_INFO, (host_info_t)&priorities, &count);
    mach_port_deallocate(mach_task_self(), host);
    if (result != KERN_SUCCESS || count != 8) return -LINUX_EIO;
    memcpy(values, &priorities, sizeof(priorities));
    return 0;
}

static int host_timebase(uint32_t values[2]) {
    mach_timebase_info_data_t info;
    if (mach_timebase_info(&info) != KERN_SUCCESS) return -LINUX_EIO;
    values[0] = info.numer;
    values[1] = info.denom;
    return 0;
}

const DarwinHost darwin_guest_primitives = {
    .sysctl_mib = host_mib,
    .sysctl_read = host_sysctl,
    .host_priorities = host_priorities,
    .timebase = host_timebase,
    .entropy = arc4random_buf,
    .register_signature = host_register_signature,
    .map_shared_cache = darwin_shared_cache_map,
    .unlock_before_wait = darwin_guest_unlock_for_wait,
    .lock_after_wait = darwin_guest_lock_after_wait,
};
