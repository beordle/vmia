// Shared sessions (refactor/39-terminals.md, section 6.7): Share link in the page uploads its
// snapshot here; the link it gives opens the page with ?restore=URL, which restores the session in
// the visitor's browser, and `vmia restore URL` reads the same URL natively with range requests.
// The same logic runs in the Cloudflare Worker (site.mjs, an R2 bucket) and in the development
// server (serve.mjs, a directory), behind a store with R2's methods (put, head, get with a range,
// delete), so that tests/web/snapshots_unit.mjs checks it in Node.
//
//   POST /s                body: a snapshot, its length in Content-Length
//                          201 {id, url, link, token, size, expires}: url is the snapshot's,
//                          link the page that restores it; the token is given only here
//   GET|HEAD /s/ID         the snapshot; Range: bytes=A-B or A- gives 206 with Content-Range;
//                          If-Match honoured (412); 404 when there is none or it expired
//   DELETE /s/ID           Authorization: Bearer TOKEN: 204, or 403 with another token
//
// Rules against abuse:
//   - an ID is 128 random bits (22 characters of base64url) and nothing lists them (GET /s is 404);
//   - a body says its length, at most LIMITS.bytes, and begins with a snapshot's header ("VMIASNAP"
//     and a format a restore of today takes); checked as it streams, so nothing else is kept;
//   - an upload expires LIMITS.ttlMs after it was made: every read checks the time kept with it
//     (and deletes it then), and the bucket's lifecycle rule deletes what nobody read (deploy.sh);
//   - LIMITS.perMinute uploads a minute from one address: Workers' rate limiting binding
//     (env.UPLOADS) where there is one, else a count in this isolate's memory (best effort: an
//     isolate is one of many and lives for minutes);
//   - the delete token is kept only as its SHA-256.
export const LIMITS = {
  // A shell's snapshot is 1.1 MiB (check H, 2026-12-14); a program with a large heap is its heap's
  // size. 64 MiB is far above the first and under Workers' 100 MB request body limit (Free, Pro).
  bytes: 64 * 1024 * 1024,
  ttlMs: 7 * 24 * 60 * 60 * 1000,
  perMinute: 10,
};
const MAGIC = 'VMIASNAP';
const HEADER = 16; // MAGIC, u32 format, u32 0 (core/snapshot/snapshot.h)
const FORMATS = [2]; // SNAPSHOT_FORMAT: what a restore of today takes
const ID = /^[A-Za-z0-9_-]{22}$/;

const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');
const base64url = bytes => btoa(String.fromCharCode(...bytes)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
const random = () => base64url(crypto.getRandomValues(new Uint8Array(16)));
const sha256 = async text => hex(new Uint8Array(await crypto.subtle.digest('SHA-256', new TextEncoder().encode(text))));
// Anyone with the link may read it, from any page: a snapshot is not a credential of this site's.
const CORS = {
  'access-control-allow-origin': '*',
  'access-control-expose-headers': 'content-length, content-range, etag, accept-ranges, x-vmia-expires',
};
const text = (status, body, headers = {}) =>
  new Response(`${body}\n`, {status, headers: {'content-type': 'text/plain; charset=utf-8', 'cache-control': 'no-store', ...CORS, ...headers}});

// Why the first bytes are not a snapshot's header, or ''.
export function headerProblem(bytes) {
  if (bytes.length < HEADER) return 'too short for a snapshot';
  if (new TextDecoder().decode(bytes.subarray(0, 8)) !== MAGIC) return 'not a vmia snapshot (no VMIASNAP header)';
  const format = new DataView(bytes.buffer, bytes.byteOffset + 8, 4).getUint32(0, true);
  if (!FORMATS.includes(format)) return `a snapshot of format ${format}, which a restore of today does not take`;
  return '';
}

// The body, checked as it streams: its header first, then that it is as long as it said.
function checked(body, length) {
  let seen = 0;
  let head = new Uint8Array(0);
  return body.pipeThrough(new TransformStream({
    transform(chunk, controller) {
      seen += chunk.byteLength;
      if (seen > length) throw new Error('the body is longer than its Content-Length');
      if (head.length >= HEADER) return controller.enqueue(chunk);
      const joined = new Uint8Array(head.length + chunk.byteLength);
      joined.set(head);
      joined.set(chunk, head.length);
      head = joined;
      if (head.length < HEADER && seen < length) return;
      const problem = headerProblem(head);
      if (problem) throw new Error(problem);
      controller.enqueue(head);
    },
    flush() {
      if (seen !== length) throw new Error('the body is shorter than its Content-Length');
      if (head.length < HEADER) throw new Error(headerProblem(head));
    },
  }));
}

// `bytes=A-B` or `bytes=A-` of a file of `size` bytes: {offset, length}, null for none, or
// 'invalid' for one that cannot be served (416).
function rangeOf(header, size) {
  if (!header) return null;
  const match = /^bytes=(\d+)-(\d*)$/.exec(header.trim());
  if (!match) return 'invalid';
  const start = Number(match[1]);
  const end = match[2] === '' ? size - 1 : Math.min(Number(match[2]), size - 1);
  if (start >= size || end < start) return 'invalid';
  return {offset: start, length: end - start + 1};
}

// The uploads of the last minute from each address, where there is no rate limiting binding.
export class MemoryLimiter {
  #seen = new Map();
  #max;
  #now;
  constructor(max = LIMITS.perMinute, now = () => Date.now()) {
    this.#max = max;
    this.#now = now;
  }
  async limit({key}) {
    const now = this.#now(), since = now - 60000;
    const times = (this.#seen.get(key) ?? []).filter(time => time > since);
    if (this.#seen.size > 10000) this.#seen.clear(); // bounded: forget everyone rather than grow
    const success = times.length < this.#max;
    if (success) times.push(now);
    this.#seen.set(key, times);
    return {success};
  }
}
const fallbackLimiter = new MemoryLimiter();

// Answers a request whose path is /s or starts with /s/. `store` has R2's methods; `options`: now
// (ms, for tests), ip (the caller's address), limiter (limit({key}) -> {success}, as Workers' rate
// limiting binding has it; default: MemoryLimiter), origin (where the links point; default: the
// request's), page (the page's path; default "/").
export async function handleSnapshots(request, store, options = {}) {
  const now = options.now ?? Date.now();
  const url = new URL(request.url);
  const origin = options.origin ?? url.origin;
  const id = url.pathname.replace(/^\/s\/?/, '');
  if (request.method === 'OPTIONS')
    return new Response(null, {status: 204, headers: {...CORS, 'access-control-allow-methods': 'GET, HEAD',
      'access-control-allow-headers': 'range, if-match', 'access-control-max-age': '86400'}});
  if (!id) {
    if (request.method !== 'POST' && request.method !== 'PUT') return text(404, 'not found');
    return upload(request, store, options, now, origin);
  }
  if (!ID.test(id)) return text(404, 'not found');
  const key = `s/${id}`;
  if (request.method === 'DELETE') {
    const object = await store.head(key);
    if (!object) return text(404, 'not found');
    const given = /^Bearer (\S+)$/.exec(request.headers.get('authorization') ?? '')?.[1];
    if (!given || (await sha256(given)) !== object.customMetadata?.token) return text(403, 'not your snapshot');
    await store.delete(key);
    return new Response(null, {status: 204, headers: CORS});
  }
  if (request.method !== 'GET' && request.method !== 'HEAD')
    return text(405, 'method not allowed', {allow: 'GET, HEAD, DELETE'});
  const object = await store.head(key);
  if (!object) return text(404, 'not found');
  const expires = Number(object.customMetadata?.uploaded) + LIMITS.ttlMs;
  if (!(expires > now)) {
    await store.delete(key);
    return text(404, 'not found (expired)');
  }
  const etag = object.httpEtag;
  const ifMatch = request.headers.get('if-match');
  if (ifMatch && ifMatch !== '*' && !ifMatch.split(',').map(tag => tag.trim()).includes(etag))
    return text(412, 'the snapshot changed');
  const headers = {
    ...CORS,
    'content-type': 'application/octet-stream',
    'accept-ranges': 'bytes',
    etag,
    'cache-control': 'private, no-store',
    'x-content-type-options': 'nosniff',
    'x-vmia-expires': new Date(expires).toISOString(),
  };
  const range = rangeOf(request.headers.get('range'), object.size);
  if (range === 'invalid') return text(416, 'range not satisfiable', {'content-range': `bytes */${object.size}`});
  if (!range) {
    const body = request.method === 'HEAD' ? null : (await store.get(key))?.body;
    return new Response(body, {status: 200, headers: {...headers, 'content-length': String(object.size)}});
  }
  const body = request.method === 'HEAD' ? null : (await store.get(key, {range}))?.body;
  return new Response(body, {status: 206, headers: {...headers, 'content-length': String(range.length),
    'content-range': `bytes ${range.offset}-${range.offset + range.length - 1}/${object.size}`}});
}

async function upload(request, store, options, now, origin) {
  const {success} = await (options.limiter ?? fallbackLimiter).limit({key: options.ip ?? 'unknown'});
  if (!success) return text(429, `at most ${LIMITS.perMinute} uploads a minute from one address`, {'retry-after': '60'});
  const declared = request.headers.get('content-length');
  if (declared === null || !/^\d+$/.test(declared)) return text(411, 'say the snapshot\'s length (Content-Length)');
  const length = Number(declared);
  if (length > LIMITS.bytes)
    return text(413, `a snapshot of ${length} bytes is more than this server keeps (${LIMITS.bytes})`);
  if (length < HEADER || !request.body) return text(400, 'too short for a snapshot');
  const id = random(), token = random();
  let body = checked(request.body, length);
  // R2 stores a stream only when it knows its length (Workers' FixedLengthStream).
  if (typeof FixedLengthStream === 'function') {
    const fixed = new FixedLengthStream(length);
    body.pipeTo(fixed.writable).catch(() => {});
    body = fixed.readable;
  }
  try {
    await store.put(`s/${id}`, body, {
      httpMetadata: {contentType: 'application/octet-stream'},
      customMetadata: {uploaded: String(now), token: await sha256(token)},
    });
  } catch (error) {
    await store.delete(`s/${id}`).catch(() => {});
    return text(400, `not kept: ${error.message}`);
  }
  const snapshot = `${origin}/s/${id}`;
  return new Response(JSON.stringify({id, url: snapshot, link: `${origin}${options.page ?? '/'}?restore=${encodeURIComponent(snapshot)}`,
                                      token, size: length, expires: new Date(now + LIMITS.ttlMs).toISOString()}), {
    status: 201, headers: {'content-type': 'application/json', 'cache-control': 'no-store', ...CORS},
  });
}
