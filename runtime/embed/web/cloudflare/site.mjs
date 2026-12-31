// The browser page on Cloudflare Workers (refactor/39-terminals.md, section 6.3): every file of the
// page's directory (tools/build_web.sh) is an object of an R2 bucket, served as it is. R2 and not
// Workers static assets: a static asset may not exceed 25 MiB, and deploy.sh uploads with the plain
// R2 object API. The page needs no special header (no COOP/COEP); every response has the site's
// security headers (headers.mjs: the content security policy, framing by this site alone).
//
// Caching (section 6.3, "缓存"):
//   - a file whose name is its content's digest (rootfs-SHA256.pack, rootfs[-mt].aot.d/SHA256.wasm) is
//     immutable: browsers keep it a year without asking again;
//   - every other file (index.html, page.mjs, vmia.wasm, ...; their names do not change when they
//     do) is revalidated on each load (no-cache, its R2 ETag: an unchanged file is a 304);
//   - both are kept in the Cloudflare data centre's cache (the Cache API) under a key that carries
//     the site's version (SITE_VERSION, the digest of the whole site that deploy.sh gives the Worker;
//     none for an immutable file): a hit, a 304 or a range of it are answered from there without
//     reading R2, and a deploy that changes the site changes every key. The Worker itself still runs
//     for every request: on a custom domain it is in front of the cache.
//
// Paths: /s is the shared sessions (snapshots.mjs), in a bucket of their own (SNAPSHOTS): deploy.sh's
// sync deletes from SITE what the build did not make. With SHARE_ORIGIN (a var: the shares' own
// host, e.g. https://snap.wisp.me, a custom domain of this same Worker) the shares are served there
// alone: that host answers /s and nothing else, and /s/ID on the page's host redirects there, so
// that what anyone uploads is never on the page's origin. PAGE_ORIGIN is where the links point.
// /ticket mints the tickets of the site's Wisp relay (handleTicket).
import {LIMITS, ShareBudget, durableBudget, handleSnapshots, limitsOf} from './snapshots.mjs';
import {securityHeaders} from './headers.mjs';
import {clientKey, mintTicket} from '../../wisp/ticket.mjs';

export {ShareBudget};

const TYPES = {
    html: 'text/html; charset=utf-8',
    mjs: 'text/javascript; charset=utf-8',
    js: 'text/javascript; charset=utf-8',
    css: 'text/css; charset=utf-8',
    jpg: 'image/jpeg',
    png: 'image/png',
    webp: 'image/webp',
    wasm: 'application/wasm',
    json: 'application/json',
    txt: 'text/plain; charset=utf-8',
    // install.sh and install.ps1 (tools/build_web.sh): shown as text in a browser, run through a pipe.
    sh: 'text/plain; charset=utf-8',
    ps1: 'text/plain; charset=utf-8',
};
// Names that are their content's digest.
export const IMMUTABLE = /^(rootfs-[0-9a-f]{64}\.pack|rootfs(?:-mt)?\.aot\.d\/[0-9a-f]{64}\.wasm)$/;
const YEAR = 'public, max-age=31536000, immutable';

// GET /ticket (refactor/40-wisp.md, section 7.2): {ticket, expires}, a ticket of the Wisp relay for
// the client that asks (an IPv4 address, an IPv6 /64), signed with the secret this Worker and the
// relay's share (WISP_TICKET_SECRET). No CORS header: another site's page cannot read one. `limiter`
// is the TICKETS rate limiting binding (none: no limit, as under serve.mjs). Shared with serve.mjs.
export async function handleTicket(request, {secret, ip, limiter, now} = {}) {
    const headers = {'cache-control': 'no-store', 'x-content-type-options': 'nosniff'};
    const text = (status, body, more = {}) =>
        new Response(`${body}\n`, {status, headers: {...headers, 'content-type': 'text/plain; charset=utf-8', ...more}});
    if (request.method !== 'GET') return text(405, 'GET', {allow: 'GET'});
    if (!secret) return text(503, 'this site mints no tickets (no WISP_TICKET_SECRET)');
    const client = clientKey(ip);
    if (limiter && !(await limiter.limit({key: client})).success)
        return text(429, 'too many tickets for this address: wait a minute', {'retry-after': '60'});
    let minted;
    try {
        minted = await mintTicket(secret, client, now === undefined ? {} : {now});
    } catch (error) {
        return text(503, `no ticket: ${error.message}`);
    }
    return new Response(JSON.stringify(minted), {headers: {...headers, 'content-type': 'application/json'}});
}

const plain = (status, body, headers = {}) =>
    new Response(`${body}\n`, {status, headers: {...securityHeaders(), 'content-type': 'text/plain; charset=utf-8',
                                                 'cache-control': 'no-store', ...headers}});

// The object's key for a path, or a Response that refuses it.
function keyOf(pathname) {
    let key;
    try {
        key = decodeURIComponent(pathname);
    } catch {
        return plain(400, 'bad path: not a URL\'s percent-encoding');
    }
    key = key.replace(/^\/+/, '');
    if (key === '' || key.endsWith('/')) key += 'index.html';
    if (key.split('/').some((part) => part === '..' || part.startsWith('.')) || key.includes('\0'))
        return plain(404, 'not found');
    return key;
}

// A response of the file at `key` as the browser gets it: its type, its caching, the site's headers.
function dressed(response, key, status = response.status) {
    const headers = new Headers(response.headers);
    for (const [name, value] of Object.entries(securityHeaders(key))) headers.set(name, value);
    headers.set('content-type', TYPES[key.slice(key.lastIndexOf('.') + 1)] ?? 'application/octet-stream');
    headers.set('cache-control', IMMUTABLE.test(key) ? YEAR : 'no-cache');
    headers.set('accept-ranges', 'bytes');
    return new Response(status === 304 ? null : response.body, {status, headers});
}

// The file at `key` from R2 (env.SITE), through the data centre's cache where there is one
// (`cache`: caches.default; none on workers.dev and in tests that do not give one).
export async function serveFile(request, env, key, {cache = globalThis.caches?.default, waitUntil = () => {}} = {}) {
    const immutable = IMMUTABLE.test(key);
    const version = env.SITE_VERSION || '';
    const cacheKey = cache && (immutable || version)
        ? new URL(`/${key.split('/').map(encodeURIComponent).join('/')}${immutable ? '' : `?site=${version}`}`, request.url).href
        : null;
    if (cacheKey) {
        // Range, If-None-Match and If-Modified-Since are the cache's to answer (206, 304).
        const hit = await cache.match(new Request(cacheKey, {headers: request.headers}));
        if (hit) {
            const answer = dressed(hit, key);
            return request.method === 'HEAD' ? new Response(null, answer) : answer;
        }
    }
    const range = request.headers.get('range');
    const object = await env.SITE.get(key, {onlyIf: request.headers, ...(range ? {range: request.headers} : {})});
    if (object === null) return plain(404, 'not found');
    const headers = new Headers();
    object.writeHttpMetadata(headers);
    headers.set('etag', object.httpEtag);
    if (!('body' in object)) return dressed(new Response(null, {headers}), key, 304);
    if (range && object.range) {
        const asked = object.range;
        const offset = 'suffix' in asked ? object.size - asked.suffix : asked.offset ?? 0;
        const length = 'suffix' in asked ? asked.suffix : asked.length ?? object.size - offset;
        headers.set('content-range', `bytes ${offset}-${offset + length - 1}/${object.size}`);
        headers.set('content-length', String(length));
        return dressed(new Response(request.method === 'HEAD' ? null : object.body, {status: 206, headers}), key);
    }
    headers.set('content-length', String(object.size));
    if (request.method === 'HEAD') return dressed(new Response(null, {headers}), key);
    if (!cacheKey || request.headers.has('if-none-match') || request.headers.has('if-match') ||
        request.headers.has('if-modified-since') || request.headers.has('if-unmodified-since'))
        return dressed(new Response(object.body, {headers}), key);
    // The whole file: to the browser, and into the cache for the next one. The cached copy's own
    // caching is the cache's (versioned or immutable keys may live long); dressed() gives the browser its.
    const [mine, kept] = object.body.tee();
    const stored = new Headers(headers);
    stored.set('cache-control', immutable ? 'public, max-age=31536000' : 'public, max-age=604800');
    waitUntil(cache.put(cacheKey, new Response(kept, {headers: stored})).catch(() => {}));
    return dressed(new Response(mine, {headers}), key);
}

export default {
    async fetch(request, env, ctx) {
        const url = new URL(request.url);
        const path = url.pathname;
        const shareOrigin = env.SHARE_ORIGIN || '';
        const onShareHost = shareOrigin && url.origin === shareOrigin;
        if (path === '/s' || path.startsWith('/s/')) {
            if (!env.SNAPSHOTS) return plain(404, 'sharing sessions is not set up here');
            // A share on the page's host goes to the shares' own (GET and HEAD; the page uploads
            // and deletes there itself).
            if (shareOrigin && !onShareHost && path !== '/s' && (request.method === 'GET' || request.method === 'HEAD'))
                return new Response(null, {status: 308, headers: {location: `${shareOrigin}${path}`, 'cache-control': 'no-store',
                                                                  'access-control-allow-origin': '*'}});
            return handleSnapshots(request, env.SNAPSHOTS, {
                ip: request.headers.get('cf-connecting-ip') ?? undefined,
                limiter: env.UPLOADS, // Workers' rate limiting binding (wrangler.jsonc); else in memory
                budget: env.SHARE_BUDGET ? durableBudget(env.SHARE_BUDGET) : undefined, // else in memory
                origin: shareOrigin || undefined,
                pageOrigin: env.PAGE_ORIGIN || undefined,
            });
        }
        if (onShareHost)
            return plain(404, `the shared sessions of ${env.PAGE_ORIGIN || 'the page'}: nothing else is here`);
        if (path === '/ticket')
            return handleTicket(request, {secret: env.WISP_TICKET_SECRET, ip: request.headers.get('cf-connecting-ip'),
                                          limiter: env.TICKETS});
        if (request.method !== 'GET' && request.method !== 'HEAD')
            return plain(405, 'method not allowed', {allow: 'GET, HEAD'});
        const key = keyOf(path);
        if (key instanceof Response) return key;
        return serveFile(request, env, key, {waitUntil: (promise) => ctx?.waitUntil(promise)});
    },
};

// For tests/web/site_unit.mjs: what the shares' budget is with these vars.
export const shareLimits = (env) => ({...LIMITS, ...limitsOf(env)});
