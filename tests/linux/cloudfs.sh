#!/bin/sh
# What cloudfs promises of a volume when its instance ends in any way (refactor/63-cloudfs.md): the
# guest is cloudfs.c.
#
# Usage: cloudfs.sh VMIA GUEST DIR CASE
#   restore   what an instance leaves is there for the next, from the store alone
#   kill      kill -9 of the whole instance loses no write while the machine stands, and what the store
#             alone gives back is one moment, with every synced write
#   large     files larger than the volume's limit: no more than it is on the disk, and every byte is there,
#             also after kill -9 at any time
#   threads   threads of one process that change the volume in every way at once all get on
#   full      the host's disk is smaller than the volume's limit and fills up: what is uploaded makes room, and every
#             byte is there. Skipped, with status 77, where this user may not mount a small one
#   takeover  an instance that opens the session ends the one that has it
#   outage    a store that fails holds fsync up, and loses nothing once it is back
# and with the session at servers (cloudfs_servers.py), where $store and $store.b are two machines' own:
#   servers   the instance is killed and goes on at the other machine, while the servers lose answers and
#             connections: every synced write is there
#   apart     as large, with those servers, which are also away for a while as pieces are read
#   ahead     a file that is read from one piece to the next, either way, is brought before it is asked for, in few
#             requests; one that is read here and there is not
#   resize    vmia volume lowers the limit of a running instance and raises it, also while the servers are away: the
#             files come to take no more than it, and no write is lost
#   s3        as large and servers, with a real object store and only the metadata proxy of those servers
#             (cloudfs_s3.py says how it is named), or with VMIA_TEST_VERSITYGW, a program that is one
#             (versitygw.sh makes it), started here. Neither: skipped, with status 77
#   snapshot  sessions begin where a snapshot's guest was: its memory, open files, shared mapping and lock with
#             the files of that moment; and the restores and snapshots that are refused
#   template  sessions begin as what another was at one moment, and neither sees what the other does; a file keeps its
#             inode number in them and wherever a session goes on
#   ends      vmia wait says why an instance ended; and one that is started while the servers are away waits for them,
#             says so, can be stopped, and does not take back a session that another has opened since
#   moved     as takeover, from the other machine; and as outage, with servers that refuse everything
set -eu
vmia=$1 guest=$2 store=$3/cloudfs-$4 case=$4
if [ "$case" = full ] && [ -z "${CLOUDFS_OWN_MOUNTS:-}" ]; then
    unshare -rm true 2>/dev/null || { echo "skipped: no mounts of its own"; exit 77; }
    CLOUDFS_OWN_MOUNTS=1 exec unshare -rm sh "$0" "$@"
fi
rm -rf "$store" "$store".*
run() { # guest's arguments...
    "$vmia" run --root / --debug cloudfs-interval=100 ${debug:+--debug "$debug"} -v "$store:/mnt:cloudfs=${limit:-256M}" "$guest" "$@" /mnt
}
start() { # guest's arguments...: in the background as $instance, with its output in $store.out and .err
    : >"$store.out"
    # In a session of its own, so that all its processes are killed at once, and no others.
    setsid "$vmia" run ${name:+--name "$name"} --root / --debug cloudfs-interval=100 -v "$store:/mnt:cloudfs=${limit:-256M}" \
        "$guest" "$@" /mnt >"$store.out" 2>"$store.err" &
    instance=$!
}
kill_all() {
    kill -9 $(ps -o pid= -s $instance)
    wait $instance 2>/dev/null || true
}
fail() { echo "cloudfs.sh $case: $*" >&2; exit 1; }
wait_for() { # file text
    i=0
    until grep -q "$2" "$1" 2>/dev/null; do
        i=$((i + 1))
        [ $i -lt 600 ] || fail "no \"$2\" in $1"
        sleep 0.05
    done
}
servers() { # starts them, with the stores that name them
    servers=$store.servers
    mkdir -p "$servers" "$store" "$store.b"
    python3 "$(dirname "$0")/cloudfs_servers.py" "$servers" 2>"$servers/err" &
    server=$!
    trap 'kill $server' EXIT
    i=0
    until [ -e "$servers/port" ]; do
        i=$((i + 1))
        [ $i -lt 200 ] || fail "no servers: $(cat "$servers/err")"
        sleep 0.05
    done
    url=http://127.0.0.1:$(cat "$servers/port")
    printf '%s\n' '# two machines' 'session s-1' "metadata $url/meta" "objects $url/bucket" 'prefix brains' \
        'region test-1' >"$store/remote"
    printf '%s\n' 'access-key AKTEST' 'secret-key secret/of+tests' 'session-token session-token' \
        'metadata-token metadata-token' >"$store/credentials"
    cp "$store/remote" "$store/credentials" "$store.b"
}
elsewhere() { # command...: on the other machine
    here=$store
    store=$store.b
    "$@"
    store=$here
}
last() { grep -E '^[0-9]+$' "$1" | tail -1; }

case $case in
restore)
    limit=16M
    run files
    run left
    rm -rf "$store/work"
    run left
    ;;
threads)
    timeout 60 "$vmia" run --root / -v "$store:/mnt:cloudfs=64M" "$guest" threads /mnt || fail "status $?: 124 is a standstill"
    ;;
kill)
    for round in 1 2 3 4 5 6; do
        start write
        wait_for "$store.out" 00
        sleep 0.$round
        kill_all
        # A line that the kill cut short names a smaller number.
        synced=$(last "$store.out")
        [ $((round % 2)) = 1 ] || rm -rf "$store/work"
        have=$(run check)
        [ "$have" -ge "$synced" ] || fail "round $round: $synced were synced, $have are there"
    done
    ;;
large)
    limit=16M
    start large
    most=0
    while kill -0 $instance 2>/dev/null; do
        now=$(du -sk "$store"/work/*/files 2>/dev/null | tail -1 | cut -f1) || true
        [ "${now:-0}" -le $most ] || most=$now
        sleep 0.1
    done
    wait $instance || fail "$(cat "$store.err")"
    # What is brought for a file that was removed while open may be more: 8 MiB here.
    [ $most -gt 8192 ] && [ $most -le 25600 ] || fail "the working files took $most KiB"
    run larger
    rm -rf "$store/work"
    run larger
    for round in 1 2 3 4; do
        start churn
        wait_for "$store.out" 00
        sleep 0.$((round * 2))
        kill_all
        synced=$(last "$store.out")
        [ $((round % 2)) = 1 ] || rm -rf "$store/work"
        have=$(run churned)
        [ "$have" -ge "$synced" ] || fail "round $round: $synced were synced, $have are there"
    done
    ;;
full)
    mkdir -p "$store"
    mount -t tmpfs -o size=28m none "$store"
    servers
    limit=1G
    run large
    start churn
    wait_for "$store.out" 00
    sleep 1
    [ "$(df -k "$store" | awk 'END { print $4 }')" -lt 12288 ] || fail "the disk never filled up"
    kill_all
    synced=$(last "$store.out")
    have=$(run churned)
    [ "$have" -ge "$synced" ] || fail "$synced were synced, $have are there"
    elsewhere run larger
    umount "$store"
    ;;
resize)
    volume() { "$vmia" volume "$name" "$@"; }
    comes_to() { # KiB: what the files take, by what it says and by what the disk says
        i=0
        until volume | awk 'NR == 2 { exit !($2 <= $1) }'; do
            i=$((i + 1))
            [ $i -lt 600 ] || fail "$(volume)"
            sleep 0.05
        done
        now=$(du -sk "$store"/work/*/files | tail -1 | cut -f1)
        [ "$now" -le $(($1 + 2048)) ] || fail "the working files take $now KiB"
    }
    servers
    name=cloudfs-resize-$$ limit=64M
    start churn
    wait_for "$store.out" 00
    volume | awk 'NR == 2 { exit !($1 == 67108864 && $2 > 40000000 && $4 == "ok" && $5 == "/mnt") }' || fail "$(volume)"
    volume /mnt 16M >/dev/null
    comes_to 16384
    : >"$servers/down"
    # The guest may be waiting for a piece with nothing to commit: a new file waits for none.
    "$vmia" exec "$name" /bin/sh -c 'echo more >/mnt/more' || fail "no new file while the servers are away"
    wait_for "$store.err" 'cannot commit, and tries again'
    # Its answer waits for nothing, and what is only here stays.
    volume /mnt 1M | awk 'NR == 2 { exit !($1 == 1048576 && $2 > $1 && $3 > 0) }' || fail "$(volume)"
    volume /mnt 8M >/dev/null
    rm "$servers/down"
    comes_to 8192
    volume /mnt 64M >/dev/null
    before=$(last "$store.out")
    i=0
    until [ "$(last "$store.out")" -gt "$before" ]; do
        i=$((i + 1))
        [ $i -lt 600 ] || fail "nothing is synced under the new limit"
        sleep 0.05
    done
    ! volume /other 8M 2>/dev/null || fail "a volume that is not there has a limit"
    kill_all
    synced=$(last "$store.out")
    have=$(elsewhere run churned)
    [ "$have" -ge "$synced" ] || fail "$synced were synced, $have are there"
    ;;
takeover)
    limit=16M
    start own
    wait_for "$store.out" synced
    run files
    status=0
    wait $instance || status=$?
    grep -q 'another instance has opened the session' "$store.err" || fail "the first instance: $(cat "$store.err")"
    [ $status = 125 ] || fail "the first instance ended with $status"
    ;;
outage)
    start write
    wait_for "$store.out" 00
    mv "$store/objects" "$store/away"
    : >"$store/objects"
    wait_for "$store.err" 'tries again'
    before=$(last "$store.out")
    sleep 1
    [ "$(last "$store.out")" = "$before" ] || fail "fsync answered without the store"
    rm "$store/objects"
    mv "$store/away" "$store/objects"
    i=0
    until [ "$(last "$store.out")" -gt "$before" ]; do
        i=$((i + 1))
        [ $i -lt 600 ] || fail "nothing was synced after the store came back"
        sleep 0.05
    done
    kill_all
    synced=$(last "$store.out")
    rm -rf "$store/work"
    have=$(run check)
    [ "$have" -ge "$synced" ] || fail "$synced were synced, $have are there"
    ;;
servers)
    servers
    : >"$servers/lossy"
    for round in 1 2 3 4 5 6; do
        start write
        wait_for "$store.out" 00
        sleep 0.$round
        kill_all
        synced=$(last "$store.out")
        have=$(elsewhere run check)
        [ "$have" -ge "$synced" ] || fail "round $round: $synced were synced, $have are there"
        # The next round is the other machine's.
        mv "$store" "$store.c" && mv "$store.b" "$store" && mv "$store.c" "$store.b"
    done
    grep -q 'lost$' "$servers/requests" || fail "no answer was lost"
    [ ! -s "$servers/err" ] || fail "$(cat "$servers/err")"
    ;;
apart)
    servers
    limit=16M
    : >"$servers/lossy"
    run large
    elsewhere run larger
    rm "$servers/lossy"
    start starved
    wait_for "$store.out" open
    : >"$servers/down"
    wait_for "$store.out" full
    sleep 1
    ! grep -q read "$store.out" || fail "a piece came with no room for it"
    rm "$servers/down"
    wait $instance || fail "$(cat "$store.err")"
    start churn
    wait_for "$store.out" 00
    : >"$servers/down"
    wait_for "$store.err" 'tries again'
    sleep 1
    before=$(last "$store.out")
    rm "$servers/down"
    i=0
    until [ "$(last "$store.out")" -gt "$before" ]; do
        i=$((i + 1))
        [ $i -lt 600 ] || fail "nothing was synced after the servers came back"
        sleep 0.05
    done
    kill_all
    synced=$(last "$store.out")
    have=$(elsewhere run churned)
    [ "$have" -ge "$synced" ] || fail "$synced were synced, $have are there"
    [ ! -s "$servers/err" ] || fail "$(cat "$servers/err")"
    ;;
s3)
    [ -n "${VMIA_TEST_S3_URL:-}${VMIA_TEST_VERSITYGW:-}" ] || { echo "skipped: no VMIA_TEST_S3_URL or VMIA_TEST_VERSITYGW"; exit 77; }
    s3="python3 $(dirname "$0")/cloudfs_s3.py"
    prefix=vmia-test-$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')
    servers
    : >"$servers/elsewhere"
    # A bucket that was there before is left as it was; the one made here goes with the case's files.
    trap 'kill $server; $s3 clean "$prefix"; rm -f "$store/credentials" "$store.b/credentials"' EXIT
    if [ -z "${VMIA_TEST_S3_URL:-}" ]; then
        mkdir -p "$servers/s3/test-bucket"
        VMIA_TEST_S3_ACCESS_KEY=AKGATEWAY VMIA_TEST_S3_SECRET_KEY=$prefix VMIA_TEST_S3_REGION=local-1
        port=$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
        VMIA_TEST_S3_URL=http://127.0.0.1:$port/test-bucket
        export VMIA_TEST_S3_ACCESS_KEY VMIA_TEST_S3_SECRET_KEY VMIA_TEST_S3_REGION VMIA_TEST_S3_URL
        ROOT_ACCESS_KEY=$VMIA_TEST_S3_ACCESS_KEY ROOT_SECRET_KEY=$VMIA_TEST_S3_SECRET_KEY \
            "$VMIA_TEST_VERSITYGW" --port "127.0.0.1:$port" --region local-1 posix "$servers/s3" >"$servers/gateway" 2>&1 &
        gateway=$!
        trap 'kill $server $gateway' EXIT
        wait_for "$servers/gateway" "$port"
    fi
    $s3 check "$prefix"
    umask 077
    $s3 remote "$prefix" <"$store/remote" >"$servers/remote"
    $s3 credentials <"$store/credentials" >"$servers/credentials"
    cp "$servers/remote" "$servers/credentials" "$store"
    mv "$servers/remote" "$servers/credentials" "$store.b"
    limit=16M
    run large
    elsewhere run larger
    for round in 1 2 3; do
        start churn
        wait_for "$store.out" 00
        sleep $round
        kill_all
        synced=$(last "$store.out")
        have=$(elsewhere run churned)
        [ "$have" -ge "$synced" ] || fail "round $round: $synced were synced, $have are there"
    done
    ;;
ahead)
    servers
    run big
    # The pieces that are here: the first and the last from the start, six that are read, and what follows them.
    for order in up down here-and-there; do
        rm -rf "$store/work"
        start $order
        wait_for "$store.out" read
        sleep 1
        kill_all
        have=$(du -sk "$store"/work/*/files | tail -1 | cut -f1)
        case $order in
        here-and-there) [ "$have" -lt 8500 ] || fail "read here and there: $have KiB are here" ;;
        *) [ "$have" -ge 10240 ] && [ "$have" -lt 25600 ] || fail "read $order: $have KiB are here" ;;
        esac
    done
    rm -rf "$store/work"
    before=$(wc -l <"$servers/requests")
    run backwards
    requests=$(($(wc -l <"$servers/requests") - before))
    [ $requests -lt 30 ] || fail "$requests requests for 40 pieces"
    # Within less than the file is, what is read ahead has no place, and every byte is right all the same.
    limit=8M
    run backwards
    ;;
moved)
    servers
    limit=16M
    start own
    wait_for "$store.out" synced
    elsewhere run files
    status=0
    wait $instance || status=$?
    grep -q 'another instance has opened the session' "$store.err" || fail "the first instance: $(cat "$store.err")"
    [ $status = 125 ] || fail "the first instance ended with $status"
    limit=256M
    start write
    wait_for "$store.out" 00
    : >"$servers/down"
    wait_for "$store.err" 'answered 503.*'
    before=$(last "$store.out")
    sleep 1
    [ "$(last "$store.out")" = "$before" ] || fail "fsync answered without the servers"
    rm "$servers/down"
    i=0
    until [ "$(last "$store.out")" -gt "$before" ]; do
        i=$((i + 1))
        [ $i -lt 600 ] || fail "nothing was synced after the servers came back"
        sleep 0.05
    done
    kill_all
    synced=$(last "$store.out")
    have=$(elsewhere run check)
    [ "$have" -ge "$synced" ] || fail "$synced were synced, $have are there"
    ;;
ends)
    servers
    name=cloudfs-ends-$$ limit=16M
    ended() { # why, as a pattern, after `waits`
        wait $waiter || fail "vmia wait: $?"
        grep -Eqx "$1" "$store.end" || fail "$1: $(cat "$store.end")"
        status=0
        wait $instance || status=$?
        [ "$status" = "$(cut -d' ' -f1 "$store.end")" ] || fail "status $status, and $(cat "$store.end")"
    }
    waits() { # once the instance answers at its name
        i=0
        until "$vmia" volume "$name" >/dev/null 2>&1; do
            i=$((i + 1))
            [ $i -lt 600 ] || fail "no instance: $(cat "$store.err")"
            sleep 0.05
        done
        "$vmia" wait "$name" >"$store.end" &
        waiter=$!
        sleep 0.2
    }
    state() { "$vmia" volume "$name" | awk 'NR == 2 { print $4 }'; }

    start own
    waits
    elsewhere run files
    ended '125 taken-over another instance has opened the session of /mnt'
    start own
    waits
    "$vmia" stop "$name"
    ended '137 stopped'
    program=$guest guest=/bin/sh
    start -c 'sleep 2; exit 3'
    guest=$program
    waits
    ended '3 exited'

    : >"$servers/down"
    start write
    waits
    wait_for "$store.err" 'cannot open the session, and tries again.*503'
    [ "$(state)" = waiting ] || fail "$("$vmia" volume "$name")"
    ! "$vmia" exec "$name" /bin/true 2>"$store.refused" || fail "a process in an instance that has not started"
    grep -q 'not started yet' "$store.refused" || fail "$(cat "$store.refused")"
    "$vmia" volume "$name" /mnt 32M | grep -q '^33554432 ' || fail "no other limit"
    "$vmia" stop "$name"
    ended '137 stopped'
    start write
    waits
    wait_for "$store.err" 'tries again'
    [ ! -s "$store.out" ] || fail "the guest ran without its files"
    rm "$servers/down"
    wait_for "$store.out" 00
    [ "$(state)" = ok ] || fail "$("$vmia" volume "$name")"
    "$vmia" stop "$name"
    ended '137 stopped'

    # Opened here, but what it holds cannot be read yet; then another opens it. It is not taken back.
    rm -rf "$store/work"
    : >"$servers/no-objects"
    start own
    waits
    wait_for "$store.err" 'cannot open the session, and tries again'
    python3 -c 'import sys, urllib.request as r
r.urlopen(r.Request(sys.argv[1], b"{}", {"Authorization": "Bearer metadata-token"}))' "$url/meta/sessions/s-1/open"
    rm "$servers/no-objects"
    ended '125 taken-over another instance has opened the session of /mnt'

    # What would fail again ends it, also one that waited.
    : >"$servers/down"
    start own
    waits
    wait_for "$store.err" 'tries again'
    sed -i 's/^secret-key .*/secret-key another/' "$store/credentials"
    rm -rf "$store/work" "$servers/down"
    ended '125 not-started cannot open the session in .*answered 403.*'
    [ ! -s "$servers/err" ] || fail "$(cat "$servers/err")"
    ;;
template)
    servers
    debug=cloudfs-template
    run template >"$servers/numbers" 2>"$servers/identity"
    template=$(tail -1 "$servers/identity")
    [ "$(wc -l <"$servers/numbers")" -gt 25 ] || fail "$(cat "$servers/numbers")"
    debug=
    # The session itself, elsewhere: what is still there has its number, and "more" one of its own.
    elsewhere run numbers >"$servers/now"
    grep -v -e changed -e '/f3 ' "$servers/numbers" >"$servers/left"
    grep -v '/more ' "$servers/now" | cmp - "$servers/left" || fail "the numbers changed"
    [ "$(cut -d' ' -f3 "$servers/now" | sort | uniq -d | wc -l)" = 2 ] || fail "$(cat "$servers/now")" # "kept" and "deep"
    for number in 2 3; do
        for machine in "$store" "$store.b"; do
            sed -i "s/^session .*/session s-$number/" "$machine/remote"
        done
        rm -rf "$store/work" "$store.b/work"
        debug=cloudfs-base=$template
        run begun
        status=0
        run begun 2>"$servers/refused" || status=$?
        [ $status != 0 ] && grep -q 'files of its own already' "$servers/refused" || fail "a session began twice"
        debug=
        elsewhere run begun-again
        elsewhere run numbers | cmp - "$servers/numbers" || fail "the numbers of s-$number are others"
        # Only what is different was uploaded.
        size=$(du -sb "$servers/objects/"*"s-$number"* 2>/dev/null | awk '{ sum += $1 } END { print sum + 0 }')
        [ "$size" -gt 0 ] && [ "$size" -lt 16384 ] || fail "s-$number took $size bytes"
    done
    status=0
    debug=cloudfs-base=template:9:$(printf '%064d' 0)
    sed -i 's/^session .*/session s-4/' "$store/remote"
    rm -rf "$store/work"
    run numbers 2>"$servers/refused" || status=$?
    [ $status != 0 ] || fail "a session began as a template that is not there"
    [ ! -s "$servers/err" ] || fail "$(cat "$servers/err")"
    ;;
snapshot)
    # Sessions begin where a snapshot's guest was: memory and files are of one moment, on either machine.
    servers
    limit=
    image=$store.snap
    name=cloudfs-snapshot-$$
    start held
    wait_for "$store.out" ready
    "$vmia" snapshot "$name" "$image" || fail "no snapshot"
    kill -0 $instance || fail "$(cat "$store.err")"
    # Who keeps the store finds the template's object by this.
    template=$("$vmia" preflight --root / "$image" | sed -n 's/.*begins as template:[0-9]*://p')
    [ -f "$servers/objects/brains%templates%$template" ] || fail "preflight names no template: $template"
    sleep 0.3 # the guest goes on, and what it writes is not the snapshot's
    kill_all
    restore() { "$vmia" restore --root / "$@" "$image"; }
    for number in 2 3; do
        sed -i "s/^session .*/session s-$number/" "$store/remote" "$store.b/remote"
        rm -rf "$store/work" "$store.b/work"
        restored=$(restore -v "$store:/mnt:cloudfs=256M") || fail "session s-$number did not begin"
        [ "${restored%% *}" = restored ] || fail "$restored"
        left=$(elsewhere run held-after)
        [ "${left#left }" = "${restored#restored }" ] || fail "$restored, then $left"
    done
    refused() { # text option...: a restore that must not start, and says why
        text=$1
        shift
        status=0
        restore "$@" >"$servers/refused" 2>&1 || status=$?
        [ $status = 125 ] && grep -q "$text" "$servers/refused" || fail "status $status: $(cat "$servers/refused")"
    }
    refused 'files of its own already' -v "$store:/mnt:cloudfs=256M"
    sed -i 's/^session .*/session s-4/' "$store/remote"
    rm -rf "$store/work"
    refused 'no instance with a cloudfs= volume at /tmp' -v "$store:/tmp:cloudfs=256M"
    refused 'needs a file system of kind cloudfs at /mnt'
    # Of an instance of two processes, both of which are stopped before the files are kept.
    sed -i 's/^session .*/session s-5/' "$store/remote"
    "$vmia" run --name "$name" --root / --debug cloudfs-interval=100 -v "$store:/mnt:cloudfs=256M" \
        /bin/sh -c '"$0" held /mnt && echo both' "$guest" >"$store.out" 2>"$store.err" &
    instance=$!
    wait_for "$store.out" ready
    "$vmia" snapshot --exit "$name" "$image" || fail "no snapshot of two processes"
    wait $instance || true
    sed -i 's/^session .*/session s-6/' "$store/remote"
    rm -rf "$store/work"
    restored=$(restore -v "$store:/mnt:cloudfs=256M") || fail "two processes did not begin"
    [ "$(echo "$restored" | tail -1)" = both ] || fail "$restored"
    # A session that is kept in a directory has nowhere to put a template.
    rm -rf "$store"
    start held
    wait_for "$store.out" ready
    ! "$vmia" snapshot "$name" "$image.no" 2>"$servers/refused" || fail "a snapshot without a template"
    grep -q 'cannot keep the files at /mnt' "$servers/refused" || fail "$(cat "$servers/refused")"
    kill_all
    [ ! -s "$servers/err" ] || fail "$(cat "$servers/err")"
    ;;
*) fail "no such case" ;;
esac
rm -rf "$store" "$store".*
