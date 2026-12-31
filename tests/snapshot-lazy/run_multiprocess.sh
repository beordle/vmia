#!/bin/sh
# Unified multi-process SNAPSHOT_SESSION regression suite (core + Wasm + Darwin Rosetta):
#   1. Wasm MP1: sh (wait4) + sleep 4 (nanosleep) --lazy restore + remaining timeout preservation
#   2. Wasm MP2: 4-process pipe pipeline --lazy restore (KERNEL_SNAPSHOT_FILE_PIPE)
#   3. Wasm MP3: interactive -t PTY shell with foreground child --lazy restore (KERNEL_SNAPSHOT_FILE_PTY)
#   4. Rosetta MP4 (macOS only): Rosetta 2 OS processes -> Rosetta 2 OS processes (--lazy)
#   5. Cross-host MP5 (macOS only): Rosetta 2 OS processes -> Wasm 2 in-proc guests (--lazy)
#   6. Cross-host MP6 (macOS only): Wasm 2 in-proc guests (PID 1+2) -> Rosetta 2 OS processes (--lazy)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
OUT="${1:-/tmp/vmia-mp-test}"
mkdir -p "$OUT"

ALPINE_DIR="${VMIA_TEST_ROOTFS:-/tmp/vmia-web-demo/alpine}"
PACK="${VMIA_TEST_PACK:-/tmp/vmia-web-demo/web/rootfs.pack}"
WASM_BIN="${VMIA_WASM_BIN:-$OUT/wasm/vmia.wasm}"
ROSETTA_BIN="${VMIA_ROSETTA_BIN:-$OUT/rosetta/vmia}"

if [ ! -d "$ALPINE_DIR" ] || [ ! -f "$PACK" ]; then
    echo "tests/snapshot-lazy/run_multiprocess.sh: SKIP (need VMIA_TEST_ROOTFS and rootfs.pack)" >&2
    exit 0
fi

if [ ! -f "$WASM_BIN" ]; then
    ZIG="${ZIG:-$HOME/.local/bin/zig}" VMIA_OBJECT_CACHE=off \
        sh "$REPO/runtime/tools/build_wasm.sh" "$OUT/wasm" >/dev/null
fi

node --input-type=module - "$REPO" "$WASM_BIN" "$PACK" "$OUT/mp-wasm.snap" <<'EOF'
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [repo, wasmPath, packPath, wasmSnapOut] = process.argv.slice(2);
const { Vmia } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/vmia.mjs")).href);

const wasmMod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const pack = fs.readFileSync(packPath);
const enc = new TextEncoder();

function wireSnap(v, snap) {
  v.snapshotSource(snap.length, (off, len, dst) => {
    const o = Number(off);
    if (o + len > snap.length) return -5;
    dst.set(snap.subarray(o, o + len));
    return 0;
  });
}

// 1. Wasm MP1: sh (wait4) + sleep 4 (nanosleep) + remaining timeout preservation
{
  let out1 = "";
  const v1 = await Vmia.load(wasmMod, { stdout: (b) => { out1 += new TextDecoder().decode(b); } });
  v1.image("alpine", pack);
  v1.run(["run", "--root", "alpine", "/bin/busybox", "sh", "-c", "echo START; /bin/busybox sleep 4; echo WASM_MP_DONE"]);
  const t0 = Date.now();
  while (!out1.includes("START") && Date.now() - t0 < 5000) await new Promise(r => setTimeout(r, 50));
  await new Promise(r => setTimeout(r, 2000));
  const snap = v1.snapshot();
  if (!snap || snap.length < 1000) throw new Error("MP1 snapshot failed");
  fs.writeFileSync(wasmSnapOut, snap);

  let out2 = "";
  const v2 = await Vmia.load(wasmMod, { stdout: (b) => { out2 += new TextDecoder().decode(b); } });
  v2.image("alpine", pack);
  wireSnap(v2, snap);
  const tr0 = Date.now();
  const rc2 = await v2.run(["restore", "--lazy", "--root", "alpine", "--remap", "/", "/snap"]);
  const elapsed = Date.now() - tr0;
  if (rc2 !== 0 || !out2.includes("WASM_MP_DONE") || elapsed > 3200) {
    throw new Error(`MP1 failed: rc=${rc2} elapsed=${elapsed}ms out=${JSON.stringify(out2)}`);
  }
  console.log(`MP1 (wasm sh+sleep4 --lazy): PASS (${elapsed}ms remaining, snap=${snap.length}B)`);
}

// 2. Wasm MP2: 4-process pipe pipeline
{
  let out1 = "";
  const v1 = await Vmia.load(wasmMod, { stdout: (b) => { out1 += new TextDecoder().decode(b); } });
  v1.image("alpine", pack);
  const cmd = "(echo msg1; /bin/busybox sleep 2; echo msg2) | (read a; echo GOT_A=$a; read b; echo GOT_B=$b)";
  v1.run(["run", "--root", "alpine", "/bin/busybox", "sh", "-c", cmd]);
  const t0 = Date.now();
  while (!out1.includes("GOT_A=msg1") && Date.now() - t0 < 5000) await new Promise(r => setTimeout(r, 50));
  await new Promise(r => setTimeout(r, 500));
  const snap = v1.snapshot();
  if (!snap || snap.length < 1000) throw new Error("MP2 snapshot failed");

  let out2 = "";
  const v2 = await Vmia.load(wasmMod, { stdout: (b) => { out2 += new TextDecoder().decode(b); } });
  v2.image("alpine", pack);
  wireSnap(v2, snap);
  const rc2 = await v2.run(["restore", "--lazy", "--root", "alpine", "--remap", "/", "/snap"]);
  if (rc2 !== 0 || !out2.includes("GOT_B=msg2")) {
    throw new Error(`MP2 failed: rc=${rc2} out=${JSON.stringify(out2)}`);
  }
  console.log(`MP2 (wasm 4-proc pipe --lazy): PASS (snap=${snap.length}B)`);
}

// 3. Wasm MP3: interactive -t PTY shell with running foreground child
{
  let out1 = "";
  const v1 = await Vmia.load(wasmMod, { stdout: (b) => { out1 += new TextDecoder().decode(b); } });
  v1.image("alpine", pack);
  v1.run(["run", "--root", "alpine", "/bin/busybox", "sh"], { terminal: { cols: 80, rows: 24 } });
  await new Promise(r => setTimeout(r, 700));
  v1.input(enc.encode("TAG=mp-pty-ok; echo FG_START; /bin/busybox sleep 2; echo FG_DONE\r"));
  const t0 = Date.now();
  while (!out1.includes("FG_START") && Date.now() - t0 < 5000) await new Promise(r => setTimeout(r, 50));
  await new Promise(r => setTimeout(r, 700));
  const snap = v1.snapshot();
  if (!snap || snap.length < 1000) throw new Error("MP3 snapshot failed");

  let out2 = "";
  const v2 = await Vmia.load(wasmMod, { stdout: (b) => { out2 += new TextDecoder().decode(b); } });
  v2.image("alpine", pack);
  wireSnap(v2, snap);
  const p2 = v2.run(["restore", "--lazy", "--root", "alpine", "--remap", "/", "/snap"], { terminal: { cols: 80, rows: 24 } });
  const t1 = Date.now();
  while (!out2.includes("FG_DONE") && Date.now() - t1 < 5000) await new Promise(r => setTimeout(r, 50));
  v2.input(enc.encode("echo AFTER=$TAG; tty; exit\r"));
  const rc2 = await p2;
  if (rc2 !== 0 || !out2.includes("FG_DONE") || !out2.includes("AFTER=mp-pty-ok") || !out2.includes("/dev/pts/0")) {
    throw new Error(`MP3 failed: rc=${rc2} out=${JSON.stringify(out2)}`);
  }
  console.log(`MP3 (wasm -t PTY fg child --lazy): PASS (snap=${snap.length}B)`);
}
process.exit(0);
EOF

if [ "$(uname -s)" != "Darwin" ]; then
    echo "MP4-MP6 (Rosetta): SKIP (not macOS)"
    exit 0
fi

if [ ! -x "$ROSETTA_BIN" ]; then
    VMIA_OBJECT_CACHE=off sh "$REPO/runtime/tools/build_macos_rosetta.sh" "$OUT/rosetta" >/dev/null
fi

export VMIA_HOME="$OUT/vmia-home"
rm -rf "$VMIA_HOME" "$OUT/mp-rosetta.snap" "$OUT/mp-ros-out.txt"
mkdir -p "$VMIA_HOME"

# 4. Rosetta MP4: Rosetta 2 OS processes -> Rosetta 2 OS processes (--lazy)
"$ROSETTA_BIN" run --cpu x86-64-v2 --name mp-reg --root "$ALPINE_DIR" \
    /bin/busybox sh -c 'echo START; /bin/busybox sleep 4; echo ROSETTA_MP_DONE' > "$OUT/mp-ros-out.txt" &
RPID=$!
for _ in $(seq 1 50); do grep -q START "$OUT/mp-ros-out.txt" 2>/dev/null && break; sleep 0.1; done
sleep 1.2
"$ROSETTA_BIN" snapshot --exit mp-reg "$OUT/mp-rosetta.snap"
wait "$RPID" || true

OUT_MP4=$("$ROSETTA_BIN" restore --lazy --remap / --remap /tmp --root "$ALPINE_DIR" "$OUT/mp-rosetta.snap")
echo "$OUT_MP4" | grep -q "ROSETTA_MP_DONE"
echo "MP4 (rosetta 2-proc -> rosetta 2-proc --lazy): PASS"

# 5. Cross-host MP5: Rosetta 2 OS processes -> Wasm 2 in-proc guests (--lazy)
node --input-type=module - "$REPO" "$WASM_BIN" "$PACK" "$OUT/mp-rosetta.snap" <<'EOF'
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [repo, wasmPath, packPath, snapPath] = process.argv.slice(2);
const { Vmia } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/vmia.mjs")).href);
const wasmMod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const pack = fs.readFileSync(packPath);
const snap = fs.readFileSync(snapPath);

let out = "";
const v = await Vmia.load(wasmMod, { stdout: (b) => { out += new TextDecoder().decode(b); } });
v.image("alpine", pack);
v.snapshotSource(snap.length, (off, len, dst) => {
  const o = Number(off);
  if (o + len > snap.length) return -5;
  dst.set(snap.subarray(o, o + len));
  return 0;
});
const rc = await v.run(["restore", "--lazy", "--root", "alpine", "--remap", "/", "--remap", "/tmp", "/snap"]);
if (rc !== 0 || !out.includes("ROSETTA_MP_DONE")) {
  throw new Error(`MP5 failed: rc=${rc} out=${JSON.stringify(out)}`);
}
console.log("MP5 (rosetta 2-proc -> wasm 2-proc --lazy): PASS");
process.exit(0);
EOF

# 6. Cross-host MP6: Wasm 2 in-proc guests (PID 1+2) -> Rosetta 2 OS processes (--lazy)
OUT_MP6=$("$ROSETTA_BIN" restore --lazy --remap / --remap /tmp --root "$ALPINE_DIR" "$OUT/mp-wasm.snap")
echo "$OUT_MP6" | grep -q "WASM_MP_DONE"
echo "MP6 (wasm 2-proc -> rosetta 2-proc --lazy): PASS"

# 7. Cross-host MP7: Rosetta on ELFROOT3 rootfs.pack -> Wasm on SAME rootfs.pack (--lazy, zero --remap /)
rm -f "$OUT/mp-pack.snap" "$OUT/mp-pack.log"
"$ROSETTA_BIN" run --cpu x86-64-v2 --name mp7pack --root "$PACK" /bin/sh -c '
  echo "from-pack" > /etc/mp7-marker
  (sleep 1; cat /etc/mp7-marker; echo PACK_CHILD_OK) &
  echo MP7_READY
  wait
  echo PACK_PARENT_DONE
' >"$OUT/mp-pack.log" 2>&1 &
MP7_PID=$!
for _ in $(seq 1 60); do
  grep -q "MP7_READY" "$OUT/mp-pack.log" 2>/dev/null && break
  sleep 0.1
done
sleep 0.2
"$ROSETTA_BIN" snapshot --exit mp7pack "$OUT/mp-pack.snap"
wait "$MP7_PID" || true
python3 -c '
import struct, sys
data = open(sys.argv[1], "rb").read()
def sections(at, end):
    assert data[at:at + 8] == b"VMIASNAP"
    at += 16
    while at < end:
        kind, _, size = struct.unpack_from("<IIQ", data, at)
        yield kind, at + 16, at + 16 + size
        at += 16 + size
session = list(sections(0, len(data)))
members = [[kind for kind, _, _ in sections(at + 4, end)] for kind, at, end in session if kind == 16]
assert len(members) >= 2 and all(26 in kinds for kinds in members), "a process without SNAPSHOT_COLD_PAGES"
assert [kind for kind, _, _ in session][-2:] == [35, 0], "no SNAPSHOT_POOL at the end of the session"
' "$OUT/mp-pack.snap"
node --input-type=module - "$REPO" "$WASM_BIN" "$PACK" "$OUT/mp-pack.snap" <<'EOF'
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [repo, wasmPath, packPath, snapPath] = process.argv.slice(2);
const { Vmia } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/vmia.mjs")).href);
const wasmMod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const pack = fs.readFileSync(packPath);
const snap = fs.readFileSync(snapPath);
let out = "";
const v = await Vmia.load(wasmMod, { stdout: (b) => { out += new TextDecoder().decode(b); } });
v.image("alpine", pack);
v.snapshotSource(snap.length, (off, len, dst) => {
  const o = Number(off);
  if (o + len > snap.length) return -5;
  dst.set(snap.subarray(o, o + len));
  return 0;
});
const rc = await v.run(["restore", "--lazy", "--root", "alpine", "--remap", "/tmp", "/snap"]);
if (rc !== 0 || !out.includes("from-pack") || !out.includes("PACK_CHILD_OK") || !out.includes("PACK_PARENT_DONE")) {
  throw new Error(`MP7 failed: rc=${rc} out=${JSON.stringify(out)}`);
}
console.log("MP7 (rosetta ELFROOT3 pack -> wasm ELFROOT3 pack --lazy, zero --remap /): PASS");
process.exit(0);
EOF

# 8. macOS AArch64 MP8 (optional when arm64 worker + arm64 pack are present):
#    Default PIE (no --debug window) + --debug window in-process multi-process snapshot & --lazy restore
ARM64_BIN="${VMIA_ARM64_BIN:-$OUT/arm64/vmia}"
ARM64_PACK="${VMIA_TEST_ARM64_PACK:-/tmp/alpine-arm64.pack}"
if [ "$(uname -m)" = "arm64" ] && [ -x "$ARM64_BIN" ] && [ -f "$ARM64_PACK" ]; then
  rm -f "$OUT/mp8-pie.snap" "$OUT/mp8-pie.log" "$OUT/mp8-win.snap" "$OUT/mp8-win.log"
  "$ARM64_BIN" run --name mp8pie --root "$ARM64_PACK" /bin/sh -c '
    (sleep 1; echo ARM64_PIE_CHILD) &
    echo MP8_PIE_READY
    wait
    echo ARM64_PIE_DONE
  ' >"$OUT/mp8-pie.log" 2>&1 &
  MP8A=$!
  for _ in $(seq 1 60); do grep -q "MP8_PIE_READY" "$OUT/mp8-pie.log" 2>/dev/null && break; sleep 0.05; done
  sleep 0.15
  "$ARM64_BIN" snapshot --exit mp8pie "$OUT/mp8-pie.snap"
  wait "$MP8A" || true
  OUT_MP8A=$("$ARM64_BIN" restore --lazy --root "$ARM64_PACK" "$OUT/mp8-pie.snap")
  echo "$OUT_MP8A" | grep -q "ARM64_PIE_CHILD"
  echo "$OUT_MP8A" | grep -q "ARM64_PIE_DONE"

  "$ARM64_BIN" run --debug window=linear:4 --name mp8win --root "$ARM64_PACK" /bin/sh -c '
    (sleep 1; echo ARM64_WIN_CHILD) &
    echo MP8_WIN_READY
    wait
    echo ARM64_WIN_DONE
  ' >"$OUT/mp8-win.log" 2>&1 &
  MP8B=$!
  for _ in $(seq 1 60); do grep -q "MP8_WIN_READY" "$OUT/mp8-win.log" 2>/dev/null && break; sleep 0.05; done
  sleep 0.15
  "$ARM64_BIN" snapshot --exit mp8win "$OUT/mp8-win.snap"
  wait "$MP8B" || true
  OUT_MP8B=$("$ARM64_BIN" restore --debug window=linear:4 --lazy --root "$ARM64_PACK" "$OUT/mp8-win.snap")
  echo "$OUT_MP8B" | grep -q "ARM64_WIN_CHILD"
  echo "$OUT_MP8B" | grep -q "ARM64_WIN_DONE"
  echo "MP8 (macOS AArch64 PIE + --debug window MP --lazy on ELFROOT3 pack): PASS"
fi
echo "tests/snapshot-lazy/run_multiprocess.sh: ALL MULTIPROCESS TESTS PASS"
