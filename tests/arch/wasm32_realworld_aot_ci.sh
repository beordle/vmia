#!/bin/sh
# Permanent CI gate: real-world vendored C libraries (Mbed TLS AES-256 + ChaCha20 + Poly1305 +
# SHA-256 + Zstd decoder, 67 functions / ~407 KiB Wasm) packed into an ELFROOT3 rootfs.pack,
# batch-compiled with `wasm32_aot --pack` (nreloc=0), verified bit-exact against native `cc -O2`,
# and live-migrated mid-workload (bidirectional AArch64 AOT <-> x86-64 AOT when both run).
#
# Usage: sh tests/arch/wasm32_realworld_aot_ci.sh [OUT_DIR]
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$repo"
. runtime/tools/sources.sh

zig=${ZIG:-$(command -v zig 2>/dev/null || python3 -c 'import ziglang, os; print(os.path.join(os.path.dirname(ziglang.__file__), "zig"))' 2>/dev/null || true)}
if [ -z "$zig" ] || [ ! -x "$zig" ]; then
    printf 'wasm32_realworld_aot_ci: skipped (zig not found)\n'
    exit 0
fi

own_out=0
if [ "$#" -ge 1 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    own_out=1
    trap 'rm -rf "$out"' EXIT
fi

mkdir -p "$out/root/bin" "$out/inc" "$out/mbedcfg/mbedtls"

cat >"$out/inc/string.h" <<'EOF'
#pragma once
#include <stddef.h>
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
#define memcpy(d, s, n) __builtin_memcpy((d), (s), (n))
#define memmove(d, s, n) __builtin_memmove((d), (s), (n))
#define memset(d, c, n) __builtin_memset((d), (c), (n))
EOF
cat >"$out/inc/stdlib.h" <<'EOF'
#pragma once
#include <stddef.h>
void *malloc(size_t n);
void *calloc(size_t nm, size_t sz);
void free(void *p);
EOF
cat >"$out/inc/stdio.h" <<'EOF'
#pragma once
#include <stddef.h>
EOF
cat >"$out/inc/assert.h" <<'EOF'
#pragma once
#define assert(x) ((void)0)
EOF

cat >"$out/mbedcfg/mbedtls/mbedtls_config.h" <<'EOF'
#define MBEDTLS_AES_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
EOF

cat >"$out/rw_app.c" <<'EOF'
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#ifdef __wasm__
extern int64_t __vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2,
                              int64_t a3, int64_t a4, int64_t a5)
    __attribute__((import_module("vmia"), import_name("syscall")));

static uint8_t g_heap[4u << 20];
static size_t g_heap_pos = 0;
void *malloc(size_t n) {
    n = (n + 15u) & ~(size_t)15u;
    if (g_heap_pos + n > sizeof(g_heap)) return NULL;
    void *p = g_heap + g_heap_pos;
    g_heap_pos += n;
    return p;
}
void *calloc(size_t nm, size_t sz) {
    size_t tot = nm * sz;
    void *p = malloc(tot);
    if (p) memset(p, 0, tot);
    return p;
}
void free(void *p) { (void)p; }
#undef memcpy
#undef memmove
#undef memset
void *memcpy(void *d, const void *s, size_t n) { uint8_t *a = d; const uint8_t *b = s; for (size_t i = 0; i < n; ++i) a[i] = b[i]; return d; }
void *memmove(void *d, const void *s, size_t n) { uint8_t *a = d; const uint8_t *b = s; if (a < b) for (size_t i = 0; i < n; ++i) a[i] = b[i]; else for (size_t i = n; i--;) a[i] = b[i]; return d; }
void *memset(void *d, int c, size_t n) { uint8_t *a = d; for (size_t i = 0; i < n; ++i) a[i] = (uint8_t)c; return d; }
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; ++i) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) ++n; return n; }
static void write_str(const char *s, size_t n) { (void)__vmia_syscall(64, 1, (int64_t)(uintptr_t)s, (int64_t)n, 0, 0, 0); }
static void exit_ok(void) { (void)__vmia_syscall(94, 0, 0, 0, 0, 0, 0); }
#else
#include <stdio.h>
static void write_str(const char *s, size_t n) { fwrite(s, 1, n, stdout); fflush(stdout); }
static void exit_ok(void) {}
#endif

#include "mbedtls/aes.h"
#include "mbedtls/chacha20.h"
#include "mbedtls/poly1305.h"
#include "mbedtls/sha256.h"
#include "zstd.h"

/* Valid RFC 8878 Zstd frame (raw block: "VMIA-ZSTD-REALWORLD-AOT-OK!") */
static const uint8_t g_zstd_frame[] = {
    0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x1b, 0xd9, 0x00, 0x00,
    'V','M','I','A','-','Z','S','T','D','-','R','E','A','L','W','O','R','L','D','-','A','O','T','-','O','K','!'
};

static void emit_hex64(const char *tag, uint64_t v) {
    char buf[32];
    int p = 0;
    while (tag[p]) { buf[p] = tag[p]; p++; }
    const char *h = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) buf[p++] = h[(v >> ((15 - i) * 4)) & 0xfu];
    buf[p++] = '\n';
    write_str(buf, (size_t)p);
}

static uint64_t fnv_bytes(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= UINT64_C(1099511628211); }
    return h;
}

static uint8_t g_buf[4096];
static uint8_t g_out[4096];

static void run_workload(int rounds) {
    uint8_t key[32], nonce[12], digest[32], mac[16];
    for (int i = 0; i < 32; ++i) key[i] = (uint8_t)(i * 7 + 3);
    for (int i = 0; i < 12; ++i) nonce[i] = (uint8_t)(i * 13 + 1);
    for (size_t i = 0; i < sizeof(g_buf); ++i) g_buf[i] = (uint8_t)((i * 31 + 17) & 0xff);

    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, 256);
    ZSTD_DCtx *dctx = ZSTD_createDCtx();

    uint64_t acc = UINT64_C(14695981039346656037);
    int half = rounds / 2;
    for (int r = 0; r < rounds; ++r) {
        for (size_t off = 0; off < sizeof(g_buf); off += 16)
            mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, g_buf + off, g_out + off);
        mbedtls_chacha20_crypt(key, nonce, (uint32_t)r, sizeof(g_out), g_out, g_buf);
        mbedtls_poly1305_mac(key, g_buf, sizeof(g_buf), mac);
        mbedtls_sha256_context sha;
        mbedtls_sha256_init(&sha);
        mbedtls_sha256_starts(&sha, 0);
        mbedtls_sha256_update(&sha, g_buf, sizeof(g_buf));
        mbedtls_sha256_update(&sha, mac, 16);
        mbedtls_sha256_finish(&sha, digest);
        mbedtls_sha256_free(&sha);
        acc = fnv_bytes(acc, digest, 32);

        uint8_t zbuf[64];
        size_t zrc = ZSTD_decompressDCtx(dctx, zbuf, sizeof(zbuf), g_zstd_frame, sizeof(g_zstd_frame));
        if (!ZSTD_isError(zrc)) acc = fnv_bytes(acc, zbuf, zrc);
        else acc ^= UINT64_C(0xbad00000) ^ (uint32_t)r;

        if (r + 1 == half) emit_hex64("P1:", acc);
    }
    ZSTD_freeDCtx(dctx);
    mbedtls_aes_free(&aes);
    emit_hex64("P2:", acc);
}

#ifdef __wasm__
void _start(void) { run_workload(60); exit_ok(); }
#else
int main(void) { run_workload(60); return 0; }
#endif
EOF

cat >"$out/rw_runner.c" <<'EOF'
#include "engine/wasm32/wasm32_vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern const Wasm32AotBundle rw_bundle_aot_bundle;

typedef struct {
    const char *snap_out;
    int writes;
    int snap_taken;
} Ctx;

static uint8_t *mem_reserve_cb(void *c, size_t *out_rsv) {
    (void)c;
    size_t sz = (size_t)8ULL << 30;
    void *p = mmap(NULL, sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    *out_rsv = sz;
    return (uint8_t *)p;
}
static int mem_commit_cb(void *c, uint8_t *base, size_t old_b, size_t new_b) {
    (void)c;
    return new_b <= old_b ? 0 : mprotect(base + old_b, new_b - old_b, PROT_READ | PROT_WRITE);
}
static void mem_release_cb(void *c, uint8_t *base, size_t rsv) {
    (void)c;
    if (base && rsv) munmap(base, rsv);
}
static int jit_guarded_cb(void *c, int (*fn)(void *), void *arg, uint8_t *m, size_t r) {
    (void)c; (void)m; (void)r;
    return fn(arg);
}
static int64_t sys_cb(void *c, Wasm32Vm *vm, int64_t nr, int64_t a0, int64_t a1, int64_t a2,
                      int64_t a3, int64_t a4, int64_t a5, int *exited, int *ecode) {
    Ctx *g = (Ctx *)c; (void)a3; (void)a4; (void)a5;
    size_t mb = 0; uint8_t *mem = wasm32_vm_memory(vm, &mb);
    if (nr == 64) { if (a0 == 1 && a2 > 0) g->writes++; return write((int)a0, mem + a1, (size_t)a2); }
    if (nr == 93 || nr == 94) { *exited = 1; *ecode = (int)(a0 & 0xff); return 0; }
    return -38;
}
static int chk_snap(void *c, int *exit_after) {
    Ctx *g = (Ctx *)c;
    if (g->snap_out && !g->snap_taken && g->writes >= 1) { g->snap_taken = 1; *exit_after = 1; return 1; }
    return 0;
}
static void on_snap(void *c, const uint8_t *b, size_t n) {
    Ctx *g = (Ctx *)c;
    FILE *f = fopen(g->snap_out, "wb");
    if (f) { fwrite(b, 1, n, f); fclose(f); }
}
static uint8_t *rd_all(const char *p, size_t *out_sz) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); size_t sz = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = (uint8_t *)malloc(sz ? sz : 1);
    if (b && sz) (void)fread(b, 1, sz, f);
    fclose(f);
    *out_sz = sz;
    return b;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const char *mode = argv[1];
    Ctx ctx = {0};
    if (strcmp(mode, "snap") == 0 && argc >= 3) ctx.snap_out = argv[2];
    Wasm32HostOps ops = {
        .ctx = &ctx, .syscall = sys_cb,
        .mem_reserve = mem_reserve_cb, .mem_commit = mem_commit_cb,
        .mem_release = mem_release_cb, .jit_call_guarded = jit_guarded_cb,
        .check_snapshot = ctx.snap_out ? chk_snap : NULL,
        .on_snapshot = ctx.snap_out ? on_snap : NULL,
    };
    Wasm32Vm *vm = wasm32_vm_create(&ops);
    if (wasm32_vm_register_aot_bundle(vm, &rw_bundle_aot_bundle) != 0) return 3;
    wasm32_vm_set_main_path(vm, "/bin/realworld.wasm");
    char err[256] = {0};
    int rc;
    if (strcmp(mode, "restore") == 0 && argc >= 3) {
        size_t sz = 0;
        uint8_t *buf = rd_all(argv[2], &sz);
        if (!buf) return 2;
        rc = wasm32_vm_restore_and_run(vm, buf, sz, err, sizeof(err));
        free(buf);
    } else {
        rc = wasm32_vm_run(vm, NULL, 0, 1, err, sizeof(err));
    }
    if (err[0]) fprintf(stderr, "[RW-AOT-ERR] %s\n", err);
    wasm32_vm_destroy(vm);
    return rc;
}
EOF

mbed_flags="-I $out/mbedcfg -I runtime/third_party/mbedtls/include -I runtime/third_party/mbedtls/library -I runtime/third_party/zstd/lib"
mbed_srcs=$(runtime_sources runtime wasm32-realworld-guest)

# 1. Native cc -O2 reference
# shellcheck disable=SC2086
cc -O2 $mbed_flags "$out/rw_app.c" $mbed_srcs -o "$out/rw_native"
nat_ref=$("$out/rw_native" | tr '\n' ' ')
nat_p1=$(printf '%s\n' "$nat_ref" | awk '{print $1}')
nat_p2=$(printf '%s\n' "$nat_ref" | awk '{print $2}')

# 2. Build Wasm32 binary & ELFROOT3 pack (or dir if python3 absent)
# shellcheck disable=SC2086
"$zig" cc -target wasm32-freestanding -O2 -nostdlib -I "$out/inc" $mbed_flags \
    -Wl,--entry=_start -Wl,--export=_start \
    "$out/rw_app.c" $mbed_srcs -o "$out/root/bin/realworld.wasm"

aot_srcs=$(runtime_sources runtime wasm32-aot-tool)
# shellcheck disable=SC2086
cc -std=c11 -O2 -I runtime $aot_srcs -lm -o "$out/wasm32_aot"

if command -v python3 >/dev/null 2>&1; then
    python3 runtime/tools/pack_rootfs.py "$out/root" "$out/root.pack"
    pack_flag="--pack"
    pack_arg="$out/root.pack"
else
    pack_flag="--rootfs"
    pack_arg="$out/root"
fi

host_os=$(uname -s)
host_arch=$(uname -m)
run_a64=0
run_x64=0
x64_cc_flags=""
x64_runner=""
case "$host_arch" in
    arm64|aarch64)
        run_a64=1
        if [ "$host_os" = "Darwin" ] && arch -x86_64 /usr/bin/true 2>/dev/null; then
            run_x64=1
            x64_cc_flags="-arch x86_64"
            x64_runner="arch -x86_64"
        fi
        ;;
    x86_64|amd64)
        run_x64=1
        ;;
esac

ew32=$(runtime_sources runtime engine-wasm32-core)
if [ "$run_a64" = 1 ]; then
    "$out/wasm32_aot" --arch aarch64 --guard-pages "$pack_flag" "$pack_arg" "$out/rw_a64.S" rw_bundle
    cc -c "$out/rw_a64.S" -o "$out/rw_a64.o"
    if command -v otool >/dev/null 2>&1; then
        otool -l "$out/rw_a64.o" | grep -A 8 "sectname __text" | grep -q "nreloc 0"
    elif command -v readelf >/dev/null 2>&1; then
        ! readelf -r "$out/rw_a64.o" | grep -q "Relocation section '.rela.text'"
    fi
    w32_a64=$(runtime_sources runtime wasm32-jit-aarch64)
    # shellcheck disable=SC2086
    cc -std=c11 -D_GNU_SOURCE -O2 -I runtime "$out/rw_runner.c" "$out/rw_a64.o" $ew32 $w32_a64 -lm -o "$out/rw_a64"
    a64_out=$("$out/rw_a64" run | tr '\n' ' ')
    test "$a64_out" = "$nat_ref"
    printf '  Real-world AArch64 Zero-JIT AOT (Mbed TLS + Zstd, nreloc=0): EXACT MATCH (%s)\n' "$a64_out"
fi

if [ "$run_x64" = 1 ]; then
    "$out/wasm32_aot" --arch x86_64 --guard-pages "$pack_flag" "$pack_arg" "$out/rw_x64.S" rw_bundle
    # shellcheck disable=SC2086
    cc $x64_cc_flags -c "$out/rw_x64.S" -o "$out/rw_x64.o"
    if command -v otool >/dev/null 2>&1; then
        otool -l "$out/rw_x64.o" | grep -A 8 "sectname __text" | grep -q "nreloc 0"
    elif command -v readelf >/dev/null 2>&1; then
        ! readelf -r "$out/rw_x64.o" | grep -q "Relocation section '.rela.text'"
    fi
    w32_x64=$(runtime_sources runtime wasm32-jit-x86_64)
    # shellcheck disable=SC2086
    cc $x64_cc_flags -std=c11 -D_GNU_SOURCE -O2 -I runtime "$out/rw_runner.c" "$out/rw_x64.o" $ew32 $w32_x64 -lm -o "$out/rw_x64"
    # shellcheck disable=SC2086
    x64_out=$($x64_runner "$out/rw_x64" run | tr '\n' ' ')
    test "$x64_out" = "$nat_ref"
    printf '  Real-world x86-64  Zero-JIT AOT (Mbed TLS + Zstd, nreloc=0): EXACT MATCH (%s)\n' "$x64_out"
fi

if [ "$run_a64" = 1 ] && [ "$run_x64" = 1 ]; then
    p1=$("$out/rw_a64" snap "$out/fwd.snap")
    # shellcheck disable=SC2086
    p2=$($x64_runner "$out/rw_x64" restore "$out/fwd.snap")
    test "$p1" = "$nat_p1" && test "$p2" = "$nat_p2"
    # shellcheck disable=SC2086
    q1=$($x64_runner "$out/rw_x64" snap "$out/rev.snap")
    q2=$("$out/rw_a64" restore "$out/rev.snap")
    test "$q1" = "$nat_p1" && test "$q2" = "$nat_p2"
    printf '  Real-world bidirectional AArch64 AOT <-> x86-64 AOT live migration: EXACT MATCH (%s %s)\n' "$nat_p1" "$nat_p2"
elif [ "$run_a64" = 1 ]; then
    p1=$("$out/rw_a64" snap "$out/self.snap")
    p2=$("$out/rw_a64" restore "$out/self.snap")
    test "$p1" = "$nat_p1" && test "$p2" = "$nat_p2"
    printf '  Real-world AArch64 AOT self live migration: EXACT MATCH (%s %s)\n' "$nat_p1" "$nat_p2"
elif [ "$run_x64" = 1 ]; then
    # shellcheck disable=SC2086
    p1=$($x64_runner "$out/rw_x64" snap "$out/self.snap")
    # shellcheck disable=SC2086
    p2=$($x64_runner "$out/rw_x64" restore "$out/self.snap")
    test "$p1" = "$nat_p1" && test "$p2" = "$nat_p2"
    printf '  Real-world x86-64 AOT self live migration: EXACT MATCH (%s %s)\n' "$nat_p1" "$nat_p2"
fi

if [ "$own_out" = 1 ]; then rm -rf "$out"; fi
printf 'WASM32_REALWORLD_AOT_CI_OK\n'
