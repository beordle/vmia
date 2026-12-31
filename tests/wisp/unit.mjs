// The Wisp pieces in Node, without vmia.wasm (refactor/40-wisp.md, section 9): the packets
// (protocol.mjs), the policy (policy.mjs), the Cloudflare Worker's admission and destinations
// (cloudflare/admit.mjs: tickets, the token, origins, the rate limit, ports) and what it answers of
// DNS itself (cloudflare/dns.mjs), the tickets (ticket.mjs), a session's caps (session.mjs), and the
// Node relay (server.mjs) with the client (client.mjs) over Node's WebSocket: bytes both ways, the
// token, a ticket fetched by the client, the origins, the policy, the ports, the stream limit, UDP.
// Prints one line a check; exits 1 when one fails.
//
//   node tests/wisp/unit.mjs
import {connect, createServer} from 'node:net';
import {createSocket} from 'node:dgram';
import {CLOSE, CONTINUE, DATA, REASON, TCP, UDP, decode, encodeClose, encodeConnect, encodeContinue, encodeData}
  from '../../runtime/embed/wisp/protocol.mjs';
import {createServer as createHttpServer} from 'node:http';
import {Policy, RELAY_PORTS, parsePorts} from '../../runtime/embed/wisp/policy.mjs';
import {admit, destinationAllowed, sessionCaps} from '../../runtime/embed/wisp/cloudflare/admit.mjs';
import {clientKey, mintTicket, ticketProblem} from '../../runtime/embed/wisp/ticket.mjs';
import {WispSession} from '../../runtime/embed/wisp/session.mjs';
import {nameServerConnection, noAaaaReply} from '../../runtime/embed/wisp/cloudflare/dns.mjs';
import {startServer} from '../../runtime/embed/wisp/server.mjs';
import {ERRNO, STATE, WispNetwork} from '../../runtime/embed/wisp/client.mjs';

let failures = 0;
function check(name, ok, detail = '') {
  console.log(`wisp: ${name} ${ok ? 'ok' : `FAILED ${detail}`}`);
  if (!ok) ++failures;
}
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
async function until(condition, ms = 5000) {
  for (const start = Date.now(); Date.now() - start < ms; await sleep(5)) if (condition()) return true;
  return condition();
}

// ---- Packets ------------------------------------------------------------------------------------
{
  const connect = decode(encodeConnect(7, TCP, 443, 'example.com'));
  const data = decode(encodeData(7, new Uint8Array([1, 2, 3])));
  check('packets', connect.type === 1 && connect.stream === 7 && connect.streamType === TCP && connect.port === 443 &&
        connect.host === 'example.com' && data.type === DATA && data.data.join() === '1,2,3' &&
        decode(encodeContinue(0, 128)).remaining === 128 && decode(encodeClose(9, REASON.BLOCKED)).reason === 0x48 &&
        decode(new Uint8Array([2, 0, 0])) === null);
}

// ---- Policy -------------------------------------------------------------------------------------
{
  const policy = new Policy();
  const refused = ['127.0.0.1', '10.1.2.3', '172.16.0.1', '192.168.1.1', '169.254.169.254', '100.64.0.1', '0.0.0.0',
                   '::1', 'fe80::1', 'fd00::1', '::ffff:10.0.0.1', '64:ff9b::a00:1', '224.0.0.1', '255.255.255.255',
                   '198.18.0.1', '192.0.0.8', '::', '::7f00:1', '::ffff:127.0.0.1', '2002:a00:1::1', '64:ff9b:1::a00:1',
                   'fec0::1', '2001:db8::1', '3fff::1', '5f00::1', '2001::1', 'ff02::1', '[::1]', 'fe80::1%eth0'];
  const allowed = ['8.8.8.8', '93.184.215.14', '2001:4860:4860::8888', '64:ff9b::808:808'];
  check('policy refuses what is not public', refused.every(a => !policy.address(a)), refused.filter(a => policy.address(a)).join());
  check('policy allows public addresses', allowed.every(a => policy.address(a)), allowed.filter(a => !policy.address(a)).join());
  check('policy ports', !policy.port(25) && policy.port(587) && !policy.port(0) && !policy.port(65536));
  const relayPorts = new Policy({ports: parsePorts('')});
  check('policy: a port allowlist', RELAY_PORTS.every(port => relayPorts.port(port)) && !relayPorts.port(22) &&
        !relayPorts.port(25) && !relayPorts.port(8080) && parsePorts('*') === null && parsePorts('22, 443').join() === '22,443' &&
        (() => { try { parsePorts('80,http'); return false; } catch { return true; } })());
  const opened = new Policy({allow: ['127.0.0.1', '10.0.0.0/8'], deny: ['8.8.8.0/24'], denyPorts: []});
  check('policy allow and deny', opened.address('127.0.0.1') && !opened.address('127.0.0.2') && opened.address('10.9.9.9') &&
        !opened.address('8.8.8.8') && opened.port(25));
}

// ---- Tickets -------------------------------------------------------------------------------------
const SECRET = 'a test secret of thirty-two bytes or more, as the Workers have';
{
  check('client keys', clientKey('203.0.113.7') === '203.0.113.7' && clientKey('::ffff:203.0.113.7') === '203.0.113.7' &&
        clientKey('2001:db8:1:2:aaaa::1') === '2001:db8:1:2::/64' && clientKey('2001:db8:1:2:bbbb:cccc::9') === '2001:db8:1:2::/64' &&
        clientKey('2001:db8:1:3::1') !== clientKey('2001:db8:1:2::1') && clientKey('') === 'unknown' && clientKey(null) === 'unknown');
  const now = Date.UTC(2026, 11, 14);
  const {ticket, expires} = await mintTicket(SECRET, '203.0.113.7', {now});
  const [expiry, mac] = ticket.split('.');
  const tampered = `${expiry}.${mac[0] === 'A' ? 'B' : 'A'}${mac.slice(1)}`;
  const forged = `${Number(expiry) + 600}.${mac}`;
  const problems = [
    await ticketProblem(SECRET, ticket, '203.0.113.7', {now}),
    await ticketProblem(SECRET, ticket, '203.0.113.7', {now: now + 119000}),
    await ticketProblem(SECRET, ticket, '203.0.113.7', {now: now + 120000}),  // expired
    await ticketProblem(SECRET, ticket, '203.0.113.8', {now}),                 // another address
    await ticketProblem(`${SECRET}!`, ticket, '203.0.113.7', {now}),           // another secret
    await ticketProblem(SECRET, tampered, '203.0.113.7', {now}),
    await ticketProblem(SECRET, forged, '203.0.113.7', {now}),                 // past the longest life
    await ticketProblem(SECRET, '', '203.0.113.7', {now}),
    await ticketProblem(SECRET, 'x.y', '203.0.113.7', {now}),
  ];
  check('tickets', expires === new Date(now + 120000).toISOString() && problems[0] === '' && problems[1] === '' &&
        problems.slice(2).every(Boolean), JSON.stringify(problems));
  let short = '';
  try {
    await mintTicket('short', 'x');
  } catch (error) {
    short = error.message;
  }
  check('tickets: a short secret is refused', /at least 32 bytes/.test(short));
}

// ---- The Cloudflare Worker's admission ----------------------------------------------------------
{
  const now = Date.now();
  const request = (url, headers = {}) =>
    new Request(url, {headers: {Upgrade: 'websocket', 'cf-connecting-ip': '2001:db8:5:6::10', ...headers}});
  const env = {ALLOWED_ORIGINS: 'https://example.com', WISP_TICKET_SECRET: SECRET};
  const status = async (r, e) => (await admit(r, e, {now}))?.status ?? 101;
  const {ticket} = await mintTicket(SECRET, clientKey('2001:db8:5:6::99'), {now}); // the same /64
  const {ticket: elsewhere} = await mintTicket(SECRET, clientKey('2001:db8:5:7::10'), {now});
  const withTicket = t => `https://relay/?ticket=${encodeURIComponent(t)}`;
  const results = {
    upgrade: await status(new Request('https://relay/'), env) === 426,
    ticket: await status(request(withTicket(ticket), {Origin: 'https://example.com'}), env) === 101,
    'ticket without Origin': await status(request(withTicket(ticket)), env) === 101,
    'ticket, other origin': await status(request(withTicket(ticket), {Origin: 'https://other.example'}), env) === 403,
    'ticket, Origin null': await status(request(withTicket(ticket), {Origin: 'null'}), env) === 403,
    'ticket of another /64': await status(request(withTicket(elsewhere), {Origin: 'https://example.com'}), env) === 401,
    'no credential': await status(request('https://relay/', {Origin: 'https://example.com'}), env) === 401,
    'origin alone': await status(request('https://relay/', {Origin: 'https://example.com'}), {ALLOWED_ORIGINS: 'https://example.com'}) === 503,
    'ticket, no secret': await status(request(withTicket(ticket)), {ALLOWED_ORIGINS: '*', WISP_TOKEN: 't'}) === 401,
    token: await status(request('https://relay/?token=t'), {...env, WISP_TOKEN: 't'}) === 101,
    'token with origin': await status(request('https://relay/?token=t', {Origin: 'https://example.com'}), {...env, WISP_TOKEN: 't'}) === 101,
    'wrong token': await status(request('https://relay/?token=x'), {...env, WISP_TOKEN: 't'}) === 401,
    'token, none set': await status(request('https://relay/?token=t'), env) === 401,
    'any origin': await status(request(withTicket(ticket), {Origin: 'https://any.example'}), {...env, ALLOWED_ORIGINS: '*'}) === 101,
    'short secret': await status(request(withTicket(ticket)), {WISP_TICKET_SECRET: 'short'}) === 503,
  };
  check('worker admission', Object.values(results).every(Boolean),
        Object.entries(results).filter(([, ok]) => !ok).map(([name]) => name).join(', '));
  // The rate limiting binding, keyed by the client: a /64 is one client, another /64 another.
  const keys = [];
  const limiter = {limit: async ({key}) => (keys.push(key), {success: keys.filter(k => k === key).length <= 2})};
  const limited = {...env, CONNECTS: limiter};
  const statuses = [];
  for (const address of ['2001:db8:5:6::1', '2001:db8:5:6::2', '2001:db8:5:6::3', '2001:db8:5:7::1'])
    statuses.push(await status(request(withTicket(ticket), {'cf-connecting-ip': address}), limited));
  check('worker admission: the rate limit', statuses.join() === '101,101,429,401' && keys[0] === '2001:db8:5:6::/64' &&
        keys[3] === '2001:db8:5:7::/64', `${statuses} ${keys}`);
  const refused = [['localhost', 80], ['printer.local', 80], ['db.internal', 5432], ['10.0.0.1', 80], ['[::1]', 80],
                   ['169.254.169.254', 80], ['2130706433', 80], ['0x7f.1', 80], ['example.com', 25], ['bad host', 80],
                   ['example.com', 22], ['example.com', 8080], ['8.8.8.8', 853], ['LOCALHOST.', 443], ['x.home.arpa', 443],
                   ['[2002:a00:1::1]', 443], ['0177.0.0.1', 80], ['127.1', 80]];
  const allowed = [['example.com', 443], ['8.8.8.8', 53], ['[2001:4860:4860::8888]', 443], ['github.com', 9418],
                   ['dl-cdn.alpinelinux.org', 80]];
  check('worker destinations', refused.every(([h, p]) => !destinationAllowed(h, p)) &&
        allowed.every(([h, p]) => destinationAllowed(h, p)) && destinationAllowed('127.0.0.1', 80, {ALLOW: '127.0.0.1'}),
        refused.filter(([h, p]) => destinationAllowed(h, p)).join(' '));
  check('worker destinations: PORTS', destinationAllowed('example.com', 22, {PORTS: '22'}) &&
        !destinationAllowed('example.com', 443, {PORTS: '22'}) && destinationAllowed('example.com', 8080, {PORTS: '*'}) &&
        !destinationAllowed('example.com', 25, {PORTS: '*'}) && !destinationAllowed('example.com', 443, {PORTS: 'nonsense'}));
  const caps = sessionCaps({}), set = sessionCaps({MAX_SESSION_BYTES: '1000', MAX_SESSION_SECONDS: '5'});
  check('worker session caps', caps.maxBytes === 256 * 1048576 && caps.maxMs === 1800000 && set.maxBytes === 1000 && set.maxMs === 5000);
}

// ---- A session's caps ---------------------------------------------------------------------------
{
  // A session over a connection that answers each write with as many bytes: the cap on bytes ends
  // it (its WebSocket closed with 1008), and so does the cap on time.
  const session = (options) => {
    const sent = [], closes = [];
    const connections = [];
    const wisp = new WispSession({
      send: bytes => sent.push(decode(bytes)),
      close: (code, reason) => closes.push([code, reason]),
      connect: async () => {
        let sink;
        const connection = {aborted: false, write: async bytes => sink.data(bytes), end() {}, abort() { connection.aborted = true; },
                            start(s) { sink = s; }};
        connections.push(connection);
        return connection;
      },
      ...options,
    });
    wisp.start();
    return {wisp, sent, closes, connections};
  };
  const bytes = session({maxBytes: 3000});
  bytes.wisp.message(encodeConnect(1, TCP, 80, 'example.com'));
  await sleep(10);
  bytes.wisp.message(encodeData(1, new Uint8Array(1000))); // 1000 out, 1000 back
  await sleep(10);
  const before = bytes.closes.length;
  bytes.wisp.message(encodeData(1, new Uint8Array(1000))); // 3000, then 4000: past the cap
  await sleep(10);
  check('session: a cap on bytes', before === 0 && bytes.closes.length === 1 && bytes.closes[0][0] === 1008 &&
        /3000 bytes/.test(bytes.closes[0][1]) && bytes.connections[0].aborted && bytes.wisp.over,
        JSON.stringify(bytes.closes));
  const time = session({maxMs: 50});
  await sleep(120);
  check('session: a cap on time', time.closes.length === 1 && time.closes[0][0] === 1008 && time.wisp.over);
  const none = session({});
  none.wisp.message(new Uint8Array([9])); // not Wisp
  check('session: not Wisp', none.closes.length === 1 && none.closes[0][0] === 1002);
}

// ---- The Cloudflare Worker's DNS: AAAA answered with no records, the rest forwarded ---------------
{
  const query = (id, type, rd = 1) => {
    const name = [7, ...Buffer.from('example'), 4, ...Buffer.from('test'), 0];
    return Uint8Array.from([id >> 8, id & 0xff, rd, 0, 0, 1, 0, 0, 0, 0, 0, 0, ...name, 0, type, 0, 1]);
  };
  const frame = message => Uint8Array.from([message.length >> 8, message.length & 0xff, ...message]);
  const aaaa = query(0x1234, 28), reply = noAaaaReply(aaaa);
  check('dns: AAAA query answered', reply && reply.length === aaaa.length && reply[0] === 0x12 && reply[1] === 0x34 &&
        reply[2] === 0x81 && reply[3] === 0x80 && reply[5] === 1 && reply[7] === 0 && reply.at(-3) === 28);
  const response = reply && reply.slice();
  check('dns: not answered: A, a reply, two questions', noAaaaReply(query(1, 1)) === null &&
        noAaaaReply(response) === null && noAaaaReply(Uint8Array.from([...aaaa.slice(0, 5), 2, ...aaaa.slice(6)])) === null);

  // A stream of an AAAA query, half an A query, its other half: the AAAA reply at once and no name
  // server; the A query whole to the name server, made then; its reply back.
  const got = [], forwarded = [];
  let opened = 0, ended = false;
  const upstream = {
    write: async bytes => { forwarded.push(...bytes); },
    end: () => {}, abort: () => {},
    start(callbacks) { upstream.callbacks = callbacks; },
  };
  const connection = nameServerConnection(async () => { ++opened; return upstream; });
  connection.start({data: bytes => got.push(...bytes), end: () => { ended = true; }, error: () => {}});
  const a = frame(query(0x0101, 1));
  await connection.write(Uint8Array.from([...frame(aaaa), ...a.slice(0, 9)]));
  const answeredFirst = opened === 0 && got.length === aaaa.length + 2 && got[2] === 0x12;
  await connection.write(a.slice(9));
  upstream.callbacks.data(Uint8Array.from([0, 2, 9, 9]));
  check('dns: a stream', answeredFirst && opened === 1 && forwarded.join() === [...a].join() &&
        got.slice(-4).join() === '0,2,9,9' && !ended);

  // Only AAAA: the client's end is the stream's end, and no connection was made.
  const only = nameServerConnection(async () => { throw new Error('not wanted'); });
  let onlyEnded = false;
  only.start({data: () => {}, end: () => { onlyEnded = true; }, error: () => {}});
  await only.write(frame(query(7, 28)));
  only.end();
  check('dns: only AAAA', onlyEnded);
}

// ---- The Node relay and the client --------------------------------------------------------------
const listening = server => new Promise(resolve => server.listen(0, '127.0.0.1', () => resolve(server.address().port)));
const echo = createServer(socket => socket.on('error', () => {}).pipe(socket)); // a relay may reset it
const echoPort = await listening(echo);
const relay = await startServer({port: 0, token: 'tok', ticketSecret: SECRET, origins: ['https://example.com'], allow: ['127.0.0.1'],
                                 maxStreams: 3, map: {'echo.test': '127.0.0.1'}});
const url = `${relay.url}?token=tok`;
const network = new WispNetwork();
let woken = 0;
network.wake = () => ++woken;

{
  network.open(1, url, 'echo.test', echoPort);
  await until(() => network.state(1) & STATE.OPEN);
  const big = Uint8Array.from({length: 1 << 20}, (_, i) => (i * 31) & 0xff);
  const got = new Uint8Array(big.length);
  let sent = 0, received = 0;
  await until(() => {
    if (sent < big.length) {
      const taken = network.send(1, big.subarray(sent, sent + 65536));
      if (taken > 0) sent += taken;
    }
    const count = network.receive(1, got.subarray(received), false);
    if (count > 0) received += count;
    return received === big.length;
  }, 20000);
  check('a stream by name, 1 MiB both ways', received === big.length && got.every((b, i) => b === big[i]) && woken > 0,
        `${received} bytes`);
  network.close(1);
}
{
  network.open(2, url, '10.0.0.1', 80);         // the policy
  network.open(3, url, '127.0.0.1', 1);         // nothing listens
  network.open(4, `${relay.url}?token=bad`, '127.0.0.1', echoPort);
  await until(() => [2, 3, 4].every(id => network.state(id) & STATE.FAILED));
  check('refusals', network.error(2, false) === 13 && network.error(3, false) === ERRNO.ECONNREFUSED &&
        network.error(4, false) === ERRNO.ENETUNREACH,
        [2, 3, 4].map(id => network.error(id, false)).join());
  for (const id of [2, 3, 4]) network.close(id);
}
{
  // At most 3 streams a session here (the Cloudflare Worker's is 6): the next is refused at once.
  for (const id of [5, 6, 7, 8]) network.open(id, url, '127.0.0.1', echoPort);
  // The refusal can arrive before the first three TCP handshakes complete.
  await until(() => (network.state(8) & STATE.FAILED) &&
        [5, 6, 7].every(id => network.state(id) & (STATE.OPEN | STATE.FAILED)));
  check('a stream over the limit', network.error(8, false) === ERRNO.ECONNREFUSED &&
        [5, 6, 7].every(id => (network.state(id) & (STATE.OPEN | STATE.FAILED)) === STATE.OPEN));
  for (const id of [5, 6, 7, 8]) network.close(id);
  await sleep(100);
  network.open(9, url, '127.0.0.1', echoPort);
  await until(() => network.state(9) & (STATE.OPEN | STATE.FAILED));
  check('a stream after others closed', (network.state(9) & (STATE.OPEN | STATE.FAILED)) === STATE.OPEN);
  network.close(9);
}
{
  const opens = async headers => {
    const ws = new WebSocket(url, {headers});
    return new Promise(resolve => {
      ws.onopen = () => (ws.close(), resolve(true));
      ws.onerror = () => resolve(false);
    });
  };
  check('origins', await opens({Origin: 'https://example.com'}) && !await opens({Origin: 'https://evil.example'}) &&
        await opens({}));
}
{
  // The client fetching a ticket for each WebSocket (as the page does from its site's /ticket), the
  // relay checking it; a ticket that cannot be had, or one for another address, is no network.
  let minted = 0;
  const site = createHttpServer(async (request, response) => {
    const client = request.url === '/elsewhere' ? '192.0.2.1' : clientKey(request.socket.remoteAddress.replace(/^::ffff:/, ''));
    if (request.url === '/broken') return response.writeHead(503).end();
    ++minted;
    response.writeHead(200, {'content-type': 'application/json'}).end(JSON.stringify(await mintTicket(SECRET, client)));
  });
  const sitePort = await listening(site);
  const ticketed = new WispNetwork({ticket: `http://127.0.0.1:${sitePort}/ticket`});
  ticketed.open(1, relay.url, '127.0.0.1', echoPort);
  await until(() => ticketed.state(1) & (STATE.OPEN | STATE.FAILED));
  const opened = (ticketed.state(1) & (STATE.OPEN | STATE.FAILED)) === STATE.OPEN;
  ticketed.send(1, new TextEncoder().encode('ticketed'));
  const answer = new Uint8Array(8);
  await until(() => ticketed.receive(1, answer, true) === 8);
  ticketed.shutdown();
  const refusedBy = async path => {
    const other = new WispNetwork({ticket: `http://127.0.0.1:${sitePort}${path}`});
    other.open(1, relay.url, '127.0.0.1', echoPort);
    await until(() => other.state(1) & STATE.FAILED);
    const error = other.error(1, false);
    other.shutdown();
    return error;
  };
  const plain = new WispNetwork();
  plain.open(1, relay.url, '127.0.0.1', echoPort);
  await until(() => plain.state(1) & STATE.FAILED);
  check('a ticket fetched by the client', opened && new TextDecoder().decode(answer) === 'ticketed' && minted === 1 &&
        await refusedBy('/elsewhere') === ERRNO.ENETUNREACH && await refusedBy('/broken') === ERRNO.ENETUNREACH &&
        plain.error(1, false) === ERRNO.ENETUNREACH);
  plain.shutdown();
  site.close();
}
{
  // A client it refuses, that then closes, resets or holds the connection: the relay runs on, and it can close.
  const ends = {closes: socket => socket.end(), resets: socket => socket.resetAndDestroy(), holds: () => {}};
  for (const [name, end] of Object.entries(ends)) {
    const strict = await startServer({port: 0, token: 'secret'});
    const socket = connect({port: strict.port, host: '127.0.0.1', allowHalfOpen: true});
    socket.on('error', () => {});
    socket.write('GET / HTTP/1.1\r\nHost: relay\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n' +
                 'Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n');
    const answer = await new Promise(resolve => socket.once('data', data => resolve(String(data))));
    end(socket);
    await new Promise(resolve => setTimeout(resolve, 100));
    let closed = false;
    strict.close().then(() => { closed = true; });
    await until(() => closed);
    check(`node relay: a refused client that ${name}`, /^HTTP\/1.1 401 /.test(answer) && closed);
    socket.destroy();
  }
}
{
  // --ports: a port allowlist on the Node relay too.
  const narrow = await startServer({port: 0, allow: ['127.0.0.1'], ports: [echoPort + 1]});
  const client = new WispNetwork();
  client.open(1, narrow.url, '127.0.0.1', echoPort);
  await until(() => client.state(1) & STATE.FAILED);
  check('node relay: --ports', client.error(1, false) === ERRNO.EACCES);
  client.shutdown();
  await narrow.close();
}
{
  // A UDP stream (the Node relay has them): a datagram there and back.
  const udp = createSocket('udp4');
  udp.on('message', (message, from) => udp.send(message, from.port, from.address));
  await new Promise(resolve => udp.bind(0, '127.0.0.1', resolve));
  const ws = new WebSocket(url);
  ws.binaryType = 'arraybuffer';
  const packets = [];
  ws.onmessage = event => packets.push(decode(event.data));
  await new Promise(resolve => (ws.onopen = resolve));
  ws.send(encodeConnect(1, UDP, udp.address().port, '127.0.0.1'));
  ws.send(encodeData(1, new TextEncoder().encode('ping')));
  await until(() => packets.some(p => p.type === DATA));
  const answer = packets.find(p => p.type === DATA);
  check('a UDP stream', answer && new TextDecoder().decode(answer.data) === 'ping' && packets[0].type === CONTINUE &&
        packets[0].stream === 0 && !packets.some(p => p.type === CLOSE));
  ws.close();
  udp.close();
}

network.shutdown();
await relay.close();
echo.close();
process.exit(failures ? 1 : 0);
