// The locks and conditions of native wasm32 programs whose threads wait for each other all the time (vmia_futex in
// musl-arch/vmia_musl_bridge.c).
//
// Usage: node tests/wasm/native_wasm_thread_futex.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR
import {execFileSync} from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaPath, sdk, out] = process.argv;
if (!vmiaPath || !sdk || !out) {
  console.error('usage: node tests/wasm/native_wasm_thread_futex.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR');
  process.exit(2);
}
const here = path.dirname(new URL(import.meta.url).pathname);
const root = path.join(out, 'root'), pack = path.join(out, 'root.pack');
fs.rmSync(out, {recursive: true, force: true});
for (const dir of ['bin', 'tmp']) fs.mkdirSync(path.join(root, dir), {recursive: true});
execFileSync(path.join(sdk, 'bin/wasm32-vmia-musl-cc'),
             ['-O2', '-pthread', path.join(here, 'thread_futex.c'), '-o', path.join(root, 'bin/thread_futex')], {stdio: 'inherit'});
execFileSync('python3', [path.join(here, '../../runtime/tools/pack_rootfs.py'), root, pack], {stdio: 'inherit'});

const wasm = fs.readFileSync(vmiaPath), image = fs.readFileSync(pack);
const text = new TextDecoder();
const times = [];
for (const threads of ['1', '2', '4', '8']) {
  let output = '';
  const write = bytes => { output += text.decode(bytes); };
  const vm = await Vmia.load(wasm, {stdout: write, stderr: write, workers: 2});
  vm.image('root', image);
  const status = await vm.run(['run', '--root', 'root', '/bin/thread_futex', threads, '16000']);
  const took = /^nobody was lost, (\d+) ms\n$/.exec(output)?.[1];
  if (status !== 0 || took === undefined) {
    console.error(`FAIL thread_futex with ${threads} threads: status ${status}, ${JSON.stringify(output.slice(0, 600))}`);
    process.exit(1);
  }
  times.push(`${threads}: ${took} ms`);
}
console.log(`PASS native_wasm_thread_futex: 16000 rounds in each of so many threads: ${times.join(', ')}`);
process.exit(0);
