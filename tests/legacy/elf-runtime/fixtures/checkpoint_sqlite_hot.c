#define _GNU_SOURCE
#include "checkpoint_pager_stats.h"
#include "sqlite3.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { PAYLOAD_BYTES = 768 };

typedef struct {
    sqlite3 *db;
    sqlite3_stmt *point, *scan;
    int rows, points, scans;
} Workload;

static void fail(const char *operation, sqlite3 *db) {
    fprintf(stderr, "SQLite hot benchmark: %s%s%s\n", operation, db ? ": " : "", db ? sqlite3_errmsg(db) : "");
    _exit(125);
}

static int argument(const char *text) {
    char *end;
    long value = strtol(text, &end, 10);
    if (!*text || *end || value < 1 || value > INT_MAX) fail("numeric argument", NULL);
    return (int)value;
}

static void create_data(Workload *w) {
    if (sqlite3_open(":memory:", &w->db) != SQLITE_OK) fail("open database", w->db);
    char *sql = sqlite3_mprintf(
        "PRAGMA page_size=4096;"
        "PRAGMA temp_store=MEMORY;"
        "BEGIN;"
        "CREATE TABLE events(id INTEGER PRIMARY KEY, tenant INTEGER NOT NULL, payload BLOB NOT NULL);"
        "WITH RECURSIVE seq(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM seq WHERE n < %d) "
        "INSERT INTO events SELECT n,n%%97,randomblob(%d) FROM seq;"
        "CREATE INDEX events_by_tenant ON events(tenant,id);"
        "COMMIT;", w->rows, PAYLOAD_BYTES);
    if (!sql || sqlite3_exec(w->db, sql, NULL, NULL, NULL) != SQLITE_OK) fail("populate database", w->db);
    sqlite3_free(sql);
}

static void checkpoint_boundary(void) {
    int flags = fcntl(STDIN_FILENO, F_GETFL);
    if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) ||
        printf("VMIA_SQLITE_READY %s\n", sqlite3_libversion()) < 0 || fflush(stdout)) fail("checkpoint handshake", NULL);
    for (;;) {
        char command;
        ssize_t count = read(STDIN_FILENO, &command, 1);
        if (count == 1) {
            if (command != 'G' || fcntl(STDIN_FILENO, F_SETFL, flags)) fail("restore handshake", NULL);
            return;
        }
        if (!count || (errno != EAGAIN && errno != EINTR)) fail("wait for restored worker", NULL);
        for (volatile unsigned spin = 0; spin < 10000; ++spin) {}
    }
}

static DarwinPagerStats pager_stats(void) {
    DarwinPagerStats out = {0};
    if (syscall(VMIA_DARWIN_PAGER_STATS_SYSCALL, &out)) fail("read Darwin pager counters", NULL);
    return out;
}

static uint64_t clock_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) fail("read monotonic clock", NULL);
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

static void run_points(const Workload *w, int count) {
    uint32_t state = 1;
    for (int n = 0; n < count; ++n) {
        state = state * UINT32_C(1664525) + UINT32_C(1013904223);
        int key = (int)(state % (uint32_t)w->rows) + 1;
        if (sqlite3_bind_int(w->point, 1, key) != SQLITE_OK ||
            sqlite3_step(w->point) != SQLITE_ROW ||
            sqlite3_column_int(w->point, 0) != key % 97 ||
            sqlite3_column_int(w->point, 1) != PAYLOAD_BYTES ||
            sqlite3_step(w->point) != SQLITE_DONE ||
            sqlite3_reset(w->point) != SQLITE_OK) fail("verify primary-key result", w->db);
    }
}

static void run_scans(const Workload *w, int count) {
    int64_t id_sum = (int64_t)w->rows * (w->rows + INT64_C(1)) / 2;
    int64_t payload = (int64_t)w->rows * PAYLOAD_BYTES;
    for (int n = 0; n < count; ++n) {
        if (sqlite3_step(w->scan) != SQLITE_ROW ||
            sqlite3_column_int64(w->scan, 0) != w->rows ||
            sqlite3_column_int64(w->scan, 1) != id_sum ||
            sqlite3_column_int64(w->scan, 2) != payload ||
            sqlite3_column_int64(w->scan, 3) != w->rows ||
            sqlite3_step(w->scan) != SQLITE_DONE ||
            sqlite3_reset(w->scan) != SQLITE_OK) fail("verify table scan result", w->db);
    }
}

typedef struct {
    uint64_t elapsed_ns;
    DarwinPagerStats delta;
} Measurement;

static DarwinPagerStats difference(DarwinPagerStats start, DarwinPagerStats end) {
    return (DarwinPagerStats){end.snapshot_faults - start.snapshot_faults, end.snapshot_pages - start.snapshot_pages,
                            end.vm_faults - start.vm_faults, end.vm_pageins - start.vm_pageins};
}

static Measurement measure(const Workload *w, void (*run)(const Workload *, int), int count, int warm_count) {
    int ready = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        DarwinPagerStats before = pager_stats();
        uint64_t started = clock_ns();
        run(w, ready ? count : warm_count);
        uint64_t elapsed = clock_ns() - started;
        DarwinPagerStats delta = difference(before, pager_stats());
        if (ready) return (Measurement){elapsed, delta};
        ready = !delta.snapshot_faults && !delta.snapshot_pages && !delta.vm_faults && !delta.vm_pageins;
    }
    fail("working set never reached a full pass without snapshot faults or page-ins", w->db);
    return (Measurement){0};
}

static void print_measurement(const char *name, int count, Measurement m) {
    printf("%s %d %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
           name, count, m.elapsed_ns, m.delta.snapshot_faults, m.delta.snapshot_pages, m.delta.vm_faults, m.delta.vm_pageins);
}

int main(int argc, char **argv) {
    if (argc != 4) fail("expected row, point-query and scan counts", NULL);
    Workload w = {.rows = argument(argv[1]), .points = argument(argv[2]), .scans = argument(argv[3])};
    create_data(&w);
    checkpoint_boundary();

    const char *scan = "SELECT count(*),sum(id),sum(length(payload)),sum(length(substr(payload,1,1))) "
                       "FROM events NOT INDEXED";
    if (sqlite3_prepare_v2(w.db, "SELECT tenant,length(payload) FROM events WHERE id=?1", -1, &w.point, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(w.db, scan, -1, &w.scan, NULL) != SQLITE_OK) fail("prepare workload", w.db);

    // Traverse the complete table before timing points. The other warmup
    // repeats the same prepared point statement and deterministic key stream.
    run_scans(&w, 1);
    Measurement point = measure(&w, run_points, w.points, w.points);
    Measurement full = measure(&w, run_scans, w.scans, 1);
    DarwinPagerStats total = pager_stats();
    print_measurement("point", w.points, point);
    print_measurement("scan", w.scans, full);
    printf("total %" PRIu64 " %" PRIu64 "\n", total.snapshot_faults, total.snapshot_pages);
    _exit(fflush(stdout) ? 125 : 0);
}
