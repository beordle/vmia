/* Declaration stub for compile checks; see tools/macos-sdk-stubs/README.md. */
#ifndef VMIA_STUB_OS_SYNC_WAIT_ON_ADDRESS_H
#define VMIA_STUB_OS_SYNC_WAIT_ON_ADDRESS_H

#include <stddef.h>
#include <stdint.h>

enum {
    OS_SYNC_WAIT_ON_ADDRESS_SHARED = 1,
    OS_SYNC_WAKE_BY_ADDRESS_SHARED = 1,
    OS_CLOCK_MACH_ABSOLUTE_TIME = 32,
};

__attribute__((availability(macos, introduced=14.4)))
int os_sync_wait_on_address(void *address, uint64_t value, size_t size, uint32_t flags);

__attribute__((availability(macos, introduced=14.4)))
int os_sync_wait_on_address_with_timeout(void *address, uint64_t value, size_t size,
                                         uint32_t flags, uint32_t clock, uint64_t timeout_ns);

__attribute__((availability(macos, introduced=14.4)))
int os_sync_wake_by_address_all(void *address, size_t size, uint32_t flags);

#endif
