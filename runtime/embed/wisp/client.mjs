// A Wisp client as the network of vmia.wasm (refactor/40-wisp.md): the streams behind the guest's
// TCP connections that the egress setting sends through a relay (`--egress wss://RELAY/`). The
// module decides what goes out and as what (an address, or the name a fake-ip address stands
// for); this opens a stream of the relay to it and moves its bytes, as the module's imports ask
// (runtime/embed/js/net.mjs: open, send, receive, state, queued, error, close). The WebSocket is
// any constructor of the WHATWG interface: a page's, Node 22's global one, or the caller's.
//
//   import {WispNetwork} from './wisp/client.mjs';
//   const vmia = await Vmia.load(wasm, {stdout, stderr, network: new WispNetwork()});
//   await vmia.run(['run', '--egress', 'wss://relay.example/wisp/', 'alpine', '/bin/busybox', 'wget', '-O-', 'http://example.com/']);
//
// Wisp v1 says nothing when a stream's connection is made, only when it fails (CLOSE). A stream is
// open here at the relay's first CONTINUE or DATA for it, which the servers of this directory send
// as soon as the connection is made; from a relay that sends neither, at `assumeOpenMs` after its
// CONNECT went out without a CLOSE. Only TCP streams are opened: UDP stays the module's (its DNS
// answers are its own).
//
// With `ticket` (a URL: the page's site's /ticket, refactor/40-wisp.md section 7.2), each WebSocket
// is opened with ?ticket= a ticket fetched from there just before: a ticket lives two minutes, a
// WebSocket as long as the relay lets it, and the next one (after the relay ended a session at its
// cap, or lost it) gets a ticket of its own. The ticket is never part of the URL vmia is given (the
// egress setting, which a snapshot keeps).
import {CLOSE, CONTINUE, DATA, REASON, TCP, UDP, decode, encodeClose, encodeConnect, encodeData} from './protocol.mjs';

// Linux's errno values, as the module's imports return them (negative) and net_error gives them.
export const ERRNO = Object.freeze({
  EPIPE: 32, EAGAIN: 11, EACCES: 13, EINVAL: 22, ENETUNREACH: 101, ECONNRESET: 104, ETIMEDOUT: 110,
  ECONNREFUSED: 111, EHOSTUNREACH: 113,
});

// The state bits of net_state (host/wasm/host_net.c, NET_*).
export const STATE = Object.freeze({OPEN: 1, DATA: 2, END: 4, FAILED: 8, WRITABLE: 16, CLOSED: 32});

const SEND_BUFFER = 256 * 1024; // bytes a stream holds that the relay has no room for yet
const PACKET_MAX = 32 * 1024;   // bytes of one DATA packet

// What a CLOSE says, as the guest's connect (before the stream is open) or its reads and writes
// (after) report it.
function closeErrno(reason, open) {
  switch (reason) {
  case REASON.VOLUNTARY: return 0;
  case REASON.BLOCKED: return ERRNO.EACCES;
  case REASON.UNREACHABLE: return ERRNO.EHOSTUNREACH;
  case REASON.TIMEOUT: case REASON.DATA_TIMEOUT: return ERRNO.ETIMEDOUT;
  case REASON.REFUSED: case REASON.INVALID: case REASON.THROTTLED: return ERRNO.ECONNREFUSED;
  default: return open ? ERRNO.ECONNRESET : ERRNO.ECONNREFUSED;
  }
}

// One WebSocket to one relay, and its streams.
class Relay {
  constructor(network, url) {
    this.network = network;
    this.url = url;
    this.streams = new Map(); // Wisp stream id -> Stream
    this.next = 1;
    this.credit = 0; // the buffer each stream starts with: the CONTINUE of stream 0
    this.ready = false;
    this.failed = 0;
    this.waiting = []; // what goes out once the relay spoke first
    this.whenReady = []; // and what runs then
    this.shut = false;
    if (!network.ticket) {
      this.#connect(url);
      return;
    }
    // Asynchronously: until the WebSocket is there its streams wait, as they do for the relay's
    // first CONTINUE; a ticket that cannot be had is a relay that cannot be reached.
    network.fetchTicket().then(ticket => {
      const admitted = new URL(url);
      admitted.searchParams.set('ticket', ticket);
      this.#connect(admitted.href);
      if (this.failed) this.#lost(true);
    }, () => this.#lost(true));
  }

  #connect(url) {
    if (this.shut) return;
    let socket;
    try {
      socket = new this.network.WebSocket(url);
    } catch {
      this.failed = ERRNO.ENETUNREACH;
      return;
    }
    socket.binaryType = 'arraybuffer';
    socket.onmessage = event => this.#message(event.data);
    socket.onclose = () => this.#lost();
    socket.onerror = () => this.#lost(); // a refused handshake may have no close event (undici)
    this.socket = socket;
  }

  send(bytes) {
    if (this.failed) return;
    if (!this.ready) this.waiting.push(bytes);
    else this.socket.send(bytes);
  }

  #message(data) {
    if (typeof data === 'string') return; // not Wisp's
    const packet = decode(data);
    if (!packet) return;
    if (!this.ready) {
      if (packet.type !== CONTINUE || packet.stream !== 0) return;
      this.ready = true;
      this.credit = packet.remaining;
      for (const stream of this.streams.values()) stream.credit = this.credit;
      for (const bytes of this.waiting.splice(0)) this.socket.send(bytes);
      for (const stream of this.streams.values()) stream.flush();
      for (const start of this.whenReady.splice(0)) start();
      return;
    }
    const stream = this.streams.get(packet.stream);
    if (!stream) return;
    if (packet.type === DATA) stream.arrived(packet.data);
    else if (packet.type === CONTINUE) stream.resume(packet.remaining);
    else if (packet.type === CLOSE) stream.ended(packet.reason);
    this.network.changed();
  }

  // The WebSocket is gone, or never came: every stream with it.
  #lost(never = false) {
    if (this.failed && !never) return;
    const open = this.ready;
    this.failed = open ? ERRNO.ECONNRESET : ERRNO.ENETUNREACH;
    this.network.relayGone(this);
    this.close();
    for (const stream of this.streams.values()) stream.lost(this.failed);
    this.streams.clear();
    this.network.changed();
  }

  forget(stream) {
    this.streams.delete(stream.wispId);
  }

  close() {
    this.shut = true;
    try {
      this.socket?.close();
    } catch {}
  }
}

class Stream {
  constructor(relay, wispId, isUdp = false) {
    this.relay = relay;
    this.wispId = wispId;
    this.isUdp = isUdp;
    this.open = isUdp;    // UDP streams have no handshake (no CONTINUE required)
    this.end = false;     // the destination ended it: end of file after the bytes
    this.closed = false;  // nothing more goes out on it
    this.error = 0;       // what it failed with, until taken
    this.failed = false;
    this.input = [];      // chunks for the guest; the first from `offset`
    this.offset = 0;
    this.queued = 0;
    this.output = [];     // what the relay has no room for yet
    this.pending = 0;
    this.credit = relay.credit;
    this.detached = false; // the guest closed its socket: it goes once its bytes went out
    this.timer = null;
  }

  confirm() {
    if (this.open || this.failed) return;
    this.open = true;
    clearTimeout(this.timer);
  }

  arrived(data) {
    this.confirm();
    if (this.detached || (!this.isUdp && !data.length)) return;
    this.input.push(data.slice());
    this.queued += data.length;
  }

  resume(remaining) {
    this.confirm();
    this.credit = remaining;
    this.flush();
  }

  ended(reason) {
    clearTimeout(this.timer);
    const error = closeErrno(reason, this.open);
    this.closed = true;
    if (error) {
      this.failed = true;
      this.error = error;
      this.input = [];
      this.queued = this.offset = 0;
    } else {
      this.open = true; // a relay that never confirmed it: it was open, and ended
      this.end = true;
    }
    this.output = [];
    this.pending = 0;
    this.relay.forget(this);
  }

  lost(error) {
    clearTimeout(this.timer);
    if (this.closed) return;
    this.closed = true;
    this.failed = true;
    this.error = this.open ? ERRNO.ECONNRESET : error;
    this.input = [];
    this.queued = this.offset = 0;
    this.output = [];
    this.pending = 0;
  }

  flush() {
    if (!this.relay.ready || this.closed) return;
    while (this.output.length && (this.isUdp || this.credit > 0)) {
      this.relay.send(encodeData(this.wispId, this.output.shift()));
      if (!this.isUdp) --this.credit;
    }
    this.pending = this.output.reduce((sum, chunk) => sum + chunk.length, 0);
    if (this.detached && !this.output.length) this.finish();
  }

  write(bytes) {
    if (this.failed) return this.takeError() || -ERRNO.EPIPE;
    if (this.closed) return -ERRNO.EPIPE;
    const room = SEND_BUFFER - this.pending;
    if (this.isUdp) {
      if (bytes.length > 65507) return -ERRNO.EINVAL;
      if (room < bytes.length) return -ERRNO.EAGAIN;
      this.output.push(bytes.slice());
      this.pending += bytes.length;
      this.flush();
      return bytes.length;
    }
    if (room <= 0) return -ERRNO.EAGAIN;
    const taken = Math.min(room, bytes.length);
    for (let at = 0; at < taken; at += PACKET_MAX)
      this.output.push(bytes.slice(at, Math.min(taken, at + PACKET_MAX)));
    this.pending += taken;
    this.flush();
    return taken;
  }

  read(target, peek) {
    if (this.input.length) {
      if (this.isUdp) {
        // Strict SOCK_DGRAM boundary: consume exactly one datagram; truncate if target is smaller.
        const pkt = this.input[0];
        const count = Math.min(target.length, pkt.length);
        if (count > 0) target.set(pkt.subarray(0, count), 0);
        if (!peek) {
          this.input.shift();
          this.queued -= pkt.length;
        }
        return count;
      }
      let done = 0, index = 0, offset = this.offset;
      while (done < target.length && index < this.input.length) {
        const chunk = this.input[index];
        const count = Math.min(target.length - done, chunk.length - offset);
        target.set(chunk.subarray(offset, offset + count), done);
        done += count;
        offset += count;
        if (offset === chunk.length) {
          ++index;
          offset = 0;
        }
      }
      if (!peek) {
        this.input.splice(0, index);
        this.offset = offset;
        this.queued -= done;
      }
      return done;
    }
    if (this.failed) return this.takeError() || 0;
    return this.end ? 0 : -ERRNO.EAGAIN;
  }

  takeError() {
    const error = this.error;
    this.error = 0;
    return error ? -error : 0;
  }

  state() {
    let bits = 0;
    if (this.open) bits |= STATE.OPEN;
    if (this.input.length) bits |= STATE.DATA;
    if (this.end) bits |= STATE.END;
    if (this.failed) bits |= STATE.FAILED;
    if (this.closed) bits |= STATE.CLOSED;
    else if (this.pending < SEND_BUFFER) bits |= STATE.WRITABLE;
    return bits;
  }

  // The guest let go of it: what it sent goes out, then the relay hears that it ended.
  detach() {
    this.detached = true;
    this.input = [];
    this.queued = 0;
    if (this.closed) return;
    this.flush();
  }

  finish() {
    if (this.closed) return;
    this.closed = true;
    clearTimeout(this.timer);
    this.relay.send(encodeClose(this.wispId, REASON.VOLUNTARY));
    this.relay.forget(this);
  }
}

export class WispNetwork {
  // `options.WebSocket`: the WebSocket constructor (default: the global one). `assumeOpenMs`: when
  // a stream counts as open without the relay saying so (see above).
  // `ticket`: where to fetch the ticket each WebSocket presents (above), or none.
  constructor({WebSocket = globalThis.WebSocket, assumeOpenMs = 1000, ticket = null} = {}) {
    this.WebSocket = WebSocket;
    this.ticket = ticket;
    this.assumeOpenMs = assumeOpenMs;
    this.wake = () => {}; // vmia.mjs: steps the module when a stream moved
    this.relays = new Map(); // URL -> Relay
    this.streams = new Map(); // the module's socket number -> Stream
  }

  changed() {
    this.wake();
  }

  // A ticket from `ticket`: the JSON {ticket, expires} of GET /ticket.
  async fetchTicket() {
    const response = await fetch(this.ticket, {cache: 'no-store', credentials: 'same-origin'});
    if (!response.ok) throw new Error(`${this.ticket}: ${response.status}`);
    const {ticket} = await response.json();
    if (typeof ticket !== 'string') throw new Error(`${this.ticket}: no ticket`);
    return ticket;
  }

  relayGone(relay) {
    if (this.relays.get(relay.url) === relay) this.relays.delete(relay.url);
  }

  // net_open_udp: a UDP datagram stream (Wisp 0x02) of the relay at `url` to host:port. 0 or -errno.
  openUdp(id, url, host, port) {
    if (!this.WebSocket) return -ERRNO.ENETUNREACH;
    this.streams.get(id)?.detach();
    let relay = this.relays.get(url);
    if (!relay || relay.failed) {
      relay = new Relay(this, url);
      if (relay.failed) return -relay.failed;
      this.relays.set(url, relay);
    }
    const wispId = relay.next;
    relay.next = relay.next >= 0xffffffff ? 1 : relay.next + 1;
    const stream = new Stream(relay, wispId, true);
    relay.streams.set(wispId, stream);
    this.streams.set(id, stream);
    relay.send(encodeConnect(wispId, UDP, port, host));
    return 0;
  }

  // net_open: a TCP stream of the relay at `url` to host:port, for socket `id`. 0 or -errno.
  open(id, url, host, port) {
    if (!this.WebSocket) return -ERRNO.ENETUNREACH;
    this.streams.get(id)?.detach();
    let relay = this.relays.get(url);
    if (!relay || relay.failed) {
      relay = new Relay(this, url);
      if (relay.failed) return -relay.failed;
      this.relays.set(url, relay);
    }
    const wispId = relay.next;
    relay.next = relay.next >= 0xffffffff ? 1 : relay.next + 1;
    const stream = new Stream(relay, wispId);
    relay.streams.set(wispId, stream);
    this.streams.set(id, stream);
    relay.send(encodeConnect(wispId, TCP, port, host));
    if (this.assumeOpenMs >= 0) {
      // From when the CONNECT went out: the relay may not have spoken first yet.
      const start = () => {
        stream.timer = setTimeout(() => {
          if (!stream.open && !stream.failed) {
            stream.confirm();
            this.changed();
          }
        }, this.assumeOpenMs);
        stream.timer.unref?.();
      };
      if (relay.ready) start();
      else relay.whenReady.push(start);
    }
    return 0;
  }

  send(id, bytes) {
    const stream = this.streams.get(id);
    return stream ? stream.write(bytes) : -ERRNO.EPIPE;
  }

  receive(id, target, peek) {
    const stream = this.streams.get(id);
    return stream ? stream.read(target, peek) : 0;
  }

  state(id) {
    return this.streams.get(id)?.state() ?? (STATE.FAILED | STATE.CLOSED);
  }

  queued(id) {
    const s = this.streams.get(id);
    if (!s) return 0;
    return s.isUdp ? (s.input.length ? s.input[0].length : 0) : s.queued;
  }

  error(id, take) {
    const stream = this.streams.get(id);
    if (!stream) return 0;
    return take ? -stream.takeError() : stream.error;
  }

  close(id) {
    const stream = this.streams.get(id);
    this.streams.delete(id);
    stream?.detach();
  }

  // Closes every relay's WebSocket (the embedder is done).
  shutdown() {
    for (const relay of this.relays.values()) relay.close();
    this.relays.clear();
  }
}
