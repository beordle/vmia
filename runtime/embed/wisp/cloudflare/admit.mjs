// Who the Cloudflare Worker's relay lets in, and where it lets their streams go (worker.mjs;
// refactor/40-wisp.md, section 7). Pure, so that Node tests it (tests/wisp/unit.mjs).
//
// A WebSocket upgrade is accepted when:
//   - WISP_TOKEN (a secret: `wrangler secret put WISP_TOKEN`) is unset, or the URL's query has
//     token=WISP_TOKEN: a page's WebSocket cannot send a header of its own;
//   - it has an Origin (a browser's page) among ALLOWED_ORIGINS (a var: origins separated by
//     commas or spaces; "*" for any), or it has none (a client that is no browser) and the token
//     was given. An Origin is only what a browser says of the page; anything else can send any, so
//     the token is the only authentication, and the origins keep other sites' pages from using the
//     relay through their visitors' browsers.
// Refused: 426 without an upgrade, 401 for a missing or wrong token, 403 for an origin not allowed.
//
// A destination is refused (Wisp CLOSE 0x48, the guest's EACCES) when it is an address that is not
// public (policy.mjs: loopback, private, link-local, ...), a name that only a local network knows
// (localhost, *.localhost, *.local, *.internal, *.home.arpa, *.lan), or port 25. Cloudflare's own
// connect() refuses private addresses and its own ranges besides, also for a name that resolves to
// one, which this cannot see: it does not resolve names. ALLOW (a var: ranges separated by commas)
// lets ranges through all the same; it is for a test under `wrangler dev`, whose connect() reaches
// the machine's own 127.0.0.1, and stays empty on Cloudflare.
import {Policy, parseAddress} from '../policy.mjs';

const policies = new Map(); // by ALLOW
function policyOf(env) {
  const allow = String(env.ALLOW ?? '');
  if (!policies.has(allow)) policies.set(allow, new Policy({allow: allow.split(/[\s,]+/).filter(Boolean)}));
  return policies.get(allow);
}
const LOCAL_NAMES = /(^|\.)(localhost|local|internal|home\.arpa|lan)\.?$/i;

function sameText(a, b) {
  if (typeof a !== 'string' || a.length !== b.length) return false;
  let differ = 0;
  for (let i = 0; i < a.length; ++i) differ |= a.charCodeAt(i) ^ b.charCodeAt(i);
  return differ === 0;
}

// null when the request may become a relay session, else the Response that refuses it.
export function admit(request, env = {}) {
  if ((request.headers.get('Upgrade') ?? '').toLowerCase() !== 'websocket')
    return new Response('a Wisp relay: connect with a WebSocket\n', {status: 426, headers: {Upgrade: 'websocket'}});
  const url = new URL(request.url);
  const token = env.WISP_TOKEN || '';
  const given = url.searchParams.get('token');
  if (token && !sameText(given, token)) return new Response('wrong or missing token\n', {status: 401});
  const origin = request.headers.get('Origin');
  const origins = String(env.ALLOWED_ORIGINS ?? '').split(/[\s,]+/).filter(Boolean);
  if (origin ? !origins.includes('*') && !origins.includes(origin) : !token)
    return new Response(origin ? 'origin not allowed\n' : 'no Origin: a client that is no browser needs the token\n',
                        {status: 403});
  return null;
}

// Whether the relay may open a stream to host:port.
export function destinationAllowed(host, port, env = {}) {
  const policy = policyOf(env);
  if (!policy.port(port)) return false;
  const bare = host.startsWith('[') && host.endsWith(']') ? host.slice(1, -1) : host;
  if (parseAddress(bare)) return policy.address(bare);
  // Not an address in its usual form, nor a name: "2130706433", "0x7f.1" (what some resolvers
  // read as addresses).
  if (/^[0-9a-fx.]+$/i.test(bare) && /^[0-9]/.test(bare)) return false;
  return !LOCAL_NAMES.test(bare) && /^[a-z0-9.-]+$/i.test(bare) && !bare.startsWith('-');
}
