// The file calls of every thread of a native wasm32 program on vmia-mt.wasm: paths, vectors, names
// and contents arrive in the kernel and come back (runtime/embed/js/guest_mirror.mjs), while the
// program's memory grows.
//
// Usage: node tests/wasm/native_wasm_thread_files.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR
import {execFileSync} from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaPath, sdk, out] = process.argv;
if (!vmiaPath || !sdk || !out) {
  console.error('usage: node tests/wasm/native_wasm_thread_files.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR');
  process.exit(2);
}
const here = path.dirname(new URL(import.meta.url).pathname);
const root = path.join(out, 'root'), pack = path.join(out, 'root.pack');
fs.rmSync(out, {recursive: true, force: true});
for (const dir of ['bin', 'tmp']) fs.mkdirSync(path.join(root, dir), {recursive: true});
execFileSync(path.join(sdk, 'bin/wasm32-vmia-musl-cc'),
             ['-O2', '-pthread', path.join(here, 'thread_files.c'), '-o', path.join(root, 'bin/thread_files')], {stdio: 'inherit'});
execFileSync('python3', [path.join(here, '../../runtime/tools/pack_rootfs.py'), root, pack], {stdio: 'inherit'});

const wasm = fs.readFileSync(vmiaPath), image = fs.readFileSync(pack);
const text = new TextDecoder();
async function run(...args) { // the kernel's memory when the program is done: it never shrinks
  let output = '';
  const write = bytes => { output += text.decode(bytes); };
  const vm = await Vmia.load(wasm, {stdout: write, stderr: write, workers: 2});
  vm.image('root', image);
  const status = await vm.run(['run', '--root', 'root', '/bin/thread_files', ...args]);
  if (status !== 0 || output !== 'files right\n') {
    console.error(`FAIL thread_files ${args.join(' ')}: status ${status}, ${JSON.stringify(output.slice(0, 600))}`);
    process.exit(1);
  }
  return vm.memoryStats().linearBytes;
}
for (const threads of ['1', '2', '4', '8', '8', '8']) await run(threads, '100');
// The kernel's copy of the guest's memory holds what the calls use now, not all that they ever used.
await run('4', '100', 'through', 'held');
const few = await run('4', '10', 'through'), many = await run('4', '600', 'through');
if (many - few > 16 << 20) {
  console.error(`FAIL thread_files: 150 MiB read and written left ${(many - few) >> 20} MiB more in the kernel's memory`);
  process.exit(1);
}
console.log(`PASS native_wasm_thread_files: 1 to 8 threads, 100 rounds each; 150 MiB through the kernel +${(many - few) >> 20} MiB`);
process.exit(0);
