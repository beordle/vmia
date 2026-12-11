#!/bin/sh
# Snapshots that cross hosts by hand (runtime/refactor/11-snapshot.md, "跨主机迁移"): `freeze` on one
# host writes the snapshots of a few guests into DIR, `restore` on another (or the same) goes on
# from them and checks what the guests print. It is how a snapshot of the Linux x86-64 worker is
# carried to the macOS x86-64 worker (Rosetta) and back, which no machine runs both of:
#
#   sh tests/migrate/hosts.sh prepare DIR            # anywhere with zig: the guest program, DIR/root
#   sh tests/migrate/hosts.sh freeze VMIA DIR        # on the first host: DIR/*.snap, DIR/*-run.out
#   (copy DIR to the second host)
#   sh tests/migrate/hosts.sh restore VMIA DIR       # on the second host: a line per case
#
# VMIA is the vmia of that host (Linux: runtime/tools/build_linux.sh; macOS x86-64:
# runtime/tools/build_macos_rosetta.sh's). The guest's root is DIR/root on both hosts, a host directory
# that the snapshot records as one ("dir") and the restore binds anew: no --remap. The guests are
# shown x86-64-v2, a baseline both hosts have. Each host keeps its instances' names in
# DIR/home-HOST. check_build's letter L runs prepare, freeze and restore with the Linux worker on
# both sides; macOS's runs are not recorded yet.
#
# Environment: ZIG (prepare; default: zig on PATH).
# Exits 0 when every case passes.
set -eu

usage() {
    printf '%s\n' 'usage: sh tests/migrate/hosts.sh prepare DIR | freeze VMIA DIR | restore VMIA DIR' >&2
    exit 2
}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cases='counter state'
cpu=x86-64-v2

case "${1:-}" in
prepare)
    [ "$#" -eq 2 ] || usage
    mkdir -p "$2/root"
    # Position-independent: the layout puts it where it puts any program, on every host.
    "${ZIG:-zig}" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/../linux/snapshot.c" -o "$2/root/snapshot"
    exit 0
    ;;
freeze|restore)
    [ "$#" -eq 3 ] || usage
    vmia=$2
    dir=$(CDPATH= cd -- "$3" && pwd)
    [ -x "$dir/root/snapshot" ] || { printf 'migrate: no %s/root/snapshot: run prepare first\n' "$dir" >&2; exit 2; }
    ;;
*) usage ;;
esac

export VMIA_HOME="$dir/home-$(uname -s)"
mkdir -p "$VMIA_HOME"

# Waits up to 30 seconds for a line matching PATTERN in FILE.
wait_line() { # file pattern
    tries=0
    until grep -q -- "$2" "$1" 2>/dev/null; do
        tries=$((tries + 1))
        [ "$tries" -le 600 ] || return 1
        sleep 0.05
    done
}

failed=
fail_case() { # name why
    printf '%s: FAILED (%s)\n' "$1" "$2"
    for file in "$dir/$1-run.out" "$dir/$1-run.err" "$dir/$1.out" "$dir/$1.err"; do
        [ -f "$file" ] && sed "s|^|    ${file##*/}: |" "$file" | tail -n 15
    done
    failed="$failed $1"
}

# The guest runs until it prints READY, then writes its snapshot to NAME.snap and exits.
freeze() { # name ready argument...
    name=$1 ready=$2
    shift 2
    rm -f "$dir/$name.snap" "$dir/$name-run.out" "$dir/$name-run.err" "$dir/root/$name.go"
    "$vmia" run --name "m-$name" --cpu "$cpu" --root "$dir/root" /snapshot "$@" \
        >"$dir/$name-run.out" 2>"$dir/$name-run.err" </dev/null &
    guest=$!
    wait_line "$dir/$name-run.out" "$ready" &&
        "$vmia" snapshot --exit "m-$name" "$dir/$name.snap" >>"$dir/$name-run.err" 2>&1 </dev/null || :
    status=0
    wait "$guest" || status=$?
    if [ "$status" -eq 0 ] && [ -f "$dir/$name.snap" ]; then
        printf '%s: frozen\n' "$name"
    else
        fail_case "$name" "no snapshot (the guest exited with $status)"
    fi
}

restore() { # name
    rm -f "$dir/$1.out" "$dir/$1.err"
    status=0
    "$vmia" restore --root "$dir/root" "$dir/$1.snap" >"$dir/$1.out" 2>"$dir/$1.err" </dev/null || status=$?
    [ "$status" -eq 0 ] || { fail_case "$1" "the restore exited with $status"; return 1; }
}

# The counter goes on from where it was, with the same pid and tid, and its monotonic clock never
# goes back (the program checks).
check_counter() {
    last=$(grep '^count ' "$dir/counter-run.out" | tail -n 1 | cut -d' ' -f2)
    first=$(grep '^count ' "$dir/counter.out" | head -n 1 | cut -d' ' -f2)
    if [ -z "$last" ] || [ "$first" != $((last + 1)) ]; then
        fail_case counter "the restored count is ${first:-none} after ${last:-none}"
    elif ! grep -qx 'count 59' "$dir/counter.out" || ! grep -qx done "$dir/counter.out"; then
        fail_case counter "the restored counter did not finish"
    elif [ "$(grep '^ids ' "$dir/counter-run.out")" != "$(grep '^ids ' "$dir/counter.out")" ]; then
        fail_case counter "the pid or tid changed"
    else
        printf 'counter: ok\n'
    fi
}

# Every object of the state test is back, and the blocked thread kept its tid.
check_state() {
    for line in 'thread read 9: unblocked' 'pipe held 10: held bytes' 'epoll 1 0x5eed' 'eventfd 7' 'timerfd fired' \
            'hostname continued' 'socket reset, port free' \
            'signalfd 12' 'directory kept' 'shared kept' 'shared after fork' 'robust list kept' PASSED; do
        grep -qx -- "$line" "$dir/state.out" || { fail_case state "no line \"$line\""; return; }
    done
    if [ "$(grep '^reader ' "$dir/state-run.out")" != "$(grep '^reader ' "$dir/state.out")" ]; then
        fail_case state "the blocked thread's ids changed"
    else
        printf 'state: ok\n'
    fi
}

if [ "$1" = freeze ]; then
    freeze counter 'count 10' counter 60
    freeze state ready state /state.go
else
    for name in $cases; do
        [ -f "$dir/$name.snap" ] || { fail_case "$name" "no snapshot: freeze it first"; continue; }
        # The state guest waits for its file, which the restoring side gives it.
        [ "$name" = state ] && : >"$dir/root/state.go"
        restore "$name" && "check_$name"
    done
fi
[ -z "$failed" ] || { printf 'failed:%s\n' "$failed"; exit 1; }
