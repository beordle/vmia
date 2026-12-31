// A guest snapshotted by vmia.wasm where it prints "ready", and restored in another vmia.wasm, at once
// and lazily (--lazy), from memory and from a source that answers later: what the restored guest prints must be what the same program printed natively
// after its "ready" line (refactor/11-snapshot.md). tests/wasm/run.sh runs it (check V).
//
//   node tests/wasm/snapshot_ready.mjs VMIA_WASM PACK WANT PROGRAM [ARG...]
//
// PACK is a rootfs pack that holds PROGRAM; WANT the native run's output, "ready" and what follows.
// The snapshot is taken between two of the module's steps once "ready" was printed, and that run
// ends there: the program waits after "ready" (a time, which the restored guest's clock goes on
// with), so that the snapshot holds what it held before it went on.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, packPath, wantPath, ...program] = process.argv.slice(2);
if (!program.length) {
  console.error('usage: node tests/wasm/snapshot_ready.mjs VMIA_WASM PACK WANT PROGRAM [ARG...]');
  process.exit(2);
}
const wasm = await WebAssembly.compile(readFileSync(wasmPath));
const pack = readFileSync(packPath);
const want = readFileSync(wantPath, 'utf8');
assert.match(want, /^ready\n/, 'the native run printed no "ready" first');
const after = want.slice('ready\n'.length);

let out = '', errors = '', snapshot = null;
const decoder = new TextDecoder();
const vm = await Vmia.load(wasm, {
  stdout: b => { out += decoder.decode(b, {stream: true}); },
  stderr: b => { errors += decoder.decode(b, {stream: true}); },
});
vm.image('root', pack);
const status = await vm.run(['run', 'root', ...program], {
  onStep() {
    if (!/^ready$/m.test(out)) return false;
    snapshot = vm.snapshot();
    return true;
  },
});
assert.ok(snapshot && snapshot.length > 4096, `no snapshot at "ready" (status ${status}): ${out}${errors}`);
assert.equal(out, 'ready\n', 'the guest printed more than "ready" before its snapshot');

// `later`: from a source that answers later, a page of any site without SharedArrayBuffer (snapshotSourceAsync).
for (const [lazy, later] of [[false, false], [true, false], [false, true], [true, true]]) {
  let output = '', stderr = '';
  const r = await Vmia.load(wasm, {
    stdout: b => { output += decoder.decode(b, {stream: true}); },
    stderr: b => { stderr += decoder.decode(b, {stream: true}); },
  });
  r.image('root', pack);
  if (later) {
    r.snapshotSourceAsync(snapshot.length, async (offset, length) => {
      await new Promise(done => setTimeout(done, 1));
      return snapshot.slice(offset, offset + length);
    }, {headBytes: 16384});
  } else {
    r.snapshotSource(snapshot.length, (offset, length, into) => {
      into.set(snapshot.subarray(Number(offset), Number(offset) + length));
      return 0;
    });
  }
  const result = await r.run(['restore', ...(lazy ? ['--lazy'] : []), '--root', 'root', 'mem://snap']);
  const how = `restored${lazy ? ' lazily' : ''}${later ? ' from a source that answers later' : ''}`;
  assert.equal(result, 0, `${how}: status ${result}\n${output}${stderr}`);
  assert.equal(output, after, `${how}: not what the native run printed after "ready"\n${stderr}`);
  console.log(`wasm: ${program.join(' ')}: ${how}, as natively (snapshot ${snapshot.length} bytes)`);
}
