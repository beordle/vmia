#!/bin/sh
# End-to-end verification for Path B4 (refactor/56-host-emit.md):
#   Running an unmodified x86-64 static musl Linux ELF natively on macOS Apple Silicon
#   via `vmia run --engine ir-jit` (x86_64/lift.c -> ir_jit.c -> emit_aarch64.c, zero Rosetta 2),
#   with optional side-by-side parity + timing comparison against Rosetta 2 (`vmia-x86_64`).
#
# Usage:
#   sh tests/arch/macos_x86_64_ir_jit.sh /path/to/vmia-arm64 [/path/to/vmia-x86_64-rosetta]
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
vmia_arm64=${1:-}
vmia_rosetta=${2:-}
if [ -z "$vmia_arm64" ] || [ ! -x "$vmia_arm64" ]; then
    echo "usage: sh tests/arch/macos_x86_64_ir_jit.sh /path/to/vmia-arm64 [/path/to/vmia-x86_64]" >&2
    exit 2
fi

zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
if [ ! -x "$zig" ]; then
    echo "macos_x86_64_ir_jit: zig not found (set ZIG=...)" >&2
    exit 1
fi

out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cd "$repo"
. runtime/tools/sources.sh

cat >"$out/bench.c" <<'EOF'
#include "core/util/sha256.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

static uint64_t fib_crc(int iters) {
    uint64_t a = 1, b = 2, acc = UINT64_C(0x123456789abcdef0);
    for (int i = 0; i < iters; ++i) {
        uint64_t c = a + b;
        a = b; b = c;
        acc = (acc ^ c) * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
    }
    return acc;
}

static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

int main(void) {
    struct utsname u;
    memset(&u, 0, sizeof(u));
    if (uname(&u) != 0) return 10;

    uint64_t h = fib_crc(5000000);

    size_t n = 512u * 1024u;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) return 11;
    for (size_t i = 0; i < n; ++i) buf[i] = (uint8_t)((i * 73u + 19u) ^ (i >> 8));
    uint8_t dig[32];
    sha256(buf, n, dig);
    free(buf);

    int *arr = (int *)malloc(2048 * sizeof(int));
    if (!arr) return 12;
    for (int i = 0; i < 2048; ++i) arr[i] = (i * 1009 + 7) % 2048;
    qsort(arr, 2048, sizeof(int), cmp_int);
    for (int i = 0; i < 2048; ++i) if (arr[i] != i) return 13;
    free(arr);

    double m = sin(1.234567) * sin(1.234567) + cos(1.234567) * cos(1.234567) + sqrt(16.0);
    if (fabs(m - 5.0) > 1e-9) return 14;

    printf("X64_ON_MACOS_OK machine=%s h=%016llx sha=%02x%02x%02x%02x m=%.1f\n",
           u.machine, (unsigned long long)h, dig[0], dig[1], dig[2], dig[3], m);
    return 42;
}
EOF

mkdir -p "$out/root"
# shellcheck disable=SC2046
"$zig" cc -target x86_64-linux-musl -O2 -fno-sanitize=undefined -fPIE -static-pie \
    -Iruntime "$out/bench.c" $(runtime_sources runtime util-sha256) -lm -o "$out/root/bench.elf"

python3 - "$vmia_arm64" "$vmia_rosetta" "$out/root" <<'PY'
import subprocess, sys, time

vmia_arm64, vmia_rosetta, root = sys.argv[1], sys.argv[2], sys.argv[3]

def run(label, cmd):
    t0 = time.perf_counter()
    p = subprocess.run(cmd, capture_output=True, text=True)
    dt = (time.perf_counter() - t0) * 1000.0
    print(f"  {label:28s} | rc={p.returncode:2d} | {dt:7.1f} ms | {p.stdout.strip()}")
    if p.stderr.strip():
        print(f"    stderr: {p.stderr.strip()}", file=sys.stderr)
    return p.returncode, p.stdout.strip(), dt

rc_j, out_j, t_j = run("VMIA arm64 (--engine ir-jit)", [vmia_arm64, "run", "--engine", "ir-jit", "--root", root, "/bench.elf"])
assert rc_j == 42, f"ir-jit rc={rc_j}"
assert "X64_ON_MACOS_OK machine=x86_64 " in out_j, f"ir-jit bad out={out_j}"

if vmia_rosetta:
    rc_r, out_r, t_r = run("VMIA Rosetta 2 (x86_64)", [vmia_rosetta, "run", "--root", root, "/bench.elf"])
    assert rc_r == 42, f"rosetta rc={rc_r}"
    assert out_j == out_r, f"parity mismatch: {out_j!r} != {out_r!r}"
    print(f"  Parity: EXACT MATCH | Ratio (IR-JIT / Rosetta2): {t_j / t_r:.2f}x")
PY

printf 'MACOS_X86_64_IR_JIT_OK\n'
