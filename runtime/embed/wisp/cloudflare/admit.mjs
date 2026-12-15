// Who the Cloudflare Worker's relay lets in, and where it lets their streams go (worker.mjs;
// refactor/40-wisp.md, sections 7.2 and 7.3). Pure but for the rate limiting binding it is given,
// so that Node tests it (tests/wisp/unit.mjs).
//
// A WebSocket upgrade is accepted when, in this order:
//   - its client (cf-connecting-ip: an IPv4 address, or an IPv6 address's /64, ../ticket.mjs
//     clientKey) has not opened more than the CONNECTS rate limiting binding allows (a Workers
//     binding of wrangler.jsonc; none under a test): else 429;
//   - it carries a credential: ?ticket= a ticket the page's site minted for the same client with
//     the secret both Workers hold (WISP_TICKET_SECRET, ../ticket.mjs), or ?token=WISP_TOKEN (a
//     secret of this Worker, for other operators' clients that are no browser): a page's WebSocket
//     cannot send a header of its own. A wrong or expired one is 401, none at all 401; a relay with
//     neither secret set admits nobody (503) rather than everybody;
//   - an Origin, when it has one (a browser's page), is among ALLOWED_ORIGINS (a var: origins
//     separated by commas or spaces; "*" for any): else 403. An Origin is only what a browser says
//     of the page, and anything else can send any; it keeps other sites' pages from using the relay
//     through their visitors' browsers. The single-file HTML (Origin "null") is not among them.
//
// What a ticket is worth: anyone may fetch one from the site for their own address, a script as
// well as the page. It makes every session one the site counted (its own rate limit on minting),
// tied to an address the relay counts again; it does not tell a person from a program. The caps of
// a session and the ports (section 7.3) are what bound what one admitted client can do.
//
// A destination is refused (Wisp CLOSE 0x48, the guest's EACCES) when its port is not in PORTS (a
// var, default ../policy.mjs RELAY_PORTS: 53, 80, 443, 9418; "*" for any but 25), when it is an
// address that is not public (policy.mjs: loopback, private, link-local, ...), or a name that only
// a local network knows (localhost, *.localhost, *.local, *.internal, *.home.arpa, *.lan).
// Cloudflare's own connect() refuses private addresses and its own ranges besides, also for a name
// that resolves to one, which this cannot see: it does not resolve names. ALLOW (a var: ranges
// separated by commas) lets ranges through all the same; it is for a test under `wrangler dev`,
// whose connect() reaches the machine's own 127.0.0.1, and stays empty on Cloudflare.
import {Policy, parseAddress, parsePorts} from '../policy.mjs';
import {clientKey, ticketProblem} from '../ticket.mjs';

const policies = new Map(); // by ALLOW and PORTS
function policyOf(env) {
  const allow = String(env.ALLOW ?? ''), ports = String(env.PORTS ?? '');
  const key = `${allow}|${ports}`;
  if (!policies.has(key)) {
    let policy;
    try {
      policy = new Policy({allow: allow.split(/[\s,]+/).filter(Boolean), ports: parsePorts(ports)});
    } catch {
      policy = null; // a configuration that does not parse lets nothing through
    }
    policies.set(key, policy);
  }
  return policies.get(key);
}
const LOCAL_NAMES = /(^|\.)(localhost|local|internal|home\.arpa|lan)\.?$/i;

function sameText(a, b) {
  if (typeof a !== 'string' || a.length !== b.length) return false;
  let differ = 0;
  for (let i = 0; i < a.length; ++i) differ |= a.charCodeAt(i) ^ b.charCodeAt(i);
  return differ === 0;
}

const refuse = (status, text, headers = {}) => new Response(`${text}\n`, {status, headers});

// null when the request may become a relay session, else the Response that refuses it. `now` (ms)
// is for tests.
export async function admit(request, env = {}, {now = Date.now()} = {}) {
  if ((request.headers.get('Upgrade') ?? '').toLowerCase() !== 'websocket')
    return refuse(426, 'a Wisp relay: connect with a WebSocket', {Upgrade: 'websocket'});
  const client = clientKey(request.headers.get('cf-connecting-ip'));
  if (env.CONNECTS) {
    const {success} = await env.CONNECTS.limit({key: client});
    if (!success) return refuse(429, 'too many connections from this address: wait a minute', {'retry-after': '60'});
  }
  const url = new URL(request.url);
  const token = env.WISP_TOKEN || '', secret = env.WISP_TICKET_SECRET || '';
  if (!token && !secret) return refuse(503, 'this relay admits nobody yet: it has neither WISP_TICKET_SECRET nor WISP_TOKEN');
  if (url.searchParams.has('token')) {
    if (!token || !sameText(url.searchParams.get('token'), token)) return refuse(401, 'wrong token');
  } else if (url.searchParams.has('ticket') && secret) {
    let problem;
    try {
      problem = await ticketProblem(secret, url.searchParams.get('ticket'), client, {now});
    } catch (error) {
      return refuse(503, `the relay's tickets are not set up: ${error.message}`);
    }
    if (problem) return refuse(401, problem);
  } else {
    return refuse(401, 'a ticket (from the page\'s site) or a token is needed');
  }
  const origin = request.headers.get('Origin');
  const origins = String(env.ALLOWED_ORIGINS ?? '').split(/[\s,]+/).filter(Boolean);
  if (origin && !origins.includes('*') && !origins.includes(origin)) return refuse(403, 'origin not allowed');
  return null;
}

// Whether the relay may open a stream to host:port.
export function destinationAllowed(host, port, env = {}) {
  const policy = policyOf(env);
  if (!policy || !policy.port(port)) return false;
  const bare = host.startsWith('[') && host.endsWith(']') ? host.slice(1, -1) : host;
  if (parseAddress(bare)) return policy.address(bare);
  // Not an address in its usual form, nor a name: "2130706433", "0x7f.1" (what some resolvers
  // read as addresses).
  if (/^[0-9a-fx.]+$/i.test(bare) && /^[0-9]/.test(bare)) return false;
  return !LOCAL_NAMES.test(bare) && /^[a-z0-9.-]+$/i.test(bare) && !bare.startsWith('-');
}

// A session's caps (section 7.3) from the vars MAX_SESSION_BYTES and MAX_SESSION_SECONDS.
export const SESSION_BYTES = 256 * 1024 * 1024;
export const SESSION_SECONDS = 30 * 60;
export function sessionCaps(env = {}) {
  const number = (text, fallback) => (Number(text) > 0 ? Number(text) : fallback);
  return {maxBytes: number(env.MAX_SESSION_BYTES, SESSION_BYTES), maxMs: 1000 * number(env.MAX_SESSION_SECONDS, SESSION_SECONDS)};
}
