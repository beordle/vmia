#!/bin/sh
# Check L on a Linux AArch64 host: builds the Linux AArch64 worker (runtime/tools/build_linux.sh
# --arch aarch64; worker/linux_aarch64.c) and runs AArch64 guest programs with it, each against the
# same program run natively on this host, the oracle. A small set beside tests/linux/run.sh, which
# is the x86-64 worker's: the programs of tests/linux/ that build for AArch64 and whose answer does
# not depend on the architecture, threads, a snapshot taken and restored, and, with
# VMIA_TEST_ROOTFS_AARCH64 (an unpacked Alpine aarch64 minirootfs), its busybox as the root, from
# the directory and from a pack (runtime/tools/pack_rootfs.py).
#
#   sh tests/linux/aarch64.sh [OUT_DIR]
#
# Needs a Linux AArch64 host and zig (ZIG, default: zig on PATH); says it skipped elsewhere (exit
# 77). A test that fails runs again alone (tests/flaky/flaky.sh; suite linux-aarch64).
# LINUX_TEST_ONLY="NAME ..." runs only the tests named.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$here/../.." && pwd)
runtime=$repo/runtime
zig=${ZIG:-zig}
if [ "$(uname -s)-$(uname -m)" != Linux-aarch64 ]; then
    printf 'linux-aarch64: skipped (needs a Linux AArch64 host, not %s-%s)\n' "$(uname -s)" "$(uname -m)"
    exit 77
fi
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'status=$?; if [ "$status" = 0 ]; then rm -rf "$out"; else printf "logs and outputs of the tests kept in %s\n" "$out"; fi' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

(unset CC; ZIG=$zig sh "$runtime/tools/build_linux.sh" "$out" --arch aarch64)
# The programs of tests/linux/ whose answer is the host kernel's on any architecture: static, as
# the x86-64 suite builds them.
for program in park net_park tmpfile rw_whole exec_wait timers spawn fork_file pidfd process_state; do
    "$zig" cc -target aarch64-linux-musl -O1 -static "$here/$program.c" -o "$out/$program"
done
"$zig" cc -target aarch64-linux-musl -O2 -fPIE -pie -static "$repo/tests/matrix/threads_test.c" -lpthread -o "$out/threads_test"
"$zig" cc -target aarch64-linux-musl -O2 -fPIE -pie -static "$repo/tests/matrix/counter.c" -o "$out/counter"

export VMIA_HOME=$out/home
run="$out/vmia run"

selected() { # name
    [ -z "${LINUX_TEST_ONLY:-}" ] && return 0
    case " $LINUX_TEST_ONLY " in *" $1 "*) return 0 ;; esac
    return 1
}
. "$repo/tests/flaky/flaky.sh"
flaky_init "$repo" linux-aarch64 "$out" \
    "LINUX_TEST_ONLY={case}${VMIA_TEST_ROOTFS_AARCH64:+ VMIA_TEST_ROOTFS_AARCH64=$VMIA_TEST_ROOTFS_AARCH64} sh tests/linux/aarch64.sh OUT"
attempt() { # name expected-status command...
    attempt_name=$1 attempt_expected=$2
    shift 2
    status=0
    timeout 300 "$@" >"$out/$attempt_name.out" 2>"$out/$attempt_name.err" </dev/null || status=$?
    [ "$status" -eq "$attempt_expected" ]
}
passed=0 failed=
expect() { # name expected-status command...
    selected "$1" || return 0
    expect_name=$1
    if attempt "$@"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$expect_name"
        return 0
    fi
    printf '%s: attempt 1 failed (status %s, expected %s)\n' "$expect_name" "$status" "$2"
    sed 's/^/    /' "$out/$expect_name.out" "$out/$expect_name.err" | tail -n 30
    if flaky_retry "$expect_name" "$out/$expect_name.out $out/$expect_name.err" attempt "$@"; then
        passed=$((passed + 1))
    else
        failed="$failed $expect_name"
    fi
}
# Whether the outputs of NAME-native and NAME are the same; the second test fails if not.
same() { # name
    selected "$1" || return 0
    if ! cmp -s "$out/$1-native.out" "$out/$1.out"; then
        printf '%s: FAILED (output differs from the host kernel'"'"'s)\n' "$1"
        diff "$out/$1-native.out" "$out/$1.out" | head -n 10 | sed 's/^/    /'
        failed="$failed $1-output"
    fi
}
# Whether test NAME's output has the line LINE.
has() { # name line
    selected "$1" || return 0
    if ! grep -qx -- "$2" "$out/$1.out"; then
        printf '%s: FAILED (no line "%s")\n' "$1" "$2"
        sed 's/^/    /' "$out/$1.out" "$out/$1.err" | tail -n 20
        failed="$failed $1-line"
    fi
}

# Natively, then under the worker: the same status and output.
for program in park net_park tmpfile rw_whole exec_wait timers; do
    name=$(printf '%s' "$program" | tr _ -)
    expect "$name-native" 0 "$out/$program"
    expect "$name" 0 $run --root / "$out/$program"
    same "$name"
done
# Process creation, pidfds, what Linux keeps per process and private file mappings across fork:
# each program checks itself, natively first.
expect spawn-native 0 "$out/spawn"
expect spawn 0 $run --root / "$out/spawn"
expect pidfd-native 0 "$out/pidfd"
expect pidfd 0 $run --root / "$out/pidfd"
expect process-state-native 0 "$out/process_state" "$out/process_state"
expect process-state 0 $run --root / "$out/process_state" "$out/process_state"
rm -rf "$out/fork-file-native" "$out/fork-file-worker"
mkdir -p "$out/fork-file-native" "$out/fork-file-worker"
expect fork-file-native 0 "$out/fork_file" "$out/fork-file-native" "$out/fork_file"
expect fork-file 0 $run --root / "$out/fork_file" "$out/fork-file-worker" "$out/fork_file"
expect threads-native 0 "$out/threads_test"
expect threads 0 $run --root / "$out/threads_test"
same threads
has threads 'THREADS_AND_MM_OK sum=400000 threads=4'

# Darwin programs (darwin_calls.c, and darwin_signal.c for signals at a call's return;
# refactor/48-personality.md, section 8), which no Linux host runs natively: each checks itself. In the
# plain address space, then in a window, where the commpages and the stack are both at the top.
for name in calls signal; do
    "$zig" cc -target aarch64-freestanding-none -mcpu=generic+pauth -O1 -ffreestanding -fno-stack-protector -nostdlib \
        -static -Wall -Wextra -Werror -Wl,--image-base=0x100004000 -Wl,-z,max-page-size=16384 -Wl,-e,_start \
        "$here/darwin_$name.c" -o "$out/darwin_$name.elf"
    python3 "$here/macho_static.py" "$out/darwin_$name.elf" "$out/darwin_$name"
    chmod +x "$out/darwin_$name"
    expect "darwin-$name" 0 $run --root / "$out/darwin_$name"
    expect "darwin-$name-window" 0 $run --debug window=chunked --debug window-fork=host --root / "$out/darwin_$name"
done

# 32-bit ARM programs (arm32.c; refactor/58-aarch32.md), A32 and Thumb-2: they run in the cross engine,
# an AArch64 program in the shadow engine, and each execs the other. Natively too, where the host's
# CPU and kernel run 32-bit programs; many AArch64 servers' CPUs do not.
if [ "$(getconf PAGESIZE)" = 4096 ]; then
    for arch in arm thumb; do
        "$zig" cc -target $arch-linux-musleabihf -mcpu=cortex_a15 -O1 -static -Wall -Wextra -Werror -pthread \
            "$here/arm32.c" -o "$out/arm32_$arch"
    done
    "$zig" cc -target aarch64-linux-musl -O1 -static -Wall -Wextra -Werror -pthread "$here/arm32.c" -o "$out/arm32_from64"
    native=0
    "$out/arm32_arm" >/dev/null 2>&1 || native=$?
    if [ "$native" = 126 ]; then
        printf '%s\n' 'arm32-native: skipped (the host runs no 32-bit programs)'
    else
        expect arm32-a32-native 0 "$out/arm32_arm"
        expect arm32-t32-native 0 "$out/arm32_thumb"
    fi
    expect arm32-a32 0 $run --root / "$out/arm32_arm"
    expect arm32-t32 0 $run --root / "$out/arm32_thumb"
    # arm32_from64 only execs what it is given, so an ARM program ends the line: 64 -> A32 -> 64 -> T32 -> 64 -> A32.
    expect arm32-exec 0 $run --root / "$out/arm32_from64" "$out/arm32_arm" "$out/arm32_from64" "$out/arm32_thumb" \
        "$out/arm32_from64" "$out/arm32_arm"
else
    printf '%s\n' 'arm32: skipped (ARM programs need a host with 4 KiB pages)'
fi

# A snapshot taken while the counter runs, restored in a new worker: it counts on to the end.
if selected snapshot; then
    rm -f "$out/snapshot.snap"
    $run --name counter --root / "$out/counter" >"$out/snapshot-run.out" 2>&1 &
    counter=$!
    i=0
    while [ "$i" -lt 100 ] && ! grep -qx 'tick 1' "$out/snapshot-run.out" 2>/dev/null; do
        sleep 0.1
        i=$((i + 1))
    done
    snapshot_status=0
    "$out/vmia" snapshot --exit counter "$out/snapshot.snap" >"$out/snapshot-take.out" 2>&1 || snapshot_status=$?
    wait "$counter" || :
    if [ "$snapshot_status" -ne 0 ]; then
        printf 'snapshot: FAILED (vmia snapshot: status %s)\n' "$snapshot_status"
        sed 's/^/    /' "$out/snapshot-take.out" "$out/snapshot-run.out" | tail -n 20
        failed="$failed snapshot"
    else
        expect snapshot 0 "$out/vmia" restore --root / "$out/snapshot.snap"
        has snapshot 'DONE'
    fi
fi

# Alpine's busybox, a program of its own C library and dynamic linker, with the root file system as
# the root: from the directory, from a pack, and read-only; the host reads the same files.
root=${VMIA_TEST_ROOTFS_AARCH64:-}
if [ -n "$root" ] && [ -x "$root/bin/busybox" ]; then
    cat "$root/etc/alpine-release" >"$out/alpine-release-native.out"
    expect alpine-release 0 $run --root "$root" /bin/busybox cat /etc/alpine-release
    same alpine-release
    ls -A "$root" | wc -l >"$out/alpine-sh-native.out"
    expect alpine-sh 0 $run --root "$root" /bin/busybox sh -c '/bin/busybox ls -A / | /bin/busybox wc -l'
    same alpine-sh
    python3 -c 'import sys; sys.path.insert(0, sys.argv[1]); from pathlib import Path; from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$root" "$out/alpine.pack"
    expect alpine-pack 0 $run --root "$out/alpine.pack" /bin/busybox sh -c 'echo written >/p && /bin/busybox cat /p'
    has alpine-pack written
    expect alpine-pack-ro 1 $run --root "$out/alpine.pack:ro" /bin/busybox touch /refused
else
    printf '%s\n' 'alpine: skipped (no VMIA_TEST_ROOTFS_AARCH64 with /bin/busybox)'
fi

flaky_done
if [ -n "$failed" ]; then
    printf 'linux-aarch64 tests failed:%s\n' "$failed"
    exit 1
fi
printf 'linux-aarch64 tests: %d passed\n' "$passed"
