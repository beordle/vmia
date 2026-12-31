// A snapshot laid out in the order a restore of it read it (tools/snapshot_slim.c --order;
// refactor/43-lazy-snapshot-cos.md, section 5.2): what is read comes in one stretch, and the guest goes on
// as natively, restored at once and lazily, with the memory it does not use taken from the pack too. So does
// one laid out by what the guest touched page by page (--pages, section 5.2.2), of which less is read.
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

// Where a snapshot has each page of the guest's memory: a map of "process address" to the offset in its pool, whose
// size (core/snapshot/pool.h) is `size`; and how many pages the pack has. Of a snapshot whose sections are plain, as
// snapshot_slim --zstd 0 writes them.
const PAGE = 4096;
function layout(snapshot) {
  const view = new DataView(snapshot.buffer, snapshot.byteOffset, snapshot.byteLength);
  const sections = function*(at, end) {
    for (let size; at + 16 <= end; at += 16 + size) {
      size = Number(view.getBigUint64(at + 8, true));
      assert.ok(!(view.getUint32(at + 4, true) & 0x100), 'a packed section');
      yield {type: view.getUint32(at, true), at: at + 16, end: at + 16 + size};
    }
  };
  let size = 0, packed = 0;
  const pages = new Map();
  for (const section of sections(16, snapshot.length)) {
    if (section.type === 35) size = view.getUint32(section.at, true) * view.getUint32(section.at + 4, true);
    if (section.type !== 16) continue;
    for (const inner of sections(section.at + 20, section.end)) {
      if (inner.type !== 26) continue;
      for (let i = 0; i < view.getUint32(inner.at, true); ++i) {
        const entry = inner.at + 4 + i * 21, length = view.getUint32(entry + 8, true);
        const start = Number(view.getBigUint64(entry, true)), offset = Number(view.getBigUint64(entry + 12, true));
        if (view.getUint8(entry + 20) === 1) packed += length / PAGE;
        else for (let at = 0; at < length; at += PAGE) pages.set(`${view.getUint32(section.at, true)} ${start + at}`, offset + at);
      }
    }
  }
  assert.ok(size && pages.size, 'the snapshot has no pool');
  return {size, pages, packed};
}
// The offsets of the pages that `reads` read, each once, in the order they were first read.
const pagesRead = reads => {
  const pages = new Set();
  for (const [offset, length] of reads)
    for (let at = offset - offset % PAGE; at < offset + length; at += PAGE) pages.add(at);
  return [...pages];
};
// How much further than what was read before it the farthest of `offsets` lies.
const PART = 65536;
const ahead = offsets => {
  let reached = 0, most = 0;
  for (const offset of offsets) {
    most = Math.max(most, offset - reached);
    reached = Math.max(reached, offset + PAGE);
  }
  return most;
};

const first = await run(['run', 'root', ...program]);
assert.ok(first.saved, `no snapshot (status ${first.status}): ${first.out}${first.errors}`);
const file = name => join(directory, name);
const slimmed = (name, ...options) => {
  execFileSync(slim, ['--zstd', '0', ...options, file(name)], {stdio: ['ignore', 'ignore', 'inherit']});
  return new Uint8Array(readFileSync(file(name)));
};
const writeReads = (name, reads) => writeFileSync(file(name), reads.map(read => `${read.join(' ')}\n`).join(''));
writeFileSync(file('first.snap'), first.saved);
const plain = slimmed('plain.snap', file('first.snap'));
const traced = await restore(plain, true, true);
assert.equal(traced.out, after, traced.errors);
const before = layout(plain), used = pagesRead(traced.reads);
assert.ok(ahead(used) > 3 * PART, `the snapshot was in order already (${ahead(used)}): the check would say nothing`);
// All that was read, in order; or its first half, and then the rest from the pack where the pack has it.
for (const [name, share, options] of [['in order', 1, []], ['half of it in order, with the pack', 2, ['--rootfs', packPath]]]) {
  const known = used.slice(0, Math.ceil(used.length / share)), isKnown = new Set(known);
  writeReads('order', known.map(offset => [offset, PAGE]));
  const ordered = slimmed('ordered.snap', '--order', file('order'), ...options, file('plain.snap'));
  const now = layout(ordered);
  assert.equal(now.packed > 0, options.length > 0, `${name}: ${now.packed} pages are the pack's`);
  const moved = new Map();
  for (const [page, offset] of before.pages) if (now.pages.has(page)) moved.set(offset, now.pages.get(page));
  const places = known.map(offset => moved.get(offset));
  assert.ok(places.every(place => place !== undefined), `${name}: what is read is the pack's`);
  assert.ok(ahead(places) < 3 * PART, `${name}: a read ${ahead(places)} bytes ahead`); // the end of a part, a group's, a part
  const last = Math.max(...places);
  for (const [offset, place] of moved)
    assert.ok(isKnown.has(offset) || place > last, `${name}: ${place} is not read, and lies before ${last}`);
  for (const lazy of [false, true]) {
    const again = await restore(ordered, lazy);
    assert.equal(again.status, 0, again.errors);
    assert.equal(again.out, after, `${name}${lazy ? ', lazily' : ''}: ${again.errors}`);
  }
  console.log(`wasm: ${program.join(' ')}: a snapshot laid out ${name}: ${known.length} of ${before.pages.size} pages, restored as natively`);
}

// By page: a snapshot whose every part is a page says which pages are touched, and laid out by them, a restore
// reads no more of the guest's memory than those.
const bytesOf = reads => reads.reduce((sum, [, length]) => sum + length, 0);
const paged = slimmed('paged.snap', '--pages', file('first.snap'));
const touched = await restore(paged, true, true);
assert.equal(touched.out, after, touched.errors);
const pages = touched.reads;
assert.ok(pages.every(([, length]) => length === PAGE), 'a part is not a page');
const places = [...layout(paged).pages.values()];
assert.equal(new Set(places).size, places.length, 'two pages are one part of the pool');
assert.throws(() => execFileSync(slim, ['--pages', file('ordered.snap'), file('refused.snap')], {stdio: 'pipe'}),
              /refers to a root pack already/, 'what the pack holds would be missing from the trace');
writeReads('pages', pages);
const byPage = slimmed('by-page.snap', '--rootfs', packPath, '--order', file('pages'), file('paged.snap'));
const again = await restore(byPage, true, true);
assert.equal(again.out, after, again.errors);
assert.equal((await restore(byPage, false)).out, after);
const read = again.reads;
assert.ok(read.length < pages.length, `${read.length} parts for ${pages.length} pages: neighbours were not put together`);
assert.ok(bytesOf(read) <= bytesOf(pages), `${bytesOf(read)} bytes read, and ${bytesOf(pages)} touched`);
const end = Math.max(...read.map(([offset, length]) => offset + length));
assert.ok(end <= bytesOf(pages) + PART * Math.ceil(end / (4 * PART)), // a part is in one group
          `what is read reaches ${end} into the pool, past the ${bytesOf(pages)} bytes touched`);
console.log(`wasm: ${program.join(' ')}: a snapshot laid out by page: ${pages.length} pages touched, read in ${read.length} parts`);
