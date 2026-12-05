#ifndef VMIA_GUEST_PAGER_H
#define VMIA_GUEST_PAGER_H

#include <stddef.h>
#include <stdint.h>

// The worker serializes the pager with guest mapping changes. The backing
// and the operation that publishes pages belong to the host.
typedef struct GuestPager {
    uint64_t base, size;
    size_t page_size, missing;
    unsigned char *pages;
    int (*publish)(uint64_t start, size_t size, unsigned permissions);
} GuestPager;

int guest_pager_init(GuestPager *, uint64_t base, uint64_t size, size_t page_size,
                     int (*publish)(uint64_t, size_t, unsigned));
void guest_pager_destroy(GuestPager *);
int guest_pager_track(GuestPager *, uint64_t start, size_t size, unsigned permissions);
void guest_pager_forget(GuestPager *, uint64_t start, size_t size);
// Prepare a host access to a guest range. Returns a negative errno on failure.
int guest_pager_prepare(GuestPager *, uint64_t start, size_t size);
// Resolve a guest fault. Returns 1 to retry the original access after
// publication or a concurrent mapping change, 0 to pass the fault through.
int guest_pager_fault(GuestPager *, uint64_t address, unsigned required, int allow_retry);

#endif
