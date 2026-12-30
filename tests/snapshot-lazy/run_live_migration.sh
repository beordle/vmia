#!/bin/sh
# End-to-end Live Migration regression suite (Zero-Drain Incremental + VMIAPC01 Post-copy):
#   LM1: Zero-drain 4 MiB incremental snapshot (Rosetta -> COS base -> Wasm src delta -> Wasm dst & Rosetta dst)
#   LM2: Multi-process SNAPSHOT_SESSION Post-copy Live Migration (Rosetta 2-proc -> Rosetta 2-proc via tcp://)
#   LM3: Cross-host Post-copy Live Migration (Rosetta src -> Wasm dst via VMIAPC01 TCP)
#   LM4: Cross-host Post-copy Live Migration (Wasm src -> Rosetta dst via VMIAPC01 TCP)
#   LM5: WebSocket Post-copy Live Migration (Rosetta src -> serve.mjs /postcopy WS bridge -> Wasm dst)
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
OUT="${1:-/tmp/vmia-live-mig-test}"
rm -rf "$OUT" && mkdir -p "$OUT/web/cos"
export VMIA_HOME="$OUT"

ROSETTA="${VMIA_ROSETTA_BIN:-/tmp/vmia-rosetta-live}"
WASM="${VMIA_WASM_BIN:-/tmp/vmia-verify-wasm/vmia.wasm}"
PACK="${VMIA_TEST_PACK:-/tmp/vmia-web-demo/web/rootfs.pack}"
ZIG="${ZIG:-$HOME/.local/bin/zig}"

if [ "$(uname -s)" != "Darwin" ] || [ ! -x "$ROSETTA" ] || [ ! -f "$WASM" ] || [ ! -f "$PACK" ]; then
  echo "SKIP: run_live_migration.sh requires macOS Rosetta ($ROSETTA), $WASM, and $PACK"
  exit 0
fi

# Start a private serve.mjs (COS + /postcopy WS bridge) on an ephemeral port.
SRV_PORT=19439
node "$REPO/runtime/embed/web/serve.mjs" "$OUT/web" --port "$SRV_PORT" >"$OUT/serve.log" 2>&1 &
SRV_PID=$!
trap 'kill "$SRV_PID" 2>/dev/null || true' EXIT
for _ in $(seq 1 40); do grep -q "vmia: serving" "$OUT/serve.log" 2>/dev/null && break; sleep 0.05; done

# Build 4 MiB incompressible cold-memory guest ELF (PIE).
cat > "$OUT/cold_app.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
int main(void) {
    size_t sz = 4 * 1024 * 1024;
    uint8_t *cold = malloc(sz);
    uint32_t x = 0x12345678u;
    for (size_t i = 0; i < sz; ++i) { x = x * 1664525u + 1013904223u; cold[i] = (uint8_t)(x >> 24); }
    printf("READY\n");
    fflush(stdout);
    sleep(2);
    uint64_t sum = 0;
    for (size_t i = sz / 2; i < sz / 2 + 4096; ++i) sum += cold[i];
    for (size_t i = sz - 4096; i < sz; ++i) sum += cold[i];
    printf("COLD_DONE sum=%llu\n", (unsigned long long)sum);
    fflush(stdout);
    return 0;
}
EOF
"$ZIG" cc -target x86_64-linux-musl -O2 -fPIE -pie "$OUT/cold_app.c" -o "$OUT/cold_app"

# ---- LM1: Zero-drain incremental snapshot (Rosetta -> COS -> Wasm src -> Wasm & Rosetta dst) ----
"$ROSETTA" run --cpu x86-64-v2 --name lm1 --root "$PACK" /bin/sh -c '
  cat > /dev/shm/cold_app && chmod +x /dev/shm/cold_app && exec /dev/shm/cold_app
' < "$OUT/cold_app" > "$OUT/lm1_src.out" 2>&1 &
P1=$!
for _ in $(seq 1 60); do grep -q READY "$OUT/lm1_src.out" 2>/dev/null && break; sleep 0.05; done
sleep 0.1
"$ROSETTA" snapshot --exit lm1 "$OUT/base.snap"
wait "$P1" || true
cp "$OUT/base.snap" "$OUT/web/cos/base.snap"
BASE_URL="http://127.0.0.1:${SRV_PORT}/cos/base.snap"

node --input-type=module - "$REPO" "$WASM" "$PACK" "$OUT/base.snap" "$OUT/delta.snap" "$BASE_URL" <<'EOF'
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [repo, wasmPath, packPath, basePath, deltaPath, baseUrl] = process.argv.slice(2);
const { Vmia } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/vmia.mjs")).href);
const wasmMod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const pack = fs.readFileSync(packPath);
const base = fs.readFileSync(basePath);

const v = await Vmia.load(wasmMod, { stdout: () => {}, stderr: (b) => process.stderr.write(b) });
v.image("alpine", pack);
v.snapshotSource(base.length, (off, len, dst) => {
  const o = Number(off); dst.set(base.subarray(o, o + len)); return 0;
}, { url: baseUrl, etag: "" });
v.run(["restore", "--lazy", "--root", "alpine", "--remap", "/tmp", "/snap"]);
await new Promise((r) => setTimeout(r, 150));
const delta = v.snapshot({incremental: true});
if (!delta || delta.length >= base.length * 0.5) throw new Error("LM1 delta too large");
fs.writeFileSync(deltaPath, delta);
const saved = Math.round((1 - delta.length / base.length) * 100);

let out = "";
const v2 = await Vmia.load(wasmMod, { stdout: (b) => { out += new TextDecoder().decode(b); } });
v2.image("alpine", pack);
v2.baseSource(baseUrl, base.length, (off, len, dst) => {
  const o = Number(off); dst.set(base.subarray(o, o + len)); return 0;
});
v2.snapshotSource(delta.length, (off, len, dst) => {
  const o = Number(off); dst.set(delta.subarray(o, o + len)); return 0;
});
const rc = await v2.run(["restore", "--lazy", "--root", "alpine", "--remap", "/tmp", "/snap"]);
if (rc !== 0 || !out.includes("COLD_DONE sum=1051076")) throw new Error(`LM1 wasm dst failed: ${out}`);

// LM1b: Wasm no-SAB async mode (snapshotSourceAsync + async onBaseSourceOpen -> baseSourceAsync)
// restoring delta.snap and taking a second zero-drain incremental snapshot (delta2.snap).
let outAsync = "";
let baseAsyncFetches = 0;
const v3 = await Vmia.load(wasmMod, { stdout: (b) => { outAsync += new TextDecoder().decode(b); } });
v3.image("alpine", pack);
v3.onBaseSourceOpen(async (url) => {
  if (url !== baseUrl) return null;
  await new Promise((r) => setTimeout(r, 5));
  return {
    size: base.length,
    blockSize: 65536,
    asyncReadRange: async (off, len) => {
      baseAsyncFetches++;
      await new Promise((r) => setTimeout(r, 1));
      return base.subarray(off, off + len);
    },
  };
});
v3.snapshotSourceAsync(delta.length, async (off, len) => delta.subarray(off, off + len), {
  url: baseUrl,
  etag: "",
});
const rc3 = await v3.run(["restore", "--lazy", "--root", "alpine", "--remap", "/tmp", "/snap"]);
const st3 = v3.asyncSnapshotStats();
if (rc3 !== 0 || !outAsync.includes("COLD_DONE sum=1051076") || baseAsyncFetches === 0)
  throw new Error(`LM1b wasm async incremental failed: rc=${rc3} fetches=${baseAsyncFetches} out=${outAsync}`);
console.log(`LM1 (zero-drain incremental: base=${base.length}B -> delta=${delta.length}B, saved=${saved}%, asyncBaseFetches=${baseAsyncFetches}, baseSuspends=${st3.baseSuspends}): PASS`);
process.exit(0);
EOF
OUT_LM1R=$("$ROSETTA" restore --lazy --root "$PACK" --remap /tmp "$OUT/delta.snap")
echo "$OUT_LM1R" | grep -q "COLD_DONE sum=1051076"

# ---- LM2: Multi-process SNAPSHOT_SESSION Post-copy (Rosetta 2-proc -> Rosetta 2-proc via tcp://) ----
"$ROSETTA" run --cpu x86-64-v2 --name lm2 --root "$PACK" /bin/sh -c '
  (sleep 1; echo LM2_CHILD_OK) &
  echo LM2_READY
  wait
  echo LM2_PARENT_DONE
' > "$OUT/lm2_src.out" 2>&1 &
P2=$!
for _ in $(seq 1 60); do grep -q LM2_READY "$OUT/lm2_src.out" 2>/dev/null && break; sleep 0.05; done
sleep 0.15
"$ROSETTA" snapshot --exit lm2 tcp://127.0.0.1:19431 > "$OUT/lm2_srv.out" 2>&1 &
SRV2=$!
for _ in $(seq 1 50); do grep -q "postcopy serving" "$OUT/lm2_srv.out" 2>/dev/null && break; sleep 0.05; done
OUT_LM2=$("$ROSETTA" restore --lazy --root "$PACK" --remap /tmp tcp://127.0.0.1:19431)
wait "$SRV2" || true
wait "$P2" || true
echo "$OUT_LM2" | grep -q "LM2_CHILD_OK"
echo "$OUT_LM2" | grep -q "LM2_PARENT_DONE"
echo "LM2 (multi-process SNAPSHOT_SESSION post-copy Rosetta -> Rosetta tcp://): PASS"

# ---- LM3: Cross-host Post-copy (Rosetta src -> Wasm dst via VMIAPC01 TCP) ----
"$ROSETTA" run --cpu x86-64-v2 --name lm3 --root "$PACK" /bin/sh -c '
  cat > /dev/shm/cold_app && chmod +x /dev/shm/cold_app && exec /dev/shm/cold_app
' < "$OUT/cold_app" > "$OUT/lm3_src.out" 2>&1 &
P3=$!
for _ in $(seq 1 60); do grep -q READY "$OUT/lm3_src.out" 2>/dev/null && break; sleep 0.05; done
sleep 0.1
"$ROSETTA" snapshot --exit lm3 tcp://127.0.0.1:19432 > "$OUT/lm3_srv.out" 2>&1 &
SRV3=$!
for _ in $(seq 1 50); do grep -q "postcopy serving" "$OUT/lm3_srv.out" 2>/dev/null && break; sleep 0.05; done
node --input-type=module - "$REPO" "$WASM" "$PACK" <<'EOF'
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [repo, wasmPath, packPath] = process.argv.slice(2);
const { Vmia } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/vmia.mjs")).href);
const { connectPostCopyTcp } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/postcopy.mjs")).href);
const wasmMod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const pack = fs.readFileSync(packPath);
const pc = await connectPostCopyTcp("127.0.0.1", 19432);
let out = "";
const v = await Vmia.load(wasmMod, {
  stdout: (b) => { out += new TextDecoder().decode(b); },
  stderr: (b) => process.stderr.write(b),
});
v.image("alpine", pack);
v.snapshotSourceAsync(pc.size, (off, len) => pc.readRange(off, len), { headBytes: pc.headSize });
const rc = await v.run(["restore", "--lazy", "--root", "alpine", "--remap", "/tmp", "/snap"]);
await pc.finish();
if (rc !== 0 || !out.includes("COLD_DONE sum=1051076")) throw new Error(`LM3 failed: ${out}`);
console.log(`LM3 (post-copy Rosetta src -> Wasm dst TCP, stats=${JSON.stringify(pc.stats())}): PASS`);
EOF
wait "$SRV3" || true
wait "$P3" || true

# ---- LM4: Cross-host Post-copy (Wasm src -> Rosetta dst via VMIAPC01 TCP) ----
node --input-type=module - "$REPO" "$WASM" "$PACK" "$OUT/base.snap" "$ROSETTA" "$OUT" <<'EOF'
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";
import { execFile } from "node:child_process";

const [repo, wasmPath, packPath, basePath, rosettaBin, outDir] = process.argv.slice(2);
const { Vmia } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/vmia.mjs")).href);
const { servePostCopyTcp } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/postcopy.mjs")).href);
const wasmMod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const pack = fs.readFileSync(packPath);
const base = fs.readFileSync(basePath);
const v = await Vmia.load(wasmMod, { stdout: () => {} });
v.image("alpine", pack);
v.snapshotSource(base.length, (off, len, dst) => {
  const o = Number(off); dst.set(base.subarray(o, o + len)); return 0;
});
v.run(["restore", "--lazy", "--root", "alpine", "--remap", "/tmp", "/snap"]);
await new Promise((r) => setTimeout(r, 120));
const snap = v.snapshot();
const srv = await servePostCopyTcp(snap, { host: "127.0.0.1", port: 19433 });
const dstOut = await new Promise((res, rej) => {
  execFile(rosettaBin, ["restore", "--lazy", "--root", packPath, "--remap", "/tmp", "tcp://127.0.0.1:19433"],
    { env: { ...process.env, VMIA_HOME: outDir } },
    (err, stdout, stderr) => err ? rej(new Error(`${err.message}\n${stderr}`)) : res(stdout));
});
const stats = await srv.done;
if (!dstOut.includes("COLD_DONE sum=1051076")) throw new Error(`LM4 failed: ${dstOut}`);
console.log(`LM4 (post-copy Wasm src -> Rosetta dst TCP, stats=${JSON.stringify(stats)}): PASS`);
process.exit(0);
EOF

# ---- LM5: WebSocket Post-copy (Rosetta src -> serve.mjs /postcopy WS bridge -> Wasm dst) ----
"$ROSETTA" run --cpu x86-64-v2 --name lm5 --root "$PACK" /bin/sh -c '
  cat > /dev/shm/cold_app && chmod +x /dev/shm/cold_app && exec /dev/shm/cold_app
' < "$OUT/cold_app" > "$OUT/lm5_src.out" 2>&1 &
P5=$!
for _ in $(seq 1 60); do grep -q READY "$OUT/lm5_src.out" 2>/dev/null && break; sleep 0.05; done
sleep 0.1
"$ROSETTA" snapshot --exit lm5 tcp://127.0.0.1:19434 > "$OUT/lm5_srv.out" 2>&1 &
SRV5=$!
for _ in $(seq 1 50); do grep -q "postcopy serving" "$OUT/lm5_srv.out" 2>/dev/null && break; sleep 0.05; done
node --input-type=module - "$REPO" "$WASM" "$PACK" "ws://127.0.0.1:${SRV_PORT}/postcopy?target=127.0.0.1:19434" <<'EOF'
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [repo, wasmPath, packPath, wsUrl] = process.argv.slice(2);
const { Vmia } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/vmia.mjs")).href);
const { connectPostCopyWs } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/postcopy.mjs")).href);
const wasmMod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const pack = fs.readFileSync(packPath);
const pc = await connectPostCopyWs(wsUrl);
let out = "";
const v = await Vmia.load(wasmMod, {
  stdout: (b) => { out += new TextDecoder().decode(b); },
  stderr: (b) => process.stderr.write(b),
});
v.image("alpine", pack);
v.snapshotSourceAsync(pc.size, (off, len) => pc.readRange(off, len), { headBytes: pc.headSize });
const rc = await v.run(["restore", "--lazy", "--root", "alpine", "--remap", "/tmp", "/snap"]);
await pc.finish();
if (rc !== 0 || !out.includes("COLD_DONE sum=1051076")) throw new Error(`LM5 failed: ${out}`);
console.log(`LM5 (WebSocket post-copy Rosetta -> serve.mjs /postcopy -> Wasm dst, stats=${JSON.stringify(pc.stats())}): PASS`);
EOF
wait "$SRV5" || true
wait "$P5" || true

# ---- LM6: Deterministic Source Release via Background Drain + Automatic OP_DONE ----
# Target sleeps 6s without touching cold pages; source MUST exit in < 4s once background drain finishes.
"$ROSETTA" run --cpu x86-64-v2 --name lm6a --root "$PACK" /bin/sh -c '
  echo LM6A_READY; sleep 6; echo LM6A_DONE
' > "$OUT/lm6a_src.out" 2>&1 &
P6A=$!
for _ in $(seq 1 60); do grep -q LM6A_READY "$OUT/lm6a_src.out" 2>/dev/null && break; sleep 0.05; done
sleep 0.1
"$ROSETTA" snapshot --exit lm6a tcp://127.0.0.1:19435 > "$OUT/lm6a_srv.out" 2>&1 &
SRV6A=$!
for _ in $(seq 1 50); do grep -q "postcopy serving" "$OUT/lm6a_srv.out" 2>/dev/null && break; sleep 0.05; done
"$ROSETTA" restore --lazy --root "$PACK" --remap /tmp tcp://127.0.0.1:19435 > "$OUT/lm6a_dst.out" 2>&1 &
DST6A=$!
# Source server must exit while target is still sleeping!
SRC_DONE=0
for _ in $(seq 1 80); do
  if ! kill -0 "$SRV6A" 2>/dev/null; then SRC_DONE=1; break; fi
  sleep 0.05
done
[ "$SRC_DONE" = 1 ] || { kill "$DST6A" "$SRV6A" 2>/dev/null || true; echo "LM6a FAILED: source did not release before target sleep ended" >&2; exit 1; }
kill -0 "$DST6A" 2>/dev/null || { echo "LM6a FAILED: target exited too early" >&2; exit 1; }
wait "$DST6A"
wait "$SRV6A" || true
wait "$P6A" || true
grep -q LM6A_DONE "$OUT/lm6a_dst.out"

# LM6b: Rosetta -> Wasm (startBackgroundDrain -> pc.finish() releases source while Wasm guest still sleeps)
"$ROSETTA" run --cpu x86-64-v2 --name lm6b --root "$PACK" /bin/sh -c '
  echo LM6B_READY; sleep 6; echo LM6B_DONE
' > "$OUT/lm6b_src.out" 2>&1 &
P6B=$!
for _ in $(seq 1 60); do grep -q LM6B_READY "$OUT/lm6b_src.out" 2>/dev/null && break; sleep 0.05; done
sleep 0.1
"$ROSETTA" snapshot --exit lm6b tcp://127.0.0.1:19436 > "$OUT/lm6b_srv.out" 2>&1 &
SRV6B=$!
for _ in $(seq 1 50); do grep -q "postcopy serving" "$OUT/lm6b_srv.out" 2>/dev/null && break; sleep 0.05; done
node --input-type=module - "$REPO" "$WASM" "$PACK" "$SRV6B" <<'EOF'
import fs from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [repo, wasmPath, packPath, srvPidStr] = process.argv.slice(2);
const srvPid = Number(srvPidStr);
const { Vmia } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/vmia.mjs")).href);
const { connectPostCopyTcp } = await import(pathToFileURL(path.join(repo, "runtime/embed/js/postcopy.mjs")).href);
const wasmMod = await WebAssembly.compile(fs.readFileSync(wasmPath));
const pack = fs.readFileSync(packPath);
const pc = await connectPostCopyTcp("127.0.0.1", 19436);
let out = "";
let drainedAt = 0;
const began = Date.now();
const v = await Vmia.load(wasmMod, {
  stdout: (b) => { out += new TextDecoder().decode(b); },
  stderr: (b) => process.stderr.write(b),
});
v.image("alpine", pack);
v.snapshotSourceAsync(pc.size, (off, len) => pc.readRange(off, len), { headBytes: pc.headSize });
const running = v.run(["restore", "--lazy", "--root", "alpine", "--remap", "/tmp", "/snap"]);
const stopDrain = v.startBackgroundDrain(async () => {
  drainedAt = Date.now() - began;
  await pc.finish();
});
// Wait up to 4s for background drain + source exit while guest is still sleeping 6s.
let srcExitedEarly = false;
for (let i = 0; i < 80; ++i) {
  try { process.kill(srvPid, 0); } catch { srcExitedEarly = true; }
  if (srcExitedEarly && drainedAt) break;
  await new Promise((r) => setTimeout(r, 50));
}
if (!srcExitedEarly || !drainedAt) throw new Error(`LM6b failed: srcExitedEarly=${srcExitedEarly} drainedAt=${drainedAt}`);
const rc = await running;
stopDrain();
if (rc !== 0 || !out.includes("LM6B_DONE")) throw new Error(`LM6b guest failed: rc=${rc} out=${out}`);
console.log(`LM6 (deterministic source release via background drain + OP_DONE: Rosetta & Wasm drained in ${drainedAt}ms): PASS`);
EOF
wait "$SRV6B" || true
wait "$P6B" || true

echo "tests/snapshot-lazy/run_live_migration.sh: ALL 6 LIVE MIGRATION TESTS PASS"
