#!/usr/bin/env node
// Real end-to-end Alpine 3.21.3 x86-64 snapshot -> Mini COS -> lazy HTTP Range restore in vmia.wasm!
//
// Usage: node tests/snapshot-lazy/run_wasm_alpine_cos.mjs VMIA_WASM ROOTFS_PACK BASE_URL

import fs from "node:fs";
import { Worker } from "node:worker_threads";
import { Vmia } from "../../runtime/embed/js/vmia.mjs";

const [wasmPath, packPath, baseUrl] = process.argv.slice(2);
if (!wasmPath || !packPath || !baseUrl) {
  console.error("usage: run_wasm_alpine_cos.mjs VMIA_WASM ROOTFS_PACK BASE_URL");
  process.exit(2);
}

const wasmBytes = fs.readFileSync(wasmPath);
const wasmModule = await WebAssembly.compile(wasmBytes);
const packBytes = fs.readFileSync(packPath);
const decoder = new TextDecoder();

// ---- Phase 1: Run real Alpine busybox sh in vmia.wasm #1 and snapshot at tick 3 -----------------
let out1 = "";
let err1 = "";
let snapBytes = null;
let vmia1 = null;

vmia1 = await Vmia.load(wasmModule, {
  stdout: (chunk) => {
    out1 += decoder.decode(chunk, { stream: true });
    if (!snapBytes && out1.includes("tick 3 sum=102\n")) {
      snapBytes = vmia1.snapshot();
    }
  },
  stderr: (chunk) => {
    err1 += decoder.decode(chunk, { stream: true });
  },
});
vmia1.image("alpine", packBytes);

const script = [
  "i=0; sum=0",
  'while [ "$i" -lt 10 ]; do',
  "  i=$((i + 1))",
  "  sum=$((sum + i * 17))",
  '  echo "tick $i sum=$sum"',
  "done",
  'echo "done sum=$sum"',
].join("\n");

const rc1 = await vmia1.run(["run", "alpine", "/bin/busybox", "sh", "-c", script]);
if (rc1 !== 0) {
  console.error("Phase 1 failed:", rc1, err1);
  process.exit(1);
}
if (!snapBytes || snapBytes.length < 4096) {
  console.error("Phase 1 failed: snapshot was not captured", err1);
  process.exit(1);
}

// ---- Phase 2: Upload real Alpine snapshot to local Mini COS via HTTP PUT ------------------------
const key = "/bucket/alpine-wasm.snap";
const url = `${baseUrl}${key}`;
const putRes = await fetch(url, { method: "PUT", body: snapBytes });
if (putRes.status !== 200) {
  console.error("Mini COS PUT failed:", putRes.status);
  process.exit(1);
}
const etag = putRes.headers.get("etag") || "";

// ---- Phase 3: Brand-new vmia.wasm #2 lazily restores from Mini COS over HTTP 206 Range ----------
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
  workerData: { ctrlSab, dataSab, url, etag },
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

let out2 = "";
let err2 = "";
const vmia2 = await Vmia.load(wasmModule, {
  stdout: (chunk) => { out2 += decoder.decode(chunk, { stream: true }); },
  stderr: (chunk) => { err2 += decoder.decode(chunk, { stream: true }); },
});
vmia2.image("alpine", packBytes);
vmia2.snapshotSource(snapBytes.length, readRangeSync);

const rc2 = await vmia2.run(["restore", "--lazy", "--remap", "/", "--root", "alpine", "cos://alpine-wasm.snap"]);

Atomics.store(ctrl, 0, 3);
Atomics.notify(ctrl, 0);
await fetchWorker.terminate();

if (rc2 !== 0) {
  console.error("Phase 3 (lazy restore in vmia.wasm) failed:", rc2, "\nstdout:", out2, "\nstderr:", err2);
  process.exit(1);
}
if (!out2.includes("done sum=935\n")) {
  console.error("Phase 3 did not reach done sum=935:\n", out2);
  process.exit(1);
}
if (out2.includes("tick 1 sum=17")) {
  console.error("Phase 3 restarted from tick 1 instead of resuming:\n", out2);
  process.exit(1);
}

const stats = await (await fetch(`${baseUrl}/_stats`)).json();
const savedPct = Math.round((1 - stats.bytes_served / snapBytes.length) * 100);
console.log(
  `tests/snapshot-lazy (wasm-alpine-cos): ok (snap=${snapBytes.length}B, cos_bytes_served=${stats.bytes_served}B, saved=${savedPct}%, range_reqs=${stats.range_requests}, resumed -> done sum=935)`
);
