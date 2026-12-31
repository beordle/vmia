// The write log of one machine (core/fs/cloudfs/local_log.h): what joins, what a cut keeps apart, and what
// it says when it was full.
#include "check.h"
#include "core/fs/cloudfs/local_log.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    CloudfsChange changes[CLOUDFS_LOG_SLOTS + 8];
    size_t count;
} Seen;

static int see(void *argument, const CloudfsChange *change) {
    Seen *seen = argument;
    seen->changes[seen->count++] = *change;
    return 0;
}

static void write_at(CloudfsLog *log, uint64_t file, uint64_t offset, uint64_t length) {
    CHECK_EQ(log->append(log->context, &(CloudfsChange){CLOUDFS_CHANGE_DATA, file, offset, length}, NULL), 0);
}

static void read_after(CloudfsLog *log, uint64_t after, Seen *seen) {
    seen->count = 0;
    CHECK_EQ(log->replay(log->context, after, see, seen), 0);
}

int main(void) {
    static Seen seen;
    void *memory = calloc(1, CLOUDFS_LOG_BYTES);
    CloudfsLog log;
    CHECK_EQ(cloudfs_local_log_init(&log, memory), 0);

    // Appends to two files that take turns are one record each.
    for (uint64_t i = 0; i < 100; ++i) {
        write_at(&log, 1, i * 10, 10);
        write_at(&log, 2, i * 4096, 4096);
    }
    read_after(&log, 0, &seen);
    CHECK_EQ(seen.count, 2);
    CHECK_EQ(seen.changes[0].length, 1000);
    CHECK_EQ(seen.changes[1].length, 409600);

    // After a cut a change is a record of its own; so is one of a file whose number was another's.
    uint64_t position;
    log.cut(log.context, &position);
    CHECK_EQ(position, 2);
    write_at(&log, 1, 1000, 10);
    log.append(log.context, &(CloudfsChange){.kind = CLOUDFS_CHANGE_GONE, .file = 1}, NULL);
    write_at(&log, 1, 1000, 10);
    log.append(log.context, &(CloudfsChange){.kind = CLOUDFS_CHANGE_NAMES}, NULL);
    log.append(log.context, &(CloudfsChange){.kind = CLOUDFS_CHANGE_NAMES}, NULL);
    read_after(&log, position, &seen);
    CHECK_EQ(seen.count, 4);
    CHECK_EQ(seen.changes[1].kind, CLOUDFS_CHANGE_GONE);
    CHECK_EQ(seen.changes[3].kind, CLOUDFS_CHANGE_NAMES);

    // What is truncated is not replayed, and the log is as it was for who opens it again.
    log.truncate(log.context, position);
    CHECK_EQ(cloudfs_local_log_init(&log, memory), 0);
    read_after(&log, 0, &seen);
    CHECK_EQ(seen.count, 4);

    // Full: it says so, until a version has everything up to the last change it lost.
    for (uint64_t i = 0; i < CLOUDFS_LOG_SLOTS + 10; ++i) write_at(&log, 9, i * 100000, 1);
    read_after(&log, 0, &seen);
    CHECK_EQ(seen.changes[0].kind, CLOUDFS_CHANGE_ANY);
    log.cut(log.context, &position);
    write_at(&log, 9, 5, 1); // still full: lost too
    log.truncate(log.context, position);
    read_after(&log, 0, &seen);
    CHECK_EQ(seen.changes[0].kind, CLOUDFS_CHANGE_ANY);
    log.cut(log.context, &position);
    log.truncate(log.context, position);
    write_at(&log, 9, 7, 1);
    read_after(&log, 0, &seen);
    CHECK_EQ(seen.count, 1);
    CHECK_EQ(seen.changes[0].offset, 7);

    memset(memory, 1, 8);
    CHECK(cloudfs_local_log_init(&log, memory) != 0);
    free(memory);
    return check_result();
}
