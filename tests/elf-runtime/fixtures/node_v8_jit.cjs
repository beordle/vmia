const { performance } = require('node:perf_hooks');

function compute(value, rounds) {
  for (let index = 0; index < rounds; index++) {
    value = (Math.imul(value ^ (value >>> 13), 1664525) + 1013904223) | 0;
  }
  return value >>> 0;
}

for (let index = 0; index < 100; index++) compute(index, 10000);
const nanosecondsPerIteration = [];
const checksums = [];
const rounds = 20000000;
for (let seed = 1; seed <= 3; seed++) {
  const start = performance.now();
  checksums.push(compute(seed, rounds));
  nanosecondsPerIteration.push((performance.now() - start) * 1e6 / rounds);
}

let wasm = null;
if (typeof WebAssembly === 'object') {
  // A single exported function "answer" with body i32.const 42.
  const bytes = Uint8Array.from([
    0, 97, 115, 109, 1, 0, 0, 0, 1, 5, 1, 96, 0, 1, 127, 3, 2, 1, 0,
    7, 10, 1, 6, 97, 110, 115, 119, 101, 114, 0, 0, 10, 6, 1, 4, 0, 65, 42, 11,
  ]);
  wasm = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports.answer();
}

console.log('ELF NODE V8 ' + JSON.stringify({
  platform: process.platform,
  arch: process.arch,
  node: process.version,
  v8: process.versions.v8,
  nanosecondsPerIteration,
  checksums,
  wasm,
}));
