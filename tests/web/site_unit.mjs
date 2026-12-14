// The page's Worker (runtime/embed/web/cloudflare/site.mjs) in Node, without Cloudflare: R2, the
// Cache API and the rate limiting binding are stand-ins with their methods (refactor/39-terminals.md,
// section 6.3; refactor/40-wisp.md, section 7.2): /ticket; the files' types and caching, cached hits
// answered without R2, a version per deploy; malformed and hidden paths; the security headers.
// Prints one line a check; exits 1 when one fails.
//
//   node tests/web/site_unit.mjs
import site, {handleTicket} from '../../runtime/embed/web/cloudflare/site.mjs';
import {contentSecurityPolicy} from '../../runtime/embed/web/cloudflare/headers.mjs';
import {clientKey, ticketProblem} from '../../runtime/embed/wisp/ticket.mjs';

let failures = 0;
function check(name, ok, detail = '') {
  console.log(`site: ${name} ${ok ? 'ok' : `FAILED ${detail}`}`);
  if (!ok) ++failures;
}
const SECRET = 'the secret both Workers hold, thirty-two bytes or more';

// ---- /ticket ------------------------------------------------------------------------------------
{
  const get = (method = 'GET') => new Request('https://play.example/ticket', {method});
  const answer = await handleTicket(get(), {secret: SECRET, ip: '2001:db8:1:2::5'});
  const body = await answer.json();
  check('ticket: minted for the /64', answer.status === 200 && answer.headers.get('cache-control') === 'no-store' &&
        !answer.headers.has('access-control-allow-origin') &&
        await ticketProblem(SECRET, body.ticket, clientKey('2001:db8:1:2::77')) === '' &&
        await ticketProblem(SECRET, body.ticket, clientKey('2001:db8:1:3::5')) !== '', JSON.stringify(body));
  check('ticket: no secret, 503; POST, 405', (await handleTicket(get(), {ip: '192.0.2.1'})).status === 503 &&
        (await handleTicket(get('POST'), {secret: SECRET, ip: '192.0.2.1'})).status === 405);
  const keys = [];
  const limiter = {limit: async ({key}) => (keys.push(key), {success: keys.length <= 1})};
  const first = await handleTicket(get(), {secret: SECRET, ip: '192.0.2.1', limiter});
  const second = await handleTicket(get(), {secret: SECRET, ip: '192.0.2.1', limiter});
  check('ticket: rate limited by client', first.status === 200 && second.status === 429 && keys[0] === '192.0.2.1');
}

// ---- Files: types, caching, the cache in front of R2, bad paths -----------------------------------
// R2's get as site.mjs uses it (onlyIf If-None-Match, a range from the request's headers), in memory.
class Bucket {
  gets = 0;
  objects = new Map();
  put(key, text) {
    const bytes = new TextEncoder().encode(text);
    this.objects.set(key, {bytes, etag: `"${key.length}-${bytes.length}"`});
  }
  async get(key, {onlyIf, range} = {}) {
    ++this.gets;
    const object = this.objects.get(key);
    if (!object) return null;
    const base = {size: object.bytes.length, httpEtag: object.etag, writeHttpMetadata() {}};
    if (onlyIf?.get?.('if-none-match') === object.etag) return base;
    const asked = range?.get?.('range') && /bytes=(\d+)-(\d+)/.exec(range.get('range'));
    if (asked) {
      const offset = Number(asked[1]), length = Number(asked[2]) - offset + 1;
      return {...base, range: {offset, length}, body: new Response(object.bytes.slice(offset, offset + length)).body};
    }
    return {...base, body: new Response(object.bytes).body};
  }
}
// The Cache API's match and put, as Cloudflare documents them: If-None-Match is a 304.
class Cache {
  entries = new Map();
  async match(request) {
    const hit = this.entries.get(request.url);
    if (!hit) return undefined;
    if (request.headers.get('if-none-match') === hit.headers.get('etag')) return new Response(null, {status: 304, headers: hit.headers});
    return new Response(hit.body, {headers: hit.headers});
  }
  async put(url, response) {
    const body = new Uint8Array(await response.arrayBuffer());
    this.entries.set(String(url), {body, headers: response.headers});
  }
}
{
  const bucket = new Bucket();
  const pack = `rootfs-${'c'.repeat(64)}.pack`;
  for (const [key, text] of [['index.html', '<!DOCTYPE html>'], ['page.mjs', 'export {};'], ['vmia.wasm', 'wasm'], [pack, 'PACK'],
                             [`rootfs.aot.d/${'d'.repeat(64)}.wasm`, 'aot'], ['vendor/xterm/xterm.mjs', 'xterm'], ['rootfs.pack', 'PACK']])
    bucket.put(key, text);
  const cache = new Cache();
  const pending = [];
  const env = {SITE: bucket, SITE_VERSION: 'v1'};
  const get = (path, headers = {}, options = {}) => site.fetch(new Request(`https://play.example${path}`, {headers}),
    {...env, ...options.env}, {waitUntil: promise => pending.push(promise)});
  globalThis.caches = {default: cache};
  const index = await get('/');
  const html = await index.text();
  await Promise.all(pending);
  check('files: index.html, revalidated', index.status === 200 && html === '<!DOCTYPE html>' &&
        index.headers.get('cache-control') === 'no-cache' && index.headers.get('content-type').startsWith('text/html') &&
        index.headers.get('etag') === bucket.objects.get('index.html').etag);
  const packAnswer = await get(`/${pack}`);
  await packAnswer.text();
  await Promise.all(pending);
  check('files: a content-addressed pack, immutable', packAnswer.headers.get('cache-control') === 'public, max-age=31536000, immutable');
  const module = await get(`/rootfs.aot.d/${'d'.repeat(64)}.wasm`);
  check('files: a content-addressed module, immutable', /immutable/.test(module.headers.get('cache-control')) &&
        module.headers.get('content-type') === 'application/wasm');
  for (const path of ['/page.mjs', '/vmia.wasm', '/vendor/xterm/xterm.mjs', '/rootfs.pack'])
    if ((await get(path)).headers.get('cache-control') !== 'no-cache') check(`files: ${path} revalidated`, false);
  // The second time from the cache, R2 untouched: whole, and as a 304.
  const gets = bucket.gets;
  const again = await get('/');
  const revalidated = await get('/', {'if-none-match': bucket.objects.get('index.html').etag});
  const packAgain = await get(`/${pack}`);
  check('files: cached hits do not read R2', bucket.gets === gets && again.status === 200 && await again.text() === '<!DOCTYPE html>' &&
        revalidated.status === 304 && packAgain.status === 200 && again.headers.get('cache-control') === 'no-cache' &&
        packAgain.headers.get('cache-control') === 'public, max-age=31536000, immutable', `${bucket.gets - gets} gets`);
  // Another version of the site is another key; an immutable file keeps its own.
  const before = bucket.gets;
  await (await get('/', {}, {env: {SITE_VERSION: 'v2'}})).text();
  await (await get(`/${pack}`, {}, {env: {SITE_VERSION: 'v2'}})).text();
  check('files: a new version reads R2 again, not for immutable files', bucket.gets === before + 1);
  // Without SITE_VERSION nothing but immutable files is cached.
  const none = bucket.gets;
  await (await get('/page.mjs', {}, {env: {SITE_VERSION: ''}})).text();
  await (await get('/page.mjs', {}, {env: {SITE_VERSION: ''}})).text();
  check('files: no version, no cache', bucket.gets === none + 2);
  // A range of a file R2 has not cached.
  const part = await get('/vmia.wasm', {range: 'bytes=1-2'}, {env: {SITE_VERSION: ''}});
  check('files: a range', part.status === 206 && await part.text() === 'as' && part.headers.get('content-range') === 'bytes 1-2/4');
  const bad = await get('/%E0%A4%A');
  check('files: a malformed path is 400', bad.status === 400);
  check('files: hidden and parent paths 404', (await get('/.sync/retired.json')).status === 404 &&
        (await get('/a/..%2findex.html')).status === 404 && (await get('/nothing.mjs')).status === 404);
  check('files: POST 405', (await site.fetch(new Request('https://play.example/page.mjs', {method: 'POST'}), env, {})).status === 405);
  delete globalThis.caches;
}

// ---- The security headers -------------------------------------------------------------------------
{
  const bucket = new Bucket();
  bucket.put('index.html', '<!DOCTYPE html>');
  const answer = await site.fetch(new Request('https://play.example/'), {SITE: bucket}, {});
  const csp = answer.headers.get('content-security-policy') ?? '';
  check('headers: a CSP on the page', /script-src 'self' 'wasm-unsafe-eval'(;|$)/.test(csp) && /frame-ancestors 'self'/.test(csp) &&
        /object-src 'none'/.test(csp) && /worker-src 'self' blob:/.test(csp) && !/unsafe-eval'/.test(csp.replace("'wasm-unsafe-eval'", '')) &&
        answer.headers.get('x-frame-options') === 'SAMEORIGIN', csp);
  check('headers: inline scripts only where a page has one', /'unsafe-inline'/.test(contentSecurityPolicy('mini_desktop.html').split(';')[1]) &&
        !/'unsafe-inline'/.test(contentSecurityPolicy('index.html').split(';')[1]) &&
        /ws:/.test(contentSecurityPolicy('', {local: true})) && !/ws:/.test(contentSecurityPolicy('').replace('wss:', '')));
  const missing = await site.fetch(new Request('https://play.example/nothing'), {SITE: bucket}, {});
  check('headers: also on an error', missing.status === 404 && missing.headers.has('content-security-policy'));
}

process.exit(failures ? 1 : 0);
