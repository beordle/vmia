// Guest workload for tests/perf/bench.py (mt.jsc, mt.jsc-warmup): four threads of one
// JavaScriptCore shell (`jsc`, WebKit's engine and JITs) run code at once. The shell has no Worker;
// its test262 agents ($262.agent.start) are threads with a VM each, which compile their JavaScript
// anew. Each round starts four agents that run the same Octane-style mix (objects and virtual calls
// as in Richards, a constraint-like propagation, integer arithmetic as in crypto, regular
// expressions, strings, sorting) on data of their own. Prints the first round's milliseconds (the
// warm-up) and the median of the rounds after the second (the steady state).

const THREADS = 4;
const ROUNDS = 6;

const WORK = `
function work(seed) {
  let acc = seed;
  // Objects and calls through a prototype chain (Richards-like).
  class Task { constructor(id, next) { this.id = id; this.next = next; this.count = 0; } run(x) { this.count += x & 3; return this.next; } }
  class Idle extends Task { run(x) { this.count += 1; return this.next; } }
  class Work extends Task { run(x) { this.count += (x * 7) & 15; return this.next; } }
  let tasks = null;
  for (let i = 0; i < 64; ++i) tasks = i % 3 === 0 ? new Idle(i, tasks) : i % 3 === 1 ? new Work(i, tasks) : new Task(i, tasks);
  let last = tasks; while (last.next) last = last.next; last.next = tasks;
  let t = tasks;
  for (let i = 0; i < 60000; ++i) t = t.run(i);
  for (let u = tasks, n = 0; n < 64; ++n, u = u.next) acc += u.count;
  // Propagation over a chain of variables (DeltaBlue-like).
  const vars = Array.from({ length: 300 }, (_, i) => ({ value: i, stay: i % 17 === 0 }));
  for (let pass = 0; pass < 40; ++pass)
    for (let i = 1; i < vars.length; ++i) if (!vars[i].stay) vars[i].value = (vars[i - 1].value * 3 + pass) % 1009;
  acc += vars[vars.length - 1].value;
  // Integer arithmetic (crypto-like).
  let a = seed | 1, b = 0x9e3779b9 | 0;
  for (let i = 0; i < 100000; ++i) { a = Math.imul(a ^ (a >>> 15), 0x85ebca6b) + b | 0; b = (b + (a & 0xffff)) | 0; }
  acc += a & 0xffff;
  // Strings and regular expressions.
  const parts = [];
  for (let i = 0; i < 2000; ++i) parts.push((i * 31 + seed).toString(36) + '-' + i);
  const text = parts.join(' ');
  for (const m of text.matchAll(/([a-z0-9]+)-(\\d+)/g)) acc += m[1].length + (m[2] | 0);
  // Sorting.
  const numbers = Array.from({ length: 20000 }, (_, i) => (i * 2654435761 + seed) % 100003);
  numbers.sort((x, y) => x - y);
  acc += numbers[numbers.length >> 1];
  return acc % 1000003;
}
$262.agent.receiveBroadcast(function () {
  $262.agent.report(String(work(SEED)));
  $262.agent.leaving();
});
`;

function round(r) {
  for (let t = 0; t < THREADS; ++t) $262.agent.start(`const SEED = ${r * THREADS + t};` + WORK);
  $262.agent.broadcast(new SharedArrayBuffer(8));
  let check = 0;
  for (let got = 0; got < THREADS;) {
    const report = $262.agent.getReport();
    if (report === null) { $262.agent.sleep(1); continue; }
    check = (check + Number(report)) % 1000003;
    ++got;
  }
  return check;
}

const times = [];
let check = 0;
for (let r = 0; r < ROUNDS; ++r) {
  const start = preciseTime();
  check = (check + round(r)) % 1000003;
  times.push((preciseTime() - start) * 1000);
}
const steady = times.slice(2).sort((x, y) => x - y);
print(`jsc-mt-warmup ${times[0].toFixed(2)}`);
print(`jsc-mt ${steady[steady.length >> 1].toFixed(2)}`);
print(`check ${check}`);
