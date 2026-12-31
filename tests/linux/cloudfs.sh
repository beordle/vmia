#!/bin/sh
# What cloudfs promises of a volume when its instance ends in any way (refactor/63-cloudfs.md): the
# guest is cloudfs.c.
#
# Usage: cloudfs.sh VMIA GUEST DIR CASE
#   restore   what an instance leaves is there for the next, from the store alone
#   kill      kill -9 of the whole instance loses no write while the machine stands, and what the store
#             alone gives back is one moment, with every synced write
#   takeover  an instance that opens the session stops the writes of the one that has it
#   outage    a store that fails holds fsync up, and loses nothing once it is back
set -eu
vmia=$1 guest=$2 store=$3/cloudfs-$4 case=$4
rm -rf "$store" "$store".*
run() { # guest's arguments...
    "$vmia" run --root / --debug cloudfs-interval=100 -v "$store:/mnt:cloudfs=${limit:-256M}" "$guest" "$@" /mnt
}
start() { # guest's arguments...: in the background as $instance, with its output in $store.out and .err
    : >"$store.out"
    # In a session of its own, so that all its processes are killed at once, and no others.
    setsid "$vmia" run --root / --debug cloudfs-interval=100 -v "$store:/mnt:cloudfs=${limit:-256M}" \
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
last() { grep -E '^[0-9]+$' "$1" | tail -1; }

case $case in
restore)
    limit=16M
    run files
    run left
    rm -rf "$store/work"
    run left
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
takeover)
    limit=16M
    start own
    wait_for "$store.out" synced
    run files
    status=0
    wait $instance || status=$?
    # The guest saw every write fail, and the instance says that not all it wrote is kept.
    grep -q stopped "$store.out" || fail "the first instance: $(cat "$store.err")"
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
*) fail "no such case" ;;
esac
rm -rf "$store" "$store".*
