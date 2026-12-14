// The shared sessions' endpoint (runtime/embed/web/cloudflare/snapshots.mjs) in Node, with a store
// in memory that has the R2 methods it uses: uploads, reads with and without ranges, and the rules
// against abuse (size, header, length, expiry, delete token, no listing, the rate limit). One line
// a check; exits 1 when one fails. tests/web/run.sh runs it first (check H).
//
//   node tests/web/snapshots_unit.mjs
import {LIMITS, MemoryLimiter, handleSnapshots, headerProblem} from '../../runtime/embed/web/cloudflare/snapshots.mjs';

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

const snapshot = (size, format = 2) => {
  const bytes = new Uint8Array(size);
  bytes.set(new TextEncoder().encode('VMIASNAP'));
  new DataView(bytes.buffer).setUint32(8, format, true);
  for (let i = 16; i < size; ++i) bytes[i] = i & 255;
  return bytes;
};
const ORIGIN = 'https://play.example';
let clock = Date.UTC(2026, 11, 14);
const allow = {limit: async () => ({success: true})};
const call = (store, method, path, {body, headers = {}, limiter = allow, ip = '192.0.2.1'} = {}) => {
  const init = {method, headers: {...headers}};
  if (body !== undefined) {
    init.body = body;
    init.duplex = 'half';
    if (!('content-length' in init.headers) && body instanceof Uint8Array) init.headers['content-length'] = String(body.length);
  }
  return handleSnapshots(new Request(`${ORIGIN}${path}`, init), store, {now: clock, ip, limiter});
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
check('options: Range allowed', response.status === 204 && /range/.test(response.headers.get('access-control-allow-headers')));

// No listing, and no other names.
check('no listing: GET /s', (await call(store, 'GET', '/s')).status === 404);
check('no listing: GET /s/', (await call(store, 'GET', '/s/')).status === 404);
check('a name that is no id: 404', (await call(store, 'GET', '/s/..%2Fsite')).status === 404 &&
      (await call(store, 'GET', '/s/abc')).status === 404);

// What is not taken.
const count = () => store.objects.size;
let before = count();
response = await call(store, 'POST', '/s', {body: new TextEncoder().encode('#!/bin/sh\necho not a snapshot at all\n')});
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

// The rate limit: the limiter's answer, and the fallback in memory.
response = await call(store, 'POST', '/s', {body: bytes, limiter: {limit: async () => ({success: false})}});
check('rate limited: 429', response.status === 429 && response.headers.get('retry-after') === '60');
let time = 0;
const memory = new MemoryLimiter(3, () => time);
const answers = [];
for (let i = 0; i < 4; ++i) answers.push((await memory.limit({key: 'a'})).success);
answers.push((await memory.limit({key: 'b'})).success);
time += 61000;
answers.push((await memory.limit({key: 'a'})).success);
check('memory limiter: 3 a minute an address', JSON.stringify(answers) === JSON.stringify([true, true, true, false, true, true]),
      JSON.stringify(answers));

process.exit(failures ? 1 : 0);
