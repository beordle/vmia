// Guest workload for tests/perf/bench.py (mt.node, mt.node-warmup): four threads of one node
// process run code at once. Each round starts four workers (worker_threads: a V8 isolate and a
// thread each, which compile their JavaScript anew) that run the same mix (JSON, regular
// expressions, strings, sorting, maps) on data of their own. The first round finds the engine's own
// code new too, needed by four threads together. Prints the first round's milliseconds (the
// warm-up) and the median of the rounds after the second (the steady state).
'use strict';

const { Worker, isMainThread, parentPort, workerData } = require('worker_threads');

const THREADS = 4;
const ROUNDS = 6;

function work(seed) {
  let acc = seed;
  const items = [];
  for (let i = 0; i < 1500; ++i) items.push({ id: i, name: (i * 31 + seed).toString(36), tags: [i % 7, i % 11] });
  const text = JSON.stringify(items);
  acc += JSON.parse(text).length;
  for (const m of text.matchAll(/"name":"([a-z0-9]+)"/g)) acc += m[1].length;
  const words = text.split(/[^a-z]+/).filter((w) => w.length > 1);
  const counts = new Map();
  for (const w of words) counts.set(w, (counts.get(w) || 0) + 1);
  acc += counts.size;
  const numbers = Array.from({ length: 25000 }, (_, i) => (i * 2654435761 + seed) % 100003);
  numbers.sort((a, b) => a - b);
  acc += numbers[numbers.length >> 1];
  return acc % 1000003;
}

if (!isMainThread) {
  parentPort.postMessage(work(workerData));
} else {
  const runRound = (r) => Promise.all(Array.from({ length: THREADS }, (_, t) => new Promise((resolve, reject) => {
    const worker = new Worker(__filename, { workerData: r * THREADS + t });
    worker.once('message', resolve);
    worker.once('error', reject);
  })));
  (async () => {
    const times = [];
    let check = 0;
    for (let r = 0; r < ROUNDS; ++r) {
      const start = process.hrtime.bigint();
      for (const v of await runRound(r)) check = (check + v) % 1000003;
      times.push(Number(process.hrtime.bigint() - start) / 1e6);
    }
    const steady = times.slice(2).sort((a, b) => a - b);
    console.log(`node-mt-warmup ${times[0].toFixed(2)}`);
    console.log(`node-mt ${steady[steady.length >> 1].toFixed(2)}`);
    console.log(`check ${check}`);
  })();
}
