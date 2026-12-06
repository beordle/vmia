// Guest workload for tests/perf/bench.py (jit.node, jit.node-warmup): code V8 writes at run time.
// Each round makes new functions from source (each one compiled, and the hot ones compiled again
// by the optimizing tiers) and sends objects of many shapes through the same call sites (inline
// caches that V8 patches as they see new shapes). Prints the first round's milliseconds (the
// warm-up: everything compiled for the first time) and the median of the rounds after the fifth
// (the steady state, where each round still makes new code).
'use strict';

const ROUNDS = 25;

function shapes(round) {
  const objects = [];
  for (let s = 0; s < 24; ++s) {
    const o = {};
    for (let f = 0; f <= s % 8; ++f) o['f' + ((f + s) % 11)] = f + round;
    o.value = s;
    objects.push(o);
  }
  return objects;
}

function readValue(o) { return o.value; }

function round(r) {
  let acc = 0;
  for (let k = 0; k < 40; ++k) {
    // A new function each time: new bytecode, and machine code once it gets hot.
    const f = new Function('x', `let y = x; for (let i = 0; i < 8; ++i) y = (y * ${k + 3} + ${r}) % 1000003; return y;`);
    for (let i = 0; i < 3000; ++i) acc = (acc + f(i)) % 1000003;
  }
  const objects = shapes(r);
  for (let i = 0; i < 60000; ++i) acc = (acc + readValue(objects[i % objects.length])) % 1000003;
  return acc;
}

const times = [];
let check = 0;
for (let r = 0; r < ROUNDS; ++r) {
  const start = process.hrtime.bigint();
  check = (check + round(r)) % 1000003;
  times.push(Number(process.hrtime.bigint() - start) / 1e6);
}
const steady = times.slice(5).sort((a, b) => a - b);
console.log(`node-jit-warmup ${times[0].toFixed(2)} ms ${check}`);
console.log(`node-jit ${steady[steady.length >> 1].toFixed(2)} ms ${ROUNDS - 5}`);
