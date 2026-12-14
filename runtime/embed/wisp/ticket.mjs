// Admission tickets of a Wisp relay (refactor/40-wisp.md, section 7.2): the page's site mints one
// for the address that asked (runtime/embed/web/cloudflare/site.mjs, GET /ticket), the page's
// Wisp client presents it in the WebSocket's URL (?ticket=, client.mjs), and the relay checks it
// (cloudflare/admit.mjs, server.mjs). Both ends hold the same secret (WISP_TICKET_SECRET, a
// secret binding of both Workers), and nothing else is shared: no store, no call between them.
//
//   ticket = EXPIRY "." base64url(HMAC-SHA256(secret, "vmia-wisp-ticket/1 " EXPIRY " " CLIENT))
//
// EXPIRY is in seconds since the epoch; CLIENT is clientKey() of the address the site saw, which
// must be the key of the address the relay sees. Pure: WebCrypto only, as Node 22 and Workers have it.

import {parseAddress} from './policy.mjs';

export const TICKET_TTL_SECONDS = 120;
export const SECRET_MIN_BYTES = 32;
const LABEL = 'vmia-wisp-ticket/1';

// The key that stands for a client's address in tickets and rate limits: an IPv4 address itself,
// an IPv6 address its /64 (one subscriber's network: its addresses change within it, and one
// machine has as many of them as it likes). "unknown" for what is no address.
export function clientKey(address) {
  const bytes = parseAddress(String(address ?? '').trim());
  if (!bytes) return 'unknown';
  if (bytes.subarray(0, 12).every((b, i) => b === (i >= 10 ? 0xff : 0))) return Array.from(bytes.subarray(12)).join('.');
  const groups = [];
  for (let i = 0; i < 8; i += 2) groups.push(((bytes[i] << 8) | bytes[i + 1]).toString(16));
  return `${groups.join(':')}::/64`;
}

const base64url = bytes => btoa(String.fromCharCode(...bytes)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
function unbase64url(text) {
  if (!/^[A-Za-z0-9_-]+$/.test(text)) return null;
  const plain = atob(text.replace(/-/g, '+').replace(/_/g, '/') + '='.repeat((4 - (text.length % 4)) % 4));
  return Uint8Array.from(plain, c => c.charCodeAt(0));
}

const keys = new Map(); // secret -> CryptoKey promise
function keyOf(secret) {
  if (typeof secret !== 'string' || new TextEncoder().encode(secret).length < SECRET_MIN_BYTES)
    throw new Error(`the ticket secret must be at least ${SECRET_MIN_BYTES} bytes`);
  if (!keys.has(secret)) {
    if (keys.size > 4) keys.clear();
    keys.set(secret, crypto.subtle.importKey('raw', new TextEncoder().encode(secret), {name: 'HMAC', hash: 'SHA-256'},
                                             false, ['sign', 'verify']));
  }
  return keys.get(secret);
}

const message = (expiry, client) => new TextEncoder().encode(`${LABEL} ${expiry} ${client}`);

// A ticket for `client` (clientKey()), good until `now` (ms) plus `ttl` seconds: {ticket, expires}.
export async function mintTicket(secret, client, {now = Date.now(), ttl = TICKET_TTL_SECONDS} = {}) {
  const expiry = Math.floor(now / 1000) + ttl;
  const mac = new Uint8Array(await crypto.subtle.sign('HMAC', await keyOf(secret), message(expiry, client)));
  return {ticket: `${expiry}.${base64url(mac)}`, expires: new Date(expiry * 1000).toISOString()};
}

// '' when `ticket` admits `client` at `now`, else why not. A ticket that claims to last longer than
// a minted one can is refused too: it was not minted here (or the clocks are far apart).
export async function ticketProblem(secret, ticket, client, {now = Date.now(), ttl = TICKET_TTL_SECONDS} = {}) {
  const match = /^(\d{1,12})\.([A-Za-z0-9_-]{43})$/.exec(String(ticket ?? ''));
  if (!match) return 'no ticket, or not one';
  const expiry = Number(match[1]), seconds = now / 1000;
  if (expiry <= seconds) return 'the ticket expired';
  if (expiry > seconds + ttl + 30) return 'the ticket is not one of ours';
  const mac = unbase64url(match[2]);
  const good = mac && await crypto.subtle.verify('HMAC', await keyOf(secret), mac, message(expiry, client));
  return good ? '' : 'the ticket is not for this address, or not one of ours';
}
