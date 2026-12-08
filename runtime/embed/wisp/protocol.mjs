// Wisp v1 (https://github.com/MercuryWorkshop/wisp-protocol, protocol.md; refactor/40-wisp.md): TCP
// and UDP streams multiplexed over one WebSocket. Every packet is one binary WebSocket message:
//
//   type (u8) | stream id (u32, little-endian) | payload
//
//   CONNECT  0x01  stream type (u8: 1 TCP, 2 UDP) | port (u16 LE) | host name (UTF-8, the rest)
//   DATA     0x02  the bytes
//   CONTINUE 0x03  how many more DATA packets the server buffers for the stream (u32 LE)
//   CLOSE    0x04  a reason (u8)
//
// The server speaks first: a CONTINUE of stream 0 with the buffer every stream starts with. This
// module is the protocol alone, shared by the client (client.mjs), the Node server (server.mjs) and
// the Cloudflare Worker (cloudflare/worker.mjs): no I/O, nothing but what every JavaScript host has.

export const CONNECT = 0x01, DATA = 0x02, CONTINUE = 0x03, CLOSE = 0x04;
export const TCP = 0x01, UDP = 0x02;

// Close reasons.
export const REASON = Object.freeze({
  UNSPECIFIED: 0x01,
  VOLUNTARY: 0x02,     // the stream ended as it should (one side closed it)
  NETWORK_ERROR: 0x03,
  INVALID: 0x41,       // server: bad CONNECT (an invalid port or host name)
  UNREACHABLE: 0x42,   // server: the host does not resolve, or cannot be reached
  TIMEOUT: 0x43,       // server: the connection was not made in time
  REFUSED: 0x44,       // server: the destination refused it
  DATA_TIMEOUT: 0x47,
  BLOCKED: 0x48,       // server: the destination is not allowed
  THROTTLED: 0x49,     // server: too many streams
  CLIENT_ERROR: 0x81,  // client: it cannot take more data
});

const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8', {fatal: true});

function packet(type, stream, payloadSize) {
  const bytes = new Uint8Array(5 + payloadSize);
  const view = new DataView(bytes.buffer);
  view.setUint8(0, type);
  view.setUint32(1, stream >>> 0, true);
  return {bytes, view};
}

export function encodeConnect(stream, type, port, host) {
  const name = encoder.encode(host);
  const {bytes, view} = packet(CONNECT, stream, 3 + name.length);
  view.setUint8(5, type);
  view.setUint16(6, port, true);
  bytes.set(name, 8);
  return bytes;
}

export function encodeData(stream, data) {
  const {bytes} = packet(DATA, stream, data.length);
  bytes.set(data, 5);
  return bytes;
}

export function encodeContinue(stream, remaining) {
  const {bytes, view} = packet(CONTINUE, stream, 4);
  view.setUint32(5, remaining >>> 0, true);
  return bytes;
}

export function encodeClose(stream, reason) {
  const {bytes, view} = packet(CLOSE, stream, 1);
  view.setUint8(5, reason);
  return bytes;
}

// Reads one packet (a Uint8Array, an ArrayBuffer): {type, stream, ...} with the payload's fields,
// or null when it is not a well-formed packet. `data` of a DATA packet is a view of the message.
export function decode(message) {
  const bytes = message instanceof Uint8Array ? message : new Uint8Array(message);
  if (bytes.length < 5) return null;
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const type = view.getUint8(0), stream = view.getUint32(1, true);
  switch (type) {
  case CONNECT: {
    if (bytes.length < 9) return null;
    let host;
    try {
      host = decoder.decode(bytes.subarray(8));
    } catch {
      return null;
    }
    return {type, stream, streamType: view.getUint8(5), port: view.getUint16(6, true), host};
  }
  case DATA: return {type, stream, data: bytes.subarray(5)};
  case CONTINUE: return bytes.length < 9 ? null : {type, stream, remaining: view.getUint32(5, true)};
  case CLOSE: return bytes.length < 6 ? null : {type, stream, reason: view.getUint8(5)};
  default: return {type, stream}; // a type of a later version: the receiver ignores it
  }
}
