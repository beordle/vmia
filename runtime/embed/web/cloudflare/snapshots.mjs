// Shared sessions (refactor/39-terminals.md, section 6.7): Share link in the page uploads its
// snapshot here; the link it gives opens the page with ?restore=URL, which restores the session in
// the visitor's browser, and `vmia restore URL` reads the same URL natively with range requests.
// The same logic runs in the Cloudflare Worker (site.mjs, an R2 bucket) and in the development
// server (serve.mjs, a directory), behind a store with R2's methods (put, head, get with a range,
// delete), so that tests/web/snapshots_unit.mjs checks it in Node.
//
//   POST /s                body: a snapshot, its length in Content-Length
//                          201 {id, url, link, token, size, expires}: url is the snapshot's (on the
//                          shares' own host when there is one, options.origin), link the page that
//                          restores it (options.pageOrigin); the token is given only here
//   GET|HEAD /s/ID         the snapshot; Range: bytes=A-B or A- gives 206 with Content-Range;
//                          If-Match honoured (412); 404 when there is none or it expired
//   DELETE /s/ID           Authorization: Bearer TOKEN: 204, or 403 with another token
//
// Rules against abuse (section 6.7, "限制"):
//   - an ID is 128 random bits (22 characters of base64url) and nothing lists them (GET /s is 404);
//   - a body says its length, at most LIMITS.bytes (16 MiB), and is a snapshot's frame: the header
//     ("VMIASNAP", a format a restore of today takes, 0), then sections (u32 type, u32 flags, u64
//     length, payload) that tile the body exactly, the first the snapshot's header section (or a
//     session's, for more than one process) and the last the end section, empty, at the end. Checked as it streams, so nothing else is kept. What
//     the payloads hold is not checked: a snapshot can hold any memory;
//   - an upload from a browser page of another origin than the site's (Origin) is refused;
//   - an upload expires LIMITS.ttlMs after it was made: every read checks the time kept with it
//     (and deletes it then), and the bucket's lifecycle rule deletes what nobody read (deploy.sh);
//   - LIMITS.perMinute uploads a minute from one client (an IPv4 address, an IPv6 /64:
//     ../../wisp/ticket.mjs clientKey): Workers' rate limiting binding (env.UPLOADS) where there is
//     one, else a count in this isolate's memory (best effort: an isolate is one of many);
//   - a budget of bytes a day, LIMITS.dailyBytes in all and LIMITS.clientDailyBytes for one client,
//     reserved before the body is read and given back when it is not kept: the Durable Object
//     ShareBudget (one instance, so that the count is exact) where there is one, else MemoryBudget;
//   - the delete token is kept only as its SHA-256.
import {clientKey} from '../../wisp/ticket.mjs';

export const LIMITS = {
  // A shell's snapshot is 1.1 to 1.2 MiB (check H, 2026-12-14; a native one of busybox sh 1.13 MiB),
  // what an example program run in it adds is its 20 KiB, and a file the guest wrote is its
  // compressed size (1 MiB of random bytes adds 1 MiB, 4 MiB of zeros nothing). 16 MiB is that and
  // room for `apk update` (its two indexes, about 3 MiB) and a few small packages; a session that
  // installed something large is a Download file, not a link.
  bytes: 16 * 1024 * 1024,
  ttlMs: 7 * 24 * 60 * 60 * 1000,
  perMinute: 10,
  // 4 GiB a day is about 3,500 shell sessions, and at most 28 GiB kept (7 days); one client at most
  // 128 MiB of it, so that one address cannot use up the day.
  dailyBytes: 4 * 1024 * 1024 * 1024,
  clientDailyBytes: 128 * 1024 * 1024,
};
const MAGIC = 'VMIASNAP';
const HEADER = 16; // MAGIC, u32 format, u32 0 (core/snapshot/snapshot.h)
const SECTION = 16; // u32 type, u32 flags, u64 length
// SNAPSHOT_END, SNAPSHOT_HEADER, and SNAPSHOT_SESSION: the first section of a snapshot of more than one
// process (a shell with a program running in it: core/snapshot/session_format.c).
const SECTION_END = 0, SECTION_HEADER = 1, SECTION_SESSION = 14;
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
  const view = new DataView(bytes.buffer, bytes.byteOffset, HEADER);
  const format = view.getUint32(8, true);
  if (!FORMATS.includes(format)) return `a snapshot of format ${format}, which a restore of today does not take`;
  if (view.getUint32(12, true) !== 0) return 'not a vmia snapshot (its header\'s last word is not 0)';
  return '';
}

// The sections of a body of `length` bytes, as its chunks come (take(chunk, offset)): throws when
// they do not tile it as a snapshot's do. finish() throws when the end section never came.
export function sectionWalker(length) {
  let next = HEADER;      // where the next section's own header begins
  let pending = [];       // its bytes so far
  let count = 0, ended = false;
  return {
    take(chunk, at) {
      let i = Math.max(0, next - at);
      while (i < chunk.length) {
        if (ended) throw new Error('bytes after the snapshot\'s end section');
        const piece = chunk.subarray(i, i + SECTION - pending.length);
        pending.push(...piece);
        i += piece.length;
        if (pending.length < SECTION) return;
        const view = new DataView(Uint8Array.from(pending).buffer);
        pending = [];
        const type = view.getUint32(0, true), low = view.getUint32(8, true), high = view.getUint32(12, true);
        const start = at + i;
        if (count++ === 0 && type !== SECTION_HEADER && type !== SECTION_SESSION)
          throw new Error('not a vmia snapshot (its first section is not its header)');
        if (high >= 0x200000) throw new Error('a section longer than the snapshot');
        const size = high * 2 ** 32 + low;
        if (type === SECTION_END) {
          if (size !== 0 || start !== length) throw new Error('the snapshot\'s end section is not at its end');
          ended = true;
          next = start;
          continue;
        }
        next = start + size;
        if (next > length - SECTION) throw new Error('a section runs past the snapshot\'s end');
        i = next - at;
      }
    },
    finish() {
      if (!ended) throw new Error('the snapshot has no end section');
    },
  };
}

// The body, checked as it streams: its header first, its sections, and that it is as long as it said.
function checked(body, length) {
  let seen = 0;
  let head = new Uint8Array(0);
  const sections = sectionWalker(length);
  return body.pipeThrough(new TransformStream({
    transform(chunk, controller) {
      seen += chunk.byteLength;
      if (seen > length) throw new Error('the body is longer than its Content-Length');
      if (head.length >= HEADER) {
        sections.take(chunk, seen - chunk.byteLength);
        return controller.enqueue(chunk);
      }
      const joined = new Uint8Array(head.length + chunk.byteLength);
      joined.set(head);
      joined.set(chunk, head.length);
      head = joined;
      if (head.length < HEADER && seen < length) return;
      const problem = headerProblem(head);
      if (problem) throw new Error(problem);
      sections.take(head, 0);
      controller.enqueue(head);
    },
    flush() {
      if (seen !== length) throw new Error('the body is shorter than its Content-Length');
      if (head.length < HEADER) throw new Error(headerProblem(head));
      sections.finish();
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

// The uploads of the last minute from each client, where there is no rate limiting binding.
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

// The day's bytes, in all and by client, in a store with get, put and deleteAll (a Durable Object's
// storage, or a Map's stand-in): {ok, why} for a reservation of `bytes`, kept when ok.
export async function reserveBytes(storage, {day, client, bytes, limits = LIMITS}) {
  if ((await storage.get('day')) !== day) {
    await storage.deleteAll();
    await storage.put('day', day);
  }
  const total = (await storage.get('total')) ?? 0, own = (await storage.get(`client ${client}`)) ?? 0;
  if (total + bytes > limits.dailyBytes) return {ok: false, why: 'the site took all the sessions it keeps today: try again tomorrow, or Download file'};
  if (own + bytes > limits.clientDailyBytes) return {ok: false, why: `at most ${limits.clientDailyBytes} bytes a day from one address`};
  await storage.put('total', total + bytes);
  await storage.put(`client ${client}`, own + bytes);
  return {ok: true};
}
export async function refundBytes(storage, {day, client, bytes}) {
  if ((await storage.get('day')) !== day) return;
  await storage.put('total', Math.max(0, ((await storage.get('total')) ?? 0) - bytes));
  await storage.put(`client ${client}`, Math.max(0, ((await storage.get(`client ${client}`)) ?? 0) - bytes));
}

// The budget as a Durable Object (site.mjs exports it; wrangler.jsonc binds it as SHARE_BUDGET):
// one instance, by the name "global", whose calls run one at a time with its storage, so that two
// uploads cannot both take the last bytes. POST /reserve and /refund, {day, client, bytes}.
export class ShareBudget {
  constructor(state, env) {
    this.storage = state.storage;
    this.env = env;
  }
  async fetch(request) {
    const {day, client, bytes} = await request.json();
    const limits = {...LIMITS, ...limitsOf(this.env)};
    if (new URL(request.url).pathname === '/refund') {
      await refundBytes(this.storage, {day, client, bytes});
      return Response.json({ok: true});
    }
    return Response.json(await reserveBytes(this.storage, {day, client, bytes, limits}));
  }
}
// SHARE_DAILY_BYTES and SHARE_CLIENT_DAILY_BYTES (vars) in place of LIMITS'.
export function limitsOf(env = {}) {
  const limits = {};
  if (Number(env.SHARE_DAILY_BYTES) > 0) limits.dailyBytes = Number(env.SHARE_DAILY_BYTES);
  if (Number(env.SHARE_CLIENT_DAILY_BYTES) > 0) limits.clientDailyBytes = Number(env.SHARE_CLIENT_DAILY_BYTES);
  return limits;
}
// The Durable Object behind the budget's interface: reserve(...) -> {ok, why}, refund(...).
export function durableBudget(namespace) {
  const stub = namespace.get(namespace.idFromName('global'));
  const call = async (what, body) => (await stub.fetch(`https://budget/${what}`, {method: 'POST', body: JSON.stringify(body)})).json();
  return {reserve: body => call('reserve', body), refund: body => call('refund', body)};
}
// The same in this isolate's memory (serve.mjs, tests): exact for one process.
export class MemoryBudget {
  #map = new Map();
  #storage = {
    get: async key => this.#map.get(key),
    put: async (key, value) => void this.#map.set(key, value),
    deleteAll: async () => this.#map.clear(),
  };
  #limits;
  constructor(limits = LIMITS) {
    this.#limits = limits;
  }
  reserve(body) { return reserveBytes(this.#storage, {...body, limits: this.#limits}); }
  refund(body) { return refundBytes(this.#storage, body); }
}
const fallbackBudget = new MemoryBudget();

// Answers a request whose path is /s or starts with /s/. `store` has R2's methods; `options`: now
// (ms, for tests), ip (the caller's address), limiter (limit({key}) -> {success}, as Workers' rate
// limiting binding has it; default: MemoryLimiter), budget (reserve and refund; default:
// MemoryBudget), origin (where the snapshots' URLs point; default: the request's), pageOrigin
// (where the links point; default: the request's), page (the page's path; default "/"), origins
// (the pages that may upload from a browser besides the request's own origin and pageOrigin).
export async function handleSnapshots(request, store, options = {}) {
  const now = options.now ?? Date.now();
  const url = new URL(request.url);
  const origin = options.origin ?? url.origin;
  const id = url.pathname.replace(/^\/s\/?/, '');
  if (request.method === 'OPTIONS')
    return new Response(null, {status: 204, headers: {...CORS, 'access-control-allow-methods': 'GET, HEAD, POST, DELETE',
      'access-control-allow-headers': 'range, if-match, content-type, authorization', 'access-control-max-age': '86400'}});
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
    'content-disposition': 'attachment; filename="session.vmia-snap"',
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
  const pageOrigin = options.pageOrigin ?? new URL(request.url).origin;
  const from = request.headers.get('origin');
  if (from && ![new URL(request.url).origin, pageOrigin, ...(options.origins ?? [])].includes(from))
    return text(403, 'uploads come from the site\'s own page');
  const client = clientKey(options.ip);
  const {success} = await (options.limiter ?? fallbackLimiter).limit({key: client});
  if (!success) return text(429, `at most ${LIMITS.perMinute} uploads a minute from one address`, {'retry-after': '60'});
  const declared = request.headers.get('content-length');
  if (declared === null || !/^\d+$/.test(declared)) return text(411, 'say the snapshot\'s length (Content-Length)');
  const length = Number(declared);
  if (length > LIMITS.bytes)
    return text(413, `a snapshot of ${length} bytes is more than this server keeps (${LIMITS.bytes}); Download file keeps any`);
  if (length < HEADER + 2 * SECTION || !request.body) return text(400, 'too short for a snapshot');
  const budget = options.budget ?? fallbackBudget;
  const reservation = {day: new Date(now).toISOString().slice(0, 10), client, bytes: length};
  const reserved = await budget.reserve(reservation);
  if (!reserved.ok) return text(503, `not kept: ${reserved.why}`, {'retry-after': '3600'});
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
    await budget.refund(reservation);
    return text(400, `not kept: ${error.message}`);
  }
  const snapshot = `${origin}/s/${id}`;
  return new Response(JSON.stringify({id, url: snapshot, link: `${pageOrigin}${options.page ?? '/'}?restore=${encodeURIComponent(snapshot)}`,
                                      token, size: length, expires: new Date(now + LIMITS.ttlMs).toISOString()}), {
    status: 201, headers: {'content-type': 'application/json', 'cache-control': 'no-store', ...CORS},
  });
}
