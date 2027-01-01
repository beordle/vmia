// The cache of a lazy source's blocks, which all workers of an instance share
// (runtime/embed/js/blocks.mjs; refactor/43-lazy-snapshot-cos.md, section 4.1).
//
//   node range_blocks.mjs [VMIA.WASM ROOTFS]
//
// A request that fails for the moment is made again (ranges.mjs), by both kinds of reader.
//
// First the cache itself, with and without shared memory; then several threads that read the same
// source through one, much smaller than the source: what each reads is the source's, and a block that
// several want at once is fetched once. Then the read-ahead (read_ahead.mjs): which blocks it asks for,
// and that readers of a slow source wait for few of theirs with it. With a build and an Alpine root file system, a guest
// reads its files through it, more than it holds: with vmia-mt.wasm from every worker.
import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import {createCipheriv, createHash} from 'node:crypto';
import {
  chmodSync, copyFileSync, mkdirSync, mkdtempSync, openSync, readFileSync, readSync, rmSync, statSync, writeFileSync,
} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {fileURLToPath} from 'node:url';
import {isMainThread, parentPort, Worker, workerData} from 'node:worker_threads';

const js = new URL('../../runtime/embed/js/', import.meta.url);
const {RangeBlocks, rangeReader} = await import(new URL('blocks.mjs', js));
const {fetchAgain, fetchRange} = await import(new URL('ranges.mjs', js));
const {ReadAhead, readAhead} = await import(new URL('read_ahead.mjs', js));

// An HTTP server as a synchronous request sees it: Node has no XMLHttpRequest. `respond` is given the
// range and If-Match's value, and gives {status, etag, bytes}.
function serve(respond) {
  globalThis.XMLHttpRequest = class {
    open(method, url, async) { assert.ok(method === 'GET' && !async); this.url = url; }
    setRequestHeader(name, value) {
      if (name === 'Range') [, this.from, this.to] = /^bytes=(\d+)-(\d+)$/.exec(value).map(Number);
      else if (name === 'If-Match') this.match = value;
      else assert.fail(name);
    }
    getResponseHeader(name) { return name === 'etag' ? this.answer.etag : null; }
    send() {
      this.answer = respond(this.from, this.to + 1, this.match);
      this.status = this.answer.status;
      this.response = this.answer.bytes.buffer;
    }
  };
}

const BLOCK = 4096, SIZE = 40 * BLOCK + 123, CONTESTS = 40, SLOW_MS = 30;
const byteAt = i => (i * 31 + (i >>> 12) * 7) & 255;
const part = (from, to) => Uint8Array.from({length: to - from}, (_, i) => byteAt(from + i));
const same = (bytes, from) => bytes.every((byte, i) => byte === byteAt(from + i));

// The bytes of a file from `from` up to `to`.
function rangeOf(path) {
  const fd = openSync(path, 'r');
  return (from, to) => {
    const bytes = new Uint8Array(to - from);
    assert.equal(readSync(fd, bytes, 0, to - from, from), to - from);
    return bytes;
  };
}

if (!isMainThread && !workerData?.handle) { // a helper of the instance `guest` makes
  const range = rangeOf(process.env.VMIA_TEST_PACK);
  const sleep = new Int32Array(new SharedArrayBuffer(4));
  serve((from, to) => {
    Atomics.wait(sleep, 0, 0, 20); // long enough for the first worker to want the block as well
    return {status: 206, etag: 'one', bytes: range(from, to)};
  });
} else if (!isMainThread && workerData.slow) { // reads its part of a slow source, from one end to the other
  const {handle, slow, from, to} = workerData;
  const counts = new Int32Array(slow), sleep = new Int32Array(new SharedArrayBuffer(4));
  serve((a, b) => {
    Atomics.add(counts, 0, 1);
    Atomics.wait(sleep, 0, 0, SLOW_MS);
    return {status: 206, etag: 'one', bytes: part(a, b)};
  });
  const read = rangeReader('http://source/', new RangeBlocks(handle), 'one');
  const dst = new Uint8Array(1000);
  let wrong = 0;
  for (let at = from; at < to; at += dst.length) {
    const piece = dst.subarray(0, Math.min(dst.length, to - at));
    if (read(BigInt(at), piece.length, piece) !== 0 || !same(piece, at)) ++wrong;
  }
  parentPort.postMessage(wrong);
} else if (!isMainThread) {
  const {handle, requests, id, rounds} = workerData;
  const counts = new Int32Array(requests), sleep = new Int32Array(new SharedArrayBuffer(4));
  serve((from, to) => {
    Atomics.add(counts, 0, 1);
    Atomics.wait(sleep, 0, 0, 2);
    return {status: 206, etag: 'one', bytes: part(from, to)};
  });
  const read = rangeReader('http://source/', new RangeBlocks(handle), 'one');
  let arrived = 0;
  const together = () => { // every thread is here
    arrived += workerData.threads;
    if (Atomics.add(counts, 1, 1) + 1 === arrived) Atomics.notify(counts, 1);
    // Not asleep at the end, so that all go on at the same moment.
    for (let n; (n = Atomics.load(counts, 1)) < arrived;) if (n < arrived - 1) Atomics.wait(counts, 1, n, 1);
  };
  let wrong = 0;
  const first = new Uint8Array(100);
  for (let b = 0; b < CONTESTS; ++b) { // all want one block that nobody has
    together();
    if (read(BigInt(b * BLOCK + 5), 100, first) !== 0 || !same(first, b * BLOCK + 5)) ++wrong;
  }
  together();
  if (id === 0) Atomics.store(counts, 2, Atomics.load(counts, 0));
  together();
  let seed = id + 1;
  const random = below => (seed = Math.imul(seed, 1103515245) + 12345 >>> 0, (seed >>> 8) % below);
  for (let i = 0; i < rounds; ++i) {
    // Most of them in a few blocks, so that blocks are read while others are replaced.
    const at = random(4) ? random(6 * BLOCK) : random(SIZE - 1), length = 1 + random(Math.min(3 * BLOCK, SIZE - at));
    const dst = new Uint8Array(length);
    if (read(BigInt(at), length, dst) !== 0 || !same(dst, at)) ++wrong;
  }
  parentPort.postMessage(wrong);
} else {
  const out = new Uint8Array(BLOCK);
  for (const shared of [true, false]) {
    const blocks = RangeBlocks.create(SIZE, BLOCK, 3, shared);
    assert.equal(blocks.handle.buffer instanceof ArrayBuffer, !shared);
    const has = () => [0, 1, 2, 3, 4].filter(b => blocks.has(b)).join('');
    for (const b of [0, 1, 2]) blocks.set(b, part(b * BLOCK, (b + 1) * BLOCK));
    assert.ok(blocks.read(0, out) && same(out, 0));
    blocks.set(3, part(3 * BLOCK, 4 * BLOCK)); // the one used least recently goes: 1, as 0 was read since
    assert.equal(has(), '023');
    assert.ok(!blocks.read(BLOCK, out));
    const across = new Uint8Array(BLOCK + 10);
    assert.ok(blocks.read(2 * BLOCK + 50, across) && same(across, 2 * BLOCK + 50));
    assert.ok(!blocks.read(3 * BLOCK + 50, across)); // into block 4
    // A block that is being brought: nobody reads it, or brings it as well.
    const slot = blocks.claim(4);
    assert.ok(slot >= 0 && !blocks.has(4) && !blocks.read(4 * BLOCK, out) && blocks.claim(4) === -1);
    assert.ok(blocks.coming(4) && !blocks.coming(3) && !blocks.coming(0));
    blocks.fill(slot, part(4 * BLOCK, 5 * BLOCK));
    assert.ok(!blocks.coming(4) && blocks.read(4 * BLOCK, out) && same(out, 4 * BLOCK));
    // One that did not come leaves its slot free.
    blocks.abandon(blocks.claim(0));
    assert.deepEqual([blocks.has(0), blocks.size, blocks.fetched, blocks.slots], [false, 2, 5, 3]);
    // Between a reader's finding a block's slot and its hold on it, the slot becomes another block's.
    blocks.set(9, part(9 * BLOCK, 10 * BLOCK));
    const {compareExchange} = Atomics;
    Atomics.compareExchange = (...args) => {
      Atomics.compareExchange = compareExchange;
      for (const b of [10, 11, 12]) blocks.set(b, part(b * BLOCK, (b + 1) * BLOCK));
      return Atomics.compareExchange(...args);
    };
    assert.ok(!blocks.read(9 * BLOCK, out));
    // Between a claim's choice of a slot and its taking it, a reader begins to copy from that slot: the
    // claim chooses again. (What a read is given to copy to runs while it holds the slot.)
    let calls = 0, chosen = 0;
    Atomics.compareExchange = (...args) => {
      if (++calls !== 2) return compareExchange(...args); // the first is the claims' own lock
      Atomics.compareExchange = compareExchange;
      let taken;
      blocks.read(10 * BLOCK, {length: 1, set: () => { ++chosen; taken = compareExchange(...args); }});
      return taken;
    };
    const next = blocks.claim(13); // 10 is the one used least recently
    assert.equal(chosen, 1);
    assert.ok(next >= 0 && !blocks.has(13) && blocks.has(10) && !blocks.has(11));
    blocks.abandon(next);
    // Every slot taken: a block is not kept, and that is all.
    const taken = [5, 6, 7].map(b => blocks.claim(b));
    assert.deepEqual([...taken].sort(), [0, 1, 2]);
    blocks.set(8, part(8 * BLOCK, 9 * BLOCK));
    assert.ok(!blocks.has(8));
    taken.forEach(s => blocks.abandon(s));
    assert.equal(RangeBlocks.create(10, BLOCK, 100, shared).slots, 1); // no more than the source has
    // One who has the bytes in hand does not wait for the one who brings them, whatever becomes of that.
    for (const comes of [true, false]) {
      const two = RangeBlocks.create(SIZE, BLOCK, 3, shared);
      const brings = two.claim(7);
      two.set(7, part(7 * BLOCK, 8 * BLOCK));
      assert.ok(two.has(7) && !two.coming(7) && two.read(7 * BLOCK, out) && same(out, 7 * BLOCK));
      if (comes) two.fill(brings, part(7 * BLOCK, 8 * BLOCK));
      else two.abandon(brings);
      assert.ok(two.has(7) && two.read(7 * BLOCK, out) && same(out, 7 * BLOCK));
      two.set(7, part(0, BLOCK)); // it is there: nothing is put
      assert.ok(two.read(7 * BLOCK, out) && same(out, 7 * BLOCK));
    }
  }

  // The first worker's wait: until the block is there, or the one who brought it gave it up; with and
  // without Atomics.waitAsync.
  const {waitAsync} = Atomics;
  for (const wait of [waitAsync, undefined]) {
    Atomics.waitAsync = wait;
    const blocks = RangeBlocks.create(SIZE, BLOCK, 3);
    await blocks.arrived(1); // nobody brings it
    for (const comes of [true, false]) {
      const slot = blocks.claim(1);
      let came = false;
      const arrived = blocks.arrived(1).then(() => { came = true; });
      await new Promise(resolve => setTimeout(resolve, 20));
      assert.ok(!came);
      if (comes) blocks.fill(slot, part(BLOCK, 2 * BLOCK));
      else blocks.abandon(slot);
      await arrived;
      assert.equal(blocks.has(1), comes);
      for (const b of [2, 3, 4]) blocks.set(b, part(b * BLOCK, (b + 1) * BLOCK)); // block 1 goes
    }
  }
  Atomics.waitAsync = waitAsync;

  // What a synchronous reader says when a request fails, and that the next one is made.
  let answer;
  serve((...request) => answer(...request));
  const blocks = RangeBlocks.create(SIZE, BLOCK, 4);
  let hour = 0, naps = []; // the time is the test's own: patience is minutes long
  const time = {now: () => hour, sleep: ms => { naps.push(ms); hour += ms; return true; }};
  const read = rangeReader('http://source/', blocks, 'one', time);
  const last = new Uint8Array(123);
  // For minutes, less and less often, and then no more: with no answer, and with the server's 500.
  answer = () => { throw new Error('no network'); };
  assert.equal(read(0n, 10, out), -5);
  assert.deepEqual(naps.slice(0, 4), [250, 500, 1000, 2000]);
  assert.ok(Math.max(...naps) === 10000 && hour >= 300000 && hour < 311000, `gave up after ${hour} ms`);
  [hour, naps] = [0, []];
  answer = (from, to) => ({status: 500, bytes: part(from, to)});
  assert.equal(read(0n, 10, out), -5);
  assert.ok(hour >= 300000);
  // Of what the server says of the file itself there is no second try.
  naps = [];
  answer = () => ({status: 404, bytes: part(0, 0)});
  assert.equal(read(0n, 10, out), -5);
  answer = (from, to) => ({status: 206, etag: 'two', bytes: part(from, to)});
  assert.equal(read(0n, 10, out), -116); // another version of the source
  answer = (from, to, match) => match ? {status: 412, bytes: part(0, 0)} : {status: 206, etag: 'two', bytes: part(from, to)};
  assert.equal(read(0n, 10, out), -116);
  answer = () => ({status: 200, etag: 'one', bytes: part(0, SIZE)});
  assert.equal(read(0n, 10, out), -5); // the whole file is not the block
  assert.equal(blocks.size, 0);
  assert.deepEqual(naps, []);
  // The line is cut off twice and the server busy once: the reader has the block all the same.
  let bad = [() => { throw new Error('cut off'); }, () => { throw new Error('cut off'); }, () => ({status: 503, bytes: part(0, 0)})];
  answer = (from, to) => bad.length ? bad.shift()() : {status: 206, etag: 'one', bytes: part(from, to)};
  assert.ok(read(BigInt(7 * BLOCK), BLOCK, out) === 0 && same(out, 7 * BLOCK));
  assert.equal(blocks.size, 1);
  assert.deepEqual(naps, [250, 500, 1000]);
  // The same of a reader that does not block.
  const {fetch} = globalThis;
  const reply = (status, bytes) => ({status, arrayBuffer: async () => bytes.buffer});
  const replies = answers => { globalThis.fetch = async (url, {headers}) => answers.shift()(headers); };
  [hour, naps] = [0, []];
  replies([() => { throw new Error('no network'); }, () => ({status: 206, arrayBuffer: async () => { throw new Error('cut off'); }}),
           () => reply(503, part(0, 0)), headers => {
             assert.deepEqual(headers, {'If-Match': 'one', Range: 'bytes=100-199'});
             return reply(206, part(100, 200));
           }]);
  assert.ok(same(await fetchRange('http://source/', 100, 200, {headers: {'If-Match': 'one'}}, time), 100));
  assert.deepEqual(naps, [250, 500, 1000]);
  for (const [status, size] of [[404, 0], [412, 0], [200, SIZE], [206, 99]]) {
    replies([() => reply(status, part(0, size))]);
    await assert.rejects(fetchRange('http://source/', 100, 200, {}, time), /^Error: http:/);
  }
  assert.equal(naps.length, 3);
  // A whole file, and who waits for it is told; what came whole and is wrong is not asked for again.
  const file = (status, text) => ({status, ok: status === 200, statusText: '', json: async () => JSON.parse(text)});
  const answered = error => () => ({status: 200, ok: true, json: async () => { throw error; }});
  const told = [], json = (options = {}) =>
    fetchAgain('http://source/', {}, response => response.json(), {...time, waiting: error => told.push(error?.message ?? null), ...options});
  naps = [];
  replies([() => { throw new TypeError('no network'); }, () => file(503, ''), answered(new TypeError('cut off')),
           answered(new DOMException('cut off')), () => file(200, '{"a": 1}')]);
  assert.deepEqual(await json(), {a: 1});
  assert.deepEqual(naps, [250, 500, 1000, 2000]);
  assert.deepEqual(told, ['http://source/: no network', 'http://source/: 503 ', null, 'http://source/: cut off', null, 'http://source/: cut off', null]);
  for (const [answer, why] of [[() => file(404, ''), /404/], [() => file(501, ''), /501/], [() => file(200, '{'), SyntaxError],
                               [answered(new RangeError('no memory')), RangeError]]) {
    replies([answer]);
    await assert.rejects(json(), why);
  }
  assert.equal(naps.length, 4);
  for (const [patience, least] of [[undefined, 300000], [15000, 15000]]) {
    [hour, naps] = [0, []];
    globalThis.fetch = async () => { throw new TypeError('no network'); };
    await assert.rejects(json({patience}), /no network/);
    assert.ok(hour >= least && hour < least + 11000, `gave up after ${hour} ms`);
  }
  globalThis.fetch = fetch;
  // The browser's cache has an old version, the server the right one: asked once more, past the cache.
  const matches = [];
  answer = (from, to, match) => {
    matches.push(match);
    return match ? {status: 206, etag: 'one', bytes: part(from, to)} : {status: 206, etag: 'old', bytes: new Uint8Array(to - from)};
  };
  assert.ok(read(BigInt(9 * BLOCK), BLOCK, out) === 0 && same(out, 9 * BLOCK));
  assert.deepEqual(matches, [undefined, 'one']);
  answer = (from, to) => ({status: 206, etag: null, bytes: part(from, to)}); // not shown to this origin
  assert.ok(read(BigInt(40 * BLOCK), 123, last) === 0 && same(last, 40 * BLOCK));
  assert.equal(read(BigInt(40 * BLOCK), 124, new Uint8Array(124)), -5); // past the end
  assert.equal(blocks.size, 3);

  const threads = 4, rounds = 1500;
  const requests = new SharedArrayBuffer(12);
  const handle = RangeBlocks.create(SIZE, BLOCK, 8).handle;
  const wrong = await Promise.all(Array.from({length: threads}, (_, id) => new Promise((resolve, reject) => {
    const worker = new Worker(new URL(import.meta.url), {workerData: {handle, requests, id, rounds, threads}});
    worker.once('message', resolve).once('error', reject);
  })));
  const counts = new Int32Array(requests);
  assert.deepEqual(wrong, [0, 0, 0, 0]);
  assert.equal(counts[2], CONTESTS, `${counts[2]} requests for ${CONTESTS} blocks that ${threads} threads wanted at once`);
  const after = new RangeBlocks(handle);
  assert.ok(after.size <= 8);
  const held = [];
  for (let b = 0; b < 8; ++b) held.push(after.claim(100 + b)); // no slot was left held
  assert.deepEqual(held.sort(), [0, 1, 2, 3, 4, 5, 6, 7]);
  console.log(`range_blocks: ${threads} threads, ${threads * rounds} reads, ${counts[0]} requests ok`);

  // What is read ahead: nothing for a use that follows no other, more the longer a reader goes on, never
  // past the end or twice; two readers at once, and one that is a little out of order.
  const ahead = new ReadAhead(100, 16);
  const asked = (...uses) => uses.map(b => { const [a, z] = ahead.used(b); return z > a ? `${a}-${z - 1}` : ''; }).join(' ');
  assert.equal(asked(10, 50, 7, 90), '   ');
  assert.equal(asked(11, 51, 12, 13, 14, 15), '12-13 52-53 14-16  17-22 ');
  assert.equal(asked(53, 52, 54), '54-57  ');
  assert.equal(asked(91, 92, 93, 94, 95, 96, 97, 98, 99), '92-93 94-96  97-99     ');
  assert.equal(asked(30, 30, 31, 31), '  32-33 ');

  // Two readers of a slow source, each in its half: with the read-ahead, what it brings they do not
  // ask for, and nothing is asked for twice; also when some of its requests fail.
  for (const fails of [0, 3]) {
    const slow = new SharedArrayBuffer(4), handle = RangeBlocks.create(SIZE, BLOCK, 41).handle;
    const brought = [];
    let failed = 0;
    void readAhead(new RangeBlocks(handle), async (from, to) => {
      const fail = brought.push(from / BLOCK) % fails === 0; // never with none to fail
      await new Promise(resolve => setTimeout(resolve, SLOW_MS));
      if (fail) throw new Error(`no network ${++failed}`);
      return part(from, to);
    }, {most: 8});
    const began = performance.now(), half = 20 * BLOCK;
    const wrong = await Promise.all([[0, half], [half, SIZE]].map(([from, to]) => new Promise((resolve, reject) => {
      const worker = new Worker(new URL(import.meta.url), {workerData: {handle, slow, from, to}});
      worker.once('message', resolve).once('error', reject);
    })));
    const own = Atomics.load(new Int32Array(slow), 0), ms = performance.now() - began;
    assert.deepEqual(wrong, [0, 0]);
    assert.equal(new Set(brought).size, brought.length, `twice: ${brought}`);
    assert.equal(own + brought.length - failed, 41);
    if (!fails) assert.ok(own <= 14, `${own} blocks were waited for`);
    console.log(`range_blocks: read ahead ${brought.length - failed} of 41 blocks, ${failed} requests failed, ${ms.toFixed(0)} ms ok`);
  }

  // The whole of a source: all of it comes in its order though nobody reads, each block once; where a
  // reader is, sooner. What fails comes later; with no answer at all it gives up, until something comes
  // again. Without room for all of it, only what is read.
  const whole = async ({size = SIZE, slots = 41, fails = () => false, reads = [], claims = []} = {}) => {
    const blocks = RangeBlocks.create(size, BLOCK, slots), brought = [], pauses = [];
    const claimed = claims.map(b => blocks.claim(b));
    void readAhead(blocks, async (from, to) => {
      brought.push(from / BLOCK);
      await new Promise(resolve => setTimeout(resolve, 1));
      if (fails(brought.length)) throw new Error('no network');
      return part(from, to);
    }, {parallel: 2, most: 8, whole: true, sleep: async ms => { pauses.push(ms); await new Promise(resolve => setTimeout(resolve, 1)); }});
    for (const b of [...claims, ...reads]) blocks.use(b);
    const settle = async () => {
      for (let n = -1; n !== brought.length;) {
        n = brought.length;
        await new Promise(resolve => setTimeout(resolve, 60));
      }
    };
    await settle();
    return {blocks, brought, pauses, settle, claimed};
  };
  const all = Array.from({length: 41}, (_, b) => b);
  const complete = ({blocks}) => blocks.size === 41 && all.every(b => blocks.read(b * BLOCK, out.subarray(0, 100)) && same(out.subarray(0, 100), b * BLOCK));
  let run = await whole();
  assert.ok(complete(run));
  assert.deepEqual(run.brought, all);
  run = await whole({reads: [30, 31]});
  assert.ok(complete(run) && run.brought.length === 41 && run.brought.indexOf(32) < 8, `${run.brought}`);
  run = await whole({fails: n => n % 5 === 0});
  assert.ok(complete(run) && run.pauses.length > 5 && Math.max(...run.pauses) <= 500, `${run.pauses}`);
  let line = false;
  run = await whole({fails: () => !line});
  assert.ok(run.blocks.size === 0 && run.brought.length <= 68, `${run.brought.length} requests with no answer`);
  assert.deepEqual([run.pauses.length, run.pauses[0], run.pauses.at(-1)], [34, 250, 10000]);
  const waited = run.pauses.reduce((sum, ms) => sum + ms);
  assert.ok(waited >= 290000 && waited < 311000, `gave up after ${waited} ms`); // as a reader does
  line = true;
  run.blocks.use(3);
  run.blocks.use(4); // a reader goes on: what is ahead of it comes, and then all
  await run.settle();
  assert.ok(complete(run));
  run = await whole({slots: 20, reads: [3, 4]});
  assert.ok(run.blocks.size === 2 && run.brought.join() === '5,6', `${run.brought}`);
  run = await whole({slots: 20, reads: [3, 4], fails: n => n === 1});
  assert.equal(run.brought.join(), '5,6'); // a failure does not start it either
  for (const size of [1, 2, 3]) assert.equal((await whole({size: size * BLOCK, slots: 41})).brought.length, size);
  // A reader waits for a block it fetches itself: what was asked for comes, no more; then all of it. It
  // goes on too after it has given up, once a reader has a block.
  run = await whole({claims: [20]});
  assert.ok(run.brought.length <= 1, `${run.brought}`);
  run.blocks.fill(run.claimed[0], part(20 * BLOCK, 21 * BLOCK));
  await run.settle();
  assert.ok(complete(run) && !run.brought.includes(20));
  line = false;
  run = await whole({fails: () => !line});
  line = true;
  const own = run.blocks.claim(25);
  run.blocks.use(25);
  await run.settle();
  assert.equal(run.blocks.size, 0);
  assert.deepEqual(all.filter(b => run.blocks.coming(b)), [25]); // the reader's own
  run.blocks.fill(own, part(25 * BLOCK, 26 * BLOCK));
  await run.settle();
  assert.ok(complete(run));
  // One that the reader gave up is brought like any other.
  run = await whole({claims: [7]});
  run.blocks.abandon(run.claimed[0]);
  await run.settle();
  assert.ok(complete(run));
  // No room for all: as many as asked for otherwise, and not half of all.
  {
    const {SharedArrayBuffer: Real} = globalThis;
    globalThis.SharedArrayBuffer = class { constructor(bytes) { if (bytes > 30 * BLOCK) throw new RangeError('no room'); return new Real(bytes); } };
    const made = [RangeBlocks.create(SIZE, BLOCK, Infinity, true, 25).slots, RangeBlocks.create(SIZE, BLOCK, Infinity, true).slots];
    globalThis.SharedArrayBuffer = Real;
    assert.deepEqual(made, [25, 21]);
  }
  console.log('range_blocks: a source brought whole ok');

  const [wasmPath, rootfs] = process.argv.slice(2);
  if (wasmPath) await guest(wasmPath, rootfs);
  process.exit(0); // the instance's workers wait for more
}

// A guest whose commands read files on every worker, more of them than the cache holds. The root is
// ROOTFS's busybox, its loader and a few big files.
async function guest(wasmPath, rootfs) {
  const {Vmia} = await import(new URL('vmia.mjs', js));
  const wasm = await WebAssembly.compile(readFileSync(wasmPath));
  const several = WebAssembly.Module.imports(wasm).some(({kind}) => kind === 'memory'); // workers
  const work = mkdtempSync(join(tmpdir(), 'vmia-range-blocks.')), root = join(work, 'root');
  try {
    for (const dir of ['bin', 'lib', 'data']) mkdirSync(join(root, dir), {recursive: true});
    for (const file of ['bin/busybox', 'lib/ld-musl-x86_64.so.1']) {
      copyFileSync(join(rootfs, file), join(root, file));
      chmodSync(join(root, file), 0o755);
    }
    const FILES = 6, BYTES = 12 << 20, sums = [];
    for (let f = 0; f < FILES; ++f) {
      const bytes = createCipheriv('aes-128-ctr', Buffer.alloc(16, f), Buffer.alloc(16)).update(Buffer.alloc(BYTES));
      writeFileSync(join(root, 'data', `${f}`), bytes);
      sums.push(createHash('sha256').update(bytes).digest('hex'));
    }
    const pack = join(work, 'root.pack');
    execFileSync('python3', [fileURLToPath(new URL('../../tools/pack_rootfs.py', js)), root, pack], {stdio: 'ignore'});

    // The helpers' requests: this file, imported in each of them, answers from the pack.
    process.env.VMIA_TEST_PACK = pack;
    process.env.NODE_OPTIONS = `--import=${import.meta.url}`;
    let out = '', err = '';
    const vm = await Vmia.load(wasm, {
      stdout: bytes => { out += Buffer.from(bytes); }, stderr: bytes => { err += Buffer.from(bytes); },
    });
    delete process.env.NODE_OPTIONS;
    const range = rangeOf(pack);
    const {size} = statSync(pack), MIB = 1 << 20;
    // A server that sends the whole file for a range: an error, not a block.
    await assert.rejects(vm.imageSourceAsync('whole', size, async () => range(0, size)), /gave/);
    // The size of a block is one, the least where less is asked for.
    await vm.imageSourceAsync('small', size, async (from, length) => range(from, from + length), {blockSize: 1000});
    assert.equal(vm.imageBlocks().bytes, 4096);

    let own = 0; // blocks the first worker asked for
    const asked = new Map(); // block -> how many had been fetched when it asked
    let inVain = 0;
    await vm.imageSourceAsync('root', size, async (from, length) => {
      const fetched = vm.imageBlocks().fetched;
      for (let b = Math.floor(from / MIB); b * MIB < from + length; ++b, ++own) {
        // Once it asked for a block, that came, and one more, at least, before the block was let go of.
        if (asked.has(b) && fetched < asked.get(b) + 2) ++inVain;
        asked.set(b, fetched);
      }
      return range(from, from + length);
    }, {
      url: 'http://source/', etag: 'one', maxBlocks: 1, blockSize: undefined,
      // What the program is started from is read at once (the page asks synchronously).
      syncFallback: (offset, length, dst) => { dst.set(range(Number(offset), Number(offset) + length)); return 0; },
    });
    const primed = own;
    // Three at once read each file, so that several workers want one block.
    const command = 'cd /data; for f in * * *; do /bin/busybox sha256sum $f & done; wait';
    const status = await vm.run(['run', 'root', '/bin/busybox', 'sh', '-c', command]);
    assert.equal(status, 0, out + err);
    const expected = sums.flatMap((sum, f) => Array(3).fill(`${sum}  ${f}`));
    assert.deepEqual(out.trim().split('\n').sort(), expected.sort(), err);
    const {kept, most, fetched, bytes} = vm.imageBlocks();
    assert.equal(bytes, MIB);
    assert.ok(most === 32 && kept <= most && fetched >= FILES * BYTES / MIB, `${kept} of ${most} kept, ${fetched} fetched`);
    assert.equal(inVain, 0, `the first worker asked ${inVain} times for a block it had asked for just before`);
    if (several) assert.ok(fetched > own, 'no helper fetched a block');
    console.log(`range_blocks: a guest's files, ${kept} of ${most} blocks kept, ${fetched} fetched, ` +
                `${own - primed} asked for by the first worker ok`);
  } finally {
    rmSync(work, {recursive: true});
  }
}
