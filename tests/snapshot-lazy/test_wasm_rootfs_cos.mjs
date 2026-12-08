import fs from "node:fs";
import path from "node:path";
import { Worker } from "node:worker_threads";
import { fileURLToPath } from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const repo = path.resolve(here, "../..");
const { Vmia } = await import(path.join(repo, "runtime/embed/js/vmia.mjs"));

const [wasmPath, packPath, baseUrl] = process.argv.slice(2);
if (!wasmPath || !packPath || !baseUrl) {
  console.error("usage: node test_wasm_rootfs_cos.mjs <vmia.wasm> <alpine.pack> <cos_base_url>");
  process.exit(2);
}

const packBytes = fs.readFileSync(packPath);
const packUrl = `${baseUrl}/bucket/alpine.pack`;
const putRes = await fetch(packUrl, { method: "PUT", body: packBytes });
if (putRes.status !== 200 && putRes.status !== 201) {
  console.error("PUT alpine.pack failed:", putRes.status);
  process.exit(1);
}
const etag = putRes.headers.get("etag") || "";

// Background Fetch Worker for synchronous HTTP 206 Range block reads of ELFROOT3 rootfs.
const ctrlSab = new SharedArrayBuffer(64);
const dataSab = new SharedArrayBuffer(4 * 1024 * 1024);
const ctrl = new Int32Array(ctrlSab);
const dataView = new Uint8Array(dataSab);

const workerCode = `
  const { workerData } = require("node:worker_threads");
  const { ctrlSab, dataSab, url, etag } = workerData;
  const ctrl = new Int32Array(ctrlSab);
  const data = new Uint8Array(dataSab);
  (async () => {
    for (;;) {
      let s = Atomics.load(ctrl, 0);
      while (s === 0 || s === 2) {
        Atomics.wait(ctrl, 0, s);
        s = Atomics.load(ctrl, 0);
      }
      if (s === 3) break;
      const offLo = ctrl[2] >>> 0;
      const offHi = ctrl[3] >>> 0;
      const off = BigInt(offLo) | (BigInt(offHi) << 32n);
      const len = ctrl[4] >>> 0;
      let rc = 0;
      try {
        const headers = { Range: "bytes=" + off + "-" + (off + BigInt(len) - 1n) };
        if (etag) headers["If-Match"] = etag;
        const res = await fetch(url, { headers });
        if (res.status === 206) {
          const buf = new Uint8Array(await res.arrayBuffer());
          if (buf.length !== len) rc = -5;
          else data.set(buf, 0);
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
  })();
`;

const fetchWorker = new Worker(workerCode, {
  eval: true,
  workerData: { ctrlSab, dataSab, url: packUrl, etag },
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

const statsBefore = await (await fetch(`${baseUrl}/_stats`)).json();
const wasmModule = await WebAssembly.compile(fs.readFileSync(wasmPath));
const decoder = new TextDecoder();
let out = "";
let err = "";

const vmia = await Vmia.load(wasmModule, {
  stdout: (c) => { out += decoder.decode(c, { stream: true }); },
  stderr: (c) => { err += decoder.decode(c, { stream: true }); },
});
// Register lazy COS-backed ELFROOT3 rootfs (ZERO whole-pack download!).
vmia.imageSource("alpine", packBytes.length, readRangeSync);

const rc = await vmia.run([
  "run", "alpine", "/bin/busybox", "sh", "-c",
  "echo release=$(cat /etc/alpine-release); echo root_entries=$(ls / | wc -l)",
]);

Atomics.store(ctrl, 0, 3);
Atomics.notify(ctrl, 0);
await fetchWorker.terminate();

const statsAfter = await (await fetch(`${baseUrl}/_stats`)).json();
const served = statsAfter.bytes_served - statsBefore.bytes_served;
const rangeReqs = statsAfter.range_requests - statsBefore.range_requests;
const savedPct = Math.round((1 - served / packBytes.length) * 100);

if (rc !== 0 || !out.includes("release=3.21.3")) {
  console.error("ELFROOT3 COS Lazy run failed:", rc, out, err);
  process.exit(1);
}
if (served >= packBytes.length * 0.75) {
  console.error(`expected < 75% of 8MB rootfs fetched with 1MiB COS blocks, got ${served}/${packBytes.length}`);
  process.exit(1);
}

console.log(
  `tests/snapshot-lazy (wasm-rootfs-cos): ok (pack=${packBytes.length}B, cos_bytes_served=${served}B, ` +
  `saved=${savedPct}%, range_reqs=${rangeReqs}, out=${JSON.stringify(out.trim())})`
);
