// A Wisp relay on Cloudflare Workers (refactor/40-wisp.md, section 7): the same server side of the
// protocol as the Node server (../session.mjs), with Cloudflare's outbound TCP (connect() of
// cloudflare:sockets) for its streams. deploy.sh puts it on a custom domain; admit.mjs says whom it
// lets in (a ticket of the page's site, or the token), where their streams may go (public
// addresses, PORTS), and how long and how much a session may (MAX_SESSION_SECONDS,
// MAX_SESSION_BYTES: past either its WebSocket closes with 1008).
//
// What Cloudflare decides, and what follows from it here:
//   - At most 6 connections of an invocation are open at once; one WebSocket is one invocation. A
//     session therefore holds at most MAX_STREAMS (default 6) streams: the next CONNECT is answered
//     at once with CLOSE 0x49 (throttled), which the guest's connect reports as ECONNREFUSED, rather
//     than waiting in Cloudflare's queue for one of the others to end.
//   - CPU time is limited per invocation (30 s by default, up to 5 min on the Standard plan); a
//     long session that moves much data can reach it, and ends.
//   - connect() refuses Cloudflare's own addresses (sites behind Cloudflare cannot be reached by
//     raw TCP), private and loopback ones, and port 25: such a stream fails (CLOSE 0x48 when the
//     reason is known, 0x44 otherwise).
//   - No UDP: a UDP stream is refused (CLOSE 0x41). vmia's guests do not ask for one: their
//     queries go to a name server over TCP streams (the Wisp egress's default DNS rules,
//     remote:8.8.8.8/tcp), each a connection of the six while it lasts.
//   - connect() reaches no IPv6 address: on a stream to port 53 the relay answers AAAA queries
//     itself with no records (dns.mjs), so that a guest resolves and connects over IPv4, as on a
//     host without an IPv6 route.
import {connect} from 'cloudflare:sockets';
import {REASON, TCP} from '../protocol.mjs';
import {WispSession} from '../session.mjs';
import {admit, destinationAllowed, sessionCaps} from './admit.mjs';
import {nameServerConnection} from './dns.mjs';

const CONNECT_TIMEOUT_MS = 10000;

function refused(message, reason) {
  return Object.assign(new Error(message), {reason});
}

async function open(type, host, port, env) {
  if (type !== TCP) throw refused('no UDP on Cloudflare Workers', REASON.INVALID);
  if (!destinationAllowed(host, port, env)) throw refused(`${host}:${port} is not allowed`, REASON.BLOCKED);
  const hostname = host.startsWith('[') && host.endsWith(']') ? host.slice(1, -1) : host;
  return port === 53 ? nameServerConnection(() => connectTcp(hostname, port)) : connectTcp(hostname, port);
}

async function connectTcp(hostname, port) {
  const socket = connect({hostname, port}, {secureTransport: 'off', allowHalfOpen: false});
  let timer;
  try {
    await Promise.race([
      socket.opened,
      new Promise((_, reject) => {
        timer = setTimeout(() => reject(refused('no answer', REASON.TIMEOUT)), CONNECT_TIMEOUT_MS);
      }),
    ]);
  } catch (error) {
    socket.close().catch(() => {});
    if (error.reason) throw error;
    const text = String(error?.message ?? error);
    // What connect() says of an address it does not connect to (its own, private ones, port 25).
    const blocked = /prohibited|not allowed|blocked|cannot connect to the specified address/i.test(text);
    throw refused(text, blocked ? REASON.BLOCKED : REASON.REFUSED);
  } finally {
    clearTimeout(timer);
  }
  const writer = socket.writable.getWriter();
  return {
    write: bytes => writer.write(bytes),
    // What was written goes out, then the connection closes: its slot of the six is free again.
    end: () => {
      writer.close().catch(() => {}).finally(() => socket.close().catch(() => {}));
    },
    abort: () => {
      socket.close().catch(() => {});
    },
    start({data, end, error}) {
      (async () => {
        const reader = socket.readable.getReader();
        try {
          for (;;) {
            const {value, done} = await reader.read();
            if (done) break;
            data(value);
          }
          end();
        } catch (failure) {
          error(failure);
        }
      })();
    },
  };
}

export default {
  async fetch(request, env) {
    const refusal = await admit(request, env);
    if (refusal) return refusal;
    const [client, server] = Object.values(new WebSocketPair());
    server.accept();
    const session = new WispSession({
      send: bytes => {
        try {
          server.send(bytes);
        } catch {
          session.closed();
        }
      },
      close: (code, reason) => {
        try {
          server.close(code, reason);
        } catch {}
      },
      connect: (type, host, port) => open(type, host, port, env),
      maxStreams: Number(env.MAX_STREAMS) > 0 ? Number(env.MAX_STREAMS) : 6,
      ...sessionCaps(env),
      log: text => console.log(text),
    });
    // A binary message is an ArrayBuffer, or a Blob (as workerd under `wrangler dev` gives it),
    // whose bytes come later: the messages are taken in order all the same.
    let taken = Promise.resolve();
    server.addEventListener('message', event => {
      const data = event.data;
      if (typeof data === 'string') {
        session.closed();
        server.close(1003, 'Wisp messages are binary');
        return;
      }
      taken = taken.then(async () => {
        session.message(new Uint8Array(data instanceof ArrayBuffer ? data : await data.arrayBuffer()));
      }).catch(() => {});
    });
    server.addEventListener('close', () => session.closed());
    server.addEventListener('error', () => session.closed());
    session.start();
    return new Response(null, {status: 101, webSocket: client});
  },
};
