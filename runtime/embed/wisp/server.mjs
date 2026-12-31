#!/usr/bin/env node
// A Wisp relay with nothing but Node (refactor/40-wisp.md): the server side of the protocol
// (session.mjs) over a WebSocket server of its own (RFC 6455: Node has a WebSocket client, not a
// server), making the TCP and UDP connections its clients ask for, under a policy (policy.mjs):
// by default only public addresses, never loopback, private, link-local or the like, and not
// port 25. For tests, and for running a relay of one's own.
//
//   node runtime/embed/wisp/server.mjs [--host HOST] [--port PORT] [--path PATH] [--token TOKEN]
//       [--ticket-secret-file FILE] [--origin ORIGIN]... [--allow RANGE]... [--deny RANGE]...
//       [--allow-port25] [--ports LIST] [--map NAME=ADDRESS]... [--max-streams N]
//       [--max-session-bytes N] [--max-session-seconds N] [--quiet]
//
// Listens on 127.0.0.1:8090 by default, at the path "/" (any path below --path is taken, as Wisp
// lets a URL carry a prefix). With --token or --ticket-secret-file the client must give the token
// (ws://HOST:PORT/?token=TOKEN) or a ticket (?ticket=, ticket.mjs) minted with the secret in FILE
// for its address, as the Cloudflare relay takes them (refactor/40-wisp.md, section 7.2): a page's
// WebSocket cannot send a header of its own. With neither it lets everyone in, as a relay of one's
// own on 127.0.0.1 may. With --origin a browser's upgrade must come from one of those origins
// (https://example.com); a client that is no browser sends no Origin, and is let in (it could send
// any: only the credential authenticates). --ports 53,80,443 allows those ports alone (default: any
// but 25; the Cloudflare relay's default is policy.mjs RELAY_PORTS). --max-session-bytes and
// --max-session-seconds cap a session as the Cloudflare relay's vars do (default: none).
// --allow lets
// a range (10.0.0.0/8, 127.0.0.1) through the default policy, --deny refuses one; a name is
// resolved here (Node's resolver), and every address it has is judged, so that a name cannot
// lead where an address may not. --map NAME=ADDRESS answers NAME with ADDRESS first, as a hosts
// file does (a test's names). It prints "listening on ws://HOST:PORT/PATH" when it is ready.
//
// As a module: startServer(options) resolves with {url, port, close()}. Its option `redirect`
// ({"8.8.8.8:53": "127.0.0.1:5353"}) sends streams for one endpoint to another, before the policy
// judges them: a test's stand-in for a server it cannot reach (tests/wisp/fixture.mjs).
import {createServer} from 'node:http';
import {createHash, timingSafeEqual} from 'node:crypto';
import {lookup} from 'node:dns/promises';
import {connect as connectTcp, isIP} from 'node:net';
import {createSocket} from 'node:dgram';
import {fileURLToPath} from 'node:url';
import {readFileSync} from 'node:fs';
import {Policy, parsePorts} from './policy.mjs';
import {clientKey, ticketProblem} from './ticket.mjs';
import {REASON, TCP} from './protocol.mjs';
import {WispSession} from './session.mjs';

const GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
const MESSAGE_MAX = 1 << 20;   // the largest message taken from a client
const SEND_HIGH = 4 << 20;     // bytes waiting for the client: the connections stop reading
const CONNECT_TIMEOUT_MS = 10000;

// ---- RFC 6455, the server side ------------------------------------------------------------------

// One frame, unmasked (a server's frames are not masked).
function frame(opcode, payload) {
  const length = payload.length;
  const head = length < 126 ? 2 : length < 65536 ? 4 : 10;
  const bytes = Buffer.allocUnsafe(head + length);
  bytes[0] = 0x80 | opcode;
  if (length < 126) {
    bytes[1] = length;
  } else if (length < 65536) {
    bytes[1] = 126;
    bytes.writeUInt16BE(length, 2);
  } else {
    bytes[1] = 127;
    bytes.writeBigUInt64BE(BigInt(length), 2);
  }
  bytes.set(payload, head);
  return bytes;
}

// A WebSocket on `socket` after the handshake: onmessage(bytes) for each binary message; send,
// close. Text messages, unmasked frames and oversized messages end it, as the RFC says.
class ServerWebSocket {
  constructor(socket, head) {
    this.socket = socket;
    this.buffer = head.length ? Buffer.from(head) : Buffer.alloc(0);
    this.parts = [];
    this.partsSize = 0;
    this.opcode = 0;
    this.open = true;
    this.onmessage = () => {};
    this.onclose = () => {};
    this.ondrain = () => {};
    socket.setNoDelay(true);
    socket.on('data', chunk => this.#data(chunk));
    socket.on('drain', () => this.ondrain());
    socket.on('close', () => this.#gone());
    socket.on('error', () => this.#gone());
    if (this.buffer.length) queueMicrotask(() => this.#data(Buffer.alloc(0)));
  }

  get buffered() { return this.socket.writableLength; }

  send(bytes) {
    if (this.open) this.socket.write(frame(0x2, bytes));
  }

  close(code = 1000) {
    if (!this.open) return;
    const payload = Buffer.alloc(2);
    payload.writeUInt16BE(code);
    this.socket.write(frame(0x8, payload));
    this.socket.end();
    this.#gone();
  }

  #gone() {
    if (!this.open) return;
    this.open = false;
    this.socket.destroySoon?.();
    this.onclose();
  }

  #data(chunk) {
    this.buffer = this.buffer.length ? Buffer.concat([this.buffer, chunk]) : chunk;
    while (this.open && this.buffer.length >= 2) {
      const b0 = this.buffer[0], b1 = this.buffer[1];
      const fin = (b0 & 0x80) !== 0, opcode = b0 & 0x0f, masked = (b1 & 0x80) !== 0;
      let length = b1 & 0x7f, at = 2;
      if (b0 & 0x70) return this.close(1002); // no extension was agreed
      if (!masked) return this.close(1002);    // a client's frames are masked
      if (length === 126) {
        if (this.buffer.length < 4) return;
        length = this.buffer.readUInt16BE(2);
        at = 4;
      } else if (length === 127) {
        if (this.buffer.length < 10) return;
        const long = this.buffer.readBigUInt64BE(2);
        if (long > BigInt(MESSAGE_MAX)) return this.close(1009);
        length = Number(long);
        at = 10;
      }
      if (length > MESSAGE_MAX || this.partsSize + length > MESSAGE_MAX) return this.close(1009);
      if (this.buffer.length < at + 4 + length) return;
      const mask = this.buffer.subarray(at, at + 4);
      const payload = Buffer.from(this.buffer.subarray(at + 4, at + 4 + length));
      for (let i = 0; i < payload.length; ++i) payload[i] ^= mask[i & 3];
      this.buffer = this.buffer.subarray(at + 4 + length);
      if (opcode >= 0x8) { // control frames: not fragmented, at most 125 bytes
        if (!fin || length > 125) return this.close(1002);
        if (opcode === 0x8) return this.close(1000);
        if (opcode === 0x9) this.socket.write(frame(0xa, payload));
        continue;
      }
      if (opcode !== 0) {
        if (this.parts.length) return this.close(1002);
        this.opcode = opcode;
      } else if (!this.parts.length) {
        return this.close(1002);
      }
      this.parts.push(payload);
      this.partsSize += length;
      if (!fin) continue;
      const message = this.parts.length === 1 ? this.parts[0] : Buffer.concat(this.parts);
      this.parts = [];
      this.partsSize = 0;
      if (this.opcode !== 0x2) return this.close(1003); // Wisp's messages are binary
      this.onmessage(new Uint8Array(message.buffer, message.byteOffset, message.length));
    }
  }
}

// ---- Connections --------------------------------------------------------------------------------

function refused(message, reason) {
  return Object.assign(new Error(message), {reason});
}

// The addresses `host` may be connected at: itself when it is an address, else what --map or the
// resolver gives, each judged by the policy.
async function addresses(host, options) {
  const bare = host.startsWith('[') && host.endsWith(']') ? host.slice(1, -1) : host;
  let found;
  if (isIP(bare)) found = [bare];
  else if (options.map.has(bare.toLowerCase())) found = [options.map.get(bare.toLowerCase())];
  else {
    try {
      found = (await lookup(bare, {all: true, verbatim: true})).map(entry => entry.address);
    } catch {
      throw refused(`${bare} does not resolve`, REASON.UNREACHABLE);
    }
  }
  const allowed = found.filter(address => options.policy.address(address));
  if (!allowed.length) throw refused(`${bare} (${found.join(', ')}) is not allowed`, REASON.BLOCKED);
  return allowed;
}

function tcpConnection(socket) {
  return {
    write: bytes => new Promise((resolve, reject) => {
      if (socket.destroyed) return reject(new Error('closed'));
      if (socket.write(bytes)) resolve();
      else socket.once('drain', resolve);
    }),
    end: () => socket.end(),
    abort: () => socket.resetAndDestroy?.() ?? socket.destroy(),
    pause: () => socket.pause(),
    resume: () => socket.resume(),
    start({data, end, error}) {
      socket.on('data', chunk => data(new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.length)));
      socket.on('end', end);
      socket.on('error', error);
      socket.on('close', hadError => { if (!hadError) end(); });
      socket.resume();
    },
  };
}

function connectOne(address, port) {
  return new Promise((resolve, reject) => {
    const socket = connectTcp({host: address, port});
    socket.pause();
    const timer = setTimeout(() => {
      socket.destroy();
      reject(refused(`${address}:${port}: no answer`, REASON.TIMEOUT));
    }, CONNECT_TIMEOUT_MS);
    socket.once('connect', () => {
      clearTimeout(timer);
      socket.removeAllListeners('error');
      socket.setNoDelay(true);
      resolve(socket);
    });
    socket.once('error', error => {
      clearTimeout(timer);
      const reason = error.code === 'ECONNREFUSED' ? REASON.REFUSED
                   : error.code === 'ETIMEDOUT' ? REASON.TIMEOUT : REASON.UNREACHABLE;
      reject(refused(`${address}:${port}: ${error.code ?? error.message}`, reason));
    });
  });
}

async function connect(type, host, port, options) {
  const instead = options.redirect.get(`${host}:${port}`);
  if (instead) {
    const at = instead.lastIndexOf(':');
    [host, port] = [instead.slice(0, at), Number(instead.slice(at + 1))];
  }
  if (!options.policy.port(port)) throw refused(`port ${port} is not allowed`, REASON.BLOCKED);
  const allowed = await addresses(host, options);
  if (type === TCP) {
    let last;
    for (const address of allowed) {
      try {
        return tcpConnection(await connectOne(address, port));
      } catch (error) {
        last = error;
      }
    }
    throw last;
  }
  // UDP: a socket connected to the first address; each DATA packet is a datagram.
  const address = allowed[0];
  const socket = createSocket(isIP(address) === 6 ? 'udp6' : 'udp4');
  await new Promise((resolve, reject) => {
    socket.once('error', error => reject(refused(error.message, REASON.UNREACHABLE)));
    socket.connect(port, address, resolve);
  });
  socket.removeAllListeners('error');
  return {
    write: bytes => new Promise(resolve => socket.send(bytes, () => resolve())),
    end: () => socket.close(),
    abort: () => socket.close(),
    start({data, error}) {
      socket.on('message', message => data(new Uint8Array(message.buffer, message.byteOffset, message.length)));
      socket.on('error', error);
    },
  };
}

// ---- The server ---------------------------------------------------------------------------------

function tokenMatches(given, token) {
  const a = Buffer.from(given ?? ''), b = Buffer.from(token);
  return a.length === b.length && timingSafeEqual(a, b);
}

export function startServer({host = '127.0.0.1', port = 8090, path = '/', token = null, ticketSecret = null, origins = [],
                             allow = [], deny = [], allowPort25 = false, ports = null, map = {}, redirect = {},
                             maxStreams = Infinity, maxSessionBytes = Infinity, maxSessionSeconds = Infinity,
                             log = () => {}} = {}) {
  const options = {
    policy: new Policy({allow, deny, denyPorts: allowPort25 ? [] : [25], ports}),
    map: new Map(Object.entries(map).map(([name, address]) => [name.toLowerCase(), address])),
    redirect: new Map(Object.entries(redirect)),
  };
  const prefix = path.endsWith('/') ? path : `${path}/`;
  const server = createServer((request, response) => {
    response.writeHead(426, {'Content-Type': 'text/plain', Upgrade: 'websocket'});
    response.end('a Wisp relay: connect with a WebSocket\n');
  });
  // Closed from here once it is said: nobody reads this socket, so that nobody would see the other end go.
  const refuse = (socket, status, text) => {
    socket.end(`HTTP/1.1 ${status} ${text}\r\nConnection: close\r\nContent-Length: 0\r\n\r\n`);
    socket.destroySoon();
  };
  // Why the upgrade's credential does not admit it, or '' (the token, else a ticket, else none needed).
  const credentialProblem = async (url, address) => {
    if (!token && !ticketSecret) return '';
    if (url.searchParams.has('token')) return token && tokenMatches(url.searchParams.get('token'), token) ? '' : 'wrong token';
    if (ticketSecret && url.searchParams.has('ticket'))
      return ticketProblem(ticketSecret, url.searchParams.get('ticket'), clientKey(address?.replace(/^::ffff:/, '')));
    return 'a ticket or a token is needed';
  };
  const upgraded = new Set(); // sockets that the HTTP server no longer closes
  server.on('upgrade', async (request, socket, head) => {
    upgraded.add(socket);
    socket.on('close', () => upgraded.delete(socket));
    socket.on('error', () => {}); // a reset is the end of this socket and not of the relay
    const url = new URL(request.url, 'http://relay');
    const key = request.headers['sec-websocket-key'];
    if (request.method !== 'GET' || !/websocket/i.test(request.headers.upgrade ?? '') || !key ||
        request.headers['sec-websocket-version'] !== '13')
      return refuse(socket, 400, 'Bad Request');
    if (!url.pathname.startsWith(prefix) && url.pathname !== prefix.slice(0, -1)) return refuse(socket, 404, 'Not Found');
    const origin = request.headers.origin;
    if (origin && origins.length && !origins.includes(origin)) return refuse(socket, 403, 'Forbidden');
    const problem = await credentialProblem(url, socket.remoteAddress).catch(error => error.message);
    if (problem) {
      log(`${socket.remoteAddress}: refused: ${problem}`);
      return refuse(socket, 401, 'Unauthorized');
    }
    const accept = createHash('sha1').update(key + GUID).digest('base64');
    socket.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n' +
                 `Sec-WebSocket-Accept: ${accept}\r\n\r\n`);
    const ws = new ServerWebSocket(socket, head);
    const peer = `${socket.remoteAddress}:${socket.remotePort}`;
    const session = new WispSession({
      send: bytes => {
        ws.send(bytes);
        if (ws.buffered > SEND_HIGH && !session.paused) session.pause();
      },
      close: code => ws.close(code),
      connect: (type, name, destinationPort) => connect(type, name, destinationPort, options),
      maxStreams,
      maxBytes: maxSessionBytes,
      maxMs: maxSessionSeconds * 1000,
      log: text => log(`${peer}: ${text}`),
    });
    ws.onmessage = bytes => session.message(bytes);
    ws.onclose = () => session.closed();
    ws.ondrain = () => { if (session.paused) session.resume(); };
    session.start();
  });
  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(port, host, () => {
      const bound = server.address().port;
      const shown = host.includes(':') ? `[${host}]` : host;
      resolve({
        port: bound,
        url: `ws://${shown}:${bound}${prefix}`,
        close: () => new Promise(done => {
          server.closeAllConnections?.();
          for (const socket of upgraded) socket.destroy();
          server.close(() => done());
        }),
      });
    });
  });
}

// ---- The command --------------------------------------------------------------------------------

const usage = 'usage: node server.mjs [--host HOST] [--port PORT] [--path PATH] [--token TOKEN] [--ticket-secret-file FILE] ' +
  '[--origin ORIGIN]... [--allow RANGE]... [--deny RANGE]... [--allow-port25] [--ports LIST] [--map NAME=ADDRESS]... ' +
  '[--max-streams N] [--max-session-bytes N] [--max-session-seconds N] [--quiet]';

if (process.argv[1] && fileURLToPath(import.meta.url) === process.argv[1]) {
  const options = {allow: [], deny: [], origins: [], map: {}, log: text => process.stderr.write(`wisp: ${text}\n`)};
  const args = process.argv.slice(2);
  const fail = text => {
    process.stderr.write(`${text}\n${usage}\n`);
    process.exit(2);
  };
  while (args.length) {
    const option = args.shift();
    if (option === '--allow-port25') { options.allowPort25 = true; continue; }
    if (option === '--quiet') { options.log = () => {}; continue; }
    const value = args.shift();
    if (value === undefined) fail(`${option} needs a value`);
    switch (option) {
    case '--host': options.host = value; break;
    case '--port': options.port = Number(value); break;
    case '--path': options.path = value; break;
    case '--token': options.token = value; break;
    case '--origin': options.origins.push(value); break;
    case '--allow': options.allow.push(value); break;
    case '--deny': options.deny.push(value); break;
    case '--max-streams': options.maxStreams = Number(value); break;
    case '--max-session-bytes': options.maxSessionBytes = Number(value); break;
    case '--max-session-seconds': options.maxSessionSeconds = Number(value); break;
    case '--ticket-secret-file': options.ticketSecret = readFileSync(value, 'utf8').trim(); break;
    case '--ports':
      try {
        options.ports = parsePorts(value, null);
      } catch (error) {
        fail(`--ports ${value}: ${error.message}`);
      }
      break;
    case '--map': {
      const [name, address] = value.split('=');
      if (!name || !isIP(address ?? '')) fail(`--map ${value}: NAME=ADDRESS`);
      options.map[name] = address;
      break;
    }
    default: fail(`unknown option ${option}`);
    }
  }
  try {
    const {url} = await startServer(options);
    process.stdout.write(`listening on ${url}\n`);
  } catch (error) {
    process.stderr.write(`wisp: ${error.message}\n`);
    process.exit(1);
  }
}
