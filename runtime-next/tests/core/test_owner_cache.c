// The owner cache (core/fd/owner.h): a file's owner record is read once while its change time stays
// the same and is old enough to trust, again when the change time moves or is too recent, and
// again after a change the instance reports (core/fs/dcache.h's INODE and FLUSH events).

#include "check.h"
#include "core/task/clock.h"
#include "core/fs/dcache.h"
#include "core/fd/owner.h"

#include <string.h>

static int reads;
static int has_record;
static KernelOwner record;

static int reader(void *context, KernelOwner *out) {
    (void)context;
    ++reads;
    if (!has_record) return 0;
    *out = record;
    return 1;
}

static KernelStat file(uint64_t ino, int64_t ctime_ns) {
    KernelStat status;
    memset(&status, 0, sizeof(status));
    status.dev = 7;
    status.ino = ino;
    status.mode = 0100644;
    status.uid = status.gid = 1000;
    status.ctime = (KernelTimespec){ctime_ns / 1000000000, ctime_ns % 1000000000};
    return status;
}

static uint32_t uid_after(uint64_t ino, int64_t ctime_ns, int reliable) {
    KernelStat status = file(ino, ctime_ns);
    kernel_owner_resolve(&status, reliable, reader, NULL);
    return status.uid;
}

int main(void) {
    int64_t old = host_clock_realtime_ns() - 10 * (int64_t)KERNEL_OWNER_RACY_NS;
    // A file without a record: read once, then answered by the cache.
    CHECK_EQ(uid_after(1, old, 1), 1000);
    CHECK_EQ(uid_after(1, old, 1), 1000);
    CHECK_EQ(reads, 1);
    // A record appears: the change time moved, so it is read again.
    has_record = 1;
    record = (KernelOwner){.uid = 42, .gid = 43};
    CHECK_EQ(uid_after(1, old + 1, 1), 42);
    CHECK_EQ(uid_after(1, old + 1, 1), 42);
    CHECK_EQ(reads, 2);
    // The same change time as before but a different file: its own entry.
    CHECK_EQ(uid_after(2, old + 1, 1), 42);
    CHECK_EQ(reads, 3);
    // A change time within the racy window is never trusted.
    int64_t now = host_clock_realtime_ns();
    CHECK_EQ(uid_after(3, now, 1), 42);
    record.uid = 44;
    CHECK_EQ(uid_after(3, now, 1), 44);
    CHECK_EQ(reads, 5);
    // Without a reliable change time nothing is kept.
    CHECK_EQ(uid_after(4, old, 0), 44);
    CHECK_EQ(uid_after(4, old, 0), 44);
    CHECK_EQ(reads, 7);
    // A change the instance reports for the file (another process's chown), and a flush.
    record.uid = 45;
    CHECK_EQ(uid_after(1, old + 1, 1), 42); // still cached
    kernel_dcache_changed_inode(NULL, (KernelNodeId){7, 1});
    CHECK_EQ(uid_after(1, old + 1, 1), 45);
    CHECK_EQ(uid_after(2, old + 1, 1), 42);
    kernel_dcache_flush(NULL);
    CHECK_EQ(uid_after(2, old + 1, 1), 45);
    // Many files: a walk over more files than one set holds keeps them all.
    int before = reads;
    for (int pass = 0; pass < 2; ++pass)
        for (uint64_t ino = 100; ino < 2300; ++ino) uid_after(ino, old, 1);
    CHECK(reads - before < 2200 + 50);
    KernelOwnerCacheStats stats;
    kernel_owner_cache_stats(&stats);
    CHECK(stats.hits > 2000);
    CHECK(stats.racy >= 2);
    return check_result();
}
