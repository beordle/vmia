// A PROT_NONE fault can reach the Linux shadow handler after the pager has
// already made the page accessible. Exercise both orderings without sleeps.
#include "check.h"
#include "core/mm/mm.h"
#include "host/linux/snapshot_lazy.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t size = 3 * page;
    unsigned char *data = malloc(size);
    unsigned char *mapping = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!data || mapping == MAP_FAILED) {
        free(data);
        if (mapping != MAP_FAILED) munmap(mapping, size);
        return 1;
    }
    memset(data, 1, page);
    memset(data + page, 2, page);
    memset(data + 2 * page, 3, page);
    uint64_t base = (uintptr_t)mapping;
    GuestMemory mem = {.page_size = page};
    CHECK_EQ(mm_record_map(&mem, base, size, GUEST_READ), 0);

    // Select the signal fallback even on hosts that allow userfaultfd.
    LinuxSnapshotLazyHost host = {0};
    SnapshotLazyOps ops;
    CHECK_EQ(posix_snapshot_lazy_host_init(&host.posix, &mem, &ops), 0);
    SnapshotMemorySource backing;
    SnapshotSource source;
    snapshot_source_memory_init(&source, &backing, data, size);
    SnapshotLazy lazy;
    snapshot_lazy_init(&lazy, &mem, &source, &ops, &host, page);
    mem.lazy = &lazy;
    CHECK_EQ(snapshot_lazy_add(&lazy, base, size, 0, size, SNAPSHOT_LAZY_CODEC_RAW, 0, NULL), 0);
    CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
    CHECK_EQ(posix_snapshot_lazy_start(&host.posix, &lazy, 0), 0);

    LinuxLazyRetry first = {0}, second = {0};
    // A normal demand fill also gets a single retry. A repeated protection
    // fault on the same read-only address belongs to the guest.
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base + 2 * page, &first), 1);
    CHECK_EQ(mapping[2 * page], 3);
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base + 2 * page, &first), 0);

    // Hold the fault notification until one background step has completed.
    CHECK_EQ(snapshot_lazy_step(&lazy), 1);
    CHECK(snapshot_lazy_active(&lazy));
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base, &first), 1);
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base, &second), 1);
    CHECK_EQ(mapping[0], 1);
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base, &first), 0);
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base + size, &first), 0);

    // The last fill clears the active flag before the delayed signal arrives.
    CHECK_EQ(snapshot_lazy_drain(&lazy), 0);
    CHECK(!snapshot_lazy_active(&lazy));
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base + page, &first), 1);
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base + page, &second), 1);
    CHECK_EQ(mapping[page], 2);
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base + page, &first), 0);
    CHECK_EQ(linux_snapshot_lazy_fault(&host, base, &second), 0);
    CHECK_EQ(lazy.stats.source_reads, 3);

    posix_snapshot_lazy_host_destroy(&host.posix);
    snapshot_lazy_destroy(&lazy);
    guest_regions_dispose(&mem);
    munmap(mapping, size);
    free(data);
    return check_result();
}
