// The Worker of the wisp.me homepage (website/README.md; runtime/refactor/51-release.md, section
// 4.3). It serves the files website/build.py made, from the Worker's static assets (wrangler.jsonc:
// the ASSETS binding, which maps / to index.html and /zh/ to zh/index.html), on the apex routes
// wrangler.jsonc names; every other path of wisp.me (/downloads/ is the mirror's Worker) is not
// routed here. What this adds is the headers: a content security policy that allows the page's own
// files and nothing else, no framing, and revalidation on every load, so that a deploy is seen at
// once (the files' names do not change when they do).

export const CSP = [
    "default-src 'none'",
    "script-src 'self'",
    "style-src 'self'",
    "img-src 'self' data:",
    "base-uri 'none'",
    "form-action 'none'",
    "frame-ancestors 'none'",
].join('; ');

export function headersFor(response) {
    const headers = new Headers(response.headers);
    headers.set('content-security-policy', CSP);
    headers.set('x-content-type-options', 'nosniff');
    headers.set('x-frame-options', 'DENY');
    headers.set('referrer-policy', 'strict-origin-when-cross-origin');
    headers.set('cache-control', 'no-cache');
    return headers;
}

export default {
    async fetch(request, env) {
        if (request.method !== 'GET' && request.method !== 'HEAD') {
            return new Response('method not allowed\n', {status: 405, headers: {allow: 'GET, HEAD'}});
        }
        const response = await env.ASSETS.fetch(request);
        return new Response(response.body, {status: response.status, statusText: response.statusText,
                                            headers: headersFor(response)});
    },
};
