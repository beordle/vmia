// The live JIT's memory stays bounded (refactor/39-aot.md, section 10.14): jit_churn.c keeps making
// new code hot, and the JavaScript heap of the process that runs vmia.wasm must stay under a bound
// that does not grow with the number of modules made. Before section 10.14 V8 12.4 (Node 22) kept
// every module that imported the blocks' table, each with a copy of the table's dispatch entries,
// and this program ran out of JavaScript heap (Node's default limit, about 8 GiB on the machine
// it was measured on). Its output must be the native run's (EXPECTED), or
// without one, the interpreter's (--debug aot=off).
//
//   node jit_churn.mjs vmia.wasm PACK EXPECTED|-
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, packPath, expectedPath] = process.argv.slice(2);
const worker = await WebAssembly.compile(readFileSync(wasmPath));
const pack = readFileSync(packPath);
const decoder = new TextDecoder();
const MiB = 1 << 20;

async function run(options) {
  let out = '', err = '', heap = 0;
  const sample = () => { heap = Math.max(heap, process.memoryUsage().heapUsed); };
  const timer = setInterval(sample, 25);
  const vm = await Vmia.load(worker, {
    stdout: bytes => { out += decoder.decode(bytes); },
    stderr: bytes => { err += decoder.decode(bytes); },
  });
  vm.image('root', pack);
  const began = performance.now();
  const status = await vm.run(['run', '--debug', 'aot=stats', ...options, 'root', '/jit_churn']);
  const seconds = (performance.now() - began) / 1000;
  sample();
  clearInterval(timer);
  assert.equal(status, 0, err);
  const jit = /vmia: jit: (\d+) modules made, (\d+) kept \((\d+) bytes, at most (\d+) of (\d+)\), (\d+) let go of unnamed, (\d+) evicted/.exec(err);
  const [made, kept, bytes, peak, budget, collected, evicted] = jit ? jit.slice(1).map(Number) : [];
  return {out, heap, seconds, made, kept, bytes, peak, budget, collected, evicted};
}

const expected = expectedPath !== '-' ? readFileSync(expectedPath, 'utf8')
                                      : (await run(['--debug', 'aot=off'])).out;
// Bounds: two to three times what Node 22 used on x86-64 Linux (2026-12-19: 42 to 51 MiB with the
// default budget, kept under it by letting go of unnamed modules alone, and 12 to 14 MiB with
// 4 MiB, which also evicts).
for (const {name, options, heap} of [
  {name: 'default budget', options: [], heap: 112},
  {name: '4 MiB budget', options: ['--debug', 'jit-budget=4'], heap: 32},
]) {
  const r = await run(options);
  assert.equal(r.out, expected, name);
  assert.ok(r.made > 5000, `${name}: only ${r.made} modules made`);
  assert.ok(r.peak <= r.budget, `${name}: ${r.peak} bytes kept, over ${r.budget}`);
  if (options.length) assert.ok(r.evicted > 0 && r.collected > 0, `${name}: nothing let go of`);
  assert.ok(r.heap <= heap * MiB, `${name}: JavaScript heap ${(r.heap / MiB).toFixed(0)} MiB, over ${heap}`);
  console.log(`wasm: jit churn, ${name}: ${r.made} modules made, ${r.collected} unnamed and ${r.evicted} evicted ` +
              `let go of, heap at most ${(r.heap / MiB).toFixed(0)} MiB (bound ${heap}), ${r.seconds.toFixed(1)} s ok`);
}
