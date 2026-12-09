#!/bin/sh
# Automated end-to-end test on Apple Silicon macOS (Rosetta x86-64 worker):
# Runs a real Alpine 3.21.3 x86-64 busybox process, snapshots it, uploads the
# snapshot to Mini COS (HTTP 206 Range + ETag), deletes the local snapshot file,
# and restores directly via `vmia restore --lazy http://127.0.0.1:<port>/...`.
#
#   sh tests/snapshot-lazy/run_rosetta_cos_url.sh [WORK_DIR]
#
# Optional env vars:
#   VMIA_ROSETTA_BIN   path to prebuilt Rosetta `vmia`
#   VMIA_TEST_ROOTFS   path to an unpacked x86-64 Alpine rootfs
set -eu

if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf 'tests/snapshot-lazy (rosetta-cos-url): skipped (requires Apple Silicon macOS)\n'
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

# 1. Locate or build Rosetta vmia.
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

# 3. Start Mini COS server.
cos_out="$work/cos.out"
python3 "$here/mini_cos.py" >"$cos_out" 2>"$work/cos.err" &
cos_pid=$!

run_pid=
cleanup() {
    if [ -n "$run_pid" ]; then
        kill "$run_pid" 2>/dev/null || :
        wait "$run_pid" 2>/dev/null || :
    fi
    kill "$cos_pid" 2>/dev/null || :
    wait "$cos_pid" 2>/dev/null || :
}
trap cleanup EXIT

cos_url=
for _ in $(seq 1 50); do
    if [ -s "$cos_out" ]; then
        cos_url=$(awk 'NR==1 {print $2}' "$cos_out")
        break
    fi
    sleep 0.1
done
if [ -z "$cos_url" ]; then
    printf 'tests/snapshot-lazy (rosetta-cos-url): FAILED (mini_cos did not start)\n' >&2
    cat "$work/cos.err" >&2 || :
    exit 1
fi

# 4. Run stateful Alpine busybox process and snapshot at tick 3.
inst="cos-url-$$"
run_out="$work/run.out"
snap="$work/rosetta.snap"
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
    printf 'tests/snapshot-lazy (rosetta-cos-url): FAILED (guest did not reach tick 3)\n' >&2
    cat "$run_out" "$work/run.err" >&2 || :
    exit 1
fi

"$vmia" snapshot --exit "$inst" "$snap"
wait "$run_pid"
run_pid=
[ -s "$snap" ] || { printf 'tests/snapshot-lazy (rosetta-cos-url): FAILED (empty snapshot)\n' >&2; exit 1; }
snap_size=$(wc -c <"$snap" | tr -d ' ')
last_before=$(grep '^tick ' "$run_out" | tail -n 1)

# 5. Upload snapshot to Mini COS and remove local snapshot file.
remote_url="$cos_url/bucket/rosetta.snap"
curl -fsS -X PUT --data-binary "@$snap" "$remote_url" >/dev/null
rm -f "$snap"

# 6. Restore directly from COS HTTP URL with --lazy (no local snapshot file).
lazy_out="$work/lazy.out"
lazy_err="$work/lazy.err"
"$vmia" restore --lazy --root "$rootfs" "$remote_url" >"$lazy_out" 2>"$lazy_err"

if ! grep -q '^done sum=1326$' "$lazy_out"; then
    printf 'tests/snapshot-lazy (rosetta-cos-url): FAILED (missing done sum=1326)\n' >&2
    cat "$lazy_out" "$lazy_err" >&2 || :
    exit 1
fi

# 7. Inspect Mini COS stats to confirm HTTP 206 Range lazy restore.
stats=$(curl -fsS "$cos_url/_stats")
summary=$(python3 -c '
import json, sys
s = json.loads(sys.argv[1])
snap_sz = int(sys.argv[2])
rr = s.get("range_requests", 0)
bs = s.get("bytes_served", 0)
hc = s.get("head_requests", 0)
if rr <= 0:
    print("FAIL: range_requests == 0", file=sys.stderr)
    sys.exit(1)
print(f"head={hc} range_reqs={rr} bytes_served={bs}B snap={snap_sz}B")
' "$stats" "$snap_size")

ticks_after=$(grep -c '^tick ' "$lazy_out" || true)
printf 'tests/snapshot-lazy (rosetta-cos-url): PASS (froze at "%s", resumed %s ticks -> done sum=1326, %s)\n' \
    "$last_before" "$ticks_after" "$summary"
