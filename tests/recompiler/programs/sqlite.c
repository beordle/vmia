// A wider workload over a database in a file: SQL of most kinds and the C interface around it.
// Everything printed is the same on every run.
#include "sqlite3.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int row(void *x, int n, char **v, char **c) {
    (void)x, (void)c;
    for (int i = 0; i < n; ++i) printf("%s%s", i ? "|" : "", v[i] ? v[i] : "NULL");
    putchar('\n');
    return 0;
}
static void run(sqlite3 *db, const char *sql) {
    char *e = NULL;
    if (sqlite3_exec(db, sql, row, NULL, &e)) printf("error: %s (%d)\n", e ? e : "?", sqlite3_extended_errcode(db)), sqlite3_free(e);
}
static void twice(sqlite3_context *c, int n, sqlite3_value **v) {
    (void)n;
    switch (sqlite3_value_type(v[0])) {
    case SQLITE_INTEGER: sqlite3_result_int64(c, 2 * sqlite3_value_int64(v[0])); break;
    case SQLITE_FLOAT: sqlite3_result_double(c, 2 * sqlite3_value_double(v[0])); break;
    case SQLITE_BLOB: sqlite3_result_blob(c, sqlite3_value_blob(v[0]), sqlite3_value_bytes(v[0]), SQLITE_TRANSIENT); break;
    case SQLITE_NULL: sqlite3_result_error(c, "twice nothing", -1); break;
    default: sqlite3_result_text(c, (const char *)sqlite3_value_text(v[0]), -1, SQLITE_TRANSIENT);
    }
}
static void xor_step(sqlite3_context *c, int n, sqlite3_value **v) {
    (void)n;
    int *s = sqlite3_aggregate_context(c, sizeof *s);
    if (s) *s ^= sqlite3_value_int(v[0]);
}
static void xor_value(sqlite3_context *c) {
    int *s = sqlite3_aggregate_context(c, 0);
    sqlite3_result_int(c, s ? *s : 0);
}
static int backwards(void *x, int an, const void *a, int bn, const void *b) {
    (void)x;
    int r = memcmp(b, a, (size_t)(an < bn ? an : bn));
    return r ? r : bn - an;
}
static int updates, commits, rollbacks, steps, asked, traced;
static void on_update(void *x, int op, const char *d, const char *t, sqlite3_int64 id) { (void)x, (void)op, (void)d, (void)t, (void)id, ++updates; }
static int on_commit(void *x) { (void)x; return ++commits, 0; }
static void on_rollback(void *x) { (void)x, ++rollbacks; }
static int on_step(void *x) { (void)x; return ++steps, 0; }
static int on_trace(unsigned k, void *x, void *p, void *q) { (void)k, (void)x, (void)p, (void)q; return ++traced, 0; }
static int allow(void *x, int op, const char *a, const char *b, const char *c, const char *d) {
    (void)x, (void)b, (void)c, (void)d, ++asked;
    return op == SQLITE_DELETE && a && !strcmp(a, "kept") ? SQLITE_DENY : SQLITE_OK;
}
static void sql_basic(sqlite3 *db) {
    run(db, "pragma journal_mode; pragma page_size=1024; pragma foreign_keys=on; pragma encoding; pragma user_version=7; pragma user_version; pragma cache_size=20");
    run(db, "create table p(id integer primary key autoincrement, name text not null collate nocase, v real default 1.5, b blob, n numeric, check(v > -100), unique(name, v));"
            "create table c(pid int references p(id) on delete cascade on update set null, k text primary key, x int generated always as (length(k) * 2) stored, y as (x + 1)) without rowid;"
            "create table s(a int, b text, c any) strict; create index px on p(v desc) where v > 3; create index pe on p(lower(name), n + 1);"
            "create view w as select p.name, c.k, c.x, c.y from p left join c on c.pid = p.id");
    run(db, "begin; with recursive n(i) as (select 1 union all select i + 1 from n where i < 60) insert into p(name, v, b, n) select 'Row' || i, i * 0.75, zeroblob(i % 9), i * i from n; commit");
    run(db, "insert into c(pid, k) select id, 'key' || id from p where id % 4 = 0; insert into s values(1, 'x', x'00ff'), (2, 'y', 3.5); insert into s values('no', 1, 2)");
    run(db, "insert into p(id, name, v) values(3, 'again', 9) on conflict(id) do update set name = excluded.name || '!', v = v + 1 returning id, name, v");
    run(db, "insert or ignore into p(id, name) values(1, 'dup'); replace into p(id, name) values(2, 'replaced'); insert into p(name) values(null); insert into c(pid, k) values(999, 'orphan')");
    run(db, "select * from w where x is not null order by y desc, k limit 4 offset 2; select count(*), count(distinct pid) from c");
    run(db, "update p set id = 1000 where id = 8; delete from p where id in (12, 16, 20); select count(*), sum(pid is null) from c");
    run(db, "select name, n from p where lower(name) = 'row9' or n between 100 and 200 or name like 'ROW1_' order by 2, 1 desc limit 7");
    run(db, "savepoint a; delete from p; savepoint b; insert into p(name) values('in b'); rollback to b; release b; rollback to a; release a; select count(*) from p");
    run(db, "analyze; select tbl, idx from sqlite_stat1 order by 1, 2; reindex; pragma optimize; explain query plan select * from p, c where p.id = c.pid and p.v > 10 order by p.name");
}
static void sql_alter(sqlite3 *db) {
    run(db, "create table al(a int, b text, c int); create index ali on al(b); insert into al values(1,'one',10),(2,'two',20); alter table al rename to al2;"
            "alter table al2 rename column b to bee; alter table al2 add column d text default 'new'; alter table al2 drop column c; select * from al2; select sql from sqlite_schema where tbl_name = 'al2'");
    run(db, "create trigger t1 before update of bee on al2 when new.a > 1 begin select raise(abort, 'not that one'); end; update al2 set bee = 'x'; update al2 set bee = 'y' where a = 1; select * from al2");
    run(db, "create trigger t2 instead of insert on w begin insert into p(name) values(new.name || ' by view'); end; insert into w(name) values('made'); select name from p where name like '%view'; drop trigger t2; drop view w; drop index px; drop table al2");
    run(db, "create temp table tt as select id, name from p where id < 6; select * from tt; select count(*) from temp.sqlite_schema; alter table nosuch rename to x; create table p(x)");
}
static void sql_functions(sqlite3 *db) {
    run(db, "select date('2024-01-31', '+1 month'), datetime('2024-02-29 12:34:56', '-1 day', 'start of month'), time('12:00', '+90 minutes'), julianday('2000-01-01'), strftime('%Y %j %H:%M:%f %w %W %s', '2023-07-04 05:06:07.891')");
    run(db, "select unixepoch('2001-09-09'), datetime(1e9, 'unixepoch'), timediff('2024-03-01', '2023-01-15'), date('2024-06-15', 'weekday 0'), datetime(2460000.5), date('nonsense'), strftime('%d %e %I %p %R %T %u %G-%V', '2022-12-31')");
    run(db, "select abs(-5), abs(-2.5), char(72, 105), concat('a', 1, null), concat_ws('-', 'a', 'b'), format('%.3f %e %g %s %q %Q %w %c %%', 3.14159, 12345.678, 0.0001, 'str', 'it''s', 'it''s', 'a\"b', 'z'), iif(1, 2, 3), instr('hello', 'll')");
    run(db, "select ltrim('  a '), rtrim('xxaxx', 'x'), trim(' b '), max(1, 2, 3), min('a', 'b'), nullif(1, 1), quote('a''b'), quote(x'01ab'), quote(1.5), replace('banana', 'an', 'AN'), round(2.567, 2), sign(-3) from (select 1)");
    run(db, "select unhex('4142'), unicode('A'), likely(1), zeroblob(2) = x'0000', hex(randomblob(4)) <> '', typeof(random()), substr('hello', -3, 2), substring('abc', 2), octet_length('é'), length('é'), lower('ABC'), last_insert_rowid() > 0, changes() >= 0, total_changes() > 0");
    run(db, "select 7 / 2, 7 % 3, 7 / 0, 7.0 / 2, 1 << 5, -9 >> 1, 6 & 3, 6 | 3, ~6, 9223372036854775807 + 1, -9223372036854775808, 0x1F, 1e308 * 10, cast('12abc' as int), cast(3.9 as int), cast('1e3' as real), cast(5 as text) || 'x', not 0, 1 is null, null is not 1");
    run(db, "select 'a' < 'B' collate nocase, 'abc' like 'A_C', 'a%c' like 'a\\%c' escape '\\', 'abc' glob '[a-c]?[!x]', 5 between 1 and 9, 3 in (1, 2, 3), (1, 2) < (1, 3), exists(select 1), case 3 when 1 then 'a' when 3 then 'b' else 'c' end, 1.0 = 1");
    run(db, "select acos(1), sin(0), sqrt(16), pow(2, 10), ln(1), ceil(1.2), floor(-1.2), mod(7, 4), pi() > 3, trunc(2.7), degrees(0), log2(8), exp(0), atan2(0, 1)");
    run(db, "select avg(n), total(n), sum(n), group_concat(id), string_agg(id, ';'), max(v), min(v), count(*) filter (where id % 2) from p where id < 9");
}
static void sql_json(sqlite3 *db) {
    run(db, "select json(' { \"a\" : [ 1, 2.5, \"x\\u0041\", null, true ] } '), json_array(1, 'two', null, json('[3]')), json_object('k', 1, 'l', 'm'), json_array_length('[1,2,3]'), json_type('{\"a\":1}', '$.a'), json_valid('{bad'), json_quote('q\"')");
    run(db, "select json_set('{\"a\":1}', '$.b', 2, '$.a', 9), json_insert('[1,2]', '$[#]', 3), json_replace('{\"a\":1}', '$.a', 'z'), json_remove('[1,2,3]', '$[1]'), json_patch('{\"a\":1,\"b\":2}', '{\"b\":null,\"c\":3}'), '{\"a\":{\"b\":5}}' -> 'a', '{\"a\":{\"b\":5}}' ->> '$.a.b'");
    run(db, "select key, value, type, fullkey, path from json_tree('{\"a\":[1,{\"b\":true}],\"c\":\"d\"}'); select sum(value) from json_each('[1,2,3,4]'); select json_group_array(id), json_group_object(id, name) from p where id < 4");
    run(db, "select json_pretty('{\"a\":[1,2],\"b\":{}}'), json_error_position('[1,2'), json(jsonb('{a:0x10, b:+1.5, c:[.5,Infinity],}')), hex(jsonb_array(1, 'a')), json_extract('{\"a\":1,\"b\":[2]}', '$.a', '$.b', '$.c'); select json('{'), 1");
}
static void sql_queries(sqlite3 *db) {
    run(db, "select id, row_number() over w, rank() over w, dense_rank() over w, ntile(3) over w, lag(id, 1, 0) over w, lead(id) over w, first_value(id) over w, last_value(id) over w, nth_value(id, 2) over w, percent_rank() over w, cume_dist() over w from p where id < 8 window w as (order by v desc)");
    run(db, "select id, sum(n) over (order by id rows between 2 preceding and 1 following), avg(v) over (partition by id % 2 order by id range between 1 preceding and current row), count(*) over (order by id % 3 groups between unbounded preceding and 1 preceding exclude ties), group_concat(id) over (order by id rows 2 preceding), min(v) over (order by id rows between 1 preceding and 1 following) from p where id < 9");
    run(db, "select id from p where id < 5 union select id from p where id < 3 intersect select id from p where id > 1 except select 3 order by 1; select id from p where id < 3 union all select pid from c where pid < 30 order by 1 desc limit 5");
    run(db, "with a as materialized (select id, n from p where id < 6), b as not materialized (select id * 2 i from a) select * from a natural join (select id from a where n > 4) join b on b.i = a.id order by 1; select * from (values(1, 'x'), (2, 'y')) full join (select 2 q, 'z' r union select 3, 'w') on column1 = q");
    run(db, "select id % 5 g, count(*) c, (select max(n) from p q where q.id % 5 = p.id % 5) m from p group by g having c > 2 order by c, g desc; select distinct id % 3, v > 20 from p order by 1, 2; select name from p where id = (select max(id) from p) or exists (select 1 from c where pid = p.id and k like '%4') order by v, n");
    run(db, "update p set v = s.t from (select pid, count(*) t from c group by pid) s where s.pid = p.id; delete from p where id in (select id from p order by v limit 2) returning id; select total(v) from p; select rowid, * from s; select * from p indexed by pe where lower(name) = 'row30'");
    run(db, "pragma table_info(p); pragma table_xinfo(c); pragma index_list(p); pragma index_xinfo(pe); pragma foreign_key_list(c); pragma foreign_key_check; pragma table_list(p); pragma quick_check; pragma collation_list; select name from pragma_function_list where name like 'json_a%' order by 1 limit 3");
    run(db, "explain select * from p where id = 5; select * from p where");
}
static void sql_wrong(sqlite3 *db) {
    static const char *const wrong[] = {"select * from nosuch", "select nosuch(1)", "select 1 +", "select 'open", "insert into p values(1)", "select * from p group by 99",
        "attach 'x' as main", "select a.b.c.d from p", "create index i on nosuch(x)", "select max(n) from p where max(n) > 1", "select * from p natural join c using (x)", "insert into w values(1)",
        "create table z(a primary key, b primary key)", "commit", "release nosuch", "update p set nosuch = 1", "select (select 1, 2)", "pragma nosuch", "create trigger x after insert on nosuch begin select 1; end", "select * from p order by 1 limit 'x'"};
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; ++i) run(db, wrong[i]);
}
static void api(sqlite3 *db) {
    sqlite3_create_function(db, "twice", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, twice, NULL, NULL);
    sqlite3_create_window_function(db, "xors", 1, SQLITE_UTF8, NULL, xor_step, xor_value, xor_value, xor_step, NULL);
    sqlite3_create_collation(db, "backwards", SQLITE_UTF8, NULL, backwards);
    sqlite3_update_hook(db, on_update, NULL), sqlite3_commit_hook(db, on_commit, NULL), sqlite3_rollback_hook(db, on_rollback, NULL);
    sqlite3_progress_handler(db, 50, on_step, NULL), sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_ROW, on_trace, NULL), sqlite3_busy_timeout(db, 10);
    sqlite3_set_authorizer(db, allow, NULL);
    run(db, "create table kept(a, b); insert into kept values(1, 'a'), (2, 'b'), (3, 'c'); delete from kept; select twice(a), twice(b), twice(a + 0.5), twice(x'01') from kept order by b collate backwards; select twice(null)");
    run(db, "select xors(a), xors(a) filter (where a > 1) from kept; select xors(a) over (order by a rows 1 preceding) from kept; begin; insert into kept values(4, 'd'); rollback");
    sqlite3_set_authorizer(db, NULL, NULL), sqlite3_progress_handler(db, 0, NULL, NULL), sqlite3_trace_v2(db, 0, NULL, NULL);
    printf("updates %d commits %d rollbacks %d steps %d asked %d traced %d\n", updates, commits, rollbacks, steps > 0, asked > 0, traced > 0);
    sqlite3_stmt *s;
    const char *tail;
    sqlite3_prepare_v3(db, "select :a, @b, ?5, $c, a, b from kept where a >= :a; select 1", -1, SQLITE_PREPARE_PERSISTENT, &s, &tail);
    printf("%d %s %d tail %s\n", sqlite3_bind_parameter_count(s), sqlite3_bind_parameter_name(s, 2), sqlite3_bind_parameter_index(s, "$c"), tail);
    sqlite3_bind_int64(s, 1, 2), sqlite3_bind_blob(s, 2, "\1\2", 2, SQLITE_STATIC), sqlite3_bind_null(s, 5), sqlite3_bind_zeroblob(s, 6, 3);
    while (sqlite3_step(s) == SQLITE_ROW)
        for (int i = 0; i < sqlite3_column_count(s); ++i)
            printf("%s %d %d %lld %g %s;", sqlite3_column_name(s, i), sqlite3_column_type(s, i), sqlite3_column_bytes(s, i), sqlite3_column_int64(s, i), sqlite3_column_double(s, i),
                   sqlite3_column_decltype(s, i) ? sqlite3_column_decltype(s, i) : "-");
    char *x = sqlite3_expanded_sql(s);
    printf("\n%s %d %d\n", x, sqlite3_stmt_readonly(s), sqlite3_stmt_status(s, SQLITE_STMTSTATUS_RUN, 0));
    sqlite3_free(x), sqlite3_clear_bindings(s), sqlite3_finalize(s);
    const void *t16;
    sqlite3_prepare16_v2(db, "s\0e\0l\0e\0c\0t\0 \0?\0|\0|\0'\0z\0'\0\0", -1, &s, &t16);
    sqlite3_bind_text16(s, 1, "h\0i\0\0", -1, SQLITE_TRANSIENT);
    if (sqlite3_step(s) == SQLITE_ROW) printf("%d ", sqlite3_column_bytes16(s, 0)), printf("%s\n", (const char *)sqlite3_column_text(s, 0));
    sqlite3_finalize(s);
    char **table, *e = NULL;
    int nr, nc;
    sqlite3_get_table(db, "select * from kept", &table, &nr, &nc, &e), printf("%d x %d %s %s\n", nr, nc, table[0], table[nc]), sqlite3_free_table(table);
    run(db, "create table bl(x blob); insert into bl values(zeroblob(3000)), (zeroblob(5))");
    sqlite3_blob *b;
    char buffer[16];
    if (!sqlite3_blob_open(db, "main", "bl", "x", 1, 1, &b)) {
        printf("blob %d %d", sqlite3_blob_bytes(b), sqlite3_blob_write(b, "incremental", 11, 2000));
        printf(" %d %.11s", sqlite3_blob_read(b, buffer, 11, 2000), buffer), printf(" %d %d\n", sqlite3_blob_reopen(b, 2), sqlite3_blob_bytes(b)), sqlite3_blob_close(b);
    }
    const char *type, *coll;
    int nn, pk, ai, now, high;
    printf("%d ", sqlite3_table_column_metadata(db, "main", "p", "id", &type, &coll, &nn, &pk, &ai)), printf("%s %s %d %d %d\n", type, coll, nn, pk, ai);
    sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_USED, &now, &high, 0), sqlite3_status(SQLITE_STATUS_MEMORY_USED, &now, &high, 0), printf("used %d\n", now > 0);
    printf("%d %d %d %s %s\n", sqlite3_complete("select 1;"), sqlite3_complete("create trigger a begin select 1;"), sqlite3_limit(db, SQLITE_LIMIT_LENGTH, -1), sqlite3_errstr(SQLITE_BUSY), sqlite3_errmsg(db));
    printf("%d %d %d\n", sqlite3_strglob("a*", "abc"), sqlite3_strlike("a%", "xbc", 0), sqlite3_stricmp("ABC", "abd"));
}
static void files(sqlite3 *db, const char *name) {
    char other[200], sql[400];
    snprintf(other, sizeof other, "%s.2", name), remove(other);
    snprintf(sql, sizeof sql, "attach '%s' as o; create table o.copy as select * from p; select count(*) from o.copy; begin; insert into o.copy select * from p where id < 30; insert into kept values(9, 'two files'); commit; detach o", other);
    run(db, sql);
    sqlite3 *to, *again;
    if (!sqlite3_open_v2(other, &to, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL)) {
        sqlite3_backup *b = sqlite3_backup_init(to, "main", db, "main");
        while (b && sqlite3_backup_step(b, 5) == SQLITE_OK) printf("left %d of %d\n", sqlite3_backup_remaining(b), sqlite3_backup_pagecount(b));
        printf("backup %d\n", sqlite3_backup_finish(b));
        run(to, "select count(*) from p; pragma integrity_check; pragma auto_vacuum=incremental; vacuum; delete from p where id % 2; pragma incremental_vacuum(3); pragma freelist_count");
    }
    // Two connections on one file: one is refused while the other writes.
    sqlite3_open(other, &again), run(to, "begin immediate; insert into kept values(5, 'held')"), run(again, "select count(*) from kept; insert into kept values(6, 'refused')");
    run(to, "rollback"), run(again, "insert into kept values(6, 'taken')"), sqlite3_close_v2(again);
    run(to, "pragma locking_mode=exclusive; pragma journal_mode=wal; insert into kept values(7, 'in the log'); update p set n = n + 1; begin; delete from kept; rollback; pragma wal_checkpoint(truncate); select count(*) from kept; pragma journal_mode=delete; pragma journal_mode=persist; insert into kept values(8, 'x'); pragma journal_mode=truncate; insert into kept values(8, 'x'); pragma journal_mode=memory; insert into kept values(8, 'y')");
    sqlite3_int64 size;
    unsigned char *image = sqlite3_serialize(to, "main", &size, 0);
    sqlite3_close(to);
    sqlite3_open(":memory:", &to), printf("image %lld %d\n", (long long)size, sqlite3_deserialize(to, "main", image, size, size, SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_RESIZEABLE));
    run(to, "select count(*), total(n) from p; insert into kept values(1, 'in the image'); select count(*) from kept"), sqlite3_close(to);
    FILE *f = fopen(other, "r+b"); // damaged: an interior page overwritten
    if (f) fseek(f, 1024 * 3, SEEK_SET), fwrite(sql, 1, 300, f), fclose(f);
    sqlite3_open(other, &to), run(to, "pragma integrity_check(2); select count(*), sum(length(name)) from p"), sqlite3_close(to);
    f = fopen(other, "wb"), fputs("this is no database, whatever its name says; it is a text that goes on for a while, past the header's hundred bytes", f), fclose(f);
    sqlite3_open(other, &to), run(to, "select * from sqlite_schema"), sqlite3_close(to), remove(other);
    snprintf(sql, sizeof sql, "vacuum into '%s'; vacuum", other), run(db, sql), remove(other);
}
static void sql_big(sqlite3 *db, int rows) { // pages that split and join, a sort that does not fit in memory
    char sql[400];
    snprintf(sql, sizeof sql, "create table big(a integer primary key, b text, c int); create index bigc on big(c, b); with recursive n(i) as (select 1 union all select i + 1 from n where i < %d) insert into big select i, substr('abcdefghijklmnopqrstuvwxyz', i %% 20 + 1) || (i * 7919 %% 1009), i * 31 %% 97 from n", rows);
    run(db, sql);
    run(db, "insert into big values(1000000, hex(zeroblob(3000)), 5); update big set b = b || b where a % 7 = 0; select count(*), sum(length(b)) from big; select a, substr(b, 1, 9) from big order by b desc, a limit 3; delete from big where a % 3; select c, count(*) from big where c < 5 group by c; delete from big where a > 30; select count(*) from big; drop table big");
    run(db, "create table h(x int, y int); insert into h select id, id * 2 from p; select count(*) from h join p on h.y = p.n + 0 join h i on i.x = h.y; select count(*) from h a, h b where a.x = b.y or a.y = b.x; drop table h");
}
int main(int argc, char **argv) {
    const char *name = argc > 1 ? argv[1] : "drv2.db";
    remove(name);
    sqlite3 *db;
    sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 1), sqlite3_soft_heap_limit64(1 << 24);
    if (sqlite3_open(name, &db)) return 1;
    sqlite3_extended_result_codes(db, 1);
    sql_basic(db), sql_alter(db), sql_functions(db), sql_json(db), sql_queries(db), sql_wrong(db), api(db), files(db, name), sql_big(db, argc > 2 ? atoi(argv[2]) : 120);
    int r = sqlite3_close(db);
    sqlite3_shutdown(), remove(name);
    printf("closed %d\n", r);
    return r != 0;
}
