// The chunks of guest memory that were replaced by equal ones are used again
// (runtime/refactor/34-wasm.md, section 4.0.2): tests/wasm/replaced_chunks.c has some thousands
// replaced, 64 KiB each, and holds a few MiB. Before section 4.0.2 vmia-mt.wasm used none of them
// again, and its memory grew by all of them.
//
//   node replaced_chunks.mjs VMIA.WASM PACK PROGRAM
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, packPath, program] = process.argv.slice(2);
const wasm = await WebAssembly.compile(readFileSync(wasmPath));
const several = WebAssembly.Module.imports(wasm).some(({kind}) => kind === 'memory'); // workers
const CHUNK = 65536, MANY = 64; // so many chunks that wait wake the first worker (host/wasm/memory.c)

let out = '', err = '', waited = 0;
const vm = await Vmia.load(wasm, {
  stdout: bytes => { out += Buffer.from(bytes); }, stderr: bytes => { err += Buffer.from(bytes); },
});
vm.image('root', readFileSync(packPath));
const status = await vm.run(['run', 'root', program], {
  onStep() {
    waited = Math.max(waited, vm.memoryStats().waitingChunksBytes / CHUNK);
    return false;
  },
});
assert.equal(status, 0, out + err);
assert.equal(out, 'REPLACED_CHUNKS_OK\n');
const stats = vm.memoryStats();
const replaced = stats.dedupSavedBytes / CHUNK, waiting = stats.waitingChunksBytes / CHUNK;
const total = (stats.liveChunksBytes + stats.freeChunksBytes + stats.waitingChunksBytes) / CHUNK;
assert.ok(replaced >= 3000, `only ${replaced} chunks were replaced: the check checked nothing`);
assert.ok(total <= replaced / 4, `the pool has ${total} chunks after ${replaced} were replaced: they are not used again`);
assert.ok(waiting < MANY, `${waiting} replaced chunks still wait`);
if (!several) assert.equal(waited, 0);
console.log(`wasm: ${replaced} chunks replaced, the pool has ${total}, at most ${waited} seen waiting, ${waiting} at the end ok`);
process.exit(0); // the workers of a build with several wait for more
