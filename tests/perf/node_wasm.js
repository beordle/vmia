// Guest workload for tests/perf/bench.py (jit.wasm, jit.wasm-warmup): code V8 writes for
// WebAssembly. Each round builds a new module (its bytes made here, with constants that differ
// from round to round), which V8 compiles with Liftoff, its baseline compiler, and compiles again
// with TurboFan as the functions get hot (tier-up, in background threads, then patched into the
// module's jump table). Prints the first round's milliseconds (the warm-up) and the median of the
// rounds after the fifth (the steady state).
'use strict';

const ROUNDS = 25;
const FUNCTIONS = 32;

function uleb(n) {
  const out = [];
  do {
    let b = n & 0x7f;
    n >>>= 7;
    if (n) b |= 0x80;
    out.push(b);
  } while (n);
  return out;
}

function sleb(n) {
  const out = [];
  for (;;) {
    const b = n & 0x7f;
    n >>= 7;
    if ((n === 0 && !(b & 0x40)) || (n === -1 && (b & 0x40))) {
      out.push(b);
      return out;
    }
    out.push(b | 0x80);
  }
}

function section(id, bytes) { return [id, ...uleb(bytes.length), ...bytes]; }
function vec(items) { return [...uleb(items.length), ...items.flat()]; }
function name(s) { return [...uleb(s.length), ...Buffer.from(s)]; }

// f(x): y = x; x times: y = (y * a + b) % 1000003 (wrapping, signed); return y. Locals: 1 the
// counter, 2 y.
function body(a, b) {
  const code = [
    1, 2, 0x7f,                      // two locals i32
    0x20, 0, 0x21, 2,                // y = x
    0x02, 0x40, 0x03, 0x40,          // block, loop
    0x20, 1, 0x20, 0, 0x4e, 0x0d, 1, // leave the block when counter >= x
    0x20, 2, 0x41, ...sleb(a), 0x6c, 0x41, ...sleb(b), 0x6a, 0x41, ...sleb(1000003), 0x6f, 0x21, 2,
    0x20, 1, 0x41, 1, 0x6a, 0x21, 1, // ++counter
    0x0c, 0, 0x0b, 0x0b,             // br 0, end loop, end block
    0x20, 2, 0x0b,                   // return y
  ];
  return [...uleb(code.length), ...code];
}

function module(round) {
  const type = section(1, vec([[0x60, 1, 0x7f, 1, 0x7f]]));
  const funcs = section(3, vec(Array.from({ length: FUNCTIONS }, () => [0])));
  const exports = section(7, vec(Array.from({ length: FUNCTIONS }, (_, k) => [...name('f' + k), 0, ...uleb(k)])));
  const code = section(10, vec(Array.from({ length: FUNCTIONS }, (_, k) => body(k + 3 + round * 7, round + 1))));
  return new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...type, ...funcs, ...exports, ...code]);
}

const times = [];
let check = 0;
for (let r = 0; r < ROUNDS; ++r) {
  const start = process.hrtime.bigint();
  const instance = new WebAssembly.Instance(new WebAssembly.Module(module(r)));
  for (let k = 0; k < FUNCTIONS; ++k) {
    const f = instance.exports['f' + k];
    for (let i = 0; i < 2000; ++i) check = (check + f(i % 64)) % 1000003;
  }
  times.push(Number(process.hrtime.bigint() - start) / 1e6);
}
const steady = times.slice(5).sort((a, b) => a - b);
console.log(`wasm-jit-warmup ${times[0].toFixed(2)} ms ${check}`);
console.log(`wasm-jit ${steady[steady.length >> 1].toFixed(2)} ms ${ROUNDS - 5}`);
