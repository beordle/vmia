#!/bin/sh
# Snapshots that cross hosts (runtime/refactor/11-snapshot.md, "跨主机迁移"): a guest frozen by
# the Linux x86-64 worker goes on in the Windows x64 shadow worker under wine, and one frozen there
# goes on in the Linux worker, with its count, its monotonic clock, its pid and tids, its pipes,
# eventfd, timerfd, epoll instance and a thread blocked in read().
#
#   sh tests/migrate/run.sh OUT_DIR
#
# Needs an x86-64 Linux host, wine, and zig (ZIG, default: zig on PATH) for the workers and the
# guest program. The Windows worker is the engine-test build (windows/build_x86_64_shadow.sh
# --engine-test), which runs the guest without an AppContainer: wine has none.
#
# Environment:
#   WINE            wine executable (default: wine on PATH)
#   WINEPREFIX      wine prefix (default: OUT_DIR/wineprefix, created on the first run)
#   MIGRATE_ROOTFS  an Alpine Linux root directory (/bin/busybox and its musl loader): adds a busybox
#                   sh loop on an overlay root, which crosses to the Windows worker's pack of the
#                   same directory with a host directory as the overlay's upper layer. Needs python3
#                   to pack it.
#
# Prints a line for each case; exits 0 when all pass.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh tests/migrate/run.sh OUT_DIR' >&2
    exit 2
fi
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
zig=${ZIG:-zig}
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
wine=$(command -v "${WINE:-wine}") || { printf 'migrate: wine not found; set WINE\n' >&2; exit 2; }
prefix=${WINEPREFIX:-$out/wineprefix}

sh "$runtime/linux/build.sh" "$out/linux" >"$out/build-linux.log" 2>&1 || { tail -n 30 "$out/build-linux.log" >&2; exit 1; }
sh "$runtime/windows/build_x86_64_shadow.sh" "$out/windows" --zig "$zig" --engine-test >"$out/build-windows.log" 2>&1 ||
    { tail -n 30 "$out/build-windows.log" >&2; exit 1; }
# Position-independent: the Windows worker's guest addresses are all in its arena, which a
# fixed-address program's are not.
# The guest reaches the program and the files that tell it to go on by their paths, on both
# workers. The Windows worker's host directories encode names a Windows file system cannot hold
# as they are (core/namecodec.h: uppercase letters among them), so a path with such a name, such as
# check_build's OUT_DIR/M, is another file there: these files are in a directory whose path is the
# same to both.
guest_dir=/tmp/vmia-migrate-$$
rm -rf "$guest_dir"
mkdir -p "$guest_dir"
trap 'rm -rf "$guest_dir"' EXIT
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/../linux/snapshot.c" -o "$guest_dir/snapshot"

linux_worker=$out/linux/elfrun-linux
# Wine sees the Linux file system as drive Z:.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
windows_worker=$(windows_path "$out/windows/elfrun-shadow-engine-test.exe")
on_wine() { env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all "$wine" "$windows_worker" "$@"; }

passed=0
failed=

# Waits up to 30 seconds for a line matching PATTERN in FILE.
wait_line() { # file pattern
    tries=0
    until grep -q -- "$2" "$1" 2>/dev/null; do
        tries=$((tries + 1))
        [ "$tries" -le 600 ] || return 1
        sleep 0.05
    done
}

fail_case() { # name why
    printf '%s: FAILED (%s)\n' "$1" "$2"
    for file in "$out/$1-run.out" "$out/$1-run.err" "$out/$1.out" "$out/$1.err"; do
        [ -f "$file" ] && sed "s|^|    ${file##*/}: |" "$file" | tail -n 15
    done
    failed="$failed $1"
}

# Runs the Linux worker command `[VAR=VALUE...] WORKER ARG...` until it prints READY, then has it
# write its snapshot to NAME.snap and exit (snapshot-exit on its control FIFO).
freeze_linux() { # name ready [VAR=VALUE...] worker arguments...
    name=$1 ready=$2
    shift 2
    rm -f "$out/$name.snap" "$out/$name.ctl"
    env ELFRUN_ENGINE=shadow ELFRUN_CPU=x86-64-v2 ELFRUN_CONTROL="$out/$name.ctl" "$@" \
        >"$out/$name-run.out" 2>"$out/$name-run.err" </dev/null &
    guest=$!
    wait_line "$out/$name-run.out" "$ready" &&
        timeout 30 sh -c 'echo "snapshot-exit $1" >"$2"' sh "$out/$name.snap" "$out/$name.ctl" || :
    status=0
    wait "$guest" || status=$?
    [ "$status" -eq 0 ] && [ -f "$out/$name.snap" ]
}

# The same on the Windows worker, through its control pipe (`elfrun control`).
freeze_windows() { # name ready run-arguments...
    name=$1 ready=$2
    shift 2
    rm -f "$out/$name.snap"
    on_wine run --cpu=x86-64-v2 --control "vmia-migrate-$name-$$" "$@" >"$out/$name-run.out" 2>"$out/$name-run.err" \
        </dev/null &
    guest=$!
    wait_line "$out/$name-run.out" "$ready" &&
        timeout 60 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all "$wine" \
            "$windows_worker" control "vmia-migrate-$name-$$" snapshot-exit "$(windows_path "$out/$name.snap")" \
            >>"$out/$name-run.err" 2>&1 </dev/null || :
    status=0
    wait "$guest" || status=$?
    [ "$status" -eq 0 ] && [ -f "$out/$name.snap" ]
}

# The counter goes on from where it was, with the same pid and tid, and its monotonic clock never
# goes back (the program checks: "monotonic went back" otherwise).
check_counter() { # name
    last=$(grep '^count ' "$out/$1-run.out" | tail -n 1 | cut -d' ' -f2)
    first=$(grep '^count ' "$out/$1.out" | head -n 1 | cut -d' ' -f2)
    if [ -z "$last" ] || [ "$first" != $((last + 1)) ]; then
        fail_case "$1" "the restored count is ${first:-none} after ${last:-none}"
    elif ! grep -qx 'count 59' "$out/$1.out" || ! grep -qx done "$out/$1.out"; then
        fail_case "$1" "the restored counter did not finish"
    elif [ "$(grep '^ids ' "$out/$1-run.out")" != "$(grep '^ids ' "$out/$1.out")" ]; then
        fail_case "$1" "the pid or tid changed"
    else
        passed=$((passed + 1))
        printf '%s: ok\n' "$1"
    fi
}

# Every object of the state test is back, and the blocked thread kept its tid.
check_state() { # name
    for line in 'thread read 9: unblocked' 'pipe held 10: held bytes' 'epoll 1 0x5eed' 'eventfd 7' 'timerfd fired' \
            'hostname continued' 'socket reset, port free' \
            'shared kept' 'shared after fork' 'robust list kept' PASSED; do
        if ! grep -qx -- "$line" "$out/$1.out"; then
            fail_case "$1" "no line \"$line\""
            return
        fi
    done
    if [ "$(grep '^reader ' "$out/$1-run.out")" != "$(grep '^reader ' "$out/$1.out")" ]; then
        fail_case "$1" "the blocked thread's ids changed"
        return
    fi
    passed=$((passed + 1))
    printf '%s: ok\n' "$1"
}

restore_windows() { # name run-arguments...
    name=$1
    shift
    status=0
    timeout 120 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all "$wine" "$windows_worker" \
        run "$@" --restore "$(windows_path "$out/$name.snap")" >"$out/$name.out" 2>"$out/$name.err" </dev/null ||
        status=$?
    [ "$status" -eq 0 ] || { fail_case "$name" "the Windows worker's restore exited with $status"; return 1; }
}

restore_linux() { # name
    status=0
    timeout 60 "$linux_worker" --restore "$out/$1.snap" >"$out/$1.out" 2>"$out/$1.err" </dev/null || status=$?
    [ "$status" -eq 0 ] || { fail_case "$1" "the Linux worker's restore exited with $status"; return 1; }
}

# The guest's root is a host directory on both: the Linux worker's "/", which wine's Z:\ is.
root='/=Z:\'

name=linux-to-windows-counter
if freeze_linux "$name" 'count 10' "$linux_worker" "$guest_dir/snapshot" counter 60; then
    restore_windows "$name" --mount "$root" && check_counter "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

name=linux-to-windows-state
rm -f "$guest_dir/$name.go"
if freeze_linux "$name" ready "$linux_worker" "$guest_dir/snapshot" state "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_windows "$name" --mount "$root" && check_state "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

name=windows-to-linux-counter
if freeze_windows "$name" 'count 10' --mount "$root" "$(windows_path "$guest_dir/snapshot")" counter 60; then
    restore_linux "$name" && check_counter "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

name=windows-to-linux-state
rm -f "$guest_dir/$name.go"
if freeze_windows "$name" ready --mount "$root" "$(windows_path "$guest_dir/snapshot")" state "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_linux "$name" && check_state "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

# An Alpine busybox sh loop on an overlay root: the Linux worker's ELFRUN_ROOT under a host upper
# directory, then the Windows worker's pack of the same root under the same upper directory
# (--rootfs-upper). What the shell wrote before is there after, and it still forks and execs.
if [ -n "${MIGRATE_ROOTFS:-}" ] && command -v python3 >/dev/null 2>&1; then
    name=linux-to-windows-alpine
    rm -rf "$out/upper" "$out/rootfs.bin"
    mkdir -p "$out/upper"
    python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from build import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/windows" "$MIGRATE_ROOTFS" "$out/rootfs.bin"
    script='echo before >/written-on-linux; i=0
while [ $i -lt 300000 ]; do [ $((i % 2000)) = 0 ] && echo "n $((i / 2000)) $$"; i=$((i + 1)); done
/bin/busybox cat /written-on-linux; echo after >/written-later; echo "end $$"'
    if freeze_linux "$name" 'n 10' ELFRUN_ROOT="$MIGRATE_ROOTFS" ELFRUN_ROOT_UPPER="$out/upper" "$linux_worker" \
            /bin/busybox sh -c "$script"; then
        if restore_windows "$name" --rootfs "$(windows_path "$out/rootfs.bin")" \
                --rootfs-upper "$(windows_path "$out/upper")"; then
            last=$(grep '^n ' "$out/$name-run.out" | tail -n 1 | cut -d' ' -f2)
            first=$(grep '^n ' "$out/$name.out" | head -n 1 | cut -d' ' -f2)
            if [ -z "$last" ] || [ "$first" != $((last + 1)) ]; then
                fail_case "$name" "the restored loop is at ${first:-none} after ${last:-none}"
            elif ! grep -qx before "$out/$name.out" || ! grep -qx 'end 1' "$out/$name.out" ||
                    [ "$(cat "$out/upper/written-later" 2>/dev/null)" != after ]; then
                fail_case "$name" "the restored shell's files are not what it wrote"
            else
                passed=$((passed + 1))
                printf '%s: ok\n' "$name"
            fi
        fi
    else
        fail_case "$name" "the Linux worker wrote no snapshot"
    fi
else
    printf 'linux-to-windows-alpine: skipped (set MIGRATE_ROOTFS to an Alpine root directory; needs python3)\n'
fi

if [ -n "$failed" ]; then
    printf 'migrate: %d passed, failed:%s\n' "$passed" "$failed"
    exit 1
fi
printf 'migrate: %d passed\n' "$passed"
