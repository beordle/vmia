// The budget of a directory of kept translations (core/util/cache_budget.c) and a POSIX directory
// held to it (host/posix/cache_directory.c): refactor/30-persistent-translations.md, section 4.5.

#include "check.h"
#include "core/util/cache_budget.h"
#include "host/posix/cache_directory.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MIB (UINT64_C(1) << 20)
#define GIB (UINT64_C(1) << 30)

static void budget(void) {
    CHECK_EQ(cache_budget_bytes(12345, 0, 0), 12345);                     // fixed wins
    CHECK_EQ(cache_budget_bytes(0, 0, 0), CACHE_BUDGET_LEAST);            // a full disk: the least
    CHECK_EQ(cache_budget_bytes(0, 0, 100 * MIB), CACHE_BUDGET_LEAST);
    CHECK_EQ(cache_budget_bytes(0, 0, 10 * GIB), GIB);                    // a tenth
    CHECK_EQ(cache_budget_bytes(0, 600 * MIB, 9 * GIB + 424 * MIB), GIB); // of what it holds and what is free
    CHECK_EQ(cache_budget_bytes(0, 0, 1000 * GIB), CACHE_BUDGET_MOST);    // no more than the most
    CHECK_EQ(cache_budget_bytes(0, UINT64_MAX, UINT64_MAX), CACHE_BUDGET_MOST);
}

static void trim(void) {
    const int64_t now = 100 * 86400;
    CacheBudgetFile files[] = {
        {.bytes = 30, .taken = now - 50},                      // 0: the oldest that fits the age rule
        {.bytes = 30, .taken = now - 10},                      // 1
        {.bytes = 30, .taken = now - 31 * 86400},              // 2: unused for more than 30 days
        {.bytes = 30, .taken = now - 100, .unfinished = 1},    // 3: being written by another instance
        {.bytes = 30, .taken = now - 2 * 86400, .unfinished = 1}, // 4: left half written
        {.bytes = 30, .taken = now - 1000},                    // 5: the one just written (its time is old)
        {.bytes = 30, .taken = now - 20},                      // 6
    };
    size_t count = sizeof(files) / sizeof(files[0]);
    // Ages first: 2 and 4 go. Left: 0, 1, 3, 5, 6 = 150; budget 100: 0 (the oldest but 5 and 3), then 6.
    uint64_t left = cache_budget_trim(files, count, 5, 100, now);
    CHECK_EQ(left, 90);
    int expected[] = {1, 0, 1, 0, 1, 0, 1};
    for (size_t i = 0; i < count; ++i) CHECK_EQ(files[i].remove, expected[i]);

    // The file just written alone over the budget: it goes, and nothing else for it.
    CacheBudgetFile big[] = {{.bytes = 10, .taken = now - 5}, {.bytes = 500, .taken = now}};
    CHECK_EQ(cache_budget_trim(big, 2, 1, 100, now), 10);
    CHECK_EQ(big[0].remove, 0);
    CHECK_EQ(big[1].remove, 1);

    // Another build's file, which no instance of this build can take, goes an hour after an
    // instance of its own last took it; this build's of the same age stays.
    CacheBudgetFile other[] = {{.bytes = 10, .taken = now - 2 * 3600, .foreign = 1},
                               {.bytes = 10, .taken = now - 1800, .foreign = 1},
                               {.bytes = 10, .taken = now - 2 * 3600}};
    CHECK_EQ(cache_budget_trim(other, 3, 3, 100, now), 20);
    CHECK_EQ(other[0].remove, 1);
    CHECK_EQ(other[1].remove, 0);
    CHECK_EQ(other[2].remove, 0);

    // No file kept: the least recently taken go until it fits.
    CacheBudgetFile none[] = {{.bytes = 60, .taken = now - 1}, {.bytes = 60, .taken = now - 2}};
    CHECK_EQ(cache_budget_trim(none, 2, 2, 100, now), 60);
    CHECK_EQ(none[0].remove, 0);
    CHECK_EQ(none[1].remove, 1);
}

static void make_file(int directory, const char *name, size_t bytes, time_t taken) {
    int fd = openat(directory, name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    if (fd < 0) return;
    char *data = malloc(bytes);
    memset(data, 'x', bytes);
    CHECK_EQ(write(fd, data, bytes), (int64_t)bytes);
    free(data);
    struct timespec times[2] = {{.tv_sec = taken}, {.tv_sec = taken}};
    CHECK_EQ(futimens(fd, times), 0);
    close(fd);
}

static int there(int directory, const char *name) {
    struct stat status;
    return fstatat(directory, name, &status, 0) == 0;
}

static void directory(void) {
    char path[] = "/tmp/vmia-cache-budget-XXXXXX";
    CHECK(mkdtemp(path) != NULL);
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dir >= 0);
    time_t now = time(NULL);
    // Four files of 1 MiB on the disk; a fixed budget of 2.5 MiB keeps the two most recently taken.
    make_file(dir, "0000000000000001", MIB, now - 400);
    make_file(dir, "0000000000000002", MIB, now - 300);
    make_file(dir, "0000000000000003", MIB, now - 200);
    make_file(dir, "0000000000000004", MIB, now - 500); // the one just written
    make_file(dir, "0000000000000005.tmp.42", MIB, now - 2 * 86400);
    mkdirat(dir, "a-directory", 0700);                   // not a file: never touched
    // What a file written in the place of 4 may take: the budget, which does not count 4.
    CHECK_EQ(posix_cache_directory_budget(dir, 5 * MIB / 2, "0000000000000004"), 5 * MIB / 2);
    {
        uint64_t with = posix_cache_directory_budget(dir, 0, NULL);
        uint64_t without = posix_cache_directory_budget(dir, 0, "0000000000000004");
        CHECK(without <= with && with - without <= MIB / CACHE_BUDGET_SHARE + 1);
        CHECK(without >= CACHE_BUDGET_LEAST && with <= CACHE_BUDGET_MOST);
    }
    CHECK_EQ(posix_cache_directory_trim(dir, "0000000000000004", 5 * MIB / 2, NULL), 0);
    CHECK(!there(dir, "0000000000000001"));
    CHECK(!there(dir, "0000000000000002"));
    CHECK(there(dir, "0000000000000003"));
    CHECK(there(dir, "0000000000000004"));
    CHECK(!there(dir, "0000000000000005.tmp.42"));
    CHECK(there(dir, "a-directory"));
    // The one just written alone over the budget goes, and says so.
    CHECK_EQ(posix_cache_directory_trim(dir, "0000000000000004", MIB / 2, NULL), -1);
    CHECK(!there(dir, "0000000000000004"));
    // Files named for another build go once no instance took them for an hour; this build's stay.
    make_file(dir, "aaaaaaaaaaaaaaaa-0000000000000006", MIB, now - 2 * 3600);
    make_file(dir, "bbbbbbbbbbbbbbbb-0000000000000007", MIB, now - 2 * 3600);
    make_file(dir, "bbbbbbbbbbbbbbbb-0000000000000008", MIB, now - 600);
    CHECK_EQ(posix_cache_directory_trim(dir, NULL, 16 * MIB, "aaaaaaaaaaaaaaaa-"), 0);
    CHECK(there(dir, "aaaaaaaaaaaaaaaa-0000000000000006"));
    CHECK(!there(dir, "bbbbbbbbbbbbbbbb-0000000000000007"));
    CHECK(there(dir, "bbbbbbbbbbbbbbbb-0000000000000008"));
    unlinkat(dir, "aaaaaaaaaaaaaaaa-0000000000000006", 0);
    unlinkat(dir, "bbbbbbbbbbbbbbbb-0000000000000008", 0);
    unlinkat(dir, "0000000000000003", 0);
    unlinkat(dir, "a-directory", AT_REMOVEDIR);
    close(dir);
    CHECK_EQ(rmdir(path), 0);
}

int main(void) {
    budget();
    trim();
    directory();
    return check_result();
}
