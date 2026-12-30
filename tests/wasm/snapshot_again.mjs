// A guest that was restored lazily and is snapshotted again before it has touched most of its memory: the
// second snapshot holds what the restore has not loaded yet, by itself, or, made as an increment, names
// it in the first one (refactor/11-snapshot.md, "恢复之后再存"). What the guest prints after the second
// snapshot's restore, at once and lazily, must be what the native run printed. check V, tests/wasm/run.sh:
//
//   node tests/wasm/snapshot_again.mjs VMIA_WASM PACK WANT PROGRAM [ARG...]
//
// WANT is the native run's output: "ready", where the first snapshot is taken, "split", where the second
// is, and what follows.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, packPath, wantPath, ...program] = process.argv.slice(2);
if (!program.length) {
  console.error('usage: node tests/wasm/snapshot_again.mjs VMIA_WASM PACK WANT PROGRAM [ARG...]');
  process.exit(2);
}
const wasm = await WebAssembly.compile(readFileSync(wasmPath));
const pack = readFileSync(packPath);
const want = readFileSync(wantPath, 'utf8');
assert.match(want, /^ready\nsplit\n/, 'the native run printed no "ready" and "split" first');
const after = want.slice('ready\nsplit\n'.length);
const FIRST = 'https://example.invalid/first.snap';

// Runs `args` over the snapshot `from`, up to where it prints the line `until`, where `save` takes one.
async function run(args, {from = null, first = null, until = '', save = null} = {}) {
  const decoder = new TextDecoder();
  let out = '', errors = '', saved = null, reads = 0;
  const vm = await Vmia.load(wasm, {
    stdout: b => { out += decoder.decode(b, {stream: true}); },
    stderr: b => { errors += decoder.decode(b, {stream: true}); },
  });
  vm.image('root', pack);
  const reader = bytes => (offset, length, into) => {
    reads += length;
    into.set(bytes.subarray(Number(offset), Number(offset) + length));
    return 0;
  };
  if (from) vm.snapshotSource(from.length, reader(from), {url: FIRST, etag: '"1"'});
  if (first) vm.baseSource(FIRST, first.length, reader(first), '"1"');
  const status = await vm.run(args, {
    onStep() {
      if (!until || !new RegExp(`^${until}$`, 'm').test(out)) return false;
      const before = reads;
      saved = save(vm);
      if (!saved) errors += `no snapshot: ${vm.snapshotError}`;
      reads -= before;
      return true;
    },
  });
  return {status, out, errors, saved, reads};
}

const one = await run(['run', 'root', ...program], {until: 'ready', save: vm => vm.snapshot()});
assert.ok(one.saved, `no first snapshot (status ${one.status}): ${one.out}${one.errors}`);
const saves = {
  'by itself': vm => vm.snapshot(),
  'by itself, as a stream': vm => {
    const parts = [];
    return vm.snapshotStream(bytes => { parts.push(bytes.slice()); }) ? new Uint8Array(Buffer.concat(parts)) : null;
  },
  'as an increment': vm => vm.snapshot({incremental: true}),
};
let failures = 0;
for (const [kind, save] of Object.entries(saves)) {
  const two = await run(['restore', '--lazy', '--root', 'root', 'mem://snap'], {from: one.saved, until: 'split', save});
  assert.ok(two.saved, `no second snapshot, ${kind} (status ${two.status}): ${two.out}${two.errors}`);
  const names = Buffer.from(two.saved).includes(FIRST);
  assert.equal(names, kind === 'as an increment', `a snapshot ${kind} ${names ? 'names' : 'does not name'} the first`);
  if (names) assert.ok(two.saved.length < one.saved.length, 'an increment is not smaller');
  for (const lazy of [false, true]) {
    const how = `saved again ${kind}, restored${lazy ? ' lazily' : ''}`;
    const three = await run(['restore', ...(lazy ? ['--lazy'] : []), '--root', 'root', 'mem://snap'],
                            {from: two.saved, first: names ? one.saved : null});
    if (three.status === 0 && three.out === after) {
      console.log(`wasm: ${program.join(' ')}: ${how}, as natively (${one.saved.length} bytes, then ${two.saved.length})`);
    } else {
      ++failures;
      console.log(`wasm: ${program.join(' ')}: ${how}: status ${three.status}\n${three.out}${three.errors}`);
    }
  }
}
process.exit(failures ? 1 : 0);
