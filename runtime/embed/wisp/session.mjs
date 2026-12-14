// The server side of one Wisp session (refactor/40-wisp.md; protocol.mjs): one WebSocket's streams,
// each a connection the server makes for the client. What carries the WebSocket and what makes a
// connection is the caller's, so that the Node server (server.mjs) and the Cloudflare Worker
// (cloudflare/worker.mjs) share all of this:
//
//   const session = new WispSession({send, close, connect, bufferPackets, maxStreams, maxBytes, maxMs, log});
//   session.start();          // the first CONTINUE: the client may begin
//   session.message(bytes);   // each binary message from the client
//   session.closed();         // the WebSocket is gone
//
// send(bytes) sends one binary message to the client; close(code, reason) closes the WebSocket.
// connect(type, host, port) makes a connection (TCP, or UDP where the server has it): a promise of
// {write(bytes) -> promise, end(), abort(), start({data, end, error})}, rejected with an Error whose
// `reason` is a close reason (REASON.BLOCKED for what the policy refuses, and so on). Optionally the
// connection has pause() and resume(), which the server calls while the WebSocket's own buffer is
// full (backpressure: session.pause(), session.resume()).
//
// A session's caps (refactor/40-wisp.md, section 7.3): `maxBytes` of DATA both ways together and
// `maxMs` from start(); past either the session ends, its WebSocket closed with 1008 (policy
// violation) and a reason that says which. Wisp v1 has no way to say so on a stream: the client
// sees its WebSocket go (its open streams fail with ECONNRESET) and opens another for the next
// connection, admitted afresh.
//
// What this server adds to Wisp v1, which leaves it open: a stream's first CONTINUE comes as soon
// as its connection is made, so that a client knows it is (client.mjs takes it so). A destination's
// end (FIN) is a CLOSE with VOLUNTARY after its last DATA; a client's CLOSE ends the connection
// gracefully once what it sent is written.
import {CLOSE, CONNECT, CONTINUE, DATA, REASON, TCP, UDP, decode, encodeClose, encodeContinue, encodeData} from './protocol.mjs';

class ServerStream {
  constructor(session, id, type) {
    this.session = session;
    this.id = id;
    this.type = type;
    this.connection = null;
    this.queue = []; // DATA from the client, not written yet
    this.writing = false;
    this.written = 0; // packets written since the last CONTINUE
    this.ending = false; // the client closed it: end once the queue is written
    this.gone = false;
  }

  push(data) {
    if (this.gone || this.ending) return;
    this.queue.push(data.slice());
    this.pump();
  }

  async pump() {
    if (this.writing || !this.connection) return;
    this.writing = true;
    try {
      while (this.queue.length && !this.gone) {
        await this.connection.write(this.queue.shift());
        if (this.type === TCP && ++this.written >= Math.max(1, this.session.bufferPackets >> 1)) {
          this.written = 0;
          this.session.send(encodeContinue(this.id, this.session.bufferPackets - this.queue.length));
        }
      }
    } catch {
      this.fail(REASON.NETWORK_ERROR);
      return;
    } finally {
      this.writing = false;
    }
    if (this.ending && !this.gone) this.drop(() => this.connection.end());
  }

  // The stream ends here; `how` lets go of the connection.
  drop(how) {
    if (this.gone) return;
    this.gone = true;
    this.session.streams.delete(this.id);
    if (this.connection) {
      try {
        how();
      } catch {}
    }
  }

  fail(reason) {
    if (this.gone) return;
    this.session.send(encodeClose(this.id, reason));
    this.drop(() => this.connection.abort());
  }
}

export class WispSession {
  constructor({send, close = () => {}, connect, bufferPackets = 128, maxStreams = Infinity, maxBytes = Infinity,
               maxMs = Infinity, log = () => {}}) {
    this.sendMessage = send;
    this.closeSocket = close;
    this.connect = connect;
    this.bufferPackets = bufferPackets;
    this.maxStreams = maxStreams;
    this.maxBytes = maxBytes;
    this.maxMs = maxMs;
    this.bytes = 0; // DATA both ways
    this.timer = null;
    this.log = log;
    this.streams = new Map();
    this.over = false;
    this.paused = false;
  }

  send(bytes) {
    if (!this.over) this.sendMessage(bytes);
  }

  start() {
    if (Number.isFinite(this.maxMs)) this.timer = setTimeout(() => this.#limit(`${Math.round(this.maxMs / 1000)} s`), this.maxMs);
    this.send(encodeContinue(0, this.bufferPackets));
  }

  // `count` bytes of DATA went one way: false when they took the session past its cap, which ends it.
  #counted(count) {
    this.bytes += count;
    if (this.bytes <= this.maxBytes) return true;
    this.#limit(`${this.maxBytes} bytes`);
    return false;
  }

  #limit(what) {
    if (this.over) return;
    this.log(`the session reached its limit (${what}): it ends`);
    this.closed();
    this.closeSocket(1008, `session limit: ${what}`);
  }

  message(bytes) {
    const packet = decode(bytes);
    if (!packet) {
      this.log(`a message that is not a Wisp packet (${bytes?.constructor?.name} ${bytes?.byteLength}): the session ends`);
      this.closed();
      this.closeSocket(1002, 'not Wisp');
      return;
    }
    const stream = this.streams.get(packet.stream);
    switch (packet.type) {
    case CONNECT: return this.#open(packet);
    case DATA:
      if (stream && this.#counted(packet.data.length)) stream.push(packet.data);
      return;
    case CLOSE:
      if (!stream) return;
      if (packet.reason === REASON.VOLUNTARY) {
        stream.ending = true; // once connected, what it sent is written first
        stream.pump();
      } else {
        stream.drop(() => stream.connection.abort());
      }
      return;
    case CONTINUE: return; // the server's to send
    default: return; // a later version's: ignored
    }
  }

  async #open({stream: id, streamType, port, host}) {
    if (this.streams.has(id) || id === 0) {
      this.send(encodeClose(id, REASON.INVALID));
      return;
    }
    if ((streamType !== TCP && streamType !== UDP) || !port || !host || host.length > 255) {
      this.send(encodeClose(id, REASON.INVALID));
      return;
    }
    if (this.streams.size >= this.maxStreams) {
      this.send(encodeClose(id, REASON.THROTTLED));
      return;
    }
    const stream = new ServerStream(this, id, streamType);
    this.streams.set(id, stream);
    let connection;
    try {
      connection = await this.connect(streamType, host, port);
    } catch (error) {
      this.log(`${streamType === UDP ? 'udp' : 'tcp'} ${host}:${port}: ${error.message}`);
      if (!stream.gone) {
        this.send(encodeClose(id, error.reason ?? REASON.UNREACHABLE));
        stream.gone = true;
        this.streams.delete(id);
      }
      return;
    }
    if (stream.gone) { // the client reset it, or the session ended, meanwhile
      connection.abort();
      return;
    }
    stream.connection = connection;
    if (stream.ending) { // the client is done already: what it sent, and the end
      stream.pump();
      return;
    }
    if (this.paused) connection.pause?.();
    connection.start({
      data: bytes => {
        if (!stream.gone && this.#counted(bytes.length)) this.send(encodeData(id, bytes));
      },
      end: () => {
        if (stream.gone) return;
        this.send(encodeClose(id, REASON.VOLUNTARY));
        stream.drop(() => connection.end());
      },
      error: error => {
        this.log(`${host}:${port}: ${error?.message ?? error}`);
        stream.fail(error?.reason ?? REASON.NETWORK_ERROR);
      },
    });
    // The connection is made: the stream's first CONTINUE says so (UDP streams have none).
    if (streamType === TCP) this.send(encodeContinue(id, this.bufferPackets - stream.queue.length));
    stream.pump();
  }

  // The WebSocket cannot take more for now: the connections stop reading.
  pause() {
    this.paused = true;
    for (const stream of this.streams.values()) stream.connection?.pause?.();
  }

  resume() {
    this.paused = false;
    for (const stream of this.streams.values()) stream.connection?.resume?.();
  }

  closed() {
    if (this.over) return;
    this.over = true;
    clearTimeout(this.timer);
    for (const stream of [...this.streams.values()]) stream.drop(() => stream.connection.abort());
  }
}
