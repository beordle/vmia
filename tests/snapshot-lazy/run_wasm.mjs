#!/usr/bin/env node
// Runs test_wasm_lazy.wasm inside Node.js WebAssembly against live local mini_cos.py.
// Uses a SharedArrayBuffer + Atomics.wait Fetch Worker to bridge synchronous Wasm imports
// to asynchronous HTTP/1.1 Range + If-Match requests (matching browser Fetch Worker architecture).
//
// Usage: node tests/snapshot-lazy/run_wasm.mjs WASM_FILE BASE_URL OBJECT_KEY TOTAL_SIZE CHUNK_SIZE

import fs from "node:fs";
import { WASI } from "node:wasi";
import { Worker } from "node:worker_threads";

const [wasmPath, baseUrl, key, totalStr, chunkStr] = process.argv.slice(2);
if (!wasmPath || !baseUrl || !key || !totalStr || !chunkStr) {
  console.error("usage: run_wasm.mjs WASM_FILE BASE_URL OBJECT_KEY TOTAL_SIZE CHUNK_SIZE");
  process.exit(2);
}
const totalSize = Number(totalStr);
const chunkSize = Number(chunkStr);
const url = `${baseUrl}${key}`;

// Probe initial ETag with a 1-byte Range request (matching SnapshotHttpSource).
const probeRes = await fetch(url, { headers: { Range: "bytes=0-0" } });
if (probeRes.status !== 206) {
  console.error(`probe failed: status ${probeRes.status}`);
  process.exit(1);
}
const etag = probeRes.headers.get("etag") || "";
await probeRes.arrayBuffer();

// Shared buffer layout:
//   ctrl[0]: state (0=idle, 1=request, 2=done, 3=exit)
//   ctrl[1]: op (0=range_read, 1=inject_503, 2=overwrite)
//   ctrl[2]: arg0 (offset low / count)
//   ctrl[3]: arg1 (offset high)
//   ctrl[4]: arg2 (length)
//   ctrl[5]: result code (0, -116 ESTALE, -5 EIO)
const ctrlSab = new SharedArrayBuffer(64);
const dataSab = new SharedArrayBuffer(Math.max(chunkSize, 65536));
const ctrl = new Int32Array(ctrlSab);
const dataView = new Uint8Array(dataSab);

const workerCode = `
  import { workerData } from "node:worker_threads";
  const { ctrlSab, dataSab, baseUrl, url, etag } = workerData;
  const ctrl = new Int32Array(ctrlSab);
  const data = new Uint8Array(dataSab);

  while (true) {
    let state = Atomics.load(ctrl, 0);
    while (state === 0 || state === 2) {
      Atomics.wait(ctrl, 0, state);
      state = Atomics.load(ctrl, 0);
    }
    if (state === 3) break;
    const op = ctrl[1];
    let rc = 0;
    try {
      if (op === 0) {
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
          rc = -116; // -LINUX_ESTALE
        } else {
          rc = -5;   // -LINUX_EIO
        }
      } else if (op === 1) {
        const n = ctrl[2] >>> 0;
        const res = await fetch(\`\${baseUrl}/_fault?fail_next=\${n}\`, { method: "POST" });
        rc = res.status === 200 ? 0 : -5;
      } else if (op === 2) {
        const res = await fetch(url, { method: "PUT", body: "overwritten-wasm-v2" });
        rc = res.status === 200 ? 0 : -5;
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
  workerData: { ctrlSab, dataSab, baseUrl, url, etag },
});

function callFetchWorker(op, a0 = 0, a1 = 0, a2 = 0) {
  ctrl[1] = op;
  ctrl[2] = a0 | 0;
  ctrl[3] = a1 | 0;
  ctrl[4] = a2 | 0;
  Atomics.store(ctrl, 0, 1);
  Atomics.notify(ctrl, 0);
  while (Atomics.load(ctrl, 0) === 1) Atomics.wait(ctrl, 0, 1);
  const rc = ctrl[5];
  Atomics.store(ctrl, 0, 0);
  return rc;
}

const wasi = new WASI({ version: "preview1" });
const wasmBytes = fs.readFileSync(wasmPath);
let memory = null;

const { instance } = await WebAssembly.instantiate(wasmBytes, {
  wasi_snapshot_preview1: wasi.wasiImport,
  vmia_test: {
    range_read(offsetBig, length, dstPtr) {
      const lo = Number(offsetBig & 0xffffffffn);
      const hi = Number((offsetBig >> 32n) & 0xffffffffn);
      const rc = callFetchWorker(0, lo, hi, length >>> 0);
      if (rc === 0) {
        new Uint8Array(memory.buffer, dstPtr >>> 0, length >>> 0).set(dataView.subarray(0, length >>> 0));
      }
      return rc;
    },
    inject_503(count) {
      return callFetchWorker(1, count >>> 0);
    },
    overwrite_remote() {
      return callFetchWorker(2);
    },
  },
});

memory = instance.exports.memory;
if (typeof instance.exports._initialize === "function") {
  wasi.initialize(instance);
}

const rc = instance.exports.run_wasm_lazy_test(totalSize, chunkSize);

Atomics.store(ctrl, 0, 3);
Atomics.notify(ctrl, 0);
await fetchWorker.terminate();

if (rc !== 0) {
  console.error(`run_wasm_lazy_test failed with code ${rc}`);
  process.exit(1);
}
