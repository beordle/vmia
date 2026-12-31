// A snapshot laid out in the order a restore of it read it (tools/snapshot_slim.c --order;
// refactor/43-lazy-snapshot-cos.md, section 5.2): what is read comes in one stretch, and the guest goes on
// as natively, restored at once and lazily, with the memory it does not use taken from the pack too.
// check V, tests/wasm/run.sh:
//
//   node tests/wasm/snapshot_order.mjs VMIA_WASM PACK WANT SNAPSHOT_SLIM DIRECTORY PROGRAM [ARG...]
//
// WANT is the native run's output: the lines before "ready", where the snapshot is taken, and what follows.
import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import {mkdirSync, readFileSync, writeFileSync} from 'node:fs';
import {join} from 'node:path';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [wasmPath, packPath, wantPath, slim, directory, ...program] = process.argv.slice(2);
if (!program.length) {
  console.error('usage: node tests/wasm/snapshot_order.mjs VMIA_WASM PACK WANT SNAPSHOT_SLIM DIRECTORY PROGRAM [ARG...]');
  process.exit(2);
}
const wasm = await WebAssembly.compile(readFileSync(wasmPath));
const pack = readFileSync(packPath);
const want = readFileSync(wantPath, 'utf8');
const ready = want.match(/^ready$/m);
assert.ok(ready, 'the native run printed no "ready"');
const after = want.slice(ready.index + 'ready\n'.length);
mkdirSync(directory, {recursive: true});

async function run(args, {from = null, trace = false} = {}) {
  const decoder = new TextDecoder(), reads = [];
  let out = '', errors = '', saved = null;
  const vm = await Vmia.load(wasm, {
    stdout: b => { out += decoder.decode(b, {stream: true}); },
    stderr: b => { errors += decoder.decode(b, {stream: true}); },
  });
  vm.image('root', pack);
  if (from) {
    vm.snapshotSource(from.length, (offset, length, into) => {
      into.set(from.subarray(Number(offset), Number(offset) + length));
      return 0;
    });
  }
  if (trace) vm.traceSnapshot();
  const status = await vm.run(args, {
    onStep() {
      if (from || !/^ready$/m.test(out)) return false;
      saved = vm.snapshot();
      return true;
    },
  });
  if (trace) for (const line of (await vm.aotTraining()).order.trim().split('\n')) reads.push(line.split(' ').map(Number));
  return {status, out, errors, saved, reads};
}
const restore = (from, lazy, trace) =>
  run(['restore', ...(lazy ? ['--lazy'] : []), '--root', 'root', 'mem://snap'], {from, trace});

// Where a snapshot's bytes of each part of the guest's memory are: a map of "member address" to the offset
// in the pool, which begins at `pool` (core/snapshot/session_format.c; the TOC's entries: lazy.h).
function layout(snapshot) {
  const view = new DataView(snapshot.buffer, snapshot.byteOffset, snapshot.byteLength);
  const sections = function*(at, end) {
    for (let size; at + 16 <= end; at += 16 + size) {
      size = Number(view.getBigUint64(at + 8, true));
      yield {type: view.getUint32(at, true), at: at + 16, end: at + 16 + size};
    }
  };
  let pool = null, packed = 0;
  const parts = new Map();
  for (const section of sections(16, snapshot.length)) {
    if (section.type === 35) pool = section;
    if (section.type !== 16) continue;
    for (const inner of sections(section.at + 20, section.end)) {
      if (inner.type !== 26) continue;
      for (let i = 0; i < view.getUint32(inner.at, true); ++i) {
        const entry = inner.at + 4 + i * 26;
        if (view.getUint8(entry + 24) === 3) ++packed;
        else parts.set(`${view.getUint32(section.at, true)} ${view.getBigUint64(entry, true)}`, Number(view.getBigUint64(entry + 16, true)));
      }
    }
  }
  assert.ok(pool && parts.size, 'the snapshot has no pool');
  return {pool, parts, packed};
}
const ascending = offsets => offsets.every((offset, i) => !i || offset > offsets[i - 1]);

const first = await run(['run', 'root', ...program]);
assert.ok(first.saved, `no snapshot (status ${first.status}): ${first.out}${first.errors}`);
const traced = await restore(first.saved, true, true);
assert.equal(traced.out, after, traced.errors);
const file = name => join(directory, name);
writeFileSync(file('first.snap'), first.saved);
const before = layout(first.saved);
const used = [...new Set(traced.reads.filter(([offset]) => offset >= before.pool.at && offset < before.pool.end)
  .map(([offset]) => offset - before.pool.at))];
assert.ok(!ascending(used), 'the snapshot was in order already: the check would say nothing');
// All that was read, in order; or its first half, and then the rest from the pack where the pack has it.
for (const [name, share, options] of [['in order', 1, []], ['half of it in order, with the pack', 2, ['--rootfs', packPath]]]) {
  const known = used.slice(0, Math.ceil(used.length / share));
  writeFileSync(file('order'), known.map(offset => `${offset + before.pool.at} 1\n`).join(''));
  execFileSync(slim, ['--zstd', '0', '--order', file('order'), ...options, file('first.snap'), file('ordered.snap')],
               {stdio: ['ignore', 'ignore', 'inherit']});
  const ordered = new Uint8Array(readFileSync(file('ordered.snap')));
  const now = layout(ordered);
  assert.equal(now.packed > 0, options.length > 0, `${name}: ${now.packed} parts are the pack's`);
  const moved = new Map([...before.parts].map(([part, offset]) => [offset, now.parts.get(part)]));
  const places = known.map(offset => moved.get(offset));
  assert.equal(places[0], 0, `${name}: what is read first does not come first`);
  assert.ok(ascending(places), `${name}: not in the order it is read: ${places}`);
  const last = places.at(-1);
  for (const [offset, place] of moved)
    assert.ok(known.includes(offset) || place === undefined || place > last, `${name}: ${place} is not read, and lies before ${last}`);
  for (const lazy of [false, true]) {
    const again = await restore(ordered, lazy);
    assert.equal(again.status, 0, again.errors);
    assert.equal(again.out, after, `${name}${lazy ? ', lazily' : ''}: ${again.errors}`);
  }
  console.log(`wasm: ${program.join(' ')}: a snapshot laid out ${name}: ${known.length} of ${before.parts.size} parts, restored as natively`);
}
