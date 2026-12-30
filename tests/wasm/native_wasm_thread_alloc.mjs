// The memory of native wasm32 programs whose threads allocate at once (musl-arch/vmia_thread_cache.c).
//
// Usage: node tests/wasm/native_wasm_thread_alloc.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR
import {execFileSync} from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaPath, sdk, out] = process.argv;
if (!vmiaPath || !sdk || !out) {
  console.error('usage: node tests/wasm/native_wasm_thread_alloc.mjs VMIA_MT_WASM MUSL_SDK_DIR OUT_DIR');
  process.exit(2);
}
const here = path.dirname(new URL(import.meta.url).pathname);
const root = path.join(out, 'root'), pack = path.join(out, 'root.pack');
fs.rmSync(out, {recursive: true, force: true});
for (const dir of ['bin', 'tmp']) fs.mkdirSync(path.join(root, dir), {recursive: true});
execFileSync(path.join(sdk, 'bin/wasm32-vmia-musl-cc'),
             ['-O2', '-pthread', path.join(here, 'thread_alloc.c'), '-o', path.join(root, 'bin/thread_alloc')], {stdio: 'inherit'});
execFileSync('python3', [path.join(here, '../../runtime/tools/pack_rootfs.py'), root, pack], {stdio: 'inherit'});

const wasm = fs.readFileSync(vmiaPath), image = fs.readFileSync(pack);
const text = new TextDecoder();
const times = [];
let limit = 0;
for (const threads of ['1', '2', '4', '8']) {
  let output = '';
  const write = bytes => { output += text.decode(bytes); };
  const vm = await Vmia.load(wasm, {stdout: write, stderr: write, workers: 2});
  vm.image('root', image);
  // The last run is on a host that refuses the memory the program was linked for: it gets what is left.
  const Memory = WebAssembly.Memory, linked = limit;
  const allowed = threads === '8' ? linked / 65536 / 2 : Infinity;
  WebAssembly.Memory = new Proxy(Memory, {
    construct(target, [descriptor]) {
      if (descriptor.shared && descriptor.maximum > allowed && descriptor.maximum <= linked / 65536)
        throw new RangeError('could not allocate memory');
      return new target(descriptor);
    },
  });
  const watch = setInterval(() => { limit = vm.programMemory.limit || limit; }, 5);
  const status = await vm.run(['run', '--root', 'root', '/bin/thread_alloc', threads, '200000']);
  clearInterval(watch);
  WebAssembly.Memory = Memory;
  if (threads === '8' && !(limit > 0 && limit <= linked / 2)) {
    console.error(`FAIL thread_alloc: a limit of ${limit} where the host allows half of ${linked}`);
    process.exit(1);
  }
  const took = /^blocks right, (\d+) ms\n$/.exec(output)?.[1];
  if (status !== 0 || took === undefined) {
    console.error(`FAIL thread_alloc with ${threads} threads: status ${status}, ${JSON.stringify(output.slice(0, 600))}`);
    process.exit(1);
  }
  times.push(`${threads}: ${took} ms`);
}
console.log(`PASS native_wasm_thread_alloc: 200000 rounds in each of so many threads: ${times.join(', ')}`);
process.exit(0);
