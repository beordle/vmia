// The threads of a native wasm32 program on vmia-mt.wasm (runtime/embed/js/thread_spawner.mjs): one
// may start another and sleep until it ends, there may be more than the workers kept for reuse, and
// what a thread used in the kernel's memory goes to the next.
//
// Usage: node tests/wasm/native_wasm_thread_spawn.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR
import {execFileSync} from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaPath, sdk, out] = process.argv;
if (!vmiaPath || !sdk || !out) {
  console.error('usage: node tests/wasm/native_wasm_thread_spawn.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR');
  process.exit(2);
}
const here = path.dirname(new URL(import.meta.url).pathname);
const root = path.join(out, 'root'), pack = path.join(out, 'root.pack');
fs.rmSync(out, {recursive: true, force: true});
fs.mkdirSync(path.join(root, 'bin'), {recursive: true});
execFileSync(path.join(sdk, 'bin/wasm32-vmia-musl-cc'),
             ['-O2', '-pthread', '-Wl,-z,stack-size=65536', path.join(here, 'thread_spawn.c'), '-o', path.join(root, 'bin/thread_spawn')],
             {stdio: 'inherit'});
execFileSync('python3', [path.join(here, '../../runtime/tools/pack_rootfs.py'), root, pack], {stdio: 'inherit'});

const wasm = fs.readFileSync(vmiaPath), image = fs.readFileSync(pack);
const text = new TextDecoder();
const run = async (...args) => {
  let output = '';
  const write = bytes => { output += text.decode(bytes); };
  const vm = await Vmia.load(wasm, {stdout: write, stderr: write, workers: 2});
  vm.image('root', image);
  const status = await vm.run(['run', '--root', 'root', '/bin/thread_spawn', ...args]);
  if (status !== 0 || output !== `ran ${args[1]}\n`) {
    console.error(`FAIL thread_spawn ${args.join(' ')}: status ${status}, ${JSON.stringify(output)}`);
    process.exit(1);
  }
  return vm.memoryStats().linearBytes;
};
await run('nested', '24');
await run('wide', '40');
await run('detach', '200');
const few = await run('churn', '20'), many = await run('churn', '400');
if (many - few > 1 << 20) { // Each thread's kernel stack is 256 KiB.
  console.error(`FAIL thread_spawn: 380 more threads, one after another, left ${(many - few) >> 10} KiB in the kernel's memory`);
  process.exit(1);
}
console.log(`PASS native_wasm_thread_spawn: 24 nested, 40 at once, 200 detached, 400 in turn (kernel +${(many - few) >> 10} KiB)`);
