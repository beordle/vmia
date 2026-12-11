#!/bin/sh
# Full bidirectional live migration test with BOTH file state (/tmp/mig.txt) and memory state ($MEM_XX):
#
#   Leg 1: macOS Rosetta (--cpu x86-64-v2, standard 47-bit core layout)
#          writes /tmp/mig.txt ("stage1:rosetta") + sets MEM_XX="xx-rosetta-secret-42" -> snapshot
#   -> PUT to local Mini COS (/bucket/leg1.snap)
#   Leg 2: vmia.wasm (Node.js) lazily restores from Mini COS over HTTP 206 Range
#          verifies file + memory, appends "stage2:wasm", mutates MEM_XX+="+wasm" -> snapshot
#   -> PUT to local Mini COS (/bucket/leg2.snap)
#   Leg 3: macOS Rosetta lazily restores leg2.snap (--lazy --remap /)
#          verifies BOTH Rosetta's and Wasm's file lines + memory, appends "stage3:rosetta",
#          prints FINAL_MEM and FINAL_FILE, exits 0!
#
#   sh tests/snapshot-lazy/run_rosetta_wasm_roundtrip.sh [WORK_DIR]
set -eu

if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf 'tests/snapshot-lazy (rosetta<->wasm): skipped (requires Apple Silicon macOS)\n'
    exit 0
fi

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
zig_bin=${ZIG:-$(command -v zig 2>/dev/null || true)}
node_bin=${NODE:-$(command -v node 2>/dev/null || true)}
if [ -z "$zig_bin" ] || [ -z "$node_bin" ]; then
    printf 'tests/snapshot-lazy (rosetta<->wasm): skipped (needs zig and node)\n'
    exit 0
fi

if [ "$#" -gt 0 ]; then
    work=$1
    mkdir -p "$work"
else
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT
fi
work=$(CDPATH= cd -- "$work" && pwd)

# 1. Build Rosetta vmia + vmia.wasm.
vmia="$work/rosetta/vmia"
if [ -n "${VMIA_ROSETTA_BIN:-}" ] && [ -x "$VMIA_ROSETTA_BIN" ]; then
    vmia=$VMIA_ROSETTA_BIN
else
    sh "$root/runtime/tools/build_macos_rosetta.sh" "$vmia"
fi
wasm_dir="$work/wasm"
ZIG="$zig_bin" VMIA_OBJECT_CACHE=off sh "$root/runtime/tools/build_wasm.sh" "$wasm_dir" >/dev/null

# 2. Prepare Alpine 3.21.3 x86-64 rootfs (directory for Rosetta + ELFROOT pack for Wasm).
tarball=/tmp/alpine-3.21.3-x86_64.tar.gz
if [ ! -f "$tarball" ]; then
    curl -fsSL -o "$tarball" \
        https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
fi
printf '1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  %s\n' "$tarball" | shasum -a 256 -c - >/dev/null
rootfs="$work/alpine"
mkdir -p "$rootfs"
tar -xzf "$tarball" -C "$rootfs"
pack="$work/alpine.pack"
python3 - "$root/runtime/tools" "$tarball" "$pack" <<'EOF'
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from pack_rootfs import pack_rootfs_tar
pack_rootfs_tar(Path(sys.argv[2]), Path(sys.argv[3]))
EOF

# 3. Start local Mini COS server.
ready_file="$work/mini_cos.ready"
rm -f "$ready_file"
python3 "$here/mini_cos.py" >"$ready_file" 2>"$work/mini_cos.err" &
cos_pid=$!
run_pid=
cleanup() {
    [ -n "$run_pid" ] && kill "$run_pid" 2>/dev/null || :
    kill "$cos_pid" 2>/dev/null || :
    wait "$cos_pid" 2>/dev/null || :
}
trap cleanup EXIT

base_url=
for _ in $(seq 1 50); do
    if [ -s "$ready_file" ]; then
        line=$(head -n 1 "$ready_file")
        case "$line" in
            READY\ *) base_url=${line#READY }; break ;;
        esac
    fi
    sleep 0.05
done
[ -n "$base_url" ] || { printf 'mini_cos failed to start\n' >&2; exit 1; }

export VMIA_HOME="$work/vmia-home"
mkdir -p "$VMIA_HOME"

# 4. Leg 1: Run on macOS Rosetta with --cpu x86-64-v2 (standard 47-bit layout, no compat mode).
#    Uses `read _wait` on an open stdin pipe so it parks cleanly at a syscall safe point with
#    zero child processes, and resumes immediately when Wasm gives it EOF on stdin!
inst="mig-rosetta-$$"
leg1_out="$work/leg1.out"
leg1_snap="$work/leg1.snap"
stdin_fifo="$work/stdin.fifo"
mkfifo "$stdin_fifo"
: >"$leg1_out"

(sleep 30 >"$stdin_fifo") &
feeder_pid=$!

"$vmia" run -i --name "$inst" --cpu x86-64-v2 --root "$rootfs" /bin/busybox sh -c '
    MEM_XX="xx-rosetta-secret-42"
    echo "stage1:rosetta" > /dev/shm/mig.txt
    echo "stage1-ready"
    read _wait || true

    # --- Resumed inside vmia.wasm (Leg 2) ---
    MEM_XX="${MEM_XX}+wasm"
    echo "stage2:wasm" >> /dev/shm/mig.txt
    echo "stage2-ready"

    # --- Resumed back on macOS Rosetta (Leg 3) ---
    MEM_XX="${MEM_XX}+rosetta"
    echo "stage3:rosetta" >> /dev/shm/mig.txt
    joined=""
    while IFS= read -r line; do
        if [ -z "$joined" ]; then joined="$line"; else joined="${joined}|${line}"; fi
    done < /dev/shm/mig.txt
    echo "FINAL_MEM=$MEM_XX"
    echo "FINAL_FILE=$joined"
' <"$stdin_fifo" >"$leg1_out" 2>"$work/leg1.err" &
run_pid=$!

ready=0
for _ in $(seq 1 100); do
    if grep -q '^stage1-ready$' "$leg1_out" 2>/dev/null; then ready=1; break; fi
    kill -0 "$run_pid" 2>/dev/null || break
    sleep 0.05
done
if [ "$ready" -ne 1 ]; then
    kill "$feeder_pid" 2>/dev/null || :
    printf 'Leg 1 (Rosetta) failed to reach stage1-ready\n' >&2
    cat "$leg1_out" "$work/leg1.err" >&2 || :
    exit 1
fi
sleep 0.1
"$vmia" snapshot --exit "$inst" "$leg1_snap"
wait "$run_pid"
run_pid=
kill "$feeder_pid" 2>/dev/null || :
wait "$feeder_pid" 2>/dev/null || :

# Upload Leg 1 snapshot to Mini COS.
curl -fsS -X PUT --data-binary "@$leg1_snap" "$base_url/bucket/leg1.snap" >/dev/null

# 5. Leg 2: Wasm lazily restores Leg 1 from Mini COS, updates file + memory, snapshots Leg 2.
leg2_snap="$work/leg2.snap"
"$node_bin" "$here/run_rosetta_wasm_roundtrip.mjs" \
    "$wasm_dir/vmia.wasm" "$pack" "$base_url" /bucket/leg1.snap /bucket/leg2.snap "$leg2_snap"

# 6. Leg 3: Rosetta lazily restores Leg 2 from Wasm and finishes!
leg3_out="$work/leg3.out"
"$vmia" restore --lazy --remap / --remap /tmp --root "$rootfs" "$leg2_snap" >"$leg3_out" 2>"$work/leg3.err"

if ! grep -q '^FINAL_MEM=xx-rosetta-secret-42+wasm+rosetta$' "$leg3_out"; then
    printf 'Leg 3 (Wasm->Rosetta) FAILED: memory state mismatch\n' >&2
    cat "$leg3_out" "$work/leg3.err" >&2 || :
    exit 1
fi
if ! grep -q '^FINAL_FILE=stage1:rosetta|stage2:wasm|stage3:rosetta$' "$leg3_out"; then
    printf 'Leg 3 (Wasm->Rosetta) FAILED: file state mismatch\n' >&2
    cat "$leg3_out" "$work/leg3.err" >&2 || :
    exit 1
fi

printf 'tests/snapshot-lazy (rosetta -> cos -> wasm -> cos -> rosetta): ok (FINAL_MEM=xx-rosetta-secret-42+wasm+rosetta, FINAL_FILE=stage1:rosetta|stage2:wasm|stage3:rosetta)\n'
