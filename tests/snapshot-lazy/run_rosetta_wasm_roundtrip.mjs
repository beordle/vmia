#!/usr/bin/env node
// Leg 2 of Rosetta -> Mini COS -> Wasm (lazy) -> Mini COS -> Rosetta round-trip migration.
// Restores a Rosetta-captured Alpine snapshot lazily from Mini COS inside vmia.wasm,
// waits until the guest prints "stage2-ready" (having verified Rosetta's file + memory and
// updated both in Wasm), snapshots it again, uploads leg2 to Mini COS, and writes leg2.snap.
//
// Usage: node run_rosetta_wasm_roundtrip.mjs VMIA_WASM ALPINE_PACK BASE_URL LEG1_KEY LEG2_KEY LEG2_OUT

import fs from "node:fs";
import { Worker } from "node:worker_threads";
import { Vmia } from "../../runtime/embed/js/vmia.mjs";

const [wasmPath, packPath, baseUrl, leg1Key, leg2Key, leg2Out] = process.argv.slice(2);
if (!wasmPath || !packPath || !baseUrl || !leg1Key || !leg2Key || !leg2Out) {
  console.error("usage: run_rosetta_wasm_roundtrip.mjs VMIA_WASM ALPINE_PACK BASE_URL LEG1_KEY LEG2_KEY LEG2_OUT");
  process.exit(2);
}

const leg1Url = `${baseUrl}${leg1Key}`;
const headRes = await fetch(leg1Url, { method: "HEAD" });
if (headRes.status !== 200) {
  console.error("Mini COS HEAD leg1 failed:", headRes.status);
  process.exit(1);
}
const leg1Size = Number(headRes.headers.get("content-length"));
const etag = headRes.headers.get("etag") || "";

const ctrlSab = new SharedArrayBuffer(64);
const dataSab = new SharedArrayBuffer(1024 * 1024);
const ctrl = new Int32Array(ctrlSab);
const dataView = new Uint8Array(dataSab);

const workerCode = `
  import { workerData } from "node:worker_threads";
  const { ctrlSab, dataSab, url, etag } = workerData;
  const ctrl = new Int32Array(ctrlSab);
  const data = new Uint8Array(dataSab);
  while (true) {
    let state = Atomics.load(ctrl, 0);
    while (state === 0 || state === 2) {
      Atomics.wait(ctrl, 0, state);
      state = Atomics.load(ctrl, 0);
    }
    if (state === 3) break;
    let rc = 0;
    try {
      const off = (ctrl[3] >>> 0) * 4294967296 + (ctrl[2] >>> 0);
      const len = ctrl[4] >>> 0;
      const headers = { Range: \`bytes=\${off}-\${off + len - 1}\` };
      if (etag) headers["If-Match"] = etag;
      const res = await fetch(url, { headers });
      if (res.status === 206) {
        const buf = new Uint8Array(await res.arrayBuffer());
        if (buf.length !== len) rc = -5;
        else data.set(buf, 0);
      } else if (res.status === 412) {
        rc = -116;
      } else {
        rc = -5;
      }
    } catch {
      rc = -5;
    }
    ctrl[5] = rc;
    Atomics.store(ctrl, 0, 2);
    Atomics.notify(ctrl, 0);
  }
`;

const fetchWorker = new Worker(workerCode, {
  eval: true,
  workerData: { ctrlSab, dataSab, url: leg1Url, etag },
});

function readRangeSync(offsetBig, length, dst) {
  if (length > dataView.length) return -5;
  ctrl[2] = Number(offsetBig & 0xffffffffn) | 0;
  ctrl[3] = Number((offsetBig >> 32n) & 0xffffffffn) | 0;
  ctrl[4] = length | 0;
  Atomics.store(ctrl, 0, 1);
  Atomics.notify(ctrl, 0);
  while (Atomics.load(ctrl, 0) === 1) Atomics.wait(ctrl, 0, 1);
  const rc = ctrl[5];
  if (rc === 0) dst.set(dataView.subarray(0, length));
  Atomics.store(ctrl, 0, 0);
  return rc;
}

const wasmModule = await WebAssembly.compile(fs.readFileSync(wasmPath));
const packBytes = fs.readFileSync(packPath);
const decoder = new TextDecoder();

let out = "";
let err = "";
let leg2Snap = null;
let vmia = null;

vmia = await Vmia.load(wasmModule, {
  stdout: (chunk) => {
    out += decoder.decode(chunk, { stream: true });
    if (!leg2Snap && out.includes("stage2-ready\n")) {
      leg2Snap = vmia.snapshot();
    }
  },
  stderr: (chunk) => {
    err += decoder.decode(chunk, { stream: true });
  },
});
vmia.image("alpine", packBytes);
vmia.snapshotSource(leg1Size, readRangeSync);

const rc = await vmia.run(["restore", "--lazy", "--remap", "/", "--remap", "/tmp", "--root", "alpine", "cos://leg1.snap"]);

Atomics.store(ctrl, 0, 3);
Atomics.notify(ctrl, 0);
await fetchWorker.terminate();

if (rc !== 0) {
  console.error("Leg 2 (Wasm lazy restore of Rosetta snapshot) failed:", rc, "\nstdout:", out, "\nstderr:", err);
  process.exit(1);
}
if (!leg2Snap || leg2Snap.length < 4096) {
  console.error("Leg 2 did not capture leg2 snapshot! stdout:", out, "\nstderr:", err);
  process.exit(1);
}

// Save leg2 snapshot to disk (for Rosetta Leg 3) and upload to Mini COS.
fs.writeFileSync(leg2Out, leg2Snap);
const putRes = await fetch(`${baseUrl}${leg2Key}`, { method: "PUT", body: leg2Snap });
if (putRes.status !== 200) {
  console.error("Mini COS PUT leg2 failed:", putRes.status);
  process.exit(1);
}

const stats = await (await fetch(`${baseUrl}/_stats`)).json();
console.log(
  `leg2 (rosetta->cos->wasm): ok (leg1=${leg1Size}B, cos_bytes_served=${stats.bytes_served}B, range_reqs=${stats.range_requests}, leg2=${leg2Snap.length}B)`
);
