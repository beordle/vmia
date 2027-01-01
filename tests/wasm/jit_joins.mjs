// A program whose hot code the live JIT made a part at a time goes on in one module (refactor/39-aot.md,
// section 10.25): jit_joins.c's last loop goes from part to part for every few blocks it runs, and
// each time that is another module the registers are written back and read again. What is counted
// (--debug aot=stats) is how often a run of 16384 blocks ends in another module than it began in; it
// does not depend on the machine. Its output must be the native run's (EXPECTED), or without one the
// interpreter's.
//
//   node jit_joins.mjs vmia.wasm PACK EXPECTED|-
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, packPath, expectedPath] = process.argv.slice(2);
const worker = await WebAssembly.compile(readFileSync(wasmPath));
const pack = readFileSync(packPath);
const decoder = new TextDecoder();

async function run(options) {
  let out = '', err = '';
  const vm = await Vmia.load(worker, {
    stdout: bytes => { out += decoder.decode(bytes); },
    stderr: bytes => { err += decoder.decode(bytes); },
  });
  vm.image('root', pack);
  const status = await vm.run(['run', ...options, 'root', '/jit_joins']);
  assert.equal(status, 0, err);
  return {out, err};
}

const expected = expectedPath !== '-' ? readFileSync(expectedPath, 'utf8') : (await run(['--debug', 'aot=off'])).out;
const {out, err} = await run(['--debug', 'aot=stats']);
assert.equal(out, expected);
const stats = /(\d+) modules made.* (\d+) of (\d+) runs went from one to another/.exec(err);
assert.ok(stats, err);
const [made, apart, runs] = stats.slice(1).map(Number);
assert.ok(made > 16, `only ${made} modules made: the parts are not apart to begin with`);
assert.ok(runs > 2000, `only ${runs} runs`);
// 2026-12-31: 75 of 8566, and 2578 when the modules are not put together for it.
assert.ok(apart * 20 < runs, `${apart} of ${runs} runs went from one module to another: they are not put together`);
console.log(`wasm: jit joins: ${made} modules made, ${apart} of ${runs} runs went from one to another ok`);
