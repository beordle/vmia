// Exercise the ordinary writable guard mask used by SQLite and a real WAL transaction.
#include <errno.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int guarded_open_np(const char *, const uint64_t *, unsigned, int, ...);
extern int guarded_close_np(int, const uint64_t *);

static int check_guard(const char *name, int guest) {
    const uint64_t guard = 121;
    int fd = guarded_open_np(name, &guard, 15, O_RDWR | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || write(fd, "ok", 2) != 2) return 1;
    if (guest && (dup(fd) != -1 || errno != EPERM || close(fd) != -1 || errno != EPERM)) return 2;
    if (guarded_close_np(fd, &guard)) return 3;
    if (guest) {
        fd = guarded_open_np(name, &guard, 31, O_RDWR | O_CLOEXEC);
        if (fd < 0 || write(fd, "x", 1) != -1 || errno != EPERM || guarded_close_np(fd, &guard)) return 4;
    }
    return unlink(name) ? 5 : 0;
}

static int check_db(const char *name) {
    sqlite3 *db = NULL;
    if (sqlite3_open(name, &db) ||
        sqlite3_exec(db, "PRAGMA journal_mode=WAL; CREATE TABLE t(n); INSERT INTO t VALUES(42)", NULL, NULL, NULL)) {
        fprintf(stderr, "database creation: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return 6;
    }
    if (sqlite3_close(db) || sqlite3_open_v2(name, &db, SQLITE_OPEN_READWRITE, NULL)) return 7;
    sqlite3_stmt *stmt = NULL;
    int ok = !sqlite3_prepare_v2(db, "SELECT n FROM t", -1, &stmt, NULL) &&
             sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 42;
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok && !unlink(name) ? 0 : 8;
}

int main(int argc, char **argv) {
    if (argc < 2) return 9;
    int result = check_guard(argv[1], argc > 2 && !strcmp(argv[2], "guest"));
    return result ? result : check_db(argv[1]);
}
