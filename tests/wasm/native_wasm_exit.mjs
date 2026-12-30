// A native wasm32 C++ program ends when it says so, or crashes, on its main thread and on another one
// that the main thread sleeps for: no `catch (...)` of its own keeps it from it (embed/js/guest_exit.mjs).
//
// Usage: node tests/wasm/native_wasm_exit.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR
import {execFileSync} from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaPath, sdk, out] = process.argv;
if (!vmiaPath || !sdk || !out) {
  console.error('usage: node tests/wasm/native_wasm_exit.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR');
  process.exit(2);
}
const here = path.dirname(new URL(import.meta.url).pathname);
const root = path.join(out, 'root'), pack = path.join(out, 'root.pack');
fs.rmSync(out, {recursive: true, force: true});
fs.mkdirSync(path.join(root, 'bin'), {recursive: true});
execFileSync(path.join(sdk, 'bin/wasm32-vmia-musl-c++'),
             ['-O2', '-pthread', '-fwasm-exceptions', path.join(here, 'exit.cpp'), '-o', path.join(root, 'bin/exit')], {stdio: 'inherit'});
execFileSync('python3', [path.join(here, '../../runtime/tools/pack_rootfs.py'), root, pack], {stdio: 'inherit'});

const wasm = fs.readFileSync(vmiaPath), image = fs.readFileSync(pack);
const text = new TextDecoder();
const stuck = setTimeout(() => {
  console.error('FAIL native_wasm_exit: a program did not end');
  process.exit(1);
}, 60000);
let failed = 0;
for (const nativeWasmInstrument of [true, false])
 for (const thread of ['main', 'other'])
  for (const [how, expected] of [['exit', 7], ['abort', null], ['trap', null], ['terminate', null]]) {
    let output = '';
    const write = bytes => { output += text.decode(bytes); };
    const vm = await Vmia.load(wasm, {stdout: write, stderr: write, workers: 2, nativeWasmInstrument});
    vm.image('root', image);
    const status = await vm.run(['run', '--root', 'root', '/bin/exit', thread, how]);
    const kernel = vm.memoryStats().linearBytes >> 20;
    console.log(`${thread} ${how}${nativeWasmInstrument ? '' : ', not instrumented'}: status ${status}, kernel ${kernel} MiB, ${JSON.stringify(output.slice(0, 80))}`);
    if (expected === null ? status === 0 : status !== expected) ++failed;
    // What the program itself says: nothing, but for std::terminate's one line.
    const said = output.split('vmia: ')[0];
    if (said !== (how === 'terminate' ? 'libc++abi: terminating\n' : '') || kernel > 100) ++failed;
  }
clearTimeout(stuck);
if (failed) {
  console.error('FAIL native_wasm_exit');
  process.exit(1);
}
console.log('PASS native_wasm_exit');
process.exit(0);
