// The WASI calls of vmia-mt.wasm's helper workers (embed/js/wasi.mjs), with every pointer above
// 2 GiB of the memory, where WebAssembly hands JavaScript a negative number.
//   node worker_wasi.mjs
import assert from 'node:assert/strict';
import {workerWasi} from '../../runtime/embed/js/wasi.mjs';

const memory = new WebAssembly.Memory({initial: 40000, maximum: 65536, shared: true});
const out = [];
const wasi = workerWasi(memory, id => 0x0102030405060708n + BigInt(id), (fd, bytes) => out.push([fd, Buffer.from(bytes).toString()]));
const view = new DataView(memory.buffer), bytes = new Uint8Array(memory.buffer);

for (const base of [0x10000, 0x7fff8000, 0x90000000]) {
  const at = offset => (base + offset) | 0; // as an i32 comes
  assert.equal(wasi.clock_time_get(1, 1n, at(0)), 0);
  assert.equal(view.getBigUint64(base, true), 0x0102030405060709n);
  assert.equal(wasi.clock_time_get(7, 1n, at(0)), 28);

  // More than one getRandomValues takes; nothing past the end.
  assert.equal(wasi.random_get(at(16), 100000), 0);
  for (const place of [16, 16 + 65536, 16 + 100000 - 32]) assert(bytes.slice(base + place, base + place + 32).some(b => b));
  assert(bytes.slice(base + 16 + 100000, base + 16 + 100064).every(b => !b));

  'one two'.split('').forEach((c, i) => { bytes[base + 0x20000 + i] = c.charCodeAt(0); });
  [base + 0x20000, 3, base + 0x20003, 4].forEach((word, i) => view.setUint32(base + 0x30000 + 4 * i, word, true));
  out.length = 0;
  assert.equal(wasi.fd_write(2, at(0x30000), 2, at(0x30020)), 0);
  assert.deepEqual(out, [[2, 'one two']]);
  assert.equal(view.getUint32(base + 0x30020, true), 7);
  assert.equal(wasi.fd_write(3, at(0x30000), 2, at(0x30020)), 8);
  assert.equal(workerWasi(memory, () => 0n).fd_write(1, at(0x30000), 2, at(0x30020)), 0); // nobody listens

  bytes.fill(0xff, base + 0x40000, base + 0x40020);
  assert.equal(wasi.fd_fdstat_get(1, at(0x40000)), 0);
  assert.deepEqual([...bytes.slice(base + 0x40000, base + 0x4001a)], [2, ...Array(23).fill(0), 255, 255]);
  assert.equal(wasi.environ_sizes_get(at(0x40000), at(0x40004)), 0);
  assert.equal(view.getBigUint64(base + 0x40000, true), 0n);
}
console.log('worker wasi: ok');
