// What this relay answers itself on a TCP stream to a name server (port 53; refactor/40-wisp.md,
// section 7.1): a query for AAAA records gets "no such records" (NOERROR, no answers), because
// Cloudflare's connect() reaches no IPv6 address; every other message goes to the name server.
//
// A guest that is given an IPv6 address connects to it first (musl sorts AAAA answers first) and
// fails, where a host without an IPv6 route never tries. Saying so is the relay's, which knows what
// it reaches: the guest's runtime keeps asking for real answers (its default DNS rules,
// remote:8.8.8.8/tcp), and a relay with IPv6 (the Node relay on such a machine) answers them all.
//
// DNS over TCP (RFC 1035 4.2.2, RFC 7766): each message has a two-byte length before it, and the
// replies to a connection's queries may come in any order, so one answered here goes back at once.
// The name server's connection is made at the first message that needs it: a stream that asked
// only for AAAA records holds none of the six connections an invocation may have.

const TYPE_AAAA = 28;
const CLASS_IN = 1;

// The reply to `message` (a DNS message without its length) when it is a standard query of one
// question for IN AAAA records: the question, no records, NOERROR. Else null.
export function noAaaaReply(message) {
  if (message.length < 17) return null;
  const flags = message[2];
  if (flags & 0x80 || (flags >> 3) & 0xf) return null; // a reply, or not a standard query
  const count = at => (message[at] << 8) | message[at + 1];
  if (count(4) !== 1 || count(6) || count(8)) return null; // one question, nothing else but EDNS
  let at = 12;
  while (at < message.length && message[at]) {
    if (message[at] & 0xc0) return null; // no compression in a question of its own
    at += message[at] + 1;
  }
  const end = at + 5; // the root label, the type and the class
  if (end > message.length || count(at + 1) !== TYPE_AAAA || count(at + 3) !== CLASS_IN) return null;
  const reply = new Uint8Array(end);
  reply.set(message.subarray(0, end));
  reply[2] = 0x80 | (flags & 0x01); // a reply to a standard query; recursion desired as asked
  reply[3] = 0x80;                  // recursion available; NOERROR
  reply[10] = reply[11] = 0;        // no additional records (the query's EDNS is not echoed)
  return reply;
}

// A connection to a name server (the interface of ../session.mjs) that answers AAAA queries itself
// and makes the real connection, with open() (a promise of one), only for what it forwards.
export function nameServerConnection(open) {
  let sink = null;        // start()'s callbacks
  let upstream = null;    // a promise of the name server's connection, once one is needed
  let pending = new Uint8Array(0); // the client's bytes not yet a whole message
  let gone = false;

  const reply = message => {
    const framed = new Uint8Array(message.length + 2);
    framed[0] = message.length >> 8;
    framed[1] = message.length & 0xff;
    framed.set(message, 2);
    sink?.data(framed);
  };
  const server = () => {
    upstream ??= open().then(connection => {
      if (gone) {
        connection.abort();
      } else {
        connection.start({
          data: bytes => sink?.data(bytes),
          end: () => sink?.end(),
          error: error => sink?.error(error),
        });
      }
      return connection;
    }, error => {
      sink?.error(error); // the stream fails with the reason (REASON.BLOCKED, ...)
      throw error;
    });
    return upstream;
  };

  return {
    async write(bytes) {
      const joined = new Uint8Array(pending.length + bytes.length);
      joined.set(pending);
      joined.set(bytes, pending.length);
      let at = 0;
      const forward = [];
      while (joined.length - at >= 2) {
        const length = (joined[at] << 8) | joined[at + 1];
        if (joined.length - at - 2 < length) break;
        const message = joined.subarray(at + 2, at + 2 + length);
        const answer = noAaaaReply(message);
        if (answer) reply(answer);
        else forward.push(joined.subarray(at, at + 2 + length));
        at += 2 + length;
      }
      pending = joined.slice(at);
      for (const framed of forward) await (await server()).write(framed);
    },
    // What was forwarded goes out, then the name server's connection ends; without one, nothing
    // more will come.
    end() {
      if (upstream) upstream.then(connection => connection.end(), () => {});
      else sink?.end();
    },
    abort() {
      gone = true;
      upstream?.then(connection => connection.abort(), () => {});
    },
    start(callbacks) {
      sink = callbacks;
    },
    pause() {
      upstream?.then(connection => connection.pause?.(), () => {});
    },
    resume() {
      upstream?.then(connection => connection.resume?.(), () => {});
    },
  };
}
