// The browser page on Cloudflare Workers (refactor/39-terminals.md, section 6): every file of the
// page's directory (tools/build_web.sh) is an object of an R2 bucket, served as it is. R2 and not
// Workers static assets: a static asset may not exceed 25 MiB, and deploy.sh uploads with the plain
// R2 object API. The page needs no special header (no COOP/COEP). /s is the shared sessions
// (snapshots.mjs), in a bucket of their own (SNAPSHOTS): deploy.sh's sync deletes from SITE what the
// build did not make.
import {handleSnapshots} from './snapshots.mjs';

const TYPES = {
    html: 'text/html; charset=utf-8',
    mjs: 'text/javascript; charset=utf-8',
    js: 'text/javascript; charset=utf-8',
    css: 'text/css; charset=utf-8',
    wasm: 'application/wasm',
    json: 'application/json',
    txt: 'text/plain; charset=utf-8',
    // install.sh and install.ps1 (tools/build_web.sh): shown as text in a browser, run through a pipe.
    sh: 'text/plain; charset=utf-8',
    ps1: 'text/plain; charset=utf-8',
};

export default {
    async fetch(request, env) {
        const path = new URL(request.url).pathname;
        if (path === '/s' || path.startsWith('/s/')) {
            if (!env.SNAPSHOTS) return new Response('sharing sessions is not set up here\n', { status: 404 });
            return handleSnapshots(request, env.SNAPSHOTS, {
                ip: request.headers.get('cf-connecting-ip') ?? undefined,
                limiter: env.UPLOADS, // Workers' rate limiting binding (wrangler.jsonc); else in memory
            });
        }
        if (request.method !== 'GET' && request.method !== 'HEAD')
            return new Response('method not allowed', { status: 405, headers: { allow: 'GET, HEAD' } });
        let key = decodeURIComponent(new URL(request.url).pathname).replace(/^\/+/, '');
        if (key === '' || key.endsWith('/')) key += 'index.html';
        if (key.split('/').some((part) => part === '..' || part.startsWith('.')))
            return new Response('not found', { status: 404 });
        const object = await env.SITE.get(key, { onlyIf: request.headers });
        if (object === null) return new Response('not found', { status: 404 });
        const headers = new Headers();
        object.writeHttpMetadata(headers);
        headers.set('etag', object.httpEtag);
        headers.set('content-type', TYPES[key.slice(key.lastIndexOf('.') + 1)] ?? 'application/octet-stream');
        // The names do not carry a content hash, so every load asks again; an unchanged file is a 304.
        headers.set('cache-control', 'no-cache');
        headers.set('x-content-type-options', 'nosniff');
        if (!('body' in object)) return new Response(null, { status: 304, headers });
        return new Response(request.method === 'HEAD' ? null : object.body, { headers });
    },
};
