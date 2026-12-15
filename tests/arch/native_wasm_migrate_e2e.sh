#!/bin/sh
# End-to-end CLI bidirectional live migration test for A3 (refactor/56-host-emit.md):
#   Leg 1: Native `vmia run --name counter ... /bin/counter.wasm` -> `vmia snapshot --exit counter mac.snap`
#   Leg 2: Node V8 `Vmia.decodeNativeWasmSnapshot(mac.snap)` -> advance 4 ticks -> `node.snap`
#   Leg 3: Native `vmia restore --root ... node.snap` -> resume to tick 14 & write `/out/done.txt`
#   Verifies unbroken ticks 0..14 with zero gaps/duplicates and exact VFS checksum output.
#
# Usage: sh tests/arch/native_wasm_migrate_e2e.sh /path/to/vmia
set -eu

if [ "$#" -lt 1 ]; then
    echo "usage: sh tests/arch/native_wasm_migrate_e2e.sh /path/to/vmia" >&2
    exit 2
fi
vmia=$1
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
node=${NODE:-$(command -v node 2>/dev/null || true)}
if ! command -v "$zig" >/dev/null 2>&1 || [ -z "$node" ]; then
    echo "native_wasm_migrate_e2e: skipped (zig or node not found)"
    exit 0
fi

out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
mkdir -p "$out/root/bin" "$out/root/out" "$out/home"
export VMIA_HOME="$out/home"

cat >"$out/counter.c" <<'EOF'
#include <stdint.h>
#include <stddef.h>

__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

enum {
    SYS_openat = 56, SYS_close = 57, SYS_write = 64, SYS_exit_group = 94, SYS_nanosleep = 101,
    AT_FDCWD = -100, O_WRONLY = 1, O_CREAT = 64, O_TRUNC = 512,
};

struct timespec64 { int64_t tv_sec; int64_t tv_nsec; };

static void write_str(int64_t fd, const char *s) {
    size_t n = 0; while (s[n]) ++n;
    vmia_syscall(SYS_write, fd, (int64_t)(uintptr_t)s, (int64_t)n, 0, 0, 0);
}

static void write_u64_hex(int64_t fd, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    char buf[16];
    for (int i = 15; i >= 0; --i) { buf[i] = hex[v & 0xfu]; v >>= 4; }
    vmia_syscall(SYS_write, fd, (int64_t)(uintptr_t)buf, 16, 0, 0, 0);
}

static void write_int(int64_t fd, int v) {
    char buf[16]; int p = 0;
    if (v == 0) buf[p++] = '0';
    else {
        char tmp[16]; int t = 0;
        while (v > 0) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
        while (t > 0) buf[p++] = tmp[--t];
    }
    vmia_syscall(SYS_write, fd, (int64_t)(uintptr_t)buf, p, 0, 0, 0);
}

__attribute__((export_name("_start")))
void _start(void) {
    uint64_t acc = 0x9e3779b97f4a7c15ULL;
    struct timespec64 ts = {0, 80000000};
    for (int i = 0; i < 15; ++i) {
        acc = (acc * 1315423911ULL) ^ (uint64_t)(i * 37 + 11);
        write_str(1, "tick ");
        write_int(1, i);
        write_str(1, "\n");
        vmia_syscall(SYS_nanosleep, (int64_t)(uintptr_t)&ts, 0, 0, 0, 0, 0);
    }
    int64_t fd = vmia_syscall(SYS_openat, AT_FDCWD, (int64_t)(uintptr_t)"/out/done.txt",
                              O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0);
    if (fd >= 0) {
        write_str(fd, "DONE=");
        write_u64_hex(fd, acc);
        write_str(fd, "\n");
        vmia_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
    }
    write_str(1, "DONE=");
    write_u64_hex(1, acc);
    write_str(1, "\n");
    vmia_syscall(SYS_exit_group, 0, 0, 0, 0, 0, 0);
}
EOF

"$zig" cc -target wasm32-freestanding -O2 -nostdlib -Wl,--no-entry -Wl,--export=_start \
    "$out/counter.c" -o "$out/root/bin/counter.wasm"
chmod +x "$out/root/bin/counter.wasm"

# Leg 1: Native vmia run -> live vmia snapshot --exit
"$vmia" run --name counter --root "$out/root" /bin/counter.wasm >"$out/leg1.out" 2>"$out/leg1.err" &
pid=$!
i=0
while [ "$i" -lt 80 ]; do
    if [ -f "$out/leg1.out" ] && [ "$(wc -l < "$out/leg1.out")" -ge 3 ]; then break; fi
    sleep 0.05
    i=$((i + 1))
done
"$vmia" snapshot --exit counter "$out/mac.snap"
wait "$pid"
head -c 8 "$out/mac.snap" | grep -qx "VMIAWASM"
printf '=== Leg 1 (native vmia run -> vmia snapshot --exit, %s bytes) ===\n' "$(wc -c < "$out/mac.snap" | tr -d ' ')"
cat "$out/leg1.out"

# Leg 2: Node V8 restore -> +4 ticks -> node.snap
VMIA_REPO="$repo" "$node" -e '
import fs from "node:fs";
import {pathToFileURL} from "node:url";
const repo = process.env.VMIA_REPO;
const {instrumentNativeWasm} = await import(pathToFileURL(`${repo}/runtime/embed/js/wasm_stream_instrument.mjs`).href);
const {Vmia} = await import(pathToFileURL(`${repo}/runtime/embed/js/vmia.mjs`).href);

const snap = Vmia.decodeNativeWasmSnapshot(fs.readFileSync(process.argv[1]));
const ir = instrumentNativeWasm(snap.rawBytes);
const ag = new WebAssembly.Global({value: "i32", mutable: true}, snap.asyncBase);
let mem = null, ticks = 0, paused = false, out = "";

const {instance} = await WebAssembly.instantiate(ir.bytes, {
  vmia: {
    __async_base: ag,
    syscall(nr, a0, a1, a2) {
      const n = Number(nr);
      if (n === 64 && Number(a0) === 1) {
        out += new TextDecoder().decode(new Uint8Array(mem.buffer, Number(a1), Number(a2)));
        return a2;
      }
      if (n === 101) {
        ticks++;
        if (ticks === 4) {
          const dv = new DataView(mem.buffer);
          dv.setInt32(snap.asyncBase + 0, 1, true);
          dv.setInt32(snap.asyncBase + 4, snap.asyncBase + 16, true);
          dv.setBigInt64(snap.asyncBase + 8, 0n, true);
          paused = true;
          return 0n;
        }
        return 0n;
      }
      return 0n;
    },
  },
});
mem = instance.exports.memory;
const need = (snap.memBytes - mem.buffer.byteLength) >>> 16;
if (need > 0) mem.grow(need);
const u = new Uint8Array(mem.buffer);
u.fill(0);
for (const {idx, data} of snap.pages) u.set(data, idx << 16);
new DataView(mem.buffer).setInt32(snap.asyncBase + 0, 2, true);
instance.exports._start();
if (!paused) throw new Error("Node leg did not pause");
fs.writeFileSync(process.argv[2], out);

const np = u.byteLength >>> 16;
const pages = [];
for (let i = 0; i < np; ++i) {
  const sl = u.subarray(i << 16, (i + 1) << 16);
  if (sl.some(b => b !== 0)) pages.push({idx: i, sl});
}
const enc = new Uint8Array(28 + snap.rawBytes.length + pages.length * (4 + 65536));
const dv = new DataView(enc.buffer);
enc.set([0x56, 0x4d, 0x49, 0x41, 0x57, 0x41, 0x53, 0x4d], 0);
dv.setUint32(8, 1, true);
dv.setUint32(12, snap.asyncBase >>> 0, true);
dv.setUint32(16, u.byteLength >>> 0, true);
dv.setUint32(20, snap.rawBytes.length >>> 0, true);
dv.setUint32(24, pages.length >>> 0, true);
let at = 28;
enc.set(snap.rawBytes, at); at += snap.rawBytes.length;
for (const {idx, sl} of pages) {
  dv.setUint32(at, idx >>> 0, true); at += 4;
  enc.set(sl, at); at += 65536;
}
fs.writeFileSync(process.argv[3], enc);
' "$out/mac.snap" "$out/leg2.out" "$out/node.snap"
printf '=== Leg 2 (Node V8 restore -> +4 ticks -> node.snap) ===\n'
cat "$out/leg2.out"

# Leg 3: Native vmia restore -> finish!
"$vmia" restore --root "$out/root" "$out/node.snap" >"$out/leg3.out" 2>"$out/leg3.err"
printf '=== Leg 3 (native vmia restore -> finish) ===\n'
cat "$out/leg3.out"

cat "$out/leg1.out" "$out/leg2.out" "$out/leg3.out" >"$out/all.out"
for k in $(seq 0 14); do
    test "$(grep -xc "tick $k" "$out/all.out")" = 1
done
done_line=$(cat "$out/root/out/done.txt")
printf 'VFS /out/done.txt: %s\n' "$done_line"
grep -qx "$done_line" "$out/leg3.out"

# Extra adversarial checks: live snapshot without --exit + second snapshot, snapshot-of-restored,
# WASI import rejection, malformed VMIAWASM rejection, and guest trap containment.
"$vmia" run --name live2 --root "$out/root" /bin/counter.wasm >"$out/live2.out" 2>"$out/live2.err" &
pid2=$!
i=0; while [ "$i" -lt 80 ] && [ "$(wc -l < "$out/live2.out" 2>/dev/null || echo 0)" -lt 2 ]; do sleep 0.05; i=$((i + 1)); done
"$vmia" snapshot live2 "$out/s_live1.snap"
before=$(wc -l < "$out/live2.out")
i=0; while [ "$i" -lt 80 ] && [ "$(wc -l < "$out/live2.out")" -lt $((before + 2)) ]; do sleep 0.05; i=$((i + 1)); done
"$vmia" snapshot --exit live2 "$out/s_live2.snap"
wait "$pid2"
"$vmia" restore --root "$out/root" "$out/s_live1.snap" | grep -qx "$done_line"
"$vmia" restore --root "$out/root" "$out/s_live2.snap" | grep -qx "$done_line"

# WASI import upfront rejection
cat >"$out/wasi.c" <<'EOF'
#include <stdint.h>
__attribute__((import_module("wasi_snapshot_preview1"), import_name("fd_write")))
extern int32_t fd_write(int32_t fd, int32_t iovs, int32_t len, int32_t nwritten);
__attribute__((export_name("_start")))
void _start(void) { fd_write(1, 0, 0, 0); }
EOF
"$zig" cc -target wasm32-freestanding -O2 -nostdlib -Wl,--no-entry -Wl,--export=_start "$out/wasi.c" -o "$out/root/bin/wasi.wasm"
chmod +x "$out/root/bin/wasi.wasm"
set +e
wasi_err=$("$vmia" run --root "$out/root" /bin/wasi.wasm 2>&1); wasi_rc=$?
set -e
test "$wasi_rc" = 125
printf '%s\n' "$wasi_err" | grep -q "unsupported import wasi_snapshot_preview1.fd_write"

# Truncated VMIAWASM rejection
printf 'VMIAWASM\x01\x00\x00\x00BAD' > "$out/bad.snap"
set +e
"$vmia" restore --root "$out/root" "$out/bad.snap" >/dev/null 2>&1; bad_rc=$?
set -e
test "$bad_rc" = 125

# Guest unreachable trap containment
cat >"$out/trap.c" <<'EOF'
__attribute__((export_name("_start")))
void _start(void) { __builtin_trap(); }
EOF
"$zig" cc -target wasm32-freestanding -O2 -nostdlib -Wl,--no-entry -Wl,--export=_start "$out/trap.c" -o "$out/root/bin/trap.wasm"
chmod +x "$out/root/bin/trap.wasm"
set +e
trap_err=$("$vmia" run --root "$out/root" /bin/trap.wasm 2>&1); trap_rc=$?
set -e
test "$trap_rc" = 125
printf '%s\n' "$trap_err" | grep -q "guest trapped"

printf 'NATIVE_WASM_MIGRATE_E2E_OK\n'
