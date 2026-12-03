// Guest workload for tests/perf/bench.py (app.node): JSON round trips and a hot loop, which the
// JIT compiles; prints the milliseconds each part took.
'use strict';

let start = process.hrtime.bigint();
let text = '';
for (let i = 0; i < 2000; ++i) {
  const value = { id: i, name: `item-${i}`, tags: ['a', 'b', String(i % 7)], nested: { x: i * 1.5 } };
  text = JSON.stringify(JSON.parse(JSON.stringify(value)));
}
const json = Number(process.hrtime.bigint() - start) / 1e6;

start = process.hrtime.bigint();
let acc = 0;
for (let i = 0; i < 20000000; ++i) acc = (acc + i * 31) % 1000003;
const loop = Number(process.hrtime.bigint() - start) / 1e6;

console.log(`node-json ${json.toFixed(1)} ms ${text.length}`);
console.log(`node-loop ${loop.toFixed(1)} ms ${acc}`);
