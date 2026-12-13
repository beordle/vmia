// Unit tests for core/instance/slot_pool.h and high-capacity decoupled shared pipes.
#include "check.h"
#include "core/event/shared_pipe.h"
#include "core/fd/fd_table.h"
#include "core/instance/instance.h"
#include "core/instance/slot_pool.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { TEST_CAP = 200 };

typedef struct {
    KERNEL_SLOT_POOL_STORAGE(pool, TEST_CAP);
    uint32_t values[TEST_CAP];
} TestTable;

static void check_alloc_free_reuse(void) {
    TestTable table;
    memset(&table, 0, sizeof(table));

    CHECK_EQ(table.pool.used, 0u);
    CHECK_EQ(table.pool.active, 0u);

    uint32_t ids[TEST_CAP];
    for (uint32_t i = 0; i < TEST_CAP; ++i) {
        ids[i] = KERNEL_SLOT_POOL_ALLOC(&table, pool, TEST_CAP);
        CHECK_EQ(ids[i], i + 1u);
        CHECK(KERNEL_SLOT_POOL_IS_ACTIVE(&table, pool, ids[i]));
        table.values[ids[i] - 1u] = ids[i] * 10u;
    }
    CHECK_EQ(table.pool.used, (uint32_t)TEST_CAP);
    CHECK_EQ(table.pool.active, (uint32_t)TEST_CAP);
    CHECK_EQ(KERNEL_SLOT_POOL_ALLOC(&table, pool, TEST_CAP), 0u);

    // Free every odd id and verify double-free is a no-op.
    for (uint32_t i = 0; i < TEST_CAP; i += 2) {
        CHECK_EQ(KERNEL_SLOT_POOL_FREE(&table, pool, ids[i]), 1);
        CHECK_EQ(KERNEL_SLOT_POOL_FREE(&table, pool, ids[i]), 0);
        CHECK(!KERNEL_SLOT_POOL_IS_ACTIVE(&table, pool, ids[i]));
    }
    CHECK_EQ(table.pool.active, (uint32_t)(TEST_CAP / 2));

    // Iterate active slots: must see only the even-indexed (2, 4, ..., 200) in order.
    uint32_t seen = 0;
    uint32_t expected = 2;
    KERNEL_SLOT_POOL_FOR_EACH(&table, pool, id) {
        CHECK_EQ(id, expected);
        CHECK_EQ(table.values[id - 1u], expected * 10u);
        expected += 2;
        ++seen;
    }
    CHECK_EQ(seen, (uint32_t)(TEST_CAP / 2));

    // Reallocate all freed slots; must not exceed capacity and must hit active == TEST_CAP.
    for (uint32_t i = 0; i < TEST_CAP / 2; ++i) {
        uint32_t id = KERNEL_SLOT_POOL_ALLOC(&table, pool, TEST_CAP);
        CHECK(id >= 1u && id <= TEST_CAP);
        CHECK(KERNEL_SLOT_POOL_IS_ACTIVE(&table, pool, id));
    }
    CHECK_EQ(table.pool.active, (uint32_t)TEST_CAP);
    CHECK_EQ(KERNEL_SLOT_POOL_ALLOC(&table, pool, TEST_CAP), 0u);
}

static void check_sparse_iteration_and_free_during_iter(void) {
    TestTable table;
    memset(&table, 0, sizeof(table));

    // Allocate 130 slots (crosses two 64-bit bitmap word boundaries), then keep only 3 sparse ones.
    for (uint32_t i = 1; i <= 130; ++i)
        CHECK_EQ(KERNEL_SLOT_POOL_ALLOC(&table, pool, TEST_CAP), i);
    for (uint32_t i = 1; i <= 130; ++i) {
        if (i != 1 && i != 64 && i != 65 && i != 128 && i != 130)
            CHECK_EQ(KERNEL_SLOT_POOL_FREE(&table, pool, i), 1);
    }
    CHECK_EQ(table.pool.active, 5u);

    const uint32_t want[] = {1, 64, 65, 128, 130};
    uint32_t count = 0;
    KERNEL_SLOT_POOL_FOR_EACH(&table, pool, id) {
        CHECK(count < 5u);
        if (count < 5u) CHECK_EQ(id, want[count]);
        // Freeing the current element during iteration must remain safe.
        CHECK_EQ(KERNEL_SLOT_POOL_FREE(&table, pool, id), 1);
        ++count;
    }
    CHECK_EQ(count, 5u);
    CHECK_EQ(table.pool.active, 0u);

    uint32_t empty_seen = 0;
    KERNEL_SLOT_POOL_FOR_EACH(&table, pool, id) {
        (void)id;
        ++empty_seen;
    }
    CHECK_EQ(empty_seen, 0u);
}

static void check_pipe_high_count_and_two_page_shrink(void) {
    KernelInstanceShared *shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(shared != MAP_FAILED);
    if (shared == MAP_FAILED) return;

    KernelLocalInstance *local = kernel_local_instance_alloc();
    CHECK(local != NULL);
    if (!local) {
        munmap(shared, sizeof(*shared));
        return;
    }
    CHECK_EQ(kernel_local_instance_init(local, shared, 1, NULL, NULL, NULL), 0);
    local->processes.self = 1;

    // Open 1600 pipes simultaneously:
    // - Exceeds the old 1023 KERNEL_OBJECTS ceiling (509 pipes max).
    // - Exceeds 75% of the 32768-page desktop pipe pool (1536 pipes * 16 pages), triggering
    //   Linux-compatible 2-page (8 KiB) soft-limit shrinking instead of ENFILE.
    enum { COUNT = 1600 };
    GuestFdTable files;
    guest_fd_table_init(&files);
    guest_fd_set_limit(&files, COUNT * 2 + 16);

    int (*fds)[2] = calloc(COUNT, sizeof(*fds));
    CHECK(fds != NULL);
    int opened = 0;
    if (fds) {
        for (int i = 0; i < COUNT; ++i) {
            int err = kernel_shared_pipe_create(&local->instance, &files, 0, 0, 0, fds[i]);
            if (err) {
                CHECK_EQ(err, 0);
                break;
            }
            ++opened;
        }
    }
    CHECK_EQ(opened, COUNT);
    CHECK_EQ(shared->fifos.pipe_pool.active, (uint32_t)COUNT);
    CHECK_EQ(shared->fifos.end_pool.active, (uint32_t)(COUNT * 2));

    if (opened == COUNT) {
        const GuestFdResource *first = guest_fd_get(&files, fds[0][0]);
        const GuestFdResource *last = guest_fd_get(&files, fds[COUNT - 1][0]);
        CHECK(first && first->ops && first->ops->pipe_capacity);
        CHECK(last && last->ops && last->ops->pipe_capacity);
        CHECK_EQ(first->ops->pipe_capacity(first->metadata, 0), (int64_t)KERNEL_PIPE_CAP);
        CHECK_EQ(last->ops->pipe_capacity(last->metadata, 0), (int64_t)KERNEL_PIPE_MIN_CAPACITY);

        // Verify I/O works on the shrunk 2-page pipe.
        const GuestFdResource *last_wr = guest_fd_get(&files, fds[COUNT - 1][1]);
        const char msg[] = "pipe-2page-ok";
        char buf[32] = {0};
        CHECK_EQ(last_wr->ops->write(last_wr->metadata, msg, sizeof(msg) - 1, 0), (int64_t)(sizeof(msg) - 1));
        CHECK_EQ(last->ops->read(last->metadata, buf, sizeof(buf), 0), (int64_t)(sizeof(msg) - 1));
        CHECK_EQ(memcmp(buf, msg, sizeof(msg) - 1), 0);
    }

    for (int i = 0; i < opened; ++i) {
        guest_fd_close(&files, fds[i][0]);
        guest_fd_close(&files, fds[i][1]);
    }
    free(fds);

    CHECK_EQ(shared->fifos.pipe_pool.active, 0u);
    CHECK_EQ(shared->fifos.end_pool.active, 0u);
    CHECK_EQ(shared->fifos.reserved_pages, 0u);

    // Reusing freed slots after closing must restore default 64 KiB pipe capacity.
    int pair[2] = {-1, -1};
    CHECK_EQ(kernel_shared_pipe_create(&local->instance, &files, 0, 0, 0, pair), 0);
    const GuestFdResource *reused = guest_fd_get(&files, pair[0]);
    CHECK(reused != NULL);
    if (reused) CHECK_EQ(reused->ops->pipe_capacity(reused->metadata, 0), (int64_t)KERNEL_PIPE_CAP);
    guest_fd_close(&files, pair[0]);
    guest_fd_close(&files, pair[1]);

    guest_fd_table_close_all(&files);
    kernel_local_instance_destroy(local);
    kernel_local_instance_free(local);
    munmap(shared, sizeof(*shared));
}

int main(void) {
    check_alloc_free_reuse();
    check_sparse_iteration_and_free_during_iter();
    check_pipe_high_count_and_two_page_shrink();
    return check_failures != 0;
}
