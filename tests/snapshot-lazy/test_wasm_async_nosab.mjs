#!/usr/bin/env node
// End-to-end test for cooperative async lazy snapshot restore WITHOUT SharedArrayBuffer /
// Atomics.wait / COOP-COEP (uses vmia.snapshotSourceAsync + pure single-threaded async fetch()).
//
// Usage: node tests/snapshot-lazy/test_wasm_async_nosab.mjs <vmia.wasm> <alpine.pack> <cos_url>

import {readFile} from 'node:fs/promises';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, packPath, cosBase] = process.argv.slice(2);
if (!wasmPath || !packPath || !cosBase) {
  console.error('usage: test_wasm_async_nosab.mjs <vmia.wasm> <alpine.pack> <cos_url>');
  process.exit(2);
}

const [wasmBytes, packBytes] = await Promise.all([readFile(wasmPath), readFile(packPath)]);
const mod = await WebAssembly.compile(wasmBytes);

// 1. Run Alpine busybox sh in vmia.wasm and take a live snapshot right after tick 3.
let snapBytes = null;
let out1 = '';
const vm1 = await Vmia.load(mod, {
  stdout(chunk) {
    const text = new TextDecoder().decode(chunk);
    out1 += text;
    if (!snapBytes && out1.includes('tick 3 sum=102')) {
      snapBytes = vm1.snapshot();
    }
  },
  stderr(chunk) {
    process.stderr.write(chunk);
  },
});
vm1.image('alpine', packBytes);
const status1 = await vm1.run([
  'run', 'alpine', '/bin/busybox', 'awk',
  'BEGIN { ' +
  '  for (k = 0; k < 4000; k++) a[k] = sprintf("item-%06d-%08x-payload-data-for-cold-heap-chunk", k, (k * 2654435761) % 4294967296); ' +
  '  sum = 0; ' +
  '  for (i = 1; i <= 10; i++) { ' +
  '    sum += i * 17; ' +
  '    printf("tick %d sum=%d\\n", i, sum); fflush(); ' +
  '    if (i == 4) { chk = 0; for (k = 0; k < 4000; k += 13) chk += length(a[k]); printf("chk=%d\\n", chk); fflush(); } ' +
  '  } ' +
  '  printf("done sum=%d\\n", sum); ' +
  '}',
]);
if (status1 !== 0 || !snapBytes || !snapBytes.length) {
  throw new Error(`stage 1 failed: status=${status1} snap=${snapBytes?.length ?? 0}`);
}

// 2. Upload snapshot to Mini COS.
const snapUrl = `${cosBase}/bucket/nosab-async.snap`;
const putRes = await fetch(snapUrl, {method: 'PUT', body: snapBytes});
if (!putRes.ok) throw new Error(`PUT snapshot failed: ${putRes.status}`);
const etag = putRes.headers.get('etag');

// 3. Restore in a fresh vmia.wasm using pure async fetch() (ZERO SharedArrayBuffer / Atomics.wait).
// Use a small 64 KiB headBytes to force multiple real runtime INSTANCE_STEP_WAIT cooperative faults!
let out2 = '';
let fetchReqs = 0;
let fetchBytes = 0;
const vm2 = await Vmia.load(mod, {
  stdout(chunk) {
    out2 += new TextDecoder().decode(chunk);
  },
  stderr(chunk) {
    process.stderr.write(chunk);
  },
});
vm2.image('alpine', packBytes);
vm2.snapshotSourceAsync(snapBytes.length, async (offset, length) => {
  const end = offset + length - 1;
  const headers = {Range: `bytes=${offset}-${end}`};
  if (etag) headers['If-Match'] = etag;
  const res = await fetch(snapUrl, {headers});
  if (res.status !== 206) throw new Error(`expected 206 Partial Content, got ${res.status}`);
  const buf = new Uint8Array(await res.arrayBuffer());
  fetchReqs++;
  fetchBytes += buf.length;
  return buf;
}, {headBytes: 65536});

const t0 = performance.now();
const status2 = await vm2.run(['restore', '--lazy', '--remap', '/', '--root', 'alpine', 'cos://nosab-async.snap']);
const dtMs = (performance.now() - t0).toFixed(1);
const stats = vm2.asyncSnapshotStats();

if (status2 !== 0) {
  throw new Error(`stage 2 async restore failed: status=${status2}\nstdout:\n${out2}`);
}
if (!out2.includes('tick 4 sum=170') || !out2.includes('chk=') || !out2.includes('done sum=935')) {
  throw new Error(`stage 2 unexpected output:\n${out2}`);
}
if (stats.suspends <= 0) {
  throw new Error(`expected cooperative INSTANCE_STEP_WAIT suspends > 0, got ${stats.suspends}`);
}

console.log(
  `tests/snapshot-lazy (wasm-async-nosab): ok (snap=${snapBytes.length}B, reqs=${fetchReqs}, ` +
  `bytes=${fetchBytes}B, suspends=${stats.suspends}, cached_blocks=${stats.cachedBlocks}, ${dtMs}ms)`
);
