import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const repo = path.resolve(here, "../..");
const { Vmia } = await import(path.join(repo, "runtime/embed/js/vmia.mjs"));

const [wasmPath, packPath] = process.argv.slice(2);
if (!wasmPath || !packPath) {
  console.error("usage: node test_wasm_aot_47bit.mjs <vmia.wasm> <alpine.pack>");
  process.exit(2);
}

const wasmModule = await WebAssembly.compile(fs.readFileSync(wasmPath));
const packBytes = fs.readFileSync(packPath);
const decoder = new TextDecoder();

const script = "i=0; s=0; while [ $i -lt 2000 ]; do i=$((i+1)); s=$((s+i)); done; echo sum=$s";

// 1. Record 47-bit core-layout profile in interpreter mode.
let out1 = "";
let err1 = "";
const v1 = await Vmia.load(wasmModule, {
  stdout: (c) => { out1 += decoder.decode(c, { stream: true }); },
  stderr: (c) => { err1 += decoder.decode(c, { stream: true }); },
});
v1.image("alpine", packBytes);
const t0 = performance.now();
const rc1 = await v1.run(["run", "--debug", "core-layout", "--debug", "aot-profile", "alpine", "/bin/busybox", "sh", "-c", script]);
const interpMs = performance.now() - t0;
if (rc1 !== 0 || !out1.includes("sum=2001000")) {
  console.error("47-bit interpreter run failed:", rc1, out1, err1);
  process.exit(1);
}

// Extract pending 47-bit regions and build real AOT .wasm modules.
const builtImages = [];
const builder = await Vmia.load(wasmModule);
for (;;) {
  const req = v1.aotPending(1);
  if (!req) break;
  const built = builder.aotBuild(req);
  const modMap = new Map(built.modules.map((m) => [m.name, m.bytes]));
  builtImages.push({ index: built.index, modMap, region: req.region, translated: built.translated });
}
if (builtImages.length === 0) {
  console.error("no 47-bit AOT regions recorded");
  process.exit(1);
}

// Verify recorded regions are actually at 47-bit high addresses (>= 0x100000000).
const has47Bit = builtImages.some((b) => {
  const parts = b.region.trim().split(/\s+/);
  // format: region <sha256> <size> <origin_hex> <start_hex> <end_hex>
  return parts.length >= 6 && BigInt("0x" + parts[4]) >= 0x100000000n;
});
if (!has47Bit) {
  console.error("expected 47-bit region addresses, got:", builtImages.map((b) => b.region));
  process.exit(1);
}

// 2. Run the SAME 47-bit Alpine workload with AOT loaded!
let out2 = "";
let err2 = "";
const v2 = await Vmia.load(wasmModule, {
  stdout: (c) => { out2 += decoder.decode(c, { stream: true }); },
  stderr: (c) => { err2 += decoder.decode(c, { stream: true }); },
});
v2.image("alpine", packBytes);
for (const img of builtImages) {
  const id = v2.aot(img.index, (name) => img.modMap.get(name));
  if (id < 0) {
    console.error("v2.aot rejected built 47-bit image");
    process.exit(1);
  }
}
const t1 = performance.now();
const rc2 = await v2.run(["run", "--debug", "core-layout", "alpine", "/bin/busybox", "sh", "-c", script]);
const aotMs = performance.now() - t1;
const counts2 = v2.aotCounts();
if (rc2 !== 0 || !out2.includes("sum=2001000")) {
  console.error("47-bit AOT run failed:", rc2, out2, err2);
  process.exit(1);
}
if (counts2.aot < 1000) {
  console.error("expected >= 1000 47-bit AOT blocks executed, got:", counts2);
  process.exit(1);
}

// 3. Snapshot mid-run in 47-bit layout, restore in a fresh vmia.wasm with AOT attached, and verify AOT runs after restore!
let out3 = "";
let err3 = "";
let snapBytes = null;
const v3 = await Vmia.load(wasmModule, {
  stdout: (c) => {
    out3 += decoder.decode(c, { stream: true });
    if (!snapBytes && out3.includes("snap-now")) {
      snapBytes = v3.snapshot();
    }
  },
  stderr: (c) => { err3 += decoder.decode(c, { stream: true }); },
});
v3.image("alpine", packBytes);
const snapScript = "i=0; s=0; while [ $i -lt 10 ]; do i=$((i+1)); s=$((s+i)); done; echo snap-now; while [ $i -lt 200 ]; do i=$((i+1)); s=$((s+i)); done; echo sum=$s";
const rc3 = await v3.run(["run", "--debug", "core-layout", "alpine", "/bin/busybox", "sh", "-c", snapScript]);
if (rc3 !== 0 || !snapBytes) {
  console.error("47-bit snapshot capture failed:", rc3, out3, err3);
  process.exit(1);
}

let out4 = "";
let err4 = "";
const v4 = await Vmia.load(wasmModule, {
  stdout: (c) => { out4 += decoder.decode(c, { stream: true }); },
  stderr: (c) => { err4 += decoder.decode(c, { stream: true }); },
});
v4.image("alpine", packBytes);
for (const img of builtImages) {
  v4.aot(img.index, (name) => img.modMap.get(name));
}
v4.snapshotSource(snapBytes.length, (off, len, dst) => {
  const o = Number(off);
  dst.set(snapBytes.subarray(o, o + len));
  return 0;
});
const rc4 = await v4.run(["restore", "--root", "alpine", "mem://snap"]);
const counts4 = v4.aotCounts();
if (rc4 !== 0 || !out4.includes("sum=20100")) {
  console.error("47-bit AOT restore failed:", rc4, out4, err4);
  process.exit(1);
}
if (counts4.aot < 1000) {
  console.error("expected >= 1000 47-bit AOT blocks executed after snapshot restore, got:", counts4);
  process.exit(1);
}

console.log(
  `tests/snapshot-lazy (wasm-aot-47bit): ok (regions=${builtImages.length}, ` +
  `interp=${interpMs.toFixed(1)}ms, aot=${aotMs.toFixed(1)}ms, speedup=${(interpMs / aotMs).toFixed(2)}x, ` +
  `run_aot_blocks=${counts2.aot}, restore_aot_blocks=${counts4.aot})`
);
