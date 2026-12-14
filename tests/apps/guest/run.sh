#!/bin/sh
# The workloads of tests/apps, run inside the apps rootfs by the guest's own shell: natively in a
# chroot and under vmia, the same script. Everything below is guest programs.
#
#   sh /apps/run.sh WORKLOAD
#
# Each workload works in /tmp/apps/WORKLOAD, made empty first, and exits 0 when it passed. Lines
# that start with "RESULT " are the workload's answer: apps.py compares them between the native
# run and the vmia run, so they hold only what must not depend on the comparator (counts,
# checksums, versions), never timings: apps.py compares them with the references made natively
# (reference/). Daemons a workload starts are stopped by it; apps.py also kills whatever is left of
# the run's process tree when the run ends.
set -eu
# A pipeline fails when any part of it does (the RESULT lines are piped through sed).
set -o pipefail
workload=$1
work=/tmp/apps/$workload
rm -rf "$work"
mkdir -p "$work"
cd "$work"
# HOME in the workload's directory: caches the programs keep there (go's build cache, which
# go.test-nethttp's go vet fills, npm's, pip's) start empty on every run instead of carrying over
# in the rootfs from the run before, so that each run does the same work.
mkdir "$work/home"
export HOME="$work/home" LANG=C.UTF-8 PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin

say() { printf 'RESULT %s\n' "$*"; }
# A workload computes its answer first (answer=$(...)), then says it: under set -e a command that
# fails in an assignment ends the workload, where inside say's arguments it would not.
fail() { printf 'FAIL %s\n' "$*" >&2; exit 1; }

# wait_for SECONDS COMMAND...: polls COMMAND every 0.1 s until it succeeds.
# Whether process $1 has children, none of them one of the pids in $2.
old_workers_gone() {
    now=" $(pgrep -P "$1" | tr '\n' ' ')"
    [ "$now" != " " ] || return 1
    for pid in $2; do
        case "$now" in *" $pid "*) return 1 ;; esac
    done
}

wait_for() {
    limit=$(( $1 * 10 )); shift
    i=0
    until "$@" >/dev/null 2>&1; do
        i=$((i + 1))
        [ "$i" -lt "$limit" ] || return 1
        sleep 0.1
    done
}

# go_test PACKAGE BINARY [SKIP]: a std package's tests, built at setup (apps.py), run in the
# package's directory as `go test` would, in short mode, without the tests SKIP matches.
go_test() {
    cd "/usr/lib/go/src/$1"
    # -test.v through stderr, so that the log of a run stopped at its timeout names the test it was in.
    { "/apps/bin/$2" -test.short -test.count=1 -test.v -test.timeout=10m -test.skip "${3:-^$}" 2>&1
      echo $? >"$work/status"; } | tee "$work/out" | grep -E '^(=== RUN|--- FAIL|panic|FAIL)' >&2
    status=$(cat "$work/status")
    failed=$(sed -n 's/^--- FAIL: \([^ ]*\).*/\1/p' "$work/out" | tr '\n' ' ')
    if [ "$status" -ne 0 ]; then
        tail -n 60 "$work/out" >&2
        fail "go test $1 (exit $status): ${failed:-no test failed}"
    fi
    tail -n 1 "$work/out"
    say "$1 ok"
}

case $workload in
go.stress)
    /apps/bin/stress | sed 's/^/RESULT /'
    ;;
go.test-sync) go_test sync sync.test ;;
go.test-time) go_test time time.test ;;
# TestFindExecutableVsNoexec mounts a tmpfs, which vmia's guests cannot (90-known-defects.md,
# "Application matrix").
go.test-osexec) go_test os/exec osexec.test '^TestFindExecutableVsNoexec$' ;;
# TestCmdGoNoHTTPServer runs go tool nm on the go command, which Alpine strips.
go.test-nethttp) go_test net/http nethttp.test '^TestCmdGoNoHTTPServer$' ;;
go.build)
    # The toolchain: go build with an empty build cache, so it compiles fmt, net/http and their
    # dependencies (many compile and asm processes, a goroutine pool in the go command).
    export GOCACHE="$work/cache" GOPATH="$work/gopath" GOTOOLCHAIN=local
    cp /apps/src/hello.go .
    go build -o hello hello.go
    answer="$(./hello)"
    say "$answer"
    ;;

java.version)
    java -version 2>"$work/out"
    say "$(head -n 1 "$work/out")"
    ;;
java.stress)
    java -cp /apps/java Stress | sed 's/^/RESULT /'
    ;;

sqlite.wal)
    # WAL mode; a writer process commits 200 transactions of 50 rows while 4 reader processes
    # (each 25 sqlite3 runs of 20 queries) read; every count a reader sees must be a whole number
    # of transactions.
    db=$work/t.db
    sqlite3 "$db" 'PRAGMA journal_mode=WAL;' 'CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);' >/dev/null
    {
        echo '.timeout 10000'
        i=0
        while [ $i -lt 200 ]; do
            echo "BEGIN; WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<50)" \
                 "INSERT INTO t(v) SELECT printf('%040d', x + $i * 50) FROM c; COMMIT;"
            i=$((i + 1))
        done
    } >writer.sql
    { echo '.timeout 10000'; i=0; while [ $i -lt 20 ]; do echo 'SELECT count(*) FROM t;'; i=$((i + 1)); done; } >reader.sql
    sqlite3 "$db" <writer.sql &
    writer=$!
    for r in 1 2 3 4; do
        (j=0; while [ $j -lt 25 ]; do sqlite3 "$db" <reader.sql; j=$((j + 1)); done) >"reads.$r" &
    done
    wait $writer
    wait
    torn=$(cat reads.* | awk '$1 % 50 != 0' | wc -l)
    [ "$torn" -eq 0 ] || fail "$torn reads saw a partial transaction"
    echo "reads: $(cat reads.* | wc -l)"
    answer="$(sqlite3 "$db" 'PRAGMA wal_checkpoint(TRUNCATE);' 'PRAGMA integrity_check;' \
           'SELECT count(*), sum(length(v)), max(v) FROM t;' 'PRAGMA journal_mode=DELETE;' | tr '\n' ' ')"
    say "$answer"
    ;;
sqlite.tx)
    # Rollback journal: a rolled back transaction, a savepoint, a constraint error inside a
    # transaction, and a 100000-row insert with an index, then a query that uses it.
    sqlite3 t.db <<'EOF' | sed 's/^/RESULT /'
PRAGMA journal_mode=DELETE;
CREATE TABLE a(k INTEGER PRIMARY KEY, v INTEGER NOT NULL);
BEGIN; INSERT INTO a VALUES(1, 1); ROLLBACK;
BEGIN; INSERT INTO a VALUES(2, 2); SAVEPOINT s; INSERT INTO a VALUES(3, 3); ROLLBACK TO s; COMMIT;
WITH RECURSIVE c(x) AS (SELECT 10 UNION ALL SELECT x+1 FROM c WHERE x<100009)
INSERT INTO a SELECT x, (x * 7919) % 1000 FROM c;
CREATE INDEX av ON a(v);
SELECT count(*), sum(v) FROM a;
SELECT count(*) FROM a WHERE v = 17;
PRAGMA integrity_check;
EOF
    ;;

redis.persist)
    # redis-server with an append-only file fsynced on every write; a short redis-benchmark;
    # 20000 known keys through redis-cli --pipe; BGSAVE and BGREWRITEAOF (both fork); then a
    # restart that must load the same data back.
    port=16379
    start_redis() {
        redis-server --port $port --bind 127.0.0.1 --dir "$work" --appendonly yes --appendfsync always \
            --save '' --daemonize no --logfile "$work/redis.log" &
        wait_for 30 redis-cli -p $port ping || { tail redis.log >&2; fail "redis-server did not start"; }
    }
    info() { redis-cli -p $port info persistence | tr -d '\r' | sed -n "s/^$1://p"; }
    start_redis
    redis-benchmark -p $port -q -n 5000 -c 8 -t set,get,incr,lpush,lpop
    redis-cli -p $port flushall >/dev/null
    awk 'BEGIN { for (i = 0; i < 20000; i++) printf "SET key:%d value:%d\n", i, i * 31 }' | redis-cli -p $port --pipe
    redis-cli -p $port bgsave
    wait_for 60 sh -c "[ \"\$(redis-cli -p $port info persistence | tr -d '\r' | sed -n 's/^rdb_bgsave_in_progress://p')\" = 0 ]" ||
        fail "BGSAVE did not finish"
    [ "$(info rdb_last_bgsave_status)" = ok ] || fail "BGSAVE: $(info rdb_last_bgsave_status)"
    redis-cli -p $port bgrewriteaof
    wait_for 60 sh -c "[ \"\$(redis-cli -p $port info persistence | tr -d '\r' | sed -n 's/^aof_rewrite_in_progress://p')\" = 0 ]" ||
        fail "BGREWRITEAOF did not finish"
    [ "$(info aof_last_bgrewrite_status)" = ok ] || fail "BGREWRITEAOF: $(info aof_last_bgrewrite_status)"
    redis-cli -p $port set after-rewrite yes >/dev/null
    redis-cli -p $port shutdown >/dev/null 2>&1 || true
    wait
    [ -s dump.rdb ] || fail "no dump.rdb"
    start_redis
    say "dbsize $(redis-cli -p $port dbsize) key:777=$(redis-cli -p $port get key:777) after-rewrite=$(redis-cli -p $port get after-rewrite)"
    redis-cli -p $port shutdown nosave >/dev/null 2>&1 || true
    wait
    ;;

nginx.static)
    # A master and 2 worker processes serving 100 small files and a 4 MB one; ab with 8
    # concurrent clients; every file read back with curl and checksummed; a reload by signal
    # (nginx -s reload) that must bring a changed configuration and new workers; nginx -s quit.
    port=18080
    mkdir -p www logs
    i=0
    while [ $i -lt 100 ]; do
        awk -v n=$i 'BEGIN { for (j = 0; j < n * 37; j++) printf "%d ", j * n }' >"www/f$i.html"
        i=$((i + 1))
    done
    head -c 4194304 /dev/zero | tr '\0' 'x' >www/big.bin
    conf() {
        cat >nginx.conf <<EOF
worker_processes 2;
pid $work/nginx.pid;
error_log $work/logs/error.log;
events { worker_connections 256; }
http {
    access_log off;
    sendfile on;
    server {
        listen 127.0.0.1:$port;
        root $work/www;
        location = /version { return 200 "$1\n"; }
    }
}
EOF
    }
    conf one
    nginx -p "$work" -c "$work/nginx.conf"
    wait_for 30 curl -sf "http://127.0.0.1:$port/version" || { cat logs/error.log >&2; fail "nginx did not start"; }
    ab -q -n 2000 -c 8 "http://127.0.0.1:$port/f50.html" >ab.out 2>&1 || { cat ab.out >&2; fail ab; }
    grep -E 'Failed requests|Requests per second' ab.out
    grep -q 'Failed requests: *0' ab.out || fail "ab: failed requests"
    i=0
    while [ $i -lt 100 ]; do
        curl -sf "http://127.0.0.1:$port/f$i.html" >>files.out || { rc=$?; cat logs/error.log >&2; fail "curl f$i.html (exit $rc)"; }
        i=$((i + 1))
    done
    sums=$(md5sum <files.out)
    curl -sf "http://127.0.0.1:$port/big.bin" -o big.out || { rc=$?; cat logs/error.log >&2; fail "curl big.bin (exit $rc)"; }
    big=$(md5sum <big.out)
    before=$(pgrep -P "$(cat nginx.pid)" | sort | tr '\n' ' ')
    conf two
    nginx -p "$work" -c "$work/nginx.conf" -s reload
    wait_for 30 sh -c "curl -sf http://127.0.0.1:$port/version | grep -q two" || fail "reload did not take"
    # The workers once the old ones have left: they leave as their connections end, later or sooner
    # (2 to 4 children right after the new ones start, on Linux too), so the count waits for them.
    wait_for 30 old_workers_gone "$(cat nginx.pid)" "$before" || fail "the old workers did not leave"
    workers=$(pgrep -P "$(cat nginx.pid)" | wc -l)
    nginx -p "$work" -c "$work/nginx.conf" -s quit
    wait_for 30 sh -c "[ ! -e $work/nginx.pid ]" || fail "nginx did not quit"
    say "files ${sums%% *} big ${big%% *} reloaded workers-after-reload $workers"
    ;;

pip.pure)
    # A venv, and pip installing requests and its dependencies from PyPI (pure Python wheels), at
    # the versions of /apps/src/pip-constraints.txt.
    python3 -m venv venv
    venv/bin/pip install -q --no-cache-dir --disable-pip-version-check -c /apps/src/pip-constraints.txt requests==2.32.3
    answer="$(venv/bin/python -c 'import requests, urllib3; print(requests.__version__, urllib3.__version__)')"
    say "$answer"
    ;;
pip.cext)
    # pip building a C extension from its source distribution (gcc, musl-dev; setuptools fetched
    # into an isolated build environment).
    python3 -m venv venv
    venv/bin/pip install -q --no-cache-dir --disable-pip-version-check --no-binary markupsafe markupsafe==3.0.2
    answer="$(venv/bin/python -c 'from markupsafe import _speedups, escape; print(_speedups.__file__.rsplit("/", 1)[1], escape("<a>"))')"
    say "$answer"
    ;;
apk.add)
    # apk as a guest: a fresh root, the signed indexes and packages fetched from the mirror and
    # verified, installed with their dependencies.
    apk add -q --root "$work/root" --initdb --no-cache --keys-dir /etc/apk/keys \
        --repositories-file /etc/apk/repositories --no-scripts jq
    answer="$(apk --root "$work/root" info 2>/dev/null | sort | tr '\n' ' ')"
    say "$answer"
    [ -x "$work/root/usr/bin/jq" ] || fail "no jq"
    ;;

postgres.pgbench)
    # initdb, pg_ctl start (a postmaster and its background processes, shared memory), pgbench
    # initialization and 4 clients of 200 transactions each, pg_ctl stop. PostgreSQL refuses to
    # run as root: everything runs as the postgres user, through su.
    chown postgres:postgres "$work"
    su -s /bin/sh postgres -c "
        set -e
        cd $work
        initdb -D $work/data -A trust -U postgres >initdb.log 2>&1 || { cat initdb.log; exit 1; }
        pg_ctl -D $work/data -o '-p 15432 -k $work -c listen_addresses=' -l $work/pg.log -w start >/dev/null
        pgbench -h $work -p 15432 -i -s 2 postgres >init.log 2>&1 || { cat init.log; exit 1; }
        pgbench -h $work -p 15432 -c 4 -j 2 -t 200 postgres >bench.out 2>&1 || { cat bench.out; exit 1; }
        psql -h $work -p 15432 -Atc 'select count(*), sum(abalance) = (select sum(delta) from pgbench_history) from pgbench_accounts' postgres >q.out
        pg_ctl -D $work/data -m fast -w stop >/dev/null
    " || { cat pg.log >&2 2>/dev/null; fail postgres; }
    grep -E 'processed|tps' bench.out || true
    say "$(grep 'actually processed' bench.out) $(cat q.out)"
    ;;

node.npm)
    # npm installing a package and its dependencies from the registry, as its lock file
    # (/apps/src/npm) has them, then using it.
    mkdir proj
    cd proj
    cp /apps/src/npm/package.json /apps/src/npm/package-lock.json .
    npm ci --no-audit --no-fund --no-update-notifier --loglevel=error >/dev/null
    answer="$(node -e 'require("express"); console.log(require("express/package.json").version,
                    Object.keys(require("./package-lock.json").packages).length)')"
    say "$answer $(ls node_modules | wc -l)"
    ;;

gcc.make-j4)
    # Lua 5.4 built by make -j4 (about 35 gcc, cc1 and as runs, ar, two links), then run.
    cp -r /apps/src/lua-5.4.7 lua
    make -s -C lua/src -j4 CC=gcc MYCFLAGS= linux-noreadline >/dev/null
    answer="$(./lua/src/lua -e 'local t = {} for i = 1, 100000 do t[i] = i * i end print(#t, t[777])')"
    say "$answer"
    ;;

*)
    echo "run.sh: unknown workload $workload" >&2
    exit 2
    ;;
esac
