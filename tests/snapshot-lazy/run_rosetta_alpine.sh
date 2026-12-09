#!/bin/sh
# Automated end-to-end test on Apple Silicon macOS (Rosetta x86-64 worker):
# Runs a real Alpine Linux x86-64 busybox process, takes a live snapshot with
# `vmia snapshot --exit`, and restores it with BOTH `vmia restore --eager` and
# `vmia restore --lazy`, verifying identical seamless continuation to exit 0.
#
#   sh tests/snapshot-lazy/run_rosetta_alpine.sh [WORK_DIR]
#
# Optional env vars:
#   VMIA_ROSETTA_BIN   path to prebuilt Rosetta `vmia` (with sibling `vmia-worker`)
#   VMIA_TEST_ROOTFS   path to an unpacked x86-64 Alpine rootfs
set -eu

if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf 'tests/snapshot-lazy (rosetta-alpine): skipped (requires Apple Silicon macOS)\n'
    exit 0
fi

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)

if [ "$#" -gt 0 ]; then
    work=$1
    mkdir -p "$work"
else
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT
fi
work=$(CDPATH= cd -- "$work" && pwd)

# 1. Locate or build Rosetta vmia + vmia-worker.
if [ -n "${VMIA_ROSETTA_BIN:-}" ] && [ -x "$VMIA_ROSETTA_BIN" ]; then
    vmia=$VMIA_ROSETTA_BIN
else
    vmia="$work/bin/vmia"
    sh "$root/runtime/tools/build_macos_rosetta.sh" "$vmia"
fi

# 2. Locate or prepare Alpine 3.21.3 x86-64 minirootfs.
rootfs=
if [ -n "${VMIA_TEST_ROOTFS:-}" ] && [ -x "$VMIA_TEST_ROOTFS/bin/busybox" ]; then
    rootfs=$VMIA_TEST_ROOTFS
elif [ -x /tmp/vmia-alpine-x86_64/bin/busybox ]; then
    rootfs=/tmp/vmia-alpine-x86_64
else
    tarball=/tmp/alpine-3.21.3-x86_64.tar.gz
    if [ ! -f "$tarball" ]; then
        curl -fsSL -o "$tarball" \
            https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
    fi
    printf '1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  %s\n' "$tarball" | shasum -a 256 -c - >/dev/null
    rootfs="$work/alpine"
    mkdir -p "$rootfs"
    tar -xzf "$tarball" -C "$rootfs"
fi

export VMIA_HOME="$work/vmia-home"
mkdir -p "$VMIA_HOME"

# Sanity check: Alpine busybox runs under Rosetta worker.
release=$("$vmia" run --root "$rootfs" /bin/busybox cat /etc/alpine-release)
if [ -z "$release" ]; then
    printf 'tests/snapshot-lazy (rosetta-alpine): FAILED (empty /etc/alpine-release)\n' >&2
    exit 1
fi

# 3. Start a real stateful Alpine process that allocates memory, computes a rolling checksum,
#    and prints ticks 1..12 so we can verify both register and heap state survive lazy restore.
inst="lazy-alpine-$$"
run_out="$work/run.out"
snap="$work/alpine.snap"
: >"$run_out"

"$vmia" run --name "$inst" --root "$rootfs" /bin/busybox sh -c '
    i=0
    sum=0
    while [ "$i" -lt 12 ]; do
        i=$((i + 1))
        sum=$((sum + i * 17))
        echo "tick $i sum=$sum"
        j=0
        while [ "$j" -lt 200000 ]; do j=$((j + 1)); done
    done
    echo "done sum=$sum"
' >"$run_out" 2>"$work/run.err" &
run_pid=$!

cleanup_proc() {
    kill "$run_pid" 2>/dev/null || :
    wait "$run_pid" 2>/dev/null || :
}
trap cleanup_proc EXIT

# Wait for tick 3 to confirm the guest is actively running.
ready=0
for _ in $(seq 1 100); do
    if grep -q '^tick 3 ' "$run_out" 2>/dev/null; then
        ready=1
        break
    fi
    if ! kill -0 "$run_pid" 2>/dev/null; then
        break
    fi
    sleep 0.1
done
if [ "$ready" -ne 1 ]; then
    printf 'tests/snapshot-lazy (rosetta-alpine): FAILED (guest did not reach tick 3)\n' >&2
    cat "$run_out" "$work/run.err" >&2 || :
    exit 1
fi

# 4. Snapshot and exit the running Alpine process.
"$vmia" snapshot --exit "$inst" "$snap"
wait "$run_pid"
trap - EXIT
[ -s "$snap" ] || { printf 'tests/snapshot-lazy (rosetta-alpine): FAILED (empty snapshot)\n' >&2; exit 1; }
last_before=$(grep '^tick ' "$run_out" | tail -n 1)

# 5. Restore the same snapshot eagerly AND lazily, and assert identical completion.
eager_out="$work/eager.out"
lazy_out="$work/lazy.out"

"$vmia" restore --eager --root "$rootfs" "$snap" >"$eager_out" 2>"$work/eager.err"
"$vmia" restore --lazy --root "$rootfs" "$snap" >"$lazy_out" 2>"$work/lazy.err"

if ! grep -q '^done sum=1326$' "$eager_out"; then
    printf 'tests/snapshot-lazy (rosetta-alpine): FAILED (eager restore did not finish with sum=1326)\n' >&2
    cat "$eager_out" "$work/eager.err" >&2 || :
    exit 1
fi
if ! grep -q '^done sum=1326$' "$lazy_out"; then
    printf 'tests/snapshot-lazy (rosetta-alpine): FAILED (lazy restore did not finish with sum=1326)\n' >&2
    cat "$lazy_out" "$work/lazy.err" >&2 || :
    exit 1
fi
if ! diff -u "$eager_out" "$lazy_out" >&2; then
    printf 'tests/snapshot-lazy (rosetta-alpine): FAILED (lazy output differed from eager)\n' >&2
    exit 1
fi
if grep -q '^tick 1 ' "$lazy_out"; then
    printf 'tests/snapshot-lazy (rosetta-alpine): FAILED (lazy restore restarted from tick 1)\n' >&2
    exit 1
fi

snap_size=$(wc -c <"$snap" | tr -d ' ')
resumed_ticks=$(grep -c '^tick ' "$lazy_out" || :)
printf 'tests/snapshot-lazy (rosetta-alpine %s): ok (snap=%sB, froze at "%s", resumed %s ticks -> done sum=1326, eager==lazy)\n' \
    "$release" "$snap_size" "$last_before" "$resumed_ticks"
