// The headers every response of the page's site carries (refactor/39-terminals.md, section 6.3):
// the Worker (site.mjs) and the development server (serve.mjs) send the same, so that check H runs
// the page under the policy the site has.
//
// The content security policy is what the page needs and no more: its own scripts and workers
// ('self'), WebAssembly compiled from bytes ('wasm-unsafe-eval': vmia.wasm and the code made ahead
// of time), workers and downloads from blob: URLs, styles inline (index.html's, xterm.js's),
// connections to itself, to any https: URL (?restore= takes a snapshot from anywhere) and wss:
// relay (?wisp=); no plugins, no <base>, no forms, and no framing by another site. The two pages
// with an inline module (mini_desktop.html, probe/index.html) also get 'unsafe-inline' for scripts.
// `local` (serve.mjs) adds http: and ws: to the connections: a relay and a snapshot on this machine.

const INLINE_SCRIPTS = new Set(['mini_desktop.html', 'probe/index.html']);

export function contentSecurityPolicy(key = '', {local = false} = {}) {
  const script = ["'self'", "'wasm-unsafe-eval'", ...(INLINE_SCRIPTS.has(key) ? ["'unsafe-inline'"] : [])];
  const connect = ["'self'", 'https:', 'wss:', 'blob:', 'data:', ...(local ? ['http:', 'ws:'] : [])];
  return [
    "default-src 'self'",
    `script-src ${script.join(' ')}`,
    "worker-src 'self' blob:",
    `connect-src ${connect.join(' ')}`,
    "img-src 'self' data: blob:",
    "style-src 'self' 'unsafe-inline'",
    "font-src 'self' data:",
    "media-src 'self' blob:",
    "object-src 'none'",
    "base-uri 'none'",
    "form-action 'none'",
    "frame-ancestors 'self'",
  ].join('; ');
}

// The headers of a file of the site at `key` (its path without the leading slash).
export function securityHeaders(key = '', options = {}) {
  return {
    'content-security-policy': contentSecurityPolicy(key, options),
    'x-frame-options': 'SAMEORIGIN',
    'x-content-type-options': 'nosniff',
    'referrer-policy': 'strict-origin-when-cross-origin',
  };
}
