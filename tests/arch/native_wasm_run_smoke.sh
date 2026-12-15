#!/bin/sh
# End-to-end smoke test for A2 (refactor/56-host-emit.md):
#   Runs a real 359 KB upstream Facebook Zstandard .wasm guest directly via `vmia run --root ...`
#   using VMIA's pure-C native WASM JIT + zero-copy core/ Linux syscalls (openat/read/write/close/uname/getpid/exit_group).
#
# Usage: sh tests/arch/native_wasm_run_smoke.sh /path/to/vmia
set -eu

if [ "$#" -lt 1 ]; then
    echo "usage: sh tests/arch/native_wasm_run_smoke.sh /path/to/vmia" >&2
    exit 2
fi
vmia=$1
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
if ! command -v "$zig" >/dev/null 2>&1; then
    echo "native_wasm_run_smoke: skipped (zig not found)"
    exit 0
fi

out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir -p "$out/root/bin" "$out/root/data" "$out/root/out" "$out/inc"

cat >"$out/inc/string.h" <<'EOF'
#pragma once
#include <stddef.h>
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
EOF
cat >"$out/inc/stdlib.h" <<'EOF'
#pragma once
#include <stddef.h>
void *malloc(size_t);
void *calloc(size_t, size_t);
void free(void *);
EOF

python3 -c '
import sys
payload = b"HELLO_FROM_VMIA_NATIVE_WASM_JIT!\n"
bh = (len(payload) << 3) | 1
frame = bytes([0x28, 0xb5, 0x2f, 0xfd, 0x20, len(payload), bh & 0xff, (bh >> 8) & 0xff, (bh >> 16) & 0xff]) + payload
open(sys.argv[1], "wb").write(frame)
' "$out/root/data/input.zst"

cat >"$out/zstd_app.c" <<'EOF'
#include <stdint.h>
#include <stddef.h>

static uint8_t g_heap[262144];
static size_t g_heap_off = 0;

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = dst; const uint8_t *s = src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = dst; const uint8_t *s = src;
    if (d < s) { for (size_t i = 0; i < n; ++i) d[i] = s[i]; }
    else { for (size_t i = n; i > 0; --i) d[i - 1] = s[i - 1]; }
    return dst;
}
void *memset(void *dst, int c, size_t n) {
    uint8_t *d = dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)c;
    return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}
void *malloc(size_t n) {
    size_t a = (n + 15) & ~(size_t)15;
    if (g_heap_off + a > sizeof(g_heap)) return NULL;
    void *p = g_heap + g_heap_off; g_heap_off += a; return p;
}
void *calloc(size_t nm, size_t sz) {
    void *p = malloc(nm * sz);
    if (p) memset(p, 0, nm * sz);
    return p;
}
void free(void *p) { (void)p; }

#include "runtime/third_party/zstd/zstd_decoder.c"

__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

enum {
    SYS_openat = 56, SYS_close = 57, SYS_read = 63, SYS_write = 64,
    SYS_exit_group = 94, SYS_uname = 160, SYS_getpid = 172,
    AT_FDCWD = -100, O_RDONLY = 0, O_WRONLY = 1, O_CREAT = 64, O_TRUNC = 512,
};

static uint8_t g_in[256];
static uint8_t g_out[256];
static char g_uts[390];
static size_t cstrlen(const char *s) { size_t n = 0; while (s[n]) ++n; return n; }

__attribute__((export_name("_start")))
void _start(void) {
    int64_t fd = vmia_syscall(SYS_openat, AT_FDCWD, (int64_t)(uintptr_t)"/data/input.zst", O_RDONLY, 0, 0, 0);
    if (fd < 0) vmia_syscall(SYS_exit_group, 10, 0, 0, 0, 0, 0);
    int64_t nread = vmia_syscall(SYS_read, fd, (int64_t)(uintptr_t)g_in, sizeof(g_in), 0, 0, 0);
    vmia_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
    if (nread <= 0) vmia_syscall(SYS_exit_group, 11, 0, 0, 0, 0, 0);

    size_t dec = ZSTD_decompress(g_out, sizeof(g_out), g_in, (size_t)nread);
    if (ZSTD_isError(dec)) vmia_syscall(SYS_exit_group, 12, 0, 0, 0, 0, 0);

    int64_t ofd = vmia_syscall(SYS_openat, AT_FDCWD, (int64_t)(uintptr_t)"/out/result.txt",
                               O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0);
    if (ofd < 0) vmia_syscall(SYS_exit_group, 13, 0, 0, 0, 0, 0);
    vmia_syscall(SYS_write, ofd, (int64_t)(uintptr_t)g_out, (int64_t)dec, 0, 0, 0);
    vmia_syscall(SYS_close, ofd, 0, 0, 0, 0, 0);

    vmia_syscall(SYS_uname, (int64_t)(uintptr_t)g_uts, 0, 0, 0, 0, 0);
    int64_t pid = vmia_syscall(SYS_getpid, 0, 0, 0, 0, 0, 0);
    if (pid <= 0) vmia_syscall(SYS_exit_group, 14, 0, 0, 0, 0, 0);

    vmia_syscall(SYS_write, 1, (int64_t)(uintptr_t)"SYS=", 4, 0, 0, 0);
    vmia_syscall(SYS_write, 1, (int64_t)(uintptr_t)g_uts, (int64_t)cstrlen(g_uts), 0, 0, 0);
    vmia_syscall(SYS_write, 1, (int64_t)(uintptr_t)"\n", 1, 0, 0, 0);
    vmia_syscall(SYS_write, 1, (int64_t)(uintptr_t)g_out, (int64_t)dec, 0, 0, 0);
    vmia_syscall(SYS_exit_group, 42, 0, 0, 0, 0, 0);
}
EOF

"$zig" cc -target wasm32-freestanding -O2 -nostdlib -Wl,--no-entry -Wl,--export=_start \
    -I "$out/inc" -I "$repo" "$out/zstd_app.c" -o "$out/root/bin/zstd_app.wasm"
chmod +x "$out/root/bin/zstd_app.wasm"

set +e
stdout_out=$("$vmia" run --root "$out/root" /bin/zstd_app.wasm 2>&1)
rc=$?
set -e

test "$rc" = 42
printf '%s\n' "$stdout_out" | grep -qx "SYS=Linux"
printf '%s\n' "$stdout_out" | grep -qx "HELLO_FROM_VMIA_NATIVE_WASM_JIT!"
grep -qx "HELLO_FROM_VMIA_NATIVE_WASM_JIT!" "$out/root/out/result.txt"
printf 'NATIVE_WASM_RUN_SMOKE_OK\n'
