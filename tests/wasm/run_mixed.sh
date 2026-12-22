#!/bin/sh
# Three architectures' (AArch64, x86-64 and 32-bit ARM) real-world mixed E2E regression suite for Wasm AOT:
#   1. Zstandard decompression (third_party/zstd/zstd_decoder.c)
#   2. SHA-256 + ChaCha20 (Clang -O3 auto-vectorized NEON LD4/TBL/SHL & 32-bit ALU)
#   3. JSON parser + open-addressing hash table + qsort (malloc/free + indirect cmp)
#   4. Bytecode VM interpreter + Ackermann recursion (switch jump table + RAS)
#   5. 80+ Try-Fast zero-exit syscalls (fstat/stat/pread/read/lseek/getcwd/fcntl/uname/dup/close/futex/epoll_wait/getrandom/gettimeofday)
#   6. 4-thread spinlock contention (YIELD/PAUSE + read-only spin-wait fuel burn)
#
# Asserts bit-exact cross-architecture checksum parity between AArch64-on-Wasm, x86-64-on-Wasm and
# ARM-on-Wasm (in the x86-64 module, which runs every guest).
#
# Usage:
#   sh tests/wasm/run_mixed.sh [--wasm-a64 PATH] [--wasm-x64 PATH]

set -eu

repo=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
wasm_a64=""
wasm_x64=""
while [ "$#" -gt 0 ]; do
    case "$1" in
    --wasm-a64) wasm_a64="$2"; shift 2 ;;
    --wasm-x64) wasm_x64="$2"; shift 2 ;;
    *) echo "usage: sh tests/wasm/run_mixed.sh [--wasm-a64 PATH] [--wasm-x64 PATH]" >&2; exit 2 ;;
    esac
done

zig="${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}"
if ! [ -x "$zig" ]; then
    echo "tests/wasm/run_mixed.sh: skipped (zig not found)" >&2
    exit 0
fi
if ! command -v node >/dev/null 2>&1; then
    echo "tests/wasm/run_mixed.sh: skipped (node not found)" >&2
    exit 0
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/vmia-wasm-mixed-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

if [ -z "$wasm_a64" ]; then
    VMIA_OBJECT_CACHE=off ZIG="$zig" sh "$repo/runtime/tools/build_wasm.sh" "$tmp/build-a64" --arch aarch64
    wasm_a64="$tmp/build-a64/vmia-aarch64.wasm"
fi
if [ -z "$wasm_x64" ]; then
    VMIA_OBJECT_CACHE=off ZIG="$zig" sh "$repo/runtime/tools/build_wasm.sh" "$tmp/build-x64" --arch x86_64
    wasm_x64="$tmp/build-x64/vmia.wasm"
fi

mkdir -p "$tmp/a64/bin" "$tmp/x64/bin" "$tmp/arm/bin"
zstd_dir="$repo/runtime/third_party/zstd"
"$zig" cc -target aarch64-linux-musl -static -O3 \
    "$repo/tests/wasm/mixed_guest.c" "$zstd_dir/zstd_decoder.c" \
    -o "$tmp/a64/bin/mixed_guest"
"$zig" cc -target x86_64-linux-musl -static -O3 \
    "$repo/tests/wasm/mixed_guest.c" "$zstd_dir/zstd_decoder.c" \
    -o "$tmp/x64/bin/mixed_guest"
"$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a15 -static -O3 \
    "$repo/tests/wasm/mixed_guest.c" "$zstd_dir/zstd_decoder.c" \
    -o "$tmp/arm/bin/mixed_guest"

python3 -c "import sys; from pathlib import Path; sys.path.insert(0, '$repo/runtime/tools'); import pack_rootfs; pack_rootfs.pack_rootfs(Path('$tmp/a64'), Path('$tmp/a64.pack'), ['bin']); pack_rootfs.pack_rootfs(Path('$tmp/x64'), Path('$tmp/x64.pack'), ['bin']); pack_rootfs.pack_rootfs(Path('$tmp/arm'), Path('$tmp/arm.pack'), ['bin'])"

echo "=== [1/3] AArch64-on-Wasm mixed 6-workload E2E ==="
out_a64=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm_a64" --image m="$tmp/a64.pack" run --root m /bin/mixed_guest)
printf '%s\n' "$out_a64"
printf '%s\n' "$out_a64" | grep -qx 'MIXED_ALL_OK'

echo "=== [2/3] x86-64-on-Wasm mixed 6-workload E2E ==="
out_x64=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm_x64" --image m="$tmp/x64.pack" run --root m /bin/mixed_guest)
printf '%s\n' "$out_x64"
printf '%s\n' "$out_x64" | grep -qx 'MIXED_ALL_OK'

echo "=== [3/3] ARM-on-Wasm mixed 6-workload E2E ==="
out_arm=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm_x64" --image m="$tmp/arm.pack" run --root m /bin/mixed_guest)
printf '%s\n' "$out_arm"
printf '%s\n' "$out_arm" | grep -qx 'MIXED_ALL_OK'

if [ "$out_a64" != "$out_x64" ] || [ "$out_arm" != "$out_x64" ]; then
    echo "FAIL: AArch64, x86-64 and ARM mixed outputs differ!" >&2
    exit 1
fi

echo "PASS: tests/wasm/run_mixed.sh (AArch64 == x86-64 == ARM bit-exact across all 6 workloads)"
