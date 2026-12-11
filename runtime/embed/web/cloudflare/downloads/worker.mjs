import { downloadIndex } from './download_index.mjs';

const DOWNLOAD = /^\/downloads\/(v[0-9][A-Za-z0-9._-]*)\/(vmia-[a-z0-9_-]+\.(?:tar\.gz|zip)|SHA256SUMS\.txt)$/;

async function homepage(request) {
    if (request.method !== 'GET') return fetch(request);

    const headers = new Headers(request.headers);
    headers.delete('if-none-match');
    headers.delete('if-modified-since');
    const origin = await fetch(new Request(request, { headers }));
    if (origin.status !== 200 || !origin.headers.get('content-type')?.startsWith('text/html')) return origin;

    const result = new HTMLRewriter().on('#quickApps', {
        element(toolbar) {
            toolbar.prepend(
                '<a class="tbtn" href="/downloads/" style="display:inline-flex;align-items:center;flex-shrink:0;text-decoration:none">Downloads</a>',
                { html: true });
        },
    }).transform(origin);
    result.headers.delete('etag');
    result.headers.delete('last-modified');
    return result;
}

export default {
    async fetch(request, env) {
        const url = new URL(request.url);
        if (url.pathname === '/') return homepage(request);
        if (request.method !== 'GET' && request.method !== 'HEAD') {
            return new Response(null, { status: 405, headers: { allow: 'GET, HEAD' } });
        }
        if (url.pathname === '/downloads') return Response.redirect(new URL('/downloads/', url), 308);
        if (url.pathname === '/downloads/') return downloadIndex(env.RELEASES, request.method);

        const match = DOWNLOAD.exec(url.pathname);
        if (!match) return new Response(null, { status: 404 });

        const [, version, name] = match;
        const key = `${version}/${name}`;
        const object = request.method === 'HEAD' ? await env.RELEASES.head(key) : await env.RELEASES.get(key);
        if (!object) return new Response(null, { status: 404, headers: { 'cache-control': 'no-store' } });

        const headers = new Headers();
        object.writeHttpMetadata(headers);
        headers.set('content-length', String(object.size));
        headers.set('content-disposition', `attachment; filename="${name}"`);
        headers.set('etag', object.httpEtag);
        headers.set('x-content-type-options', 'nosniff');
        return new Response(object.body ?? null, { headers });
    },
};
