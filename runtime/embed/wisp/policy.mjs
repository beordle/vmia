// Where a Wisp relay lets its streams go (refactor/40-wisp.md): a policy over the destination's
// address and port, shared by the Node server (server.mjs, which checks every address a name
// resolves to before it connects) and the Cloudflare Worker (which can check only an address the
// client gave, Cloudflare refusing private ones itself). Pure: nothing but what every JavaScript
// host has.
//
// By default every public address is allowed and nothing else: not loopback, the private and
// shared ranges, link-local, multicast, the reserved and documentation ranges, nor their IPv6
// counterparts (an IPv4-mapped or NAT64 address is judged by its IPv4 address); and not port 25.
// `allow` ranges are let through even so (a test's own 127.0.0.1); `deny` ranges are refused
// even if public. The order: deny, then allow, then the defaults. `ports`, when given, is the only
// ports allowed (the Cloudflare relay's RELAY_PORTS by default; the Node relay's --ports).

// An address as 16 bytes (IPv4 as ::ffff:a.b.c.d), or null.
export function parseAddress(text) {
  const v4 = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(text);
  if (v4) {
    const parts = v4.slice(1).map(Number);
    if (parts.some(part => part > 255)) return null;
    return Uint8Array.from([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, ...parts]);
  }
  let rest = text.startsWith('[') && text.endsWith(']') ? text.slice(1, -1) : text;
  rest = rest.replace(/%.*$/, ''); // a zone
  if (!/^[0-9a-fA-F:.]+$/.test(rest) || !rest.includes(':')) return null;
  // An IPv4 address at the end ("::ffff:1.2.3.4") is its two groups.
  const dotted = /:(\d+\.\d+\.\d+\.\d+)$/.exec(rest);
  if (dotted) {
    const embedded = parseAddress(dotted[1]);
    if (!embedded) return null;
    const hex = (high, low) => (high << 8 | low).toString(16);
    rest = rest.slice(0, -dotted[1].length) + hex(embedded[12], embedded[13]) + ':' + hex(embedded[14], embedded[15]);
  }
  const halves = rest.split('::');
  if (halves.length > 2) return null;
  const groups = half => (half ? half.split(':') : []).map(group => (/^[0-9a-fA-F]{1,4}$/.test(group) ? parseInt(group, 16) : NaN));
  const head = groups(halves[0]), back = halves.length === 2 ? groups(halves[1]) : [];
  if (halves.length === 2 && head.length + back.length > 7) return null;
  const all = halves.length === 2 ? [...head, ...Array(8 - head.length - back.length).fill(0), ...back] : head;
  if (all.length !== 8 || all.some(Number.isNaN)) return null;
  const bytes = new Uint8Array(16);
  all.forEach((group, i) => { bytes[2 * i] = group >> 8; bytes[2 * i + 1] = group & 0xff; });
  return bytes;
}

// "10.0.0.0/8", "fc00::/7", or one address: {bytes, bits}, the IPv4 ones in their mapped form.
export function parseRange(text) {
  const [address, length] = text.split('/');
  const bytes = parseAddress(address);
  if (!bytes) return null;
  const ipv4 = !address.includes(':');
  const most = ipv4 ? 32 : 128;
  const bits = length === undefined ? most : Number(length);
  if (!Number.isInteger(bits) || bits < 0 || bits > most) return null;
  return {bytes, bits: ipv4 ? bits + 96 : bits};
}

function inRange(bytes, range) {
  for (let bit = 0; bit < range.bits; bit += 8) {
    const left = Math.min(8, range.bits - bit), mask = (0xff << (8 - left)) & 0xff;
    if ((bytes[bit / 8] & mask) !== (range.bytes[bit / 8] & mask)) return false;
  }
  return true;
}

// Not on the public internet (RFC 6890 and its successors), as a relay must not let a stranger
// reach the networks behind it.
export const NOT_PUBLIC = [
  '0.0.0.0/8', '10.0.0.0/8', '100.64.0.0/10', '127.0.0.0/8', '169.254.0.0/16', '172.16.0.0/12',
  '192.0.0.0/24', '192.0.2.0/24', '192.88.99.0/24', '192.168.0.0/16', '198.18.0.0/15', '198.51.100.0/24',
  '203.0.113.0/24', '224.0.0.0/4', '240.0.0.0/4',
  // IPv4-compatible (::a.b.c.d, deprecated) with :: and ::1; the discard prefix; IETF protocol
  // assignments (Teredo among them); documentation (two); 6to4, which embeds any IPv4 address;
  // SRv6 segment identifiers; unique local; site-local (deprecated); link-local; multicast; the
  // local-use NAT64 prefix (64:ff9b:1::/48: its IPv4 part is any network's).
  '::/96', '100::/64', '2001::/23', '2001:db8::/32', '3fff::/20', '2002::/16', '5f00::/16', 'fc00::/7',
  'fec0::/10', 'fe80::/10', 'ff00::/8', '64:ff9b:1::/48',
].map(parseRange);

const NAT64 = parseRange('64:ff9b::/96');

// The ports a public relay lets streams go to unless told otherwise (refactor/40-wisp.md, section
// 7.3): DNS over TCP, HTTP, HTTPS, git.
export const RELAY_PORTS = Object.freeze([53, 80, 443, 9418]);

// "53, 80,443" -> [53, 80, 443]; "*" -> null (any port); '' or undefined -> `fallback`. Throws on
// what is not a port.
export function parsePorts(text, fallback = RELAY_PORTS) {
  const words = String(text ?? '').split(/[\s,]+/).filter(Boolean);
  if (!words.length) return fallback;
  if (words.length === 1 && words[0] === '*') return null;
  return words.map(word => {
    const port = /^\d{1,5}$/.test(word) ? Number(word) : 0;
    if (port < 1 || port > 65535) throw new Error(`not a port: ${word}`);
    return port;
  });
}

export class Policy {
  // `allow`, `deny`: ranges as text; `denyPorts`: ports refused (default 25); `ports`: the only
  // ports allowed, or null for any.
  constructor({allow = [], deny = [], denyPorts = [25], ports = null} = {}) {
    const ranges = list => list.map(text => {
      const range = parseRange(text);
      if (!range) throw new Error(`not an address or a range: ${text}`);
      return range;
    });
    this.allow = ranges(allow);
    this.deny = ranges(deny);
    this.denyPorts = new Set(denyPorts);
    this.ports = ports ? new Set(ports) : null;
  }

  port(port) {
    return port > 0 && port < 65536 && !this.denyPorts.has(port) && (!this.ports || this.ports.has(port));
  }

  // Whether the address (text, or 16 bytes) may be connected to.
  address(address) {
    let bytes = typeof address === 'string' ? parseAddress(address) : address;
    if (!bytes) return false;
    if (inRange(bytes, NAT64)) bytes = Uint8Array.from([0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, ...bytes.subarray(12)]);
    if (this.deny.some(range => inRange(bytes, range))) return false;
    if (this.allow.some(range => inRange(bytes, range))) return true;
    const mapped = bytes.subarray(0, 12).every((b, i) => b === (i >= 10 ? 0xff : 0));
    const ipv4Ranges = NOT_PUBLIC.filter(range => range.bits >= 96 && range.bytes[10] === 0xff);
    if (mapped) return !ipv4Ranges.some(range => inRange(bytes, range));
    return !NOT_PUBLIC.some(range => !ipv4Ranges.includes(range) && inRange(bytes, range));
  }
}
