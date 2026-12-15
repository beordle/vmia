// The shared sessions' endpoint (runtime/embed/web/cloudflare/snapshots.mjs) in Node, with a store
// in memory that has the R2 methods it uses: uploads, reads with and without ranges, and the rules
// against abuse (size, header, sections, length, origin, expiry, delete token, no listing, the rate
// limit by client, the day's budget). One line a check; exits 1 when one fails. tests/web/run.sh
// runs it first (check H). With SNAPSHOT, a snapshot vmia took, it uploads that too.
//
//   node tests/web/snapshots_unit.mjs [SNAPSHOT]
import {readFileSync} from 'node:fs';
import {LIMITS, MemoryBudget, MemoryLimiter, ShareBudget, handleSnapshots, headerProblem, reserveBytes, sectionWalker}
  from '../../runtime/embed/web/cloudflare/snapshots.mjs';

let failures = 0;
function check(name, ok, detail = '') {
  console.log(`snapshots: ${name} ${ok ? 'ok' : `FAILED ${detail}`}`);
  if (!ok) ++failures;
}

// R2's methods, in memory.
class MemoryStore {
  objects = new Map();
  async put(key, body, options) {
    const bytes = new Uint8Array(await new Response(body).arrayBuffer()); // a failing stream throws here
    this.objects.set(key, {bytes, customMetadata: options.customMetadata, httpEtag: `"${key.length}-${bytes.length}"`});
  }
  async head(key) {
    const object = this.objects.get(key);
    return object ? {size: object.bytes.length, customMetadata: object.customMetadata, httpEtag: object.httpEtag} : null;
  }
  async get(key, options = {}) {
    const object = this.objects.get(key);
    if (!object) return null;
    const {offset = 0, length = object.bytes.length} = options.range ?? {};
    return {body: object.bytes.slice(offset, offset + length)};
  }
  async delete(key) {
    this.objects.delete(key);
  }
}

// A snapshot's frame of `size` bytes: the header, a header section, sections of bytes, the end
// section. `sections` replaces the sections ([type, length]...; the end's own last).
const snapshot = (size, format = 2, sections = null) => {
  const bytes = new Uint8Array(size);
  const view = new DataView(bytes.buffer);
  bytes.set(new TextEncoder().encode('VMIASNAP'));
  view.setUint32(8, format, true);
  for (let i = 16; i < size; ++i) bytes[i] = i & 255;
  let at = 16;
  const section = (type, length) => {
    view.setUint32(at, type, true);
    view.setUint32(at + 4, 0, true);
    view.setUint32(at + 8, length % 2 ** 32, true);
    view.setUint32(at + 12, Math.floor(length / 2 ** 32), true);
    at += 16 + length;
  };
  if (sections) {
    for (const [type, length] of sections) section(type, length);
    return bytes;
  }
  const rest = size - 16 - 3 * 16;
  section(1, Math.min(64, rest));
  section(4, rest - Math.min(64, rest));
  section(0, 0);
  return bytes;
};
const ORIGIN = 'https://play.example';
let clock = Date.UTC(2026, 11, 14);
const allow = {limit: async () => ({success: true})};
const budget = new MemoryBudget();
const call = (store, method, path, {body, headers = {}, limiter = allow, ip = '192.0.2.1', options = {}} = {}) => {
  const init = {method, headers: {...headers}};
  if (body !== undefined) {
    init.body = body;
    init.duplex = 'half';
    if (!('content-length' in init.headers) && body instanceof Uint8Array) init.headers['content-length'] = String(body.length);
  }
  return handleSnapshots(new Request(`${ORIGIN}${path}`, init), store, {now: clock, ip, limiter, budget, ...options});
};
const streamOf = bytes => new ReadableStream({start(controller) { controller.enqueue(bytes); controller.close(); }});

const store = new MemoryStore();
const bytes = snapshot(100000);

// An upload, and its answer.
let response = await call(store, 'POST', '/s', {body: bytes});
const answer = await response.text();
const made = response.status === 201 ? JSON.parse(answer) : {};
check('upload: 201', response.status === 201, `${response.status} ${answer}`);
check('upload: id of 128 random bits in base64url', /^[A-Za-z0-9_-]{22}$/.test(made.id ?? ''), made.id);
check('upload: url and link', made.url === `${ORIGIN}/s/${made.id}` && made.link === `${ORIGIN}/?restore=${encodeURIComponent(made.url)}`,
      JSON.stringify(made));
check('upload: expires in 7 days', Date.parse(made.expires) - clock === 7 * 24 * 3600 * 1000, made.expires);
check('upload: the token is not kept as it is', ![...store.objects.values()].some(o => JSON.stringify(o.customMetadata).includes(made.token)));
const second = await (await call(store, 'POST', '/s', {body: bytes})).json();
check('upload: ids differ', second.id !== made.id);

// Reads.
const path = `/s/${made.id}`;
response = await call(store, 'GET', path);
check('get: 200 and the bytes', response.status === 200 && Buffer.from(await response.arrayBuffer()).equals(Buffer.from(bytes)));
response = await call(store, 'GET', path, {headers: {range: 'bytes=10-19'}});
const part = new Uint8Array(await response.arrayBuffer());
check('get: range 206', response.status === 206 && response.headers.get('content-range') === `bytes 10-19/${bytes.length}` &&
      part.length === 10 && part[0] === bytes[10], `${response.status} ${response.headers.get('content-range')}`);
response = await call(store, 'GET', path, {headers: {range: `bytes=${bytes.length - 5}-`}});
check('get: open range', response.status === 206 && (await response.arrayBuffer()).byteLength === 5);
response = await call(store, 'GET', path, {headers: {range: `bytes=${bytes.length}-`}});
check('get: range past the end 416', response.status === 416);
response = await call(store, 'HEAD', path);
check('head: size, no body', response.status === 200 && response.headers.get('content-length') === String(bytes.length) &&
      (await response.arrayBuffer()).byteLength === 0);
response = await call(store, 'GET', path, {headers: {'if-match': '"other"', range: 'bytes=0-0'}});
check('get: If-Match of another 412', response.status === 412);
response = await call(store, 'GET', path, {headers: {'if-match': (await call(store, 'HEAD', path)).headers.get('etag'), range: 'bytes=0-0'}});
check('get: If-Match of it 206', response.status === 206);
check('get: CORS', response.headers.get('access-control-allow-origin') === '*');
response = await call(store, 'OPTIONS', path);
check('options: Range allowed', response.status === 204 && /range/.test(response.headers.get('access-control-allow-headers')) &&
      /POST/.test(response.headers.get('access-control-allow-methods')));
check('get: a download, not a page', /attachment/.test((await call(store, 'HEAD', path)).headers.get('content-disposition')));

// No listing, and no other names.
check('no listing: GET /s', (await call(store, 'GET', '/s')).status === 404);
check('no listing: GET /s/', (await call(store, 'GET', '/s/')).status === 404);
check('a name that is no id: 404', (await call(store, 'GET', '/s/..%2Fsite')).status === 404 &&
      (await call(store, 'GET', '/s/abc')).status === 404);

// What is not taken.
const count = () => store.objects.size;
let before = count();
response = await call(store, 'POST', '/s', {body: new TextEncoder().encode('#!/bin/sh\necho not a snapshot at all\n'.padEnd(200, '#'))});
check('wrong magic: 400, nothing kept', response.status === 400 && /VMIASNAP/.test(await response.text()) && count() === before);
response = await call(store, 'POST', '/s', {body: snapshot(1000, 1)});
check('another format: 400', response.status === 400 && count() === before);
response = await call(store, 'POST', '/s', {body: streamOf(bytes), headers: {'content-length': String(LIMITS.bytes + 1)}});
check(`oversize (more than ${LIMITS.bytes}): 413, not read`, response.status === 413 && count() === before);
response = await call(store, 'POST', '/s', {body: streamOf(bytes), headers: {}});
check('no Content-Length: 411', response.status === 411 && count() === before);
response = await call(store, 'POST', '/s', {body: streamOf(bytes), headers: {'content-length': String(bytes.length - 100)}});
check('longer than it said: 400', response.status === 400 && count() === before);
response = await call(store, 'POST', '/s', {body: streamOf(bytes), headers: {'content-length': String(bytes.length + 100)}});
check('shorter than it said: 400', response.status === 400 && count() === before);
// The frame of sections: tiled exactly, the header first, the end last and empty.
const sectionCases = {
  'no end section': snapshot(1000, 2, [[1, 64], [4, 1000 - 16 - 32 - 64]]),
  'a section past the end': snapshot(1000, 2, [[1, 64], [4, 5000]]),
  'the end not at the end': snapshot(1000, 2, [[1, 64], [0, 0]]),
  'an end with a length': snapshot(1000, 2, [[1, 64], [4, 1000 - 16 - 48 - 64 - 8], [0, 8]]),
  'the first not the header': snapshot(1000, 2, [[4, 64], [4, 1000 - 16 - 48 - 64], [0, 0]]),
  'a length of 2^60': snapshot(1000, 2, [[1, 2 ** 60]]),
  'random bytes after the header': (() => { const b = snapshot(1000); b.fill(7, 16); return b; })(),
};
for (const [name, body] of Object.entries(sectionCases)) {
  response = await call(store, 'POST', '/s', {body});
  check(`sections: ${name}: 400`, response.status === 400 && count() === before, `${response.status} ${await response.text()}`);
}
// A session's frame (more than one process: a shell with a program running in it) begins with the
// session's section (SNAPSHOT_SESSION, 14) instead: kept.
{
  const session = snapshot(1000, 2, [[14, 64], [4, 1000 - 16 - 48 - 64], [0, 0]]);
  response = await call(store, 'POST', '/s', {body: session});
  check('sections: a session of processes: 201', response.status === 201 && count() === before + 1, `${response.status} ${await response.text()}`);
  before = count();
}
// The walker over chunks of every size: a section header split anywhere.
{
  const good = snapshot(5000);
  let fine = true;
  for (const size of [1, 3, 7, 16, 17, 100, 4999]) {
    const walker = sectionWalker(good.length);
    try {
      for (let at = 16; at < good.length; at += size) walker.take(good.subarray(at, at + size), at);
      walker.finish();
    } catch (error) {
      fine = `${size}: ${error.message}`;
    }
  }
  check('sections: any chunking', fine === true, fine);
}
// A snapshot vmia took, whole (check H uploads the page's own through serve.mjs: shareCase).
if (process.argv[2]) {
  const real = new Uint8Array(readFileSync(process.argv[2]));
  response = await call(store, 'POST', '/s', {body: real});
  check(`a real snapshot (${real.length} bytes): 201`, response.status === 201, await response.text());
}
// An upload from another site's page is refused; the page's own (pageOrigin), and no Origin, are not.
response = await call(store, 'POST', '/s', {body: bytes, headers: {origin: 'https://evil.example'}});
check('another site\'s page: 403', response.status === 403);
response = await call(store, 'POST', '/s', {body: bytes, headers: {origin: 'https://play.example'},
                                           options: {origin: 'https://snap.example', pageOrigin: 'https://play.example'}});
const onShareHost = response.status === 201 ? await response.json() : {};
check('the shares\' own host: url there, link to the page', onShareHost.url?.startsWith('https://snap.example/s/') &&
      onShareHost.link?.startsWith(`https://play.example/?restore=${encodeURIComponent('https://snap.example/s/')}`),
      JSON.stringify(onShareHost));
// The header split across chunks is still checked.
const split = new ReadableStream({start(c) { c.enqueue(bytes.subarray(0, 5)); c.enqueue(bytes.subarray(5)); c.close(); }});
response = await call(store, 'POST', '/s', {body: split, headers: {'content-length': String(bytes.length)}});
check('header in two chunks: 201', response.status === 201);
check('headerProblem: empty', headerProblem(new Uint8Array(0)) !== '');

// Delete with the token, not without it.
response = await call(store, 'DELETE', path, {headers: {authorization: 'Bearer wrong'}});
check('delete with another token: 403', response.status === 403 && (await call(store, 'HEAD', path)).status === 200);
response = await call(store, 'DELETE', path);
check('delete without a token: 403', response.status === 403);
response = await call(store, 'DELETE', path, {headers: {authorization: `Bearer ${made.token}`}});
check('delete with its token: 204, then 404', response.status === 204 && (await call(store, 'GET', path)).status === 404);

// Expiry: a read after 7 days finds nothing, and the object goes.
const later = `/s/${second.id}`;
clock += LIMITS.ttlMs - 1000;
check('just before expiry: 200', (await call(store, 'HEAD', later)).status === 200);
clock += 2000;
response = await call(store, 'GET', later);
check('expired: 404 and deleted', response.status === 404 && !store.objects.has(`s/${second.id}`));

// The rate limit: the limiter's answer, keyed by client, and the fallback in memory.
const keys = [];
response = await call(store, 'POST', '/s', {body: bytes, ip: '2001:db8:aa:bb:1::2',
                                           limiter: {limit: async ({key}) => (keys.push(key), {success: false})}});
check('rate limited: 429, by the /64', response.status === 429 && response.headers.get('retry-after') === '60' &&
      keys[0] === '2001:db8:aa:bb::/64', keys.join());
let time = 0;
const memory = new MemoryLimiter(3, () => time);
const answers = [];
for (let i = 0; i < 4; ++i) answers.push((await memory.limit({key: 'a'})).success);
answers.push((await memory.limit({key: 'b'})).success);
time += 61000;
answers.push((await memory.limit({key: 'a'})).success);
check('memory limiter: 3 a minute an address', JSON.stringify(answers) === JSON.stringify([true, true, true, false, true, true]),
      JSON.stringify(answers));

// The day's budget: in all and by client, reserved before the body is read, given back when the
// upload is not kept, a new day a new budget.
{
  const small = {...LIMITS, dailyBytes: 250000, clientDailyBytes: 150000};
  const day = new MemoryBudget(small);
  const post = (ip, body = bytes) => handleSnapshots(new Request(`${ORIGIN}/s`, {method: 'POST', body, duplex: 'half',
    headers: {'content-length': String(body.length)}}), store, {now: clock, ip, limiter: allow, budget: day});
  const statuses = [];
  statuses.push((await post('192.0.2.10')).status);  // 100000 for .10
  statuses.push((await post('192.0.2.10')).status);  // .10 past its 150000
  statuses.push((await post('192.0.2.11', new TextEncoder().encode('VMIASNAP'.padEnd(100000, 'x')))).status); // not kept: refunded
  statuses.push((await post('192.0.2.11')).status);  // 200000 in all
  statuses.push((await post('192.0.2.12')).status);  // past 250000 in all
  check('budget: by client, in all, refunded', statuses.join() === '201,503,400,201,503', statuses.join());
  // The Durable Object, over a storage of its own.
  const map = new Map();
  const storage = {get: async k => map.get(k), put: async (k, v) => void map.set(k, v), deleteAll: async () => map.clear()};
  const object = new ShareBudget({storage}, {SHARE_DAILY_BYTES: '300', SHARE_CLIENT_DAILY_BYTES: '200'});
  const ask = async (what, body) => (await object.fetch(new Request(`https://budget/${what}`, {method: 'POST', body: JSON.stringify(body)}))).json();
  const answers = [await ask('reserve', {day: 'd1', client: 'a', bytes: 150}), await ask('reserve', {day: 'd1', client: 'a', bytes: 100}),
                   await ask('reserve', {day: 'd1', client: 'b', bytes: 150}), await ask('reserve', {day: 'd1', client: 'c', bytes: 1})];
  await ask('refund', {day: 'd1', client: 'b', bytes: 150});
  answers.push(await ask('reserve', {day: 'd1', client: 'c', bytes: 100}), await ask('reserve', {day: 'd2', client: 'a', bytes: 200}));
  check('budget: the Durable Object', answers.map(a => (a.ok ? 'y' : 'n')).join('') === 'ynynyy' && map.get('day') === 'd2' &&
        map.get('total') === 200, JSON.stringify(answers));
  check('budget: defaults', LIMITS.bytes === 16 * 1048576 && LIMITS.dailyBytes === 4 * 1073741824 &&
        (await reserveBytes(storage, {day: 'd3', client: 'x', bytes: 1})).ok);
}

process.exit(failures ? 1 : 0);
