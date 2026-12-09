// What the guest checks of tests/wisp/run.sh reach through the relay (refactor/40-wisp.md,
// section 9), all on 127.0.0.1: an HTTP server that answers "hello from PATH", an echo server, a
// name server over TCP that answers every A question with 192.0.2.7, and the Node relay
// (runtime/embed/wisp/server.mjs) with a token, 127.0.0.1 allowed (the default policy refuses
// it), web.test mapped to 127.0.0.1, and streams to 8.8.8.8:53 (the Wisp egress's default name
// server, core/net/egress.c) sent to the name server here. Writes "RELAY_URL HTTP_PORT ECHO_PORT
// DNS_PORT" to the file it is given, then runs until it is killed. The name server appends a line
// "QUERY NAME TYPE" to PORTS_FILE.queries for each query it answers.
//
//   node tests/wisp/fixture.mjs PORTS_FILE
import {createServer} from 'node:net';
import {createServer as createHttp} from 'node:http';
import {appendFileSync, writeFileSync} from 'node:fs';
import {startServer} from '../../runtime/embed/wisp/server.mjs';

const listening = server => new Promise(resolve => server.listen(0, '127.0.0.1', () => resolve(server.address().port)));

const http = await listening(createHttp((request, response) => response.end(`hello from ${request.url}\n`)));
const echo = await listening(createServer(socket => socket.pipe(socket)));

// One A record for the question of each query (RFC 1035 over TCP: a 2-byte length in front).
function answer(query) {
  let at = 12;
  while (query[at]) at += query[at] + 1;
  const question = query.subarray(12, at + 5);
  const header = Buffer.from(query.subarray(0, 12));
  header[2] = 0x81, header[3] = 0x80;              // a response, recursion desired and available
  header.writeUInt16BE(1, 4), header.writeUInt16BE(1, 6), header.writeUInt32BE(0, 8);
  const record = Buffer.from([0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 0, 2, 7]);
  const labels = [];
  for (let label = 12; query[label]; label += query[label] + 1) labels.push(query.subarray(label + 1, label + 1 + query[label]));
  appendFileSync(`${process.argv[2]}.queries`, `QUERY ${labels.join('.').toLowerCase()} ${query.readUInt16BE(at + 1)}\n`);
  const wantsA = query.readUInt16BE(at + 1) === 1;
  if (!wantsA) header.writeUInt16BE(0, 6);
  return Buffer.concat([header, question, wantsA ? record : Buffer.alloc(0)]);
}
const dns = await listening(createServer(socket => {
  let held = Buffer.alloc(0);
  socket.on('data', bytes => {
    held = Buffer.concat([held, bytes]);
    while (held.length >= 2 && held.length >= 2 + held.readUInt16BE(0)) {
      const reply = answer(held.subarray(2, 2 + held.readUInt16BE(0)));
      held = held.subarray(2 + held.readUInt16BE(0));
      const length = Buffer.alloc(2);
      length.writeUInt16BE(reply.length);
      socket.write(Buffer.concat([length, reply]));
    }
  });
  socket.on('error', () => {});
}));

const relay = await startServer({port: 0, token: 'secret', allow: ['127.0.0.1'], map: {'web.test': '127.0.0.1'},
                                 redirect: {'8.8.8.8:53': `127.0.0.1:${dns}`}});
writeFileSync(process.argv[2], `${relay.url}?token=secret ${http} ${echo} ${dns}\n`);
