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
    VMIA_OBJECT_CACHE=off sh "$REPO/runtime/build_rosetta_macos.sh" "$OUT/rosetta" >/dev/null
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
echo "tests/snapshot-lazy/run_multiprocess.sh: ALL 6 MULTIPROCESS TESTS PASS"
