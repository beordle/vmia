// The Wisp pieces in Node, without vmia.wasm (refactor/40-wisp.md, section 9): the packets
// (protocol.mjs), the policy (policy.mjs), the Cloudflare Worker's admission and destinations
// (cloudflare/admit.mjs) and what it answers of DNS itself (cloudflare/dns.mjs), and the Node relay (server.mjs) with the client (client.mjs) over Node's
// WebSocket: bytes both ways, the token, the origins, the policy, the stream limit, UDP. Prints one
// line a check; exits 1 when one fails.
//
//   node tests/wisp/unit.mjs
import {createServer} from 'node:net';
import {createSocket} from 'node:dgram';
import {CLOSE, CONTINUE, DATA, REASON, TCP, UDP, decode, encodeClose, encodeConnect, encodeContinue, encodeData}
  from '../../runtime/embed/wisp/protocol.mjs';
import {Policy} from '../../runtime/embed/wisp/policy.mjs';
import {admit, destinationAllowed} from '../../runtime/embed/wisp/cloudflare/admit.mjs';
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
                   '::1', 'fe80::1', 'fd00::1', '::ffff:10.0.0.1', '64:ff9b::a00:1', '224.0.0.1'];
  const allowed = ['8.8.8.8', '93.184.215.14', '2001:4860:4860::8888', '64:ff9b::808:808'];
  check('policy refuses what is not public', refused.every(a => !policy.address(a)), refused.filter(a => policy.address(a)).join());
  check('policy allows public addresses', allowed.every(a => policy.address(a)), allowed.filter(a => !policy.address(a)).join());
  check('policy ports', !policy.port(25) && policy.port(587) && !policy.port(0) && !policy.port(65536));
  const opened = new Policy({allow: ['127.0.0.1', '10.0.0.0/8'], deny: ['8.8.8.0/24'], denyPorts: []});
  check('policy allow and deny', opened.address('127.0.0.1') && !opened.address('127.0.0.2') && opened.address('10.9.9.9') &&
        !opened.address('8.8.8.8') && opened.port(25));
}

// ---- The Cloudflare Worker's admission ----------------------------------------------------------
{
  const request = (url, headers = {}) => new Request(url, {headers: {Upgrade: 'websocket', ...headers}});
  const env = {ALLOWED_ORIGINS: 'https://example.com'};
  const status = (r, e) => admit(r, e)?.status ?? 101;
  check('worker admission', status(new Request('https://relay/'), env) === 426 &&
        status(request('https://relay/', {Origin: 'https://example.com'}), env) === 101 &&
        status(request('https://relay/', {Origin: 'https://other.example'}), env) === 403 &&
        status(request('https://relay/'), env) === 403 &&
        status(request('https://relay/?token=t', {Origin: 'https://example.com'}), {...env, WISP_TOKEN: 't'}) === 101 &&
        status(request('https://relay/', {Origin: 'https://example.com'}), {...env, WISP_TOKEN: 't'}) === 401 &&
        status(request('https://relay/?token=x'), {...env, WISP_TOKEN: 't'}) === 401 &&
        status(request('https://relay/?token=t'), {...env, WISP_TOKEN: 't'}) === 101 &&
        status(request('https://relay/', {Origin: 'https://any.example'}), {ALLOWED_ORIGINS: '*'}) === 101);
  const refused = [['localhost', 80], ['printer.local', 80], ['db.internal', 5432], ['10.0.0.1', 80], ['[::1]', 80],
                   ['169.254.169.254', 80], ['2130706433', 80], ['0x7f.1', 80], ['example.com', 25], ['bad host', 80]];
  const allowed = [['example.com', 443], ['8.8.8.8', 53], ['[2001:4860:4860::8888]', 443]];
  check('worker destinations', refused.every(([h, p]) => !destinationAllowed(h, p)) &&
        allowed.every(([h, p]) => destinationAllowed(h, p)) && destinationAllowed('127.0.0.1', 80, {ALLOW: '127.0.0.1'}),
        refused.filter(([h, p]) => destinationAllowed(h, p)).join(' '));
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
const echo = createServer(socket => socket.pipe(socket));
const echoPort = await listening(echo);
const relay = await startServer({port: 0, token: 'tok', origins: ['https://example.com'], allow: ['127.0.0.1'], maxStreams: 3,
                                 map: {'echo.test': '127.0.0.1'}});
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
