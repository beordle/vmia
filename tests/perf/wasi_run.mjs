// Runs a plain WASI (preview 1) command module in Node's own WASI (node:wasi), for tests/perf/bench.py's
// "same source, five ways" set (README.md, "Same source, five ways"): the plain-WebAssembly
// reference, in the same V8 as vmia.wasm.
//
//   node --no-warnings wasi_run.mjs MODULE.wasm [ARG...]
//
// The module sees no directories and the given arguments; its exit status is this process's.
import {readFileSync} from 'node:fs';
import {WASI} from 'node:wasi';

const [file, ...rest] = process.argv.slice(2);
if (!file) {
  process.stderr.write('usage: node wasi_run.mjs MODULE.wasm [ARG...]\n');
  process.exit(2);
}
const wasi = new WASI({version: 'preview1', args: [file, ...rest], env: {}, returnOnExit: true});
const module = await WebAssembly.compile(readFileSync(file));
const instance = await WebAssembly.instantiate(module, wasi.getImportObject());
process.exitCode = wasi.start(instance);
