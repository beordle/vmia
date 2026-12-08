#!/bin/sh
# Automated end-to-end test: real Alpine 3.21.3 x86-64 process inside vmia.wasm
# -> live snapshot -> PUT to local Mini COS -> fresh vmia.wasm lazy HTTP Range restore.
#
#   sh tests/snapshot-lazy/run_wasm_alpine_cos.sh [WORK_DIR]
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
zig_bin=${ZIG:-$(command -v zig 2>/dev/null || true)}
node_bin=${NODE:-$(command -v node 2>/dev/null || true)}

if [ -z "$zig_bin" ] || [ -z "$node_bin" ]; then
    printf 'tests/snapshot-lazy (wasm-alpine-cos): skipped (needs zig and node)\n'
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

# 1. Build vmia.wasm.
wasm_dir="$work/wasm"
ZIG="$zig_bin" VMIA_OBJECT_CACHE=off sh "$root/runtime/tools/build_wasm.sh" "$wasm_dir" >/dev/null

# 2. Prepare Alpine 3.21.3 x86-64 ELFROOT pack directly from the verified minirootfs tarball.
tarball=/tmp/alpine-3.21.3-x86_64.tar.gz
if [ ! -f "$tarball" ]; then
    curl -fsSL -o "$tarball" \
        https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
fi
printf '1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  %s\n' "$tarball" | shasum -a 256 -c - >/dev/null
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
server_pid=$!
cleanup() {
    kill "$server_pid" 2>/dev/null || :
    wait "$server_pid" 2>/dev/null || :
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
if [ -z "$base_url" ]; then
    printf 'tests/snapshot-lazy (wasm-alpine-cos): mini_cos.py failed to start\n' >&2
    cat "$work/mini_cos.err" >&2 || :
    exit 1
fi

"$node_bin" "$here/run_wasm_alpine_cos.mjs" "$wasm_dir/vmia.wasm" "$pack" "$base_url"
