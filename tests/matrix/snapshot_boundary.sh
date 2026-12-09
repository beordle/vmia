#!/bin/sh
# End-to-end snapshot/restore verification for seccomp-BPF, chroot, unlinked open files,
# and AF_UNIX sockets (socketpair + half-closed + abstract listener).
# Usage: sh tests/matrix/snapshot_boundary.sh <vmia_bin> <rootfs_dir> <arch:aarch64|x86_64> [restore_engine]
set -eu

VMIA="$1"
ROOTFS="$2"
ARCH="$3"
RESTORE_ENGINE="${4:-}"

ZIG="${ZIG:-$(command -v zig 2>/dev/null || true)}"
if [ -z "$ZIG" ]; then
    ZIG="$(python3 -c 'import ziglang, os; print(os.path.join(os.path.dirname(ziglang.__file__), "zig"))')"
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

cp -a "$ROOTFS" "$WORK/root"
mkdir -p "$WORK/root/subroot" "$WORK/root/tmp"
printf 'CHROOT_MARKER_OK\n' > "$WORK/root/subroot/marker.txt"

"$ZIG" cc -target "${ARCH}-linux-musl" -static -fPIE -pie -O2 \
    tests/matrix/snapshot_boundary_test.c -o "$WORK/root/snap_boundary"

HOME_DIR="$WORK/vmia_home"
mkdir -p "$HOME_DIR"
SNAP="$WORK/boundary.snap"
OUT="$WORK/run.out"

VMIA_HOME="$HOME_DIR" "$VMIA" run --name snapb --root "$WORK/root" /snap_boundary > "$OUT" 2>&1 &
PID=$!

# Wait for READY
i=0
while [ "$i" -lt 100 ]; do
    if grep -q "READY" "$OUT" 2>/dev/null; then break; fi
    sleep 0.05
    i=$((i + 1))
done
if ! grep -q "READY" "$OUT" 2>/dev/null; then
    echo "FAIL: guest did not reach READY"
    cat "$OUT"
    kill "$PID" 2>/dev/null || true
    exit 1
fi

VMIA_HOME="$HOME_DIR" "$VMIA" snapshot --exit snapb "$SNAP"
wait "$PID" || true

# Signal guest to proceed once restored
touch "$WORK/root/subroot/go"

RESTORE_OUT="$WORK/restore.out"
RC=0
if [ -n "$RESTORE_ENGINE" ]; then
    VMIA_HOME="$HOME_DIR" "$VMIA" restore --engine "$RESTORE_ENGINE" --root "$WORK/root" "$SNAP" > "$RESTORE_OUT" 2>&1 || RC=$?
else
    VMIA_HOME="$HOME_DIR" "$VMIA" restore --root "$WORK/root" "$SNAP" > "$RESTORE_OUT" 2>&1 || RC=$?
fi
cat "$RESTORE_OUT"
[ "$RC" -eq 0 ] || exit "$RC"
grep -q "SNAPSHOT_BOUNDARY_ALL_OK" "$RESTORE_OUT"
