#!/bin/sh
# Snapshots that cross hosts (runtime/refactor/11-snapshot.md, "跨主机迁移"): a guest frozen by
# the Linux x86-64 worker goes on in the Windows x64 worker under wine, and one frozen there
# goes on in the Linux worker, with its count, its monotonic clock, its pid and tids, its pipes,
# eventfd, timerfd, epoll instance and a thread blocked in read(), and a signal handler it was in,
# whose frame keeps the layout of the CPU model it was saved with; and the fake-ip names it
# resolved; and /dev/shm's files, with a shared mapping of one and an unlinked one still open and
# mapped. A shared mapping of a host file is refused.
#
#   sh tests/migrate/run.sh OUT_DIR
#
# Needs an x86-64 Linux host, wine, and zig (ZIG, default: zig on PATH) for the workers and the
# guest program. The Windows worker is the engine-test build (tools/build_windows.sh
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
fixtures=$(CDPATH= cd -- "$here/../elf-runtime/fixtures" && pwd)
zig=${ZIG:-zig}
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
wine=$(command -v "${WINE:-wine}") || { printf 'migrate: wine not found; set WINE\n' >&2; exit 2; }
prefix=${WINEPREFIX:-$out/wineprefix}

ZIG=$zig sh "$runtime/tools/build_linux.sh" "$out/linux" >"$out/build-linux.log" 2>&1 || { tail -n 30 "$out/build-linux.log" >&2; exit 1; }
sh "$runtime/tools/build_windows.sh" "$out/windows" --zig "$zig" --engine-test >"$out/build-windows.log" 2>&1 ||
    { tail -n 30 "$out/build-windows.log" >&2; exit 1; }
# Position-independent: the Windows worker's guest addresses are all in its arena, which a
# fixed-address program's are not.
# The guest reaches the program and the files that tell it to go on by their paths, on both
# workers. The Windows worker's host directories encode names a Windows file system cannot hold
# as they are (core/fs/namecodec.h: uppercase letters among them), so a path with such a name, such as
# check_build's OUT_DIR/M, is another file there: these files are in a directory whose path is the
# same to both.
guest_dir=/tmp/vmia-migrate-$$
rm -rf "$guest_dir"
mkdir -p "$guest_dir"
trap 'rm -rf "$guest_dir"' EXIT
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/../linux/snapshot.c" -o "$guest_dir/snapshot"
for fixture in pipe_permissions pipe_procfd_owner pipe_reopen_access pipe_async_snapshot; do
    "$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/$fixture.c" -o "$guest_dir/$fixture"
done

linux_worker=$out/linux/vmia
# The instances' names and what the Linux vmia keeps are this run's own.
export VMIA_HOME=$out/home
# Wine sees the Linux file system as drive Z:.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
windows_worker=$(windows_path "$out/windows/vmia-engine-test.exe")
# The Windows vmia keeps its instances' names apart from the Linux one's. `vmia run` there is in the
# window windows_window names (--debug window; none when empty).
on_wine() { # run [option...] program [argument...]
    shift
    env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        VMIA_HOME="$(windows_path "$out/home-windows")" "$wine" "$windows_worker" \
        run ${windows_window:+--debug "window=$windows_window"} "$@"
}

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

# The CPU baseline the guests are shown (cpu=BASELINE before a freeze sets another; empty: the
# worker's default, the best named baseline the host has whole).
cpu=x86-64-v2

# Runs a guest of the Linux vmia, named NAME, with the run options and program that follow, until
# it prints READY, then has it write its snapshot to NAME.snap and exit (vmia snapshot --exit).
freeze_linux() { # name ready [option...] program [argument...]
    name=$1 ready=$2
    shift 2
    # A run.out left by an earlier run must not answer wait_line before this guest starts.
    rm -f "$out/$name.snap" "$out/$name-run.out" "$out/$name-run.err"
    "$linux_worker" run ${linux_window:+--debug window=$linux_window} --name "$name" ${cpu:+--cpu "$cpu"} "$@" \
        >"$out/$name-run.out" 2>"$out/$name-run.err" </dev/null &
    guest=$!
    wait_line "$out/$name-run.out" "$ready" &&
        timeout 30 "$linux_worker" snapshot --exit "$name" "$out/$name.snap" >>"$out/$name-run.err" 2>&1 </dev/null || :
    status=0
    wait "$guest" || status=$?
    [ "$status" -eq 0 ] && [ -f "$out/$name.snap" ]
}

# The same on the Windows vmia under wine.
freeze_windows() { # name ready [option...] program [argument...]
    name=$1 ready=$2
    shift 2
    rm -f "$out/$name.snap" "$out/$name-run.out" "$out/$name-run.err"
    on_wine run --name "$name" ${cpu:+--cpu "$cpu"} "$@" >"$out/$name-run.out" 2>"$out/$name-run.err" </dev/null &
    guest=$!
    wait_line "$out/$name-run.out" "$ready" &&
        timeout 60 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
            VMIA_HOME="$(windows_path "$out/home-windows")" "$wine" "$windows_worker" \
            snapshot --exit "$name" "$(windows_path "$out/$name.snap")" >>"$out/$name-run.err" 2>&1 </dev/null || :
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
            'signalfd 12' 'directory kept' 'shared kept' 'shared after fork' 'robust list kept' PASSED; do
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

# The handler the snapshot caught returns through its frame, which has the saved CPU model's
# layout, and a later signal's frame has it too (the program checks).
check_signal() { # name
    if grep -qx PASSED "$out/$1.out"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$1"
    else
        fail_case "$1" "no line \"PASSED\""
    fi
}

# A name the guest resolved to a fake-ip address before the snapshot has it after, and a new name
# gets another (the program exits 0 only then); the restoring worker is given the same DNS rules.
check_names() { # name
    before=$(sed -n 's/^before //p' "$out/$1-run.out")
    if [ -z "$before" ] || ! grep -qx "again $before" "$out/$1.out"; then
        fail_case "$1" "the name's address ${before:-(none)} did not stay"
    elif ! grep -qx done "$out/$1.out"; then
        fail_case "$1" "the restored counter did not finish"
    else
        passed=$((passed + 1))
        printf '%s: ok\n' "$1"
    fi
}

# The restores, in the window modes windows_window and linux_window name (--debug window on both
# hosts; none when empty), with the status in $status.
try_restore_windows() { # name [option...]
    name=$1
    shift
    status=0
    timeout 120 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        "$wine" "$windows_worker" \
        restore ${windows_window:+--debug "window=$windows_window"} "$@" --remap / "$(windows_path "$out/$name.snap")" >"$out/$name.out" 2>"$out/$name.err" </dev/null ||
        status=$?
}
try_restore_linux() { # name [option...]
    name=$1
    shift
    status=0
    timeout 60 "$linux_worker" restore ${linux_window:+--debug window=$linux_window} --root / --remap / "$@" \
        "$out/$name.snap" >"$out/$name.out" 2>"$out/$name.err" </dev/null || status=$?
}

restore_windows() { # name [option...]
    try_restore_windows "$@"
    [ "$status" -eq 0 ] || { fail_case "$name" "the Windows worker's restore exited with $status"; return 1; }
}

restore_linux() { # name [option...]
    try_restore_linux "$@"
    [ "$status" -eq 0 ] || { fail_case "$name" "the Linux worker's restore exited with $status"; return 1; }
}

# The guest's root is a host directory on both: the Linux worker's "/", which wine's Z:\ is.
root='Z:\'

name=linux-to-windows-counter
if freeze_linux "$name" 'count 10' --root / "$guest_dir/snapshot" counter 60; then
    restore_windows "$name" --root "$root" && check_counter "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

# The same with no baseline named: each worker's default is a named baseline, so the guest can be
# saved and goes on on the other host (both run on this one machine, so they choose the same).
cpu=
name=linux-to-windows-default-cpu
if freeze_linux "$name" 'count 10' --root / "$guest_dir/snapshot" counter 60; then
    restore_windows "$name" --root "$root" && check_counter "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi
name=windows-to-linux-default-cpu
if freeze_windows "$name" 'count 10' --root "$root" "$guest_dir/snapshot" counter 60; then
    restore_linux "$name" && check_counter "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi
cpu=x86-64-v2

name=linux-to-windows-state
rm -f "$guest_dir/$name.go"
if freeze_linux "$name" ready --root / "$guest_dir/snapshot" state "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_windows "$name" --root "$root" && check_state "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

name=windows-to-linux-counter
if freeze_windows "$name" 'count 10' --root "$root" "$guest_dir/snapshot" counter 60; then
    restore_linux "$name" && check_counter "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

name=windows-to-linux-state
rm -f "$guest_dir/$name.go"
if freeze_windows "$name" ready --root "$root" "$guest_dir/snapshot" state "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_linux "$name" && check_state "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

# Publication takes place in the client after the worker streams the image.
# A failure there must thaw the source even under snapshot-exit.
name=windows-snapshot-publication
blocked="$out/$name-occupied"
marker="$guest_dir/$name.go"
mkdir -p "$blocked"
rm -f "$marker"
on_wine run --name "$name" --cpu "$cpu" --root "$root" \
    "$guest_dir/snapshot" shm "$marker" \
    >"$out/$name-run.out" 2>"$out/$name-run.err" </dev/null &
guest=$!
publication=0
if wait_line "$out/$name-run.out" ready; then
    timeout 60 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        VMIA_HOME="$(windows_path "$out/home-windows")" "$wine" "$windows_worker" \
        snapshot --exit "$name" "$(windows_path "$blocked")" >"$out/$name.out" 2>"$out/$name.err" </dev/null ||
        publication=$?
fi
touch "$marker"
if ! wait_line "$out/$name-run.out" PASSED; then kill "$guest" 2>/dev/null || :; fi
status=0
wait "$guest" || status=$?
if [ "$publication" -eq 125 ] && grep -q 'cannot publish the snapshot' "$out/$name.err" &&
    [ "$status" -eq 0 ] && [ -d "$blocked" ] && grep -qx PASSED "$out/$name-run.out"; then
    passed=$((passed + 1))
    printf '%s: ok\n' "$name"
else
    fail_case "$name" "publication failure did not leave the source running"
fi

# A nondefault Linux pipe capacity travels with its queued bytes to Windows.
name=linux-to-windows-pipe-capacity
if freeze_linux "$name" 'ready: capacity 4096' --root / "$guest_dir/snapshot" \
        pipe-capacity "$guest_dir/$name.go" 4096; then
    touch "$guest_dir/$name.go"
    if restore_windows "$name" --root "$root"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
    fi
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

name=windows-to-linux-pipe-capacity
if freeze_windows "$name" 'ready: capacity' --root "$root" "$guest_dir/snapshot" \
        pipe-capacity "$guest_dir/$name.go" 0; then
    touch "$guest_dir/$name.go"
    if restore_linux "$name"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
    fi
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

# A core queue keeps its occupied slots and write readiness on the receiving worker.
name=windows-to-linux-pipe-slots
if freeze_windows "$name" 'ready: two live slots' --root "$root" "$guest_dir/snapshot" \
        pipe-slots "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    if restore_linux "$name"; then
        if grep -qx 'PASSED: occupied slots, write readiness and queued bytes' "$out/$name.out"; then
            passed=$((passed + 1))
            printf '%s: ok\n' "$name"
        else
            fail_case "$name" "the restored pipe did not verify its slots"
        fi
    fi
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

name=windows-to-linux-pipe-permissions
if freeze_windows "$name" 'ready: pipe mode 0000' --user 65534:65534 --root "$root" \
        "$guest_dir/pipe_permissions" "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    if restore_linux "$name"; then
        if grep -qx 'PASSED: pipe inode mode, reopen access and existing descriptions' "$out/$name.out"; then
            passed=$((passed + 1))
            printf '%s: ok\n' "$name"
        else
            fail_case "$name" "the restored pipe did not verify its permissions"
        fi
    fi
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

# The pipe inode keeps its creator's filesystem credentials across a credential change and migration.
check_pipe_owner() {
    if grep -qx 'restored owner 1234:5678' "$out/$1.out" &&
            grep -qx 'one queue shared by two independently opened descriptions' "$out/$1.out"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$1"
    else
        fail_case "$1" "the restored pipe did not verify its owner and open descriptions"
    fi
}

name=windows-to-linux-pipe-owner
if freeze_windows "$name" '^ready: owner 1234:5678 caller 65534:65534$' --user 0:0 --root "$root" \
        "$guest_dir/pipe_procfd_owner" snapshot "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_linux "$name" && check_pipe_owner "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

name=linux-to-windows-pipe-owner
if freeze_linux "$name" '^ready: owner 1234:5678 caller 65534:65534$' --user 0:0 --root / \
        "$guest_dir/pipe_procfd_owner" snapshot "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_windows "$name" --root "$root" && check_pipe_owner "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

check_pipe_async() {
    if grep -qx 'pipe async subscriptions survived with independent reopens and no synthetic signal' "$out/$1.out"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$1"
    else
        fail_case "$1" "the restored pipe did not verify its async subscriptions"
    fi
}

name=windows-to-linux-pipe-async
if freeze_windows "$name" '^ready: pipe async subscriptions$' --root "$root" \
        "$guest_dir/pipe_async_snapshot" "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_linux "$name" && check_pipe_async "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

name=linux-to-windows-pipe-async
if freeze_linux "$name" '^ready: pipe async subscriptions$' --root / \
        "$guest_dir/pipe_async_snapshot" "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_windows "$name" --root "$root" && check_pipe_async "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

check_reopened_pipe() {
    if grep -qx 'PASSED: reopened access modes, independent flags, shared queue and peer lifetime' "$out/$1.out"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$1"
    else
        fail_case "$1" "the restored pipe did not verify its open descriptions"
    fi
}

name=windows-to-linux-pipe-reopen-access
if freeze_windows "$name" 'ready: pipe reopened' --root "$root" \
        "$guest_dir/pipe_reopen_access" "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_linux "$name" && check_reopened_pipe "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

name=linux-to-windows-pipe-reopen-access
if freeze_linux "$name" 'ready: pipe reopened' --root / "$guest_dir/pipe_reopen_access" "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_windows "$name" --root "$root" && check_reopened_pipe "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

# /dev/shm's files (SNAPSHOT_TMPFS): the restoring worker's /dev/shm gets them, and the shared
# mappings and open files of them are theirs again.
check_shm() { # name
    if grep -qx PASSED "$out/$1.out"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$1"
    else
        fail_case "$1" "no line \"PASSED\""
    fi
}

name=linux-to-windows-shm
rm -f "$guest_dir/$name.go"
if freeze_linux "$name" ready --root / "$guest_dir/snapshot" shm "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_windows "$name" --root "$root" && check_shm "$name"
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

name=windows-to-linux-shm
rm -f "$guest_dir/$name.go"
if freeze_windows "$name" ready --root "$root" "$guest_dir/snapshot" shm "$guest_dir/$name.go"; then
    touch "$guest_dir/$name.go"
    restore_linux "$name" && check_shm "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

# The instance's fake-ip names (DNS_MAP): the egress is a SOCKS5 server that is never reached, since
# the guest only resolves names. A restore without the rules is refused.
egress=socks5://127.0.0.1:9
rules='.test fake-ip:198.18.0.0/16'
name=linux-to-windows-names
if freeze_linux "$name" 'count 10' --egress "$egress" --dns "$rules" --root / "$guest_dir/snapshot" names 60
then
    status=0
    timeout 120 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all "$wine" "$windows_worker" \
        restore --root "$root" --remap / "$(windows_path "$out/$name.snap")" >"$out/$name-no-rules.out" \
        2>"$out/$name-no-rules.err" </dev/null || status=$?
    if [ "$status" -eq 0 ]; then
        fail_case "$name" "the Windows worker restored fake-ip names without the DNS rules"
    elif ! grep -q 'restore it with the DNS setting it ran with' "$out/$name-no-rules.err"; then
        fail_case "$name" "the Windows worker's refusal does not say why"
    else
        restore_windows "$name" --root "$root" --egress "$egress" --dns "$rules" && check_names "$name"
    fi
else
    fail_case "$name" "the Linux worker wrote no snapshot"
fi

name=windows-to-linux-names
if freeze_windows "$name" 'count 10' --egress "$egress" --dns "$rules" --root "$root" \
        "$guest_dir/snapshot" names 60; then
    restore_linux "$name" --egress "$egress" --dns "$rules" && check_names "$name"
else
    fail_case "$name" "the Windows worker wrote no snapshot"
fi

# A shared file mapping is refused at the snapshot, on the Windows worker too (where it is a view
# of the file's section), and the guest goes on.
name=windows-shared-file
if freeze_windows "$name" 'count 5' --root "$root" "$guest_dir/snapshot" mapped "$guest_dir/$name.map"
then
    fail_case "$name" "the Windows worker took a snapshot of a shared file mapping"
elif ! grep -q 'a shared file mapping at 0x[0-9a-f][0-9a-f]* (size [0-9][0-9]*, flags 0x[0-9a-f][0-9a-f]*, object [0-9][0-9]*): only shared mappings of tmpfs files are saved' "$out/$name-run.err"; then
    fail_case "$name" "the Windows worker's refusal does not say why"
elif ! grep -qx done "$out/$name-run.out"; then
    fail_case "$name" "the guest did not go on after the refusal"
else
    passed=$((passed + 1))
    printf '%s: ok\n' "$name"
fi

# A guest in its signal handler, on an x86-64-v3 CPU model (whose frames differ from v2's), where
# the host has it.
if grep -qw avx2 /proc/cpuinfo && grep -qw fma /proc/cpuinfo && grep -qw movbe /proc/cpuinfo; then
    cpu=x86-64-v3
    name=linux-to-windows-signal
    rm -f "$guest_dir/$name.go"
    if freeze_linux "$name" 'in handler' --root / "$guest_dir/snapshot" signal "$guest_dir/$name.go"; then
        touch "$guest_dir/$name.go"
        restore_windows "$name" --root "$root" && check_signal "$name"
    else
        fail_case "$name" "the Linux worker wrote no snapshot"
    fi

    name=windows-to-linux-signal
    rm -f "$guest_dir/$name.go"
    if freeze_windows "$name" 'in handler' --root "$root" "$guest_dir/snapshot" signal \
            "$guest_dir/$name.go"; then
        touch "$guest_dir/$name.go"
        restore_linux "$name" && check_signal "$name"
    else
        fail_case "$name" "the Windows worker wrote no snapshot"
    fi
    cpu=x86-64-v2
else
    printf 'linux-to-windows-signal, windows-to-linux-signal: skipped (the host is not x86-64-v3)\n'
fi

# An Alpine busybox sh loop on an overlay root: the Linux vmia's --root under a host upper
# directory, then the Windows worker's pack of the same root (--root PACK) under the same upper
# directory. What the shell wrote before is there after, and it still forks and execs.
if [ -n "${MIGRATE_ROOTFS:-}" ] && command -v python3 >/dev/null 2>&1; then
    name=linux-to-windows-alpine
    rm -rf "$out/upper" "$out/rootfs.bin"
    mkdir -p "$out/upper"
    python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$MIGRATE_ROOTFS" "$out/rootfs.bin"
    script='echo before >/written-on-linux; i=0
while [ $i -lt 300000 ]; do [ $((i % 2000)) = 0 ] && echo "n $((i / 2000)) $$"; i=$((i + 1)); done
/bin/busybox cat /written-on-linux; echo after >/written-later; echo "end $$"'
    if freeze_linux "$name" 'n 10' --root "$MIGRATE_ROOTFS" --upper "$out/upper" \
            /bin/busybox sh -c "$script"; then
        if restore_windows "$name" --root "$(windows_path "$out/rootfs.bin")" \
                --upper "$(windows_path "$out/upper")"; then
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

# The guest window modes (refactor/22-single-process.md; --debug window, off by default) never reach
# what migrates: a snapshot holds the guest's registers in their guest form and its memory by guest
# address, whichever way each worker lays it out on its host and translates it. The Linux worker's
# modes are none, a linear window (its GS variant) and a chunked one; the Windows worker's are none
# and a linear window (its TLS slot variant; it has no chunked one). A snapshot goes on in every
# mode of the other worker and in the Windows worker's other mode, but where its mappings lie
# beyond a linear window's 64 GiB (one taken without a window, at the arena's addresses): that
# restore is refused, and says why.
window_name() { printf '%s' "${1:-normal}"; }
# The restore of `name` went on (to restore beyond a linear window: was refused, and said why).
window_check() { # name to-mode from-mode
    if [ "$2" = linear ] && [ -z "$3" ]; then
        if [ "$status" -ne 0 ] && grep -q "a mapping of the snapshot lies outside the guest's window" "$out/$1.err"; then
            passed=$((passed + 1))
            printf '%s: ok (refused: a mapping lies outside the window)\n' "$1"
        else
            fail_case "$1" "not refused as outside the window (status $status)"
        fi
    elif [ "$status" -ne 0 ]; then
        fail_case "$1" "the restore exited with $status"
    else
        check_counter "$1"
    fi
}
cpu=x86-64-v2
for from in '' linear chunked; do
    for to in '' linear; do
        name=window-linux-$(window_name "$from")-to-windows-$(window_name "$to")
        linux_window=$from windows_window=
        if freeze_linux "$name" 'count 10' --root / "$guest_dir/snapshot" counter 60; then
            linux_window= windows_window=$to
            try_restore_windows "$name" --root "$root"
            window_check "$name" "$to" "$from"
        else
            fail_case "$name" "the Linux worker wrote no snapshot"
        fi
    done
done
for from in '' linear; do
    for to in '' linear chunked; do
        name=window-windows-$(window_name "$from")-to-linux-$(window_name "$to")
        linux_window= windows_window=$from
        if freeze_windows "$name" 'count 10' --root "$root" "$guest_dir/snapshot" counter 60; then
            linux_window=$to windows_window=
            try_restore_linux "$name"
            window_check "$name" "$to" "$from"
        else
            fail_case "$name" "the Windows worker wrote no snapshot"
        fi
    done
    for to in '' linear; do
        [ "$to" = "$from" ] && continue
        name=window-windows-$(window_name "$from")-to-windows-$(window_name "$to")
        linux_window= windows_window=$from
        if freeze_windows "$name" 'count 10' --root "$root" "$guest_dir/snapshot" counter 60; then
            windows_window=$to
            try_restore_windows "$name" --root "$root"
            window_check "$name" "$to" "$from"
        else
            fail_case "$name" "the Windows worker wrote no snapshot"
        fi
    done
done
linux_window= windows_window=

if [ -n "$failed" ]; then
    printf 'migrate: %d passed, failed:%s\n' "$passed" "$failed"
    exit 1
fi
printf 'migrate: %d passed\n' "$passed"
